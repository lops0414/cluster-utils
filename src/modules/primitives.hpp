// @brief utils.primitives —— 底层并发原语：atomic16、双端无锁 mpmc_queue、PMR 内存池与 DCAS 分片引用槽。
module;

#if defined(_MSC_VER)
#include <intrin.h>
#endif

export module utils.primitives;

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
		inline raw128 msvc_load_raw(raw128&) noexcept { return raw128{}; }
		inline bool msvc_cas_raw(raw128&, raw128&, raw128) noexcept { return false; }
#endif

#if defined(__GNUC__) && !defined(__clang__) && !defined(_MSC_VER) \
	&& defined(__SIZEOF_INT128__) && (defined(__x86_64__) || defined(__i386__))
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
		inline raw128 builtin_load_raw(raw128& v, [[maybe_unused]] int order) noexcept {
#if defined(__GNUC__) && !defined(__clang__)
			auto* ptr = reinterpret_cast<volatile raw128*>(&v);
			return __sync_val_compare_and_swap(ptr, raw128{}, raw128{});
#else
			return __atomic_load_n(&v, order);
#endif
		}
		inline void builtin_store_raw(raw128& v, raw128 desired, [[maybe_unused]] int order) noexcept {
#if defined(__GNUC__) && !defined(__clang__)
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

	// @brief 16 字节原子的跨平台统一封装（编译期分派，零锁）。
	export template <atomic16_compatible T>
	class atomic16 {
		using kind = atomic16_detail::backend_kind;
		using raw = atomic16_detail::raw128;

		static constexpr raw to_raw(T v) noexcept { return std::bit_cast<raw>(v); }
		static constexpr T from_raw(raw v) noexcept { return std::bit_cast<T>(v); }

		// mutable：const 成员 load() 也能把 &value_ 交给 CAS/__atomic，无需 const_cast。
		alignas(16) mutable raw value_{};

	public:
		static constexpr kind backend = atomic16_detail::active_backend;
		static constexpr bool is_always_lock_free =
			backend != kind::std_atomic_ref || std::atomic_ref<raw>::is_always_lock_free;

		constexpr atomic16() noexcept = default;
		constexpr atomic16(T desired) noexcept : value_(to_raw(desired)) {}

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
			return from_raw(snapshot);
		}

		void store(T desired, std::memory_order order = std::memory_order_seq_cst) noexcept {
			if constexpr (backend == kind::aarch64_atomic) {
				atomic16_detail::builtin_store_raw(value_, to_raw(desired), static_cast<int>(order));
			} else if constexpr (backend == kind::std_atomic_ref) {
				std::atomic_ref<raw>(value_).store(to_raw(desired), order);
			} else {
				T expected = load(std::memory_order_relaxed);
				while (!compare_exchange_weak(expected, desired, order, std::memory_order_relaxed)) {}
			}
		}

		bool compare_exchange_strong(T& expected, T desired,
			std::memory_order success = std::memory_order_seq_cst,
			std::memory_order failure = std::memory_order_seq_cst) noexcept {
			raw er = to_raw(expected);
			const raw dr = to_raw(desired);
			bool ok = false;
			if constexpr (backend == kind::msvc_intrinsic) {
				ok = atomic16_detail::msvc_cas_raw(value_, er, dr);
			} else if constexpr (backend == kind::gnu_sync) {
				ok = atomic16_detail::sync_cas_raw(value_, er, dr);
			} else if constexpr (backend == kind::aarch64_atomic) {
				ok = atomic16_detail::builtin_cas_raw(
					value_, er, dr, false, static_cast<int>(success), static_cast<int>(failure));
			} else {
				ok = std::atomic_ref<raw>(value_).compare_exchange_strong(er, dr, success, failure);
			}
			if (!ok) expected = from_raw(er);
			return ok;
		}

		bool compare_exchange_weak(T& expected, T desired,
			std::memory_order success = std::memory_order_seq_cst,
			std::memory_order failure = std::memory_order_seq_cst) noexcept {
			if constexpr (backend == kind::aarch64_atomic) {
				raw er = to_raw(expected);
				const raw dr = to_raw(desired);
				const bool ok = atomic16_detail::builtin_cas_raw(
					value_, er, dr, true, static_cast<int>(success), static_cast<int>(failure));
				if (!ok) expected = from_raw(er);
				return ok;
			} else if constexpr (backend == kind::std_atomic_ref) {
				raw er = to_raw(expected);
				const raw dr = to_raw(desired);
				const bool ok = std::atomic_ref<raw>(value_).compare_exchange_weak(er, dr, success, failure);
				if (!ok) expected = from_raw(er);
				return ok;
			} else {
				return compare_exchange_strong(expected, desired, success, failure);
			}
		}
	};

	// @brief 双端无锁 MPMC 队列：内联元素存储、单指令双引用计数、缓存行隔离、就地回收。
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

		// 单指令双引用计数打包：高 16 位存外部计数器数，低 48 位存带偏置的内部引用计数。
		static constexpr std::int64_t kExtUnit = std::int64_t(1) << 48;
		static constexpr std::int64_t kBias = std::int64_t(1) << 47;

		// @brief 槽位六态状态机。
		enum class slot_state : std::uint8_t {
			empty,
			writing,
			filled,
			taken_head,
			taken_tail,
			retiring,
		};

		class node_pin;
		class slot_lease;

		// @brief 队列节点：内联元素存储、前后槽位、偏置计数与状态。
		struct node {
			std::atomic<std::int64_t> count{ 2 * kExtUnit + kBias };
			counted_node_ptr_atomic next;
			counted_node_ptr_atomic prev;
			std::atomic<slot_state> state{ slot_state::empty };
			bool has_value{ false };
			alignas(T) std::byte storage[sizeof(T)];

			node() noexcept {
				queue_detail::g_live_nodes.fetch_add(1, std::memory_order_relaxed);
				queue_detail::g_created_nodes.fetch_add(1, std::memory_order_relaxed);
			}
			node(const node&) = delete;
			node& operator=(const node&) = delete;
			~node() {
				if (has_value) {
					std::destroy_at(data_ptr());
					has_value = false;
				}
				queue_detail::g_live_nodes.fetch_sub(1, std::memory_order_relaxed);
			}

			[[nodiscard]] T* data_ptr() noexcept {
				return std::launder(reinterpret_cast<T*>(storage));
			}

			template <typename U>
			void construct_value(U&& value) {
				std::construct_at(data_ptr(), std::forward<U>(value));
				has_value = true;
			}

			[[nodiscard]] std::optional<T> extract_value() noexcept(std::is_nothrow_move_constructible_v<T>) {
				T* p = data_ptr();
				std::optional<T> out(std::move(*p));
				std::destroy_at(p);
				has_value = false;
				return out;
			}

			void release_ref() noexcept {
				if (count.fetch_sub(1, std::memory_order_acq_rel) - 1 == kBias) {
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

		static void free_external_counter(counted_node_ptr& old_node_ptr, int pin_delta) noexcept {
			node* const ptr = old_node_ptr.ptr;
			const std::int64_t delta =
				static_cast<std::int64_t>(old_node_ptr.external_count - pin_delta) - kExtUnit;
			if (ptr->count.fetch_add(delta, std::memory_order_acq_rel) + delta == kBias) {
				if constexpr (!queue_detail::keep_nodes) delete ptr;
			}
		}

		static void add_external_counter_ref(node* n) noexcept {
			n->count.fetch_add(kExtUnit, std::memory_order_relaxed);
		}

		static void remove_external_counter_ref(node* n) noexcept {
			if (n->count.fetch_sub(kExtUnit, std::memory_order_acq_rel) - kExtUnit == kBias) {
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
			~node_pin() { abandon(); }

			[[nodiscard]] node* get() const noexcept { return pinned_; }
			node* operator->() const noexcept { return pinned_; }

			bool cas_replace(counted_node_ptr_atomic& slot, node* new_ptr,
				counted_node_ptr& out_old) noexcept {
				counted_node_ptr expected = value_;
				const counted_node_ptr desired = make_slot(new_ptr, 1, pinned_tag_ + 1);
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
				const counted_node_ptr v = slot_->load(std::memory_order_relaxed);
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
					counted_node_ptr v = slot_->load(std::memory_order_relaxed);
					for (;;) {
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
				counted_node_ptr v = slot.load(std::memory_order_relaxed);
				for (;;) {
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
				if (node* const t = std::exchange(target_, nullptr)) {
					counted_node_ptr v = slot_->load(std::memory_order_relaxed);
					for (;;) {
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
			}

			// 单 DCAS 清空调用方仍保活的槽位指针并结算外部计数。
			static void clear_owned(counted_node_ptr_atomic& slot, node* expected_ptr) noexcept {
				counted_node_ptr cur = slot.load(std::memory_order_relaxed);
				for (;;) {
					if (cur.ptr != expected_ptr) return;
					const counted_node_ptr nullv = make_slot(nullptr, 0, cur.tag + 1);
					if (slot.compare_exchange_weak(
						cur, nullv,
						std::memory_order_acq_rel, std::memory_order_relaxed)) {
						free_external_counter(cur, 1);
						return;
					}
				}
			}
		private:
			counted_node_ptr_atomic* slot_{ nullptr };
			node* target_{ nullptr };
			std::uint32_t tag_{ 0 };
		};

		static void spin_backoff(unsigned& spins) noexcept {
			if ((spins++ & 0x3FFu) != 0) queue_detail::cpu_relax();
			else std::this_thread::yield();
		}

		alignas(64) counted_node_ptr_atomic head;
		alignas(64) counted_node_ptr_atomic tail;
		alignas(64) std::atomic<std::int64_t> m_size{ 0 };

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
			while (pop()) {}
			if constexpr (!queue_detail::keep_nodes) {
				delete head.load(std::memory_order_relaxed).ptr;
			}
		}

		// @brief 从 tail 端压入一个元素（零额外元素堆分配）。
		template <typename U>
			requires std::constructible_from<T, U&&>
		void push(U&& value) {
			std::unique_ptr<node> spare = std::make_unique<node>();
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
					try {
						ptr->construct_value(std::forward<U>(value));
					}
					catch (...) {
						ptr->state.store(slot_state::empty, std::memory_order_release);
						throw;
					}
					node* const next_node = spare.release();
					add_external_counter_ref(ptr);
					next_node->prev.store(make_slot(ptr, 1, 1), std::memory_order_release);
					const std::uint32_t next_tag = ptr->next.load(std::memory_order_relaxed).tag;
					ptr->next.store(make_slot(next_node, 1, next_tag + 1), std::memory_order_release);

					counted_node_ptr old_tail{};
					while (!tail_pin.cas_replace(tail, next_node, old_tail)) {
						tail_pin.rebind();
					}
					free_external_counter(old_tail, 2);
					m_size.fetch_add(1, std::memory_order_relaxed);
					ptr->state.store(slot_state::filled, std::memory_order_release);
					if (auto hook = queue_detail::g_filled_hook.load(std::memory_order_relaxed)) {
						hook();
					}
					return;
				}
				if (tail_pin.stale()) {
					tail_pin.rebind();
					continue;
				}
				spin_backoff(spins);
			}
		}

		// @brief 从 head 端推出元素（FIFO）；队列真空时返回 std::nullopt。
		[[nodiscard]] std::optional<T> pop() {
			unsigned spins = 0;
			for (;;) {
				node_pin pin(head);
				node* const ptr = pin.get();
				// acquire 保证当 at_tail == false 时，prev/next 与写入状态可见。
				const bool at_tail = (ptr == tail.load(std::memory_order_acquire).ptr);
				const slot_state st = ptr->state.load(std::memory_order_acquire);

				if (st == slot_state::filled && !at_tail) {
					slot_state expected = slot_state::filled;
					if (!ptr->state.compare_exchange_strong(
						expected, slot_state::taken_head,
						std::memory_order_acq_rel, std::memory_order_relaxed)) {
						continue;
					}
					const counted_node_ptr next = ptr->next.load(std::memory_order_acquire);
					std::optional<T> res = ptr->extract_value();
					if (next.ptr == nullptr) {
						ptr->state.store(slot_state::empty, std::memory_order_release);
						m_size.fetch_sub(1, std::memory_order_relaxed);
						return res;
					}
					slot_lease::clear_owned(next.ptr->prev, ptr);
					counted_node_ptr old_head{};
					if (pin.cas_replace(head, next.ptr, old_head)) {
						free_external_counter(old_head, 2);
					}
					m_size.fetch_sub(1, std::memory_order_relaxed);
					return res;
				}
				if (at_tail && st == slot_state::empty) {
					return std::nullopt;
				}
				spin_backoff(spins);
			}
		}

		// @brief 从 tail 端窃取最新元素（LIFO）；在途写入或空时返回 std::nullopt。
		[[nodiscard]] std::optional<T> pop_tail() {
			node_pin tail_pin(tail);
			node* const t = tail_pin.get();
			slot_state expected_t = slot_state::empty;
			if (!t->state.compare_exchange_strong(
				expected_t, slot_state::retiring,
				std::memory_order_acq_rel, std::memory_order_relaxed)) {
				return std::nullopt;
			}

			slot_lease prev_lease(t->prev);
			node* const p = prev_lease.get();
			if (p == nullptr) {
				t->state.store(slot_state::empty, std::memory_order_release);
				return std::nullopt;
			}
			slot_state expected_p = slot_state::filled;
			if (!p->state.compare_exchange_strong(
				expected_p, slot_state::taken_tail,
				std::memory_order_acq_rel, std::memory_order_relaxed)) {
				t->state.store(slot_state::empty, std::memory_order_release);
				return std::nullopt;
			}

			add_external_counter_ref(p);

			counted_node_ptr old_tail{};
			if (!tail_pin.cas_replace(tail, p, old_tail)) {
				remove_external_counter_ref(p);
				slot_state exp_p = slot_state::taken_tail;
				p->state.compare_exchange_strong(exp_p, slot_state::filled,
					std::memory_order_acq_rel, std::memory_order_relaxed);
				t->state.store(slot_state::empty, std::memory_order_release);
				return std::nullopt;
			}

			slot_lease::clear_owned(p->next, t);
			prev_lease.release();
			slot_lease::clear_owned(t->prev, p);
			free_external_counter(old_tail, 2);

			std::optional<T> res = p->extract_value();
			p->state.store(slot_state::empty, std::memory_order_release);
			m_size.fetch_sub(1, std::memory_order_relaxed);
			return res;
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
	export template <typename T>
	void pop_chunk(mpmc_queue<T>& queue, std::vector<T>& chunk,
		std::size_t chunk_size = 256) {
		for (std::size_t count = 0; count < chunk_size; ++count) {
			auto item = queue.pop();
			if (!item) break;
			chunk.push_back(std::move(*item));
		}
	}

	// @brief 排空队列到 batch。
	export template <typename T>
	void pop_all(mpmc_queue<T>& queue, std::vector<T>& batch) {
		while (auto item = queue.pop()) batch.push_back(std::move(*item));
	}

#if defined(MPMC_REQUIRE_LOCK_FREE)
	static_assert(mpmc_queue<int>::is_lock_free(),
		"16 字节 CAS 退化成了带锁实现：MSVC 需要 x64，GCC 需要 -mcx16，"
		"Clang 需要 -mcx16 或 -march=x86-64-v2 及以上");
#endif

	// @brief 基于无锁 Vyukov 环形快路径 + mpmc_queue 溢出的 PMR 内存池（28 档，O(1) 映射）。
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
			: std::pmr::unsynchronized_pool_resource(std::pmr::pool_options{}, upstream)
			, upstream_(upstream ? upstream : std::pmr::get_default_resource()) {}

		~mpmc_pool_resource() override { release(); }

		mpmc_pool_resource(const mpmc_pool_resource&) = delete;
		mpmc_pool_resource& operator=(const mpmc_pool_resource&) = delete;

		void release() {
			for (std::size_t i = 0; i < num_classes; ++i) {
				if (bucket* b = buckets_[i].exchange(nullptr, std::memory_order_acq_rel)) {
					delete b;
				}
			}
			while (auto c = chunks_.pop()) {
				upstream_->deallocate(c->ptr, c->bytes, max_supported_alignment);
			}
		}

		[[nodiscard]] std::size_t free_count(std::size_t i) const noexcept {
			if (i >= num_classes) return 0;
			const bucket* b = buckets_[i].load(std::memory_order_acquire);
			return b ? (b->ring.approx_size() + b->overflow.size()) : 0;
		}
		[[nodiscard]] bool queue_is_lock_free() const noexcept {
			return mpmc_queue<allocated_chunk>::is_lock_free();
		}

		// @brief 非虚快路径分配：避开 PMR 虚调用开销。
		[[nodiscard]] void* allocate_fast(std::size_t bytes, std::size_t alignment) {
			if (bytes == 0) bytes = 1;
			std::size_t idx = 0;
			if (alignment > max_supported_alignment || !find_class(bytes, idx)) {
				return upstream_->allocate(bytes, alignment);
			}
			bucket& b = get_bucket(idx);
			if (void* p = b.pop()) return p;
			refill(idx, b);
			if (void* p = b.pop()) return p;
			return upstream_->allocate(bytes, alignment);
		}

		// @brief 非虚快路径释放：避开 PMR 虚调用开销。
		void deallocate_fast(void* p, std::size_t bytes, std::size_t alignment) {
			if (p == nullptr) return;
			if (bytes == 0) bytes = 1;
			std::size_t idx = 0;
			if (alignment > max_supported_alignment || !find_class(bytes, idx)) {
				upstream_->deallocate(p, bytes, alignment);
				return;
			}
			get_bucket(idx).push(p);
		}

	private:
		static constexpr std::size_t ring_capacity = 1024;
		static constexpr std::size_t ring_mask = ring_capacity - 1;

		struct ptr_ring {
			struct cell {
				std::atomic<std::size_t> seq;
				void* ptr;
			};
			cell cells[ring_capacity];
			alignas(64) std::atomic<std::size_t> head{ 0 };
			alignas(64) std::atomic<std::size_t> tail{ 0 };

			ptr_ring() noexcept {
				for (std::size_t i = 0; i < ring_capacity; ++i) {
					cells[i].seq.store(i, std::memory_order_relaxed);
					cells[i].ptr = nullptr;
				}
			}

			bool try_push(void* p) noexcept {
				std::size_t pos = head.load(std::memory_order_relaxed);
				for (;;) {
					cell& c = cells[pos & ring_mask];
					const std::size_t seq = c.seq.load(std::memory_order_acquire);
					const auto diff = static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos);
					if (diff == 0) {
						if (head.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
							c.ptr = p;
							c.seq.store(pos + 1, std::memory_order_release);
							return true;
						}
					} else if (diff < 0) {
						return false;
					} else {
						pos = head.load(std::memory_order_relaxed);
					}
				}
			}

			void* try_pop() noexcept {
				std::size_t pos = tail.load(std::memory_order_relaxed);
				for (;;) {
					cell& c = cells[pos & ring_mask];
					const std::size_t seq = c.seq.load(std::memory_order_acquire);
					const auto diff = static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos + 1);
					if (diff == 0) {
						if (tail.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
							void* p = c.ptr;
							c.seq.store(pos + ring_capacity, std::memory_order_release);
							return p;
						}
					} else if (diff < 0) {
						return nullptr;
					} else {
						pos = tail.load(std::memory_order_relaxed);
					}
				}
			}

			[[nodiscard]] std::size_t approx_size() const noexcept {
				const std::size_t h = head.load(std::memory_order_acquire);
				const std::size_t t = tail.load(std::memory_order_acquire);
				return h > t ? h - t : 0;
			}
		};

		struct bucket {
			ptr_ring ring;
			mpmc_queue<void*> overflow;

			void push(void* p) {
				if (!ring.try_push(p)) {
					overflow.push(p);
				}
			}

			void* pop() noexcept {
				if (void* p = ring.try_pop()) {
					return p;
				}
				if (auto p = overflow.pop()) {
					return *p;
				}
				return nullptr;
			}
		};

		struct allocated_chunk {
			void* ptr;
			std::size_t bytes;
		};

		bucket& get_bucket(std::size_t idx) {
			bucket* b = buckets_[idx].load(std::memory_order_acquire);
			if (b != nullptr) return *b;
			auto* fresh = new bucket();
			bucket* expected = nullptr;
			if (buckets_[idx].compare_exchange_strong(
				expected, fresh, std::memory_order_acq_rel, std::memory_order_acquire)) {
				return *fresh;
			}
			delete fresh;
			return *expected;
		}

		// O(1) size-class 索引映射。
		static bool find_class(std::size_t bytes, std::size_t& idx) noexcept {
			if (bytes == 0) {
				idx = 0;
				return true;
			}
			if (bytes <= 128) {
				idx = (bytes - 1) >> 4;
				return true;
			}
			if (bytes <= 4096) {
				const std::size_t b = bytes - 1;
				const int msb = static_cast<int>(std::bit_width(b)) - 1;
				idx = static_cast<std::size_t>((msb - 5) * 4) + ((b >> (msb - 2)) & 3u);
				return true;
			}
			return false;
		}

		void refill(std::size_t idx, bucket& b) {
			const std::size_t block_size = size_classes[idx];
			const std::size_t chunk_bytes = block_size * chunks_per_refill;
			void* chunk = upstream_->allocate(chunk_bytes, max_supported_alignment);
			chunks_.push(allocated_chunk{ chunk, chunk_bytes });
			char* cursor = static_cast<char*>(chunk);
			for (std::size_t i = 0; i < chunks_per_refill; ++i) {
				b.push(cursor + i * block_size);
			}
		}

		void* do_allocate(std::size_t bytes, std::size_t alignment) override {
			return allocate_fast(bytes, alignment);
		}

		void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
			deallocate_fast(p, bytes, alignment);
		}

		std::atomic<bucket*> buckets_[num_classes]{};
		mpmc_queue<allocated_chunk> chunks_;
		std::pmr::memory_resource* upstream_;
	};

	// @brief 获取进程级默认 mpmc 内存池实例（支持非虚快路径）。
	export inline mpmc_pool_resource& default_mpmc_pool_resource() {
		static mpmc_pool_resource res;
		return res;
	}

	// @brief 获取进程级默认 mpmc 内存池资源。
	inline std::pmr::memory_resource* get_mpmc_default_resource() {
		return &default_mpmc_pool_resource();
	}

	// @brief 16 字节 DCAS 分片引用槽通用常量。
	inline constexpr std::int64_t kSplitRefClosed = std::int64_t(1) << 56;
	inline constexpr std::uint64_t kSplitRefMaxExternal = std::uint64_t(1) << 48;

	// @brief 通用 16 字节 DCAS 分片引用槽：支持自定义节点与析构器，归零即就地销毁。
	// Node 须包含 `std::atomic<std::int64_t> state{ 0 };`。
	export template <typename Node, typename Deleter = std::default_delete<Node>>
	class split_ptr_slot {
	public:
		struct alignas(16) ref_word {
			Node* ptr = nullptr;
			std::uint64_t external = 0;
		};
		static_assert(sizeof(ref_word) == 16 && alignof(ref_word) == 16);

		split_ptr_slot() noexcept = default;
		split_ptr_slot(const split_ptr_slot&) = delete;
		split_ptr_slot& operator=(const split_ptr_slot&) = delete;
		~split_ptr_slot() noexcept { reset(); }

		[[nodiscard]] Node* raw() const noexcept {
			return slot_.load(std::memory_order_acquire).ptr;
		}

		// 单 DCAS 认领引用；仅在外部计数达 2^48 时退回转移至节点 state 防溢出。
		[[nodiscard]] Node* acquire() const noexcept {
			ref_word cur = slot_.load(std::memory_order_acquire);
			for (;;) {
				if (cur.ptr == nullptr) return nullptr;
				ref_word next{ cur.ptr, cur.external + 1 };
				if (slot_.compare_exchange_weak(
					cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
					if (next.external >= kSplitRefMaxExternal) [[unlikely]] {
						Node* const node = next.ptr;
						node->state.fetch_add(1, std::memory_order_acq_rel);
						ref_word snap = slot_.load(std::memory_order_acquire);
						for (;;) {
							if (snap.ptr == node && snap.external > 0) {
								if (slot_.compare_exchange_weak(
									snap, ref_word{ node, snap.external - 1 },
									std::memory_order_acq_rel, std::memory_order_relaxed)) {
									break;
								}
								continue;
							}
							release(node);
							break;
						}
						return node;
					}
					return next.ptr;
				}
			}
		}

		// 单原子递减释放；最后一个引用归零时立即就地删除节点。
		static void release(Node* node) noexcept {
			if (node == nullptr) return;
			const std::int64_t after = node->state.fetch_sub(1, std::memory_order_acq_rel) - 1;
			if (after == kSplitRefClosed) {
				Deleter{}(node);
			}
		}

		// 单次 DCAS 交换槽位指针并清空外部计数，返回旧字供调用方合并结算。
		[[nodiscard]] ref_word exchange_raw(Node* next) noexcept {
			ref_word expected = slot_.load(std::memory_order_acquire);
			const ref_word desired{ next, 0 };
			while (!slot_.compare_exchange_weak(
				expected, desired, std::memory_order_acq_rel, std::memory_order_relaxed)) {}
			return expected;
		}

		// 结算被换下的旧槽位字；无外部与内部引用时走零 RMW 直接回收快路径。
		static void retire_word(ref_word old) noexcept {
			if (old.ptr == nullptr) return;
			if (old.external == 0 && old.ptr->state.load(std::memory_order_acquire) == 0) {
				Deleter{}(old.ptr);
				return;
			}
			const std::int64_t delta = static_cast<std::int64_t>(old.external) + kSplitRefClosed;
			const std::int64_t after = old.ptr->state.fetch_add(delta, std::memory_order_acq_rel) + delta;
			if (after == kSplitRefClosed) {
				Deleter{}(old.ptr);
			}
		}

		void publish(Node* next) noexcept {
			retire_word(exchange_raw(next));
		}

		void reset() noexcept { publish(nullptr); }

	private:
		mutable atomic16<ref_word> slot_{};
	};

	// @brief split_ref_slot 节点：值与内部引用计数同块分配。
	export template <typename T>
	struct split_ref_node {
		T value;
		std::atomic<std::int64_t> state{ 0 };

		template <typename... Args>
		explicit split_ref_node(std::int64_t initial_state, Args&&... args)
			: value(std::forward<Args>(args)...), state(initial_state) {}
	};

	// @brief 节点池化回收器：立即析构并归还至进程级无锁内存池。
	export template <typename T>
	struct split_ref_node_deleter {
		void operator()(split_ref_node<T>* node) const noexcept {
			if (node == nullptr) return;
			node->~split_ref_node<T>();
			default_mpmc_pool_resource().deallocate_fast(
				node, sizeof(split_ref_node<T>), alignof(split_ref_node<T>));
		}
	};

	// @brief 不可变快照零拷贝租约：析构立即递减计数并在归零时就地销毁。
	export template <typename T>
	class split_ref_lease {
		using node_t = split_ref_node<T>;
		using slot_impl_t = split_ptr_slot<node_t, split_ref_node_deleter<T>>;
		node_t* node_{ nullptr };

		template <typename>
		friend class split_ref_slot;

		explicit split_ref_lease(node_t* n) noexcept : node_(n) {}

	public:
		split_ref_lease() noexcept = default;
		split_ref_lease(const split_ref_lease&) = delete;
		split_ref_lease& operator=(const split_ref_lease&) = delete;

		split_ref_lease(split_ref_lease&& other) noexcept
			: node_(std::exchange(other.node_, nullptr)) {}

		split_ref_lease& operator=(split_ref_lease&& other) noexcept {
			if (this != &other) {
				reset();
				node_ = std::exchange(other.node_, nullptr);
			}
			return *this;
		}

		~split_ref_lease() noexcept { reset(); }

		void reset() noexcept {
			if (node_t* n = std::exchange(node_, nullptr)) {
				slot_impl_t::release(n);
			}
		}

		// @brief 克隆一份共享租约（仅单次 relaxed 自增，零 DCAS）。
		[[nodiscard]] split_ref_lease clone() const noexcept {
			if (node_ == nullptr) return {};
			node_->state.fetch_add(1, std::memory_order_relaxed);
			return split_ref_lease(node_);
		}

		[[nodiscard]] bool valid() const noexcept { return node_ != nullptr; }
		[[nodiscard]] bool Valid() const noexcept { return node_ != nullptr; }
		explicit operator bool() const noexcept { return node_ != nullptr; }
		[[nodiscard]] const T& value() const noexcept { return node_->value; }
		[[nodiscard]] const T& Value() const noexcept { return node_->value; }
		[[nodiscard]] const T& operator*() const noexcept { return node_->value; }
		[[nodiscard]] const T* operator->() const noexcept { return &node_->value; }
	};

	// @brief 基于 16 字节 DCAS 的不可变值快照槽：单次 DCAS 认领、池化分配、归零就地析构。
	export template <typename T>
	class split_ref_slot {
		using node_t = split_ref_node<T>;
		using deleter_t = split_ref_node_deleter<T>;
		using slot_impl_t = split_ptr_slot<node_t, deleter_t>;
		slot_impl_t slot_;

		template <typename... Args>
		static node_t* make_node(std::int64_t initial_state, Args&&... args) {
			auto& pool = default_mpmc_pool_resource();
			void* raw = pool.allocate_fast(sizeof(node_t), alignof(node_t));
			try {
				return ::new (raw) node_t(initial_state, std::forward<Args>(args)...);
			} catch (...) {
				pool.deallocate_fast(raw, sizeof(node_t), alignof(node_t));
				throw;
			}
		}

	public:
		using lease_type = split_ref_lease<T>;
		using Lease = lease_type;

		split_ref_slot() noexcept = default;
		split_ref_slot(const split_ref_slot&) = delete;
		split_ref_slot& operator=(const split_ref_slot&) = delete;

		template <typename... Args>
		void emplace(Args&&... args) {
			slot_.publish(make_node(0, std::forward<Args>(args)...));
		}

		void store(const T& value) { emplace(value); }
		void store(T&& value) { emplace(std::move(value)); }
		void Store(const T& value) { emplace(value); }
		void Store(T&& value) { emplace(std::move(value)); }

		// 发布新节点同时返回一份已持有的初始租约（写者免一次额外拷贝与 DCAS）。
		template <typename... Args>
		[[nodiscard]] lease_type publish_with_lease(Args&&... args) {
			auto* node = make_node(1, std::forward<Args>(args)...);
			slot_.publish(node);
			return lease_type(node);
		}

		// 单次合并替换：新节点同步发布给槽位与调用方租约，旧节点无并发读者时零 RMW 就地回收。
		template <typename... Args>
		void publish_replace(lease_type& held, Args&&... args) {
			auto* next = make_node(1, std::forward<Args>(args)...);
			const auto old = slot_.exchange_raw(next);
			node_t* prev_held = std::exchange(held.node_, next);
			if (old.ptr == prev_held && old.ptr != nullptr) {
				if (old.external == 0 && old.ptr->state.load(std::memory_order_acquire) == 1) {
					deleter_t{}(old.ptr);
					return;
				}
				const std::int64_t delta = static_cast<std::int64_t>(old.external) - 1 + kSplitRefClosed;
				const std::int64_t after = old.ptr->state.fetch_add(delta, std::memory_order_acq_rel) + delta;
				if (after == kSplitRefClosed) {
					deleter_t{}(old.ptr);
				}
				return;
			}
			slot_impl_t::retire_word(old);
			if (prev_held != nullptr) {
				slot_impl_t::release(prev_held);
			}
		}

		[[nodiscard]] lease_type take() const noexcept {
			return lease_type(slot_.acquire());
		}
		[[nodiscard]] lease_type Take() const noexcept { return take(); }

		[[nodiscard]] bool load(T& out) const {
			lease_type l = take();
			if (!l) return false;
			out = *l;
			return true;
		}
		[[nodiscard]] bool Load(T& out) const { return load(out); }

		[[nodiscard]] T copy() const {
			lease_type l = take();
			return l ? *l : T{};
		}
		[[nodiscard]] T Copy() const { return copy(); }

		void reset() noexcept { slot_.reset(); }
		void Reset() noexcept { slot_.reset(); }
	};

	// @brief 基于 std::atomic::wait 的三态轻量互斥锁：无争用纯用户态零内核调用。
	export class atomic_lock {
		static constexpr std::uint32_t kUnlocked = 0;
		static constexpr std::uint32_t kLocked = 1;
		static constexpr std::uint32_t kContended = 2;
		std::atomic<std::uint32_t> state_{ kUnlocked };

	public:
		// @brief 加锁。
		void lock() noexcept {
			std::uint32_t expected = kUnlocked;
			if (state_.compare_exchange_strong(expected, kLocked, std::memory_order_acquire, std::memory_order_relaxed)) {
				return;
			}
			for (;;) {
				if (expected == kContended || state_.compare_exchange_strong(expected, kContended, std::memory_order_relaxed, std::memory_order_relaxed)) {
					state_.wait(kContended, std::memory_order_acquire);
				}
				expected = kUnlocked;
				if (state_.compare_exchange_strong(expected, kContended, std::memory_order_acquire, std::memory_order_relaxed)) {
					return;
				}
			}
		}

		// @brief 解锁。
		void unlock() noexcept {
			if (state_.exchange(kUnlocked, std::memory_order_release) == kContended) {
				state_.notify_one();
			}
		}
	};

} // namespace common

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
	aver::verify(!q.pop(), "空队列 pop 返回空");
	aver::verify(!q.pop_tail(), "空队列 pop_tail 返回空");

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
	aver::verify(!q.pop(), "再次 pop 返回空");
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
	aver::verify(q.empty() && !q.pop_tail(), "全部窃取后队列为空");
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

// @brief split_ref_slot：DCAS 租约保活、publish_replace、clone、就地即时析构与并发读写。
void test_split_ref_slot() {
	std::weak_ptr<int> weak;
	common::split_ref_lease<std::shared_ptr<int>> lease;
	{
		common::split_ref_slot<std::shared_ptr<int>> slot;
		auto p = std::make_shared<int>(99);
		weak = p;
		slot.store(std::move(p));
		lease = slot.take();
		aver::verify(lease && **lease == 99, "租约可读");
		auto cloned = lease.clone();
		aver::verify(cloned && **cloned == 99, "clone 共享同一节点");
		slot.store(std::make_shared<int>(123));
		aver::verify(!weak.expired(), "旧租约保活旧节点");
		cloned.reset();
		aver::verify(!weak.expired(), "仍持原租约时旧节点存活");
	}
	aver::verify(!weak.expired(), "槽析构后旧租约仍保活");
	lease.reset();
	aver::verify(weak.expired(), "最后租约释放后旧节点立即析构");

	// publish_replace 单次合并替换并即时回收旧节点。
	common::split_ref_slot<std::shared_ptr<int>> rslot;
	std::weak_ptr<int> rw1;
	auto held = rslot.publish_with_lease(std::make_shared<int>(10));
	rw1 = *held;
	auto reader = rslot.take();
	rslot.publish_replace(held, std::make_shared<int>(20));
	aver::verify(**held == 20 && !rw1.expired(), "读租约保活被替换旧节点");
	reader.reset();
	aver::verify(rw1.expired(), "读租约释放后被替换旧节点立即析构");

	// 并发读写压力：无 UAF 与计数错乱。
	common::split_ref_slot<int> cslot;
	cslot.store(0);
	std::atomic<bool> stop{ false };
	std::thread writer([&] {
		for (int i = 1; i <= 5000; ++i) cslot.store(i);
		stop.store(true, std::memory_order_release);
	});
	std::vector<std::thread> readers;
	for (int r = 0; r < 3; ++r) {
		readers.emplace_back([&] {
			int last = -1;
			while (!stop.load(std::memory_order_acquire)) {
				auto l = cslot.take();
				if (l) {
					aver::verify(*l >= last, "并发租约值单调不退化");
					last = *l;
				}
			}
		});
	}
	writer.join();
	for (auto& th : readers) th.join();
	aver::verify(cslot.copy() == 5000, "并发读写结束后终值准确");
}

// @brief atomic_lock：无争用加解锁与多线程竞争互斥正确性。
void test_atomic_lock() {
	common::atomic_lock lock;
	{
		std::lock_guard<common::atomic_lock> guard(lock);
	}
	int shared = 0;
	std::vector<std::thread> ths;
	for (int t = 0; t < 4; ++t) {
		ths.emplace_back([&] {
			for (int i = 0; i < 5000; ++i) {
				std::lock_guard<common::atomic_lock> guard(lock);
				++shared;
			}
		});
	}
	for (auto& th : ths) th.join();
	aver::verify(shared == 20000, "atomic_lock 4 线程互斥计数精确");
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
	test_split_ref_slot();
	test_atomic_lock();
	test_queue_multithread_stress();
	test_queue_produce_consume_concurrent();
	test_queue_produce_consume_pop_tail();
}

} // namespace primitives
} // namespace Test
