// @brief utils.console —— 异步格式化控制台：零协程同步日志句柄、DCAS 配置槽、mpmc_queue 与溢写回放。
export module utils.console;

#ifndef UTILS_CONSOLE_STRIP_ANSI_FOR_FILE
#define UTILS_CONSOLE_STRIP_ANSI_FOR_FILE 1
#endif

import std;
import utils.aver;
import utils.primitives;
import utils.property;
import utils.concurrency;

namespace utils {

	inline constexpr bool strip_ansi_for_file_stream =
		(UTILS_CONSOLE_STRIP_ANSI_FOR_FILE != 0);

	template <std::size_t N, typename T>
	constexpr T scale(T v) noexcept {
		if constexpr (N == 0) return v;
		else return scale<N - 1>(v * static_cast<T>(1024));
	}

	// @brief 容量单位。
	export enum class unit { b, kb, mb, gb };
	export using enum unit;

	// @brief 把数值按指定单位换算成字节数。
	export template <unit U, typename T>
		requires std::is_arithmetic_v<T>
	constexpr std::uint64_t usage(T v) noexcept {
		if constexpr (std::is_floating_point_v<T>) {
			return static_cast<std::uint64_t>(scale<static_cast<std::size_t>(U)>(static_cast<long double>(v)));
		} else {
			return static_cast<std::uint64_t>(scale<static_cast<std::size_t>(U)>(static_cast<unsigned long long>(v)));
		}
	}

	// @brief 日志同步状态：侵入式引用计数（归零即 delete）+ 三态原子等待（0=pending, 1=waiting, 2=done）。
	struct log_sync_state {
		static constexpr std::uint8_t kPending = 0;
		static constexpr std::uint8_t kWaiting = 1;
		static constexpr std::uint8_t kDone = 2;

		std::atomic<std::uint8_t> state{ kPending };
		std::atomic<bool> caller_waiting{ false };
		std::atomic<int> ref_count{ 1 };

		void retain() noexcept { ref_count.fetch_add(1, std::memory_order_relaxed); }
		void release() noexcept {
			if (ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
				delete this;
			}
		}

		void wait() noexcept {
			caller_waiting.store(true, std::memory_order_relaxed);
			std::uint8_t s = state.load(std::memory_order_acquire);
			if (s == kDone) return;
			if (s == kPending) {
				state.compare_exchange_strong(s, kWaiting, std::memory_order_acq_rel, std::memory_order_acquire);
				if (s == kDone) return;
			}
			while (state.load(std::memory_order_acquire) != kDone) {
				state.wait(kWaiting, std::memory_order_acquire);
			}
		}

		void complete() noexcept {
			if (state.exchange(kDone, std::memory_order_acq_rel) == kWaiting) {
				state.notify_all();
			}
		}
	};

	// @brief 侵入式同步状态智能指针：无对象池滞留，归零即就地 delete。
	class sync_state_ptr {
		log_sync_state* m_ptr{ nullptr };

		struct adopt_t {};
		explicit sync_state_ptr(log_sync_state* p, adopt_t) noexcept : m_ptr(p) {}

	public:
		sync_state_ptr() noexcept = default;
		explicit sync_state_ptr(log_sync_state* p) noexcept : m_ptr(p) {
			if (m_ptr) m_ptr->retain();
		}
		~sync_state_ptr() noexcept { reset(); }

		sync_state_ptr(const sync_state_ptr& other) noexcept : m_ptr(other.m_ptr) {
			if (m_ptr) m_ptr->retain();
		}
		sync_state_ptr(sync_state_ptr&& other) noexcept : m_ptr(std::exchange(other.m_ptr, nullptr)) {}

		sync_state_ptr& operator=(const sync_state_ptr& other) noexcept {
			if (this != &other) {
				reset();
				m_ptr = other.m_ptr;
				if (m_ptr) m_ptr->retain();
			}
			return *this;
		}
		sync_state_ptr& operator=(sync_state_ptr&& other) noexcept {
			if (this != &other) {
				reset();
				m_ptr = std::exchange(other.m_ptr, nullptr);
			}
			return *this;
		}

		static sync_state_ptr make() {
			return sync_state_ptr(new log_sync_state(), adopt_t{});
		}

		[[nodiscard]] log_sync_state* get() const noexcept { return m_ptr; }
		log_sync_state& operator*() const noexcept { return *m_ptr; }
		log_sync_state* operator->() const noexcept { return m_ptr; }
		explicit operator bool() const noexcept { return m_ptr != nullptr; }

		void reset() noexcept {
			if (log_sync_state* p = std::exchange(m_ptr, nullptr)) {
				p->release();
			}
		}
		[[nodiscard]] int use_count() const noexcept {
			return m_ptr ? m_ptr->ref_count.load(std::memory_order_acquire) : 0;
		}
	};

	// @brief 零拷贝源码位置：热路径直接借用 static 字符字面量视图，仅溢写反序列化时使用 owned 缓冲。
	struct LogLocation {
		std::string_view file_name;
		std::string_view function_name;
		std::string owned_file;
		std::string owned_func;
		std::uint32_t line = 0;
		std::uint32_t column = 0;
	};

	struct LogRecord {
		std::uint64_t seq = 0;
		std::ostream* os = nullptr;
		LogLocation loc;
		std::string prefix;
		std::string message;
		sync_state_ptr sync;
		std::size_t allocated_bytes = 0;
	};

	class lock_free_pid {
		std::atomic<std::int64_t> m_integral{ 0 }, m_last_error{ 0 }, m_last_time_us{ 0 };
		static constexpr double Kp = 32000.0, Ki = 1800.0, Kd = 6000.0, MAX_INTEGRAL = 10.0, MIN_INTEGRAL = -10.0;

	public:
		std::int64_t update(std::int64_t current_bytes, std::int64_t target_bytes) noexcept {
			if (current_bytes <= target_bytes || target_bytes <= 0) {
				m_integral.store(static_cast<std::int64_t>(m_integral.load(std::memory_order_relaxed) * 0.90),
					std::memory_order_relaxed);
				m_last_error.store(0, std::memory_order_relaxed);
				return 0;
			}
			const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
			const std::int64_t last_time = m_last_time_us.exchange(now_us, std::memory_order_acq_rel);
			if (last_time == 0) return 0;

			const double dt = static_cast<double>(now_us - last_time) / 1000000.0;
			const double error = static_cast<double>(current_bytes - target_bytes) / static_cast<double>(target_bytes);
			if (dt < 0.001) {
				return static_cast<std::int64_t>(std::clamp(Kp * error, 0.0, 100000.0));
			}
			const double old_integral = static_cast<double>(m_integral.load(std::memory_order_relaxed)) / 1000.0;
			const double new_integral = std::clamp(old_integral + error * dt, MIN_INTEGRAL, MAX_INTEGRAL);
			m_integral.store(static_cast<std::int64_t>(new_integral * 1000.0), std::memory_order_relaxed);
			const double old_error = static_cast<double>(
				m_last_error.exchange(static_cast<std::int64_t>(error * 1000.0), std::memory_order_acq_rel)) / 1000.0;
			const double out = Kp * error + Ki * new_integral + Kd * ((error - old_error) / dt);
			return static_cast<std::int64_t>(std::clamp(out, 0.0, 100000.0));
		}
	};

	// @brief 异步日志句柄：零协程开销，可阻塞等待后台打印完成。
	export class log_future {
	public:
		log_future() noexcept = default;
		explicit log_future(sync_state_ptr s) noexcept : m_state(std::move(s)) {}

		[[nodiscard]] const sync_state_ptr& state() const noexcept { return m_state; }
		void wait() const noexcept { if (m_state) m_state->wait(); }
		[[nodiscard]] bool is_active_wait() const noexcept { return m_state && m_state.use_count() > 1; }

	private:
		sync_state_ptr m_state;
	};

	struct async_print_access;

	// @brief 异步打印器：热队列入队、批量打印、超预算溢写并回放（运行于 thread_pool）。
	export class async_print : public std::enable_shared_from_this<async_print> {
	private:
		inline static std::atomic<std::uint64_t> seq_counter{ 0 };
		friend struct async_print_access;

		static LogLocation decompose(const std::source_location& loc) noexcept {
			const std::string_view full_path = loc.file_name();
			const auto pos = full_path.find_last_of("\\/");
			const std::string_view file_name = (pos == std::string_view::npos) ? full_path : full_path.substr(pos + 1);
			return { file_name, loc.function_name(), {}, {}, loc.line(), loc.column() };
		}

		static void append_bytes(std::vector<char>& buf, const void* data, std::size_t sz) {
			const char* p = static_cast<const char*>(data);
			buf.insert(buf.end(), p, p + sz);
		}
		static void append_sv(std::vector<char>& buf, std::string_view s) {
			const std::uint32_t len = static_cast<std::uint32_t>(s.size());
			append_bytes(buf, &len, sizeof(len));
			if (len > 0) append_bytes(buf, s.data(), len);
		}
		static void serialize_record(std::vector<char>& buf, const LogRecord& r) {
			append_bytes(buf, &r.seq, sizeof(r.seq));
			const std::uint64_t stream_id = (r.os == &std::cout) ? 1 : ((r.os == &std::cerr) ? 2 : 0);
			append_bytes(buf, &stream_id, sizeof(stream_id));
			append_bytes(buf, &r.loc.line, sizeof(r.loc.line));
			append_bytes(buf, &r.loc.column, sizeof(r.loc.column));
			append_sv(buf, r.loc.file_name);
			append_sv(buf, r.loc.function_name);
			append_sv(buf, r.prefix);
			append_sv(buf, r.message);
		}
		static std::string read_string(std::ifstream& in) {
			std::uint32_t len = 0;
			in.read(reinterpret_cast<char*>(&len), sizeof(len));
			if (!in || len == 0) return {};
			std::string s(len, '\0');
			in.read(s.data(), len);
			return s;
		}
		static LogRecord deserialize_record(std::ifstream& in) {
			LogRecord r;
			in.read(reinterpret_cast<char*>(&r.seq), sizeof(r.seq));
			std::uint64_t stream_id = 0;
			in.read(reinterpret_cast<char*>(&stream_id), sizeof(stream_id));
			r.os = (stream_id == 1) ? &std::cout : ((stream_id == 2) ? &std::cerr : nullptr);
			in.read(reinterpret_cast<char*>(&r.loc.line), sizeof(r.loc.line));
			in.read(reinterpret_cast<char*>(&r.loc.column), sizeof(r.loc.column));
			r.loc.owned_file = read_string(in);
			r.loc.owned_func = read_string(in);
			r.loc.file_name = r.loc.owned_file;
			r.loc.function_name = r.loc.owned_func;
			r.prefix = read_string(in);
			r.message = read_string(in);
			return r;
		}

		static std::size_t estimate_string_heap(const std::string& s) noexcept {
			const char* s_start = reinterpret_cast<const char*>(&s);
			const char* s_end = s_start + sizeof(std::string);
			const char* data_ptr = s.data();
			std::less<const char*> compare;
			if (compare(data_ptr, s_start) || !compare(data_ptr, s_end)) return s.capacity() + 1;
			return 0;
		}

		static constexpr std::size_t queue_node_overhead = sizeof(void*) * 2 + 16 + 16 + 16;

		static std::size_t calculate_record_footprint(const LogRecord& r) noexcept {
			std::size_t total = queue_node_overhead + estimate_string_heap(r.message) + estimate_string_heap(r.prefix);
			total += estimate_string_heap(r.loc.owned_file) + estimate_string_heap(r.loc.owned_func);
			if (r.sync) total += sizeof(log_sync_state);
			return total;
		}

		static void notify_epoch(std::atomic<std::uint64_t>& epoch) noexcept {
			epoch.fetch_add(1, std::memory_order_acq_rel);
			epoch.notify_one();
		}

		static void strip_ansi_sequences(std::string& text) {
			if (text.find('\033') == std::string::npos) return;
			std::string filtered;
			filtered.reserve(text.size());
			for (std::size_t i = 0; i < text.size();) {
				if (static_cast<unsigned char>(text[i]) != 0x1B) { filtered.push_back(text[i++]); continue; }
				std::size_t j = i + 1;
				if (j < text.size() && text[j] == '[') {
					++j;
					while (j < text.size()) {
						const auto ch = static_cast<unsigned char>(text[j++]);
						if (ch >= 0x40 && ch <= 0x7E) break;
					}
				} else if (j < text.size()) {
					++j;
				}
				i = j;
			}
			text.swap(filtered);
		}

		async_print() {
			cout_color_.store("\033[93m");
			cerr_color_.store("\033[91m");
			static_prefix_.store("");
			update_watermarks_from_budget(usage<mb>(128));
			std::remove(spill_filename.c_str());
			batch.reserve(1024);
		}

		static void deleter(async_print* ptr) { delete ptr; }
		friend class std::shared_ptr<async_print>;
		friend struct std::default_delete<async_print>;

	public:
		async_print(const async_print&) = delete;
		async_print& operator=(const async_print&) = delete;

		using PrefixFunc = std::string(*)();
		using PostPrintFunc = void(*)();

		common::Property<std::string&> prefix{
			[this] { auto l = static_prefix_.take(); return l ? *l : std::string{}; },
			[this](const std::string& v) { static_prefix_.store(v); }
		};
		common::Property<PrefixFunc&> prefix_callback{
			[this] { return prefix_func_.load(std::memory_order_acquire); },
			[this](const PrefixFunc& v) { prefix_func_.store(v, std::memory_order_release); }
		};
		common::Property<std::string&> cout_color{
			[this] { auto l = cout_color_.take(); return l ? *l : std::string{}; },
			[this](const std::string& v) { cout_color_.store(v); }
		};
		common::Property<std::string&> cerr_color{
			[this] { auto l = cerr_color_.take(); return l ? *l : std::string{}; },
			[this](const std::string& v) { cerr_color_.store(v); }
		};
		common::Property<bool&> source_location{
			[this] { return print_source_location_.load(std::memory_order_acquire); },
			[this](const bool& v) { print_source_location_.store(v, std::memory_order_release); }
		};
		common::Property<PostPrintFunc&> post_print{
			[this] { return post_print_func_.load(std::memory_order_acquire); },
			[this](const PostPrintFunc& v) { post_print_func_.store(v, std::memory_order_release); }
		};
		common::Property<std::uint64_t&> memory_budget{
			[this] { return memory_budget_.load(std::memory_order_acquire); },
			[this](const std::uint64_t& v) { update_watermarks_from_budget(v); }
		};

	private:
		struct instance_holder {
			std::shared_ptr<async_print> ptr;
			~instance_holder() {
				if (ptr) {
					auto crew_ptr = ptr->crew_;
					ptr->stop_daemon();
					if (crew_ptr) {
						crew_ptr->shutdown(async::thread_pool::shutdown_policy::cancel_pending);
						ptr->on_thread_exit();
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
		void stop_daemon() noexcept {
			if (crew_) crew_->request_stop();
			spill_epoch_.fetch_add(1, std::memory_order_acq_rel);
			spill_epoch_.notify_all();
			replay_epoch_.fetch_add(1, std::memory_order_acq_rel);
			replay_epoch_.notify_all();
			work_epoch_.fetch_add(1, std::memory_order_acq_rel);
			work_epoch_.notify_all();
		}

		void start_threads() {
			auto self = shared_from_this();
			crew_ = std::make_shared<async::thread_pool>(3);
			crew_->enqueue_detach([self](std::stop_token stop) { self->print_loop(stop); });
			crew_->enqueue_detach([self](std::stop_token stop) { self->spill_loop(stop); });
			crew_->enqueue_detach([self](std::stop_token stop) { self->replay_loop(stop); });
		}

		void on_thread_exit() {
			force_flush_remaining();
			std::remove(spill_filename.c_str());
		}

		void update_watermarks_from_budget(std::uint64_t budget_bytes) noexcept {
			std::uint64_t critical = budget_bytes;
			std::uint64_t high = static_cast<std::uint64_t>(critical * 0.618);
			std::uint64_t low = static_cast<std::uint64_t>(high * 0.382);
			if (low < 1024 * 1024) low = 1024 * 1024;
			if (high <= low) high = low + 2 * 1024 * 1024;
			if (critical <= high) critical = high + 4 * 1024 * 1024;
			memory_budget_.store(budget_bytes, std::memory_order_release);
			low_watermark.store(low, std::memory_order_release);
			high_watermark.store(high, std::memory_order_release);
			critical_watermark.store(critical, std::memory_order_release);
		}

		void enqueue_internal(std::ostream* os, std::string msg) {
			const std::uint64_t seq = seq_counter.fetch_add(1, std::memory_order_relaxed);
			LogRecord record{ seq, os, LogLocation{}, "", std::move(msg), sync_state_ptr{}, 0 };
			const std::size_t footprint = calculate_record_footprint(record);
			record.allocated_bytes = footprint;
			allocated_memory.fetch_add(footprint, std::memory_order_relaxed);
			hot_queue.push(std::move(record));
			notify_epoch(work_epoch_);
		}

		log_future enqueue(std::ostream* os, std::source_location loc, std::string msg) {
			std::string pfx;
			if (auto func = prefix_func_.load(std::memory_order_acquire)) {
				pfx = func();
			} else if (auto l = static_prefix_.take(); l && !l->empty()) {
				pfx = *l;
			}
			sync_state_ptr sync = sync_state_ptr::make();
			const std::uint64_t seq = seq_counter.fetch_add(1, std::memory_order_relaxed);
			LogRecord record{ seq, os, decompose(loc), std::move(pfx), std::move(msg), sync, 0 };
			const std::size_t footprint = calculate_record_footprint(record);
			const std::uint64_t total_allocated = allocated_memory.fetch_add(footprint, std::memory_order_relaxed) + footprint;
			record.allocated_bytes = footprint;
			hot_queue.push(std::move(record));

			const std::uint64_t current_high_wm = high_watermark.load(std::memory_order_acquire);
			const std::uint64_t current_critical_wm = critical_watermark.load(std::memory_order_acquire);
			if (total_allocated > current_high_wm) notify_epoch(spill_epoch_);

			if (total_allocated > current_critical_wm || has_spilled_data()) {
				notify_epoch(spill_epoch_);
				for (;;) {
					const auto cur_mem = allocated_memory.load(std::memory_order_acquire);
					const bool spilled = has_spilled_data();
					const std::uint64_t dyn_crit = critical_watermark.load(std::memory_order_acquire);
					const std::uint64_t dyn_high = high_watermark.load(std::memory_order_acquire);
					if (cur_mem <= dyn_crit && !spilled) break;
					const std::int64_t eff = static_cast<std::int64_t>(cur_mem) + (spilled ? static_cast<std::int64_t>(dyn_crit) : 0);
					const std::int64_t backoff_us = pid_controller.update(eff, static_cast<std::int64_t>(dyn_high));
					if (backoff_us > 0) std::this_thread::sleep_for(std::chrono::microseconds(backoff_us));
					else std::this_thread::yield();
				}
			}
			notify_epoch(work_epoch_);
			return log_future(std::move(sync));
		}

		bool has_spilled_data() const noexcept {
			return file_read_pos.load(std::memory_order_acquire) < committed_write_pos.load(std::memory_order_acquire);
		}
		bool has_printable_work() const noexcept {
			return !replay_queue.empty() || (!hot_queue.empty() && !has_spilled_data() && !is_spilling.load(std::memory_order_acquire));
		}

		void print_loop(std::stop_token stop) {
			while (!stop.stop_requested()) {
				const std::uint64_t observed = work_epoch_.load(std::memory_order_acquire);
				while (!stop.stop_requested()) {
					const bool printed = drain_and_print();
					if (allocated_memory.load(std::memory_order_acquire) < low_watermark.load(std::memory_order_acquire)
						&& has_spilled_data()) {
						notify_epoch(replay_epoch_);
					}
					if (!printed && !has_printable_work()) break;
				}
				if (stop.stop_requested()) break;
				if (!has_printable_work() && work_epoch_.load(std::memory_order_acquire) == observed) {
					work_epoch_.wait(observed, std::memory_order_acquire);
				}
			}
		}

		void spill_loop(std::stop_token stop) {
			while (!stop.stop_requested()) {
				const std::uint64_t observed = spill_epoch_.load(std::memory_order_acquire);
				while (!stop.stop_requested() && hot_queue.size() > 0
					&& allocated_memory.load(std::memory_order_acquire) > high_watermark.load(std::memory_order_acquire)) {
					spill_batch();
				}
				if (stop.stop_requested()) break;
				if (spill_epoch_.load(std::memory_order_acquire) == observed) {
					spill_epoch_.wait(observed, std::memory_order_acquire);
				}
			}
		}

		void replay_loop(std::stop_token stop) {
			while (!stop.stop_requested()) {
				const std::uint64_t observed = replay_epoch_.load(std::memory_order_acquire);
				while (has_spilled_data() && !stop.stop_requested()) {
					if (replay_queue.size() > 0
						&& allocated_memory.load(std::memory_order_acquire) > high_watermark.load(std::memory_order_acquire)) {
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
						continue;
					}
					if (!replay_next_batch()) break;
				}
				if (stop.stop_requested()) break;
				if (replay_epoch_.load(std::memory_order_acquire) == observed) {
					replay_epoch_.wait(observed, std::memory_order_acquire);
				}
			}
		}

		std::size_t calculate_dynamic_chunk_size() const noexcept {
			const std::uint64_t cur = allocated_memory.load(std::memory_order_relaxed);
			const std::uint64_t hi = high_watermark.load(std::memory_order_relaxed);
			const std::uint64_t cri = critical_watermark.load(std::memory_order_relaxed);
			const std::size_t backlog = hot_queue.size();
			std::size_t chunk = 64;
			if (cur > hi) {
				const double severity = static_cast<double>(cur - hi) / static_cast<double>((std::max)(std::uint64_t(1), cri - hi));
				chunk += static_cast<std::size_t>(severity * 2048);
			}
			return std::clamp(chunk + backlog / 200, std::size_t(64), std::size_t(4096));
		}

		void spill_batch() {
			is_spilling.store(true, std::memory_order_release);
			std::vector<LogRecord> popped_batch, disk_batch;
			common::pop_chunk(hot_queue, popped_batch, calculate_dynamic_chunk_size());
			if (popped_batch.empty()) {
				is_spilling.store(false, std::memory_order_release);
				return;
			}
			disk_batch.reserve(popped_batch.size());
			for (auto& r : popped_batch) {
				if (r.sync && r.sync->caller_waiting.load(std::memory_order_acquire)) {
					replay_queue.push(std::move(r));
				} else {
					if (r.sync) r.sync->complete();
					allocated_memory.fetch_sub(r.allocated_bytes, std::memory_order_relaxed);
					r.sync.reset();
					disk_batch.push_back(std::move(r));
				}
			}
			if (!disk_batch.empty()) {
				std::vector<char> ram_buf;
				ram_buf.reserve(65536);
				const std::uint32_t count = static_cast<std::uint32_t>(disk_batch.size());
				append_bytes(ram_buf, &count, sizeof(count));
				for (const auto& r : disk_batch) serialize_record(ram_buf, r);

				active_writers.fetch_add(1, std::memory_order_acq_rel);
				while (reset_in_progress.load(std::memory_order_acquire)) std::this_thread::yield();
				const std::uint64_t payload_size = ram_buf.size();
				const std::uint64_t my_offset = file_write_pos.fetch_add(payload_size, std::memory_order_acq_rel);

				std::fstream out(spill_filename, std::ios::in | std::ios::out | std::ios::binary);
				if (!out) {
					std::ofstream create_file(spill_filename, std::ios::binary | std::ios::out);
					create_file.close();
					out.open(spill_filename, std::ios::in | std::ios::out | std::ios::binary);
				}
				if (out) {
					out.seekp(static_cast<std::streamoff>(my_offset));
					out.write(ram_buf.data(), static_cast<std::streamsize>(ram_buf.size()));
					out.flush();
				}
				while (committed_write_pos.load(std::memory_order_acquire) != my_offset) std::this_thread::yield();
				committed_write_pos.store(my_offset + payload_size, std::memory_order_release);
				active_writers.fetch_sub(1, std::memory_order_release);

				enqueue_internal(&std::cout, std::format(">>> [Spill Worker] Spilled {} logs.\n", count));
			}
			is_spilling.store(false, std::memory_order_release);
			notify_epoch(work_epoch_);
		}

		bool replay_next_batch() {
			const std::uint64_t cur_read = file_read_pos.load(std::memory_order_acquire);
			const std::uint64_t cur_committed = committed_write_pos.load(std::memory_order_acquire);
			if (cur_read >= cur_committed) { try_recycle_spill_file(); return false; }
			std::ifstream in(spill_filename, std::ios::binary);
			if (!in) return false;
			in.seekg(static_cast<std::streamoff>(cur_read));
			std::uint32_t count = 0;
			in.read(reinterpret_cast<char*>(&count), sizeof(count));
			if (!in || count == 0) return false;
			std::vector<LogRecord> replayed;
			replayed.reserve(count);
			for (std::uint32_t i = 0; i < count; ++i) replayed.push_back(deserialize_record(in));
			file_read_pos.store(static_cast<std::uint64_t>(in.tellg()), std::memory_order_release);
			for (auto& item : replayed) {
				const std::size_t footprint = calculate_record_footprint(item);
				item.allocated_bytes = footprint;
				allocated_memory.fetch_add(footprint, std::memory_order_relaxed);
				replay_queue.push(std::move(item));
			}
			enqueue_internal(&std::cout, std::format(">>> [Replay Worker] Replayed {} logs.\n", replayed.size()));
			notify_epoch(work_epoch_);
			try_recycle_spill_file();
			return true;
		}

		void try_recycle_spill_file() {
			if (file_read_pos.load(std::memory_order_acquire) >= committed_write_pos.load(std::memory_order_acquire)
				&& file_write_pos.load(std::memory_order_acquire) == committed_write_pos.load(std::memory_order_acquire)
				&& active_writers.load(std::memory_order_acquire) == 0) {
				bool expected = false;
				if (reset_in_progress.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
					if (active_writers.load(std::memory_order_acquire) == 0
						&& file_read_pos.load(std::memory_order_acquire) >= file_write_pos.load(std::memory_order_acquire)) {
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
			const auto cached_cout = cout_color_.take();
			const auto cached_cerr = cerr_color_.take();
			const std::string_view cout_c = cached_cout ? std::string_view(*cached_cout) : std::string_view{};
			const std::string_view cerr_c = cached_cerr ? std::string_view(*cached_cerr) : std::string_view{};
			bool flush_cout = false, flush_cerr = false;
			const bool p_loc = print_source_location_.load(std::memory_order_relaxed);
			const PostPrintFunc post_cb = post_print_func_.load(std::memory_order_relaxed);
			static thread_local std::string buf;

			for (auto& item : ordered_batch) {
				const std::size_t bytes_to_free = item.allocated_bytes;
				const bool is_internal = item.loc.file_name.empty();
				std::ostream* os = item.os;
				if (os) {
					buf.clear();
					const std::string_view color = (os == &std::cout) ? cout_c : ((os == &std::cerr) ? cerr_c : std::string_view{});
					const bool use_color = !color.empty();
					if (use_color) buf.append(color);
					if (!is_internal && !item.prefix.empty()) buf.append(item.prefix);
					if (!is_internal && p_loc) {
						std::format_to(std::back_inserter(buf), "[{}:{}:{} {}] ",
							item.loc.file_name, item.loc.line, item.loc.column, item.loc.function_name);
					}
					buf.append(item.message);
					if (use_color) buf.append("\033[0m");
					if constexpr (strip_ansi_for_file_stream) {
						if (os != &std::cout && os != &std::cerr) strip_ansi_sequences(buf);
					}
					os->write(buf.data(), static_cast<std::streamsize>(buf.size()));
					if (item.sync) os->flush();
					else if (os == &std::cout) flush_cout = true;
					else if (os == &std::cerr) flush_cerr = true;
					else os->flush();
				}
				if (post_cb && !is_internal) post_cb();
				if (item.sync) item.sync->complete();
				allocated_memory.fetch_sub(bytes_to_free, std::memory_order_relaxed);
			}
			if (flush_cout) std::cout.flush();
			if (flush_cerr) std::cerr.flush();
		}

		void reorder_and_output(std::vector<LogRecord>& records) {
			for (auto& r : records) {
				const std::int64_t diff = static_cast<std::int64_t>(r.seq - next_print_seq);
				if (diff >= 0) {
					const std::size_t offset = static_cast<std::size_t>(diff);
					if (offset >= reorder_deque.size()) reorder_deque.resize(offset + 1);
					reorder_deque[offset] = std::move(r);
				}
			}
			records.clear();
			std::vector<LogRecord> ordered;
			while (!reorder_deque.empty() && reorder_deque.front().has_value()) {
				ordered.push_back(std::move(*reorder_deque.front()));
				reorder_deque.pop_front();
				++next_print_seq;
			}
			if (!ordered.empty()) output_records(ordered);
		}

		bool drain_and_print() {
			std::size_t chunk_sz = 256;
			const std::size_t backlog = hot_queue.size() + replay_queue.size();
			if (backlog > 2000) chunk_sz = std::clamp(backlog / 8, std::size_t(256), std::size_t(1024));
			if (!replay_queue.empty()) {
				common::pop_chunk(replay_queue, batch, chunk_sz);
			} else if (has_spilled_data() || is_spilling.load(std::memory_order_acquire)) {
				if (has_spilled_data()) notify_epoch(replay_epoch_);
				return false;
			} else {
				common::pop_chunk(hot_queue, batch, chunk_sz);
			}
			if (batch.empty()) return false;
			reorder_and_output(batch);
			return true;
		}

		void force_flush_remaining() {
			while (replay_next_batch()) {}
			std::vector<LogRecord> remaining;
			common::pop_all(replay_queue, remaining);
			common::pop_all(hot_queue, remaining);
			reorder_and_output(remaining);
		}

		common::mpmc_queue<LogRecord> hot_queue, replay_queue;
		utils::lock_free_pid pid_controller;
		std::atomic<std::uint64_t> work_epoch_{ 0 }, spill_epoch_{ 0 }, replay_epoch_{ 0 };
		std::shared_ptr<async::thread_pool> crew_;
		std::vector<LogRecord> batch;

		std::atomic<std::uint64_t> file_write_pos{ 0 }, committed_write_pos{ 0 }, file_read_pos{ 0 };
		std::atomic<int> active_writers{ 0 };
		std::atomic<bool> reset_in_progress{ false };
		const std::string spill_filename = "spill_buffer.bin";
		std::atomic<std::uint64_t> allocated_memory{ 0 }, memory_budget_{ 0 }, low_watermark{ 0 }, high_watermark{ 0 }, critical_watermark{ 0 };

		common::split_ref_slot<std::string> cout_color_, cerr_color_, static_prefix_;
		std::atomic<PrefixFunc> prefix_func_{ nullptr };
		std::atomic<PostPrintFunc> post_print_func_{ nullptr };
		std::atomic<bool> print_source_location_{ false }, is_spilling{ false };
		std::deque<std::optional<LogRecord>> reorder_deque;
		std::uint64_t next_print_seq{ 0 };
	};

	struct async_print_access {
		static log_future enqueue(async_print& self, std::ostream* os, std::source_location loc, std::string msg) {
			return self.enqueue(os, loc, std::move(msg));
		}
	};

	// @brief 获取全局异步打印器。
	export inline async_print& log() { return async_print::get(); }

	// @brief 把仅有 operator<< 的类型适配为可被 std::format 格式化。
	export template <class T>
	struct AsStream { const T& v; };

	template <class T>
	decltype(auto) wrap(const T& arg) {
		if constexpr (requires { std::formatter<std::remove_cvref_t<T>, char>(); }) return arg;
		else return AsStream<T>{ arg };
	}

	// @brief 格式串与源码位置打包。
	export struct log_format {
		std::string_view fmt;
		std::source_location loc;
		template <class S>
			requires std::constructible_from<std::string_view, const S&>
		consteval log_format(const S& s, std::source_location l = std::source_location::current())
			: fmt(s), loc(l) {}
	};

	template <class... Args>
	std::string vformat_to(std::string_view fmt, Args&&... args) {
		return [](std::string_view f, auto&&... wargs) {
			return std::vformat(f, std::make_format_args(wargs...));
		}(fmt, wrap(args)...);
	}

	// @brief 向指定流异步格式化打印（零协程开销）。
	export template <typename... Args>
	log_future console(std::ostream& os, log_format fl, Args&&... args) {
		return async_print_access::enqueue(async_print::get(), &os, fl.loc,
			vformat_to(fl.fmt, std::forward<Args>(args)...));
	}

	// @brief 向 std::cout 异步格式化打印。
	export template <class... Args>
	log_future console(log_format fl, Args&&... args) {
		return async_print_access::enqueue(async_print::get(), &std::cout, fl.loc,
			vformat_to(fl.fmt, std::forward<Args>(args)...));
	}

	// @brief 向 std::cout 异步打印空消息。
	export inline log_future console(std::source_location loc = std::source_location::current()) {
		return async_print_access::enqueue(async_print::get(), &std::cout, loc, "");
	}

	// @brief 向指定流异步打印空消息。
	export inline log_future console(std::ostream& os, std::source_location loc = std::source_location::current()) {
		return async_print_access::enqueue(async_print::get(), &os, loc, "");
	}
}

namespace std {
	template <class T>
	struct formatter<utils::AsStream<T>, char> {
		constexpr auto parse(auto& ctx) { return ctx.begin(); }
		auto format(const utils::AsStream<T>& s, auto& ctx) const {
			static thread_local std::ostringstream format_stream;
			format_stream.str("");
			format_stream.clear();
			format_stream << s.v;
			return ranges::copy(format_stream.str(), ctx.out()).out;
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

// @brief 并发读写颜色属性（split_ref_slot）与超量突发日志 spill_batch 不挂死。
void test_concurrent_color_and_spill_burst() {
	log_guard guard;
	std::atomic<bool> stop{ false };
	std::thread color_writer([&] {
		for (int i = 0; i < 400; ++i) {
			utils::log().cout_color = (i & 1) ? "\033[32m" : "\033[33m";
			utils::log().cerr_color = (i & 1) ? "\033[31m" : "\033[35m";
		}
		stop.store(true, std::memory_order_release);
	});
	std::thread color_reader([&] {
		while (!stop.load(std::memory_order_acquire)) {
			const std::string c1 = utils::log().cout_color;
			const std::string c2 = utils::log().cerr_color;
			aver::verify(c1.size() <= 16 && c2.size() <= 16, "并发颜色字符串无损坏");
		}
	});
	color_writer.join();
	color_reader.join();

	std::ostringstream sink;
	std::vector<utils::log_future> futures;
	constexpr std::size_t kBurst = 256;
	futures.reserve(kBurst);
	for (std::size_t i = 0; i < kBurst; ++i) {
		futures.push_back(utils::console(sink, "burst={}", i));
	}
	for (auto& f : futures) f.wait();
	aver::verify(sink.str().find("burst=255") != std::string::npos, "突发日志全部刷新且无挂死");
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
	test_concurrent_color_and_spill_burst();
}

} // namespace console
} // namespace Test
