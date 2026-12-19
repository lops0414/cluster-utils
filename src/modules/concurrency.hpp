// @brief utils.concurrency —— 双端无锁 MPMC 队列、PMR 内存池、线程池与引用视图属性句柄。
export module utils.concurrency;

#if defined(_MSC_VER)
#if defined(_M_X64) || defined(_M_IX86)
extern "C" void _mm_pause(void);
#pragma intrinsic(_mm_pause)
#endif
#if defined(_M_X64) || defined(_M_ARM64) || defined(_M_ARM64EC)
extern "C" unsigned char _InterlockedCompareExchange128(
	volatile long long* destination, long long exchangeHigh, long long exchangeLow,
	long long* comparandResult);
#pragma intrinsic(_InterlockedCompareExchange128)
#endif
#if defined(_M_ARM64) || defined(_M_ARM64EC)
extern "C" void __yield(void);
#pragma intrinsic(__yield)
#endif
#endif

import std;
import utils.aver;

export namespace common {

	// @brief 队列内部计数、自旋让步与测试缝 hook。
	namespace queue_detail {

		inline std::atomic<long> g_live_nodes{ 0 };
		inline std::atomic<long> g_created_nodes{ 0 };

		using push_hook = void (*)();

		inline std::atomic<push_hook> g_push_hook{ nullptr };

		inline std::atomic<push_hook> g_writing_hook{ nullptr };
		inline std::atomic<push_hook> g_filled_hook{ nullptr };

#if defined(MPMC_KEEP_NODES)
		inline constexpr bool keep_nodes = true;
#else
		inline constexpr bool keep_nodes = false;
#endif

		inline void cpu_relax() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
			_mm_pause();
#elif defined(_MSC_VER) && (defined(_M_ARM64) || defined(_M_ARM64EC))
			__yield();
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
			__builtin_ia32_pause();
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__aarch64__)
			asm volatile("yield" ::: "memory");
#else
			std::this_thread::yield();
#endif
		}
	}

	// @brief 16 字节原子的后端选择与平台原语：通道差异只在这里用一小段 #if 收口，
	//   atomic16 本体用 if constexpr 分派。
	namespace atomic16_detail {

		enum class backend_kind {
			msvc_intrinsic,   // MSVC x64 / ARM64：_InterlockedCompareExchange128
			gnu_sync,         // GCC x86-64：__sync_* on __int128（内联 cmpxchg16b）
			aarch64_atomic,   // AArch64 GCC/Clang：__atomic_* on __int128（casp 或 ldaxp+stlxp）
			std_atomic_ref,   // 兜底：std::atomic_ref<raw128>
		};

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64) || defined(_M_ARM64EC))
		inline constexpr backend_kind active_backend = backend_kind::msvc_intrinsic;
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__)) && defined(__SIZEOF_INT128__)
		inline constexpr backend_kind active_backend = backend_kind::aarch64_atomic;
#elif defined(__GNUC__) && !defined(__clang__) && defined(__SIZEOF_INT128__) \
	&& defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16)
		inline constexpr backend_kind active_backend = backend_kind::gnu_sync;
#else
		inline constexpr backend_kind active_backend = backend_kind::std_atomic_ref;
#endif

#if defined(__SIZEOF_INT128__)
		using raw128 = __int128;
#else
		struct alignas(16) raw128 {
			long long lo;
			long long hi;
		};
#endif
		static_assert(sizeof(raw128) == 16, "raw128 必须为 16 字节");

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64) || defined(_M_ARM64EC))
		// MSVC 通道：x64 为 lock cmpxchg16b，ARM64 为 ldaxp/stlxp 指令序列；
		// CAS 读回同一值，要求存储位于可写内存（value_ 为 mutable）。
		inline raw128 msvc_load_raw(raw128& v) noexcept {
			long long comparand[2]{ 0, 0 };
			(void)::_InterlockedCompareExchange128(
				reinterpret_cast<volatile long long*>(&v), 0, 0, comparand);
			raw128 out{};
			std::memcpy(&out, comparand, sizeof(out));
			return out;
		}
		inline bool msvc_cas_raw(raw128& v, raw128& expected, raw128 desired) noexcept {
			long long comparand[2]{};
			long long exchange[2]{};
			std::memcpy(comparand, &expected, sizeof(comparand));
			std::memcpy(exchange, &desired, sizeof(exchange));
			const bool exchanged = ::_InterlockedCompareExchange128(
				reinterpret_cast<volatile long long*>(&v),
				exchange[1], exchange[0], comparand) != 0;
			if (!exchanged) std::memcpy(&expected, comparand, sizeof(expected));
			return exchanged;
		}
#else
		// 占位：非 MSVC 通道的 if constexpr 分支不会被实例化，仅保证名字可查。
		inline raw128 msvc_load_raw(raw128&) noexcept { return raw128{}; }
		inline bool msvc_cas_raw(raw128&, raw128&, raw128) noexcept { return false; }
#endif

#if defined(__GNUC__) && !defined(__clang__) && !defined(_MSC_VER) \
	&& defined(__SIZEOF_INT128__) && (defined(__x86_64__) || defined(__i386__))
		// GCC x86-64 通道：__atomic / std::atomic 对 16 字节会落到 libatomic，
		// 只有 __sync 会内联 cmpxchg16b；第一个参数必须带 volatile，value_ 是 mutable，
		// 因此这里不需要 const_cast。
		inline raw128 sync_load_raw(raw128& v) noexcept {
			return __sync_val_compare_and_swap(
				reinterpret_cast<volatile raw128*>(&v), raw128{ 0 }, raw128{ 0 });
		}
		inline bool sync_cas_raw(raw128& v, raw128& expected, raw128 desired) noexcept {
			auto* ptr = reinterpret_cast<volatile raw128*>(&v);
			if (__sync_bool_compare_and_swap(ptr, expected, desired)) return true;
			expected = __sync_val_compare_and_swap(ptr, expected, expected);
			return false;
		}
#else
		inline raw128 sync_load_raw(raw128&) noexcept { return raw128{}; }
		inline bool sync_cas_raw(raw128&, raw128&, raw128) noexcept { return false; }
#endif

#if (defined(__GNUC__) || defined(__clang__)) && !defined(_MSC_VER) && defined(__SIZEOF_INT128__)
		// AArch64 通道：__atomic_* 在 LSE 下生成 casp，基线 ARMv8 生成 ldaxp/stlxp 循环；
		// 内存序直接取 std::memory_order 的枚举值（与 GCC/Clang 的 __ATOMIC_* 编号一致）。
		inline raw128 builtin_load_raw(raw128& v, int order) noexcept {
#if defined(__GNUC__) && !defined(__clang__)
			// GCC AArch64：__atomic_load_n(16B) 会落到 libatomic 的 __atomic_load_16，
			// 与 CAS 走的 helper/casp 通道不一致。这里用 CAS 读回同一值（同 MSVC / GCC x64）。
			(void)order;
			auto* ptr = reinterpret_cast<volatile raw128*>(&v);
			return __sync_val_compare_and_swap(ptr, raw128{}, raw128{});
#else
			return __atomic_load_n(&v, order);
#endif
		}
		inline void builtin_store_raw(raw128& v, raw128 desired, int order) noexcept {
#if defined(__GNUC__) && !defined(__clang__)
			// GCC AArch64：__atomic_store_n(16B) 同样落到 libatomic；走 CAS 循环保持
			// load/store/CAS 三条操作共用同一条无锁 CAS 通道。
			(void)order;
			auto* ptr = reinterpret_cast<volatile raw128*>(&v);
			raw128 expected = __sync_val_compare_and_swap(ptr, raw128{}, raw128{});
			while (!__sync_bool_compare_and_swap(ptr, expected, desired)) {
				expected = __sync_val_compare_and_swap(ptr, raw128{}, raw128{});
			}
#else
			__atomic_store_n(&v, desired, order);
#endif
		}
		inline bool builtin_cas_raw(raw128& v, raw128& expected, raw128 desired,
			bool weak, int success, int failure) noexcept {
#if defined(__GNUC__) && !defined(__clang__)
			// GCC AArch64：weak 的 16 字节 CAS 会落到 libatomic 的
			// __atomic_compare_exchange_16；strong 结果满足 weak 的语义（允许但
			// 不要求伪失败），并且 LSE 下能内联成 casp。
			weak = false;
#endif
			return __atomic_compare_exchange_n(&v, &expected, desired, weak, success, failure);
		}
#else
		inline raw128 builtin_load_raw(raw128&, int) noexcept { return raw128{}; }
		inline void builtin_store_raw(raw128&, raw128, int) noexcept {}
		inline bool builtin_cas_raw(raw128&, raw128&, raw128, bool, int, int) noexcept { return false; }
#endif
	}

	// @brief MPMC 队列的编译期后端信息与节点生命周期统计。
	struct mpmc_stats {

#if defined(_MSC_VER) && defined(_M_X64)
		static constexpr bool uses_cmpxchg16b_intrinsic = true;
#else
		static constexpr bool uses_cmpxchg16b_intrinsic = false;
#endif

		[[nodiscard]] static constexpr const char* atomic_backend() noexcept {
			using atomic16_detail::backend_kind;
			if constexpr (atomic16_detail::active_backend == backend_kind::msvc_intrinsic) {
#if defined(_M_ARM64) || defined(_M_ARM64EC)
				return "MSVC intrinsic (ARM64 ldaxp/stlxp)";
#else
				return "MSVC intrinsic (lock cmpxchg16b)";
#endif
			} else if constexpr (atomic16_detail::active_backend == backend_kind::gnu_sync) {
				return "GCC __sync (lock cmpxchg16b)";
			} else if constexpr (atomic16_detail::active_backend == backend_kind::aarch64_atomic) {
				return "AArch64 __atomic (casp / ldaxp+stlxp)";
			} else {
				return "std::atomic_ref<16B>";
			}
		}

		[[nodiscard]] static long live_nodes() noexcept {
			return queue_detail::g_live_nodes.load(std::memory_order_relaxed);
		}

		[[nodiscard]] static long created_nodes() noexcept {
			return queue_detail::g_created_nodes.load(std::memory_order_relaxed);
		}
	};

	// @brief 测试缝：在 push 读取 tail 后插入回调。
	inline void mpmc_set_push_hook(queue_detail::push_hook fn) noexcept {
		queue_detail::g_push_hook.store(fn, std::memory_order_relaxed);
	}

	// @brief 测试缝：在槽位 writing / filled 窗口插入回调。
	inline void mpmc_set_slot_hooks(queue_detail::push_hook after_writing,
		queue_detail::push_hook after_filled) noexcept {
		queue_detail::g_writing_hook.store(after_writing, std::memory_order_relaxed);
		queue_detail::g_filled_hook.store(after_filled, std::memory_order_relaxed);
	}


	// @brief 16 字节原子的统一跨平台封装：MSVC intrinsic / GCC __sync / AArch64 __atomic / std::atomic_ref
	//   四条通道在编译期选定，方法体内只用 if constexpr 分派，不再按宏切整段类定义；
	//   底层由 atomic16_detail 的 raw128（__int128 或 {long long lo, hi}）承载，T 与 raw128
	//   之间用 std::bit_cast 互转。注意：CAS 读回式 load() 要求存储位于可写内存（不能是只读段）。
	template <typename T>
	class atomic16 {
		static_assert(sizeof(T) == 16, "atomic16 只接受 16 字节类型");
		static_assert(alignof(T) == 16, "atomic16 要求 16 字节对齐");
		static_assert(std::is_trivially_copyable_v<T>, "atomic16 要求 trivially copyable");

		using kind = atomic16_detail::backend_kind;
		using raw = atomic16_detail::raw128;

		struct traits {
			static constexpr raw make_storage(T value) noexcept {
				return std::bit_cast<raw>(value);
			}
			static constexpr T from_storage(raw value) noexcept {
				return std::bit_cast<T>(value);
			}
		};

		// mutable：const 成员 load() 也能把 &value_ 交给 CAS/__atomic，无需 const_cast。
		alignas(16) mutable raw value_{};

	public:
		static constexpr kind backend = atomic16_detail::active_backend;
		static constexpr bool is_always_lock_free =
			backend != kind::std_atomic_ref || std::atomic_ref<raw>::is_always_lock_free;

		// 零原子开销的初始化：直接写入底层存储，不经过 load()+CAS 自旋。
		constexpr atomic16() noexcept = default;
		constexpr atomic16(T desired) noexcept
			: value_(traits::make_storage(desired)) {}

		[[nodiscard]] T load(std::memory_order order = std::memory_order_seq_cst) const noexcept {
			raw snapshot{};
			if constexpr (backend == kind::msvc_intrinsic) {
				snapshot = atomic16_detail::msvc_load_raw(value_);
			} else if constexpr (backend == kind::gnu_sync) {
				snapshot = atomic16_detail::sync_load_raw(value_);
			} else if constexpr (backend == kind::aarch64_atomic) {
				snapshot = atomic16_detail::builtin_load_raw(value_, static_cast<int>(order));
			} else {
				snapshot = std::atomic_ref<raw>(value_).load(order);
			}
			return traits::from_storage(snapshot);
		}

		void store(T desired, std::memory_order order = std::memory_order_seq_cst) noexcept {
			if constexpr (backend == kind::aarch64_atomic) {
				atomic16_detail::builtin_store_raw(
					value_, traits::make_storage(desired), static_cast<int>(order));
			} else if constexpr (backend == kind::std_atomic_ref) {
				std::atomic_ref<raw>(value_).store(traits::make_storage(desired), order);
			} else {
				T expected = load(std::memory_order_relaxed);
				while (!compare_exchange_weak(expected, desired)) {
				}
			}
		}

		bool compare_exchange_strong(T& expected, T desired,
			std::memory_order success = std::memory_order_seq_cst,
			std::memory_order failure = std::memory_order_seq_cst) noexcept {
			raw expected_raw = traits::make_storage(expected);
			const raw desired_raw = traits::make_storage(desired);
			bool exchanged = false;
			if constexpr (backend == kind::msvc_intrinsic) {
				exchanged = atomic16_detail::msvc_cas_raw(value_, expected_raw, desired_raw);
			} else if constexpr (backend == kind::gnu_sync) {
				exchanged = atomic16_detail::sync_cas_raw(value_, expected_raw, desired_raw);
			} else if constexpr (backend == kind::aarch64_atomic) {
				exchanged = atomic16_detail::builtin_cas_raw(value_, expected_raw, desired_raw,
					false, static_cast<int>(success), static_cast<int>(failure));
			} else {
				exchanged = std::atomic_ref<raw>(value_).compare_exchange_strong(
					expected_raw, desired_raw, success, failure);
			}
			if (!exchanged) expected = traits::from_storage(expected_raw);
			return exchanged;
		}

		bool compare_exchange_weak(T& expected, T desired,
			std::memory_order success = std::memory_order_seq_cst,
			std::memory_order failure = std::memory_order_seq_cst) noexcept {
			if constexpr (backend == kind::aarch64_atomic) {
				raw expected_raw = traits::make_storage(expected);
				const raw desired_raw = traits::make_storage(desired);
				const bool exchanged = atomic16_detail::builtin_cas_raw(value_, expected_raw, desired_raw,
					true, static_cast<int>(success), static_cast<int>(failure));
				if (!exchanged) expected = traits::from_storage(expected_raw);
				return exchanged;
			} else if constexpr (backend == kind::std_atomic_ref) {
				raw expected_raw = traits::make_storage(expected);
				const raw desired_raw = traits::make_storage(desired);
				const bool exchanged = std::atomic_ref<raw>(value_).compare_exchange_weak(
					expected_raw, desired_raw, success, failure);
				if (!exchanged) expected = traits::from_storage(expected_raw);
				return exchanged;
			} else {
				return compare_exchange_strong(expected, desired, success, failure);
			}
		}
	};

	// @brief 双端无锁 MPMC 队列：pop() 从 head FIFO 推出，pop_tail() 从 tail LIFO 窃取。
	template <typename T>
	class mpmc_queue {
	private:
		struct node;

		// @brief 带 32 位槽位 tag 的 16 字节 CAS 节点指针，用于识别 ABA。
		struct alignas(16) counted_node_ptr {
			int external_count{ 0 };

			std::uint32_t tag{ 0 };
			node* ptr{ nullptr };
		};
		static_assert(sizeof(counted_node_ptr) == 2 * sizeof(void*));
		static_assert(alignof(counted_node_ptr) == 16);
		static_assert(std::is_trivially_copyable_v<counted_node_ptr>);

		using counted_node_ptr_atomic = atomic16<counted_node_ptr>;

		struct node_counter {

			std::uint64_t internal_count : 56 { 0 };
			std::uint64_t external_counters : 8 { 0 };
		};

		// @brief 槽位七态状态机。
		enum class slot_state : std::uint8_t {
			empty,
			writing,
			filled,
			linking,
			taken_head,
			taken_tail,
			retiring,
		};

		class node_pin;
		class slot_lease;

		// @brief 队列节点：数据指针、前后槽位与状态。
		struct node {
			std::atomic<T*> data{ nullptr };
			std::atomic<node_counter> count{ node_counter{ 0, 2 } };
			counted_node_ptr_atomic next;
			counted_node_ptr_atomic prev;
			std::atomic<slot_state> state{ slot_state::empty };

			node() noexcept {
				queue_detail::g_live_nodes.fetch_add(1, std::memory_order_relaxed);
				queue_detail::g_created_nodes.fetch_add(1, std::memory_order_relaxed);
			}
			node(const node&) = delete;
			node& operator=(const node&) = delete;
			~node() {
				queue_detail::g_live_nodes.fetch_sub(1, std::memory_order_relaxed);
			}
		private:
			friend class node_pin;
			friend class slot_lease;
			void release_ref() noexcept {
				node_counter old_counter = count.load(std::memory_order_relaxed);
				node_counter new_counter;
				do {
					new_counter = old_counter;
					--new_counter.internal_count;
				} while (!count.compare_exchange_strong(
					old_counter, new_counter,
					std::memory_order_seq_cst, std::memory_order_seq_cst));
				if (!new_counter.internal_count && !new_counter.external_counters) {
					if constexpr (!queue_detail::keep_nodes) delete this;
				}
			}
		};

		static counted_node_ptr make_slot(node* p, int ec, std::uint32_t tag) noexcept {
			counted_node_ptr v{};
			v.external_count = ec;
			v.tag = tag;
			v.ptr = p;
			return v;
		}

		static void increase_external_count(
			counted_node_ptr_atomic& counter, counted_node_ptr& old_counter) noexcept {
			counted_node_ptr new_counter;
			do {
				new_counter = old_counter;
				++new_counter.external_count;
			} while (!counter.compare_exchange_strong(
				old_counter, new_counter,
				std::memory_order_seq_cst, std::memory_order_seq_cst));
			old_counter.external_count = new_counter.external_count;
		}

		static void free_external_counter(counted_node_ptr& old_node_ptr) noexcept {
			node* const ptr = old_node_ptr.ptr;
			int const count_increase = old_node_ptr.external_count - 2;
			node_counter old_counter = ptr->count.load(std::memory_order_relaxed);
			node_counter new_counter;
			do {
				new_counter = old_counter;
				--new_counter.external_counters;
				new_counter.internal_count += count_increase;
			} while (!ptr->count.compare_exchange_strong(
				old_counter, new_counter,
				std::memory_order_seq_cst, std::memory_order_seq_cst));
			if (!new_counter.internal_count && !new_counter.external_counters) {
				if constexpr (!queue_detail::keep_nodes) delete ptr;
			}
		}

		static void add_external_counter_ref(node* n) noexcept {
			node_counter old_counter = n->count.load(std::memory_order_relaxed);
			node_counter new_counter;
			do {
				new_counter = old_counter;
				++new_counter.external_counters;
			} while (!n->count.compare_exchange_strong(
				old_counter, new_counter,
				std::memory_order_seq_cst, std::memory_order_seq_cst));
		}

		static void remove_external_counter_ref(node* n) noexcept {
			node_counter old_counter = n->count.load(std::memory_order_relaxed);
			node_counter new_counter;
			do {
				new_counter = old_counter;
				--new_counter.external_counters;
			} while (!n->count.compare_exchange_strong(
				old_counter, new_counter,
				std::memory_order_seq_cst, std::memory_order_seq_cst));
			if (!new_counter.internal_count && !new_counter.external_counters) {
				if constexpr (!queue_detail::keep_nodes) delete n;
			}
		}

		// @brief 节点引用 pin：保护 head/tail 槽免于回收并支持重绑定。
		class node_pin {
		public:
			explicit node_pin(counted_node_ptr_atomic& slot) noexcept : slot_(&slot) {
				value_ = slot.load(std::memory_order_relaxed);
				increase_external_count(slot, value_);
				pinned_ = value_.ptr;
				pinned_tag_ = value_.tag;
			}
			node_pin(const node_pin&) = delete;
			node_pin& operator=(const node_pin&) = delete;
			node_pin(node_pin&&) = delete;
			node_pin& operator=(node_pin&&) = delete;

			~node_pin() { abandon(); }

			[[nodiscard]] node* get() const noexcept { return pinned_; }
			node* operator->() const noexcept { return pinned_; }
			[[nodiscard]] counted_node_ptr& value() noexcept { return value_; }

			bool cas_replace(counted_node_ptr_atomic& slot, node* new_ptr,
				counted_node_ptr& out_old) noexcept {
				counted_node_ptr expected = value_;
				counted_node_ptr desired = make_slot(new_ptr, 1, pinned_tag_ + 1);
				for (;;) {
					if (slot.compare_exchange_strong(
						expected, desired,
						std::memory_order_seq_cst, std::memory_order_seq_cst)) {
						out_old = expected;
						pinned_ = nullptr;
						return true;
					}
					if (expected.ptr != pinned_ || expected.tag != pinned_tag_) {

						if (node* const p = std::exchange(pinned_, nullptr)) {
							p->release_ref();
						}
						return false;
					}

				}
			}

			[[nodiscard]] bool stale() const noexcept {
				if (pinned_ == nullptr) return true;
				counted_node_ptr v = slot_->load(std::memory_order_acquire);
				return v.ptr != pinned_ || v.tag != pinned_tag_;
			}

			void rebind() noexcept {
				abandon();
				value_ = slot_->load(std::memory_order_acquire);
				increase_external_count(*slot_, value_);
				pinned_ = value_.ptr;
				pinned_tag_ = value_.tag;
			}

			void abandon() noexcept {
				if (node* const p = std::exchange(pinned_, nullptr)) {
					for (;;) {
						counted_node_ptr v = slot_->load(std::memory_order_relaxed);
						if (v.ptr != p || v.tag != pinned_tag_) {
							p->release_ref();
							return;
						}
						counted_node_ptr desired = v;
						--desired.external_count;
						if (slot_->compare_exchange_weak(
							v, desired,
							std::memory_order_seq_cst, std::memory_order_seq_cst)) {
							return;
						}
					}
				}
			}
		private:
			counted_node_ptr_atomic* slot_{ nullptr };
			counted_node_ptr value_{};
			node* pinned_{ nullptr };
			std::uint32_t pinned_tag_{ 0 };
		};

		// @brief 前驱槽租约：临时占用节点并在销毁时归还引用。
		class slot_lease {
		public:
			explicit slot_lease(counted_node_ptr_atomic& slot) noexcept : slot_(&slot) {
				for (;;) {
					counted_node_ptr v = slot.load(std::memory_order_acquire);
					if (v.ptr == nullptr) {
						slot_ = nullptr;
						return;
					}
					counted_node_ptr desired = v;
					++desired.external_count;
					if (slot.compare_exchange_weak(
						v, desired,
						std::memory_order_seq_cst, std::memory_order_seq_cst)) {
						target_ = v.ptr;
						tag_ = v.tag;
						return;
					}
				}
			}
			slot_lease(const slot_lease&) = delete;
			slot_lease& operator=(const slot_lease&) = delete;
			~slot_lease() { release(); }

			[[nodiscard]] node* get() const noexcept { return target_; }

			void release() noexcept {
				if (slot_ == nullptr) return;
				if (target_ != nullptr) {
					node* const t = target_;
					for (;;) {
						counted_node_ptr v = slot_->load(std::memory_order_relaxed);
						if (v.ptr != t || v.tag != tag_) {

							t->release_ref();
							break;
						}
						counted_node_ptr desired = v;
						--desired.external_count;
						if (slot_->compare_exchange_weak(
							v, desired,
							std::memory_order_seq_cst, std::memory_order_seq_cst)) {
							break;
						}
					}
				}
				slot_ = nullptr;
				target_ = nullptr;
			}

			static void clear(counted_node_ptr_atomic& slot, node* expected_ptr) noexcept {
				for (;;) {
					counted_node_ptr v = slot.load(std::memory_order_acquire);
					if (v.ptr != expected_ptr) return;
					counted_node_ptr pinned = v;
					++pinned.external_count;
					if (!slot.compare_exchange_weak(
						v, pinned,
						std::memory_order_seq_cst, std::memory_order_seq_cst)) {
						continue;
					}
					const std::uint32_t my_tag = v.tag;
					for (;;) {
						counted_node_ptr cur = slot.load(std::memory_order_relaxed);
						if (cur.ptr != expected_ptr || cur.tag != my_tag) {
							expected_ptr->release_ref();
							return;
						}
						counted_node_ptr nullv = make_slot(nullptr, 0, cur.tag + 1);
						counted_node_ptr expected = cur;
						if (slot.compare_exchange_strong(
							expected, nullv,
							std::memory_order_seq_cst, std::memory_order_seq_cst)) {
							free_external_counter(cur);
							return;
						}
					}
				}
			}
		private:
			counted_node_ptr_atomic* slot_{ nullptr };
			node* target_{ nullptr };
			std::uint32_t tag_{ 0 };
		};

		static void prepare_new_prev(node* q, node* p) noexcept {
			add_external_counter_ref(p);
			q->prev.store(make_slot(p, 1, 1), std::memory_order_release);
		}
		static void undo_new_prev(node* q, node* p) noexcept {
			slot_lease::clear(q->prev, p);
		}

		static void spin_backoff(unsigned& spins) noexcept {
			if ((spins++ & 0x3FFu) != 0) queue_detail::cpu_relax();
			else std::this_thread::yield();
		}

		void advance_tail_from(node* current, node* next) noexcept {
			for (;;) {
				node_pin pin(tail);
				if (pin.get() != current) {
					pin.abandon();
					return;
				}
				counted_node_ptr old_tail{};
				if (pin.cas_replace(tail, next, old_tail)) {
					free_external_counter(old_tail);
					return;
				}

			}
		}

		node* finish_linking(node* ptr, node* candidate) noexcept {
			prepare_new_prev(candidate, ptr);
			counted_node_ptr slot_val = ptr->next.load(std::memory_order_acquire);
			node* succ = nullptr;
			bool linked = false;
			for (;;) {
				if (slot_val.ptr != nullptr) {
					succ = slot_val.ptr;
					break;
				}
				counted_node_ptr desired = make_slot(candidate, 1, slot_val.tag + 1);
				if (ptr->next.compare_exchange_weak(
					slot_val, desired,
					std::memory_order_seq_cst, std::memory_order_seq_cst)) {
					succ = candidate;
					linked = true;
					break;
				}
			}
			if (!linked) {
				undo_new_prev(candidate, ptr);
			}
			advance_tail_from(ptr, succ);
			ptr->state.store(slot_state::filled, std::memory_order_release);
			return linked ? nullptr : candidate;
		}

		counted_node_ptr_atomic head;
		counted_node_ptr_atomic tail;
		std::atomic<std::int64_t> m_size{ 0 };

	public:
		// @brief 16 字节 CAS 是否编译期无锁。
		[[nodiscard]] static constexpr bool is_lock_free() noexcept {
			return counted_node_ptr_atomic::is_always_lock_free;
		}

		mpmc_queue() {
			node* const n = new node;
			head.store(make_slot(n, 1, 1), std::memory_order_relaxed);
			tail.store(make_slot(n, 1, 1), std::memory_order_relaxed);
		}
		mpmc_queue(const mpmc_queue&) = delete;
		mpmc_queue& operator=(const mpmc_queue&) = delete;

		~mpmc_queue() {
			while (pop()) {
			}
			if constexpr (!queue_detail::keep_nodes) {
				delete head.load(std::memory_order_relaxed).ptr;
			}
		}

		// @brief 从 tail 端压入一个元素。
		template <typename U>
			requires std::constructible_from<T, U&&>
		void push(U&& value) {
			std::unique_ptr<T> new_data = std::make_unique<T>(std::forward<U>(value));
			std::unique_ptr<node> spare;
			unsigned spins = 0;
			node_pin tail_pin(tail);
			for (;;) {
				if (auto hook = queue_detail::g_push_hook.load(std::memory_order_relaxed)) {
					hook();
				}
				node* const ptr = tail_pin.get();
				slot_state expected = slot_state::empty;
				if (ptr->state.compare_exchange_strong(
					expected, slot_state::writing,
					std::memory_order_acq_rel, std::memory_order_acquire)) {
					if (auto hook = queue_detail::g_writing_hook.load(std::memory_order_relaxed)) {
						hook();
					}
					ptr->data.store(new_data.get(), std::memory_order_relaxed);
					m_size.fetch_add(1, std::memory_order_relaxed);
					ptr->state.store(slot_state::filled, std::memory_order_release);
					if (auto hook = queue_detail::g_filled_hook.load(std::memory_order_relaxed)) {
						hook();
					}

					if (!spare) spare.reset(new node);
					slot_state link_expected = slot_state::filled;
					if (!ptr->state.compare_exchange_strong(
						link_expected, slot_state::linking,
						std::memory_order_acq_rel, std::memory_order_acquire)) {
						new_data.release();
						return;
					}
					if (finish_linking(ptr, spare.get()) == nullptr) {
						spare.release();
					}
					new_data.release();
					return;
				}

				if (expected == slot_state::writing) {

					spin_backoff(spins);
					continue;
				}
				if (expected == slot_state::linking) {

					if ((spins & 0x3Fu) == 0 && tail_pin.stale()) {
						tail_pin.rebind();
					}
					spin_backoff(spins);
					continue;
				}
				if (expected == slot_state::filled) {

					if (tail_pin.stale()) {
						tail_pin.rebind();
						continue;
					}

					if (!spare) spare.reset(new node);
					slot_state link_expected = slot_state::filled;
					if (ptr->state.compare_exchange_strong(
						link_expected, slot_state::linking,
						std::memory_order_acq_rel, std::memory_order_acquire)) {
						if (finish_linking(ptr, spare.get()) == nullptr) {
							spare.release();
						}
						continue;
					}
					spin_backoff(spins);
					continue;
				}

				if (tail_pin.stale()) {
					tail_pin.rebind();
					continue;
				}
				spin_backoff(spins);
				continue;
			}
		}

		// @brief 从 head 端推出元素（FIFO）；队列真空时返回 nullptr。
		[[nodiscard]] std::unique_ptr<T> pop() {
			unsigned spins = 0;
			for (;;) {
				node_pin pin(head);
				node* const ptr = pin.get();
				const bool at_tail = (ptr == tail.load(std::memory_order_acquire).ptr);
				const slot_state st = ptr->state.load(std::memory_order_acquire);

				if (st == slot_state::filled && !at_tail) {
					slot_state expected = slot_state::filled;
					if (!ptr->state.compare_exchange_strong(
						expected, slot_state::taken_head,
						std::memory_order_acq_rel, std::memory_order_acquire)) {
						continue;
					}

					counted_node_ptr next = ptr->next.load(std::memory_order_acquire);
					if (next.ptr == nullptr) {

						T* const res = ptr->data.exchange(nullptr, std::memory_order_relaxed);
						ptr->state.store(slot_state::empty, std::memory_order_release);
						m_size.fetch_sub(1, std::memory_order_relaxed);
						return std::unique_ptr<T>(res);
					}
					T* const res = ptr->data.exchange(nullptr, std::memory_order_relaxed);

					slot_lease::clear(next.ptr->prev, ptr);
					counted_node_ptr old_head{};
					if (pin.cas_replace(head, next.ptr, old_head)) {
						free_external_counter(old_head);
					}
					m_size.fetch_sub(1, std::memory_order_relaxed);
					return std::unique_ptr<T>(res);
				}
				if (at_tail && st == slot_state::empty) {
					return nullptr;
				}

				spin_backoff(spins);
			}
		}

		// @brief 从 tail 端窃取最新元素（LIFO）；在途写入或空时返回 nullptr。
		[[nodiscard]] std::unique_ptr<T> pop_tail() {
			node_pin tail_pin(tail);
			node* const t = tail_pin.get();
			slot_state expected_t = slot_state::empty;
			if (!t->state.compare_exchange_strong(
				expected_t, slot_state::retiring,
				std::memory_order_acq_rel, std::memory_order_acquire)) {
				return nullptr;
			}

			slot_lease prev_lease(t->prev);
			node* const p = prev_lease.get();
			if (p == nullptr) {
				t->state.store(slot_state::empty, std::memory_order_release);
				return nullptr;
			}
			slot_state expected_p = slot_state::filled;
			if (!p->state.compare_exchange_strong(
				expected_p, slot_state::taken_tail,
				std::memory_order_acq_rel, std::memory_order_acquire)) {
				t->state.store(slot_state::empty, std::memory_order_release);
				return nullptr;
			}

			add_external_counter_ref(p);

			counted_node_ptr old_tail{};
			if (!tail_pin.cas_replace(tail, p, old_tail)) {

				remove_external_counter_ref(p);
				slot_state exp_p = slot_state::taken_tail;
				p->state.compare_exchange_strong(exp_p, slot_state::filled);
				t->state.store(slot_state::empty, std::memory_order_release);
				return nullptr;
			}

			slot_lease::clear(p->next, t);

			prev_lease.release();
			slot_lease::clear(t->prev, p);

			free_external_counter(old_tail);

			T* const res = p->data.exchange(nullptr, std::memory_order_relaxed);
			p->state.store(slot_state::empty, std::memory_order_release);
			m_size.fetch_sub(1, std::memory_order_relaxed);
			return std::unique_ptr<T>(res);
		}

		[[nodiscard]] std::size_t size() const noexcept {
			const std::int64_t s = m_size.load(std::memory_order_relaxed);
			return s < 0 ? 0 : static_cast<std::size_t>(s);
		}
		[[nodiscard]] bool empty() const noexcept {
			return size() == 0;
		}
	};

	// @brief 批量 pop 最多 chunk_size 个元素到 chunk。
	template <typename T>
	void pop_chunk(mpmc_queue<T>& queue, std::vector<T>& chunk,
		std::size_t chunk_size = 256) {
		for (std::size_t count = 0; count < chunk_size; ++count) {
			auto item = queue.pop();
			if (!item) break;
			chunk.push_back(std::move(*item));
		}
	}

	// @brief 排空队列到 batch。
	template <typename T>
	void pop_all(mpmc_queue<T>& queue, std::vector<T>& batch) {
		while (auto item = queue.pop()) batch.push_back(std::move(*item));
	}

#if defined(MPMC_REQUIRE_LOCK_FREE)
	static_assert(mpmc_queue<int>::is_lock_free(),
		"16 字节 CAS 退化成了带锁实现：MSVC 需要 x64，GCC 需要 -mcx16，"
		"Clang 需要 -mcx16 或 -march=x86-64-v2 及以上");
#endif

	// @brief 基于 mpmc_queue 的 PMR 内存池（28 档 size class，32 块一批）。
	class mpmc_pool_resource final : public std::pmr::unsynchronized_pool_resource {
	public:
		static constexpr std::size_t max_supported_alignment = alignof(std::max_align_t);
		static constexpr std::size_t chunks_per_refill = 32;

		static constexpr std::size_t size_classes[] = {
			16,  32,  48,  64,  80,  96,  112, 128,
			160, 192, 224, 256, 320, 384, 448, 512,
			640, 768, 896, 1024, 1280, 1536, 1792, 2048,
			2560, 3072, 3584, 4096
		};
		static constexpr std::size_t num_classes = std::size(size_classes);

		explicit mpmc_pool_resource(
			std::pmr::memory_resource* upstream = std::pmr::get_default_resource())
			: std::pmr::unsynchronized_pool_resource(
				std::pmr::pool_options{}, upstream)
			, upstream_(upstream ? upstream : std::pmr::get_default_resource())
		{
			for (std::size_t i = 0; i < num_classes; ++i) {
				free_lists_[i] = std::make_unique<free_list>();
			}
		}

		~mpmc_pool_resource() override { release(); }

		mpmc_pool_resource(const mpmc_pool_resource&) = delete;
		mpmc_pool_resource& operator=(const mpmc_pool_resource&) = delete;

		void release() {
			for (std::size_t i = 0; i < num_classes; ++i) {
				while (free_lists_[i]->pop()) {
				}
			}
			while (auto c = chunks_.pop()) {
				upstream_->deallocate(c->ptr, c->bytes, max_supported_alignment);
			}
		}

		[[nodiscard]] std::size_t free_count(std::size_t i) const noexcept {
			return i < num_classes ? free_lists_[i]->size() : 0;
		}
		[[nodiscard]] bool queue_is_lock_free() const noexcept {
			return mpmc_queue<allocated_chunk>::is_lock_free();
		}

	private:
		using free_list = mpmc_queue<void*>;

		struct allocated_chunk {
			void* ptr;
			std::size_t bytes;
		};

		static bool find_class(std::size_t bytes, std::size_t& idx,
			std::size_t& block_size) noexcept {
			for (std::size_t i = 0; i < num_classes; ++i) {
				if (bytes <= size_classes[i]) {
					idx = i;
					block_size = size_classes[i];
					return true;
				}
			}
			return false;
		}

		void* try_pop(std::size_t idx) noexcept {
			for (int i = 0; i < 4; ++i) {
				auto item = free_lists_[idx]->pop();
				if (item) return *item;
			}
			return nullptr;
		}

		void refill(std::size_t idx) {
			const std::size_t block_size = size_classes[idx];
			const std::size_t chunk_bytes = block_size * chunks_per_refill;
			void* chunk = upstream_->allocate(chunk_bytes, max_supported_alignment);
			chunks_.push(allocated_chunk{ chunk, chunk_bytes });
			char* cursor = static_cast<char*>(chunk);
			for (std::size_t i = 0; i < chunks_per_refill; ++i) {
				free_lists_[idx]->push(cursor + i * block_size);
			}
		}

		void* do_allocate(std::size_t bytes, std::size_t alignment) override {
			if (bytes == 0) bytes = 1;
			if (alignment > max_supported_alignment) {
				return upstream_->allocate(bytes, alignment);
			}
			std::size_t idx = 0, block_size = 0;
			if (!find_class(bytes, idx, block_size)) {
				return upstream_->allocate(bytes, alignment);
			}
			if (void* p = try_pop(idx)) return p;
			refill(idx);
			if (void* p = try_pop(idx)) return p;
			return upstream_->allocate(bytes, alignment);
		}

		void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
			if (p == nullptr) return;
			if (alignment > max_supported_alignment) {
				upstream_->deallocate(p, bytes, alignment);
				return;
			}
			std::size_t idx = 0, block_size = 0;
			if (!find_class(bytes, idx, block_size)) {
				upstream_->deallocate(p, bytes, alignment);
				return;
			}
			free_lists_[idx]->push(p);
		}

		std::unique_ptr<free_list> free_lists_[num_classes];
		mpmc_queue<allocated_chunk> chunks_;
		std::pmr::memory_resource* upstream_;
	};

	// @brief 获取进程级默认 mpmc 内存池资源。
	inline std::pmr::memory_resource* get_mpmc_default_resource() {
		static mpmc_pool_resource res;
		return &res;
	}

	// @brief 属性模板主声明：值形态特化在 utils.property 模块，引用视图形态在下。
	template <class T, bool = std::is_lvalue_reference_v<T>>
	class Property;

	namespace detail {
		struct PropertyAccess;
	}

	// @brief 引用视图形态：包装 getter/setter，可带写拦截与变更回调。
	template <class T>
	class Property<T&, true> {
	public:
		using Getter = std::function<T()>;
		using Setter = std::function<void(const T&)>;
		using WriteInterceptor = std::function<bool(const T&)>;
		using ChangedCallback = std::function<void(const T&)>;

		friend struct detail::PropertyAccess;

		Property() = default;
		// @brief 构造只读 getter 视图。
		explicit Property(Getter getter)
			: getter_(std::move(getter)) {
		}
		// @brief 构造 getter + setter 可写视图。
		Property(Getter getter, Setter setter)
			: getter_(std::move(getter)), setter_(std::move(setter)) {
		}

		Property(const Property&) = delete;
		Property& operator=(const Property&) = delete;
		Property(Property&&) = default;
		Property& operator=(Property&&) = default;

		// @brief 经写拦截器后调用 setter 并触发变更回调。
		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property>) && std::constructible_from<T, U>
		Property& operator=(U&& value) {
			T typed(std::forward<U>(value));
			if (interceptor_ && interceptor_(typed)) {
				return *this;
			}
			if (setter_) {
				setter_(typed);
			}
			if (changed_) {
				changed_(typed);
			}
			return *this;
		}

		void ChangedInvolve(ChangedCallback callback) {
			changed_ = std::move(callback);
		}

		void SetWriteInterceptor(WriteInterceptor interceptor) {
			interceptor_ = std::move(interceptor);
		}

		[[nodiscard]] bool HasWriteInterceptor() const {
			return static_cast<bool>(interceptor_);
		}

		operator T() const {
			return getter_ ? getter_() : T{};
		}

	private:
		Getter getter_;
		Setter setter_;
		WriteInterceptor interceptor_;
		ChangedCallback changed_;
	};

	namespace detail {
		struct PropertyAccess {
			template <typename T>
			static typename Property<T&>::Setter Writer(const Property<T&>& property) {
				return property.setter_;
			}

			template <typename T>
			static typename Property<T&>::Getter Reader(const Property<T&>& property) {
				return property.getter_;
			}

			template <typename T>
			static bool Writable(const Property<T&>& property) {
				return static_cast<bool>(property.setter_);
			}
		};
	}

	template <class T>
	[[nodiscard]] bool operator==(const Property<T&>& lhs, const T& rhs) {
		return static_cast<T>(lhs) == rhs;
	}

	template <class T>
	[[nodiscard]] bool operator==(const T& lhs, const Property<T&>& rhs) {
		return lhs == static_cast<T>(rhs);
	}

	template <class T>
	[[nodiscard]] bool operator!=(const Property<T&>& lhs, const T& rhs) {
		return !(lhs == rhs);
	}

	template <class T>
	[[nodiscard]] bool operator!=(const T& lhs, const Property<T&>& rhs) {
		return !(lhs == rhs);
	}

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
				}
				else {
					D* p = new D(std::forward<F>(f));
					std::memcpy(static_cast<void*>(storage_), &p, sizeof(p));
					ops_ = heap_ops<D>();
				}
			}

			task(task&& other) noexcept {
				if (other.ops_ != nullptr) {
					other.ops_->relocate(static_cast<void*>(storage_),
						static_cast<void*>(other.storage_));
					ops_ = other.ops_;
					other.ops_ = nullptr;
				}
			}
			task& operator=(task&& other) noexcept {
				if (this != &other) {
					reset();
					if (other.ops_ != nullptr) {
						other.ops_->relocate(static_cast<void*>(storage_),
							static_cast<void*>(other.storage_));
						ops_ = other.ops_;
						other.ops_ = nullptr;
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

			template <typename D>
			static void invoke_inline(void* p) { (*static_cast<D*>(p))(); }
			template <typename D>
			static void destroy_inline(void* p) noexcept { static_cast<D*>(p)->~D(); }
			template <typename D>
			static void relocate_inline(void* dst, void* src) noexcept {
				::new (dst) D(std::move(*static_cast<D*>(src)));
				static_cast<D*>(src)->~D();
			}
			template <typename D>
			static void invoke_heap(void* p) {
				D* obj;
				std::memcpy(&obj, p, sizeof(obj));
				(*obj)();
			}
			template <typename D>
			static void destroy_heap(void* p) noexcept {
				D* obj;
				std::memcpy(&obj, p, sizeof(obj));
				delete obj;
			}
			template <typename D>
			static void relocate_heap(void* dst, void* src) noexcept {
				std::memcpy(dst, src, sizeof(D*));
			}
			template <typename D>
			static const ops_t* inline_ops() noexcept {
				static constexpr ops_t v{ &invoke_inline<D>, &destroy_inline<D>, &relocate_inline<D> };
				return &v;
			}
			template <typename D>
			static const ops_t* heap_ops() noexcept {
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

	}

	// @brief 基于共享 mpmc_queue 的线程池：推出/窃取双调度路径。
	//   句柄与运行状态分离：worker 线程只捕获 core 的 shared_ptr，不依赖 thread_pool 句柄存活。
	//   即使最后一个 shared_ptr<thread_pool> 在池自身 worker 上释放（例如任务闭包捕获了
	//   shared_ptr<thread_pool>），~thread_pool() 也只发出停止信号并立即返回；core 由 worker
	//   入口的 shared_ptr 保活，最后退出的 worker 在 ~core() 中回收其余线程（分离自身），
	//   不会再出现"在自身 worker 上 join 自己"的 resource_deadlock_would_occur / terminate。
	class thread_pool {
	public:
		using task_type = thread_pool_detail::task;

		[[nodiscard]] static std::size_t default_thread_count() noexcept {
			const unsigned hc = std::thread::hardware_concurrency();
			return hc == 0 ? std::size_t{ 1 } : static_cast<std::size_t>(hc);
		}

		// @brief 任务抛异常时的处理策略。
		enum class exception_policy {
			stop_pool,
			continue_,
		};

		// @brief 关闭时对未执行任务的处理策略。
		enum class shutdown_policy {
			cancel_pending,
			drain_pending,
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
		// @brief 线程池运行状态：所有字段与调度逻辑都在 core 中，worker 线程只捕获 core 的 shared_ptr。
		struct core : std::enable_shared_from_this<core> {
			core(std::size_t threads, exception_policy policy) : exception_policy_(policy) {
				if (threads == 0) threads = thread_pool::default_thread_count();
				worker_target_.store(threads, std::memory_order_release);
				workers_.reserve(threads);
			}

			~core() noexcept {
				// 常规路径下 worker 已全部 join（jthread 不可 join）；若 core 在最后一个 worker
				// 上释放（句柄在 worker 上析构），则分离自身并 join 其余已退出的线程。
				const auto self = std::this_thread::get_id();
				for (auto& w : workers_) {
					if (!w.joinable()) continue;
					if (w.get_id() == self) {
						w.detach();
					}
					else {
						w.join();
					}
				}
			}

			void start() {
				const std::size_t threads = worker_target_.load(std::memory_order_acquire);
				try {
					for (std::size_t i = 0; i < threads; ++i) {
						spawn_worker(i);
					}
				}
				catch (...) {
					worker_target_.store(current_workers_.load(std::memory_order_acquire),
						std::memory_order_release);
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
				}
				catch (...) {
					spawned_total_.fetch_sub(1, std::memory_order_acq_rel);
					throw;
				}
				current_workers_.fetch_add(1, std::memory_order_acq_rel);
			}

			// @brief 提交任务并返回 future。
			template <typename F, typename... Args>
				requires std::invocable<F, Args...>
			[[nodiscard]] auto submit(F&& f, Args&&... args)
				-> std::future<std::invoke_result_t<F, Args...>> {
				using R = std::invoke_result_t<F, Args...>;
				if (!accepting_.load(std::memory_order_acquire)) {
					throw std::runtime_error("thread_pool: submit() after shutdown");
				}
				std::promise<R> promise;
				std::future<R> future = promise.get_future();
				auto nudge = [call = std::forward<F>(f),
					...captured = std::forward<Args>(args),
					p = std::move(promise)]() mutable {
						try {
							if constexpr (std::is_void_v<R>) {
								std::invoke(std::move(call), std::move(captured)...);
								p.set_value();
							}
							else {
								p.set_value(std::invoke(std::move(call), std::move(captured)...));
							}
						}
						catch (...) {

							p.set_exception(std::current_exception());
							throw;
						}
					};
				submitted_.fetch_add(1, std::memory_order_relaxed);
				try {
					queue_.push(task_type(std::move(nudge)));
				}
				catch (...) {
					submitted_.fetch_sub(1, std::memory_order_relaxed);
					throw;
				}
				bump_activity();
				wake_epoch_.fetch_add(1, std::memory_order_acq_rel);
				wake_epoch_.notify_one();
				return future;
			}

			// @brief 投递无结果任务（不创建 future/promise），供执行器适配层使用。
			template <typename F>
				requires std::invocable<F>
			void post(F&& f) {
				if (!accepting_.load(std::memory_order_acquire)) {
					throw std::runtime_error("thread_pool: post() after shutdown");
				}
				submitted_.fetch_add(1, std::memory_order_relaxed);
				try {
					queue_.push(task_type(std::forward<F>(f)));
				}
				catch (...) {
					submitted_.fetch_sub(1, std::memory_order_relaxed);
					throw;
				}
				bump_activity();
				wake_epoch_.fetch_add(1, std::memory_order_acq_rel);
				wake_epoch_.notify_one();
			}

			// @brief 活动纪元：提交新任务或外部唤醒时递增，供协助等待的 worker 与自身事件共同等待。
			[[nodiscard]] std::uint64_t activity_epoch() const noexcept {
				return activity_epoch_.load(std::memory_order_acquire);
			}

			// @brief 唤醒正在协助等待的 worker（例如跳线程投递了它等待的续体）。
			void notify_activity() noexcept {
				bump_activity();
			}

			void wait_activity(std::uint64_t observed) const noexcept {
				activity_waiters_.fetch_add(1, std::memory_order_seq_cst);
				while (activity_epoch_.load(std::memory_order_seq_cst) == observed) {
					activity_epoch_.wait(observed, std::memory_order_acquire);
				}
				activity_waiters_.fetch_sub(1, std::memory_order_acq_rel);
			}

			// @brief 尝试从队列按 FIFO 取一个待执行任务并执行；异常不触发 stop_pool。
			[[nodiscard]] bool try_run_one() noexcept {
				if (stop_.load(std::memory_order_acquire)) {
					return false;
				}
				// 外部线程执行任务时，任务闭包可能释放最后一个 shared_ptr<thread_pool>；
				// 持有一份 core 引用直到调用结束，避免 core 在调用栈内被析构。
				std::shared_ptr<core> keep;
				if (current_core_ != this) {
					keep = shared_from_this();
				}
				auto popped = queue_.pop();
				if (!popped) {
					return false;
				}
				dequeued_.fetch_add(1, std::memory_order_relaxed);
				execute_assist(std::move(*popped));
				return true;
			}

			// @brief 停止接收新任务并关闭工作线程。
			void shutdown(shutdown_policy policy = shutdown_policy::cancel_pending) noexcept {
				lock_structure();
				accepting_.store(false, std::memory_order_release);
				if (policy == shutdown_policy::drain_pending) {
					wait_for_idle();
				}
				request_stop();
				join_all();
				drain_cancel();
				unlock_structure();
			}

			// @brief 等待所有已提交任务完成。
			void wait_for_idle() const noexcept {
				const std::uint64_t target = submitted_.load(std::memory_order_acquire);
				std::uint64_t done = completed_.load(std::memory_order_acquire);
				while (done < target && !stop_.load(std::memory_order_acquire)) {
					completed_.wait(done, std::memory_order_acquire);
					done = completed_.load(std::memory_order_acquire);
				}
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
				std::uint64_t s = sleeping_workers_.load(std::memory_order_acquire);
				while (s < want && !stop_.load(std::memory_order_acquire)) {
					sleeping_workers_.wait(s, std::memory_order_acquire);
					s = sleeping_workers_.load(std::memory_order_acquire);
				}
			}

			[[nodiscard]] bool stop_requested() const noexcept {
				return stop_.load(std::memory_order_acquire);
			}
			[[nodiscard]] exception_policy get_exception_policy() const noexcept {
				return exception_policy_;
			}
			// @brief 读取当前运行统计。
			[[nodiscard]] stats_snapshot snapshot() const noexcept {
				stats_snapshot s;
				s.submitted = submitted_.load(std::memory_order_relaxed);
				s.completed = completed_.load(std::memory_order_relaxed);
				s.dequeued = dequeued_.load(std::memory_order_relaxed);
				s.stolen = stolen_.load(std::memory_order_relaxed);
				s.exceptions = exceptions_.load(std::memory_order_relaxed);
				s.cancelled = cancelled_.load(std::memory_order_relaxed);
				s.queue_size = queue_.size();
				s.thread_count = current_workers_.load(std::memory_order_acquire);
				return s;
			}

			task_type fetch(bool woke_from_wait) noexcept {
				if (woke_from_wait) {
					if (auto t = queue_.pop_tail()) {
						stolen_.fetch_add(1, std::memory_order_relaxed);
						return task_type(std::move(*t));
					}
				}
				if (auto t = queue_.pop()) {
					dequeued_.fetch_add(1, std::memory_order_relaxed);
					return task_type(std::move(*t));
				}
				if (!woke_from_wait) {
					if (auto t = queue_.pop_tail()) {
						stolen_.fetch_add(1, std::memory_order_relaxed);
						return task_type(std::move(*t));
					}
				}
				return task_type{};
			}

			void execute(task_type&& t) noexcept {
				try {
					t();
				}
				catch (...) {
					exceptions_.fetch_add(1, std::memory_order_relaxed);
					completed_.fetch_add(1, std::memory_order_release);
					completed_.notify_all();
					if (exception_policy_ == exception_policy::stop_pool) {

						request_stop();
					}
					return;
				}
				completed_.fetch_add(1, std::memory_order_release);
				completed_.notify_all();
			}

			// @brief 与 execute 相同地记账，但异常时绝不触发 stop_pool（协助路径专用）。
			void execute_assist(task_type&& t) noexcept {
				try {
					t();
				}
				catch (...) {
					exceptions_.fetch_add(1, std::memory_order_relaxed);
					completed_.fetch_add(1, std::memory_order_release);
					completed_.notify_all();
					return;
				}
				completed_.fetch_add(1, std::memory_order_release);
				completed_.notify_all();
			}

			void worker_loop(std::size_t id) noexcept {
				current_core_ = this;
				bool woke = false;
				for (;;) {
					if (retire_requested(id)) {
						// 退出前把可能被本 worker 抢到的任务唤醒接力给其他 worker。
						wake_epoch_.notify_one();
						break;
					}
					const std::uint64_t observed = wake_epoch_.load(std::memory_order_acquire);
					task_type t = fetch(woke);
					woke = false;
					if (t) {
						execute(std::move(t));
						continue;
					}
					if (retire_requested(id)) {
						wake_epoch_.notify_one();
						break;
					}
					sleeping_workers_.fetch_add(1, std::memory_order_release);
					sleeping_workers_.notify_all();
					while (wake_epoch_.load(std::memory_order_acquire) == observed) {
						wake_epoch_.wait(observed, std::memory_order_acquire);
					}
					sleeping_workers_.fetch_sub(1, std::memory_order_relaxed);
					woke = true;
				}
				exited_total_.fetch_add(1, std::memory_order_release);
			}

			// @brief 工作线程退出条件：全局停止或编号超出目标线程数。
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

			// @brief 串行化 resize / shutdown 对 workers_ 的修改。
			struct structure_lock_guard {
				core& state;

				explicit structure_lock_guard(core& target) noexcept : state(target) {
					state.lock_structure();
				}
				~structure_lock_guard() { state.unlock_structure(); }
				structure_lock_guard(const structure_lock_guard&) = delete;
				structure_lock_guard& operator=(const structure_lock_guard&) = delete;
			};

			[[nodiscard]] std::size_t live_workers() const noexcept {
				return spawned_total_.load(std::memory_order_acquire)
					- exited_total_.load(std::memory_order_acquire);
			}

			// @brief 写入线程数配置：扩容立即增开线程，缩容等待多余线程退出后回收。
			void set_thread_count(std::size_t requested) {
				if (requested == 0) {
					throw std::invalid_argument("thread_pool: thread_count must be >= 1");
				}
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
						for (std::size_t index = current; index < requested; ++index) {
							spawn_worker(index);
						}
					}
					catch (...) {
						worker_target_.store(current_workers_.load(std::memory_order_acquire),
							std::memory_order_release);
						throw;
					}
					return;
				}
				worker_target_.store(requested, std::memory_order_release);
				// 只唤醒一次全部 worker，直接 join 多余线程退出；避免循环释放信号量造成计数膨胀。
				wake_epoch_.fetch_add(1, std::memory_order_acq_rel);
				wake_epoch_.notify_all();
				while (workers_.size() > requested) {
					if (workers_.back().joinable()) {
						workers_.back().join();
					}
					workers_.pop_back();
				}
				current_workers_.store(requested, std::memory_order_release);
			}

			// @brief 仅当有 worker 正在协助等待时通知活动纪元，避免热路径无条件 notify_all。
			void bump_activity() noexcept {
				activity_epoch_.fetch_add(1, std::memory_order_seq_cst);
				if (activity_waiters_.load(std::memory_order_seq_cst) != 0) {
					activity_epoch_.notify_all();
				}
			}

			void request_stop() noexcept {
				accepting_.store(false, std::memory_order_release);
				const bool was_stopped = stop_.exchange(true, std::memory_order_acq_rel);
				if (!was_stopped) {
					stop_.notify_all();
					completed_.notify_all();
					sleeping_workers_.notify_all();

					wake_epoch_.fetch_add(1, std::memory_order_acq_rel);
					wake_epoch_.notify_all();
					drain_cancel();
				}
			}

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
					if (!w.joinable()) continue;
					// 在自身 worker 上调用 shutdown() 时跳过自己，由 ~core() 兜底。
					if (w.get_id() == self) continue;
					w.join();
				}
			}

			mpmc_queue<task_type> queue_;
			std::atomic<std::uint64_t> wake_epoch_{ 0 };
			std::atomic<std::size_t> worker_target_{ 0 };
			std::atomic<std::size_t> spawned_total_{ 0 };
			std::atomic<std::size_t> exited_total_{ 0 };
			std::atomic<std::size_t> current_workers_{ 0 };
			std::atomic<bool> stop_{ false };
			std::atomic<bool> accepting_{ true };
			std::atomic<bool> shutdown_lock_{ false };
			exception_policy exception_policy_;
			std::vector<std::jthread> workers_;

			std::atomic<std::uint64_t> submitted_{ 0 };
			std::atomic<std::uint64_t> completed_{ 0 };
			std::atomic<std::uint64_t> sleeping_workers_{ 0 };
			std::atomic<std::uint64_t> dequeued_{ 0 };
			std::atomic<std::uint64_t> stolen_{ 0 };
			std::atomic<std::uint64_t> exceptions_{ 0 };
			std::atomic<std::uint64_t> cancelled_{ 0 };
			std::atomic<std::uint64_t> activity_epoch_{ 0 };
			mutable std::atomic<std::uint32_t> activity_waiters_{ 0 };

			// @brief 当前线程所属的 core；worker_loop 入口设置，供 current() 与自 join 检测使用。
			inline static thread_local core* current_core_ = nullptr;
			// @brief 公开句柄指针；句柄析构开始时置空，避免 current() 返回悬空指针。
			std::atomic<thread_pool*> owner_{ nullptr };
		};

		std::shared_ptr<core> core_;

	public:
		// @brief 线程数配置视图：读取返回当前工作线程数；写入实时增减工作线程（>=1）。
		Property<std::size_t&> thread_count;

		// @brief 构造线程池；threads=0 时取硬件并发数。
		explicit thread_pool(std::size_t threads = 0,
			exception_policy policy = exception_policy::stop_pool)
			: core_(std::make_shared<core>(threads, policy)),
			  thread_count(
				  [state = core_.get()]() -> std::size_t {
					  return state->current_workers_.load(std::memory_order_acquire);
				  },
				  [state = core_.get()](const std::size_t& count) { state->set_thread_count(count); }) {
			core_->owner_.store(this, std::memory_order_release);
			core_->start();
		}

		~thread_pool() {
			if (!core_) {
				return;
			}
			core_->owner_.store(nullptr, std::memory_order_release);
			if (core::current_core_ == core_.get()) {
				// 最后一个 shared_ptr 在池自身 worker 上释放：不能在这里同步 join 自己。
				// 只发出停止信号；core 由 worker 入口捕获的 shared_ptr 保活，最后退出的 worker 收尾。
				core_->request_stop();
				return;
			}
			core_->shutdown(shutdown_policy::cancel_pending);
		}

		thread_pool(const thread_pool&) = delete;
		thread_pool& operator=(const thread_pool&) = delete;
		thread_pool(thread_pool&&) = delete;
		thread_pool& operator=(thread_pool&&) = delete;

		// @brief 提交任务并返回 future。
		template <typename F, typename... Args>
			requires std::invocable<F, Args...>
		[[nodiscard]] auto submit(F&& f, Args&&... args)
			-> std::future<std::invoke_result_t<F, Args...>> {
			return core_->submit(std::forward<F>(f), std::forward<Args>(args)...);
		}

		// @brief 投递无结果任务（不创建 future/promise），供执行器适配层使用。
		template <typename F>
			requires std::invocable<F>
		void post(F&& f) {
			core_->post(std::forward<F>(f));
		}

		// @brief 活动纪元：提交新任务或外部唤醒时递增，供协助等待的 worker 与自身事件共同等待。
		[[nodiscard]] std::uint64_t activity_epoch() const noexcept {
			return core_->activity_epoch();
		}

		// @brief 唤醒正在协助等待的 worker（例如跳线程投递了它等待的续体）。
		void notify_activity() noexcept {
			core_->notify_activity();
		}

		void wait_activity(std::uint64_t observed) const noexcept {
			core_->wait_activity(observed);
		}

		// @brief 尝试从队列按 FIFO 取一个待执行任务并执行；异常不触发 stop_pool。
		[[nodiscard]] bool try_run_one() noexcept {
			return core_->try_run_one();
		}

		// @brief 返回当前工作线程所属线程池；主线程、非 worker 线程或句柄已开始析构时返回 nullptr。
		[[nodiscard]] static thread_pool* current() noexcept {
			core* state = core::current_core_;
			return state == nullptr ? nullptr : state->owner_.load(std::memory_order_acquire);
		}

		// @brief 停止接收新任务并关闭工作线程。
		void shutdown(shutdown_policy policy = shutdown_policy::cancel_pending) noexcept {
			auto keep = core_;
			core_->shutdown(policy);
		}

		// @brief 等待所有已提交任务完成。
		void wait_for_idle() const noexcept {
			core_->wait_for_idle();
		}

		void wait_for_stop_requested() const noexcept {
			core_->wait_for_stop_requested();
		}

		void wait_for_cancelled(std::uint64_t count) const noexcept {
			core_->wait_for_cancelled(count);
		}

		void wait_until_workers_sleeping() const noexcept {
			core_->wait_until_workers_sleeping();
		}

		[[nodiscard]] bool stop_requested() const noexcept {
			return core_->stop_requested();
		}
		[[nodiscard]] exception_policy get_exception_policy() const noexcept {
			return core_->get_exception_policy();
		}
		// @brief 读取当前运行统计。
		[[nodiscard]] stats_snapshot snapshot() const noexcept {
			return core_->snapshot();
		}
	};

	static_assert(!std::copy_constructible<thread_pool>);
	static_assert(!std::is_move_constructible_v<thread_pool>);

}

export namespace Test {
namespace concurrency {

namespace detail {

struct alignas(16) pair16 {
	std::uint64_t lo;
	std::uint64_t hi;
	bool operator==(const pair16&) const = default;
};

std::atomic<long> g_push_hook_hits{ 0 };
std::atomic<long> g_writing_hook_hits{ 0 };
std::atomic<long> g_filled_hook_hits{ 0 };

void on_push_hook() {
	g_push_hook_hits.fetch_add(1, std::memory_order_relaxed);
}

void on_writing_hook() {
	g_writing_hook_hits.fetch_add(1, std::memory_order_relaxed);
}

void on_filled_hook() {
	g_filled_hook_hits.fetch_add(1, std::memory_order_relaxed);
}

void reset_hooks() {
	common::mpmc_set_push_hook(nullptr);
	common::mpmc_set_slot_hooks(nullptr, nullptr);
}

} // namespace detail
using namespace detail;

// @brief atomic16 装载、存储、强/弱 CAS 与编译期无锁属性。
void test_atomic16_basic() {
	common::atomic16<pair16> atom{};
	aver::verify(sizeof(pair16) == 16 && alignof(pair16) == 16, "pair16 尺寸与对齐");
	static_assert(sizeof(common::atomic16<pair16>) == 16, "atomic16 尺寸保持 16 字节");
	static_assert(alignof(common::atomic16<pair16>) == 16, "atomic16 保持 16 字节对齐");
	aver::verify(atom.load() == pair16{ 0, 0 }, "atomic16 默认零值");

	pair16 initial{ 0x0102030405060708ULL, 0x1112131415161718ULL };
	common::atomic16<pair16> preinitialized{ initial };
	aver::verify(preinitialized.load() == initial, "atomic16 值构造直接初始化");
	const common::atomic16<pair16> cold{ initial };
	aver::verify(cold.load() == initial, "atomic16 const load");

	pair16 desired{ 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL };
	atom.store(desired);
	aver::verify(atom.load() == desired, "atomic16 store/load 往返");

	pair16 expected = desired;
	pair16 next{ 1, 2 };
	aver::verify(atom.compare_exchange_strong(expected, next), "atomic16 CAS 成功");
	aver::verify(atom.load() == next, "atomic16 CAS 成功后值更新");

	expected = desired;
	aver::verify(!atom.compare_exchange_strong(expected, desired), "atomic16 CAS 失败");
	aver::verify(expected == next, "CAS 失败时 expected 被更新为当前值");

	expected = next;
	pair16 weak_next{ 3, 4 };
	aver::verify(atom.compare_exchange_weak(expected, weak_next), "atomic16 weak CAS 成功");
	aver::verify(atom.load() == weak_next, "atomic16 weak CAS 值更新");
}

// @brief 队列 16 字节 CAS 后端与统计接口。
void test_queue_backend_and_stats() {
	aver::verify(common::mpmc_stats::atomic_backend() != nullptr, "后端名称非空");
#if defined(MPMC_REQUIRE_LOCK_FREE)
	aver::verify(common::mpmc_queue<int>::is_lock_free(), "队列 16 字节 CAS 必须无锁");
#endif
	const long created_before = common::mpmc_stats::created_nodes();
	{
		common::mpmc_queue<int> q;
		q.push(1);
		q.push(2);
	}
	aver::verify(common::mpmc_stats::created_nodes() >= created_before + 2, "节点创建计数递增");
}

// @brief 单线程 FIFO / LIFO 双端语义、空队列行为与 size()。
void test_queue_fifo_lifo() {
	common::mpmc_queue<int> q;
	aver::verify(q.empty() && q.size() == 0, "新队列为空");
	aver::verify(q.pop() == nullptr, "空队列 pop 返回 nullptr");
	aver::verify(q.pop_tail() == nullptr, "空队列 pop_tail 返回 nullptr");

	q.push(1);
	q.push(2);
	q.push(3);
	aver::verify(q.size() == 3 && !q.empty(), "push 后 size 为 3");

	auto head = q.pop();
	aver::verify(head && *head == 1, "pop 从 head 端 FIFO 推出 1");
	auto tail = q.pop_tail();
	aver::verify(tail && *tail == 3, "pop_tail 从 tail 端 LIFO 窃取 3");
	auto middle = q.pop();
	aver::verify(middle && *middle == 2, "剩余元素 2 由 pop 推出");
	aver::verify(q.empty(), "推出全部元素后队列为空");
	aver::verify(q.pop() == nullptr, "再次 pop 返回 nullptr");
}

// @brief 移动语义与仅移动类型入队。
void test_queue_move_and_move_only() {
	common::mpmc_queue<std::string> q;
	std::string payload = "a long string payload that defeats small string optimization";
	q.push(std::move(payload));
	aver::verify(payload.empty(), "push 完美转发移动后源对象为空");
	auto out = q.pop();
	aver::verify(out && *out == "a long string payload that defeats small string optimization",
		"队列保存移动后的字符串");

	common::mpmc_queue<std::unique_ptr<int>> uq;
	uq.push(std::make_unique<int>(77));
	auto item = uq.pop();
	aver::verify(item && *item && **item == 77, "仅移动类型可正常入队出队");
}

// @brief 批量推出 pop_chunk 与 pop_all。
void test_queue_batch_helpers() {
	common::mpmc_queue<int> q;
	for (int i = 0; i < 10; ++i) {
		q.push(i);
	}
	std::vector<int> chunk;
	common::pop_chunk(q, chunk, 4);
	aver::verify(chunk.size() == 4, "pop_chunk 最多推出 chunk_size 个");
	aver::verify(chunk[0] == 0 && chunk[1] == 1 && chunk[2] == 2 && chunk[3] == 3, "pop_chunk 顺序正确");
	aver::verify(q.size() == 6, "pop_chunk 后剩余 6 个");

	std::vector<int> rest;
	common::pop_all(q, rest);
	aver::verify(rest.size() == 6, "pop_all 推出剩余全部");
	aver::verify(rest.front() == 4 && rest.back() == 9, "pop_all 顺序正确");
	aver::verify(q.empty(), "pop_all 后队列为空");
}

// @brief 测试缝 hook 在 push 路径被调用，并且可恢复为空。
void test_queue_hooks() {
	reset_hooks();
	g_push_hook_hits.store(0, std::memory_order_relaxed);
	g_writing_hook_hits.store(0, std::memory_order_relaxed);
	g_filled_hook_hits.store(0, std::memory_order_relaxed);

	common::mpmc_set_push_hook(&on_push_hook);
	common::mpmc_set_slot_hooks(&on_writing_hook, &on_filled_hook);
	{
		common::mpmc_queue<int> q;
		q.push(1);
		q.push(2);
		while (q.pop()) {
		}
	}
	reset_hooks();
	aver::verify(g_push_hook_hits.load() > 0, "push hook 被调用");
	aver::verify(g_writing_hook_hits.load() >= 2, "writing hook 每次 push 至少调用一次");
	aver::verify(g_filled_hook_hits.load() >= 2, "filled hook 每次 push 至少调用一次");
}

// @brief 多生产者/多消费者并发收发，校验计数与求和精确。
void test_queue_multithread_stress() {
	constexpr int producer_count = 4;
	constexpr int items_per_producer = 4000;
	constexpr int total = producer_count * items_per_producer;

	common::mpmc_queue<int> q;
	std::vector<std::thread> producers;
	producers.reserve(producer_count);
	for (int t = 0; t < producer_count; ++t) {
		producers.emplace_back([&q, t] {
			for (int i = 0; i < items_per_producer; ++i) {
				q.push(t * items_per_producer + i);
			}
			});
	}
	for (auto& th : producers) {
		th.join();
	}
	aver::verify(q.size() == static_cast<std::size_t>(total), "全员入队后 size 精确");

	std::atomic<long long> sum{ 0 };
	std::atomic<int> count{ 0 };
	std::vector<std::thread> consumers;
	consumers.reserve(producer_count);
	for (int t = 0; t < producer_count; ++t) {
		consumers.emplace_back([&q, &sum, &count] {
			long long local_sum = 0;
			int local_count = 0;
			while (auto item = q.pop()) {
				local_sum += *item;
				++local_count;
			}
			sum.fetch_add(local_sum, std::memory_order_relaxed);
			count.fetch_add(local_count, std::memory_order_relaxed);
			});
	}
	for (auto& th : consumers) {
		th.join();
	}
	long long expected = 0;
	for (int i = 0; i < total; ++i) {
		expected += i;
	}
	aver::verify(count.load() == total, "并发消费计数精确");
	aver::verify(sum.load() == expected, "并发消费求和精确");
	aver::verify(q.empty(), "消费结束后队列为空");
}

// @brief 边产边消：多线程同时 push/pop，校验无丢失无重复。
void test_queue_produce_consume_concurrent() {
	constexpr int producer_count = 3;
	constexpr int consumer_count = 3;
	constexpr int items_per_producer = 3000;
	constexpr int total = producer_count * items_per_producer;

	common::mpmc_queue<int> q;
	std::atomic<int> produced{ 0 };
	std::atomic<long long> sum{ 0 };
	std::atomic<int> consumed{ 0 };

	std::vector<std::thread> producers;
	for (int t = 0; t < producer_count; ++t) {
		producers.emplace_back([&q, &produced, t] {
			for (int i = 0; i < items_per_producer; ++i) {
				q.push(t * items_per_producer + i);
				produced.fetch_add(1, std::memory_order_relaxed);
			}
			});
	}
	std::vector<std::thread> consumers;
	for (int t = 0; t < consumer_count; ++t) {
		consumers.emplace_back([&q, &sum, &consumed, total] {
			long long local_sum = 0;
			for (;;) {
				if (consumed.load(std::memory_order_acquire) >= total) {
					break;
				}
				if (auto item = q.pop()) {
					local_sum += *item;
					consumed.fetch_add(1, std::memory_order_release);
				}
			}
			sum.fetch_add(local_sum, std::memory_order_relaxed);
			});
	}
	for (auto& th : producers) {
		th.join();
	}
	for (auto& th : consumers) {
		th.join();
	}
	aver::verify(produced.load() == total, "生产计数等于总量");
	aver::verify(consumed.load() == total, "消费计数等于总量");
	long long expected = 0;
	for (int i = 0; i < total; ++i) {
		expected += i;
	}
	aver::verify(sum.load() == expected, "边产边消求和精确");
	aver::verify(q.empty(), "边产边消结束后队列为空");
}

// @brief pop_tail 连续窃取呈 LIFO 顺序。
void test_queue_pop_tail_lifo_order() {
	common::mpmc_queue<int> q;
	for (int i = 0; i < 8; ++i) {
		q.push(i);
	}
	for (int expect = 7; expect >= 0; --expect) {
		auto item = q.pop_tail();
		aver::verify(item && *item == expect, "pop_tail 呈 LIFO 顺序");
	}
	aver::verify(q.empty() && q.pop_tail() == nullptr, "全部窃取后队列为空");
}

// @brief PMR 内存池：分配/回收复用、对齐回退、大块回退与释放。
void test_pool_resource_basic() {
	common::mpmc_pool_resource pool;
	constexpr std::size_t alignment = alignof(std::max_align_t);
	const std::size_t class_index = 3; // 64 字节档
	aver::verify(pool.queue_is_lock_free() == common::mpmc_queue<int>::is_lock_free(),
		"内存池空闲链与队列采用同一原子后端");

	void* warm = pool.allocate(64, alignment);
	aver::verify(warm != nullptr, "预热分配非空");
	pool.deallocate(warm, 64, alignment);

	const std::size_t free_before = pool.free_count(class_index);
	void* p = pool.allocate(64, alignment);
	aver::verify(p != nullptr, "池分配非空");
	aver::verify(reinterpret_cast<std::uintptr_t>(p) % alignment == 0, "分配地址满足对齐");
	aver::verify(pool.free_count(class_index) == free_before - 1, "分配消耗一个空闲块");
	pool.deallocate(p, 64, alignment);
	aver::verify(pool.free_count(class_index) == free_before, "回收后空闲块数恢复");

	void* over_aligned = pool.allocate(64, 64);
	aver::verify(over_aligned != nullptr && reinterpret_cast<std::uintptr_t>(over_aligned) % 64 == 0,
		"超对齐请求回退到 upstream");
	pool.deallocate(over_aligned, 64, 64);

	void* huge = pool.allocate(8192, 8);
	aver::verify(huge != nullptr, "超出最大档位的请求回退成功");
	pool.deallocate(huge, 8192, 8);

	void* zero = pool.allocate(0, 8);
	aver::verify(zero != nullptr, "零字节分配返回有效指针");
	pool.deallocate(zero, 0, 8);

	pool.release();
	aver::verify(pool.free_count(class_index) == 0, "release 清空空闲链");
}

// @brief 默认内存池资源是 unsynchronized_pool_resource 派生且非空。
void test_pool_default_resource() {
	std::pmr::memory_resource* resource = common::get_mpmc_default_resource();
	aver::verify(resource != nullptr, "默认池资源非空");
	aver::verify(dynamic_cast<std::pmr::unsynchronized_pool_resource*>(resource) != nullptr,
		"默认池资源派生自 unsynchronized_pool_resource");
	void* p = resource->allocate(48, 16);
	aver::verify(p != nullptr, "默认池资源可分配");
	resource->deallocate(p, 48, 16);
}

// @brief 线程池基础：线程数、submit 返回值与参数、空任务、快照统计。
void test_thread_pool_basic() {
	aver::verify(common::thread_pool::default_thread_count() >= 1, "默认线程数至少 1");
	common::thread_pool pool(2);
	aver::verify(pool.thread_count == 2, "线程池按参数创建 2 个工作线程");

	auto sum_future = pool.submit([](int a, int b) { return a + b; }, 20, 22);
	aver::verify(sum_future.get() == 42, "submit 支持参数并返回结果");

	std::atomic<bool> done{ false };
	auto void_future = pool.submit([&done] { done.store(true, std::memory_order_release); });
	void_future.wait();
	aver::verify(done.load(std::memory_order_acquire), "submit 支持 void 任务");
	pool.wait_for_idle();
	const auto stats = pool.snapshot();
	aver::verify(stats.submitted == 2 && stats.completed == 2, "快照 submitted/completed 精确");
	aver::verify(stats.thread_count == 2, "快照 thread_count 等于构造线程数");
	aver::verify(stats.dequeued + stats.stolen == 2, "任务通过 peek/pop 两条路径之一执行");
	aver::verify(pool.get_exception_policy() == common::thread_pool::exception_policy::stop_pool,
		"默认异常策略为 stop_pool");
	aver::verify(!pool.stop_requested(), "正常运行时未请求停止");
}

// @brief 线程数配置视图：读取、扩容、缩容、写拦截、变更回调与非法写入。
void test_thread_pool_thread_count_property() {
	common::thread_pool pool(2);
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
		futures.push_back(pool.submit([&active, &peak] {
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
	aver::verify(pool.submit([] { return 11; }).get() == 11, "缩容后仍可提交执行任务");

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
	common::thread_pool pool(4);
	constexpr int task_count = 200;
	std::atomic<long long> sum{ 0 };
	std::vector<std::future<void>> futures;
	futures.reserve(task_count);
	for (int i = 0; i < task_count; ++i) {
		futures.push_back(pool.submit([&sum, i] {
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
	common::thread_pool pool(2, common::thread_pool::exception_policy::continue_);
	auto bad = pool.submit([]() -> int { throw std::runtime_error("boom"); });
	bool caught = false;
	try {
		(void)bad.get();
	}
	catch (const std::runtime_error&) {
		caught = true;
	}
	aver::verify(caught, "任务异常经 future 传播");
	auto good = pool.submit([] { return 7; });
	aver::verify(good.get() == 7, "continue_ 策略下池子继续工作");
	pool.wait_for_idle();
	const auto stats = pool.snapshot();
	aver::verify(stats.exceptions == 1, "异常计数为 1");
	aver::verify(pool.get_exception_policy() == common::thread_pool::exception_policy::continue_,
		"异常策略为 continue_");
	aver::verify(!pool.stop_requested(), "continue_ 不触发停止");
}

// @brief 异常策略 stop_pool：异常触发停止请求。
void test_thread_pool_exception_stop() {
	common::thread_pool pool(1);
	auto bad = pool.submit([]() -> int { throw std::runtime_error("stop"); });
	bool caught = false;
	try {
		(void)bad.get();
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
	common::thread_pool pool(1);
	std::atomic<bool> started{ false };
	std::atomic<bool> release{ false };
	auto blocker = pool.submit([&started, &release] {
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
		pending.push_back(pool.submit([i] { return i; }));
	}
	std::atomic<bool> closer_started{ false };
	std::thread closer([&pool, &closer_started] {
		closer_started.store(true, std::memory_order_release);
		pool.shutdown(common::thread_pool::shutdown_policy::cancel_pending);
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
			(void)f.get();
		}
		catch (const std::future_error& error) {
			broken = error.code() == std::future_errc::broken_promise;
		}
		aver::verify(broken, "被取消任务的 future 报 broken_promise");
	}
	bool submit_after_shutdown_threw = false;
	try {
		(void)pool.submit([] {});
	}
	catch (const std::runtime_error&) {
		submit_after_shutdown_threw = true;
	}
	aver::verify(submit_after_shutdown_threw, "关闭后 submit 抛出 runtime_error");
	aver::verify(pool.snapshot().completed == 1, "关闭时已完成阻塞任务 1 个");
}

// @brief shutdown(drain_pending)：已入队任务全部执行完再退出。
void test_thread_pool_shutdown_drain_pending() {
	common::thread_pool pool(3);
	constexpr int task_count = 60;
	std::atomic<int> done{ 0 };
	std::vector<std::future<int>> futures;
	futures.reserve(task_count);
	for (int i = 0; i < task_count; ++i) {
		futures.push_back(pool.submit([&done, i] {
			std::this_thread::sleep_for(std::chrono::microseconds(100));
			done.fetch_add(1, std::memory_order_relaxed);
			return i;
			}));
	}
	pool.shutdown(common::thread_pool::shutdown_policy::drain_pending);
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
		common::thread_pool pool(2);
		std::vector<std::future<void>> futures;
		for (int i = 0; i < 64; ++i) {
			futures.push_back(pool.submit([] {}));
		}
		for (auto& f : futures) {
			f.wait();
		}
		pool.wait_for_idle();
	}
	if constexpr (!common::queue_detail::keep_nodes) {
		aver::verify(common::mpmc_stats::live_nodes() == live_before, "线程池析构后节点全部回收");
	}
	else {
		aver::verify(common::mpmc_stats::live_nodes() >= 0, "节点保留模式计数有效");
	}
}

// @brief concurrency 模块自测入口。
void run() {
	reset_hooks();
	test_atomic16_basic();
	test_queue_backend_and_stats();
	test_queue_fifo_lifo();
	test_queue_move_and_move_only();
	test_queue_batch_helpers();
	test_queue_hooks();
	test_queue_pop_tail_lifo_order();
	test_pool_resource_basic();
	test_pool_default_resource();
	test_queue_multithread_stress();
	test_queue_produce_consume_concurrent();
	test_thread_pool_basic();
	test_thread_pool_thread_count_property();
	test_thread_pool_parallel_tasks();
	test_thread_pool_exception_continue();
	test_thread_pool_exception_stop();
	test_thread_pool_shutdown_cancel_pending();
	test_thread_pool_shutdown_drain_pending();
	test_thread_pool_raii_node_reclaim();
}

} // namespace concurrency
} // namespace Test
