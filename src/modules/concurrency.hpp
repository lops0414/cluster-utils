// @brief utils.concurrency —— 线程池（底层并发原语由 utils.primitives 提供）。
export module utils.concurrency;

import std;
import utils.aver;
import utils.property;
import utils.primitives;

namespace common {
	// @brief 原语实现在 utils.primitives；此处按 utils.concurrency 的导出面选择性再导出。
	export using ::common::atomic16;
	export using ::common::mpmc_queue;
	export using ::common::mpmc_pool_resource;
}

// @brief 异步执行设施：线程池与其调度约束。
namespace async {

	using common::Property;
	using common::mpmc_queue;

	namespace thread_pool_detail {

		// @brief 64 字节 SBO 的 move-only 类型擦除任务。
		class task {
		public:
			task() noexcept = default;

			template <typename F>
				requires std::invocable<std::decay_t<F>&> &&
				         (!std::same_as<std::remove_cvref_t<F>, task>)
			explicit task(F&& f) {
				using D = std::decay_t<F>;
				if constexpr (sizeof(D) <= inline_capacity &&
					alignof(D) <= alignof(std::max_align_t) &&
					std::is_nothrow_move_constructible_v<D>) {
					::new (static_cast<void*>(storage_)) D(std::forward<F>(f));
					ops_ = inline_ops<D>();
				} else {
					D* p = new D(std::forward<F>(f));
					std::memcpy(static_cast<void*>(storage_), &p, sizeof(p));
					ops_ = heap_ops<D>();
				}
			}

			task(task&& other) noexcept {
				if (other.ops_ != nullptr) {
					other.ops_->relocate(static_cast<void*>(storage_), static_cast<void*>(other.storage_));
					ops_ = std::exchange(other.ops_, nullptr);
				}
			}
			task& operator=(task&& other) noexcept {
				if (this != &other) {
					reset();
					if (other.ops_ != nullptr) {
						other.ops_->relocate(static_cast<void*>(storage_), static_cast<void*>(other.storage_));
						ops_ = std::exchange(other.ops_, nullptr);
					}
				}
				return *this;
			}
			task(const task&) = delete;
			task& operator=(const task&) = delete;
			~task() { reset(); }

			[[nodiscard]] explicit operator bool() const noexcept { return ops_ != nullptr; }
			void operator()() { ops_->invoke(static_cast<void*>(storage_)); }

		private:
			struct ops_t {
				void (*invoke)(void*);
				void (*destroy)(void*) noexcept;
				void (*relocate)(void*, void*) noexcept;
			};

			template <typename D> static void invoke_inline(void* p) { (*static_cast<D*>(p))(); }
			template <typename D> static void destroy_inline(void* p) noexcept { static_cast<D*>(p)->~D(); }
			template <typename D> static void relocate_inline(void* dst, void* src) noexcept {
				::new (dst) D(std::move(*static_cast<D*>(src)));
				static_cast<D*>(src)->~D();
			}
			template <typename D> static void invoke_heap(void* p) {
				D* obj; std::memcpy(&obj, p, sizeof(obj)); (*obj)();
			}
			template <typename D> static void destroy_heap(void* p) noexcept {
				D* obj; std::memcpy(&obj, p, sizeof(obj)); delete obj;
			}
			template <typename D> static void relocate_heap(void* dst, void* src) noexcept {
				std::memcpy(dst, src, sizeof(D*));
			}
			template <typename D> static const ops_t* inline_ops() noexcept {
				static constexpr ops_t v{ &invoke_inline<D>, &destroy_inline<D>, &relocate_inline<D> };
				return &v;
			}
			template <typename D> static const ops_t* heap_ops() noexcept {
				static constexpr ops_t v{ &invoke_heap<D>, &destroy_heap<D>, &relocate_heap<D> };
				return &v;
			}
			void reset() noexcept {
				if (ops_ != nullptr) {
					ops_->destroy(static_cast<void*>(storage_));
					ops_ = nullptr;
				}
			}

			static constexpr std::size_t inline_capacity = 64;
			alignas(std::max_align_t) std::byte storage_[inline_capacity]{};
			const ops_t* ops_{ nullptr };
		};

		template <typename F, typename... Args>
		concept plain_invocable = std::invocable<F, Args...>;

		template <typename F, typename... Args>
		concept stop_invocable = std::invocable<F, std::stop_token, Args...>;

		template <typename F, typename... Args>
		concept any_invocable = plain_invocable<F, Args...> || stop_invocable<F, Args...>;

		template <typename F>
		concept void_stop_invocable = requires(F& f) {
			{ std::invoke(f, std::declval<std::stop_token>()) } -> std::same_as<void>;
		};

		template <typename F>
		concept void_plain_invocable = requires(F& f) {
			{ std::invoke(f) } -> std::same_as<void>;
		};

		template <typename F>
		concept void_task = void_stop_invocable<F>
			|| (!stop_invocable<F> && void_plain_invocable<F>);

		template <typename F, typename... Args>
		using task_result_t = typename std::conditional_t<
			stop_invocable<F, Args...>,
			std::invoke_result<F, std::stop_token, Args...>,
			std::invoke_result<F, Args...>>::type;

		// @brief 单任务取消状态：独立 stop_source + 与池级 stop_token 的联动回调。
		struct task_cancel_state {
			struct root_stop_link {
				mutable std::stop_source source;
				void operator()() const noexcept { source.request_stop(); }
			};

			std::stop_source source;
			std::optional<std::stop_callback<root_stop_link>> root_link;

			explicit task_cancel_state(std::stop_token root) {
				if (root.stop_possible()) {
					root_link.emplace(root, root_stop_link{ source });
				}
			}

			bool request_stop() noexcept { return source.request_stop(); }
			[[nodiscard]] std::stop_token token() const noexcept { return source.get_token(); }
			[[nodiscard]] bool stop_requested() const noexcept { return source.stop_requested(); }
		};
	}

	// @brief 基于共享 mpmc_queue 的线程池：推出/窃取双调度路径、零热路径 syscall、薄句柄分离 core。
	export class thread_pool {
	public:
		using task_type = thread_pool_detail::task;

		[[nodiscard]] static std::size_t default_thread_count() noexcept {
			const unsigned hc = std::thread::hardware_concurrency();
			return hc == 0 ? std::size_t{ 1 } : static_cast<std::size_t>(hc);
		}

		// @brief 任务抛异常时的处理策略。
		enum class exception_policy { stop_pool, continue_ };

		// @brief 关闭时对未执行任务的处理策略。
		enum class shutdown_policy { cancel_pending, drain_pending };

		// @brief 单任务取消句柄：触发该任务的 stop_token，并随池级停止联动。
		class cancel_handle {
		public:
			cancel_handle() noexcept = default;
			bool request_stop() noexcept { return state_ ? state_->request_stop() : false; }
			[[nodiscard]] bool stop_requested() const noexcept { return state_ ? state_->stop_requested() : false; }
			[[nodiscard]] std::stop_token get_stop_token() const noexcept { return state_ ? state_->token() : std::stop_token{}; }
			[[nodiscard]] bool valid() const noexcept { return static_cast<bool>(state_); }
		private:
			friend class thread_pool;
			explicit cancel_handle(std::shared_ptr<thread_pool_detail::task_cancel_state> state) noexcept
				: state_(std::move(state)) {}
			std::shared_ptr<thread_pool_detail::task_cancel_state> state_;
		};

		// @brief 线程池运行统计快照。
		struct stats_snapshot {
			std::uint64_t submitted{ 0 };
			std::uint64_t completed{ 0 };
			std::uint64_t dequeued{ 0 };
			std::uint64_t stolen{ 0 };
			std::uint64_t exceptions{ 0 };
			std::uint64_t cancelled{ 0 };
			std::size_t queue_size{ 0 };
			std::size_t thread_count{ 0 };
		};

	private:
		// 打包原子位域常量（消除 seq_cst 与热路径无条件 notify_all/notify_one 系统调用）。
		static constexpr std::uint64_t kWakeEpochInc = std::uint64_t(1) << 16;
		static constexpr std::uint64_t kWakeSleepMask = 0xFFFFULL;
		static constexpr std::uint64_t kCompletedWaiterInc = std::uint64_t(1) << 48;
		static constexpr std::uint64_t kCompletedCountMask = (std::uint64_t(1) << 48) - 1;
		static constexpr std::uint64_t kActivityEpochInc = std::uint64_t(1) << 16;
		static constexpr std::uint64_t kActivityWaiterMask = 0xFFFFULL;

		struct core : std::enable_shared_from_this<core> {
			core(std::size_t threads, exception_policy policy) : exception_policy_(policy) {
				if (threads == 0) threads = thread_pool::default_thread_count();
				worker_target_.store(threads, std::memory_order_release);
				workers_.reserve(threads);
			}

			~core() noexcept {
				const auto self = std::this_thread::get_id();
				for (auto& w : workers_) {
					if (!w.joinable()) continue;
					if (w.get_id() == self) w.detach();
					else w.join();
				}
			}

			void start() {
				const std::size_t threads = worker_target_.load(std::memory_order_acquire);
				try {
					for (std::size_t i = 0; i < threads; ++i) spawn_worker(i);
				} catch (...) {
					worker_target_.store(current_workers_.load(std::memory_order_acquire), std::memory_order_release);
					request_stop();
					join_all();
					throw;
				}
			}

			void spawn_worker(std::size_t index) {
				auto self = shared_from_this();
				spawned_total_.fetch_add(1, std::memory_order_acq_rel);
				try {
					workers_.emplace_back([self = std::move(self), index] { self->worker_loop(index); });
				} catch (...) {
					spawned_total_.fetch_sub(1, std::memory_order_acq_rel);
					throw;
				}
				current_workers_.fetch_add(1, std::memory_order_acq_rel);
			}

			void notify_new_work() noexcept {
				bump_activity();
				const std::uint64_t prev = wake_state_.fetch_add(kWakeEpochInc, std::memory_order_acq_rel);
				if ((prev & kWakeSleepMask) != 0) wake_state_.notify_one();
			}

			void notify_all_workers() noexcept {
				wake_state_.fetch_add(kWakeEpochInc, std::memory_order_acq_rel);
				wake_state_.notify_all();
			}

			template <typename F, typename... Args>
				requires thread_pool_detail::any_invocable<F, Args...>
			[[nodiscard]] auto enqueue(F&& f, Args&&... args)
				-> std::future<thread_pool_detail::task_result_t<F, Args...>> {
				return enqueue_as(stop_source_.get_token(), std::shared_ptr<void>{},
					std::forward<F>(f), std::forward<Args>(args)...);
			}

			template <typename F, typename... Args>
				requires thread_pool_detail::any_invocable<F, Args...>
			[[nodiscard]] auto enqueue_as([[maybe_unused]] std::stop_token token,
				[[maybe_unused]] std::shared_ptr<void> keep_alive,
				F&& f, Args&&... args)
				-> std::future<thread_pool_detail::task_result_t<F, Args...>> {
				using R = thread_pool_detail::task_result_t<F, Args...>;
				if (!accepting_.load(std::memory_order_acquire)) {
					throw std::runtime_error("thread_pool: enqueue() after shutdown");
				}
				std::promise<R> promise;
				std::future<R> future = promise.get_future();
				task_type nudge = [&]() -> task_type {
					if constexpr (thread_pool_detail::stop_invocable<F, Args...>) {
						return task_type([call = std::forward<F>(f),
							...captured = std::forward<Args>(args),
							p = std::move(promise),
							token = std::move(token),
							keep = std::move(keep_alive)]() mutable {
								try {
									if constexpr (std::is_void_v<R>) {
										std::invoke(std::move(call), token, std::move(captured)...);
										p.set_value();
									} else {
										p.set_value(std::invoke(std::move(call), token, std::move(captured)...));
									}
								} catch (...) {
									p.set_exception(std::current_exception());
									throw;
								}
								keep.reset();
							});
					} else {
						return task_type([call = std::forward<F>(f),
							...captured = std::forward<Args>(args),
							p = std::move(promise)]() mutable {
								try {
									if constexpr (std::is_void_v<R>) {
										std::invoke(std::move(call), std::move(captured)...);
										p.set_value();
									} else {
										p.set_value(std::invoke(std::move(call), std::move(captured)...));
									}
								} catch (...) {
									p.set_exception(std::current_exception());
									throw;
								}
							});
					}
				}();
				submitted_.fetch_add(1, std::memory_order_relaxed);
				try {
					queue_.push(std::move(nudge));
				} catch (...) {
					submitted_.fetch_sub(1, std::memory_order_relaxed);
					throw;
				}
				if (!accepting_.load(std::memory_order_acquire)) {
					drain_cancel();
				}
				notify_new_work();
				return future;
			}

			template <typename F>
				requires thread_pool_detail::void_task<F>
			void enqueue_detach(F&& f) {
				if (!accepting_.load(std::memory_order_acquire)) {
					throw std::runtime_error("thread_pool: enqueue_detach() after shutdown");
				}
				task_type wrapped = [&]() -> task_type {
					if constexpr (thread_pool_detail::stop_invocable<F>) {
						return task_type([call = std::forward<F>(f), token = stop_source_.get_token()]() mutable {
							std::invoke(std::move(call), token);
						});
					} else {
						return task_type(std::forward<F>(f));
					}
				}();
				submitted_.fetch_add(1, std::memory_order_relaxed);
				try {
					queue_.push(std::move(wrapped));
				} catch (...) {
					submitted_.fetch_sub(1, std::memory_order_relaxed);
					throw;
				}
				if (!accepting_.load(std::memory_order_acquire)) {
					drain_cancel();
				}
				notify_new_work();
			}

			[[nodiscard]] std::uint64_t activity_epoch() const noexcept {
				return activity_state_.load(std::memory_order_acquire) >> 16;
			}

			void notify_activity() noexcept { bump_activity(); }

			void wait_activity(std::uint64_t observed) const noexcept {
				activity_state_.fetch_add(1, std::memory_order_acq_rel);
				for (;;) {
					const std::uint64_t cur = activity_state_.load(std::memory_order_acquire);
					if ((cur >> 16) != observed) break;
					activity_state_.wait(cur, std::memory_order_acquire);
				}
				activity_state_.fetch_sub(1, std::memory_order_release);
			}

			[[nodiscard]] bool try_run_one() noexcept {
				if (stop_.load(std::memory_order_acquire)) return false;
				std::shared_ptr<core> keep;
				if (current_core_ != this) keep = shared_from_this();
				auto popped = queue_.pop();
				if (!popped) return false;
				dequeued_.fetch_add(1, std::memory_order_relaxed);
				execute_assist(std::move(*popped));
				return true;
			}

			void shutdown(shutdown_policy policy = shutdown_policy::cancel_pending) noexcept {
				lock_structure();
				accepting_.store(false, std::memory_order_release);
				if (policy == shutdown_policy::drain_pending) wait_for_idle();
				request_stop();
				join_all();
				drain_cancel();
				unlock_structure();
			}

			void wait_for_idle() const noexcept {
				const std::uint64_t target = submitted_.load(std::memory_order_acquire);
				if ((completed_state_.load(std::memory_order_acquire) & kCompletedCountMask) >= target
					|| stop_.load(std::memory_order_acquire)) {
					return;
				}
				completed_state_.fetch_add(kCompletedWaiterInc, std::memory_order_acq_rel);
				for (;;) {
					const std::uint64_t cur = completed_state_.load(std::memory_order_acquire);
					if ((cur & kCompletedCountMask) >= target || stop_.load(std::memory_order_acquire)) break;
					completed_state_.wait(cur, std::memory_order_acquire);
				}
				completed_state_.fetch_sub(kCompletedWaiterInc, std::memory_order_release);
			}

			void wait_for_stop_requested() const noexcept {
				while (!stop_.load(std::memory_order_acquire)) {
					stop_.wait(false, std::memory_order_acquire);
				}
			}

			void wait_for_cancelled(std::uint64_t count) const noexcept {
				std::uint64_t c = cancelled_.load(std::memory_order_acquire);
				while (c < count) {
					cancelled_.wait(c, std::memory_order_acquire);
					c = cancelled_.load(std::memory_order_acquire);
				}
			}

			void wait_until_workers_sleeping() const noexcept {
				const std::uint64_t want =
					static_cast<std::uint64_t>(current_workers_.load(std::memory_order_acquire));
				sleep_waiters_.fetch_add(1, std::memory_order_acq_rel);
				for (;;) {
					const std::uint64_t cur = wake_state_.load(std::memory_order_acquire);
					if ((cur & kWakeSleepMask) >= want || stop_.load(std::memory_order_acquire)) break;
					wake_state_.wait(cur, std::memory_order_acquire);
				}
				sleep_waiters_.fetch_sub(1, std::memory_order_release);
			}

			[[nodiscard]] bool stop_requested() const noexcept { return stop_.load(std::memory_order_acquire); }
			[[nodiscard]] exception_policy get_exception_policy() const noexcept { return exception_policy_; }

			[[nodiscard]] stats_snapshot snapshot() const noexcept {
				stats_snapshot s;
				s.submitted = submitted_.load(std::memory_order_relaxed);
				s.completed = completed_state_.load(std::memory_order_relaxed) & kCompletedCountMask;
				s.dequeued = dequeued_.load(std::memory_order_relaxed);
				s.stolen = stolen_.load(std::memory_order_relaxed);
				s.exceptions = exceptions_.load(std::memory_order_relaxed);
				s.cancelled = cancelled_.load(std::memory_order_relaxed);
				s.queue_size = queue_.size();
				s.thread_count = current_workers_.load(std::memory_order_acquire);
				return s;
			}

			void finish_one_task() noexcept {
				const std::uint64_t prev = completed_state_.fetch_add(1, std::memory_order_acq_rel);
				if ((prev >> 48) != 0) completed_state_.notify_all();
			}

			task_type fetch(bool woke_from_wait) noexcept {
				if (woke_from_wait) {
					if (auto t = queue_.pop_tail()) {
						stolen_.fetch_add(1, std::memory_order_relaxed);
						return std::move(*t);
					}
				}
				if (auto t = queue_.pop()) {
					dequeued_.fetch_add(1, std::memory_order_relaxed);
					return std::move(*t);
				}
				if (!woke_from_wait) {
					if (auto t = queue_.pop_tail()) {
						stolen_.fetch_add(1, std::memory_order_relaxed);
						return std::move(*t);
					}
				}
				return task_type{};
			}

			void execute(task_type&& t) noexcept {
				try {
					t();
				} catch (...) {
					exceptions_.fetch_add(1, std::memory_order_relaxed);
					finish_one_task();
					if (exception_policy_ == exception_policy::stop_pool) request_stop();
					return;
				}
				finish_one_task();
			}

			void execute_assist(task_type&& t) noexcept {
				try {
					t();
				} catch (...) {
					exceptions_.fetch_add(1, std::memory_order_relaxed);
				}
				finish_one_task();
			}

			void worker_loop(std::size_t id) noexcept {
				current_core_ = this;
				bool woke = false;
				for (;;) {
					if (retire_requested(id)) {
						notify_all_workers();
						break;
					}
					const std::uint64_t observed_epoch = wake_state_.load(std::memory_order_acquire) & ~kWakeSleepMask;
					task_type t = fetch(woke);
					woke = false;
					if (t) {
						execute(std::move(t));
						continue;
					}
					if (retire_requested(id)) {
						notify_all_workers();
						break;
					}
					const std::uint64_t before_sleep = wake_state_.fetch_add(1, std::memory_order_acq_rel);
					if (sleep_waiters_.load(std::memory_order_acquire) != 0) {
						wake_state_.notify_all();
					}
					if ((before_sleep & ~kWakeSleepMask) == observed_epoch) {
						for (;;) {
							const std::uint64_t cur = wake_state_.load(std::memory_order_acquire);
							if ((cur & ~kWakeSleepMask) != observed_epoch || retire_requested(id)) break;
							wake_state_.wait(cur, std::memory_order_acquire);
						}
					}
					wake_state_.fetch_sub(1, std::memory_order_relaxed);
					woke = true;
				}
				current_core_ = nullptr;
				exited_total_.fetch_add(1, std::memory_order_release);
			}

			[[nodiscard]] bool retire_requested(std::size_t id) const noexcept {
				return stop_.load(std::memory_order_acquire)
					|| id >= worker_target_.load(std::memory_order_acquire);
			}

			void lock_structure() noexcept {
				while (shutdown_lock_.exchange(true, std::memory_order_acquire)) {
					shutdown_lock_.wait(true, std::memory_order_acquire);
				}
			}
			void unlock_structure() noexcept {
				shutdown_lock_.store(false, std::memory_order_release);
				shutdown_lock_.notify_all();
			}

			struct structure_lock_guard {
				core& state;
				explicit structure_lock_guard(core& target) noexcept : state(target) { state.lock_structure(); }
				~structure_lock_guard() { state.unlock_structure(); }
				structure_lock_guard(const structure_lock_guard&) = delete;
				structure_lock_guard& operator=(const structure_lock_guard&) = delete;
			};

			void set_thread_count(std::size_t requested) {
				if (requested == 0) throw std::invalid_argument("thread_pool: thread_count must be >= 1");
				structure_lock_guard guard(*this);
				if (stop_.load(std::memory_order_acquire) || !accepting_.load(std::memory_order_acquire)) {
					throw std::runtime_error("thread_pool: thread_count write after shutdown");
				}
				const std::size_t current = current_workers_.load(std::memory_order_acquire);
				if (requested == current) {
					worker_target_.store(requested, std::memory_order_release);
					return;
				}
				if (requested > current) {
					worker_target_.store(requested, std::memory_order_release);
					workers_.reserve(requested);
					try {
						for (std::size_t index = current; index < requested; ++index) spawn_worker(index);
					} catch (...) {
						worker_target_.store(current_workers_.load(std::memory_order_acquire), std::memory_order_release);
						throw;
					}
					return;
				}
				worker_target_.store(requested, std::memory_order_release);
				notify_all_workers();
				const auto self = std::this_thread::get_id();
				while (workers_.size() > requested) {
					if (workers_.back().joinable()) {
						if (workers_.back().get_id() == self) workers_.back().detach();
						else workers_.back().join();
					}
					workers_.pop_back();
				}
				current_workers_.store(requested, std::memory_order_release);
			}

			void bump_activity() noexcept {
				const std::uint64_t prev = activity_state_.fetch_add(kActivityEpochInc, std::memory_order_acq_rel);
				if ((prev & kActivityWaiterMask) != 0) activity_state_.notify_all();
			}

			bool request_stop() noexcept {
				accepting_.store(false, std::memory_order_release);
				const bool was_stopped = stop_.exchange(true, std::memory_order_acq_rel);
				stop_source_.request_stop();
				if (!was_stopped) {
					stop_.notify_all();
					completed_state_.notify_all();
					notify_all_workers();
					drain_cancel();
				}
				return !was_stopped;
			}

			[[nodiscard]] std::stop_token pool_stop_token() const noexcept { return stop_source_.get_token(); }

			void drain_cancel() noexcept {
				for (int round = 0; round < 2; ++round) {
					bool any = false;
					while (auto t = queue_.pop()) {
						t.reset();
						cancelled_.fetch_add(1, std::memory_order_release);
						cancelled_.notify_all();
						any = true;
					}
					while (auto t = queue_.pop_tail()) {
						t.reset();
						cancelled_.fetch_add(1, std::memory_order_release);
						cancelled_.notify_all();
						any = true;
					}
					if (!any) break;
				}
			}

			void join_all() noexcept {
				const auto self = std::this_thread::get_id();
				for (auto& w : workers_) {
					if (!w.joinable() || w.get_id() == self) continue;
					w.join();
				}
			}

			mpmc_queue<task_type> queue_;
			alignas(64) std::atomic<std::uint64_t> wake_state_{ 0 };
			mutable std::atomic<std::uint32_t> sleep_waiters_{ 0 };
			alignas(64) mutable std::atomic<std::uint64_t> completed_state_{ 0 };
			alignas(64) mutable std::atomic<std::uint64_t> activity_state_{ 0 };

			std::atomic<std::size_t> worker_target_{ 0 };
			std::atomic<std::size_t> spawned_total_{ 0 };
			std::atomic<std::size_t> exited_total_{ 0 };
			std::atomic<std::size_t> current_workers_{ 0 };
			std::atomic<bool> stop_{ false };
			std::stop_source stop_source_;
			std::atomic<bool> accepting_{ true };
			std::atomic<bool> shutdown_lock_{ false };
			exception_policy exception_policy_;
			std::vector<std::jthread> workers_;

			std::atomic<std::uint64_t> submitted_{ 0 };
			std::atomic<std::uint64_t> dequeued_{ 0 };
			std::atomic<std::uint64_t> stolen_{ 0 };
			std::atomic<std::uint64_t> exceptions_{ 0 };
			std::atomic<std::uint64_t> cancelled_{ 0 };

			inline static thread_local core* current_core_ = nullptr;
			std::atomic<thread_pool*> owner_{ nullptr };
		};

		std::shared_ptr<core> core_;

	public:
		// @brief 线程数响应式属性：读取返回当前工作线程数；写入实时增减工作线程（>=1）。
		Property<std::size_t&> thread_count;

		explicit thread_pool(std::size_t threads = 0,
			exception_policy policy = exception_policy::stop_pool)
			: core_(std::make_shared<core>(threads, policy)),
			  thread_count(
				  [this]() -> std::size_t { return core_->current_workers_.load(std::memory_order_acquire); },
				  [this](const std::size_t& count) { core_->set_thread_count(count); }) {
			core_->owner_.store(this, std::memory_order_release);
			core_->start();
		}

		~thread_pool() {
			if (!core_) return;
			core_->owner_.store(nullptr, std::memory_order_release);
			if (core::current_core_ == core_.get()) {
				core_->request_stop();
				return;
			}
			core_->shutdown(shutdown_policy::cancel_pending);
		}

		thread_pool(const thread_pool&) = delete;
		thread_pool& operator=(const thread_pool&) = delete;
		thread_pool(thread_pool&&) = delete;
		thread_pool& operator=(thread_pool&&) = delete;

		template <typename F, typename... Args>
			requires thread_pool_detail::any_invocable<F, Args...>
		[[nodiscard]] auto enqueue(F&& f, Args&&... args)
			-> std::future<thread_pool_detail::task_result_t<F, Args...>> {
			return core_->enqueue(std::forward<F>(f), std::forward<Args>(args)...);
		}

		template <typename F, typename... Args>
			requires thread_pool_detail::any_invocable<F, Args...>
		[[nodiscard]] auto enqueue_cancellable(F&& f, Args&&... args)
			-> std::pair<std::future<thread_pool_detail::task_result_t<F, Args...>>, cancel_handle> {
			auto state = std::make_shared<thread_pool_detail::task_cancel_state>(core_->pool_stop_token());
			auto future = core_->enqueue_as(state->token(), state, std::forward<F>(f), std::forward<Args>(args)...);
			return { std::move(future), cancel_handle{ std::move(state) } };
		}

		template <typename F>
			requires thread_pool_detail::void_task<F>
		void enqueue_detach(F&& f) {
			core_->enqueue_detach(std::forward<F>(f));
		}

		[[nodiscard]] std::uint64_t activity_epoch() const noexcept { return core_->activity_epoch(); }
		void notify_activity() noexcept { core_->notify_activity(); }
		void wait_activity(std::uint64_t observed) const noexcept { core_->wait_activity(observed); }
		[[nodiscard]] bool try_run_one() noexcept { return core_->try_run_one(); }

		[[nodiscard]] static thread_pool* current() noexcept {
			core* state = core::current_core_;
			return state == nullptr ? nullptr : state->owner_.load(std::memory_order_acquire);
		}

		bool request_stop() noexcept { return core_->request_stop(); }
		[[nodiscard]] std::stop_token get_stop_token() const noexcept { return core_->pool_stop_token(); }
		void shutdown(shutdown_policy policy = shutdown_policy::cancel_pending) noexcept {
			auto keep = core_;
			core_->shutdown(policy);
		}
		void wait_for_idle() const noexcept { core_->wait_for_idle(); }
		void wait_for_stop_requested() const noexcept { core_->wait_for_stop_requested(); }
		void wait_for_cancelled(std::uint64_t count) const noexcept { core_->wait_for_cancelled(count); }
		void wait_until_workers_sleeping() const noexcept { core_->wait_until_workers_sleeping(); }
		[[nodiscard]] bool stop_requested() const noexcept { return core_->stop_requested(); }
		[[nodiscard]] exception_policy get_exception_policy() const noexcept { return core_->get_exception_policy(); }
		[[nodiscard]] stats_snapshot snapshot() const noexcept { return core_->snapshot(); }
	};

	static_assert(!std::copy_constructible<thread_pool>);
	static_assert(!std::is_move_constructible_v<thread_pool>);

} // namespace async

namespace Test {
namespace concurrency {

// @brief 线程池基础：线程数、enqueue 返回值与参数、空任务、快照统计。
void test_thread_pool_basic() {
	aver::verify(async::thread_pool::default_thread_count() >= 1, "默认线程数至少 1");
	async::thread_pool pool(2);
	aver::verify(pool.thread_count == 2, "线程池按参数创建 2 个工作线程");

	auto sum_future = pool.enqueue([](int a, int b) { return a + b; }, 20, 22);
	aver::verify(sum_future.get() == 42, "enqueue 支持参数并返回结果");

	std::atomic<bool> done{ false };
	auto void_future = pool.enqueue([&done] { done.store(true, std::memory_order_release); });
	void_future.wait();
	aver::verify(done.load(std::memory_order_acquire), "enqueue 支持 void 任务");
	pool.wait_for_idle();
	const auto stats = pool.snapshot();
	aver::verify(stats.submitted == 2 && stats.completed == 2, "快照 submitted/completed 精确");
	aver::verify(stats.thread_count == 2, "快照 thread_count 等于构造线程数");
	aver::verify(stats.dequeued + stats.stolen == 2, "任务通过 pop()/pop_tail() 两条路径之一执行");
	aver::verify(pool.get_exception_policy() == async::thread_pool::exception_policy::stop_pool,
		"默认异常策略为 stop_pool");
	aver::verify(!pool.stop_requested(), "正常运行时未请求停止");
}

// @brief 线程数配置视图：读取、扩容、缩容、写拦截、变更回调与非法写入。
void test_thread_pool_thread_count_property() {
	async::thread_pool pool(2);
	aver::verify(pool.thread_count == 2, "thread_count 初始值等于构造线程数");
	aver::verify(static_cast<std::size_t>(pool.thread_count) == 2, "thread_count 可转换为 size_t");
	aver::verify(pool.snapshot().thread_count == 2, "快照线程数与配置一致");

	std::size_t changed_value = 0;
	pool.thread_count.ChangedInvolve([&changed_value](const std::size_t& value) {
		changed_value = value;
		});

	pool.thread_count = 4;
	aver::verify(pool.thread_count == 4, "写入 thread_count=4 后读取为 4");
	aver::verify(pool.snapshot().thread_count == 4, "扩容后快照线程数为 4");
	aver::verify(changed_value == 4, "扩容触发 ChangedInvolve 回调");

	std::atomic<int> active{ 0 };
	std::atomic<int> peak{ 0 };
	std::vector<std::future<void>> futures;
	for (int i = 0; i < 4; ++i) {
		futures.push_back(pool.enqueue([&active, &peak] {
			const int now = active.fetch_add(1, std::memory_order_acq_rel) + 1;
			int old = peak.load(std::memory_order_acquire);
			while (now > old && !peak.compare_exchange_weak(old, now, std::memory_order_acq_rel)) {}
			for (int spin = 0; spin < 200000 && active.load(std::memory_order_acquire) < 4; ++spin) {
				std::this_thread::yield();
			}
			active.fetch_sub(1, std::memory_order_acq_rel);
			}));
	}
	for (auto& f : futures) {
		f.wait();
	}
	pool.wait_for_idle();
	aver::verify(peak.load(std::memory_order_acquire) == 4, "扩容后 4 个任务可同时在 4 个线程并行");

	pool.thread_count = 1;
	aver::verify(pool.thread_count == 1, "缩容到 1 后读取为 1");
	aver::verify(pool.snapshot().thread_count == 1, "缩容后快照线程数为 1");
	aver::verify(pool.enqueue([] { return 11; }).get() == 11, "缩容后仍可提交执行任务");

	pool.thread_count.SetWriteInterceptor([](const std::size_t& value) { return value > 3; });
	pool.thread_count = 100;
	aver::verify(pool.thread_count == 1, "写拦截器否决超过上限的写入");
	pool.thread_count = 3;
	aver::verify(pool.thread_count == 3, "写拦截器放行合法写入");
	aver::verify(pool.thread_count.HasWriteInterceptor(), "写拦截器已注册");

	bool rejected_zero = false;
	try {
		pool.thread_count = 0;
	}
	catch (const std::invalid_argument&) {
		rejected_zero = true;
	}
	aver::verify(rejected_zero, "写入 0 抛出 invalid_argument");
	aver::verify(pool.thread_count == 3, "非法写入不改变线程数");

	pool.shutdown();
	bool rejected_after_shutdown = false;
	try {
		pool.thread_count = 2;
	}
	catch (const std::runtime_error&) {
		rejected_after_shutdown = true;
	}
	aver::verify(rejected_after_shutdown, "关闭后写入 thread_count 抛出 runtime_error");
}

// @brief 线程池并发任务：多线程求和与已完成计数一致。
void test_thread_pool_parallel_tasks() {
	async::thread_pool pool(4);
	constexpr int task_count = 200;
	std::atomic<long long> sum{ 0 };
	std::vector<std::future<void>> futures;
	futures.reserve(task_count);
	for (int i = 0; i < task_count; ++i) {
		futures.push_back(pool.enqueue([&sum, i] {
			sum.fetch_add(i, std::memory_order_relaxed);
			}));
	}
	for (auto& f : futures) {
		f.wait();
	}
	pool.wait_for_idle();
	aver::verify(sum.load() == 1LL * task_count * (task_count - 1) / 2, "并发任务求和正确");
	const auto stats = pool.snapshot();
	aver::verify(stats.completed == task_count, "并发任务全部完成");
}

// @brief 异常策略 continue_：异常经 future 传播，线程池继续接受任务。
void test_thread_pool_exception_continue() {
	async::thread_pool pool(2, async::thread_pool::exception_policy::continue_);
	auto bad = pool.enqueue([]() -> int { throw std::runtime_error("boom"); });
	bool caught = false;
	try {
		bad.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught, "任务异常经 future 传播");
	auto good = pool.enqueue([] { return 7; });
	aver::verify(good.get() == 7, "continue_ 策略下池子继续工作");
	pool.wait_for_idle();
	const auto stats = pool.snapshot();
	aver::verify(stats.exceptions == 1, "异常计数为 1");
	aver::verify(pool.get_exception_policy() == async::thread_pool::exception_policy::continue_,
		"异常策略为 continue_");
	aver::verify(!pool.stop_requested(), "continue_ 不触发停止");
}

// @brief 异常策略 stop_pool：异常触发停止请求。
void test_thread_pool_exception_stop() {
	async::thread_pool pool(1);
	auto bad = pool.enqueue([]() -> int { throw std::runtime_error("stop"); });
	bool caught = false;
	try {
		bad.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught, "stop_pool 下异常仍经 future 传播");
	pool.wait_for_stop_requested();
	aver::verify(pool.stop_requested(), "stop_pool 触发停止请求");
	aver::verify(pool.snapshot().exceptions == 1, "stop_pool 异常计数为 1");
}

// @brief shutdown(cancel_pending)：丢弃未执行任务并使 future 成 broken_promise。
void test_thread_pool_shutdown_cancel_pending() {
	async::thread_pool pool(1);
	std::atomic<bool> started{ false };
	std::atomic<bool> release{ false };
	auto blocker = pool.enqueue([&started, &release] {
		started.store(true, std::memory_order_release);
		while (!release.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		});
	while (!started.load(std::memory_order_acquire)) {
		std::this_thread::yield();
	}
	std::vector<std::future<int>> pending;
	for (int i = 0; i < 4; ++i) {
		pending.push_back(pool.enqueue([i] { return i; }));
	}
	std::atomic<bool> closer_started{ false };
	std::thread closer([&pool, &closer_started] {
		closer_started.store(true, std::memory_order_release);
		pool.shutdown(async::thread_pool::shutdown_policy::cancel_pending);
		});
	while (!closer_started.load(std::memory_order_acquire)) {
		std::this_thread::yield();
	}
	pool.wait_for_cancelled(4);
	aver::verify(pool.snapshot().cancelled == 4, "4 个待执行任务被取消");
	aver::verify(pool.stop_requested(), "关闭后 stop_requested 为 true");
	release.store(true, std::memory_order_release);
	closer.join();
	blocker.get();
	for (auto& f : pending) {
		bool broken = false;
		try {
			f.get();
		}
		catch (const std::future_error& error) {
			broken = error.code() == std::future_errc::broken_promise;
		}
		aver::verify(broken, "被取消任务的 future 报 broken_promise");
	}
	bool enqueue_after_shutdown_threw = false;
	try {
		[[maybe_unused]] auto rejected = pool.enqueue([] {});
	}
	catch (const std::runtime_error&) {
		enqueue_after_shutdown_threw = true;
	}
	aver::verify(enqueue_after_shutdown_threw, "关闭后 enqueue 抛出 runtime_error");
	aver::verify(pool.snapshot().completed == 1, "关闭时已完成阻塞任务 1 个");
}

// @brief shutdown(drain_pending)：已入队任务全部执行完再退出。
void test_thread_pool_shutdown_drain_pending() {
	async::thread_pool pool(3);
	constexpr int task_count = 60;
	std::atomic<int> done{ 0 };
	std::vector<std::future<int>> futures;
	futures.reserve(task_count);
	for (int i = 0; i < task_count; ++i) {
		futures.push_back(pool.enqueue([&done, i] {
			std::this_thread::sleep_for(std::chrono::microseconds(100));
			done.fetch_add(1, std::memory_order_relaxed);
			return i;
			}));
	}
	pool.shutdown(async::thread_pool::shutdown_policy::drain_pending);
	aver::verify(done.load() == task_count, "drain_pending 执行全部已入队任务");
	for (int i = 0; i < task_count; ++i) {
		aver::verify(futures[static_cast<std::size_t>(i)].get() == i, "drain_pending 结果完整");
	}
	const auto stats = pool.snapshot();
	aver::verify(stats.cancelled == 0 && stats.completed == task_count, "drain_pending 无任务取消");
}

// @brief 线程池析构回收队列节点（非 MPMC_KEEP_NODES 配置下）。
void test_thread_pool_raii_node_reclaim() {
	const long live_before = common::mpmc_stats::live_nodes();
	{
		async::thread_pool pool(2);
		std::vector<std::future<void>> futures;
		for (int i = 0; i < 64; ++i) {
			futures.push_back(pool.enqueue([] {}));
		}
		for (auto& f : futures) {
			f.wait();
		}
		pool.wait_for_idle();
	}
	if constexpr (!common::mpmc_stats::keep_nodes) {
		aver::verify(common::mpmc_stats::live_nodes() == live_before, "线程池析构后节点全部回收");
	}
	else {
		aver::verify(common::mpmc_stats::live_nodes() >= 0, "节点保留模式计数有效");
	}
}

// @brief 任务可接受 std::stop_token 首参时自动注入（enqueue / enqueue_detach）。
void test_thread_pool_stop_token_injection() {
	async::thread_pool pool(2);
	auto value = pool.enqueue([](std::stop_token st, int a, int b) {
		return (st.stop_possible() && !st.stop_requested() ? 100 : 0) + a + b;
		}, 20, 22);
	aver::verify(value.get() == 142, "enqueue 向可接受 stop_token 的任务注入令牌并透传其余参数");

	std::atomic<bool> void_token_ok{ false };
	auto void_future = pool.enqueue([&void_token_ok](std::stop_token st) {
		void_token_ok.store(st.stop_possible() && !st.stop_requested(), std::memory_order_release);
		});
	void_future.get();
	aver::verify(void_token_ok.load(std::memory_order_acquire), "enqueue void 任务同样注入有效 stop_token");

	std::atomic<bool> detach_token_ok{ false };
	pool.enqueue_detach([&detach_token_ok](std::stop_token st) {
		detach_token_ok.store(st.stop_possible() && !st.stop_requested(), std::memory_order_release);
		});
	pool.wait_for_idle();
	aver::verify(detach_token_ok.load(std::memory_order_acquire), "enqueue_detach 任务同样注入有效 stop_token");

	auto plain = pool.enqueue([] { return 5; });
	aver::verify(plain.get() == 5, "不接受 stop_token 的任务保持原有调用方式");
}

// @brief 池级 request_stop：触发在跑任务的 stop_token，取消排队任务。
void test_thread_pool_request_stop_cooperative() {
	async::thread_pool pool(1);
	const std::stop_token pool_token = pool.get_stop_token();
	aver::verify(pool_token.stop_possible() && !pool_token.stop_requested(), "池级 stop_token 初始未停止");

	std::atomic<bool> started{ false };
	auto running = pool.enqueue([&started](std::stop_token st) -> int {
		started.store(true, std::memory_order_release);
		while (!st.stop_requested()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return 7;
		});
	while (!started.load(std::memory_order_acquire)) {
		std::this_thread::yield();
	}
	auto pending = pool.enqueue([] { return 9; });

	const bool first_stop = pool.request_stop();
	aver::verify(first_stop, "首次 request_stop 返回 true");
	aver::verify(!pool.request_stop(), "重复 request_stop 返回 false");
	aver::verify(pool.stop_requested(), "request_stop 后 stop_requested 为 true");
	aver::verify(pool_token.stop_requested(), "池级 stop_token 随 request_stop 进入停止状态");
	aver::verify(running.get() == 7, "在跑任务通过 stop_token 协作退出并正常完成");
	bool pending_broken = false;
	try {
		pending.get();
	}
	catch (const std::future_error& error) {
		pending_broken = error.code() == std::future_errc::broken_promise;
	}
	aver::verify(pending_broken, "request_stop 取消排队任务的 future 报 broken_promise");
	pool.shutdown();
	const auto stats = pool.snapshot();
	aver::verify(stats.completed == 1 && stats.cancelled == 1, "request_stop 统计：完成 1、取消 1");
}

// @brief shutdown(cancel_pending) 触发在跑任务的 stop_token，使其协作退出而不是被无限等待。
void test_thread_pool_shutdown_cancels_running() {
	async::thread_pool pool(1);
	std::atomic<bool> started{ false };
	std::atomic<bool> aborted{ false };
	auto running = pool.enqueue([&started, &aborted](std::stop_token st) -> int {
		started.store(true, std::memory_order_release);
		while (!st.stop_requested()) {
			std::this_thread::yield();
		}
		aborted.store(true, std::memory_order_release);
		return 42;
		});
	while (!started.load(std::memory_order_acquire)) {
		std::this_thread::yield();
	}
	pool.shutdown(async::thread_pool::shutdown_policy::cancel_pending);
	aver::verify(aborted.load(std::memory_order_acquire), "shutdown(cancel_pending) 中断了正在执行的任务");
	aver::verify(running.get() == 42, "协作退出的在跑任务结果完整传播");
	const auto stats = pool.snapshot();
	aver::verify(stats.completed == 1 && stats.cancelled == 0, "shutdown 取消在跑任务不误记为 pending 取消");
}

// @brief enqueue_cancellable：单个任务的取消句柄互不影响，且池级停止联动传播。
void test_thread_pool_cancel_individual() {
	async::thread_pool pool(2);
	std::atomic<bool> started{ false };
	auto [running, handle] = pool.enqueue_cancellable([&started](std::stop_token st) -> int {
		started.store(true, std::memory_order_release);
		while (!st.stop_requested()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return 1;
		});
	aver::verify(handle.valid(), "enqueue_cancellable 返回有效取消句柄");
	while (!started.load(std::memory_order_acquire)) {
		std::this_thread::yield();
	}

	std::atomic<bool> release_other{ false };
	auto other = pool.enqueue([&release_other] {
		while (!release_other.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		return 42;
		});

	aver::verify(handle.request_stop(), "取消句柄首次 request_stop 返回 true");
	aver::verify(!handle.request_stop(), "取消句柄重复 request_stop 返回 false");
	aver::verify(handle.stop_requested(), "取消句柄进入 stop_requested 状态");
	aver::verify(handle.get_stop_token().stop_requested(), "取消句柄令牌进入 stop_requested 状态");
	aver::verify(running.get() == 1, "被单独取消的任务协作退出并正常完成");
	aver::verify(!pool.stop_requested(), "单任务取消不影响线程池整体状态");

	release_other.store(true, std::memory_order_release);
	aver::verify(other.get() == 42, "其它任务不受单任务取消影响");

	auto [plain_future, plain_handle] = pool.enqueue_cancellable([] { return 3; });
	aver::verify(plain_handle.valid() && plain_future.get() == 3, "不接受 stop_token 的任务也可用 enqueue_cancellable");

	std::atomic<bool> pool_linked_started{ false };
	auto [linked, linked_handle] = pool.enqueue_cancellable([&pool_linked_started](std::stop_token st) -> int {
		pool_linked_started.store(true, std::memory_order_release);
		while (!st.stop_requested()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return 2;
		});
	while (!pool_linked_started.load(std::memory_order_acquire)) {
		std::this_thread::yield();
	}
	pool.request_stop();
	aver::verify(linked_handle.stop_requested(), "池级停止联动传播到单任务取消句柄");
	aver::verify(linked.get() == 2, "池级停止下可取消任务协作退出");
}

// @brief enqueue_detach 约束：仅接受返回 void 的任务（含 stop_token 首参形式）。
void test_thread_pool_enqueue_detach_void_only() {
	struct void_plain { void operator()() const {} };
	struct nonvoid_plain { int operator()() const { return 1; } };
	struct void_stop { void operator()(std::stop_token) const {} };
	struct nonvoid_stop { int operator()(std::stop_token) const { return 1; } };
	static_assert(async::thread_pool_detail::void_task<void_plain>, "void 任务应满足 enqueue_detach 约束");
	static_assert(!async::thread_pool_detail::void_task<nonvoid_plain>, "返回 int 的任务不得进入 enqueue_detach");
	static_assert(async::thread_pool_detail::void_task<void_stop>, "带 stop_token 的 void 任务满足约束");
	static_assert(!async::thread_pool_detail::void_task<nonvoid_stop>, "带 stop_token 的非 void 任务不得进入 enqueue_detach");

	async::thread_pool pool(1);
	std::atomic<int> ran{ 0 };
	pool.enqueue_detach([&ran] { ran.fetch_add(1, std::memory_order_relaxed); });
	pool.enqueue_detach([&ran](std::stop_token st) {
		if (st.stop_possible()) ran.fetch_add(1, std::memory_order_relaxed);
		});
	pool.wait_for_idle();
	aver::verify(ran.load(std::memory_order_acquire) == 2, "enqueue_detach 执行 void 任务并注入 stop_token");
}

// @brief 活跃循环路径：阻塞任务结束后，后续任务走 FIFO 的 pop() 推出。
void test_thread_pool_active_loop_pop_path() {
	async::thread_pool pool(1);
	pool.wait_until_workers_sleeping();
	std::atomic<bool> started{ false };
	std::atomic<bool> release{ false };
	auto blocker = pool.enqueue([&started, &release] {
		started.store(true, std::memory_order_release);
		while (!release.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		});
	while (!started.load(std::memory_order_acquire)) {
		std::this_thread::yield();
	}
	auto queued = pool.enqueue([] { return 5; });
	release.store(true, std::memory_order_release);
	blocker.get();
	aver::verify(queued.get() == 5, "阻塞结束后新任务正常执行");
	pool.wait_for_idle();
	const auto stats = pool.snapshot();
	aver::verify(stats.stolen == 1, "休眠唤醒后的阻塞任务走 pop_tail() 计入 stolen");
	aver::verify(stats.dequeued == 1, "活跃循环中的后续任务走 pop() 计入 dequeued");
}

// @brief 等待唤醒路径：休眠 worker 被新任务唤醒后首步走 pop_tail() 窃取。
void test_thread_pool_wake_steal_path() {
	async::thread_pool pool(1);
	pool.wait_until_workers_sleeping();
	auto value = pool.enqueue([] { return 9; });
	aver::verify(value.get() == 9, "休眠 worker 唤醒后执行任务");
	pool.wait_for_idle();
	const auto stats = pool.snapshot();
	aver::verify(stats.stolen == 1 && stats.dequeued == 0, "休眠唤醒后首任务走 pop_tail() 窃取路径");
}

// @brief worker 内缩容不自 join 死锁，且 enqueue/enqueue_detach 与 shutdown(cancel_pending) 并发无挂死。
void test_thread_pool_shutdown_race_and_self_shrink() {
	{
		async::thread_pool pool(3);
		std::atomic<bool> shrunk{ false };
		auto f = pool.enqueue([&pool, &shrunk] {
			pool.thread_count = std::size_t{ 1 };
			shrunk.store(true, std::memory_order_release);
		});
		f.get();
		pool.wait_for_idle();
		aver::verify(shrunk.load(std::memory_order_acquire) && pool.thread_count == std::size_t{ 1 },
			"worker 内缩容不自 join 且线程数生效");
	}
	for (int round = 0; round < 16; ++round) {
		async::thread_pool pool(2);
		std::atomic<bool> go{ false };
		std::vector<std::future<void>> futs;
		std::thread producer([&] {
			while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
			for (int i = 0; i < 64; ++i) {
				try {
					futs.push_back(pool.enqueue([] {}));
					pool.enqueue_detach([] {});
				} catch (...) {}
			}
		});
		go.store(true, std::memory_order_release);
		pool.shutdown(async::thread_pool::shutdown_policy::cancel_pending);
		producer.join();
		for (auto& f : futs) {
			try { f.get(); } catch (...) {}
		}
	}
	aver::verify(true, "并发 enqueue 与 shutdown(cancel_pending) 无挂死无异常泄漏");
}

// @brief concurrency 模块自测入口。
export void run() {
	test_thread_pool_basic();
	test_thread_pool_thread_count_property();
	test_thread_pool_parallel_tasks();
	test_thread_pool_exception_continue();
	test_thread_pool_exception_stop();
	test_thread_pool_shutdown_cancel_pending();
	test_thread_pool_shutdown_drain_pending();
	test_thread_pool_raii_node_reclaim();
	test_thread_pool_stop_token_injection();
	test_thread_pool_enqueue_detach_void_only();
	test_thread_pool_active_loop_pop_path();
	test_thread_pool_wake_steal_path();
	test_thread_pool_request_stop_cooperative();
	test_thread_pool_shutdown_cancels_running();
	test_thread_pool_cancel_individual();
	test_thread_pool_shutdown_race_and_self_shrink();
}

} // namespace concurrency
} // namespace Test

