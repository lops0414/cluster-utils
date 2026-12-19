// @brief utils.console —— 异步格式化控制台：配置走 Property，队列走 mpmc_queue。
export module utils.console;

// @brief 文件流是否过滤 ANSI 转义码（可用编译定义覆盖）。
#ifndef UTILS_CONSOLE_STRIP_ANSI_FOR_FILE
#define UTILS_CONSOLE_STRIP_ANSI_FOR_FILE 1
#endif

import std;
import utils.aver;
import utils.property;
import utils.concurrency;

namespace utils {

	inline constexpr bool strip_ansi_for_file_stream =
		(UTILS_CONSOLE_STRIP_ANSI_FOR_FILE != 0);

	// @brief 按 1024 进制缩放容量数值。
	template <std::size_t N, typename T>
	constexpr T scale(T v) {
		if constexpr (N == 0) return v;
		else return scale<N - 1>(v * static_cast<T>(1024));
	}

	// @brief 容量单位。
	export enum class unit { b, kb, mb, gb };
	export using enum unit;

	// @brief 把数值按指定单位换算成字节数。
	export template <unit U, typename T>
		requires std::is_arithmetic_v<T>
	constexpr std::uint64_t usage(T v) {
		if constexpr (std::is_floating_point_v<T>) {
			return static_cast<std::uint64_t>(
				scale<static_cast<std::size_t>(U)>(static_cast<long double>(v))
				);
		}
		else {
			return static_cast<std::uint64_t>(
				scale<static_cast<std::size_t>(U)>(static_cast<unsigned long long>(v))
				);
		}
	}

	inline std::string timestamp_prefix() {
		auto now = std::chrono::system_clock::now();
		auto ms = std::chrono::time_point_cast<std::chrono::milliseconds>(now);
		std::chrono::zoned_time zt{ std::chrono::current_zone(), ms };
		return std::format("[{:%Y-%m-%d %H:%M:%S}] ", zt);
	}

	template <typename T>
	void drain_chunk(common::mpmc_queue<T>& queue, std::vector<T>& chunk, std::size_t limit) {
		for (std::size_t i = 0; i < limit; ++i) {
			auto item = queue.pop();
			if (!item) break;
			chunk.push_back(std::move(*item));
		}
	}

	template <typename T>
	void drain_all(common::mpmc_queue<T>& queue, std::vector<T>& batch) {
		while (auto item = queue.pop()) batch.push_back(std::move(*item));
	}

	// @brief 后台工作线程组：全部线程退出前执行最后一次 pull。
	class last_puller : public std::enable_shared_from_this<last_puller> {
	public:
		using StopFunc = std::function<bool()>;
		using WorkFunc = std::function<void(const StopFunc&)>;
		using PullFunc = std::function<void()>;

		static std::shared_ptr<last_puller> create(
			std::vector<WorkFunc> workers,
			PullFunc puller = nullptr
		) {
			auto p = std::shared_ptr<last_puller>(
				new last_puller(static_cast<std::ptrdiff_t>(workers.size()))
			);
			p->start(std::move(workers), std::move(puller));
			return p;
		}

		void request_stop() {
			bool expected = false;
			if (stop_.compare_exchange_strong(
				expected, true, std::memory_order_acq_rel
			)) {
				for (auto& t : threads_) {
					if (t.joinable()) t.detach();
				}
			}
		}

		~last_puller() { request_stop(); }
		bool is_stop_requested() const noexcept { return stop_.load(std::memory_order_acquire); }
		void wait_for_exit() noexcept { exit_latch_.wait(); }

	private:
		explicit last_puller(std::ptrdiff_t thread_count) : exit_latch_(thread_count) {}

		struct exit_guard {
			last_puller* self;
			~exit_guard() noexcept {
				if (self->running_count_.fetch_sub(1, std::memory_order_acq_rel) == 1
					&& self->puller_) {
					try {
						self->puller_();
					}
					catch (...) {

					}
				}
				self->exit_latch_.count_down();
			}
		};

		void start(std::vector<WorkFunc> workers, PullFunc puller) {
			running_count_.store(
				static_cast<int>(workers.size()),
				std::memory_order_release
			);
			puller_ = std::move(puller);
			auto self = shared_from_this();

			for (auto& w : workers) {
				threads_.emplace_back([self, w = std::move(w)]() {
					exit_guard guard{ self.get() };
					StopFunc stop = [self]() { return self->is_stop_requested(); };
					w(stop);
					});
			}
		}

		std::latch exit_latch_;
		std::atomic<bool> stop_{ false };
		std::atomic<int> running_count_{ 0 };
		std::vector<std::thread> threads_;
		PullFunc puller_;
	};

	// @brief 协程日志的同步状态节点（可侵入复用）。
	struct log_sync_state {
		std::atomic<void*> coro_handle{ nullptr };
		std::atomic<void*> pending_handle{ nullptr };
		std::atomic<bool> suspended{ false };
		std::atomic<bool> printed{ false }, caller_waiting{ false };
		std::size_t coro_frame_size = 0;
		std::atomic<int> ref_count{ 0 };
		log_sync_state* next = nullptr;
	};

	// @brief 侵入式智能指针：对象池与引用计数隐藏在内部。
	class sync_state_ptr {
	private:
		class sync_state_pool {
		private:

			struct alignas(16) tagged_head {
				log_sync_state* ptr{ nullptr };
				std::uint64_t tag{ 0 };
			};
			static_assert(sizeof(tagged_head) == 2 * sizeof(void*));
			static_assert(alignof(tagged_head) == 16);
			static_assert(std::is_trivially_copyable_v<tagged_head>);

			common::atomic16<tagged_head> head_{};

		public:
			sync_state_pool() = default;
			~sync_state_pool() {
				tagged_head current = head_.load(std::memory_order_acquire);
				while (current.ptr) {
					log_sync_state* next = current.ptr->next;
					delete current.ptr;
					current.ptr = next;
				}
			}

			sync_state_pool(const sync_state_pool&) = delete;
			sync_state_pool& operator=(const sync_state_pool&) = delete;

			log_sync_state* acquire() {
				tagged_head old = head_.load(std::memory_order_acquire);
				for (;;) {
					if (old.ptr == nullptr) {
						auto* p = new log_sync_state();
						p->ref_count.store(1, std::memory_order_relaxed);
						return p;
					}
					tagged_head desired{ old.ptr->next, old.tag + 1 };
					if (head_.compare_exchange_strong(old, desired, std::memory_order_acq_rel, std::memory_order_acquire)) {
						log_sync_state* p = old.ptr;
						p->printed.store(false, std::memory_order_relaxed);
						p->caller_waiting.store(false, std::memory_order_relaxed);
						p->coro_handle.store(nullptr, std::memory_order_relaxed);
						p->pending_handle.store(nullptr, std::memory_order_relaxed);
						p->suspended.store(false, std::memory_order_relaxed);
						p->ref_count.store(1, std::memory_order_relaxed);
						p->next = nullptr;
						return p;
					}
				}
			}

			void release(log_sync_state* p) {
				tagged_head old = head_.load(std::memory_order_acquire);
				for (;;) {
					p->next = old.ptr;
					tagged_head desired{ p, old.tag + 1 };
					if (head_.compare_exchange_strong(old, desired, std::memory_order_acq_rel, std::memory_order_acquire)) return;
				}
			}
		};

		static sync_state_pool& pool() {
			static sync_state_pool instance;
			return instance;
		}

		struct adopt_t {};
		explicit sync_state_ptr(log_sync_state* p, adopt_t) : m_ptr(p) {}

		log_sync_state* m_ptr = nullptr;

	public:
		sync_state_ptr() = default;
		explicit sync_state_ptr(log_sync_state* p) : m_ptr(p) {
			if (m_ptr) m_ptr->ref_count.fetch_add(1, std::memory_order_relaxed);
		}
		~sync_state_ptr() { reset(); }

		sync_state_ptr(const sync_state_ptr& other) : m_ptr(other.m_ptr) {
			if (m_ptr) m_ptr->ref_count.fetch_add(1, std::memory_order_relaxed);
		}

		sync_state_ptr(sync_state_ptr&& other) noexcept : m_ptr(other.m_ptr) {
			other.m_ptr = nullptr;
		}

		sync_state_ptr& operator=(const sync_state_ptr& other) {
			if (this != &other) {
				reset();
				m_ptr = other.m_ptr;
				if (m_ptr) m_ptr->ref_count.fetch_add(1, std::memory_order_relaxed);
			}
			return *this;
		}

		sync_state_ptr& operator=(sync_state_ptr&& other) noexcept {
			if (this != &other) {
				reset();
				m_ptr = other.m_ptr;
				other.m_ptr = nullptr;
			}
			return *this;
		}

		static sync_state_ptr acquire() {
			return sync_state_ptr(pool().acquire(), adopt_t{});
		}

		log_sync_state* get() const noexcept { return m_ptr; }
		log_sync_state& operator*() const noexcept { return *m_ptr; }
		log_sync_state* operator->() const noexcept { return m_ptr; }
		explicit operator bool() const noexcept { return m_ptr != nullptr; }

		void reset() {
			if (m_ptr) {
				if (m_ptr->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
					pool().release(m_ptr);
				}
				m_ptr = nullptr;
			}
		}

		int use_count() const noexcept {
			return m_ptr ? m_ptr->ref_count.load(std::memory_order_acquire) : 0;
		}
	};

	struct LogLocation {
		std::string file_name, function_name;
		std::uint32_t line = 0, column = 0;
	};

	// @brief 队列中的日志记录。
	struct LogRecord {
		std::uint64_t seq = 0;
		std::ostream* os = nullptr;
		LogLocation loc;
		std::string prefix, message;
		sync_state_ptr sync;
		std::size_t allocated_bytes = 0;
	};

	class lock_free_pid {
	private:
		std::atomic<std::int64_t> m_integral{ 0 }, m_last_error{ 0 }, m_last_time_us{ 0 };
		static constexpr double Kp = 32000.0, Ki = 1800.0, Kd = 6000.0, MAX_INTEGRAL = 10.0, MIN_INTEGRAL = -10.0;

	public:
		lock_free_pid() = default;

		std::int64_t update(std::int64_t current_bytes, std::int64_t target_bytes) {
			if (current_bytes <= target_bytes || target_bytes <= 0) {
				m_integral.store(
					static_cast<std::int64_t>(m_integral.load(std::memory_order_relaxed) * 0.90),
					std::memory_order_relaxed
				);
				m_last_error.store(0, std::memory_order_relaxed);
				return 0;
			}

			auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now().time_since_epoch()
			).count();
			std::int64_t last_time = m_last_time_us.exchange(now_us, std::memory_order_acq_rel);
			if (last_time == 0) return 0;

			double dt = static_cast<double>(now_us - last_time) / 1000000.0,
				error = static_cast<double>(current_bytes - target_bytes) / static_cast<double>(target_bytes);
			if (dt < 0.001) {
				double output_us = Kp * error;
				return static_cast<std::int64_t>(std::clamp(output_us, 0.0, 100000.0));
			}

			double p_out = Kp * error,
				old_integral = static_cast<double>(m_integral.load(std::memory_order_relaxed)) / 1000.0,
				new_integral = std::clamp(old_integral + error * dt, MIN_INTEGRAL, MAX_INTEGRAL);
			m_integral.store(static_cast<std::int64_t>(new_integral * 1000.0), std::memory_order_relaxed);

			double i_out = Ki * new_integral,
				old_error = static_cast<double>(
					m_last_error.exchange(
						static_cast<std::int64_t>(error * 1000.0),
						std::memory_order_acq_rel
					)
					) / 1000.0,
				derivative = (error - old_error) / dt,
				d_out = Kd * derivative,
				output_us = p_out + i_out + d_out;

			return static_cast<std::int64_t>(std::clamp(output_us, 0.0, 100000.0));
		}
	};

	// @brief 协程 awaitable：等待后台打印完成。
	struct log_awaiter {
		sync_state_ptr state;

		bool await_ready() const noexcept {
			return state->printed.load(std::memory_order_acquire);
		}

		bool await_suspend(std::coroutine_handle<> h) noexcept {
			if (state->printed.load(std::memory_order_acquire)) return false;
			state->pending_handle.store(h.address(), std::memory_order_release);
			state->suspended.store(true, std::memory_order_release);
			return true;
		}

		void await_resume() const noexcept {}
	};

	template <typename Promise>
	struct promise_awaiter {
		Promise* promise = nullptr;
		bool await_ready() noexcept { return false; }
		bool await_suspend(std::coroutine_handle<Promise> h) noexcept {
			promise = &h.promise();
			return false;
		}
		Promise* await_resume() noexcept { return promise; }
	};

	// @brief 异步日志句柄，可等待后台打印完成。
	export class log_future {
	public:
		struct promise_type {
			sync_state_ptr state = sync_state_ptr::acquire();

			void* operator new(std::size_t sz) {
				coro_frame_alloc_size() = sz;
				return ::operator new(sz);
			}

			void operator delete(void* ptr) noexcept { ::operator delete(ptr); }
			promise_type() { state->coro_frame_size = coro_frame_alloc_size(); }
			log_future get_return_object() { return log_future(state); }
			std::suspend_never initial_suspend() noexcept { return {}; }
			std::suspend_never final_suspend() noexcept { return {}; }
			void return_void() noexcept {
				state->printed.store(true, std::memory_order_release);
				state->printed.notify_all();
			}
			void unhandled_exception() { std::terminate(); }

		private:
			static std::size_t& coro_frame_alloc_size() {
				static thread_local std::size_t size = 0;
				return size;
			}
		};

		log_future() = default;
		explicit log_future(sync_state_ptr s) : m_state(std::move(s)) {}

		[[nodiscard]] const sync_state_ptr& state() const noexcept { return m_state; }

		// @brief 阻塞等待本条日志打印完成。
		void wait() const {
			if (m_state) {
				m_state->caller_waiting.store(true, std::memory_order_release);
				m_state->printed.wait(false, std::memory_order_acquire);
			}
		}

		bool is_active_wait() const noexcept { return m_state && m_state.use_count() > 1; }

	private:
		sync_state_ptr m_state;
	};

	struct async_print_access;

	// @brief 异步打印器：热队列入队、批量打印、超预算溢写并回放。
	export class async_print : public std::enable_shared_from_this<async_print> {
	private:
		inline static std::atomic<std::uint64_t> seq_counter{ 0 };
		friend struct async_print_access;

		static LogLocation decompose(const std::source_location& loc) {
			std::string_view full_path = loc.file_name();
			auto pos = full_path.find_last_of("\\/");
			std::string_view file_name = (pos == std::string_view::npos) ? full_path : full_path.substr(pos + 1);
			return { std::string(file_name), loc.function_name(), loc.line(), loc.column() };
		}

		static void append_to_buf(std::vector<char>& buf, const void* data, std::size_t sz) {
			const char* p = reinterpret_cast<const char*>(data);
			buf.insert(buf.end(), p, p + sz);
		}

		static void append_string_to_buf(std::vector<char>& buf, const std::string& s) {
			std::uint32_t len = static_cast<std::uint32_t>(s.size());
			append_to_buf(buf, &len, sizeof(len));
			if (len > 0) append_to_buf(buf, s.data(), len);
		}

		static void serialize_record_to_memory(std::vector<char>& buf, const LogRecord& r) {
			append_to_buf(buf, &r.seq, sizeof(r.seq));
			std::uint64_t stream_id = (r.os == &std::cout) ? 1 : ((r.os == &std::cerr) ? 2 : 0);
			append_to_buf(buf, &stream_id, sizeof(stream_id));
			append_to_buf(buf, &r.loc.line, sizeof(r.loc.line));
			append_to_buf(buf, &r.loc.column, sizeof(r.loc.column));
			append_string_to_buf(buf, r.loc.file_name);
			append_string_to_buf(buf, r.loc.function_name);
			append_string_to_buf(buf, r.prefix);
			append_string_to_buf(buf, r.message);
		}

		static std::string read_string(std::ifstream& in) {
			std::uint32_t len = 0;
			in.read(reinterpret_cast<char*>(&len), sizeof(len));
			if (len > 0) {
				std::string s(len, '\0');
				in.read(s.data(), len);
				return s;
			}
			return "";
		}

		static LogRecord deserialize_record(std::ifstream& in) {
			LogRecord r;
			in.read(reinterpret_cast<char*>(&r.seq), sizeof(r.seq));
			std::uint64_t stream_id = 0;
			in.read(reinterpret_cast<char*>(&stream_id), sizeof(stream_id));
			r.os = (stream_id == 1) ? &std::cout : ((stream_id == 2) ? &std::cerr : nullptr);
			in.read(reinterpret_cast<char*>(&r.loc.line), sizeof(r.loc.line));
			in.read(reinterpret_cast<char*>(&r.loc.column), sizeof(r.loc.column));
			r.loc.file_name = read_string(in);
			r.loc.function_name = read_string(in);
			r.prefix = read_string(in);
			r.message = read_string(in);
			r.sync.reset();
			r.allocated_bytes = 0;
			return r;
		}

		static std::size_t estimate_string_heap(const std::string& s) {
			const char* s_start = reinterpret_cast<const char*>(&s),
				* s_end = s_start + sizeof(std::string),
				* data_ptr = s.data();
			std::less<const char*> compare;
			if (compare(data_ptr, s_start) || !compare(data_ptr, s_end)) return s.capacity() + 1;
			return 0;
		}

		static constexpr std::size_t queue_node_overhead = sizeof(void*) * 2 + 16 + 16 + 16;

		static std::size_t calculate_record_footprint(const LogRecord& r, std::size_t coro_frame_sz) {
			std::size_t total = queue_node_overhead;
			total += estimate_string_heap(r.message) +
				estimate_string_heap(r.prefix) +
				estimate_string_heap(r.loc.file_name) +
				estimate_string_heap(r.loc.function_name) +
				coro_frame_sz;
			if (r.sync) total += sizeof(log_sync_state);
			return total;
		}

		async_print() {
			update_watermarks_from_budget(usage<mb>(128));
			std::remove(spill_filename.c_str());
			batch.reserve(1024);
		}

		static void strip_ansi_sequences(std::string& text) {
			if (text.find('\033') == std::string::npos) {
				return;
			}
			std::string filtered;
			filtered.reserve(text.size());
			for (std::size_t i = 0; i < text.size();) {
				if (static_cast<unsigned char>(text[i]) != 0x1B) {
					filtered.push_back(text[i++]);
					continue;
				}
				std::size_t j = i + 1;
				if (j < text.size() && text[j] == '[') {
					++j;
					while (j < text.size()) {
						const auto ch = static_cast<unsigned char>(text[j]);
						++j;
						if (ch >= 0x40 && ch <= 0x7E) break;
					}
				}
				else if (j < text.size()) {
					++j;
				}
				i = j;
			}
			text.swap(filtered);
		}

		static void deleter(async_print* ptr) { delete ptr; }
		friend class std::shared_ptr<async_print>;
		friend struct std::default_delete<async_print>;

	public:
		async_print(const async_print&) = delete;
		async_print& operator=(const async_print&) = delete;

		using PrefixFunc = std::string(*)();
		using PostPrintFunc = void(*)();

		// @brief 静态前缀。
		common::Property<std::string&> prefix{
			[this] {
				const auto sp = static_prefix_.load(std::memory_order_acquire);
				return sp ? *sp : std::string{};
			},
			[this](const std::string& v) {
				static_prefix_.store(std::make_shared<std::string>(v), std::memory_order_release);
			}
		};

		// @brief 动态前缀回调（优先于静态前缀）。
		common::Property<PrefixFunc&> prefix_callback{
			[this] { return prefix_func_.load(std::memory_order_acquire); },
			[this](const PrefixFunc& v) { prefix_func_.store(v, std::memory_order_release); }
		};

		// @brief std::cout 颜色转义序列。
		common::Property<std::string&> cout_color{
			[this] {
				const auto sp = cout_color_.load(std::memory_order_acquire);
				return sp ? *sp : std::string{};
			},
			[this](const std::string& v) {
				cout_color_.store(std::make_shared<std::string>(v), std::memory_order_release);
			}
		};

		// @brief std::cerr 颜色转义序列。
		common::Property<std::string&> cerr_color{
			[this] {
				const auto sp = cerr_color_.load(std::memory_order_acquire);
				return sp ? *sp : std::string{};
			},
			[this](const std::string& v) {
				cerr_color_.store(std::make_shared<std::string>(v), std::memory_order_release);
			}
		};

		// @brief 是否打印源码位置前缀。
		common::Property<bool&> source_location{
			[this] { return print_source_location_.load(std::memory_order_acquire); },
			[this](const bool& v) { print_source_location_.store(v, std::memory_order_release); }
		};

		// @brief 每条日志打印后的回调。
		common::Property<PostPrintFunc&> post_print{
			[this] { return post_print_func_.load(std::memory_order_acquire); },
			[this](const PostPrintFunc& v) { post_print_func_.store(v, std::memory_order_release); }
		};

		// @brief 内存预算（字节），超限触发溢写。
		common::Property<std::uint64_t&> memory_budget{
			[this] { return memory_budget_.load(std::memory_order_acquire); },
			[this](const std::uint64_t& v) { update_watermarks_from_budget(v); }
		};

	private:

		struct instance_holder {
			std::shared_ptr<async_print> ptr;
			~instance_holder() {
				if (ptr) {
					constexpr bool sync_exit = true;
					auto crew_ptr = ptr->crew_;
					ptr->stop_daemon();
					if (crew_ptr) {
						if constexpr (sync_exit) {
							crew_ptr->wait_for_exit();
						}
					}
				}
			}
		};

	public:

		// @brief 全局单例，首次访问时启动后台线程。
		static async_print& get() {
			static instance_holder holder = []() {
				auto p = std::shared_ptr<async_print>(new async_print(), &async_print::deleter);
				p->start_threads();
				return instance_holder{ p };
				}();
			return *(holder.ptr);
		}

	private:

		void stop_daemon() {
			stop_requested_.store(true, std::memory_order_release);
			if (crew_) {
				crew_->request_stop();
				crew_.reset();
			}
			spill_needed.store(1, std::memory_order_release);
			spill_needed.notify_all();
			replay_needed.store(1, std::memory_order_release);
			replay_needed.notify_all();
			work_available.store(1, std::memory_order_release);
			work_available.notify_all();
		}

		void start_threads() {
			auto self = shared_from_this();
			crew_ = last_puller::create({
				[self](const std::function<bool()>& stop) { self->print_loop(stop); },
				[self](const std::function<bool()>& stop) { self->spill_loop(stop); },
				[self](const std::function<bool()>& stop) { self->replay_loop(stop); }
				}, [self]() { self->on_thread_exit(); });
		}

		void on_thread_exit() {
			force_flush_remaining();
			std::remove(spill_filename.c_str());
		}

		bool is_stopped() const noexcept { return stop_requested_.load(std::memory_order_acquire); }

		void update_watermarks_from_budget(std::uint64_t budget_bytes) {
			std::uint64_t critical = budget_bytes,
				high = static_cast<std::uint64_t>(critical * 0.618),
				low = static_cast<std::uint64_t>(high * 0.382);
			if (low < 1024 * 1024) low = 1024 * 1024;
			if (high <= low) high = low + 2 * 1024 * 1024;
			if (critical <= high) critical = high + 4 * 1024 * 1024;

			memory_budget_.store(budget_bytes, std::memory_order_release);
			low_watermark.store(low, std::memory_order_release);
			high_watermark.store(high, std::memory_order_release);
			critical_watermark.store(critical, std::memory_order_release);
		}

		void enqueue_internal(std::ostream* os, std::string msg) {
			std::uint64_t seq = seq_counter.fetch_add(1, std::memory_order_relaxed);
			LogRecord record{ seq, os, LogLocation{}, "", std::move(msg), sync_state_ptr(), 0 };

			std::size_t footprint = calculate_record_footprint(record, 0);
			record.allocated_bytes = footprint;
			allocated_memory.fetch_add(footprint, std::memory_order_relaxed);
			hot_queue.push(std::move(record));

			int expected = 0;
			if (work_available.compare_exchange_strong(
				expected, 1, std::memory_order_release, std::memory_order_relaxed
			)) {
				work_available.notify_one();
			}
		}

		log_awaiter enqueue(
			std::ostream* os,
			std::source_location loc,
			std::string msg,
			sync_state_ptr sync_state
		) {
			std::string pfx;
			if (auto func = prefix_func_.load(std::memory_order_acquire)) pfx = func();
			else if (auto sp = static_prefix_.load(std::memory_order_acquire); sp && !sp->empty()) pfx = *sp;

			std::uint64_t seq = seq_counter.fetch_add(1, std::memory_order_relaxed);
			std::size_t coro_sz = sync_state ? sync_state->coro_frame_size : 0;
			LogRecord record{ seq, os, decompose(loc), std::move(pfx), std::move(msg), sync_state, 0 };

			std::size_t footprint = calculate_record_footprint(record, coro_sz),
				total_allocated = allocated_memory.fetch_add(footprint, std::memory_order_relaxed) + footprint;
			record.allocated_bytes = footprint;
			hot_queue.push(std::move(record));

			std::uint64_t current_high_wm = high_watermark.load(std::memory_order_acquire),
				current_critical_wm = critical_watermark.load(std::memory_order_acquire);

			if (total_allocated > current_high_wm) {
				int expected = 0;
				if (spill_needed.compare_exchange_strong(
					expected, 1, std::memory_order_release, std::memory_order_relaxed
				)) {
					spill_needed.notify_one();
				}
			}

			if ((total_allocated > current_critical_wm) || has_spilled_data()) {
				int expected = 0;
				if (spill_needed.compare_exchange_strong(
					expected, 1, std::memory_order_release, std::memory_order_relaxed
				)) {
					spill_needed.notify_one();
				}

				while (true) {
					auto cur_mem = allocated_memory.load(std::memory_order_acquire);
					bool spilled = has_spilled_data();
					std::uint64_t dynamic_critical_wm = critical_watermark.load(std::memory_order_acquire),
						dynamic_high_wm = high_watermark.load(std::memory_order_acquire);

					if (cur_mem <= dynamic_critical_wm && !spilled) break;

					std::int64_t effective_size = static_cast<std::int64_t>(cur_mem) + (spilled ? static_cast<std::int64_t>(dynamic_critical_wm) : 0),
						backoff_us = pid_controller.update(effective_size, static_cast<std::int64_t>(dynamic_high_wm));

					if (backoff_us > 0) std::this_thread::sleep_for(std::chrono::microseconds(backoff_us));
					else std::this_thread::yield();
				}
			}

			int expected = 0;
			if (work_available.compare_exchange_strong(
				expected, 1, std::memory_order_release, std::memory_order_relaxed
			)) {
				work_available.notify_one();
			}
			return log_awaiter{ sync_state };
		}

	private:
		bool has_spilled_data() const { return file_read_pos.load(std::memory_order_acquire) < committed_write_pos.load(std::memory_order_acquire); }
		bool has_printable_work() const { return !replay_queue.empty() || (!hot_queue.empty() && !has_spilled_data() && !is_spilling.load(std::memory_order_acquire)); }

		void print_loop(const std::function<bool()>& stop) {
			while (!stop()) {
				work_available.wait(0, std::memory_order_acquire);
				if (stop()) break;

				while (true) {
					if (stop()) break;
					bool printed = drain_and_print(stop);

					if (allocated_memory.load(std::memory_order_acquire) < low_watermark.load(std::memory_order_acquire)) {
						int expected = 0;
						if (replay_needed.compare_exchange_strong(
							expected, 1, std::memory_order_release, std::memory_order_relaxed
						)) {
							replay_needed.notify_one();
						}
					}

					if (!printed) {
						work_available.store(0, std::memory_order_release);
						if (!has_printable_work()) break;
						work_available.store(1, std::memory_order_release);
					}
				}
			}
		}

		void spill_loop(const std::function<bool()>& stop) {
			while (!stop()) {
				spill_needed.wait(0, std::memory_order_acquire);
				if (stop()) break;

				while (hot_queue.size() > 0 && allocated_memory.load(std::memory_order_acquire) > high_watermark.load(std::memory_order_acquire)) {
					if (stop()) break;
					spill_batch();
				}
				spill_needed.store(0, std::memory_order_release);
			}
		}

		void replay_loop(const std::function<bool()>& stop) {
			while (!stop()) {
				replay_needed.wait(0, std::memory_order_acquire);
				if (stop()) break;

				while (has_spilled_data() && !stop()) {
					if (replay_queue.size() > 0 && allocated_memory.load(std::memory_order_acquire) > high_watermark.load(std::memory_order_acquire)) {
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
						continue;
					}
					if (!replay_next_batch()) break;
				}
				replay_needed.store(0, std::memory_order_release);
			}
		}

		std::size_t calculate_dynamic_chunk_size() const {
			std::uint64_t current_mem = allocated_memory.load(std::memory_order_relaxed),
				hi_wm = high_watermark.load(std::memory_order_relaxed),
				cri_wm = critical_watermark.load(std::memory_order_relaxed);
			std::size_t backlog = hot_queue.size(), chunk_size = 64;

			if (current_mem > hi_wm) {
				double severity = static_cast<double>(current_mem - hi_wm) / static_cast<double>((std::max)(std::uint64_t(1), cri_wm - hi_wm));
				chunk_size += static_cast<std::size_t>(severity * 2048);
			}
			return std::clamp(chunk_size + backlog / 200, std::size_t(64), std::size_t(4096));
		}

		void spill_batch() {
			is_spilling.store(true, std::memory_order_release);
			std::size_t dynamic_chunk_size = calculate_dynamic_chunk_size();

			std::vector<LogRecord> popped_batch, disk_batch;
			drain_chunk(hot_queue, popped_batch, dynamic_chunk_size);

			if (popped_batch.empty()) {
				is_spilling.store(false, std::memory_order_release);
				return;
			}
			disk_batch.reserve(popped_batch.size());

			for (auto& r : popped_batch) {
				if (r.sync && r.sync->caller_waiting.load(std::memory_order_acquire)) {
					replay_queue.push(std::move(r));
				}
				else {
					if (r.sync) {
						r.sync->printed.store(true, std::memory_order_release);
						void* addr = r.sync->coro_handle.exchange(nullptr, std::memory_order_acq_rel);
						if (addr) std::coroutine_handle<>::from_address(addr).resume();
					}
					allocated_memory.fetch_sub(r.allocated_bytes, std::memory_order_relaxed);
					r.sync.reset();
					disk_batch.push_back(std::move(r));
				}
			}

			if (!disk_batch.empty()) {

				std::vector<char> ram_buf;
				ram_buf.reserve(65536);
				std::uint32_t count = static_cast<std::uint32_t>(disk_batch.size());
				append_to_buf(ram_buf, &count, sizeof(count));
				for (const auto& r : disk_batch) serialize_record_to_memory(ram_buf, r);

				active_writers.fetch_add(1, std::memory_order_acq_rel);
				while (reset_in_progress.load(std::memory_order_acquire)) {
					std::this_thread::yield();
				}

				std::uint64_t payload_size = ram_buf.size();
				std::uint64_t my_offset = file_write_pos.fetch_add(payload_size, std::memory_order_acq_rel);

				std::fstream out(spill_filename, std::ios::in | std::ios::out | std::ios::binary);
				if (!out) {
					std::ofstream create_file(spill_filename, std::ios::binary | std::ios::out);
					create_file.close();
					out.open(spill_filename, std::ios::in | std::ios::out | std::ios::binary);
				}

				if (out) {
					out.seekp(my_offset);
					out.write(ram_buf.data(), ram_buf.size());
					out.flush();
					out.close();
				}

				while (committed_write_pos.load(std::memory_order_acquire) != my_offset) {
					std::this_thread::yield();
				}
				committed_write_pos.store(my_offset + payload_size, std::memory_order_release);
				active_writers.fetch_sub(1, std::memory_order_release);

				enqueue_internal(
					&std::cout,
					std::format(">>> [Spill Worker C1] Spilled {} logs concurrently to single file.\n", count)
				);
			}

			is_spilling.store(false, std::memory_order_release);
			int expected = 0;
			if (work_available.compare_exchange_strong(
				expected, 1, std::memory_order_release, std::memory_order_relaxed
			)) {
				work_available.notify_one();
			}
		}

		bool replay_next_batch() {
			std::uint64_t cur_read = file_read_pos.load(std::memory_order_acquire);
			std::uint64_t cur_committed = committed_write_pos.load(std::memory_order_acquire);

			if (cur_read >= cur_committed) {
				try_recycle_spill_file();
				return false;
			}

			std::ifstream in(spill_filename, std::ios::binary);
			if (!in) return false;

			in.seekg(cur_read);
			std::uint32_t count = 0;
			in.read(reinterpret_cast<char*>(&count), sizeof(count));
			if (!in || count == 0) return false;

			std::vector<LogRecord> replayed;
			replayed.reserve(count);
			for (std::uint32_t i = 0; i < count; ++i) {
				replayed.push_back(deserialize_record(in));
			}

			std::uint64_t new_read_pos = in.tellg();
			in.close();

			file_read_pos.store(new_read_pos, std::memory_order_release);

			for (auto& item : replayed) {
				std::size_t footprint = calculate_record_footprint(item, 0);
				item.allocated_bytes = footprint;
				allocated_memory.fetch_add(footprint, std::memory_order_relaxed);
				replay_queue.push(std::move(item));
			}

			enqueue_internal(
				&std::cout,
				std::format(">>> [Replay Worker C2] Replayed {} logs concurrently from single file.\n", replayed.size())
			);

			int expected = 0;
			if (work_available.compare_exchange_strong(
				expected, 1, std::memory_order_release, std::memory_order_relaxed
			)) {
				work_available.notify_one();
			}

			try_recycle_spill_file();
			return true;
		}

		void try_recycle_spill_file() {
			if (file_read_pos.load(std::memory_order_acquire) >= committed_write_pos.load(std::memory_order_acquire)
				&& file_write_pos.load(std::memory_order_acquire) == committed_write_pos.load(std::memory_order_acquire)
				&& active_writers.load(std::memory_order_acquire) == 0) {

				bool expected = false;
				if (reset_in_progress.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
					if (active_writers.load(std::memory_order_acquire) == 0 &&
						file_read_pos.load(std::memory_order_acquire) >= file_write_pos.load(std::memory_order_acquire)) {

						std::ofstream trunc_file(spill_filename, std::ios::binary | std::ios::trunc);
						trunc_file.close();

						file_read_pos.store(0, std::memory_order_release);
						committed_write_pos.store(0, std::memory_order_release);
						file_write_pos.store(0, std::memory_order_release);
					}
					reset_in_progress.store(false, std::memory_order_release);
				}
			}
		}

		void output_records(std::vector<LogRecord>& ordered_batch) {
			auto cached_cout = cout_color_.load(std::memory_order_acquire),
				cached_cerr = cerr_color_.load(std::memory_order_acquire);
			std::string cached_cout_color = cached_cout ? *cached_cout : "",
				cached_cerr_color = cached_cerr ? *cached_cerr : "";

			bool flush_cout = false,
				flush_cerr = false,
				p_loc = print_source_location_.load(std::memory_order_relaxed);
			const char* reset = "\033[0m";
			PostPrintFunc post_print_callback = post_print_func_.load(std::memory_order_relaxed);

			static thread_local std::string print_buffer;
			auto& buf = print_buffer;

			for (auto& item : ordered_batch) {
				std::size_t bytes_to_free = item.allocated_bytes;
				bool is_internal = item.loc.file_name.empty();
				std::ostream* target_os = item.os;

				if (target_os) {
					buf.clear();
					const std::string& current_color = (target_os == &std::cout)
						? cached_cout_color
						: ((target_os == &std::cerr) ? cached_cerr_color : "");
					bool use_color = !current_color.empty();

					if (use_color) buf.append(current_color);
					if (!is_internal && !item.prefix.empty()) buf.append(item.prefix);
					if (!is_internal && p_loc) {
						std::format_to(
							std::back_inserter(buf),
							"[{}:{}:{} {}] ",
							item.loc.file_name, item.loc.line, item.loc.column, item.loc.function_name
						);
					}
					buf.append(item.message);
					if (use_color) buf.append(reset);

					if constexpr (strip_ansi_for_file_stream) {
						const bool is_console_stream = (target_os == &std::cout) || (target_os == &std::cerr);
						if (!is_console_stream) {
							strip_ansi_sequences(buf);
						}
					}

					target_os->write(buf.data(), buf.size());

					if (item.sync) target_os->flush();
					else {
						if (target_os == &std::cout) flush_cout = true;
						else if (target_os == &std::cerr) flush_cerr = true;
						else target_os->flush();
					}
				}

				if (post_print_callback && !is_internal) post_print_callback();

				if (item.sync) {
					item.sync->printed.store(true, std::memory_order_release);
					item.sync->printed.notify_all();

					void* addr = item.sync->coro_handle.exchange(nullptr, std::memory_order_acq_rel);
					if (addr) std::coroutine_handle<>::from_address(addr).resume();
				}
				allocated_memory.fetch_sub(bytes_to_free, std::memory_order_relaxed);
			}
			if (flush_cout) std::cout.flush();
			if (flush_cerr) std::cerr.flush();
		}

		void reorder_and_output(std::vector<LogRecord>& records) {
			for (auto& r : records) {
				std::uint64_t seq = r.seq;
				std::int64_t diff = static_cast<std::int64_t>(seq - next_print_seq);
				if (diff >= 0) {
					std::size_t offset = static_cast<std::size_t>(diff);
					if (offset >= reorder_deque.size()) {
						reorder_deque.resize(offset + 1);
					}
					reorder_deque[offset] = std::move(r);
				}
			}
			records.clear();

			std::vector<LogRecord> ordered_batch;
			while (!reorder_deque.empty() && reorder_deque.front().has_value()) {
				ordered_batch.push_back(std::move(*(reorder_deque.front())));
				reorder_deque.pop_front();
				next_print_seq++;
			}

			if (!ordered_batch.empty()) output_records(ordered_batch);
		}

		bool drain_and_print([[maybe_unused]] const std::function<bool()>& stop) {
			std::size_t consumer_chunk_size = 256, total_backlog = hot_queue.size() + replay_queue.size();
			if (total_backlog > 2000) {
				consumer_chunk_size = std::clamp(total_backlog / 8, std::size_t(256), std::size_t(1024));
			}

			if (!replay_queue.empty()) {
				drain_chunk(replay_queue, batch, consumer_chunk_size);
			}
			else if (has_spilled_data() || is_spilling.load(std::memory_order_acquire)) {
				if (has_spilled_data()) {
					int expected = 0;
					if (replay_needed.compare_exchange_strong(
						expected, 1, std::memory_order_release, std::memory_order_relaxed
					)) {
						replay_needed.notify_one();
					}
				}
				return false;
			}
			else {
				drain_chunk(hot_queue, batch, consumer_chunk_size);
			}

			if (batch.empty()) return false;
			reorder_and_output(batch);
			return true;
		}

		void force_flush_remaining() {
			while (replay_next_batch());
			std::vector<LogRecord> remaining;
			drain_all(replay_queue, remaining);
			drain_all(hot_queue, remaining);
			reorder_and_output(remaining);
		}

		common::mpmc_queue<LogRecord> hot_queue, replay_queue;
		utils::lock_free_pid pid_controller;
		std::atomic<int> work_available{ 0 }, spill_needed{ 0 }, replay_needed{ 0 };
		std::shared_ptr<last_puller> crew_;
		std::vector<LogRecord> batch;

		std::atomic<std::uint64_t> file_write_pos{ 0 }, committed_write_pos{ 0 }, file_read_pos{ 0 };
		std::atomic<int> active_writers{ 0 };
		std::atomic<bool> reset_in_progress{ false };

		const std::string spill_filename = "spill_buffer.bin";
		std::atomic<std::uint64_t> allocated_memory{ 0 }, memory_budget_{ 0 }, low_watermark{ 0 }, high_watermark{ 0 }, critical_watermark{ 0 };

		std::atomic<std::shared_ptr<std::string>>
			cout_color_{ std::make_shared<std::string>("\033[93m") },
			cerr_color_{ std::make_shared<std::string>("\033[91m") },
			static_prefix_{ std::make_shared<std::string>("") };

		std::atomic<PrefixFunc> prefix_func_{ nullptr };
		std::atomic<PostPrintFunc> post_print_func_{ nullptr };
		std::atomic<bool> print_source_location_{ false }, stop_requested_{ false }, is_spilling{ false };
		std::deque<std::optional<LogRecord>> reorder_deque;
		std::uint64_t next_print_seq{ 0 };
	};

	struct async_print_access {
		static log_awaiter enqueue(async_print& self, std::ostream* os, std::source_location loc,
			std::string msg, sync_state_ptr sync_state) {
			return self.enqueue(os, loc, std::move(msg), std::move(sync_state));
		}
	};

	// @brief 获取全局异步打印器。
	export inline async_print& log() { return async_print::get(); }

	// @brief 把仅有 operator<< 的类型适配为可被 std::format 格式化。
	export template <class T>
	struct AsStream {
		const T& v;
	};

	template <class T>
	decltype(auto) wrap(const T& arg) {
		if constexpr (requires { std::formatter<std::remove_cvref_t<T>, char>(); }) return arg;
		else return AsStream<T>{arg};
	}

	template <class... Args>
	using mapped_string = std::basic_format_string<char, decltype(wrap(std::declval<Args>()))...>;

	// @brief 格式串与源码位置打包，供 console 延迟格式化。
	export struct log_format {
		std::string_view fmt;
		std::source_location loc;

		template <class S>
			requires std::constructible_from<std::string_view, const S&>
		consteval log_format(
			const S& s,
			std::source_location l = std::source_location::current()
		) : fmt(s), loc(l) {
		}
	};

	template<class... Args>
	auto format_to(mapped_string<Args...> fmt, Args&&... args) { return std::format(fmt, wrap(args)...); }

	template<class... Args>
	auto vformat_to(std::string_view fmt, Args&&... args) {
		return [](std::string_view f, auto&&... wargs) {
			return std::vformat(f, std::make_format_args(wargs...));
			}(fmt, wrap(args)...);
	}

	inline void publish_suspension(log_future& future);

	inline log_future log_coro_empty(std::ostream* os, std::source_location loc) {
		auto* promise = co_await promise_awaiter<log_future::promise_type>{};
		(void)async_print_access::enqueue(
			async_print::get(), os, loc, "",
			sync_state_ptr(promise->state));
		co_await log_awaiter{ sync_state_ptr(promise->state) };
	}

	template <typename... Args>
	log_future log_coro(std::ostream* os, log_format fl, Args&&... args) {
		auto* promise = co_await promise_awaiter<log_future::promise_type>{};
		(void)async_print_access::enqueue(
			async_print::get(), os, fl.loc,
			vformat_to(fl.fmt, std::forward<Args>(args)...),
			sync_state_ptr(promise->state));
		co_await log_awaiter{ sync_state_ptr(promise->state) };
	}

	// @brief 向指定流异步格式化打印。
	export template <typename... Args>
	log_future console(std::ostream& os, log_format fl, Args&&... args) {
		log_future future = log_coro(&os, fl, std::forward<Args>(args)...);
		publish_suspension(future);
		return future;
	}

	// @brief 向 std::cout 异步格式化打印。
	export template <class... Args>
	log_future console(log_format fl, Args&&... args) {
		log_future future = log_coro(&std::cout, fl, std::forward<Args>(args)...);
		publish_suspension(future);
		return future;
	}

	// @brief 向 std::cout 异步打印空消息。
	export inline log_future console(std::source_location loc = std::source_location::current()) {
		log_future future = log_coro_empty(&std::cout, loc);
		publish_suspension(future);
		return future;
	}

	// @brief 向指定流异步打印空消息。
	export inline log_future console(std::ostream& os, std::source_location loc = std::source_location::current()) {
		log_future future = log_coro_empty(&os, loc);
		publish_suspension(future);
		return future;
	}

	inline void publish_suspension(log_future& future) {
		const sync_state_ptr& state = future.state();
		if (!state) return;
		if (!state->suspended.load(std::memory_order_acquire)) return;

		void* handle = state->pending_handle.exchange(nullptr, std::memory_order_acq_rel);
		if (handle == nullptr) return;

		state->coro_handle.store(handle, std::memory_order_release);
		if (state->printed.load(std::memory_order_acquire)) {
			if (state->coro_handle.exchange(nullptr, std::memory_order_acq_rel) == handle) {
				std::coroutine_handle<>::from_address(handle).resume();
			}
		}
	}
}

namespace std {
	template <class T>
	struct formatter<utils::AsStream<T>, char> {
		constexpr auto parse(auto& ctx) { return ctx.begin(); }
		auto format(const utils::AsStream<T>& s, auto& ctx) const {
			static thread_local std::ostringstream format_stream;
			auto& os = format_stream;
			os.str("");
			os.clear();
			os << s.v;
			return ranges::copy(os.str(), ctx.out()).out;
		}
	};
}

namespace Test {
namespace console {

namespace detail {

struct only_stream {
	int v;
};

std::ostream& operator<<(std::ostream& os, const only_stream& s) {
	return os << "os:" << s.v;
}

std::string dynamic_prefix() {
	return "[cb] ";
}

std::atomic<int> g_post_print_hits{ 0 };

void on_post_print() {
	g_post_print_hits.fetch_add(1, std::memory_order_relaxed);
}

// @brief 保存并还原全局日志配置，避免用例间相互影响。
struct log_guard {
	std::string prefix;
	utils::async_print::PrefixFunc prefix_callback;
	std::string cout_color;
	std::string cerr_color;
	bool source_location;
	utils::async_print::PostPrintFunc post_print;
	std::uint64_t memory_budget;

	log_guard()
		: prefix(static_cast<std::string>(utils::log().prefix)),
		prefix_callback(static_cast<utils::async_print::PrefixFunc>(utils::log().prefix_callback)),
		cout_color(static_cast<std::string>(utils::log().cout_color)),
		cerr_color(static_cast<std::string>(utils::log().cerr_color)),
		source_location(static_cast<bool>(utils::log().source_location)),
		post_print(static_cast<utils::async_print::PostPrintFunc>(utils::log().post_print)),
		memory_budget(static_cast<std::uint64_t>(utils::log().memory_budget)) {
		restore_defaults();
	}

	~log_guard() {
		auto& log = utils::log();
		log.prefix_callback = nullptr;
		log.post_print = nullptr;
		log.prefix = prefix;
		log.cout_color = cout_color;
		log.cerr_color = cerr_color;
		log.source_location = source_location;
		log.memory_budget = memory_budget;
		log.prefix_callback = prefix_callback;
		log.post_print = post_print;
	}

	static void restore_defaults() {
		auto& log = utils::log();
		log.cout_color = "";
		log.cerr_color = "";
		log.prefix = "";
		log.prefix_callback = nullptr;
		log.post_print = nullptr;
		log.source_location = false;
	}

	log_guard(const log_guard&) = delete;
	log_guard& operator=(const log_guard&) = delete;
};

} // namespace detail
using namespace detail;

// @brief 容量单位换算：b/kb/mb/gb 与整数/浮点入参。
void test_usage_units() {
	aver::verify(utils::usage<utils::b>(7) == 7, "b 单位原样返回");
	aver::verify(utils::usage<utils::kb>(2) == 2048, "kb 换算为 1024 倍");
	aver::verify(utils::usage<utils::mb>(1) == 1024ULL * 1024, "mb 换算为 1024^2");
	aver::verify(utils::usage<utils::gb>(1) == 1024ULL * 1024 * 1024, "gb 换算为 1024^3");
	aver::verify(utils::usage<utils::gb>(1.5) == 1610612736ULL, "gb 支持浮点入参");
}

// @brief 7 个 Property 配置面：读写往返、指针回调与内存预算。
void test_config_properties() {
	log_guard guard;
	auto& log = utils::log();
	aver::verify(&utils::log() == &utils::log(), "log() 返回单例");

	log.prefix = "[pfx] ";
	aver::verify(static_cast<std::string>(log.prefix) == "[pfx] ", "prefix 读写往返");
	log.cout_color = "\033[93m";
	aver::verify(static_cast<std::string>(log.cout_color) == "\033[93m", "cout_color 读写往返");
	log.cerr_color = "\033[91m";
	aver::verify(static_cast<std::string>(log.cerr_color) == "\033[91m", "cerr_color 读写往返");

	log.prefix_callback = &dynamic_prefix;
	aver::verify(static_cast<utils::async_print::PrefixFunc>(log.prefix_callback) == &dynamic_prefix,
		"prefix_callback 读写往返");
	log.prefix_callback = nullptr;

	log.post_print = &on_post_print;
	aver::verify(static_cast<utils::async_print::PostPrintFunc>(log.post_print) == &on_post_print,
		"post_print 读写往返");
	log.post_print = nullptr;

	log.source_location = true;
	aver::verify(static_cast<bool>(log.source_location), "source_location 写入 true");
	log.source_location = false;
	aver::verify(!static_cast<bool>(log.source_location), "source_location 写入 false");

	const std::uint64_t budget = utils::usage<utils::mb>(64);
	log.memory_budget = budget;
	aver::verify(static_cast<std::uint64_t>(log.memory_budget) == budget, "memory_budget 读写往返");
}

// @brief ostream 重载的格式化、空前缀/空消息、源码位置、动态前缀与 ANSI 清理。
void test_console_ostream_format() {
	log_guard guard;
	auto& log = utils::log();
	log.prefix = "[pfx] ";

	std::ostringstream os;
	utils::console(os, "hello {}", 42).wait();
	aver::verify(os.str() == "[pfx] hello 42", "ostream 重载格式化并带静态前缀");

	std::ostringstream empty_os;
	utils::console(empty_os).wait();
	aver::verify(empty_os.str() == "[pfx] ", "console(os) 空消息仍输出前缀");

	log.source_location = true;
	std::ostringstream loc_os;
	utils::console(loc_os, "loc {}", 7).wait();
	const std::string loc_text = loc_os.str();
	aver::verify(loc_text.find("console.hpp:") != std::string::npos, "source_location 输出文件名与行号");
	aver::verify(loc_text.find("loc 7") != std::string::npos, "source_location 下消息完整");
	log.source_location = false;

	log.prefix_callback = &dynamic_prefix;
	std::ostringstream cb_os;
	utils::console(cb_os, "cb").wait();
	aver::verify(cb_os.str() == "[cb] cb", "prefix_callback 优先于静态前缀");
	log.prefix_callback = nullptr;

	log.prefix = "\033[93mP\033[0m ";
	std::ostringstream ansi_os;
	utils::console(ansi_os, "\033[31mred\033[0m").wait();
	const std::string ansi_text = ansi_os.str();
	aver::verify(ansi_text.find('\033') == std::string::npos, "非控制台流过滤 ANSI 转义");
	aver::verify(ansi_text == "P red", "过滤 ANSI 后保留可见文本");

	log.prefix = "";
	std::ostringstream plain_os;
	utils::console(plain_os, "plain {}", 1).wait();
	aver::verify(plain_os.str() == "plain 1", "清空前缀后无前缀输出");
}

// @brief 仅有 operator<< 的类型通过 AsStream 包装进入 std::format。
void test_as_stream_format() {
	log_guard guard;
	std::ostringstream os;
	utils::console(os, "as={}", only_stream{ 9 }).wait();
	aver::verify(os.str() == "as=os:9", "AsStream 适配 operator<< 类型");
}

// @brief log_format 预处理与 log_future 等待状态。
void test_log_format_and_future() {
	utils::log_format fmt{ "x {}" };
	aver::verify(fmt.fmt == "x {}", "log_format 保留格式串");
	aver::verify(fmt.loc.line() > 0, "log_format 捕获源码位置");

	utils::log_future default_future;
	default_future.wait();
	aver::verify(!default_future.is_active_wait(), "默认 log_future 不处于活动等待");
}

// @brief post_print 回调在日志打印后触发。
void test_post_print_callback() {
	log_guard guard;
	g_post_print_hits.store(0, std::memory_order_relaxed);
	utils::log().post_print = &on_post_print;

	std::ostringstream os;
	utils::console(os, "post print {}", 1).wait();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	while (g_post_print_hits.load(std::memory_order_relaxed) == 0
		&& std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	aver::verify(g_post_print_hits.load(std::memory_order_relaxed) >= 1, "post_print 在打印后被调用");
	utils::log().post_print = nullptr;
}

// @brief std::cout 重载与格式化重载（真实输出一行以验证可用性）。
void test_console_cout_overloads() {
	log_guard guard;
	utils::console("utils.console test: cout overload ok\n").wait();
	utils::console(std::cout, "utils.console test: ostream overload ok\n").wait();
	aver::verify(true, "std::cout 与显式 std::cout 重载均可调用并等待");
}

// @brief console 模块自测入口。
export void run() {
	test_usage_units();
	test_config_properties();
	test_console_ostream_format();
	test_as_stream_format();
	test_log_format_and_future();
	test_post_print_callback();
	test_console_cout_overloads();
}

} // namespace console
} // namespace Test
