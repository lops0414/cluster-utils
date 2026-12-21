// @brief utils.primitives —— 底层并发原语：16 字节原子、双端无锁 MPMC 队列与 PMR 内存池。
export module utils.primitives;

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

namespace common {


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

	// @brief 16 字节原子的后端选择与平台原语。
	// 平台差异只在 #if 中收口，atomic16 本体用 if constexpr 分派。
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
			::_InterlockedCompareExchange128(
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
		// 非 MSVC 后端占位：if constexpr 不会实例化，仅保证名字可查。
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
		inline raw128 builtin_load_raw(raw128& v, [[maybe_unused]] int order) noexcept {
#if defined(__GNUC__) && !defined(__clang__)
			// GCC AArch64：__atomic_load_n(16B) 会落到 libatomic 的 __atomic_load_16，
			// 与 CAS 走的 helper/casp 通道不一致。这里用 CAS 读回同一值（同 MSVC / GCC x64）。
			auto* ptr = reinterpret_cast<volatile raw128*>(&v);
			return __sync_val_compare_and_swap(ptr, raw128{}, raw128{});
#else
			return __atomic_load_n(&v, order);
#endif
		}
		inline void builtin_store_raw(raw128& v, raw128 desired, [[maybe_unused]] int order) noexcept {
#if defined(__GNUC__) && !defined(__clang__)
			// GCC AArch64：__atomic_store_n(16B) 同样落到 libatomic；走 CAS 循环保持
			// load/store/CAS 三条操作共用同一条无锁 CAS 通道。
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
	export struct mpmc_stats {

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

		// @brief 队列节点是否在 pop 后保留（MPMC_KEEP_NODES 配置）。
		static constexpr bool keep_nodes = queue_detail::keep_nodes;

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


	// @brief atomic16 的类型约束：16 字节、16 字节对齐且 trivially copyable。
	export template <typename T>
	concept atomic16_compatible =
		sizeof(T) == 16 &&
		alignof(T) == 16 &&
		std::is_trivially_copyable_v<T>;

	// @brief 16 字节原子的跨平台统一封装。
	// 后端在编译期从 MSVC intrinsic / GCC __sync / AArch64 __atomic / std::atomic_ref 中选定，
	// 方法体只用 if constexpr 分派；底层经 raw128 与 T 用 std::bit_cast 互转。
	// 注意：CAS 读回式 load() 要求存储位于可写内存（不能是只读段）。
	export template <atomic16_compatible T>
	class atomic16 {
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
	// 内存序：发布/领取用 release/acquire，可能触发删除的引用计数递减用 acq_rel，
	// 纯自增用 relaxed，仅用于重试判定的 CAS 失败分支用 relaxed。
	export template <typename T>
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
					std::memory_order_acq_rel, std::memory_order_relaxed));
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
				std::memory_order_acquire, std::memory_order_relaxed));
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
				std::memory_order_acq_rel, std::memory_order_relaxed));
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
				std::memory_order_relaxed, std::memory_order_relaxed));
		}

		static void remove_external_counter_ref(node* n) noexcept {
			node_counter old_counter = n->count.load(std::memory_order_relaxed);
			node_counter new_counter;
			do {
				new_counter = old_counter;
				--new_counter.external_counters;
			} while (!n->count.compare_exchange_strong(
				old_counter, new_counter,
				std::memory_order_acq_rel, std::memory_order_relaxed));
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
						std::memory_order_acq_rel, std::memory_order_relaxed)) {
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
				counted_node_ptr v = slot_->load(std::memory_order_relaxed);
				return v.ptr != pinned_ || v.tag != pinned_tag_;
			}

			void rebind() noexcept {
				abandon();
				value_ = slot_->load(std::memory_order_relaxed);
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
							std::memory_order_release, std::memory_order_relaxed)) {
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
					counted_node_ptr v = slot.load(std::memory_order_relaxed);
					if (v.ptr == nullptr) {
						slot_ = nullptr;
						return;
					}
					counted_node_ptr desired = v;
					++desired.external_count;
					if (slot.compare_exchange_weak(
						v, desired,
						std::memory_order_acquire, std::memory_order_relaxed)) {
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
							std::memory_order_release, std::memory_order_relaxed)) {
							break;
						}
					}
				}
				slot_ = nullptr;
				target_ = nullptr;
			}

			static void clear(counted_node_ptr_atomic& slot, node* expected_ptr) noexcept {
				for (;;) {
					counted_node_ptr v = slot.load(std::memory_order_relaxed);
					if (v.ptr != expected_ptr) return;
					counted_node_ptr pinned = v;
					++pinned.external_count;
					if (!slot.compare_exchange_weak(
						v, pinned,
						std::memory_order_acquire, std::memory_order_relaxed)) {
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
							std::memory_order_acq_rel, std::memory_order_relaxed)) {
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
					std::memory_order_acq_rel, std::memory_order_acquire)) {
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
					std::memory_order_acq_rel, std::memory_order_relaxed)) {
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
						std::memory_order_acq_rel, std::memory_order_relaxed)) {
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
						std::memory_order_acq_rel, std::memory_order_relaxed)) {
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
						std::memory_order_acq_rel, std::memory_order_relaxed)) {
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
				std::memory_order_acq_rel, std::memory_order_relaxed)) {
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
				std::memory_order_acq_rel, std::memory_order_relaxed)) {
				t->state.store(slot_state::empty, std::memory_order_release);
				return nullptr;
			}

			add_external_counter_ref(p);

			counted_node_ptr old_tail{};
			if (!tail_pin.cas_replace(tail, p, old_tail)) {

				remove_external_counter_ref(p);
				slot_state exp_p = slot_state::taken_tail;
				p->state.compare_exchange_strong(exp_p, slot_state::filled,
					std::memory_order_acq_rel, std::memory_order_relaxed);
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
	export class mpmc_pool_resource final : public std::pmr::unsynchronized_pool_resource {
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

}

namespace Test {
namespace primitives {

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
	static_assert(common::atomic16_compatible<pair16>, "pair16 满足 atomic16 约束");
	static_assert(!common::atomic16_compatible<int>, "int 不满足 atomic16 约束");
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

// @brief 边产边消：push 与 pop/pop_tail 混跑，校验不丢不重。
void test_queue_produce_consume_pop_tail() {
	constexpr int producer_count = 3;
	constexpr int producer_items = 2000;
	constexpr int total = producer_count * producer_items;

	common::mpmc_queue<int> q;
	std::vector<std::atomic<int>> seen(static_cast<std::size_t>(total));
	for (auto& s : seen) {
		s.store(0, std::memory_order_relaxed);
	}

	std::atomic<int> consumed{ 0 };
	auto record = [&seen, &consumed](int value) {
		seen[static_cast<std::size_t>(value)].fetch_add(1, std::memory_order_relaxed);
		consumed.fetch_add(1, std::memory_order_release);
	};

	std::vector<std::thread> threads;
	for (int t = 0; t < producer_count; ++t) {
		threads.emplace_back([&q, t] {
			for (int i = 0; i < producer_items; ++i) {
				q.push(t * producer_items + i);
			}
		});
	}
	for (int c = 0; c < 2; ++c) {
		threads.emplace_back([&q, &consumed, &record] {
			for (;;) {
				if (auto item = q.pop()) {
					record(*item);
				}
				else {
					std::this_thread::yield();
				}
				if (consumed.load(std::memory_order_acquire) == total) break;
			}
		});
	}
	for (int c = 0; c < 2; ++c) {
		threads.emplace_back([&q, &consumed, &record] {
			for (;;) {
				auto item = q.pop_tail();
				if (!item) item = q.pop();
				if (item) {
					record(*item);
				}
				else {
					std::this_thread::yield();
				}
				if (consumed.load(std::memory_order_acquire) == total) break;
			}
		});
	}
	for (auto& th : threads) {
		th.join();
	}

	aver::verify(consumed.load(std::memory_order_acquire) == total, "混跑消费计数等于总量");
	int missing = 0, duplicated = 0;
	for (auto& s : seen) {
		const int count = s.load(std::memory_order_relaxed);
		if (count == 0) ++missing;
		else if (count != 1) ++duplicated;
	}
	aver::verify(missing == 0 && duplicated == 0, "混跑无丢失、无重复");
	aver::verify(q.empty(), "混跑结束后队列为空");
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

// @brief primitives 模块自测入口。
export void run() {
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
	test_queue_produce_consume_pop_tail();
}

} // namespace primitives
} // namespace Test
