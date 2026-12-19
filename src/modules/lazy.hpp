// @brief utils.lazy —— 基于 thread_pool 的惰性并行求值：lazy_task、adaptors、when_all/when_any。
export module utils.lazy;

import std;
import utils.aver;
export import utils.concurrency;

namespace common {
	export template <typename T>
	class lazy_task;

	// @brief executor 抽象特征：自定义 executor 提供同名成员函数，或特化 executor_traits。
	//   约定成员：worker_count() / submit_work(std::move_only_function<void()>) / is_worker_of() /
	//   try_run_one() / stop_requested()。thread_pool 已内置特化。
	export template <typename E>
	struct executor_traits {
		static std::size_t worker_count(E& e) noexcept { return e.worker_count(); }
		static bool submit(E& e, std::move_only_function<void()> work) noexcept { return e.submit_work(std::move(work)); }
		static bool is_worker_of(const E& e) noexcept { return e.is_worker_of(); }
		static bool try_run_one(E& e) noexcept { return e.try_run_one(); }
		static bool stop_requested(const E& e) noexcept { return e.stop_requested(); }
	};

	template <>
	struct executor_traits<thread_pool> {
		static std::size_t worker_count(thread_pool& pool) noexcept {
			return pool.snapshot().thread_count;
		}

		static bool submit(thread_pool& pool, std::move_only_function<void()> work) noexcept {
			try {
				if (pool.stop_requested()) {
					return false;
				}
				pool.post(std::move(work));
				return true;
			}
			catch (...) {
				return false;
			}
		}

		static bool is_worker_of(const thread_pool& pool) noexcept {
			return thread_pool::current() == &pool;
		}

		static bool try_run_one(thread_pool& pool) noexcept {
			return pool.try_run_one();
		}

		static bool stop_requested(const thread_pool& pool) noexcept {
			return pool.stop_requested();
		}
	};

	export template <typename E>
	concept executor = requires(E& e, std::move_only_function<void()> work) {
		{ executor_traits<std::remove_cvref_t<E>>::submit(e, std::move(work)) } -> std::same_as<bool>;
		{ executor_traits<std::remove_cvref_t<E>>::worker_count(e) } -> std::convertible_to<std::size_t>;
		{ executor_traits<std::remove_cvref_t<E>>::is_worker_of(std::as_const(e)) } -> std::same_as<bool>;
		{ executor_traits<std::remove_cvref_t<E>>::try_run_one(e) } -> std::same_as<bool>;
		{ executor_traits<std::remove_cvref_t<E>>::stop_requested(std::as_const(e)) } -> std::same_as<bool>;
	};

	namespace detail {
		// @brief 依赖型 false，用于回调签名检查的静态断言。
		template <typename>
		inline constexpr bool dependent_false_v = false;

		// @brief 依据元素数量与工作线程数选择动态 chunk 大小（4× 过订阅为经验值）。
		inline std::size_t compute_chunk_size(std::size_t n, std::size_t workers) noexcept {
			if (n == 0 || workers == 0) {
				return 1;
			}
			const std::size_t target = workers * 4;
			return n <= target ? 1 : n / target;
		}

		// @brief 统一调用用户回调：优先匹配 (element, stop_token)，否则匹配 (element)。
		template <typename Fn, typename Element>
		decltype(auto) invoke_element(Fn& fn, Element& element, std::stop_token token) {
			if constexpr (std::invocable<Fn&, Element&, std::stop_token>) {
				return std::invoke(fn, element, token);
			}
			else if constexpr (std::invocable<Fn&, Element&>) {
				return std::invoke(fn, element);
			}
			else {
				static_assert(dependent_false_v<Fn>,
					"callback must be invocable as fn(element) or fn(element, std::stop_token)");
			}
		}

		// @brief 轻量完成计数器：单原子 remaining 完成即为 0，atomic::wait/notify 等待。
		struct completion_counter {
			explicit completion_counter(std::size_t count) noexcept : remaining(count) {}

			std::atomic<std::size_t> remaining;

			void count_down() noexcept {
				if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
					remaining.notify_all();
				}
			}

			[[nodiscard]] bool try_wait() const noexcept {
				return remaining.load(std::memory_order_acquire) == 0;
			}

			void wait() const noexcept {
				std::size_t count = remaining.load(std::memory_order_acquire);
				while (count != 0) {
					remaining.wait(count, std::memory_order_acquire);
					count = remaining.load(std::memory_order_acquire);
				}
			}
		};

		// @brief 首个异常槽：无锁 CAS 认领 + 发布标志，避免互斥锁。
		struct error_slot {
			std::atomic<bool> claimed{ false };
			std::atomic<bool> published{ false };
			std::exception_ptr error;

			void capture(std::exception_ptr value) noexcept {
				bool expected = false;
				if (claimed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
					error = std::move(value);
					published.store(true, std::memory_order_release);
				}
			}

			[[nodiscard]] std::exception_ptr get() const noexcept {
				if (!published.load(std::memory_order_acquire)) {
					return {};
				}
				return error;
			}
		};

		// @brief 平行分派上下文：done 按 chunk 计数，active_tasks 记录已提交的 worker 任务。
		template <typename Work>
		struct dispatch_context {
			using work_type = Work;

			dispatch_context(std::size_t n_, std::size_t chunk_, std::size_t num_chunks_,
				const std::shared_ptr<std::stop_source>& source, work_type work_)
				: n(n_), chunk(chunk_), num_chunks(num_chunks_),
				  done(num_chunks_),
				  stop_src(source), work(std::move(work_)) {
			}

			std::size_t n;
			std::size_t chunk;
			std::size_t num_chunks;
			completion_counter done;
			std::atomic<std::size_t> cursor{ 0 };
			std::atomic<std::size_t> active_tasks{ 0 };
			error_slot first_error;
			std::shared_ptr<std::stop_source> stop_src;
			work_type work;
		};

		// @brief 执行单个 chunk；无论正常、短路或异常都恰好 count_down 一次。
		template <typename Work>
		void dispatch_run_chunk(dispatch_context<Work>& ctx, std::size_t chunk_index) noexcept {
			struct chunk_guard {
				completion_counter& done;
				~chunk_guard() { done.count_down(); }
			};
			chunk_guard guard{ ctx.done };
			try {
				const std::size_t start = chunk_index * ctx.chunk;
				const std::size_t stop_index = std::min(ctx.n, start + ctx.chunk);
				ctx.work(start, stop_index, ctx.stop_src->get_token());
			}
			catch (...) {
				ctx.first_error.capture(std::current_exception());
				ctx.stop_src->request_stop();
			}
		}

		// @brief worker 任务循环：动态抢 chunk，按 chunk 级计数；被抢占时跳过 work 但仍计数。
		//   active_tasks 的生命周期由任务提交侧的 dispatch_active_holder 负责（执行/取消/拒绝各一次）。
		template <typename Work>
		void dispatch_worker_body(std::shared_ptr<dispatch_context<Work>> ctx) noexcept {
			for (;;) {
				const std::size_t chunk_index = ctx->cursor.fetch_add(1, std::memory_order_relaxed);
				if (chunk_index >= ctx->num_chunks) {
					break;
				}
				if (ctx->stop_src->stop_requested()) {
					ctx->done.count_down();
					continue;
				}
				dispatch_run_chunk(*ctx, chunk_index);
			}
		}

		// @brief 分派任务存活计数：无论任务被执行、因执行器关闭被取消，还是被拒绝，
		//   都恰好一次递减 active_tasks，避免被取消的任务让 dispatch 永久等待。
		template <typename Work>
		struct dispatch_active_holder {
			std::shared_ptr<dispatch_context<Work>> ctx;
			std::atomic<bool> finished{ false };

			explicit dispatch_active_holder(std::shared_ptr<dispatch_context<Work>> c) noexcept
				: ctx(std::move(c)) {}

			void finish() noexcept {
				if (!finished.exchange(true, std::memory_order_acq_rel)) {
					const std::size_t old = ctx->active_tasks.fetch_sub(1, std::memory_order_acq_rel);
					if (old == 1) {
						ctx->active_tasks.notify_all();
					}
				}
			}

			~dispatch_active_holder() { finish(); }
		};

		// @brief 平行分派核心：提交 worker 任务、chunk 动态抢占、首个异常传播、worker-assist。
		template <typename E, typename Work>
		void parallel_dispatch_with_source(E& exec, std::size_t n, Work&& work,
			const std::shared_ptr<std::stop_source>& requested_source) {
			if (n == 0) {
				return;
			}
			using traits = executor_traits<std::remove_cvref_t<E>>;
			using work_type = std::decay_t<Work>;
			std::shared_ptr<std::stop_source> source =
				requested_source ? requested_source : std::make_shared<std::stop_source>();
			const std::size_t workers = traits::worker_count(exec);
			if (workers == 0) {
				work(std::size_t{ 0 }, n, source->get_token());
				return;
			}
			const std::size_t chunk = compute_chunk_size(n, workers);
			const std::size_t num_chunks = (n + chunk - 1) / chunk;
			auto ctx = std::make_shared<dispatch_context<work_type>>(
				n, chunk, num_chunks, source, work_type(std::forward<Work>(work)));

			std::size_t submitted = 0;
			const std::size_t submit_count = std::min(workers, num_chunks);
			for (std::size_t i = 0; i < submit_count; ++i) {
				ctx->active_tasks.fetch_add(1, std::memory_order_acq_rel);
				auto holder = std::make_shared<dispatch_active_holder<work_type>>(ctx);
				std::move_only_function<void()> job = [ctx, holder]() noexcept {
					struct finisher {
						std::shared_ptr<dispatch_active_holder<work_type>> h;
						~finisher() { h->finish(); }
					} fin{ holder };
					dispatch_worker_body(ctx);
				};
				if (traits::submit(exec, std::move(job))) {
					++submitted;
				}
				else {
					holder->finish();
					ctx->first_error.capture(std::make_exception_ptr(
						std::runtime_error("executor rejected parallel dispatch work")));
					source->request_stop();
					break;
				}
			}

			if (submitted == 0) {
				// 队列拒绝（例如并发关闭）：在当前线程把剩余 chunk 跑完，避免完成计数悬空。
				for (;;) {
					const std::size_t chunk_index = ctx->cursor.fetch_add(1, std::memory_order_relaxed);
					if (chunk_index >= ctx->num_chunks) {
						break;
					}
					if (source->stop_requested()) {
						ctx->done.count_down();
						continue;
					}
					dispatch_run_chunk(*ctx, chunk_index);
				}
			}

			if (traits::is_worker_of(exec)) {
				// worker 内嵌套 get：帮助当前执行器执行 pending 任务，直到本 dispatch 的 chunk 与任务都完成。
				while (!ctx->done.try_wait()) {
					if (!traits::try_run_one(exec)) {
						ctx->done.wait();
					}
				}
				for (;;) {
					const std::size_t active = ctx->active_tasks.load(std::memory_order_acquire);
					if (active == 0) {
						break;
					}
					if (!traits::try_run_one(exec)) {
						ctx->active_tasks.wait(active, std::memory_order_acquire);
					}
				}
			}
			else {
				ctx->done.wait();

				for (;;) {
					const std::size_t active = ctx->active_tasks.load(std::memory_order_acquire);
					if (active == 0) {
						break;
					}
					ctx->active_tasks.wait(active, std::memory_order_acquire);
				}
			}

			const std::exception_ptr error = ctx->first_error.get();
			if (error) {
				std::rethrow_exception(error);
			}
		}

		// @brief parallel_dispatch 独立入口：内部创建 stop_source。
		template <typename E, typename Work>
		void parallel_dispatch(E& exec, std::size_t n, Work&& work) {
			parallel_dispatch_with_source(exec, n, std::forward<Work>(work), nullptr);
		}

		// @brief 迭代器区间适配：random-access 直接索引；forward 预收集迭代器；input-only 在 get() 时物化。
		template <typename E, typename Range, typename Fn>
		void dispatch_range(E& exec, Range& range, Fn&& fn,
			const std::shared_ptr<std::stop_source>& stop_src) {
			using Iter = std::ranges::iterator_t<Range>;
			if constexpr (std::random_access_iterator<Iter>) {
				auto first = std::ranges::begin(range);
				const auto last = std::ranges::end(range);
				const auto distance = last - first;
				if (distance <= 0) {
					return;
				}
				const std::size_t n = static_cast<std::size_t>(distance);
				auto element_at = [first](std::size_t index) -> decltype(auto) {
					return *(first + static_cast<std::iter_difference_t<Iter>>(index));
				};
				auto work = [&element_at, &fn](std::size_t start, std::size_t stop_index, std::stop_token token) {
					for (std::size_t i = start; i < stop_index; ++i) {
						if (token.stop_requested()) {
							return;
						}
						auto&& element = element_at(i);
						invoke_element(fn, element, token);
					}
				};
				parallel_dispatch_with_source(exec, n, std::move(work), stop_src);
			}
			else if constexpr (std::forward_iterator<Iter>) {
				std::vector<Iter> iterators;
				auto it = std::ranges::begin(range);
				const auto last = std::ranges::end(range);
				for (; it != last; ++it) {
					iterators.push_back(it);
				}
				const std::size_t n = iterators.size();
				if (n == 0) {
					return;
				}
				auto work = [&iterators, &fn](std::size_t start, std::size_t stop_index, std::stop_token token) {
					for (std::size_t i = start; i < stop_index; ++i) {
						if (token.stop_requested()) {
							return;
						}
						auto&& element = *iterators[i];
						invoke_element(fn, element, token);
					}
				};
				parallel_dispatch_with_source(exec, n, std::move(work), stop_src);
			}
			else {
				using Value = std::iter_value_t<Iter>;
				static_assert(std::copy_constructible<Value>,
					"dispatch_range: input-only iterator element must be copy constructible");
				std::vector<Value> elements;
				auto it = std::ranges::begin(range);
				const auto last = std::ranges::end(range);
				for (; it != last; ++it) {
					elements.push_back(*it);
				}
				const std::size_t n = elements.size();
				if (n == 0) {
					return;
				}
				auto work = [&elements, &fn](std::size_t start, std::size_t stop_index, std::stop_token token) {
					for (std::size_t i = start; i < stop_index; ++i) {
						if (token.stop_requested()) {
							return;
						}
						auto& element = elements[i];
						invoke_element(fn, element, token);
					}
				};
				parallel_dispatch_with_source(exec, n, std::move(work), stop_src);
			}
		}

		// @brief 扁平 stop 控制：请求时直接作用于所有叶 source，避免随嵌套增长的递归转发链。
		//   叶 source → 本 control token 的 stop_callback 也由 control 持有，
		//   保证组合器临时对象析构后运行期 stop 传播不断链。
		struct stop_control {
			using stop_link = std::unique_ptr<std::stop_callback<std::move_only_function<void()>>>;

			std::shared_ptr<std::stop_source> token_source;
			std::vector<std::shared_ptr<std::stop_source>> leaves;
			std::vector<stop_link> links;

			explicit stop_control(std::shared_ptr<std::stop_source> source)
				: token_source(std::move(source)) {
				if (token_source) {
					leaves.push_back(token_source);
				}
			}

			stop_control() : token_source(std::make_shared<std::stop_source>()) {}

			[[nodiscard]] std::stop_token token() const noexcept {
				return token_source->get_token();
			}

			// @brief 登记叶 source：可选反向通知（叶停止时停止本 token）。
			void add_leaf(const std::shared_ptr<std::stop_source>& leaf, bool reflect) {
				if (!leaf) {
					return;
				}
				for (const auto& existing : leaves) {
					if (existing == leaf) {
						return;
					}
				}
				leaves.push_back(leaf);
				if (!reflect || leaf == token_source) {
					return;
				}
				const std::stop_token token = leaf->get_token();
				if (token.stop_possible()) {
					std::weak_ptr<std::stop_source> weak = token_source;
					auto callback = std::move_only_function<void()>([weak]() {
						if (auto locked = weak.lock()) {
							locked->request_stop();
						}
					});
					try {
						links.push_back(std::make_unique<std::stop_callback<std::move_only_function<void()>>>(
							token, std::move(callback)));
					}
					catch (...) {
					}
				}
			}

			bool request() noexcept {
				bool triggered = token_source->request_stop();
				for (const auto& leaf : leaves) {
					if (leaf && leaf != token_source) {
						triggered = leaf->request_stop() || triggered;
					}
				}
				return triggered;
			}
		};

		struct stop_combiner;
		template <typename T> struct lazy_state;
		template <typename T> struct coro_task;
		struct lazy_task_factory;

		template <typename T>
		lazy_task<T> adopt_coro_task(coro_task<T> coro, std::shared_ptr<stop_control> stop);

		template <typename T>
		std::shared_ptr<stop_control> task_stop_control(const lazy_task<T>& task);

		template <typename T>
		std::shared_ptr<lazy_state<T>> task_state(const lazy_task<T>& task);

		// @brief 为 then 下游创建独立 stop 控制：使用自身 token_source 并复制上游叶子，不共享整个 control。
		template <typename T>
		std::shared_ptr<stop_control> make_downstream_stop_control(const lazy_task<T>& upstream);

		template <typename U>
		lazy_task<U> wrap_state(std::shared_ptr<lazy_state<U>> state);

		// @brief 延迟动作侵入式节点：排队项全部内嵌在协程 promise / waiter 节点中，
		//   延迟队列只保存头尾指针，恢复/投递/销毁/释放路径 100% 零堆分配且 noexcept。
		struct deferred_resume_action {
			deferred_resume_action* next{ nullptr };
			std::coroutine_handle<> handle{};
		};

		struct deferred_destroy_action {
			deferred_destroy_action* next{ nullptr };
			std::coroutine_handle<> handle{};
		};

		struct deferred_release_action {
			deferred_release_action* next{ nullptr };
			std::shared_ptr<void>* owner{ nullptr };
		};

		// @brief coro_task promise 内嵌的延迟动作节点集合。
		struct coro_deferred_links {
			deferred_resume_action resume;
			deferred_destroy_action destroy;
			deferred_release_action release;
		};

		template <typename Promise>
		inline deferred_resume_action* promise_resume_action(
			std::coroutine_handle<Promise> handle) noexcept {
			if constexpr (requires(Promise& promise) { promise.deferred_links.resume; }) {
				return &handle.promise().deferred_links.resume;
			}
			else {
				return nullptr;
			}
		}

		struct sync_context;

		// @brief 同步驱动上下文：保证同步 get() 链上的 then / 协调续体回到调用线程恢复。
		//   无锁 MPSC 侵入式栈（节点内嵌于 promise / waiter）+ atomic::wait 唤醒；不分配堆内存。
		struct sync_post_node {
			sync_post_node* next{ nullptr };
			std::coroutine_handle<> handle{};
			// 跨线程续体投递时随节点转移的协程帧：目标线程摘取节点后再销毁，
			// 避免帧先于节点消费被销毁导致 UAF。
			std::coroutine_handle<> destroy_after{};
			// 延迟投递队列使用：仅在节点尚未交给目标 sync_context 时非空。
			sync_context* deferred_context{ nullptr };
		};

		struct sync_context {
			std::atomic<sync_post_node*> pending{ nullptr };
			std::atomic<std::uint64_t> progress{ 0 };
			thread_pool* owner_pool{ nullptr };
			// 引用计数：初值 1 代表 get() 的栈上所有者；每个持有 sync_ctx 的协程帧、
			// 挂起等待节点所属帧及域内延迟投递动作为其增加引用，最后使用方释放。
			// get() 返回前等待计数归 1，确保没有任何其他线程仍会触碰栈上的上下文。
			std::atomic<std::size_t> refs{ 1 };

			void add_ref() noexcept {
				refs.fetch_add(1, std::memory_order_acq_rel);
			}

			void release() noexcept {
				if (refs.fetch_sub(1, std::memory_order_acq_rel) == 2) {
					refs.notify_all();
				}
			}

			[[nodiscard]] bool quiescent() const noexcept {
				return refs.load(std::memory_order_acquire) <= 1
					&& pending.load(std::memory_order_acquire) == nullptr;
			}

			void post(sync_post_node* node, std::coroutine_handle<> handle) noexcept {
				if (!node) {
					if (handle) {
						handle.resume();
					}
					return;
				}
				node->handle = handle;
				sync_post_node* old = pending.load(std::memory_order_relaxed);
				do {
					node->next = old;
				} while (!pending.compare_exchange_weak(old, node,
					std::memory_order_release, std::memory_order_relaxed));
				bump();
			}

			void notify_progress() noexcept {
				bump();
			}

			void bump() noexcept {
				progress.fetch_add(1, std::memory_order_acq_rel);
				progress.notify_all();
				if (owner_pool) {
					owner_pool->notify_activity();
				}
			}

			void drain() noexcept {				sync_post_node* list = pending.exchange(nullptr, std::memory_order_acquire);
				if (!list) {
					return;
				}
				// 反转链表以按投递顺序（FIFO）恢复。
				sync_post_node* reversed = nullptr;
				while (list) {
					sync_post_node* next = list->next;
					list->next = reversed;
					reversed = list;
					list = next;
				}
				while (reversed) {
					sync_post_node* next = reversed->next;
					const std::coroutine_handle<> handle = reversed->handle;
					const std::coroutine_handle<> destroy_after = reversed->destroy_after;
					reversed->next = nullptr;
					reversed->handle = {};
					reversed->destroy_after = {};
					if (destroy_after) {
						destroy_after.destroy();
					}
					if (handle) {
						handle.resume();
					}
					reversed = next;
				}
			}
		};

		inline thread_local sync_context* active_sync_context = nullptr;

		// @brief 协程帧对 sync_context 引用的 RAII 守卫：离开作用域时释放。
		struct sync_context_ref_guard {
			sync_context* context{ nullptr };
			explicit sync_context_ref_guard(sync_context* ctx) noexcept : context(ctx) {}
			sync_context_ref_guard(const sync_context_ref_guard&) = delete;
			sync_context_ref_guard& operator=(const sync_context_ref_guard&) = delete;
			~sync_context_ref_guard() {
				if (context) {
					context->release();
				}
			}
		};

		// @brief 异步等待节点：内嵌于 lazy_awaiter / async_event awaiter（随协程帧存活），
		//   使用单原子 phase 握手（0=注册中, 1=已挂起, 2=已认领），无需堆分配与阻塞等待。
		struct async_waiter_node {
			std::coroutine_handle<> handle{};
			sync_context* context{ nullptr };
			async_waiter_node* next{ nullptr };
			std::atomic<unsigned char> phase{ 0 };
			sync_post_node post_node;
			deferred_resume_action resume_action;
		};

		// @brief 协程挂起后执行的动作（恢复/投递/销毁/释放），避免在 await_suspend 内重入，
		//   并通过 trampoline 循环迭代恢复，消除深链递归占栈。

		struct trampoline_coro {
			struct promise_type {
				trampoline_coro get_return_object() noexcept {
					return trampoline_coro{
						std::coroutine_handle<promise_type>::from_promise(*this) };
				}
				std::suspend_always initial_suspend() const noexcept { return {}; }
				std::suspend_always final_suspend() const noexcept { return {}; }
				void return_void() const noexcept {}
				void unhandled_exception() noexcept { std::terminate(); }
			};
			using handle_type = std::coroutine_handle<promise_type>;
			handle_type handle{};
			explicit trampoline_coro(handle_type h) noexcept : handle(h) {}
			trampoline_coro(const trampoline_coro&) = delete;
			trampoline_coro& operator=(const trampoline_coro&) = delete;
		};

		inline thread_local bool t_deferred_destroyed = false;

		struct deferred_runtime {
			bool trampoline_active{ false };
			bool destroying{ false };
			bool draining{ false };
			std::coroutine_handle<> trampoline{};
			deferred_resume_action* resume_head{ nullptr };
			deferred_resume_action* resume_tail{ nullptr };
			sync_post_node* post_head{ nullptr };
			sync_post_node* post_tail{ nullptr };
			deferred_destroy_action* destroy_head{ nullptr };
			deferred_destroy_action* destroy_tail{ nullptr };
			deferred_release_action* release_head{ nullptr };
			deferred_release_action* release_tail{ nullptr };

			~deferred_runtime() {
				t_deferred_destroyed = true;
				if (trampoline) {
					trampoline.destroy();
				}
				while (post_head) {
					sync_post_node* node = post_head;
					post_head = node->next;
					node->next = nullptr;
					if (node->deferred_context) {
						node->deferred_context->release();
						node->deferred_context = nullptr;
					}
				}
				post_tail = nullptr;
				while (release_head) {
					deferred_release_action* action = release_head;
					release_head = action->next;
					action->next = nullptr;
					if (action->owner) {
						std::shared_ptr<void> released = std::move(*action->owner);
						(void)released;
						action->owner = nullptr;
					}
				}
				release_tail = nullptr;
				resume_head = resume_tail = nullptr;
				destroy_head = destroy_tail = nullptr;
			}
		};

		inline deferred_runtime& tls_deferred() noexcept {
			static thread_local deferred_runtime runtime;
			return runtime;
		}

		inline void push_resume(deferred_resume_action& action) noexcept {
			deferred_runtime& runtime = tls_deferred();
			action.next = nullptr;
			if (runtime.resume_tail) {
				runtime.resume_tail->next = &action;
			}
			else {
				runtime.resume_head = &action;
			}
			runtime.resume_tail = &action;
		}

		inline void push_post(sync_post_node& node) noexcept {
			deferred_runtime& runtime = tls_deferred();
			node.next = nullptr;
			if (runtime.post_tail) {
				runtime.post_tail->next = &node;
			}
			else {
				runtime.post_head = &node;
			}
			runtime.post_tail = &node;
		}

		inline void push_destroy(deferred_destroy_action& action) noexcept {
			deferred_runtime& runtime = tls_deferred();
			action.next = nullptr;
			if (runtime.destroy_tail) {
				runtime.destroy_tail->next = &action;
			}
			else {
				runtime.destroy_head = &action;
			}
			runtime.destroy_tail = &action;
		}

		inline void push_release(deferred_release_action& action) noexcept {
			deferred_runtime& runtime = tls_deferred();
			action.next = nullptr;
			if (runtime.release_tail) {
				runtime.release_tail->next = &action;
			}
			else {
				runtime.release_head = &action;
			}
			runtime.release_tail = &action;
		}

		inline trampoline_coro trampoline_main();

		inline std::coroutine_handle<> ensure_trampoline() noexcept {
			deferred_runtime& runtime = tls_deferred();
			if (!runtime.trampoline) {
				trampoline_coro coro = trampoline_main();
				runtime.trampoline = coro.handle;
			}
			return runtime.trampoline;
		}

		inline void drain_destroy_queue() noexcept {
			deferred_runtime& runtime = tls_deferred();
			if (runtime.destroying) {
				return;
			}
			runtime.destroying = true;
			while (runtime.destroy_head) {
				deferred_destroy_action* action = runtime.destroy_head;
				runtime.destroy_head = action->next;
				if (!runtime.destroy_head) {
					runtime.destroy_tail = nullptr;
				}
				action->next = nullptr;
				const std::coroutine_handle<> handle = action->handle;
				action->handle = {};
				if (handle) {
					handle.destroy();
				}
			}
			runtime.destroying = false;
		}

		inline void schedule_resume(deferred_resume_action& action,
			std::coroutine_handle<> handle) noexcept {
			if (handle) {
				action.handle = handle;
				push_resume(action);
			}
		}

		inline void schedule_post(sync_context& context, sync_post_node* node,
			std::coroutine_handle<> handle,
			std::coroutine_handle<> destroy_after = {}) noexcept {
			context.add_ref();
			node->handle = handle;
			node->destroy_after = destroy_after;
			node->deferred_context = &context;
			push_post(*node);
		}

		inline void schedule_notify(sync_context& context, sync_post_node* node) noexcept {
			context.add_ref();
			node->handle = {};
			node->destroy_after = {};
			node->deferred_context = &context;
			push_post(*node);
		}

		inline void schedule_destroy(deferred_destroy_action& action,
			std::coroutine_handle<> handle) noexcept {
			if (handle) {
				action.handle = handle;
				push_destroy(action);
			}
		}

		inline void schedule_release(deferred_release_action& action,
			std::shared_ptr<void>& owner) noexcept {
			if (owner) {
				action.owner = &owner;
				push_release(action);
			}
		}

		// @brief 迭代销毁协程帧：析构共享状态时若持有根帧，压入队列由本线程循环销毁，
		//   避免深链析构递归占栈；延迟排空期间仅入队，交由外层循环在释放阶段之后处理。
		template <typename Promise>
		inline void destroy_coroutine_iteratively(std::coroutine_handle<Promise> handle) noexcept {
			if (!handle) {
				return;
			}
			if (t_deferred_destroyed) {
				handle.destroy();
				return;
			}
			if constexpr (requires(Promise& promise) { promise.deferred_links.destroy; }) {
				deferred_destroy_action& action = handle.promise().deferred_links.destroy;
				action.handle = std::coroutine_handle<>::from_address(handle.address());
				push_destroy(action);
				deferred_runtime& runtime = tls_deferred();
				if (!runtime.draining) {
					drain_destroy_queue();
				}
			}
			else {
				handle.destroy();
			}
		}

		inline void drain_deferred_runtime() noexcept {
			deferred_runtime& runtime = tls_deferred();
			const bool was_draining = runtime.draining;
			runtime.draining = true;
			for (;;) {
				if (runtime.resume_head) {
					deferred_resume_action* list = runtime.resume_head;
					runtime.resume_head = nullptr;
					runtime.resume_tail = nullptr;
					while (list) {
						deferred_resume_action* action = list;
						list = action->next;
						action->next = nullptr;
						const std::coroutine_handle<> handle = action->handle;
						action->handle = {};
						if (handle) {
							handle.resume();
						}
					}
					continue;
				}
				if (runtime.release_head) {
					deferred_release_action* list = runtime.release_head;
					runtime.release_head = nullptr;
					runtime.release_tail = nullptr;
					while (list) {
						deferred_release_action* action = list;
						list = action->next;
						action->next = nullptr;
						std::shared_ptr<void>* owner = action->owner;
						action->owner = nullptr;
						if (owner) {
							std::shared_ptr<void> released = std::move(*owner);
							(void)released;
						}
					}
					continue;
				}
				if (runtime.post_head) {
					sync_post_node* list = runtime.post_head;
					runtime.post_head = nullptr;
					runtime.post_tail = nullptr;
					while (list) {
						sync_post_node* node = list;
						list = node->next;
						node->next = nullptr;
						sync_context* context = node->deferred_context;
						node->deferred_context = nullptr;
						const std::coroutine_handle<> handle = node->handle;
						if (context) {
							if (handle) {
								context->post(node, handle);
							}
							else {
								node->destroy_after = {};
								context->notify_progress();
							}
							context->release();
						}
						else if (handle) {
							handle.resume();
						}
					}
					continue;
				}
				if (runtime.destroy_head) {
					drain_destroy_queue();
					continue;
				}
				break;
			}
			runtime.draining = was_draining;
		}

		inline trampoline_coro trampoline_main() {
			deferred_runtime& runtime = tls_deferred();
			for (;;) {
				runtime.trampoline_active = true;
				drain_deferred_runtime();
				runtime.trampoline_active = false;

				co_await std::suspend_always{};
			}
		}

		inline void flush_deferred_actions() noexcept {
			deferred_runtime& runtime = tls_deferred();
			if (runtime.trampoline_active) {
				return;
			}
			if (!runtime.resume_head && !runtime.post_head
				&& !runtime.destroy_head && !runtime.release_head) {
				return;
			}
			const std::coroutine_handle<> handle = ensure_trampoline();
			handle.resume();
		}

		// @brief 恢复等待者链表：先读齐 next/handle/context 再交换 phase 认领；
		//   prev==0 表示挂起方尚未完成 await_suspend，由其自行 return parent 继续，不阻塞等待。
		inline void resume_waiter_nodes(async_waiter_node* list) noexcept {
			while (list) {
				async_waiter_node* next = list->next;
				const std::coroutine_handle<> handle = list->handle;
				sync_context* context = list->context;
				sync_post_node* post_node = &list->post_node;
				const unsigned char previous = list->phase.exchange(2, std::memory_order_acq_rel);

				if (previous == 1) {
					if (context) {
						schedule_post(*context, post_node, handle);
					}
					else {
						schedule_resume(list->resume_action, handle);
					}
				}
				list = next;
			}
		}

		// @brief 协程 final_suspend awaiter：结果先写入状态，挂起后由延迟队列完成销毁/续体/等待者。
		struct final_awaiter {
			[[nodiscard]] bool await_ready() const noexcept {
				return false;
			}

			template <typename Promise>
			std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept {
				Promise& promise = handle.promise();
				std::coroutine_handle<> continuation = std::exchange(promise.continuation, {});
				deferred_resume_action* continuation_resume = nullptr;
				if constexpr (requires { promise.continuation_resume; }) {
					continuation_resume = std::exchange(promise.continuation_resume, nullptr);
				}
				sync_context* context = nullptr;
				if constexpr (requires { promise.sync_ctx; }) {
					context = std::exchange(promise.sync_ctx, nullptr);
				}
				sync_context_ref_guard context_guard{ context };
				std::shared_ptr<void> self_owner;
				if constexpr (requires { promise.self_owner; }) {
					self_owner = std::exchange(promise.self_owner, {});
				}
				auto* state = promise.state;

				// 仅把结果/异常搬入状态，尚不发布 done。
				promise.finalize();

				if (!state) {
					// 非根协程帧：交还父协程；跨上下文时在挂起后投递回调用线程。
					if (!continuation) {
						return std::noop_coroutine();
					}
					if (context && context != active_sync_context) {
						if constexpr (requires { promise.post_node; }) {
							schedule_post(*context, &promise.post_node, continuation);
							deferred_runtime& runtime = tls_deferred();
							return runtime.trampoline_active
								? std::noop_coroutine()
								: ensure_trampoline();
						}
					}
					return continuation;
				}

				// 根协程：先解除状态对帧的所有权；同上下文时本线程稍后销毁帧，
				// 跨上下文且需投递续体时把帧随 post 节点交给目标线程摘链后销毁。
				state->handle = {};
				const std::coroutine_handle<> frame =
					std::coroutine_handle<>::from_address(handle.address());
				bool frame_handed_off = false;
				if (context && context != active_sync_context && continuation) {
					if constexpr (requires { promise.post_node; }) {
						schedule_post(*context, &promise.post_node, continuation, frame);
						continuation = {};
						frame_handed_off = true;
					}
				}
				if (!frame_handed_off) {
					schedule_destroy(promise.deferred_links.destroy, frame);
					if (context && context != active_sync_context && !continuation) {
						schedule_notify(*context, &promise.post_node);
					}
				}

				// 原子发布 done 并一次性摘取全部等待者。
				async_waiter_node* waiters = state->finish_and_take_waiters();

				// 此后不再访问 state；promise 仅用于内嵌延迟节点（帧在 destroy 阶段才销毁）。
				std::coroutine_handle<> direct_continuation{};
				if (continuation) {
					if (continuation_resume) {
						schedule_resume(*continuation_resume, continuation);
					}
					else {
						direct_continuation = continuation;
					}
				}
				if (waiters) {
					resume_waiter_nodes(waiters);
				}
				if (self_owner) {
					promise.self_owner = std::move(self_owner);
					schedule_release(promise.deferred_links.release, promise.self_owner);
				}

				if (direct_continuation) {
					return direct_continuation;
				}
				deferred_runtime& runtime = tls_deferred();
				return runtime.trampoline_active ? std::noop_coroutine() : ensure_trampoline();
			}

			void await_resume() const noexcept {}
		};

		// @brief 类型擦除前的非 void 惰性求值协程：堆上帧 + 对称转移。
		template <typename T>
		struct coro_task {
			struct promise_type {
				lazy_state<T>* state{ nullptr };
				std::coroutine_handle<> continuation{};
				deferred_resume_action* continuation_resume{ nullptr };
				std::shared_ptr<void> self_owner;
				sync_context* sync_ctx{ nullptr };
				sync_post_node post_node;
				coro_deferred_links deferred_links;
				std::exception_ptr exception;
				std::optional<T> value;

				~promise_type() noexcept {
					if (sync_ctx) {
						sync_ctx->release();
					}
				}

				coro_task get_return_object() {
					return coro_task{ std::coroutine_handle<promise_type>::from_promise(*this) };
				}
				std::suspend_always initial_suspend() const noexcept { return {}; }
				final_awaiter final_suspend() const noexcept { return {}; }
				void return_value(T result) {  value.emplace(std::move(result)); }
				void unhandled_exception() noexcept { exception = std::current_exception(); }
				void finalize() noexcept;
			};

			using handle_type = std::coroutine_handle<promise_type>;
			handle_type handle{};

			coro_task() = default;
			explicit coro_task(handle_type h) noexcept : handle(h) {}
			coro_task(const coro_task&) = delete;
			coro_task& operator=(const coro_task&) = delete;
			coro_task(coro_task&& other) noexcept : handle(std::exchange(other.handle, {})) {}
			coro_task& operator=(coro_task&& other) noexcept {
				if (this != &other) {
					if (handle) {
						handle.destroy();
					}
					handle = std::exchange(other.handle, {});
				}
				return *this;
			}
			~coro_task() {
				if (handle) {
					handle.destroy();
				}
			}

			handle_type release() noexcept { return std::exchange(handle, {}); }
		};

		// @brief void 协程特化。
		template <>
		struct coro_task<void> {
			struct promise_type {
				lazy_state<void>* state{ nullptr };
				std::coroutine_handle<> continuation{};
				deferred_resume_action* continuation_resume{ nullptr };
				std::shared_ptr<void> self_owner;
				sync_context* sync_ctx{ nullptr };
				sync_post_node post_node;
				coro_deferred_links deferred_links;
				std::exception_ptr exception;

				~promise_type() noexcept {
					if (sync_ctx) {
						sync_ctx->release();
					}
				}

				coro_task get_return_object() {
					return coro_task{ std::coroutine_handle<promise_type>::from_promise(*this) };
				}
				std::suspend_always initial_suspend() const noexcept { return {}; }
				final_awaiter final_suspend() const noexcept { return {}; }
				void return_void() const noexcept {}
				void unhandled_exception() noexcept { exception = std::current_exception(); }
				void finalize() noexcept;
			};

			using handle_type = std::coroutine_handle<promise_type>;
			handle_type handle{};

			coro_task() = default;
			explicit coro_task(handle_type h) noexcept : handle(h) {}
			coro_task(const coro_task&) = delete;
			coro_task& operator=(const coro_task&) = delete;
			coro_task(coro_task&& other) noexcept : handle(std::exchange(other.handle, {})) {}
			coro_task& operator=(coro_task&& other) noexcept {
				if (this != &other) {
					if (handle) {
						handle.destroy();
					}
					handle = std::exchange(other.handle, {});
				}
				return *this;
			}
			~coro_task() {
				if (handle) {
					handle.destroy();
				}
			}

			handle_type release() noexcept { return std::exchange(handle, {}); }
		};

		// @brief 内部协程任务 awaiter：把 coro_task 作为子协程对称转移等待。
		template <typename T>
		struct coro_task_awaiter {
			typename coro_task<T>::handle_type handle{};

			[[nodiscard]] bool await_ready() const noexcept {
				return !handle || handle.done();
			}

			template <typename Promise>
			std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> parent) noexcept {
				if constexpr (requires(Promise& p) { p.sync_ctx; }) {
					sync_context* context = parent.promise().sync_ctx;
					if (context) {
						context->add_ref();
					}
					handle.promise().sync_ctx = context;
				}
				handle.promise().continuation = parent;
				handle.promise().continuation_resume = promise_resume_action(parent);
				return handle;
			}

			T await_resume() {
				auto& promise = handle.promise();
				if (promise.exception) {
					std::exception_ptr failure = promise.exception;
					std::rethrow_exception(failure);
				}
				if constexpr (!std::is_void_v<T>) {
					return std::move(*promise.value);
				}
			}
		};

		template <typename T>
		coro_task_awaiter<T> operator co_await(coro_task<T>&& task) noexcept {
			return coro_task_awaiter<T>{ task.handle };
		}

		// @brief 任务共享状态：单原子状态字（idle/running/带等待链的 running/done）
		//   + 缓存结果/异常 + 根协程帧 + 扁平 stop 控制。
		template <typename T>
		struct lazy_state {
			static constexpr std::uintptr_t kIdle = 0;
			static constexpr std::uintptr_t kRunning = 1;
			static constexpr std::uintptr_t kDone = 2;

			std::atomic<std::uintptr_t> word{ kIdle };
			typename coro_task<T>::handle_type handle{};
			std::optional<T> value;
			std::exception_ptr error;
			std::shared_ptr<stop_control> stop;

			~lazy_state() {
				if (handle) {
					const auto h = handle;
					handle = {};
					destroy_coroutine_iteratively(h);
				}
			}

			[[nodiscard]] bool is_done() const noexcept {
				return word.load(std::memory_order_acquire) == kDone;
			}

			// @brief 挂起等待完成（无同步上下文时）。
			void wait_done() const noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				while (w != kDone) {
					word.wait(w, std::memory_order_acquire);
					w = word.load(std::memory_order_acquire);
				}
			}

			// @brief 结果/异常已全部搬入状态，尚未发布 done。
			void store_result(std::exception_ptr failure, std::optional<T>&& result) noexcept {
				if (failure) {
					error = std::move(failure);
				}
				else {
					try {
						value.emplace(std::move(*result));
					}
					catch (...) {
						error = std::current_exception();
					}
				}
			}

			// @brief 原子发布 done 并摘取全部等待者链（低位 1 标记 running 链表头）。
			async_waiter_node* finish_and_take_waiters() noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				for (;;) {
					async_waiter_node* head = nullptr;
					if (w != kRunning && w != kIdle && w != kDone) {
						head = reinterpret_cast<async_waiter_node*>(w & ~std::uintptr_t(1));
					}
					if (word.compare_exchange_weak(w, kDone,
							std::memory_order_acq_rel, std::memory_order_acquire)) {
						word.notify_all();
						return head;
					}
				}
			}

			// @brief 注册等待节点：若已完成返回 false（调用方直接继续，不挂起）。
			bool push_waiter(async_waiter_node* node) noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				for (;;) {
					if (w == kDone) {
						return false;
					}
					async_waiter_node* head = nullptr;
					if (w != kRunning && w != kIdle) {
						head = reinterpret_cast<async_waiter_node*>(w & ~std::uintptr_t(1));
					}
					node->next = head;
					const std::uintptr_t next_word = reinterpret_cast<std::uintptr_t>(node) | 1;
					if (word.compare_exchange_weak(w, next_word,
							std::memory_order_acq_rel, std::memory_order_acquire)) {
						return true;
					}
				}
			}
		};

		template <>
		struct lazy_state<void> {
			static constexpr std::uintptr_t kIdle = 0;
			static constexpr std::uintptr_t kRunning = 1;
			static constexpr std::uintptr_t kDone = 2;

			std::atomic<std::uintptr_t> word{ kIdle };
			coro_task<void>::handle_type handle{};
			std::exception_ptr error;
			std::shared_ptr<stop_control> stop;

			~lazy_state() {
				if (handle) {
					const auto h = handle;
					handle = {};
					destroy_coroutine_iteratively(h);
				}
			}

			[[nodiscard]] bool is_done() const noexcept {
				return word.load(std::memory_order_acquire) == kDone;
			}

			void wait_done() const noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				while (w != kDone) {
					word.wait(w, std::memory_order_acquire);
					w = word.load(std::memory_order_acquire);
				}
			}

			void store_result(std::exception_ptr failure) noexcept {
				if (failure) {
					error = std::move(failure);
				}
			}

			async_waiter_node* finish_and_take_waiters() noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				for (;;) {
					async_waiter_node* head = nullptr;
					if (w != kRunning && w != kIdle && w != kDone) {
						head = reinterpret_cast<async_waiter_node*>(w & ~std::uintptr_t(1));
					}
					if (word.compare_exchange_weak(w, kDone,
							std::memory_order_acq_rel, std::memory_order_acquire)) {
						word.notify_all();
						return head;
					}
				}
			}

			bool push_waiter(async_waiter_node* node) noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				for (;;) {
					if (w == kDone) {
						return false;
					}
					async_waiter_node* head = nullptr;
					if (w != kRunning && w != kIdle) {
						head = reinterpret_cast<async_waiter_node*>(w & ~std::uintptr_t(1));
					}
					node->next = head;
					const std::uintptr_t next_word = reinterpret_cast<std::uintptr_t>(node) | 1;
					if (word.compare_exchange_weak(w, next_word,
							std::memory_order_acq_rel, std::memory_order_acquire)) {
						return true;
					}
				}
			}
		};

		template <typename T>
		void coro_task<T>::promise_type::finalize() noexcept {
			if (state) {
				state->store_result(exception, std::move(value));
			}
		}

		inline void coro_task<void>::promise_type::finalize() noexcept {
			if (state) {
				state->store_result(exception);
			}
		}

		// @brief 无协程帧的信号状态完成：原子发布 done 并恢复所有异步等待协程。
		inline void signal_gate_state(lazy_state<void>& state) noexcept {
			async_waiter_node* waiters = state.finish_and_take_waiters();
			if (waiters) {
				resume_waiter_nodes(waiters);
			}
			flush_deferred_actions();
		}

		// @brief 等待任务完成；若当前线程属于线程池，等待期间协助执行队列任务，避免 worker 空等。
		//   use_context 为 true 时消费同步上下文队列中的跨线程续体，并在当前（调用）线程恢复它们。
		template <typename State>
		void wait_state_done(State& state, bool use_context = false) noexcept {
			for (;;) {
				sync_context* context = use_context ? active_sync_context : nullptr;
				if (context) {
					context->drain();
				}
				if (state.is_done()) {
					return;
				}
				thread_pool* pool = thread_pool::current();
				if (pool && pool->try_run_one()) {
					continue;
				}
				if (context) {
					const std::uint64_t progress = context->progress.load(std::memory_order_acquire);
					if (context->pending.load(std::memory_order_acquire) != nullptr
						|| context->progress.load(std::memory_order_acquire) != progress
						|| state.is_done()) {
						continue;
					}
					if (pool) {
						const std::uint64_t epoch = pool->activity_epoch();
						if (context->pending.load(std::memory_order_acquire) != nullptr
							|| context->progress.load(std::memory_order_acquire) != progress
							|| state.is_done()) {
							continue;
						}
						if (pool->try_run_one()) {
							continue;
						}
						pool->wait_activity(epoch);
						continue;
					}
					context->progress.wait(progress, std::memory_order_acquire);
					continue;
				}
				state.wait_done();
				return;
			}
		}

		// @brief 等待同步上下文进入静默：get() 返回前消费完所有跨线程投递的续体，
		//   并等待所有仍持有该栈上上下文引用的协程帧/延迟动作完成最后一次访问。
		inline void wait_context_quiescent(sync_context& context) noexcept {
			for (;;) {
				context.drain();
				if (context.quiescent()) {
					return;
				}
				if (context.pending.load(std::memory_order_acquire) != nullptr) {
					continue;
				}
				const std::size_t observed = context.refs.load(std::memory_order_acquire);
				if (observed <= 1) {
					continue;
				}
				context.refs.wait(observed, std::memory_order_acquire);
			}
		}

		// @brief 子任务 awaiter：空闲时对称转移到子协程；运行中以内嵌节点异步挂起并注册恢复。
		template <typename T>
		struct lazy_awaiter {
			std::shared_ptr<lazy_state<T>> state;
			bool inline_start{ false };
			async_waiter_node node;

			explicit lazy_awaiter(std::shared_ptr<lazy_state<T>> s) noexcept
				: state(std::move(s)) {
			}
			lazy_awaiter(const lazy_awaiter&) = delete;
			lazy_awaiter& operator=(const lazy_awaiter&) = delete;
			lazy_awaiter(lazy_awaiter&& other) noexcept
				: state(std::move(other.state)), inline_start(other.inline_start) {
			}

			bool await_ready() {
				std::uintptr_t w = state->word.load(std::memory_order_acquire);
				for (;;) {
					if (w == lazy_state<T>::kDone) {
						return true;
					}
					if (w == lazy_state<T>::kIdle) {
						if (state->word.compare_exchange_weak(w, lazy_state<T>::kRunning,
								std::memory_order_acq_rel, std::memory_order_acquire)) {
							inline_start = true;
							return false;
						}
						continue;
					}
					inline_start = false;
					return false;
				}
			}

			template <typename Promise>
			std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> parent) noexcept {
				sync_context* context = nullptr;
				if constexpr (requires(Promise& promise) { promise.sync_ctx; }) {
					context = parent.promise().sync_ctx;
				}
				if (inline_start) {
					if (context) {
						context->add_ref();
					}
					state->handle.promise().sync_ctx = context;
					state->handle.promise().continuation = parent;
					deferred_resume_action* parent_resume = promise_resume_action(parent);
					if (parent_resume == nullptr) {
						node.handle = parent;
						parent_resume = &node.resume_action;
					}
					state->handle.promise().continuation_resume = parent_resume;

					return state->handle;
				}
				node.handle = parent;
				node.context = context;
				node.phase.store(0, std::memory_order_release);
				if (!state->push_waiter(&node)) {
					return parent;
				}
				unsigned char expected = 0;
				if (node.phase.compare_exchange_strong(expected, 1,
						std::memory_order_acq_rel, std::memory_order_acquire)) {
					return std::noop_coroutine();
				}

				return parent;
			}

			T await_resume() {
				if (state->error) {
					const std::exception_ptr failure = state->error;
					std::rethrow_exception(failure);
				}
				return *state->value;
			}
		};

		template <>
		struct lazy_awaiter<void> {
			std::shared_ptr<lazy_state<void>> state;
			bool inline_start{ false };
			async_waiter_node node;

			explicit lazy_awaiter(std::shared_ptr<lazy_state<void>> s) noexcept
				: state(std::move(s)) {
			}
			lazy_awaiter(const lazy_awaiter&) = delete;
			lazy_awaiter& operator=(const lazy_awaiter&) = delete;
			lazy_awaiter(lazy_awaiter&& other) noexcept
				: state(std::move(other.state)), inline_start(other.inline_start) {
			}

			bool await_ready() {
				std::uintptr_t w = state->word.load(std::memory_order_acquire);
				for (;;) {
					if (w == lazy_state<void>::kDone) {
						return true;
					}
					if (w == lazy_state<void>::kIdle) {
						if (state->word.compare_exchange_weak(w, lazy_state<void>::kRunning,
								std::memory_order_acq_rel, std::memory_order_acquire)) {
							inline_start = true;
							return false;
						}
						continue;
					}
					inline_start = false;
					return false;
				}
			}

			template <typename Promise>
			std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> parent) noexcept {
				sync_context* context = nullptr;
				if constexpr (requires(Promise& promise) { promise.sync_ctx; }) {
					context = parent.promise().sync_ctx;
				}
				if (inline_start) {
					if (context) {
						context->add_ref();
					}
					state->handle.promise().sync_ctx = context;
					state->handle.promise().continuation = parent;
					deferred_resume_action* parent_resume = promise_resume_action(parent);
					if (parent_resume == nullptr) {
						node.handle = parent;
						parent_resume = &node.resume_action;
					}
					state->handle.promise().continuation_resume = parent_resume;

					return state->handle;
				}
				node.handle = parent;
				node.context = context;
				node.phase.store(0, std::memory_order_release);
				if (!state->push_waiter(&node)) {
					return parent;
				}
				unsigned char expected = 0;
				if (node.phase.compare_exchange_strong(expected, 1,
						std::memory_order_acq_rel, std::memory_order_acquire)) {
					return std::noop_coroutine();
				}

				return parent;
			}

			void await_resume() {
				if (state->error) {
					const std::exception_ptr failure = state->error;
					std::rethrow_exception(failure);
				}
			}
		};

		// @brief 叶子协程：把普通可调用对象包装成堆上协程帧。
		template <typename T, typename Fn>
		coro_task<T> make_leaf_coro(Fn fn) {
			co_return std::invoke(fn);
		}

		template <typename Fn>
		coro_task<void> make_leaf_coro_void(Fn fn) {
			fn();

			co_return;
		}

		template <typename T, typename Fn>
		std::shared_ptr<lazy_state<T>> make_task_state(Fn&& fn, std::shared_ptr<stop_control> stop) {
			auto state = std::make_shared<lazy_state<T>>();

			state->stop = std::move(stop);
			auto coro = [&] {
				if constexpr (std::is_void_v<T>) {
					return make_leaf_coro_void(std::forward<Fn>(fn));
				}
				else {
					return make_leaf_coro<T>(std::forward<Fn>(fn));
				}
			}();
			auto handle = coro.release();
			handle.promise().state = state.get();
			state->handle = handle;
			return state;
		}

		struct lazy_task_factory {
			template <typename T, typename Fn>
			static lazy_task<T> make(Fn&& fn, std::shared_ptr<stop_control> stop);
		};

		template <typename X, typename U, typename Fn>
		lazy_task<U> make_then_task(lazy_task<X> upstream, Fn fn);

		template <typename Fn>
		lazy_task<std::invoke_result_t<Fn&>> make_then_task_void(lazy_task<void> upstream, Fn fn);
	}

	// @brief 惰性任务：首次 get() 求值并缓存结果；拷贝共享同一内部状态。
	//   then 链使用堆上协程帧 + 对称转移，任意深度调用栈保持 O(1)。
	export template <typename T>
	class lazy_task {
	public:
		using value_type = T;

	private:
		static_assert(std::copy_constructible<T>,
			"lazy_task<T>: T must be copy constructible (get() returns a cached copy)");

		std::shared_ptr<detail::lazy_state<T>> state_;

		explicit lazy_task(std::shared_ptr<detail::lazy_state<T>> state)
			: state_(std::move(state)) {
		}

		friend struct detail::lazy_task_factory;
		template <typename U>
		friend std::shared_ptr<detail::stop_control> detail::task_stop_control(const lazy_task<U>& task);
		template <typename U>
		friend std::shared_ptr<detail::lazy_state<U>> detail::task_state(const lazy_task<U>& task);
		friend struct detail::stop_combiner;
		template <typename U>
		friend lazy_task<U> detail::wrap_state(std::shared_ptr<detail::lazy_state<U>> state);

		template <typename X, typename U, typename Fn>
		friend lazy_task<U> detail::make_then_task(lazy_task<X> upstream, Fn fn);

	public:
		// @brief 包装惰性函数；构造时不执行，首次 get() 时执行并缓存结果。
		template <typename Fn>
			requires std::invocable<Fn&> && std::same_as<std::invoke_result_t<Fn&>, T>
		explicit lazy_task(Fn&& fn)
			: state_(detail::make_task_state<T>(std::forward<Fn>(fn), nullptr)) {
		}

		lazy_task(const lazy_task&) = default;
		lazy_task& operator=(const lazy_task&) = default;
		lazy_task(lazy_task&&) noexcept = default;
		lazy_task& operator=(lazy_task&&) noexcept = default;

		// @brief 首次执行并缓存；并发安全且只执行一次，后续返回同一结果的副本。
		T get() {
			aver::verify(state_ != nullptr, "lazy_task: get() called on an invalid (moved-from) task");
			detail::lazy_state<T>& state = *state_;
			for (;;) {
				if (state.is_done()) {
					if (state.error) {
						const std::exception_ptr failure = state.error;
						std::rethrow_exception(failure);
					}
					return *state.value;
				}
				std::uintptr_t w = state.word.load(std::memory_order_acquire);
				if (w == detail::lazy_state<T>::kIdle) {
					if (state.word.compare_exchange_weak(w, detail::lazy_state<T>::kRunning,
							std::memory_order_acq_rel, std::memory_order_acquire)) {
						break;
					}
					continue;
				}
				detail::wait_state_done(state, false);
			}
			if (state.handle) {
				detail::sync_context local_context;
				local_context.owner_pool = thread_pool::current();
				detail::sync_context* const previous_context = detail::active_sync_context;
				detail::active_sync_context = &local_context;
				local_context.add_ref();
				state.handle.promise().sync_ctx = &local_context;
				state.handle.resume();
				detail::wait_state_done(state, true);
				detail::wait_context_quiescent(local_context);
				detail::active_sync_context = previous_context;
			}
			else {
				detail::wait_state_done(state, false);
			}
			if (state.error) {
				const std::exception_ptr failure = state.error;
				std::rethrow_exception(failure);
			}
			return *state.value;
		}

		[[nodiscard]] bool valid() const noexcept { return static_cast<bool>(state_); }

		// @brief 非阻塞查询：仅当 get() 已成功完成（或缓存了异常）时返回 true；执行中返回 false。
		[[nodiscard]] bool ready() const noexcept {
			return state_ && state_->is_done();
		}

		// @brief 链式组合：上游以 co_await 挂起/对称转移的方式驱动，闭包不嵌套。
		template <typename Fn>
		requires std::invocable<Fn&, T> &&
		         (std::is_void_v<std::invoke_result_t<Fn&, T>> ||
		          std::copy_constructible<std::invoke_result_t<Fn&, T>>)
		auto then(Fn&& fn) -> lazy_task<std::invoke_result_t<Fn&, T>> {
			return detail::make_then_task<T, std::invoke_result_t<Fn&, T>>(
				*this, std::forward<Fn>(fn));
		}

		// @brief 若内部持 stop_source 则触发并返回 true；否则返回 false。
		bool request_stop() noexcept {
			if (!state_ || !state_->stop) {
				return false;
			}
			try {
				return state_->stop->request();
			}
			catch (...) {
				return false;
			}
		}

		[[nodiscard]] std::stop_token get_stop_token() const noexcept {
			if (!state_ || !state_->stop) {
				return std::stop_token{};
			}
			return state_->stop->token();
		}

		[[nodiscard]] detail::lazy_awaiter<T> operator co_await() const noexcept {
			return detail::lazy_awaiter<T>{ state_ };
		}
	};

	// @brief void 特化：get() 与 wait() 等价；同样缓存完成状态与异常。
	template <>
	class lazy_task<void> {
	public:
		using value_type = void;

	private:
		std::shared_ptr<detail::lazy_state<void>> state_;

		explicit lazy_task(std::shared_ptr<detail::lazy_state<void>> state)
			: state_(std::move(state)) {
		}

		friend struct detail::lazy_task_factory;
		template <typename U>
		friend std::shared_ptr<detail::stop_control> detail::task_stop_control(const lazy_task<U>& task);
		template <typename U>
		friend std::shared_ptr<detail::lazy_state<U>> detail::task_state(const lazy_task<U>& task);
		friend struct detail::stop_combiner;
		template <typename U>
		friend lazy_task<U> detail::wrap_state(std::shared_ptr<detail::lazy_state<U>> state);

		template <typename Fn>
		friend lazy_task<std::invoke_result_t<Fn&>> detail::make_then_task_void(lazy_task<void> upstream, Fn fn);

	public:
		template <typename Fn>
			requires std::invocable<Fn&> && std::same_as<std::invoke_result_t<Fn&>, void>
		explicit lazy_task(Fn&& fn)
			: state_(detail::make_task_state<void>(std::forward<Fn>(fn), nullptr)) {
		}

		lazy_task(const lazy_task&) = default;
		lazy_task& operator=(const lazy_task&) = default;
		lazy_task(lazy_task&&) noexcept = default;
		lazy_task& operator=(lazy_task&&) noexcept = default;

		void get() {
			aver::verify(state_ != nullptr, "lazy_task: get() called on an invalid (moved-from) task");
			detail::lazy_state<void>& state = *state_;
			for (;;) {
				if (state.is_done()) {
					if (state.error) {
						const std::exception_ptr failure = state.error;
						std::rethrow_exception(failure);
					}
					return;
				}
				std::uintptr_t w = state.word.load(std::memory_order_acquire);
				if (w == detail::lazy_state<void>::kIdle) {
					if (state.word.compare_exchange_weak(w, detail::lazy_state<void>::kRunning,
							std::memory_order_acq_rel, std::memory_order_acquire)) {
						break;
					}
					continue;
				}
				detail::wait_state_done(state, false);
			}
			if (state.handle) {
				detail::sync_context local_context;
				local_context.owner_pool = thread_pool::current();
				detail::sync_context* const previous_context = detail::active_sync_context;
				detail::active_sync_context = &local_context;
				local_context.add_ref();
				state.handle.promise().sync_ctx = &local_context;
				state.handle.resume();
				detail::wait_state_done(state, true);
				detail::wait_context_quiescent(local_context);
				detail::active_sync_context = previous_context;
			}
			else {
				detail::wait_state_done(state, false);
			}
			if (state.error) {
				const std::exception_ptr failure = state.error;
				std::rethrow_exception(failure);
			}
		}

		// @brief 等价 get()，不额外求值。
		void wait() { get(); }

		[[nodiscard]] bool valid() const noexcept { return static_cast<bool>(state_); }

		[[nodiscard]] bool ready() const noexcept {
			return state_ && state_->is_done();
		}

		template <typename Fn>
		requires std::invocable<Fn&> &&
		         (std::is_void_v<std::invoke_result_t<Fn&>> ||
		          std::copy_constructible<std::invoke_result_t<Fn&>>)
		auto then(Fn&& fn) -> lazy_task<std::invoke_result_t<Fn&>> {
			return detail::make_then_task_void(*this, std::forward<Fn>(fn));
		}

		bool request_stop() noexcept {
			if (!state_ || !state_->stop) {
				return false;
			}
			try {
				return state_->stop->request();
			}
			catch (...) {
				return false;
			}
		}

		[[nodiscard]] std::stop_token get_stop_token() const noexcept {
			if (!state_ || !state_->stop) {
				return std::stop_token{};
			}
			return state_->stop->token();
		}

		[[nodiscard]] detail::lazy_awaiter<void> operator co_await() const noexcept {
			return detail::lazy_awaiter<void>{ state_ };
		}
	};

	namespace detail {
		template <typename U>
		lazy_task<U> wrap_state(std::shared_ptr<lazy_state<U>> state) {
			return lazy_task<U>(std::move(state));
		}

		template <typename T>
		std::shared_ptr<stop_control> task_stop_control(const lazy_task<T>& task) {
			return task.state_ ? task.state_->stop : nullptr;
		}

		template <typename T>
		std::shared_ptr<lazy_state<T>> task_state(const lazy_task<T>& task) {
			return task.state_;
		}

		template <typename T, typename Fn>
		lazy_task<T> lazy_task_factory::make(Fn&& fn, std::shared_ptr<stop_control> stop) {
			return wrap_state<T>(make_task_state<T>(std::forward<Fn>(fn), std::move(stop)));
		}

		// @brief 局部开销小的离开作用域守卫（异常路径也执行清理）。
		template <typename Fn>
		struct scope_exit {
			Fn fn;
			explicit scope_exit(Fn&& action) noexcept : fn(std::forward<Fn>(action)) {}
			scope_exit(const scope_exit&) = delete;
			scope_exit& operator=(const scope_exit&) = delete;
			~scope_exit() { fn(); }
		};
		template <typename Fn>
		scope_exit(Fn) -> scope_exit<Fn>;

		// @brief 非 void 上游 + 非 void 结果：co_await 对称转移，不递归 get()。
		//   以 optional 持有上游，无论正常还是异常退出都立即释放，使深链构造/析构均为 O(1) 栈。
		template <typename T, typename U, typename Fn>
		coro_task<U> make_then_coro(std::optional<lazy_task<T>> upstream, Fn fn) {
			scope_exit reset_upstream{ [&upstream]() noexcept { upstream.reset(); } };
			T value = co_await *upstream;

			upstream.reset();
			co_return std::invoke(fn, std::move(value));
		}

		template <typename T, typename Fn>
		requires std::is_void_v<std::invoke_result_t<Fn&, T>>
		coro_task<void> make_then_coro(std::optional<lazy_task<T>> upstream, Fn fn) {
			scope_exit reset_upstream{ [&upstream]() noexcept { upstream.reset(); } };
			T value = co_await *upstream;
			upstream.reset();
			std::invoke(fn, std::move(value));
			co_return;
		}

		template <typename Fn>
		requires (!std::is_void_v<std::invoke_result_t<Fn&>>)
		coro_task<std::invoke_result_t<Fn&>> make_then_coro_void(
			std::optional<lazy_task<void>> upstream, Fn fn) {
			scope_exit reset_upstream{ [&upstream]() noexcept { upstream.reset(); } };
			co_await *upstream;
			upstream.reset();
			co_return std::invoke(fn);
		}

		template <typename Fn>
		requires std::is_void_v<std::invoke_result_t<Fn&>>
		coro_task<void> make_then_coro_void(
			std::optional<lazy_task<void>> upstream, Fn fn) {
			scope_exit reset_upstream{ [&upstream]() noexcept { upstream.reset(); } };
			co_await *upstream;
			upstream.reset();
			std::invoke(fn);
			co_return;
		}

		template <typename T, typename U, typename Fn>
		lazy_task<U> make_then_task(lazy_task<T> upstream, Fn fn) {
			auto state = std::make_shared<lazy_state<U>>();

			state->stop = make_downstream_stop_control(upstream);
			std::optional<lazy_task<T>> upstream_holder{ std::move(upstream) };
			auto coro = [&] {
				if constexpr (std::is_void_v<U>) {
					return make_then_coro<T, Fn>(std::move(upstream_holder), std::move(fn));
				}
				else {
					return make_then_coro<T, U, Fn>(std::move(upstream_holder), std::move(fn));
				}
			}();
			auto handle = coro.release();
			handle.promise().state = state.get();
			state->handle = handle;
			return wrap_state<U>(std::move(state));
		}

		template <typename Fn>
		lazy_task<std::invoke_result_t<Fn&>> make_then_task_void(lazy_task<void> upstream, Fn fn) {
			using U = std::invoke_result_t<Fn&>;
			auto state = std::make_shared<lazy_state<U>>();

			state->stop = make_downstream_stop_control(upstream);
			auto coro = make_then_coro_void(
				std::optional<lazy_task<void>>{ std::move(upstream) }, std::move(fn));
			auto handle = coro.release();
			handle.promise().state = state.get();
			state->handle = handle;
			return wrap_state<U>(std::move(state));
		}

		// @brief 为任务附加独立 stop_source 的 token/stop 控制。
		template <typename T, typename Body>
		lazy_task<T> make_stop_task(Body&& body, const std::shared_ptr<std::stop_source>& source) {
			auto control = std::make_shared<stop_control>(source);
			return lazy_task_factory::make<T>(std::forward<Body>(body), std::move(control));
		}

		// @brief 组合多个上游 stop_token：叶 source 扁平收集，请求链深度恒为 1。
		//   反向回调链由 control 自身持有，不随 combiner 析构断链。
		struct stop_combiner {
			std::shared_ptr<stop_control> control{ std::make_shared<stop_control>() };

			void add_leaf(const std::shared_ptr<std::stop_source>& leaf) {
				control->add_leaf(leaf, true);
			}

			template <typename Task>
			void add(Task task) {
				if (!task.state_ || !task.state_->stop) {
					return;
				}
				std::vector<std::shared_ptr<std::stop_source>> leaves = task.state_->stop->leaves;
				for (const auto& leaf : leaves) {
					add_leaf(leaf);
				}
			}

			[[nodiscard]] std::stop_token token() const noexcept {
				return control->token();
			}

			bool request() noexcept {
				try {
					return control->request();
				}
				catch (...) {
					return false;
				}
			}
		};

		template <typename T>
		struct is_lazy_task : std::false_type {};
		template <typename T>
		struct is_lazy_task<lazy_task<T>> : std::true_type {};
		template <typename T>
		inline constexpr bool is_lazy_task_v = is_lazy_task<std::decay_t<T>>::value;

		template <typename T, bool = is_lazy_task_v<T>>
		struct task_value {
			using type = void;
		};
		template <typename T>
		struct task_value<T, true> {
			using type = typename std::decay_t<T>::value_type;
		};
		template <typename T>
		using task_value_t = typename task_value<T>::type;

		template <typename T>
		struct nonvoid_slot {
			using type = std::tuple<T>;
		};
		template <>
		struct nonvoid_slot<void> {
			using type = std::tuple<>;
		};
		template <typename... Ts>
		using nonvoid_tuple_t =
			decltype(std::tuple_cat(std::declval<typename nonvoid_slot<Ts>::type>()...));

		template <typename... Tasks>
		struct when_all_result {
			static constexpr bool all_void =
				(std::is_void_v<task_value_t<Tasks>> && ...);
			using tuple_type = nonvoid_tuple_t<task_value_t<Tasks>...>;
			using type = std::conditional_t<all_void, void, tuple_type>;
		};

		template <typename T>
		using variant_alt_t = std::conditional_t<std::is_void_v<T>, std::monostate, T>;

		template <typename... Tasks>
		struct when_any_result {
			static constexpr bool all_void =
				(std::is_void_v<task_value_t<Tasks>> && ...);
			using variant_type = std::variant<std::monostate, variant_alt_t<task_value_t<Tasks>>...>;
			using type = std::conditional_t<all_void, std::size_t, variant_type>;
		};

		template <typename T>
		struct result_box {
			using value_type = T;
			std::optional<T> value;
			std::exception_ptr error;
		};
		template <>
		struct result_box<void> {
			using value_type = void;
			std::exception_ptr error;
		};

		template <typename T>
		auto take_result(result_box<T>& box) {
			if constexpr (std::is_void_v<T>) {
				return std::tuple<>{};
			}
			else {
				return std::tuple<T>(std::move(*box.value));
			}
		}

		template <typename Boxes, std::size_t... Is>
		auto collect_results(Boxes& boxes, std::index_sequence<Is...>) {
			return std::tuple_cat(take_result(std::get<Is>(boxes))...);
		}

		// @brief 组合子使用的线程池：worker 内复用当前池，否则使用共享默认池（不再起裸 std::thread）。
		//   默认池至少 2 个 worker，避免 when_any / 并发组合子退化为单线程串行。
		inline thread_pool& default_combinator_pool() {
			auto min_workers = []() -> std::size_t {
				const unsigned hc = std::thread::hardware_concurrency();
				return hc < 2 ? std::size_t{ 2 } : static_cast<std::size_t>(hc);
			};
			static thread_pool pool(min_workers());
			return pool;
		}

		inline thread_pool& combinator_pool() {
			if (thread_pool* current = thread_pool::current()) {
				return *current;
			}
			return default_combinator_pool();
		}

		inline constexpr std::size_t kNoWinner = static_cast<std::size_t>(-1);

		template <typename Result>
		struct any_shared_state {
			std::atomic<std::size_t> winner{ kNoWinner };
			std::optional<Result> result;
			std::exception_ptr error;
		};

		template <bool IsAll, typename E, typename Adaptor>
		lazy_task<bool> make_quantifier_task(Adaptor adaptor, E& exec) {
			using traits = executor_traits<std::remove_cvref_t<E>>;
			auto source = std::make_shared<std::stop_source>();
			auto result = std::make_shared<std::atomic<bool>>(IsAll);
			auto body = [adaptor = std::move(adaptor), exec = &exec, source,
				result]() mutable -> bool {
				if (traits::stop_requested(*exec)) {
					throw std::runtime_error("executor: stopped before dispatch");
				}
				dispatch_range(*exec, adaptor.range,
					[&pred = adaptor.pred, result, source](auto& element, std::stop_token token) {
						constexpr bool short_value = !IsAll;
						if (result->load(std::memory_order_relaxed) == short_value) {
							return;
						}
						const bool value = static_cast<bool>(invoke_element(pred, element, token));
						if constexpr (IsAll) {
							if (!value) {
								result->store(false, std::memory_order_relaxed);
								source->request_stop();
							}
						}
						else {
							if (value) {
								result->store(true, std::memory_order_relaxed);
								source->request_stop();
							}
						}
					}, source);
				return result->load(std::memory_order_relaxed);
			};
			return make_stop_task<bool>(std::move(body), std::move(source));
		}

		// @brief 构造包含指定上游 stop 叶子的组合器。
		template <typename Task>
		std::shared_ptr<stop_combiner> make_stop_combiner_for(const Task& task) {
			auto combiner = std::make_shared<stop_combiner>();
			combiner->add(task);
			return combiner;
		}

		template <typename T>
		std::shared_ptr<stop_control> make_downstream_stop_control(const lazy_task<T>& upstream) {
			// 独立 token_source + 复制上游叶子：下游 A 停止只转发到上游叶子，不影响兄弟下游的 token。
			auto control = std::make_shared<stop_control>();
			const std::shared_ptr<stop_control> upstream_control = task_stop_control(upstream);
			if (upstream_control) {
				for (const auto& leaf : upstream_control->leaves) {
					control->add_leaf(leaf, false);
				}
			}
			return control;
		}

		// @brief 单等待者异步事件：内嵌节点 + 单原子状态字握手，供组合子 co_await 挂起而不阻塞线程。
		class async_event {
		public:
			static constexpr std::uintptr_t kPending = 0;
			static constexpr std::uintptr_t kSignaled = 2;

			struct awaiter {
				async_event* event;
				async_waiter_node node;

				explicit awaiter(async_event& target) noexcept : event(&target) {}
				awaiter(const awaiter&) = delete;
				awaiter& operator=(const awaiter&) = delete;
				awaiter(awaiter&& other) noexcept : event(other.event) {}

				[[nodiscard]] bool await_ready() const noexcept {
					return event->word.load(std::memory_order_acquire) == kSignaled;
				}

				template <typename Promise>
				std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> parent) noexcept {
					sync_context* context = nullptr;
					if constexpr (requires(Promise& promise) { promise.sync_ctx; }) {
						context = parent.promise().sync_ctx;
					}
					node.handle = parent;
					node.context = context;
					node.phase.store(0, std::memory_order_release);
					std::uintptr_t w = event->word.load(std::memory_order_acquire);
					for (;;) {
						if (w == kSignaled) {
							return parent;
						}
						if (w == kPending) {
							const std::uintptr_t next =
								reinterpret_cast<std::uintptr_t>(&node) | 1;
							if (event->word.compare_exchange_weak(w, next,
									std::memory_order_acq_rel, std::memory_order_acquire)) {
								break;
							}
							continue;
						}
						// 单等待者事件不会出现第二个等待者：保守不挂起，由调用方继续。
						return parent;
					}
					unsigned char expected = 0;
					if (node.phase.compare_exchange_strong(expected, 1,
							std::memory_order_acq_rel, std::memory_order_acquire)) {
						return std::noop_coroutine();
					}
					return parent;
				}

				void await_resume() const noexcept {}
			};

			awaiter wait() noexcept { return awaiter{ *this }; }

			void signal() noexcept {
				std::uintptr_t w = word.load(std::memory_order_acquire);
				for (;;) {
					if (w == kSignaled) {
						return;
					}
					if (w == kPending) {
						if (word.compare_exchange_weak(w, kSignaled,
								std::memory_order_acq_rel, std::memory_order_acquire)) {
							return;
						}
						continue;
					}
					auto* node = reinterpret_cast<async_waiter_node*>(w & ~std::uintptr_t(1));
					if (word.compare_exchange_weak(w, kSignaled,
							std::memory_order_acq_rel, std::memory_order_acquire)) {
						const std::coroutine_handle<> handle = node->handle;
						sync_context* context = node->context;
						sync_post_node* post_node = &node->post_node;
						const unsigned char previous =
							node->phase.exchange(2, std::memory_order_acq_rel);
						if (previous == 1) {
							if (context) {
								schedule_post(*context, post_node, handle);
							}
							else {
								schedule_resume(node->resume_action, handle);
							}
							flush_deferred_actions();
						}
						return;
					}
				}
			}

		private:
			std::atomic<std::uintptr_t> word{ kPending };
		};

		// @brief 运行 let_* 动态产生的下游任务，并把外层 stop_token 链接到下游 stop 控制。
		template <typename U, typename Task>
		coro_task<U> run_linked_task_coro(Task next, std::stop_token outer_token) {
			auto inner_ctrl = task_stop_control(next);
			std::unique_ptr<std::stop_callback<std::move_only_function<void()>>> link;
			if (inner_ctrl && outer_token.stop_possible()) {
				link = std::make_unique<std::stop_callback<std::move_only_function<void()>>>(
					outer_token, std::move_only_function<void()>([inner_ctrl]() noexcept {
						try {
							(void)inner_ctrl->request();
						}
						catch (...) {
						}
					}));
			}
			std::optional<Task> holder{ std::move(next) };
			scope_exit reset_next{ [&holder]() noexcept { holder.reset(); } };
			if constexpr (std::is_void_v<U>) {
				co_await *holder;
				holder.reset();
				co_return;
			}
			else {
				U value = co_await *holder;
				holder.reset();
				co_return std::move(value);
			}
		}

		// @brief schedule_from：上游完成后把结果投递到目标 executor 上发布；以事件挂起而非阻塞等待。
		template <typename T, typename E>
		coro_task<T> schedule_from_coro(lazy_task<T> upstream, E* exec) {
			using traits = executor_traits<std::remove_cvref_t<E>>;
			using storage = std::conditional_t<std::is_void_v<T>, std::monostate, T>;
			std::optional<lazy_task<T>> holder{ std::move(upstream) };
			scope_exit reset_upstream{ [&holder]() noexcept { holder.reset(); } };
			auto payload = std::make_shared<std::optional<storage>>();
			auto failure = std::make_shared<std::exception_ptr>();
			try {
				if constexpr (std::is_void_v<T>) {
					co_await *holder;
					holder.reset();
					payload->emplace();
				}
				else {
					payload->emplace(co_await *holder);
					holder.reset();
				}
			}
			catch (...) {
				*failure = std::current_exception();
				holder.reset();
			}

			struct delivery_box {
				std::optional<storage> value;
				std::exception_ptr error;
			};
			auto box = std::make_shared<delivery_box>();
			auto event = std::make_shared<async_event>();
			std::move_only_function<void()> job = [box, event, payload, failure]() noexcept {
				box->error = *failure;
				if (!box->error) {
					if constexpr (!std::is_void_v<T>) {
						try {
							box->value.emplace(std::move(**payload));
						}
						catch (...) {
							box->error = std::current_exception();
						}
					}
				}
				event->signal();
			};
			if (!traits::submit(*exec, std::move(job))) {
				throw std::runtime_error("schedule_from: executor rejected work");
			}
			co_await event->wait();
			if (box->error) {
				std::rethrow_exception(box->error);
			}
			if constexpr (std::is_void_v<T>) {
				co_return;
			}
			else {
				co_return std::move(*box->value);
			}
		}

		// @brief transfer：把上游整体求值投递到目标 executor 执行；以事件挂起等待完成。
		template <typename T, typename E>
		coro_task<T> transfer_coro(lazy_task<T> upstream, E* exec) {
			using traits = executor_traits<std::remove_cvref_t<E>>;
			if (traits::stop_requested(*exec)) {
				throw std::runtime_error("transfer: executor stopped before dispatch");
			}
			auto box = std::make_shared<result_box<T>>();
			auto event = std::make_shared<async_event>();
			bool submitted = false;
			{
				std::move_only_function<void()> job = [upstream = std::move(upstream), box, event]() mutable noexcept {
					try {
						if constexpr (std::is_void_v<T>) {
							upstream.get();
						}
						else {
							box->value.emplace(upstream.get());
						}
					}
					catch (...) {
						box->error = std::current_exception();
					}
					event->signal();
				};
				submitted = traits::submit(*exec, std::move(job));
			}
			if (!submitted) {
				throw std::runtime_error("transfer: executor rejected work");
			}
			co_await event->wait();
			if (box->error) {
				std::rethrow_exception(box->error);
			}
			if constexpr (std::is_void_v<T>) {
				co_return;
			}
			else {
				co_return std::move(*box->value);
			}
		}

		template <typename T, typename E>
		lazy_task<T> make_schedule_from(lazy_task<T> upstream, E& exec) {
			auto combiner = make_stop_combiner_for(upstream);
			return adopt_coro_task<T>(
				schedule_from_coro<T, E>(std::move(upstream), &exec),
				combiner->control);
		}

		template <typename T, typename E>
		lazy_task<T> make_transfer(lazy_task<T> upstream, E& exec) {
			auto combiner = make_stop_combiner_for(upstream);
			return adopt_coro_task<T>(
				transfer_coro<T, E>(std::move(upstream), &exec),
				combiner->control);
		}

		template <bool IsVoid, typename Fn, typename T>
		struct let_value_result {
			using type = std::invoke_result_t<Fn&, T>;
		};
		template <typename Fn, typename T>
		struct let_value_result<true, Fn, T> {
			using type = std::invoke_result_t<Fn&>;
		};

		template <typename R>
		struct lazy_task_result;
		template <typename T>
		struct lazy_task_result<lazy_task<T>> {
			using type = T;
		};
		template <typename R>
		using lazy_task_result_t = typename lazy_task_result<std::decay_t<R>>::type;

		// @brief let_value：把上游结果传给 fn 生成并运行下游任务；全程 co_await 对称转移。
		template <typename T, typename U, typename Fn>
		coro_task<U> let_value_coro(lazy_task<T> upstream, Fn fn, std::stop_token token) {
			std::optional<lazy_task<T>> holder{ std::move(upstream) };
			scope_exit reset_upstream{ [&holder]() noexcept { holder.reset(); } };
			if constexpr (std::is_void_v<T>) {
				co_await *holder;
				holder.reset();
				auto next = std::invoke(fn);
				if constexpr (std::is_void_v<U>) {
					co_await run_linked_task_coro<U>(std::move(next), token);
					co_return;
				}
				else {
					U value = co_await run_linked_task_coro<U>(std::move(next), token);
					co_return std::move(value);
				}
			}
			else {
				T value = co_await *holder;
				holder.reset();
				auto next = std::invoke(fn, std::move(value));
				if constexpr (std::is_void_v<U>) {
					co_await run_linked_task_coro<U>(std::move(next), token);
					co_return;
				}
				else {
					U result = co_await run_linked_task_coro<U>(std::move(next), token);
					co_return std::move(result);
				}
			}
		}

		template <typename T, typename U, typename Fn>
		lazy_task<U> make_let_value(lazy_task<T> upstream, Fn fn) {
			auto combiner = make_stop_combiner_for(upstream);
			return adopt_coro_task<U>(
				let_value_coro<T, U, Fn>(std::move(upstream), std::move(fn), combiner->token()),
				combiner->control);
		}

		// @brief let_error：上游异常时调用 fn 返回恢复任务；正常时原样返回结果。
		template <typename T, typename Fn>
		coro_task<T> let_error_coro(lazy_task<T> upstream, Fn fn, std::stop_token token) {
			using storage = std::conditional_t<std::is_void_v<T>, std::monostate, T>;
			std::optional<lazy_task<T>> holder{ std::move(upstream) };
			scope_exit reset_upstream{ [&holder]() noexcept { holder.reset(); } };
			std::optional<storage> value;
			std::exception_ptr failure;
			try {
				if constexpr (std::is_void_v<T>) {
					co_await *holder;
					holder.reset();
					value.emplace();
				}
				else {
					value.emplace(co_await *holder);
					holder.reset();
				}
			}
			catch (...) {
				failure = std::current_exception();
				holder.reset();
			}
			if (!failure) {
				if constexpr (std::is_void_v<T>) {
					co_return;
				}
				else {
					co_return std::move(*value);
				}
			}
			auto next = std::invoke(fn, failure);
			if constexpr (std::is_void_v<T>) {
				co_await run_linked_task_coro<T>(std::move(next), token);
				co_return;
			}
			else {
				T result = co_await run_linked_task_coro<T>(std::move(next), token);
				co_return std::move(result);
			}
		}

		template <typename T, typename Fn>
		lazy_task<T> make_let_error(lazy_task<T> upstream, Fn fn) {
			auto combiner = make_stop_combiner_for(upstream);
			return adopt_coro_task<T>(
				let_error_coro<T, Fn>(std::move(upstream), std::move(fn), combiner->token()),
				combiner->control);
		}

		// @brief let_stopped：上游完成时 stop_token 已被请求，则运行 fn 返回的恢复任务。
		template <typename T, typename Fn>
		coro_task<T> let_stopped_coro(lazy_task<T> upstream, Fn fn, std::stop_token token) {
			using storage = std::conditional_t<std::is_void_v<T>, std::monostate, T>;
			std::optional<lazy_task<T>> holder{ std::move(upstream) };
			scope_exit reset_upstream{ [&holder]() noexcept { holder.reset(); } };
			std::optional<storage> value;
			std::exception_ptr failure;
			try {
				if constexpr (std::is_void_v<T>) {
					co_await *holder;
					holder.reset();
					value.emplace();
				}
				else {
					value.emplace(co_await *holder);
					holder.reset();
				}
			}
			catch (...) {
				failure = std::current_exception();
				holder.reset();
			}
			if (token.stop_requested()) {
				auto next = std::invoke(fn);
				if constexpr (std::is_void_v<T>) {
					co_await run_linked_task_coro<T>(std::move(next), token);
					co_return;
				}
				else {
					T result = co_await run_linked_task_coro<T>(std::move(next), token);
					co_return std::move(result);
				}
			}
			if (failure) {
				std::rethrow_exception(failure);
			}
			if constexpr (!std::is_void_v<T>) {
				co_return std::move(*value);
			}
			else {
				co_return;
			}
		}

		template <typename T, typename Fn>
		lazy_task<T> make_let_stopped(lazy_task<T> upstream, Fn fn) {
			auto combiner = make_stop_combiner_for(upstream);
			return adopt_coro_task<T>(
				let_stopped_coro<T, Fn>(std::move(upstream), std::move(fn), combiner->token()),
				combiner->control);
		}

		template <typename Fn, typename T>
		void invoke_bulk_value(Fn& fn, std::size_t index, T& value, std::stop_token token) {
			if constexpr (std::invocable<Fn&, std::size_t, T&, std::stop_token>) {
				std::invoke(fn, index, value, token);
			}
			else if constexpr (std::invocable<Fn&, std::size_t, T&>) {
				std::invoke(fn, index, value);
			}
			else {
				static_assert(dependent_false_v<Fn>,
					"bulk callback must be invocable as fn(index, value) or fn(index, value, std::stop_token)");
			}
		}

		template <typename Fn>
		void invoke_bulk_void(Fn& fn, std::size_t index, std::stop_token token) {
			if constexpr (std::invocable<Fn&, std::size_t, std::stop_token>) {
				std::invoke(fn, index, token);
			}
			else if constexpr (std::invocable<Fn&, std::size_t>) {
				std::invoke(fn, index);
			}
			else {
				static_assert(dependent_false_v<Fn>,
					"bulk callback must be invocable as fn(index) or fn(index, std::stop_token)");
			}
		}

		// @brief bulk：上游值就绪后按 [0, count) 并行调用 fn(index, value)，全部完成后返回原值。
		template <typename T, typename E, typename Fn>
		coro_task<T> bulk_coro(lazy_task<T> upstream, std::size_t count, Fn fn, E* exec,
			std::shared_ptr<std::stop_source> source) {
			using storage = std::conditional_t<std::is_void_v<T>, std::monostate, T>;
			std::optional<lazy_task<T>> holder{ std::move(upstream) };
			scope_exit reset_upstream{ [&holder]() noexcept { holder.reset(); } };
			std::optional<storage> value;
			if constexpr (std::is_void_v<T>) {
				co_await *holder;
				holder.reset();
				value.emplace();
			}
			else {
				value.emplace(co_await *holder);
				holder.reset();
			}
			if (count > 0) {
				auto work = [&fn, &value](std::size_t start, std::size_t stop_index,
					std::stop_token token) {
					for (std::size_t i = start; i < stop_index; ++i) {
						if (token.stop_requested()) {
							return;
						}
						if constexpr (std::is_void_v<T>) {
							invoke_bulk_void(fn, i, token);
						}
						else {
							invoke_bulk_value(fn, i, *value, token);
						}
					}
				};
				parallel_dispatch_with_source(*exec, count, std::move(work), source);
			}
			if constexpr (std::is_void_v<T>) {
				co_return;
			}
			else {
				co_return std::move(*value);
			}
		}

		template <typename T, typename E, typename Fn>
		lazy_task<T> make_bulk(lazy_task<T> upstream, std::size_t count, Fn fn, E& exec) {
			auto source = std::make_shared<std::stop_source>();
			auto combiner = make_stop_combiner_for(upstream);
			combiner->control->add_leaf(source, true);
			return adopt_coro_task<T>(
				bulk_coro<T, E, Fn>(std::move(upstream), count, std::move(fn), &exec, source),
				combiner->control);
		}

		// @brief 提交工作；executor 拒绝时在当前线程内联执行（避免丢失完成信号）。
		//   用共享可调用保证被提交路径消费后仍可回退执行；move-only 可调用避免复制语义。
		template <typename E>
		void submit_work_or_run(E& exec, std::move_only_function<void()> job) noexcept {
			using traits = executor_traits<std::remove_cvref_t<E>>;
			auto callable = std::make_shared<std::move_only_function<void()>>(std::move(job));
			auto run = [callable]() noexcept {
				try {
					if (*callable) {
						(*callable)();
					}
				}
				catch (...) {
				}
			};
			if (traits::submit(exec, std::move_only_function<void()>(run))) {
				return;
			}
			run();
		}

		// @brief 一次性异步驱动 lazy_task 根协程：仅抢占 idle -> running 后 resume 一次，
		//   不阻塞调用 worker；若协程挂起则等待完成回调恢复。
		template <typename T>
		void resume_task_root_once(const std::shared_ptr<lazy_state<T>>& state) noexcept {
			if (!state || !state->handle) {
				return;
			}
			std::uintptr_t expected = lazy_state<T>::kIdle;
			if (state->word.compare_exchange_strong(expected,
					lazy_state<T>::kRunning,
					std::memory_order_acq_rel, std::memory_order_acquire)) {
				state->handle.resume();
			}
		}

		template <typename E, typename T>
		void submit_task_async(E& exec, lazy_task<T> task) {
			auto state = task_state(task);
			if (!state) {
				return;
			}
			using traits = executor_traits<std::remove_cvref_t<E>>;
			std::move_only_function<void()> job = [state]() noexcept { resume_task_root_once(state); };
			if (!traits::submit(exec, std::move(job))) {
				resume_task_root_once(state);
			}
		}

		// @brief 自持有协程根：promise.self_owner 持 state，完成时由 final_awaiter 的 handoff 释放。
		template <typename T>
		std::shared_ptr<lazy_state<T>> make_detached_coro_state(coro_task<T> coro) {
			auto state = std::make_shared<lazy_state<T>>();

			auto handle = coro.release();
			handle.promise().state = state.get();
			handle.promise().self_owner = state;
			state->handle = handle;
			return state;
		}

		template <typename E, typename T>
		void launch_detached_coro(E& exec, coro_task<T> coro) {
			auto state = make_detached_coro_state<T>(std::move(coro));
			using traits = executor_traits<std::remove_cvref_t<E>>;
			std::move_only_function<void()> job = [state]() noexcept { resume_task_root_once(state); };
			if (!traits::submit(exec, std::move(job))) {
				resume_task_root_once(state);
			}
		}

		// @brief 把 coro_task 适配成 lazy_task（根协程 + 状态缓存）。
		template <typename T>
		lazy_task<T> adopt_coro_task(coro_task<T> coro, std::shared_ptr<stop_control> stop) {
			auto state = std::make_shared<lazy_state<T>>();

			state->stop = std::move(stop);
			auto handle = coro.release();
			handle.promise().state = state.get();
			state->handle = handle;
			return wrap_state<T>(std::move(state));
		}

		// @brief 一个子任务的收集 awaiter：异常写入 box，完成后立即释放子状态。
		template <typename Tuple, typename Boxes, std::size_t I>
		struct collect_child_awaiter {
			using Task = std::tuple_element_t<I, Tuple>;
			using V = task_value_t<Task>;

			Tuple& children;
			Boxes& boxes;
			lazy_awaiter<V> inner;

			collect_child_awaiter(Tuple& tuple, Boxes& box_tuple) noexcept
				: children(tuple),
				  boxes(box_tuple),
				  inner(std::get<I>(tuple).operator co_await()) {
			}
			collect_child_awaiter(const collect_child_awaiter&) = delete;
			collect_child_awaiter& operator=(const collect_child_awaiter&) = delete;
			collect_child_awaiter(collect_child_awaiter&&) = default;

			bool await_ready() { return inner.await_ready(); }

			template <typename Promise>
			std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> parent) noexcept {
				return inner.await_suspend(parent);
			}

			void await_resume() noexcept {
				try {
					if constexpr (std::is_void_v<V>) {
						inner.await_resume();
						inner.state.reset();
					}
					else {
						std::get<I>(boxes).value.emplace(inner.await_resume());
						inner.state.reset();
					}
				}
				catch (...) {
					inner.state.reset();
					std::get<I>(boxes).error = std::current_exception();
				}
			}
		};

		// @brief 折叠展开式串行 co_await 全部子任务：堆上同时仅一个等待帧。
		template <typename Tuple, typename Boxes, std::size_t... Is>
		coro_task<void> collect_children_fold(Tuple& children, Boxes& boxes,
			std::index_sequence<Is...>) {
			((co_await collect_child_awaiter<Tuple, Boxes, Is>(children, boxes)), ...);
			co_return;
		}

		// @brief when_all 协程协调器：异步启动全部子任务，折叠串行 co_await 收集结果/异常，
		//   完成后立即释放子任务与结果子命令帧。
		template <typename ResultType, typename... Tasks>
		coro_task<ResultType> when_all_coro(std::tuple<Tasks...> children) {
			using Tuple = std::tuple<Tasks...>;
			using Boxes = std::tuple<result_box<task_value_t<Tasks>>...>;
			auto boxes = std::make_shared<Boxes>();
			std::optional<Tuple> holder{ std::move(children) };
			scope_exit release_children{ [&holder]() noexcept { holder.reset(); } };
			thread_pool& pool = combinator_pool();
			std::apply([&pool](auto&... child) {
				(submit_task_async(pool, child), ...);
			}, *holder);
			co_await collect_children_fold(*holder, *boxes,
				std::make_index_sequence<sizeof...(Tasks)>{});
			holder.reset();

			std::exception_ptr error;
			auto scan = [&]<std::size_t... Is>(std::index_sequence<Is...>) {
				((([&] {
					if (!error) {
						const std::exception_ptr candidate = std::get<Is>(*boxes).error;
						if (candidate) {
							error = candidate;
						}
					}
				}())), ...);
			};
			scan(std::make_index_sequence<sizeof...(Tasks)>{});
			if (error) {
				std::rethrow_exception(error);
			}
			if constexpr (std::is_void_v<ResultType>) {
				co_return;
			}
			else {
				co_return collect_results(*boxes, std::make_index_sequence<sizeof...(Tasks)>{});
			}
		}

		template <typename ResultType, typename... Tasks>
		lazy_task<ResultType> make_when_all_coro(std::tuple<Tasks...> children,
			std::shared_ptr<stop_combiner> stop_info) {
			return adopt_coro_task<ResultType>(
				when_all_coro<ResultType>(std::move(children)), stop_info->control);
		}

		// @brief when_any 单个子任务观察协程：co_await 子任务，首个完成者写结果并触发停止/信号。
		template <std::size_t I, typename Result, typename Task, typename Shared, typename StopInfo>
		coro_task<void> when_any_watch_coro(Task child, std::shared_ptr<Shared> shared,
			std::shared_ptr<lazy_state<void>> gate_state, std::shared_ptr<StopInfo> stop_info) {
			using V = task_value_t<Task>;

			if (shared->winner.load(std::memory_order_acquire) != kNoWinner) {
				co_return;
			}
			std::optional<Result> local;
			std::exception_ptr error;
			try {
				if constexpr (std::is_void_v<V>) {
					co_await child;
					if constexpr (std::is_same_v<Result, std::size_t>) {
						local.emplace(I);
					}
					else {
						local.emplace(std::in_place_index<I + 1>, std::monostate{});
					}
				}
				else {
					V value = co_await child;
					if constexpr (std::is_same_v<Result, std::size_t>) {
						local.emplace(I);
					}
					else {
						local.emplace(std::in_place_index<I + 1>, std::move(value));
					}
				}
			}
			catch (...) {
				error = std::current_exception();
			}

			std::size_t expected = kNoWinner;
			if (shared->winner.compare_exchange_strong(expected, I, std::memory_order_acq_rel)) {
				std::exception_ptr stored = error;
				if (local) {
					try {
						shared->result.emplace(std::move(*local));
					}
					catch (...) {
						stored = std::current_exception();
					}
				}
				shared->error = stored;
				try {
					stop_info->request();
				}
				catch (...) {
				}

				signal_gate_state(*gate_state);
			}

			co_return;
		}

		template <typename Result, typename Shared, typename StopInfo, typename Tuple, std::size_t... Is>
		void spawn_when_any_watchers(thread_pool& pool, Tuple& children,
			const std::shared_ptr<Shared>& shared,
			const std::shared_ptr<lazy_state<void>>& gate_state,
			const std::shared_ptr<StopInfo>& stop_info,
			std::index_sequence<Is...>) {
			(launch_detached_coro(pool,
				when_any_watch_coro<Is, Result>(std::get<Is>(children), shared, gate_state, stop_info)),
				...);
		}

		// @brief when_any 协程协调器：启动每个子任务的异步观察协程，co_await 无帧信号门。
		//   子任务已按值拷贝给 watcher，启动后立即释放协调器中的 children 元组。
		template <typename Result, typename... Tasks>
		coro_task<Result> when_any_coro(std::tuple<Tasks...> children,
			std::shared_ptr<stop_combiner> stop_info) {
			using Tuple = std::tuple<Tasks...>;
			auto shared = std::make_shared<any_shared_state<Result>>();
			auto gate_state = std::make_shared<lazy_state<void>>();
			gate_state->word.store(lazy_state<void>::kRunning, std::memory_order_release);
			lazy_task<void> gate = wrap_state<void>(gate_state);

			thread_pool& pool = combinator_pool();
			std::optional<Tuple> holder{ std::move(children) };
			scope_exit release_children{ [&holder]() noexcept { holder.reset(); } };
			spawn_when_any_watchers<Result>(pool, *holder, shared, gate_state, stop_info,
				std::make_index_sequence<sizeof...(Tasks)>{});
			holder.reset();

			co_await gate;

			std::optional<Result> outcome;
			std::exception_ptr error;
			if (shared->result) {
				outcome.emplace(std::move(*shared->result));
			}
			error = shared->error;
			if (error) {
				std::rethrow_exception(error);
			}
			co_return std::move(*outcome);
		}

		template <typename Result, typename... Tasks>
		lazy_task<Result> make_when_any_coro(std::tuple<Tasks...> children,
			std::shared_ptr<stop_combiner> stop_info) {
			std::shared_ptr<stop_control> control = stop_info->control;
			return adopt_coro_task<Result>(
				when_any_coro<Result>(std::move(children), std::move(stop_info)),
				std::move(control));
		}
	}

	// @brief 惰性 adaptor：持有范围与回调，不执行；与 executor 通过 operator| 绑定。
	template <typename Range, typename Fn>
	struct for_each_adaptor {
		Range range;
		Fn fn;
	};

	template <typename Range, typename Pred>
	struct all_adaptor {
		Range range;
		Pred pred;
	};

	template <typename Range, typename Pred>
	struct any_adaptor {
		Range range;
		Pred pred;
	};

	export template <typename Range, typename Fn>
	[[nodiscard]] auto for_each(Range&& range, Fn&& fn) {
		return for_each_adaptor<Range, std::decay_t<Fn>>{
			std::forward<Range>(range), std::forward<Fn>(fn)};
	}

	export template <typename Range, typename Pred>
	[[nodiscard]] auto all(Range&& range, Pred&& pred) {
		return all_adaptor<Range, std::decay_t<Pred>>{
			std::forward<Range>(range), std::forward<Pred>(pred)};
	}

	export template <typename Range, typename Pred>
	[[nodiscard]] auto any(Range&& range, Pred&& pred) {
		return any_adaptor<Range, std::decay_t<Pred>>{
			std::forward<Range>(range), std::forward<Pred>(pred)};
	}

	export template <typename Range, typename Fn, executor E>
	auto operator|(for_each_adaptor<Range, Fn> adaptor, E& exec) -> lazy_task<void> {
		using traits = executor_traits<std::remove_cvref_t<E>>;
		auto source = std::make_shared<std::stop_source>();
		auto body = [adaptor = std::move(adaptor), exec = &exec, source]() mutable -> void {
			if (traits::stop_requested(*exec)) {
				throw std::runtime_error("executor: stopped before dispatch");
			}
			detail::dispatch_range(*exec, adaptor.range,
				[&fn = adaptor.fn](auto& element, std::stop_token token) {
					detail::invoke_element(fn, element, token);
				}, source);
		};
		return detail::make_stop_task<void>(std::move(body), std::move(source));
	}

	export template <typename Range, typename Pred, executor E>
	auto operator|(all_adaptor<Range, Pred> adaptor, E& exec) -> lazy_task<bool> {
		return detail::make_quantifier_task<true>(std::move(adaptor), exec);
	}

	export template <typename Range, typename Pred, executor E>
	auto operator|(any_adaptor<Range, Pred> adaptor, E& exec) -> lazy_task<bool> {
		return detail::make_quantifier_task<false>(std::move(adaptor), exec);
	}

	// @brief 并行等待全部任务；全部完成后按参数顺序返回 tuple（跳过 void）或 void。
	//   任一 task 抛异常不取消其他 task，全部完成后重抛第一个异常；stop_token 合并所有上游。
	export template <typename... Tasks>
	auto when_all(Tasks&&... tasks) {
		static_assert(sizeof...(Tasks) > 0, "when_all: at least one task is required");
		static_assert((detail::is_lazy_task_v<Tasks> && ...),
			"when_all: all arguments must be lazy_task");
		using result_type = typename detail::when_all_result<Tasks...>::type;
		auto children = std::tuple<std::decay_t<Tasks>...>(std::forward<Tasks>(tasks)...);
		auto stop_info = std::make_shared<detail::stop_combiner>();
		std::apply([&stop_info](const auto&... child) {
			(stop_info->add(child), ...);
		}, children);
		return detail::make_when_all_coro<result_type>(std::move(children), std::move(stop_info));
	}

	// @brief 首个完成任务即返回；混合结果用 variant<monostate, ...>（槽位 0 固定 monostate）。
	//   首个完成后自动 request_stop 其余子任务；异常由首个完成者传播。
	export template <typename... Tasks>
	auto when_any(Tasks&&... tasks) {
		static_assert(sizeof...(Tasks) > 0, "when_any: at least one task is required");
		static_assert((detail::is_lazy_task_v<Tasks> && ...),
			"when_any: all arguments must be lazy_task");
		using result_type = typename detail::when_any_result<Tasks...>::type;
		auto children = std::tuple<std::decay_t<Tasks>...>(std::forward<Tasks>(tasks)...);
		auto stop_info = std::make_shared<detail::stop_combiner>();
		std::apply([&stop_info](const auto&... child) {
			(stop_info->add(child), ...);
		}, children);
		return detail::make_when_any_coro<result_type>(std::move(children), std::move(stop_info));
	}

	// @brief 同 when_any，但无论子任务结果类型均返回首个完成任务的索引。
	export template <typename... Tasks>
	auto when_any_index(Tasks&&... tasks) -> lazy_task<std::size_t> {
		static_assert(sizeof...(Tasks) > 0, "when_any_index: at least one task is required");
		static_assert((detail::is_lazy_task_v<Tasks> && ...),
			"when_any_index: all arguments must be lazy_task");
		auto children = std::tuple<std::decay_t<Tasks>...>(std::forward<Tasks>(tasks)...);
		auto stop_info = std::make_shared<detail::stop_combiner>();
		std::apply([&stop_info](const auto&... child) {
			(stop_info->add(child), ...);
		}, children);
		return detail::make_when_any_coro<std::size_t>(std::move(children), std::move(stop_info));
	}

	// @brief schedule_from：上游完成后把结果投递到 executor 上发布，再返回给调用方。
	export template <typename T, typename E>
		requires executor<std::remove_cvref_t<E>>
	[[nodiscard]] lazy_task<T> schedule_from(lazy_task<T> upstream, E& exec) {
		return detail::make_schedule_from<T, E>(std::move(upstream), exec);
	}

	// @brief transfer：把上游求值切换到 executor 上执行；then 等后续仍回到调用线程。
	export template <typename T, typename E>
		requires executor<std::remove_cvref_t<E>>
	[[nodiscard]] lazy_task<T> transfer(lazy_task<T> upstream, E& exec) {
		return detail::make_transfer<T, E>(std::move(upstream), exec);
	}

	// @brief let_value：上游结果作为参数调用 fn 生成下游 lazy_task 并继续求值。
	export template <typename T, typename Fn>
		requires (std::is_void_v<T> ? std::invocable<Fn&> : std::invocable<Fn&, T>)
	[[nodiscard]] auto let_value(lazy_task<T> upstream, Fn&& fn) {
		using fn_type = std::decay_t<Fn>;
		using result_task = typename detail::let_value_result<std::is_void_v<T>, fn_type, T>::type;
		static_assert(detail::is_lazy_task_v<result_task>,
			"let_value: fn must return lazy_task<U>");
		using U = detail::lazy_task_result_t<result_task>;
		return detail::make_let_value<T, U, fn_type>(std::move(upstream), std::forward<Fn>(fn));
	}

	// @brief let_error：上游异常时调用 fn(exception_ptr) 生成恢复任务；成功时透传结果。
	export template <typename T, typename Fn>
		requires std::invocable<Fn&, std::exception_ptr>
	[[nodiscard]] lazy_task<T> let_error(lazy_task<T> upstream, Fn&& fn) {
		using fn_type = std::decay_t<Fn>;
		using result_task = std::invoke_result_t<fn_type&, std::exception_ptr>;
		static_assert(detail::is_lazy_task_v<result_task>,
			"let_error: fn must return lazy_task<T>");
		static_assert(std::is_same_v<detail::lazy_task_result_t<result_task>, T>,
			"let_error: fn must return lazy_task<T> with the same value type");
		return detail::make_let_error<T, fn_type>(std::move(upstream), std::forward<Fn>(fn));
	}

	// @brief let_stopped：上游完成时若 stop_token 已被请求，则调用 fn() 生成恢复任务。
	export template <typename T, typename Fn>
		requires std::invocable<Fn&>
	[[nodiscard]] lazy_task<T> let_stopped(lazy_task<T> upstream, Fn&& fn) {
		using fn_type = std::decay_t<Fn>;
		using result_task = std::invoke_result_t<fn_type&>;
		static_assert(detail::is_lazy_task_v<result_task>,
			"let_stopped: fn must return lazy_task<T>");
		static_assert(std::is_same_v<detail::lazy_task_result_t<result_task>, T>,
			"let_stopped: fn must return lazy_task<T> with the same value type");
		return detail::make_let_stopped<T, fn_type>(std::move(upstream), std::forward<Fn>(fn));
	}

	// @brief split：转为可多播任务；所有副本共享同一状态，并发求值也只执行一次。
	export template <typename T>
	[[nodiscard]] lazy_task<T> split(lazy_task<T> task) {
		return task;
	}

	// @brief bulk：上游完成后按 [0, count) 并行调用 fn(index, value)，返回上游值。
	export template <typename T, typename Fn, typename E>
		requires executor<std::remove_cvref_t<E>>
	[[nodiscard]] lazy_task<T> bulk(lazy_task<T> upstream, std::size_t count, Fn&& fn, E& exec) {
		return detail::make_bulk<T, E, std::decay_t<Fn>>(
			std::move(upstream), count, std::forward<Fn>(fn), exec);
	}

	// @brief bulk（未指定 executor）：使用当前 worker 池或默认线程池。
	export template <typename T, typename Fn>
	[[nodiscard]] lazy_task<T> bulk(lazy_task<T> upstream, std::size_t count, Fn&& fn) {
		return detail::make_bulk<T, thread_pool, std::decay_t<Fn>>(
			std::move(upstream), count, std::forward<Fn>(fn), detail::combinator_pool());
	}

	// @brief 异步启动任务：把 task.get() 投递到 executor 后台执行；配合 co_await / get() 等待。
	export template <typename T, typename E>
		requires executor<std::remove_cvref_t<E>>
	bool start_on(lazy_task<T> task, E& exec) noexcept {
		using traits = executor_traits<std::remove_cvref_t<E>>;
		try {
			std::move_only_function<void()> work = [task = std::move(task)]() mutable noexcept {
				try {
					if constexpr (std::is_void_v<T>) {
						task.get();
					}
					else {
						(void)task.get();
					}
				}
				catch (...) {
				}
			};
			return traits::submit(exec, std::move(work));
		}
		catch (...) {
			return false;
		}
	}
} // namespace common

namespace Test {
namespace lazy {
// @brief 带超时的同步测试执行器：完成信号量 + try_acquire_until 阻塞到期等待，超时返回 false（避免卡死测试进程）。
template <typename Fn>
bool run_with_timeout_ms(std::chrono::milliseconds timeout, Fn&& fn) {
	struct timeout_state {
		std::binary_semaphore done{ 0 };
		std::exception_ptr error;
	};
	auto state = std::make_shared<timeout_state>();
	std::thread worker([state, callable = std::forward<Fn>(fn)]() mutable {
		try {
			callable();
		}
		catch (...) {
			state->error = std::current_exception();
		}
		state->done.release();
	});
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (!state->done.try_acquire_until(deadline)) {
		if (std::chrono::steady_clock::now() >= deadline) {
			worker.detach();
			return false;
		}
	}
	worker.join();
	if (state->error) {
		return false;
	}
	return true;
}

// @brief lazy_task 基础：惰性、缓存、拷贝、并发 get、void 特化。
void test_lazy_task_core() {
	std::atomic<int> runs{ 0 };
	common::lazy_task<int> task([&runs] {
		runs.fetch_add(1);
		return 21;
	});
	aver::verify(task.valid(), "lazy_task valid() 恒为 true");
	aver::verify(!task.ready(), "get() 前 ready() 为 false");
	aver::verify(runs.load() == 0, "构造 lazy_task 不执行回调");

	common::lazy_task<int> copy = task;
	aver::verify(task.get() == 21 && copy.get() == 21, "lazy_task 拷贝共享同一结果");
	aver::verify(task.ready() && copy.ready(), "get() 后 ready() 为 true");
	aver::verify(task.get() == 21, "多次 get() 返回缓存结果");
	aver::verify(runs.load() == 1, "lazy_task 回调只执行一次");
	aver::verify(!task.request_stop(), "普通 lazy_task 无 stop_source，request_stop 为 false");
	aver::verify(!task.get_stop_token().stop_possible(), "普通 lazy_task 的 stop_token 为空");

	std::atomic<int> shared_runs{ 0 };
	common::lazy_task<int> shared([&shared_runs] {
		shared_runs.fetch_add(1);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		return 7;
	});
	std::array<int, 3> concurrently{};
	std::vector<std::thread> readers;
	for (std::size_t i = 0; i < concurrently.size(); ++i) {
		readers.emplace_back([&shared, &concurrently, i] {
			concurrently[i] = shared.get();
		});
	}
	for (auto& reader : readers) {
		reader.join();
	}
	aver::verify(concurrently[0] == 7 && concurrently[1] == 7 && concurrently[2] == 7,
		"多线程并发 get() 得到一致结果");
	aver::verify(shared_runs.load() == 1, "并发 get() 仍只执行一次");

	std::atomic<int> void_runs{ 0 };
	common::lazy_task<void> void_task([&void_runs] { void_runs.fetch_add(1); });
	common::lazy_task<int> movable([] { return 4; });
	common::lazy_task<int> moved = std::move(movable);
	aver::verify(!movable.valid() && !movable.ready(),
		"moved-from lazy_task valid()/ready() 为 false");
	aver::verify(moved.valid() && moved.get() == 4, "移动后 lazy_task 正常求值");
	common::lazy_task<void> movable_void([] {});
	common::lazy_task<void> moved_void = std::move(movable_void);
	aver::verify(!movable_void.valid(), "void moved-from lazy_task valid() 为 false");
	moved_void.get();

	aver::verify(!void_task.ready(), "void lazy_task get() 前 ready 为 false");
	void_task.get();
	void_task.wait();
	void_task.get();
	aver::verify(void_runs.load() == 1, "void get()/wait() 等价且只执行一次");
	aver::verify(void_task.ready(), "void get() 后 ready 为 true");

	std::atomic<int> then_base_runs{ 0 };
	std::atomic<int> then_calls{ 0 };
	common::lazy_task<void> then_base([&then_base_runs] { then_base_runs.fetch_add(1); });
	aver::verify(then_base_runs.load() == 0, "void 任务构造不执行");
	then_base.get();
	aver::verify(then_base_runs.load() == 1, "void 上游 get 执行一次");
	auto void_then = then_base.then([&then_calls] {
		then_calls.fetch_add(1);
		return 5;
	});
	aver::verify(!void_then.ready(), "void then 未求值前 ready 为 false");
	aver::verify(void_then.get() == 5 && void_then.get() == 5, "void then 返回值并缓存");
	aver::verify(then_base_runs.load() == 1, "已求值的上游在 then 中不重复执行");
	aver::verify(then_calls.load() == 1, "void then 回调只执行一次");
}

// @brief then 链、异常传播与异常缓存。
void test_lazy_task_then_and_exceptions() {
	std::atomic<int> base_runs{ 0 };
	std::atomic<int> first_runs{ 0 };
	std::atomic<int> second_runs{ 0 };
	common::lazy_task<int> base([&base_runs] {
		base_runs.fetch_add(1);
		return 2;
	});
	auto chain = base
		.then([&first_runs](int value) {
			first_runs.fetch_add(1);
			return value * 10;
		})
		.then([&second_runs](int value) {
			second_runs.fetch_add(1);
			return value + 5;
		});
	aver::verify(base_runs.load() == 0 && first_runs.load() == 0 && second_runs.load() == 0,
		"then 链构造不执行任何回调");
	aver::verify(!chain.ready(), "then 链未求值前 ready 为 false");
	aver::verify(chain.get() == 25 && chain.get() == 25, "then 链结果正确且缓存");
	aver::verify(base_runs.load() == 1 && first_runs.load() == 1 && second_runs.load() == 1,
		"then 链每段只执行一次");

	std::atomic<int> then_calls{ 0 };
	common::lazy_task<int> failing([]() -> int {
		throw std::runtime_error("upstream fail");
	});
	auto after_fail = failing.then([&then_calls](int value) {
		then_calls.fetch_add(1);
		return value;
	});
	bool caught = false;
	try {
		(void)after_fail.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught && then_calls.load() == 0, "上游异常时 then 的 Fn 不执行");
	caught = false;
	try {
		(void)after_fail.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught && then_calls.load() == 0, "then 缓存上游异常并重抛");

	common::lazy_task<int> ok([] { return 1; });
	common::lazy_task<int> after_throw = ok.then([](int) -> int {
		throw std::logic_error("then fail");
	});
	bool then_threw = false;
	try {
		(void)after_throw.get();
	}
	catch (const std::logic_error&) {
		then_threw = true;
	}
	aver::verify(then_threw, "then 的 Fn 抛异常经 get 重抛");
	bool thrown_again = false;
	try {
		(void)after_throw.get();
	}
	catch (const std::logic_error&) {
		thrown_again = true;
	}
	aver::verify(thrown_again, "then 的异常被缓存");
	aver::verify(ok.get() == 1, "then 抛异常不影响上游缓存");
}

// @brief 测试用范围：记录拷贝次数 / 禁止拷贝，验证 adaptor 整体移动。
struct counted_range {
	std::vector<int> data;
	static inline int copies = 0;
	explicit counted_range(std::vector<int> values) : data(std::move(values)) {}
	counted_range(const counted_range& other) : data(other.data) { ++copies; }
	counted_range(counted_range&&) noexcept = default;
	auto begin() { return data.begin(); }
	auto end() { return data.end(); }
};

struct move_only_range {
	std::vector<int> data;
	explicit move_only_range(std::vector<int> values) : data(std::move(values)) {}
	move_only_range(const move_only_range&) = delete;
	move_only_range& operator=(const move_only_range&) = delete;
	move_only_range(move_only_range&&) noexcept = default;
	auto begin() { return data.begin(); }
	auto end() { return data.end(); }
};

// @brief 三个 adaptor：基本语义、空范围、forward 范围与惰性绑定。
void test_adaptors_basic() {
	std::vector<int> values{ 1, 2, 3, 4, 5 };
	std::atomic<int> calls{ 0 };
	auto adaptor = common::for_each(values, [&calls](int& value) {
		value += 10;
		calls.fetch_add(1);
	});
	aver::verify(calls.load() == 0, "for_each 构造不执行回调");
	aver::verify(values[0] == 1, "for_each 构造不修改元素");

	common::thread_pool pool(4);
	auto bound = std::move(adaptor) | pool;
	aver::verify(calls.load() == 0, "operator| 绑定时不执行回调");
	aver::verify(values[0] == 1, "operator| 绑定时不修改元素");
	bound.get();
	int total = 0;
	for (int value : values) {
		total += value;
	}
	aver::verify(calls.load() == 5, "for_each 每个元素调用一次");
	aver::verify(total == 65, "for_each 可原地修改元素");
	bound.get();
	aver::verify(calls.load() == 5, "for_each 多次 get() 复用缓存不重复执行");

	std::vector<int> empty;
	std::atomic<int> empty_calls{ 0 };
	auto empty_task = common::for_each(empty, [&empty_calls](int) { empty_calls.fetch_add(1); }) | pool;
	aver::verify(empty_calls.load() == 0, "空范围 for_each 绑定前不执行");
	empty_task.get();
	aver::verify(empty_calls.load() == 0, "空范围 for_each 无操作");

	auto empty_all = common::all(empty, [](int) { return false; }) | pool;
	auto empty_any = common::any(empty, [](int) { return true; }) | pool;
	aver::verify(empty_all.get() == true, "空范围 all 返回 true");
	aver::verify(empty_any.get() == false, "空范围 any 返回 false");

	std::vector<int> evens{ 2, 4, 6, 8 };
	auto all_true = common::all(evens, [](int value) { return (value % 2) == 0; }) | pool;
	auto all_false = common::all(evens, [](int value) { return value < 8; }) | pool;
	auto any_true = common::any(evens, [](int value) { return value == 6; }) | pool;
	auto any_false = common::any(evens, [](int value) { return value == 5; }) | pool;
	aver::verify(all_true.get() == true, "all 全真返回 true");
	aver::verify(all_false.get() == false, "all 含假返回 false");
	aver::verify(any_true.get() == true, "any 含真返回 true");
	aver::verify(any_false.get() == false, "any 全假返回 false");

	counted_range::copies = 0;
	auto counted_all = common::all(counted_range({ 1, 2, 3 }), [](int value) { return value > 0; });
	aver::verify((std::move(counted_all) | pool).get() && counted_range::copies == 0,
		"all | executor 移动范围不深拷贝");

	move_only_range move_only_values({ 1, 2, 3 });
	auto move_only_any = common::any(move_only_values, [](int value) { return value == 2; });
	aver::verify((move_only_any | pool).get(), "any | executor 支持不可拷贝左值范围");

	std::list<int> list_values{ 3, 1, 4, 1, 5 };
	std::atomic<long long> list_sum{ 0 };
	auto list_task = common::for_each(list_values, [&list_sum](const int& value) {
		list_sum.fetch_add(value);
	}) | pool;
	list_task.get();
	aver::verify(list_sum.load() == 14, "forward 范围(list) for_each 正确");
	aver::verify((common::all(list_values, [](int value) { return value > 0; }) | pool).get(),
		"forward 范围 all 正确");
	aver::verify((common::any(list_values, [](int value) { return value == 5; }) | pool).get(),
		"forward 范围 any 正确");
}

// @brief input-only 迭代器：istream_iterator / istreambuf_iterator 在 get() 时物化。
void test_adaptors_input_only() {
	common::thread_pool pool(4);

	std::istringstream numbers("1 2 3 4 5 6 7 8");
	std::ranges::subrange int_range{ std::istream_iterator<int>(numbers), std::istream_iterator<int>() };
	std::atomic<long long> sum{ 0 };
	std::atomic<int> count{ 0 };
	auto task = common::for_each(int_range, [&](int value) {
		sum.fetch_add(value);
		count.fetch_add(1);
	}) | pool;
	aver::verify(count.load() == 0, "input-only adaptor get() 前不调用回调");
	task.get();
	aver::verify(count.load() == 8 && sum.load() == 36, "istream_iterator for_each 正确");
	aver::verify(task.get_stop_token().stop_possible(), "adaptor 任务持有 stop_token");

	std::istringstream all_input("2 4 6 8");
	std::ranges::subrange all_range{ std::istream_iterator<int>(all_input), std::istream_iterator<int>() };
	aver::verify((common::all(all_range, [](int value) { return (value % 2) == 0; }) | pool).get(),
		"input-only all 正确");

	std::istringstream any_input("1 2 3");
	std::ranges::subrange any_range{ std::istream_iterator<int>(any_input), std::istream_iterator<int>() };
	aver::verify((common::any(any_range, [](int value) { return value == 2; }) | pool).get(),
		"input-only any 正确");

	std::istringstream chars("abc");
	std::ranges::subrange char_range{
		std::istreambuf_iterator<char>(chars), std::istreambuf_iterator<char>() };
	std::atomic<int> char_count{ 0 };
	auto char_task = common::for_each(char_range, [&](char) { char_count.fetch_add(1); }) | pool;
	char_task.get();
	aver::verify(char_count.load() == 3, "istreambuf_iterator for_each 正确");
}

// @brief all/any 短路、stop_token 贯穿与抢占式中断。
void test_short_circuit_and_stop_token() {
	common::thread_pool pool(4);

	std::vector<int> all_data(4000, 1);
	all_data[0] = 0;
	std::atomic<int> all_calls{ 0 };
	auto all_task = common::all(all_data, [&all_calls](int value) {
		all_calls.fetch_add(1);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		return value != 0;
	}) | pool;
	aver::verify(!all_task.get(), "all 遇假短路返回 false");
	aver::verify(all_calls.load() <= 8, "all 短路后谓词调用次数远小于 n");
	aver::verify(all_task.get_stop_token().stop_requested(), "all 短路触发 stop_token");

	std::vector<int> any_data(4000, 0);
	any_data[0] = 5;
	std::atomic<int> any_calls{ 0 };
	auto any_task = common::any(any_data, [&any_calls](int value) {
		any_calls.fetch_add(1);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		return value != 0;
	}) | pool;
	aver::verify(any_task.get(), "any 遇真短路返回 true");
	aver::verify(any_calls.load() <= 8, "any 短路后谓词调用次数远小于 n");
	aver::verify(any_task.get_stop_token().stop_requested(), "any 短路触发 stop_token");

	std::vector<int> timing_data(64, 1);
	const auto timing_start = std::chrono::steady_clock::now();
	const bool timing_result = (common::all(timing_data, [](int) {
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
		return true;
	}) | pool).get();
	const auto timing_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - timing_start).count();
	aver::verify(timing_result, "并行 all 全真返回 true");
	aver::verify(timing_elapsed < 280, "并行 all 显著快于串行 320ms");

	std::vector<int> token_data{ 1, 2, 3 };
	std::atomic<int> token_calls{ 0 };
	auto token_task = common::for_each(token_data, [&token_calls](int, std::stop_token token) {
		if (!token.stop_requested()) {
			token_calls.fetch_add(1);
		}
	}) | pool;
	token_task.get();
	aver::verify(token_calls.load() == 3, "for_each 回调可接收 stop_token");

	std::vector<int> preempt_data(512, 1);
	std::atomic<bool> started{ false };
	std::atomic<bool> observed_stop{ false };
	std::atomic<int> visits{ 0 };
	std::atomic<bool> stop_requested_ok{ false };
	common::thread_pool stop_pool(4);
	auto stoppable = common::for_each(preempt_data, [&](int, std::stop_token token) {
		visits.fetch_add(1, std::memory_order_relaxed);
		started.store(true, std::memory_order_release);
		for (int i = 0; i < 100; ++i) {
			if (token.stop_requested()) {
				observed_stop.store(true, std::memory_order_release);
				return;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	}) | stop_pool;
	std::thread stopper([&] {
		while (!started.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
		stop_requested_ok.store(stoppable.request_stop(), std::memory_order_release);
	});
	const auto stop_start = std::chrono::steady_clock::now();
	stoppable.get();
	const auto stop_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - stop_start).count();
	stopper.join();
	aver::verify(stop_requested_ok.load(), "外部 request_stop 返回 true");
	aver::verify(observed_stop.load(), "chunk 内回调检测到 stop_token 被触发");
	aver::verify(stop_elapsed < 150, "外部 stop 抢占后 get() 快速返回");
	aver::verify(visits.load() < 512, "外部 stop 后剩余元素不再访问");

	stoppable.request_stop();
	aver::verify(!stoppable.request_stop() || stoppable.get_stop_token().stop_requested(),
		"重复 request_stop 幂等且 token 保持停止");
}

// @brief exactly-once 与并发 get 缓存。
void test_exactly_once_and_shared_get() {
	common::thread_pool pool(4);
	constexpr int n = 10000;
	std::vector<int> values(static_cast<std::size_t>(n));
	for (int i = 0; i < n; ++i) {
		values[static_cast<std::size_t>(i)] = i;
	}
	std::atomic<int> calls{ 0 };
	std::atomic<long long> sum{ 0 };
	auto task = common::for_each(values, [&](int value) {
		calls.fetch_add(1, std::memory_order_relaxed);
		sum.fetch_add(value, std::memory_order_relaxed);
	}) | pool;
	auto copy = task;
	task.get();
	copy.get();
	task.get();
	const long long expected = 1LL * n * (n - 1) / 2;
	aver::verify(calls.load() == n, "for_each 每个元素恰好调用一次");
	aver::verify(sum.load() == expected, "for_each 并发累加结果精确");

	std::atomic<int> shared_calls{ 0 };
	std::vector<int> data(128, 1);
	auto shared_task = common::for_each(data, [&shared_calls](int) {
		shared_calls.fetch_add(1, std::memory_order_relaxed);
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	}) | pool;
	auto shared_copy = shared_task;
	std::vector<std::thread> readers;
	for (int i = 0; i < 4; ++i) {
		readers.emplace_back([&] {
			shared_task.get();
			shared_copy.get();
		});
	}
	for (auto& reader : readers) {
		reader.join();
	}
	aver::verify(shared_calls.load() == 128, "并发 get 共享任务仍 each element exactly-once");
}

// @brief when_all：tuple/void/混合结果、异常不短路、stop 传播。
void test_when_all() {
	std::atomic<int> a_calls{ 0 };
	std::atomic<int> b_calls{ 0 };
	std::atomic<int> c_calls{ 0 };
	common::lazy_task<int> a([&a_calls] {
		a_calls.fetch_add(1);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return 1;
	});
	common::lazy_task<int> b([&b_calls] {
		b_calls.fetch_add(1);
		return 2;
	});
	common::lazy_task<double> c([&c_calls] {
		c_calls.fetch_add(1);
		return 3.5;
	});
	auto all_tasks = common::when_all(a, b, c);
	static_assert(std::same_as<typename decltype(all_tasks)::value_type,
		std::tuple<int, int, double>>, "when_all tuple 类型");
	aver::verify(a_calls.load() == 0 && b_calls.load() == 0 && c_calls.load() == 0,
		"when_all 构造不执行子任务");
	aver::verify(!all_tasks.ready(), "when_all 未求值前 ready 为 false");
	auto results = all_tasks.get();
	aver::verify(std::get<0>(results) == 1 && std::get<1>(results) == 2
		&& std::get<2>(results) == 3.5, "when_all tuple 结果正确");
	auto results_again = all_tasks.get();
	aver::verify(std::get<0>(results_again) == 1 && std::get<1>(results_again) == 2
		&& std::get<2>(results_again) == 3.5, "when_all 结果缓存");
	aver::verify(a_calls.load() == 1 && b_calls.load() == 1 && c_calls.load() == 1,
		"when_all 子任务只执行一次");

	std::atomic<int> void_a_calls{ 0 };
	std::atomic<int> void_b_calls{ 0 };
	common::lazy_task<void> void_a([&void_a_calls] { void_a_calls.fetch_add(1); });
	common::lazy_task<void> void_b([&void_b_calls] { void_b_calls.fetch_add(1); });
	auto all_void = common::when_all(void_a, void_b);
	static_assert(std::same_as<typename decltype(all_void)::value_type, void>,
		"全 void when_all 返回 lazy_task<void>");
	aver::verify(void_a_calls.load() == 0 && void_b_calls.load() == 0,
		"全 void when_all 构造不执行");
	all_void.get();
	all_void.get();
	aver::verify(void_a_calls.load() == 1 && void_b_calls.load() == 1,
		"全 void when_all 只执行一次");

	std::atomic<int> mixed_void_calls{ 0 };
	common::lazy_task<void> mixed_void([&mixed_void_calls] { mixed_void_calls.fetch_add(1); });
	common::lazy_task<int> mixed_int([] { return 7; });
	common::lazy_task<std::string> mixed_str([] { return std::string("ok"); });
	auto mixed = common::when_all(mixed_void, mixed_int, mixed_str);
	static_assert(std::same_as<typename decltype(mixed)::value_type,
		std::tuple<int, std::string>>, "混合 when_all 跳过 void");
	auto mixed_result = mixed.get();
	aver::verify(std::get<0>(mixed_result) == 7 && std::get<1>(mixed_result) == "ok",
		"混合 when_all 结果正确");
	aver::verify(mixed_void_calls.load() == 1, "混合 when_all 执行 void 子任务");

	std::atomic<int> other_done{ 0 };
	common::lazy_task<int> bad([]() -> int {
		throw std::runtime_error("all boom");
	});
	common::lazy_task<void> after_bad([&other_done] {
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		other_done.fetch_add(1);
	});
	auto failing_all = common::when_all(bad, after_bad);
	bool caught = false;
	try {
		(void)failing_all.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught && other_done.load() == 1, "when_all 异常不短路，等待全部完成并重抛");
	caught = false;
	try {
		(void)failing_all.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught && other_done.load() == 1, "when_all 异常结果缓存");

	common::lazy_task<void> first_error([] { throw std::runtime_error("first"); });
	common::lazy_task<void> second_error([] { throw std::logic_error("second"); });
	auto ordered = common::when_all(first_error, second_error);
	bool got_first = false;
	try {
		ordered.get();
	}
	catch (const std::runtime_error&) {
		got_first = true;
	}
	catch (...) {
	}
	aver::verify(got_first, "when_all 按参数顺序重抛第一个异常");

	common::thread_pool pool(4);
	std::vector<int> stop_data{ 1, 2, 3 };
	auto stop_a = common::for_each(stop_data, [](int, std::stop_token) {}) | pool;
	auto stop_b = common::for_each(stop_data, [](int) {}) | pool;
	auto joined = common::when_all(stop_a, stop_b);
	aver::verify(!stop_a.get_stop_token().stop_requested()
		&& !stop_b.get_stop_token().stop_requested(), "when_all 构造不触发子任务 stop");
	aver::verify(joined.request_stop(), "when_all request_stop 返回 true");
	aver::verify(stop_a.get_stop_token().stop_requested()
		&& stop_b.get_stop_token().stop_requested(), "when_all stop 传播到所有子任务");
	aver::verify(joined.get_stop_token().stop_requested(), "when_all 组合 stop_token 已触发");

	auto linked_source = std::make_shared<std::stop_source>();
	auto linked_child = common::detail::make_stop_task<int>([] { return 1; }, linked_source);
	auto linked_all = common::when_all(linked_child);
	linked_source->request_stop();
	aver::verify(linked_all.get_stop_token().stop_requested(),
		"when_all 构造后上游 request_stop 仍传播到组合 token");
}

// @brief when_any / when_any_index：首个完成、variant 槽位、异常与 stop 抢占。
void test_when_any() {
	common::lazy_task<int> slow([] {
		std::this_thread::sleep_for(std::chrono::milliseconds(150));
		return 1;
	});
	common::lazy_task<int> fast([] { return 2; });
	auto any_task = common::when_any(slow, fast);
	using any_variant = std::variant<std::monostate, int, int>;
	static_assert(std::same_as<typename decltype(any_task)::value_type, any_variant>,
		"when_any variant 类型");
	const auto start = std::chrono::steady_clock::now();
	auto result = any_task.get();
	const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - start).count();
	aver::verify(result.index() == 2, "when_any 结果槽位对应最快任务");
	aver::verify(std::get<2>(result) == 2, "when_any 返回最快任务的值");
	aver::verify(elapsed < 100, "when_any 不等待慢任务完成");
	auto cached = any_task.get();
	aver::verify(cached.index() == 2 && std::get<2>(cached) == 2, "when_any 结果缓存");

	std::atomic<bool> gate{ false };
	common::lazy_task<void> void_slow([&gate] {
		while (!gate.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	});
	common::lazy_task<void> void_fast([&gate] {
		gate.store(true, std::memory_order_release);
	});
	auto void_any = common::when_any(void_slow, void_fast);
	static_assert(std::same_as<typename decltype(void_any)::value_type, std::size_t>,
		"全 void when_any 返回索引类型");
	aver::verify(void_any.get() == 1, "全 void when_any 返回最快任务索引");

	std::atomic<bool> index_gate{ false };
	common::lazy_task<int> index_slow([&index_gate] {
		while (!index_gate.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return 10;
	});
	common::lazy_task<void> index_fast([&index_gate] {
		index_gate.store(true, std::memory_order_release);
	});
	auto index_task = common::when_any_index(index_slow, index_fast);
	static_assert(std::same_as<typename decltype(index_task)::value_type, std::size_t>,
		"when_any_index 返回 lazy_task<size_t>");
	aver::verify(index_task.get() == 1, "when_any_index 返回最快任务索引");

	std::atomic<bool> mixed_gate{ false };
	common::lazy_task<void> mixed_slow([&mixed_gate] {
		while (!mixed_gate.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	});
	common::lazy_task<int> mixed_fast([&mixed_gate] {
		mixed_gate.store(true, std::memory_order_release);
		return 42;
	});
	auto mixed_any = common::when_any(mixed_slow, mixed_fast);
	using mixed_variant = std::variant<std::monostate, std::monostate, int>;
	static_assert(std::same_as<typename decltype(mixed_any)::value_type, mixed_variant>,
		"含 void 的 when_any 槽位类型");
	auto mixed_result = mixed_any.get();
	aver::verify(mixed_result.index() == 2 && std::get<2>(mixed_result) == 42,
		"void 占槽位的 when_any 结果正确");

	std::atomic<bool> void_gate{ false };
	common::lazy_task<int> value_slow([&void_gate] {
		while (!void_gate.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return 9;
	});
	common::lazy_task<void> value_fast([&void_gate] {
		void_gate.store(true, std::memory_order_release);
	});
	auto void_win = common::when_any(value_slow, value_fast);
	auto void_win_result = void_win.get();
	aver::verify(void_win_result.index() == 2
		&& std::is_same_v<std::decay_t<decltype(std::get<2>(void_win_result))>, std::monostate>,
		"void 任务获胜时对应槽位为 monostate");

	std::atomic<bool> boom_gate{ false };
	common::lazy_task<int> boom([&boom_gate]() -> int {
		boom_gate.store(true, std::memory_order_release);
		throw std::runtime_error("any boom");
	});
	common::lazy_task<int> sleeper([&boom_gate] {
		while (!boom_gate.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		return 3;
	});
	auto failing_any = common::when_any(boom, sleeper);
	bool caught = false;
	try {
		(void)failing_any.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught, "when_any 首个完成任务抛异常时重抛");
	caught = false;
	try {
		(void)failing_any.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught, "when_any 异常结果缓存");

	common::thread_pool pool(2);
	std::vector<int> loser_data(128, 1);
	std::atomic<int> loser_calls{ 0 };
	auto loser = common::for_each(loser_data, [&loser_calls](int, std::stop_token token) {
		loser_calls.fetch_add(1);
		for (int i = 0; i < 50 && !token.stop_requested(); ++i) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}) | pool;
	common::lazy_task<int> winner([] { return 7; });
	auto stop_any = common::when_any(loser, winner);
	auto stop_result = stop_any.get();
	aver::verify(stop_result.index() == 2 && std::get<2>(stop_result) == 7,
		"when_any 快速任务获胜");
	aver::verify(loser.get_stop_token().stop_requested(), "when_any 胜出后触发未完成子任务 stop");
	loser.get();

	std::vector<int> cancel_data{ 1, 2 };
	auto cancel_a = common::for_each(cancel_data, [](int) {}) | pool;
	auto cancel_b = common::for_each(cancel_data, [](int) {}) | pool;
	auto cancel_any = common::when_any(cancel_a, cancel_b);
	aver::verify(cancel_any.request_stop(), "when_any request_stop 返回 true");
	aver::verify(cancel_a.get_stop_token().stop_requested()
		&& cancel_b.get_stop_token().stop_requested(), "when_any stop 传播到所有子任务");
}

// @brief 异常安全：用户回调异常不触发 stop_pool，池仍可用。
void test_exception_safety() {
	common::thread_pool pool(4);
	std::vector<int> data{ 1, 2, 3, 4, 5 };
	auto task = common::for_each(data, [](int value) {
		if (value == 3) {
			throw std::runtime_error("element fail");
		}
	}) | pool;
	bool threw = false;
	try {
		task.get();
	}
	catch (const std::runtime_error&) {
		threw = true;
	}
	aver::verify(threw, "for_each 回调异常经 get 重抛");
	threw = false;
	try {
		task.get();
	}
	catch (const std::runtime_error&) {
		threw = true;
	}
	aver::verify(threw, "异常结果被缓存并重抛");
	aver::verify(!pool.stop_requested(), "回调异常不触发 exception_policy::stop_pool");
	aver::verify(pool.submit([] { return 9; }).get() == 9, "异常后线程池仍可提交任务");
	pool.wait_for_idle();
	const auto stats = pool.snapshot();
	aver::verify(stats.submitted == stats.completed, "异常后 wait_for_idle 无泄漏任务");

	common::thread_pool predicate_pool(4);
	auto bad_all = common::all(data, [](int value) -> bool {
		if (value == 2) {
			throw std::logic_error("pred fail");
		}
		return true;
	}) | predicate_pool;
	bool pred_threw = false;
	try {
		(void)bad_all.get();
	}
	catch (const std::logic_error&) {
		pred_threw = true;
	}
	aver::verify(pred_threw && !predicate_pool.stop_requested(), "谓词异常传播且不停止线程池");

	common::thread_pool single(1, common::thread_pool::exception_policy::stop_pool);
	std::atomic<bool> caught_inside{ false };
	auto outer = single.submit([&] {
		std::vector<int> nested{ 1, 2, 3 };
		auto nested_task = common::for_each(nested, [](int value) {
			if (value == 2) {
				throw std::runtime_error("nested fail");
			}
		}) | single;
		try {
			nested_task.get();
		}
		catch (const std::runtime_error&) {
			caught_inside.store(true);
		}
	});
	outer.get();
	aver::verify(caught_inside.load(), "worker 内嵌套 get 抛异常被捕获");
	aver::verify(!single.stop_requested(), "嵌套异常不触发 stop_pool");
	single.wait_for_idle();
	aver::verify(single.submit([] { return 1; }).get() == 1, "单线程池嵌套异常后仍可用");
	single.wait_for_idle();
	const auto single_stats = single.snapshot();
	aver::verify(single_stats.submitted == single_stats.completed, "单线程池无任务泄漏");
}

// @brief thread_pool::current()、try_run_one() 与 worker-assist 死锁回归四个场景。
void test_worker_assist_and_deadlock() {
	aver::verify(common::thread_pool::current() == nullptr, "主线程 current() 为 nullptr");
	{
		common::thread_pool pool(1);
		auto current_ok = pool.submit([&pool] {
			return common::thread_pool::current() == &pool;
		});
		aver::verify(current_ok.get(), "worker 内 current() 返回所属线程池");
		aver::verify(common::thread_pool::current() == nullptr, "主线程 current() 仍为 nullptr");

		std::atomic<bool> release{ false };
		std::atomic<bool> blocker_started{ false };
		auto blocker = pool.submit([&release, &blocker_started] {
			blocker_started.store(true, std::memory_order_release);
			while (!release.load(std::memory_order_acquire)) {
				std::this_thread::yield();
			}
		});
		while (!blocker_started.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::atomic<bool> second_ran{ false };
		auto second = pool.submit([&second_ran] {
			second_ran.store(true, std::memory_order_release);
			return 42;
		});
		bool try_ok = false;
		for (int i = 0; i < 100000 && !try_ok; ++i) {
			try_ok = pool.try_run_one();
			if (!try_ok) {
				std::this_thread::yield();
			}
		}
		aver::verify(try_ok && second_ran.load(), "try_run_one 从队列取任务并执行");
		aver::verify(second.get() == 42, "try_run_one 执行的任务结果正确");
		release.store(true, std::memory_order_release);
		blocker.wait();
		pool.wait_for_idle();
	}

	// A. 1-worker 嵌套 get
	{
		auto pool = std::make_shared<common::thread_pool>(1);
		// 任务闭包只捕获裸指针（省一次 shared_ptr 引用计数）；即使闭包捕获 shared_ptr
		// 并持有最后一份引用，thread_pool 也已能在自身 worker 上安全析构（见场景 E）。
		auto* raw_pool = pool.get();
		std::atomic<long long> sum{ 0 };
		std::atomic<bool> finished{ false };
		const bool ok = run_with_timeout_ms(std::chrono::milliseconds(5000), [pool, raw_pool, &sum, &finished] {
			auto outer = pool->submit([raw_pool, &sum] {
				std::vector<int> data{ 1, 2, 3, 4, 5 };
				auto nested = common::for_each(data, [&sum](int value) {
					sum.fetch_add(value);
				}) | *raw_pool;
				nested.get();
			});
			outer.get();
			finished.store(true);
		});
		aver::verify(ok, "场景 A：1-worker 嵌套 get 无死锁");
		aver::verify(finished.load() && sum.load() == 15, "场景 A：嵌套结果正确");
		pool->wait_for_idle();
		const auto stats = pool->snapshot();
		aver::verify(stats.submitted == stats.completed, "场景 A：无泄漏任务");
	}

	// B. 4 worker 同时嵌套
	{
		auto pool = std::make_shared<common::thread_pool>(4);
		auto* raw_pool = pool.get();
		std::atomic<int> results{ 0 };
		const bool ok = run_with_timeout_ms(std::chrono::milliseconds(5000), [pool, raw_pool, &results] {
			std::vector<std::future<int>> futures;
			for (int t = 0; t < 4; ++t) {
				futures.push_back(pool->submit([raw_pool, t, &results] {
					std::vector<int> data{ 1, 2, 3, 4 };
					std::atomic<int> local{ 0 };
					auto nested = common::for_each(data, [&local](int value) {
						local.fetch_add(value);
					}) | *raw_pool;
					nested.get();
					results.fetch_add(local.load() == 10 ? 1 : 0);
					return t;
				}));
			}
			for (auto& future : futures) {
				future.get();
			}
		});
		aver::verify(ok, "场景 B：全 worker 同时嵌套无死锁");
		aver::verify(results.load() == 4, "场景 B：4 个嵌套结果正确");
		pool->wait_for_idle();
		const auto stats = pool->snapshot();
		aver::verify(stats.submitted == stats.completed, "场景 B：无泄漏任务");
	}

	// C. 嵌套深度 2
	{
		auto pool = std::make_shared<common::thread_pool>(1);
		auto* raw_pool = pool.get();
		std::atomic<long long> total{ 0 };
		const bool ok = run_with_timeout_ms(std::chrono::milliseconds(5000), [pool, raw_pool, &total] {
			auto outer = pool->submit([raw_pool, &total] {
				std::vector<int> outer_data{ 1, 2, 3, 4 };
				auto outer_task = common::for_each(outer_data, [raw_pool, &total](int value) {
					std::vector<int> inner_data{ value, value * 2 };
					std::atomic<int> inner_sum{ 0 };
					auto inner_task = common::for_each(inner_data, [&inner_sum](int item) {
						inner_sum.fetch_add(item);
					}) | *raw_pool;
					inner_task.get();
					total.fetch_add(inner_sum.load());
				}) | *raw_pool;
				outer_task.get();
			});
			outer.get();
		});
		aver::verify(ok, "场景 C：嵌套深度 2 无死锁");
		aver::verify(total.load() == 30, "场景 C：嵌套结果正确");
		pool->wait_for_idle();
		const auto stats = pool->snapshot();
		aver::verify(stats.submitted == stats.completed, "场景 C：无泄漏任务");
	}

	// D. 嵌套与普通 submit 混杂
	{
		auto pool = std::make_shared<common::thread_pool>(2);
		auto* raw_pool = pool.get();
		std::atomic<int> nested_done{ 0 };
		std::atomic<int> normal_done{ 0 };
		const bool ok = run_with_timeout_ms(std::chrono::milliseconds(5000),
			[pool, raw_pool, &nested_done, &normal_done] {
				auto nested_future = pool->submit([raw_pool, &nested_done] {
					std::vector<int> data(64, 1);
					auto nested = common::for_each(data, [&nested_done](int) {
						nested_done.fetch_add(1);
					}) | *raw_pool;
					nested.get();
				});
				std::thread submitter([raw_pool, &normal_done] {
					std::vector<std::future<int>> ordinary;
					for (int i = 0; i < 50; ++i) {
						ordinary.push_back(raw_pool->submit([&normal_done, i] {
							normal_done.fetch_add(1);
							return i;
						}));
					}
					for (int i = 0; i < 50; ++i) {
						if (ordinary[static_cast<std::size_t>(i)].get() != i) {
							normal_done.fetch_add(1000);
						}
					}
				});
				submitter.join();
				nested_future.get();
			});
		aver::verify(ok, "场景 D：嵌套与普通 submit 混杂无死锁");
		aver::verify(nested_done.load() == 64, "场景 D：嵌套任务完成");
		aver::verify(normal_done.load() == 50, "场景 D：普通任务全部完成");
		pool->wait_for_idle();
		const auto stats = pool->snapshot();
		aver::verify(stats.submitted == stats.completed, "场景 D：无泄漏任务");
	}

	// E. 任务闭包捕获 shared_ptr 且持有最后一份引用：句柄在池自身 worker 上析构也必须安全
	{
		struct release_probe {
			std::shared_ptr<common::thread_pool> holder;
			std::atomic<bool>* released;
			~release_probe() {
				holder.reset();  // 在 task 对象析构线程（此处为池自身 worker）释放最后一份 shared_ptr
				released->store(true, std::memory_order_release);
			}
		};
		std::atomic<bool> started{ false };
		std::atomic<bool> proceed{ false };
		std::atomic<bool> released{ false };
		auto pool = std::make_shared<common::thread_pool>(2);
		auto* raw = pool.get();
		release_probe probe{ pool, &released };
		auto future = raw->submit([probe = std::move(probe), &started, &proceed]() mutable {
			auto inner = probe.holder->submit([] { return 21; });
			started.store(true, std::memory_order_release);
			while (!proceed.load(std::memory_order_acquire)) {
				std::this_thread::yield();
			}
			return inner.get() * 2;
		});
		pool.reset();  // 主线程放手：闭包中的 holder 成为最后一份 shared_ptr
		while (!started.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		proceed.store(true, std::memory_order_release);
		aver::verify(future.get() == 42, "场景 E：闭包自持 thread_pool 并嵌套提交结果正确");
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!released.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::yield();
		}
		aver::verify(released.load(std::memory_order_acquire), "场景 E：最后一份 shared_ptr 在 worker 上安全释放");
	}
}

// @brief 组合嵌套：when_all(when_any(a, b), c) 与 then 链。
void test_composition_nested() {
	common::thread_pool pool(4);
	std::atomic<int> adaptor_calls{ 0 };
	std::vector<int> data{ 1, 2, 3 };
	auto a = common::for_each(data, [&adaptor_calls](int) {
		adaptor_calls.fetch_add(1);
	}) | pool;
	auto b = common::lazy_task<int>([&adaptor_calls] {
		while (adaptor_calls.load(std::memory_order_acquire) < 3) {
			std::this_thread::yield();
		}
		return 7;
	});
	auto c = common::lazy_task<int>([] { return 9; });
	auto inner = common::when_any(a, b);
	auto outer = common::when_all(inner, c);
	auto chained = outer.then([](std::tuple<std::variant<std::monostate, std::monostate, int>, int> values) {
		int bonus = 0;
		const auto& any_value = std::get<0>(values);
		if (any_value.index() == 2) {
			bonus = std::get<2>(any_value);
		}
		return std::get<1>(values) + bonus;
	});
	aver::verify(adaptor_calls.load() == 0, "组合构造与 then 均不执行回调");
	const int value = chained.get();
	aver::verify(value == 9 || value == 16, "嵌套组合与 then 链结果正确");
	aver::verify(chained.get() == value, "嵌套组合结果缓存");
	aver::verify(adaptor_calls.load() == 3, "嵌套组合仅触发一次底层 for_each");
}

// @brief 深 then 链：堆上协程帧 + 对称转移，执行/销毁栈深度均为 O(1)。
void test_deep_then_chain() {
	constexpr int kDepth = 4096;
	common::lazy_task<int> chain([] { return 0; });
	for (int i = 0; i < kDepth; ++i) {
		chain = chain.then([](int value) { return value + 1; });
	}
	aver::verify(chain.get() == kDepth, "深 then 链对称转移无栈溢出且结果正确");
	aver::verify(chain.get() == kDepth, "深 then 链结果缓存");

	common::lazy_task<int> throwing([]() -> int { throw std::runtime_error("deep then"); });
	for (int i = 0; i < 2048; ++i) {
		throwing = throwing.then([](int value) { return value + 1; });
	}
	bool caught = false;
	try {
		(void)throwing.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught, "深 then 链异常传播不爆栈且清理上游");
}

// @brief compute_chunk_size 边界。
void test_compute_chunk_size() {
	using common::detail::compute_chunk_size;
	aver::verify(compute_chunk_size(0, 4) == 1, "chunk: n=0 返回 1");
	aver::verify(compute_chunk_size(10, 4) == 1, "chunk: n <= workers*4 返回 1");
	aver::verify(compute_chunk_size(100, 4) == 6, "chunk: n / (workers*4)");
	aver::verify(compute_chunk_size(10, 0) == 1, "chunk: workers=0 返回 1");
}

// @brief 自定义 executor 测试替身：按成员函数约定满足 executor 概念，内联执行并记录投递次数。
struct inline_test_executor {
	std::atomic<std::size_t> submitted{ 0 };
	std::atomic<std::size_t> worker_thread_hash{ 0 };
	std::atomic<bool> stopped{ false };

	std::size_t worker_count() const noexcept { return 1; }

	bool submit_work(std::move_only_function<void()> work) noexcept {
		if (stopped.load(std::memory_order_acquire)) {
			return false;
		}
		submitted.fetch_add(1, std::memory_order_relaxed);
		worker_thread_hash.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
			std::memory_order_release);
		work();
		return true;
	}

	bool is_worker_of() const noexcept { return false; }
	bool try_run_one() noexcept { return false; }
	bool stop_requested() const noexcept { return stopped.load(std::memory_order_acquire); }
};

// @brief 测试用外部协程类型：验证任意协程可通过 operator co_await 等待 lazy_task。
template <typename T>
struct await_test_coro {
	struct promise_type {
		std::optional<T> value;
		std::exception_ptr error;

		await_test_coro get_return_object() {
			return await_test_coro{ std::coroutine_handle<promise_type>::from_promise(*this) };
		}
		std::suspend_always initial_suspend() noexcept { return {}; }
		std::suspend_always final_suspend() noexcept { return {}; }
		void return_value(T result) { value.emplace(std::move(result)); }
		void unhandled_exception() noexcept { error = std::current_exception(); }
	};
	using handle_type = std::coroutine_handle<promise_type>;
	handle_type handle{};
	explicit await_test_coro(handle_type h) noexcept : handle(h) {}
	await_test_coro(const await_test_coro&) = delete;
	await_test_coro& operator=(const await_test_coro&) = delete;
	~await_test_coro() {
		if (handle) {
			handle.destroy();
		}
	}
	void resume() {
		if (handle && !handle.done()) {
			handle.resume();
		}
	}
	[[nodiscard]] bool done() const noexcept { return handle && handle.done(); }
	T result() {
		if (handle.promise().error) {
			std::rethrow_exception(handle.promise().error);
		}
		return *handle.promise().value;
	}
};

template <>
struct await_test_coro<void> {
	struct promise_type {
		std::exception_ptr error;

		await_test_coro get_return_object() {
			return await_test_coro{ std::coroutine_handle<promise_type>::from_promise(*this) };
		}
		std::suspend_always initial_suspend() noexcept { return {}; }
		std::suspend_always final_suspend() noexcept { return {}; }
		void return_void() const noexcept {}
		void unhandled_exception() noexcept { error = std::current_exception(); }
	};
	using handle_type = std::coroutine_handle<promise_type>;
	handle_type handle{};
	explicit await_test_coro(handle_type h) noexcept : handle(h) {}
	await_test_coro(const await_test_coro&) = delete;
	await_test_coro& operator=(const await_test_coro&) = delete;
	~await_test_coro() {
		if (handle) {
			handle.destroy();
		}
	}
	void resume() {
		if (handle && !handle.done()) {
			handle.resume();
		}
	}
	[[nodiscard]] bool done() const noexcept { return handle && handle.done(); }
	void result() {
		if (handle.promise().error) {
			std::rethrow_exception(handle.promise().error);
		}
	}
};

inline await_test_coro<int> await_two_tasks(common::lazy_task<int> first,
	common::lazy_task<int> second) {
	const int a = co_await first;
	const int b = co_await second;
	co_return a + b;
}

inline await_test_coro<int> await_one_plus(common::lazy_task<int> task, int increment) {
	const int value = co_await task;
	co_return value + increment;
}

// @brief executor 抽象特征：thread_pool 兼容、自定义 executor 成员约定、for_each/all/any 泛化。
void test_executor_abstraction() {
	static_assert(common::executor<common::thread_pool>, "thread_pool 满足 executor");
	static_assert(common::executor<inline_test_executor>, "自定义 executor 满足 executor");

	inline_test_executor exec;
	std::vector<int> data{ 1, 2, 3, 4 };
	std::atomic<int> sum{ 0 };
	auto each = common::for_each(data, [&sum](int value) {
		sum.fetch_add(value, std::memory_order_relaxed);
	}) | exec;
	aver::verify(exec.submitted.load() == 0, "自定义 executor 构造不投递");
	each.get();
	aver::verify(sum.load() == 10, "for_each 在自定义 executor 上执行");
	aver::verify(exec.submitted.load() > 0, "自定义 executor 收到提交任务");

	auto all_task = common::all(data, [](int value) { return value > 0; }) | exec;
	aver::verify(all_task.get() == true, "all 在自定义 executor 上执行");
	auto any_task = common::any(data, [](int value) { return value == 3; }) | exec;
	aver::verify(any_task.get() == true, "any 在自定义 executor 上执行");
}

// @brief schedule_from / transfer：目标 executor 发布、跨池执行与异常/拒绝处理。
void test_schedule_from_and_transfer() {
	inline_test_executor inline_exec;
	std::atomic<int> runs{ 0 };
	auto base = common::lazy_task<int>([&runs] {
		runs.fetch_add(1, std::memory_order_relaxed);
		return 5;
	});
	auto delivered = common::schedule_from(base, inline_exec);
	aver::verify(inline_exec.submitted.load() == 0, "schedule_from 构造不投递");
	aver::verify(delivered.get() == 5, "schedule_from 返回上游结果");
	aver::verify(inline_exec.submitted.load() == 1, "schedule_from 投递一次发布任务");
	aver::verify(delivered.get() == 5 && inline_exec.submitted.load() == 1, "schedule_from 结果缓存");

	auto failing = common::lazy_task<int>([]() -> int {
		throw std::runtime_error("schedule_from upstream");
	});
	auto delivered_fail = common::schedule_from(failing, inline_exec);
	bool caught = false;
	try {
		(void)delivered_fail.get();
	}
	catch (const std::runtime_error& error) {
		caught = std::string(error.what()) == "schedule_from upstream";
	}
	aver::verify(caught, "schedule_from 透传上游异常");
	aver::verify(inline_exec.submitted.load() == 2, "schedule_from 异常也经 executor 发布");

	inline_test_executor stopped_exec;
	stopped_exec.stopped.store(true, std::memory_order_release);
	auto rejected = common::schedule_from(common::lazy_task<int>([] { return 1; }), stopped_exec);
	bool rejected_ok = false;
	try {
		(void)rejected.get();
	}
	catch (const std::runtime_error&) {
		rejected_ok = true;
	}
	aver::verify(rejected_ok, "schedule_from 遇到拒绝投递的 executor 抛异常");

	std::atomic<int> void_runs{ 0 };
	inline_test_executor void_exec;
	auto void_delivered = common::schedule_from(
		common::lazy_task<void>([&void_runs] { void_runs.fetch_add(1); }), void_exec);
	void_delivered.get();
	aver::verify(void_runs.load() == 1 && void_exec.submitted.load() == 1,
		"schedule_from 支持 void 任务");

	auto schedule_source = std::make_shared<std::stop_source>();
	auto schedule_upstream = common::detail::make_stop_task<int>([] { return 3; }, schedule_source);
	auto schedule_late = common::schedule_from(schedule_upstream, inline_exec);
	schedule_source->request_stop();
	aver::verify(schedule_late.get_stop_token().stop_requested(),
		"schedule_from 构造后上游 request_stop 仍传播到下游 token");

	common::thread_pool pool(2);
	const std::size_t main_hash = std::hash<std::thread::id>{}(std::this_thread::get_id());
	std::atomic<std::size_t> worker_hash{ 0 };
	std::atomic<int> transfer_runs{ 0 };
	auto producer = common::lazy_task<int>([&] {
		transfer_runs.fetch_add(1, std::memory_order_relaxed);
		worker_hash.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
			std::memory_order_release);
		return 9;
	});
	auto moved = common::transfer(producer, pool);
	aver::verify(transfer_runs.load() == 0, "transfer 构造不执行上游");
	aver::verify(moved.get() == 9, "transfer 返回上游结果");
	aver::verify(transfer_runs.load() == 1, "transfer 上游只执行一次");
	aver::verify(moved.get() == 9 && transfer_runs.load() == 1, "transfer 结果缓存");
	aver::verify(worker_hash.load() != main_hash, "transfer 上游在线程池 worker 上执行");

	auto transfer_fail = common::transfer(common::lazy_task<int>([]() -> int {
		throw std::runtime_error("transfer upstream");
	}), pool);
	bool transfer_caught = false;
	try {
		(void)transfer_fail.get();
	}
	catch (const std::runtime_error& error) {
		transfer_caught = std::string(error.what()) == "transfer upstream";
	}
	aver::verify(transfer_caught, "transfer 透传上游异常");

	auto transfer_rejected = common::transfer(common::lazy_task<int>([] { return 1; }), stopped_exec);
	bool transfer_rejected_ok = false;
	try {
		(void)transfer_rejected.get();
	}
	catch (const std::runtime_error&) {
		transfer_rejected_ok = true;
	}
	aver::verify(transfer_rejected_ok, "transfer 遇到拒绝投递的 executor 抛异常");

	std::atomic<int> moved_void_runs{ 0 };
	auto moved_void = common::transfer(
		common::lazy_task<void>([&moved_void_runs] { moved_void_runs.fetch_add(1); }), pool);
	moved_void.get();
	aver::verify(moved_void_runs.load() == 1, "transfer 支持 void 任务");

	auto transfer_source = std::make_shared<std::stop_source>();
	auto transfer_upstream = common::detail::make_stop_task<int>([] { return 3; }, transfer_source);
	auto transfer_late = common::transfer(transfer_upstream, pool);
	transfer_source->request_stop();
	aver::verify(transfer_late.get_stop_token().stop_requested(),
		"transfer 构造后上游 request_stop 仍传播到下游 token");

	// 单 worker 池内嵌套 transfer：等待时协助执行队列任务，不发生死锁。
	common::thread_pool single(1);
	std::atomic<int> nested_value{ 0 };
	const bool nested_ok = run_with_timeout_ms(std::chrono::milliseconds(5000),
		[&single, &nested_value] {
			auto future = single.submit([&single, &nested_value] {
				auto inner = common::lazy_task<int>([] { return 11; });
				nested_value = common::transfer(inner, single).get();
			});
			future.get();
		});
	aver::verify(nested_ok, "单 worker 池内嵌套 transfer 无死锁");
	aver::verify(nested_value.load() == 11, "单 worker 池内嵌套 transfer 结果正确");

	// 单 worker 池的 worker 在 get() 内等待另一个池完成的任务：跨池续体必须能唤醒等待者。
	common::thread_pool single_waiter(1);
	common::thread_pool other_executor(2);
	std::atomic<bool> release_other{ false };
	std::atomic<int> cross_value{ 0 };
	std::binary_semaphore started_other{ 0 };
	std::binary_semaphore entered_wait{ 0 };
	auto cross_task = common::lazy_task<int>([&] {
		started_other.release();
		release_other.wait(false, std::memory_order_acquire);
		return 21;
	});
	aver::verify(common::start_on(cross_task, other_executor), "跨池唤醒测试任务启动成功");
	started_other.acquire();
	const bool cross_ok = run_with_timeout_ms(std::chrono::milliseconds(5000), [&] {
		auto waiter = single_waiter.submit([&] {
			entered_wait.release();
			cross_value.store(cross_task.get(), std::memory_order_release);
		});
		entered_wait.acquire();
		release_other.store(true, std::memory_order_release);
		release_other.notify_all();
		waiter.get();
	});
	aver::verify(cross_ok && cross_value.load(std::memory_order_acquire) == 21,
		"单 worker 池跨池回调唤醒等待者无死锁");
	other_executor.wait_for_idle();
	pool.wait_for_idle();
}

// @brief let_value / let_error / let_stopped：动态接续、异常恢复、停止恢复与 stop 传播。
void test_let_adaptors() {
	std::atomic<int> base_runs{ 0 };
	std::atomic<int> inner_runs{ 0 };
	auto base = common::lazy_task<int>([&base_runs] {
		base_runs.fetch_add(1);
		return 10;
	});
	auto chained = common::let_value(base, [&inner_runs](int value) {
		return common::lazy_task<int>([value, &inner_runs] {
			inner_runs.fetch_add(1);
			return value * 2;
		});
	});
	aver::verify(base_runs.load() == 0 && inner_runs.load() == 0, "let_value 构造不求值");
	aver::verify(chained.get() == 20, "let_value 结果正确");
	aver::verify(chained.get() == 20 && base_runs.load() == 1 && inner_runs.load() == 1,
		"let_value 结果缓存且只运行一次");

	std::atomic<int> void_runs{ 0 };
	auto void_upstream = common::lazy_task<void>([&void_runs] { void_runs.fetch_add(1); });
	auto void_chained = common::let_value(void_upstream, [&void_runs] {
		return common::lazy_task<int>([&void_runs] {
			void_runs.fetch_add(1);
			return 7;
		});
	});
	aver::verify(void_runs.load() == 0, "let_value void 上游构造不求值");
	aver::verify(void_chained.get() == 7 && void_runs.load() == 2, "let_value 支持 void 上游");

	bool fn_called = false;
	auto ok = common::let_error(common::lazy_task<int>([] { return 4; }),
		[&fn_called](std::exception_ptr) {
			fn_called = true;
			return common::lazy_task<int>([] { return 99; });
		});
	aver::verify(ok.get() == 4 && !fn_called, "let_error 成功路径不调用 fn");

	auto recovered = common::let_error(
		common::lazy_task<int>([]() -> int { throw std::runtime_error("boom"); }),
		[](std::exception_ptr error) {
			bool matched = false;
			try {
				if (error) {
					std::rethrow_exception(error);
				}
			}
			catch (const std::runtime_error& e) {
				matched = std::string(e.what()) == "boom";
			}
			return common::lazy_task<int>([matched] { return matched ? 99 : -1; });
		});
	aver::verify(recovered.get() == 99, "let_error 捕获上游异常并恢复");

	std::atomic<bool> void_recovered{ false };
	auto void_error = common::let_error(
		common::lazy_task<void>([] { throw std::runtime_error("void boom"); }),
		[&void_recovered](std::exception_ptr) {
			return common::lazy_task<void>([&void_recovered] { void_recovered.store(true); });
		});
	void_error.get();
	aver::verify(void_recovered.load(), "let_error 支持 void 恢复");

	auto source = std::make_shared<std::stop_source>();
	source->request_stop();
	auto stopped_upstream = common::detail::make_stop_task<int>([] { return 3; }, source);
	auto stopped_recovered = common::let_stopped(stopped_upstream, [] {
		return common::lazy_task<int>([] { return 42; });
	});
	aver::verify(stopped_recovered.get() == 42, "let_stopped 在 stop 请求后运行恢复任务");

	bool stopped_fn_called = false;
	auto not_stopped = common::let_stopped(common::lazy_task<int>([] { return 8; }),
		[&stopped_fn_called] {
			stopped_fn_called = true;
			return common::lazy_task<int>([] { return 0; });
		});
	aver::verify(not_stopped.get() == 8 && !stopped_fn_called,
		"let_stopped 未停止时透传结果");

	auto upstream_source = std::make_shared<std::stop_source>();
	auto upstream_stop_task = common::detail::make_stop_task<int>([] { return 6; }, upstream_source);
	auto inner_source = std::make_shared<std::stop_source>();
	auto with_stop = common::let_value(upstream_stop_task, [inner_source](int value) {
		return common::detail::make_stop_task<int>([value] { return value + 1; }, inner_source);
	});
	aver::verify(with_stop.request_stop(), "let_value 外层 request_stop 生效");
	aver::verify(with_stop.get() == 7, "let_value stop 传播后仍完成任务");
	aver::verify(upstream_source->stop_requested(), "let_value 停止上游");
	aver::verify(inner_source->stop_requested(), "let_value 停止动态生成的下游");

	auto late_source = std::make_shared<std::stop_source>();
	auto late_upstream = common::detail::make_stop_task<int>([] { return 2; }, late_source);
	auto late_value = common::let_value(late_upstream, [](int value) {
		return common::lazy_task<int>([value] { return value + 1; });
	});
	late_source->request_stop();
	aver::verify(late_value.get_stop_token().stop_requested(),
		"let_value 构造后上游 request_stop 仍传播到下游 token");
}

// @brief split / bulk：多播一次求值、并行 bulk 调用、异常与 void。
void test_split_and_bulk() {
	std::atomic<int> runs{ 0 };
	auto base = common::lazy_task<int>([&runs] {
		runs.fetch_add(1);
		return 42;
	});
	auto shared = common::split(base);
	auto plus_one = shared.then([](int value) { return value + 1; });
	auto times_two = shared.then([](int value) { return value * 2; });
	int r1 = 0;
	int r2 = 0;
	std::thread t1([&plus_one, &r1] { r1 = plus_one.get(); });
	std::thread t2([&times_two, &r2] { r2 = times_two.get(); });
	t1.join();
	t2.join();
	aver::verify(r1 == 43 && r2 == 84, "split 多播派生结果正确");
	aver::verify(runs.load() == 1, "split 并发求值只执行一次");
	aver::verify(shared.get() == 42, "split 共享缓存结果");

	common::thread_pool pool(4);
	std::atomic<int> upstream_runs{ 0 };
	std::atomic<std::uint64_t> bulk_calls{ 0 };
	std::atomic<std::uint64_t> sum{ 0 };
	auto upstream = common::lazy_task<int>([&upstream_runs] {
		upstream_runs.fetch_add(1);
		return 10;
	});
	auto bulked = common::bulk(upstream, 200,
		[&bulk_calls, &sum](std::size_t index, int& value) {
			bulk_calls.fetch_add(1, std::memory_order_relaxed);
			sum.fetch_add(index + static_cast<std::uint64_t>(value), std::memory_order_relaxed);
		}, pool);
	aver::verify(upstream_runs.load() == 0 && bulk_calls.load() == 0, "bulk 构造不求值");
	aver::verify(bulked.get() == 10, "bulk 返回上游值");
	aver::verify(upstream_runs.load() == 1, "bulk 上游只执行一次");
	aver::verify(bulk_calls.load() == 200, "bulk 调用次数与 count 一致");
	const std::uint64_t expected = 199ULL * 200ULL / 2ULL + 200ULL * 10ULL;
	aver::verify(sum.load() == expected, "bulk 所有 index/value 正确");
	aver::verify(bulked.get() == 10 && bulk_calls.load() == 200, "bulk 结果缓存不重复执行");

	std::atomic<std::uint64_t> void_calls{ 0 };
	auto void_bulk = common::bulk(common::lazy_task<void>([] {}), 64,
		[&void_calls](std::size_t index) {
			void_calls.fetch_add(index + 1, std::memory_order_relaxed);
		}, pool);
	void_bulk.get();
	aver::verify(void_calls.load() == 64ULL * 65ULL / 2ULL, "bulk 支持 void 任务");

	bool bulk_threw = false;
	auto bad_bulk = common::bulk(common::lazy_task<int>([] { return 1; }), 100,
		[](std::size_t index, int&) {
			if (index == 5) {
				throw std::runtime_error("bulk boom");
			}
		}, pool);
	try {
		(void)bad_bulk.get();
	}
	catch (const std::runtime_error& error) {
		bulk_threw = std::string(error.what()) == "bulk boom";
	}
	aver::verify(bulk_threw, "bulk 回调异常传播到 get()");

	std::atomic<int> default_bulk_calls{ 0 };
	auto default_bulk = common::bulk(common::lazy_task<int>([] { return 3; }), 32,
		[&default_bulk_calls](std::size_t, int&) {
			default_bulk_calls.fetch_add(1, std::memory_order_relaxed);
		});
	aver::verify(default_bulk.get() == 3 && default_bulk_calls.load() == 32,
		"bulk 未指定 executor 时使用默认线程池");
	pool.wait_for_idle();
}

// @brief lazy_task 异步等待：外部协程 co_await 空闲任务（对称转移）与运行中任务（异步挂起恢复）。
void test_co_await_async() {
	const auto main_hash = std::hash<std::thread::id>{}(std::this_thread::get_id());
	std::atomic<int> once_runs{ 0 };
	std::atomic<std::size_t> inline_thread_hash{ 0 };
	common::lazy_task<int> first([&] {
		once_runs.fetch_add(1);
		inline_thread_hash.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
			std::memory_order_release);
		return 3;
	});
	common::lazy_task<int> second([] { return 4; });
	auto sync_coro = await_two_tasks(first, second);
	aver::verify(!sync_coro.done(), "测试协程初始未执行");
	sync_coro.resume();
	aver::verify(sync_coro.done(), "co_await 空闲任务内联驱动至完成");
	aver::verify(sync_coro.result() == 7, "co_await 结果正确");
	aver::verify(once_runs.load() == 1 && inline_thread_hash.load() == main_hash,
		"co_await 空闲任务在当前线程对称转移执行且只执行一次");

	common::thread_pool pool(2);
	std::binary_semaphore gate{ 0 };
	std::atomic<bool> started{ false };
	auto slow = common::lazy_task<int>([&gate, &started] {
		started.store(true, std::memory_order_release);
		started.notify_all();
		gate.acquire();
		return 30;
	});
	aver::verify(common::start_on(slow, pool), "start_on 投递成功");
	while (!started.load(std::memory_order_acquire)) {
		started.wait(false, std::memory_order_acquire);
	}
	auto async_coro = await_one_plus(slow, 1);
	async_coro.resume();
	aver::verify(!async_coro.done(), "co_await 运行中任务挂起父协程");
	gate.release();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!async_coro.done() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::yield();
	}
	aver::verify(async_coro.done(), "任务完成后异步恢复父协程");
	aver::verify(async_coro.result() == 31, "异步 co_await 结果正确");
	aver::verify(slow.get() == 30 && slow.ready(), "start_on 启动的任务可重复 get 缓存");

	auto failing = common::lazy_task<int>([]() -> int {
		throw std::runtime_error("await boom");
	});
	auto fail_coro = await_one_plus(failing, 1);
	fail_coro.resume();
	aver::verify(fail_coro.done(), "co_await 异常任务后父协程完成");
	bool caught = false;
	try {
		(void)fail_coro.result();
	}
	catch (const std::runtime_error& error) {
		caught = std::string(error.what()) == "await boom";
	}
	aver::verify(caught, "co_await 异常传播到父协程");
	pool.wait_for_idle();
}

// @brief 跨 pool then 链：then 的 Fn 始终在 get() 调用线程按链式顺序执行。
void test_cross_pool_then_order() {
	common::thread_pool pool_a(2);
	common::thread_pool pool_b(2);
	const std::thread::id main_id = std::this_thread::get_id();
	std::vector<int> values;
	std::vector<std::thread::id> callback_threads;
	std::atomic<std::size_t> producer_hash{ 0 };

	auto base = common::lazy_task<int>([&producer_hash] {
		producer_hash.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
			std::memory_order_release);
		return 1;
	});
	auto first_hop = common::transfer(base, pool_a);
	auto first_then = first_hop.then([&](int value) {
		values.push_back(value);
		callback_threads.push_back(std::this_thread::get_id());
		return value + 1;
	});
	auto second_hop = common::schedule_from(first_then, pool_b);
	auto final_then = second_hop.then([&](int value) {
		values.push_back(value);
		callback_threads.push_back(std::this_thread::get_id());
		return value * 10 + 5;
	});

	aver::verify(values.empty(), "跨 pool then 链构造不执行回调");
	aver::verify(final_then.get() == 25, "跨 pool then 链结果正确");
	aver::verify(values.size() == 2 && values[0] == 1 && values[1] == 2,
		"跨 pool then 链顺序保持");
	bool all_on_caller = callback_threads.size() == 2;
	for (const auto& id : callback_threads) {
		all_on_caller = all_on_caller && id == main_id;
	}
	aver::verify(all_on_caller, "then 的 Fn 在 get() 调用线程执行");
	aver::verify(producer_hash.load() != std::hash<std::thread::id>{}(main_id),
		"跨 pool 上游生产者在线程池 worker 上执行");
	aver::verify(final_then.get() == 25, "跨 pool then 链结果缓存");

	// 两个不同 pool 上的并行任务汇合后，then 仍在 get() 调用线程按顺序执行。
	std::vector<int> data_a{ 1, 2, 3 };
	std::vector<int> data_b{ 4, 5, 6 };
	std::atomic<int> sum_a{ 0 };
	std::atomic<int> sum_b{ 0 };
	auto task_a = common::for_each(data_a, [&sum_a](int value) {
		sum_a.fetch_add(value, std::memory_order_relaxed);
	}) | pool_a;
	auto task_b = common::for_each(data_b, [&sum_b](int value) {
		sum_b.fetch_add(value, std::memory_order_relaxed);
	}) | pool_b;
	std::vector<std::thread::id> joined_threads;
	auto joined = common::when_all(task_a, task_b).then([&joined_threads] {
		joined_threads.push_back(std::this_thread::get_id());
	});
	joined.get();
	aver::verify(sum_a.load() == 6 && sum_b.load() == 15, "跨 pool when_all 结果正确");
	aver::verify(joined_threads.size() == 1 && joined_threads[0] == main_id,
		"跨 pool when_all 后的 then 在 get() 调用线程执行");
	pool_a.wait_for_idle();
	pool_b.wait_for_idle();
}

// @brief fan-out 多等待者：运行中任务的多个 co_await 异步挂起不阻塞线程；then 下游 stop 隔离。
void test_fanout_waiters_and_stop_isolation() {
	common::thread_pool pool(2);
	std::binary_semaphore gate{ 0 };
	std::atomic<bool> started{ false };
	auto shared = common::lazy_task<int>([&gate, &started] {
		started.store(true, std::memory_order_release);
		started.notify_all();
		gate.acquire();
		return 50;
	});
	aver::verify(common::start_on(shared, pool), "fan-out start_on 投递成功");
	while (!started.load(std::memory_order_acquire)) {
		started.wait(false, std::memory_order_acquire);
	}

	auto waiter_one = await_one_plus(shared, 1);
	auto waiter_two = await_one_plus(shared, 2);
	std::atomic<int> resumed{ 0 };
	std::thread thread_one([&waiter_one, &resumed] {
		waiter_one.resume();
		resumed.fetch_add(1, std::memory_order_release);
	});
	std::thread thread_two([&waiter_two, &resumed] {
		waiter_two.resume();
		resumed.fetch_add(1, std::memory_order_release);
	});
	const auto suspend_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	while (resumed.load(std::memory_order_acquire) < 2
		&& std::chrono::steady_clock::now() < suspend_deadline) {
		std::this_thread::yield();
	}
	aver::verify(resumed.load(std::memory_order_acquire) == 2 && !shared.ready(),
		"多个 co_await 对运行中任务均挂起而非阻塞线程");
	gate.release();
	const auto done_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while ((!waiter_one.done() || !waiter_two.done())
		&& std::chrono::steady_clock::now() < done_deadline) {
		std::this_thread::yield();
	}
	thread_one.join();
	thread_two.join();
	aver::verify(waiter_one.done() && waiter_two.done(), "任务完成后所有等待者被恢复");
	aver::verify(waiter_one.result() == 51 && waiter_two.result() == 52,
		"fan-out 多等待者结果正确");

	auto source = std::make_shared<std::stop_source>();
	auto upstream = common::detail::make_stop_task<int>([] { return 5; }, source);
	auto branch_a = upstream.then([](int value) { return value + 1; });
	auto branch_b = upstream.then([](int value) { return value + 2; });
	aver::verify(branch_a.request_stop(), "then 下游 A request_stop 返回 true");
	aver::verify(source->stop_requested(), "then 下游 A 停止转发到上游叶子");
	aver::verify(branch_a.get_stop_token().stop_requested(), "then 下游 A 自身 token 已触发");
	aver::verify(!branch_b.get_stop_token().stop_requested(),
		"then 兄弟下游 B 的 token 不受 A 停止影响");
	aver::verify(branch_b.get() == 7, "兄弟下游 B 仍可完成求值");
	pool.wait_for_idle();
}

// @brief 深层嵌套 when_all / when_any：协程协调器挂起等待，调用栈深度保持 O(1)。
void test_deep_nested_combinators() {
	aver::verify(common::detail::default_combinator_pool().snapshot().thread_count >= 2,
		"默认组合子线程池至少 2 个 worker");
	constexpr int kAllDepth = 1024;
	common::lazy_task<int> all_chain([] { return 0; });
	for (int i = 0; i < kAllDepth; ++i) {
		all_chain = common::when_all(all_chain).then([](std::tuple<int> values) {
			return std::get<0>(values) + 1;
		});
	}
	const int all_value = all_chain.get();
	aver::verify(all_value == kAllDepth, "深嵌套 when_all 结果正确且不爆栈");

	constexpr int kAnyDepth = 1024;
	common::lazy_task<int> any_chain([] { return 0; });
	for (int i = 0; i < kAnyDepth; ++i) {
		any_chain = common::when_any(any_chain).then([](std::variant<std::monostate, int> value) {
			return std::get<1>(value) + 1;
		});
	}
	const int any_value = any_chain.get();
	aver::verify(any_value == kAnyDepth, "深嵌套 when_any 结果正确且不爆栈");
	common::detail::default_combinator_pool().wait_for_idle();
}

export void run() {
	test_lazy_task_core();
	test_lazy_task_then_and_exceptions();
	test_adaptors_basic();
	test_adaptors_input_only();
	test_short_circuit_and_stop_token();
	test_exactly_once_and_shared_get();
	test_when_all();
	test_when_any();
	test_exception_safety();
	test_worker_assist_and_deadlock();
	test_composition_nested();
	test_deep_then_chain();
	test_compute_chunk_size();
	test_executor_abstraction();
	test_schedule_from_and_transfer();
	test_let_adaptors();
	test_split_and_bulk();
	test_co_await_async();
	test_cross_pool_then_order();
	test_fanout_waiters_and_stop_isolation();
	test_deep_nested_combinators();
}
} // namespace lazy
} // namespace Test
