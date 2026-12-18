// ============================================================================
//  utils.concurrency —— 无锁 MPMC 双端队列 / PMR 内存池 / 线程池（R71）
//
//  内容（全部导出在 namespace common 下）：
//    · mpmc_queue<T>          双端无锁队列：pop() 推出（FIFO） / pop_tail() 窃取（LIFO）
//    · mpmc_stats             节点存活/创建计数 + 16B CAS 后端名（编译期常量）
//    · pop_chunk / pop_all    批量出队辅助
//    · mpmc_pool_resource     基于 mpmc_queue 的 PMR 内存池（unsynchronized_pool_resource）
//    · thread_pool            单共享任务队列，推出/窃取双调度路径，C++20 同步设施
//    · thread_pool_detail::task  轻量 move-only 类型擦除任务（64B SBO）
//
//  来源：mpmc_test.cpp（单文件真源：队列 10 + 内存池 7 + 线程池 10 用例）。
//  作为模块接口单元，库代码住在这里，用例与 main 拆到 bench/mpmc_test.cpp。
//
//  mpmc_queue 相对 R70 的算法升级（R71 接入）：
//    · 双端：新增 pop_tail()，从 tail 端窃取最新元素并把前驱节点原地改造成
//      新 tail 哨兵，不产生尾端墓碑；pop() 仍是 head 端 FIFO 推出。
//    · 槽位状态机扩展为 empty / writing / filled / linking / taken_head /
//      taken_tail / retiring 七态；push 用「独占 linking 段」链接后继并推进 tail。
//    · counted_node_ptr 增加 32 位 tag（每次槽替换 +1），识别 tail 槽
//      P -> T -> P 的指针 ABA；node_counter 扩为 internal 56 + external 8。
//    · 引用计数只经 RAII 守卫（node_pin / slot_lease）增减，退出时原位归还
//      external_count，不残留 pin token。
//    · pop() 对「在途写入（writing / filled 但 tail 未推进）」自旋等待，
//      只在真空（head == tail 且槽为 empty）时返回 nullptr；pop_tail() 不等待。
//    · 新增测试缝 mpmc_set_push_hook / mpmc_set_slot_hooks（生产路径默认 nullptr，
//      仅一个 relaxed load），用于确定性复现等待窗口与伪空。
//
//  16 字节 CAS 的三条通道（R70 冻结，原样迁入；算法零改动）：
//    · MSVC x64：_InterlockedCompareExchange128 + #pragma intrinsic，
//      每次 load / CAS 都是单条 lock cmpxchg16b（MSVC 的 std::atomic<16B> 走自旋锁）
//    · GCC：__sync 系列（__int128 承载），__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16 把关；
//      std::atomic / __atomic 对 16 字节一律落到 libatomic 的带锁实现
//    · Clang：std::atomic<counted_node_ptr>，-mcx16 / -march=x86-64-v2 以上内联
//    · is_lock_free() 是编译期常量；MPMC_REQUIRE_LOCK_FREE 把退化变成编译错误
export module utils.concurrency;

// 16 字节 CAS 与 pause 指令的内建声明：不走 <intrin.h>，自己声明 + #pragma intrinsic，
// 免得往全局模块片段里塞系统头（会改变模块里 thread_local 析构注册的发射方式）。
// 只有 MSVC 分支会调到它们；GCC / Clang 走各自的 __sync / std::atomic / 内建。
// 必须放在 export module 之后：Clang 要求模块声明出现在 TU 最前（注释除外），
// 且 MSVC 的全局模块片段里也不该出现 extern "C" intrinsic 声明（C5202/C5201）。
#if defined(_MSC_VER)
extern "C" unsigned char _InterlockedCompareExchange128(
	volatile long long* destination, long long exchangeHigh, long long exchangeLow,
	long long* comparandResult);
#pragma intrinsic(_InterlockedCompareExchange128)
extern "C" void _mm_pause(void);
#pragma intrinsic(_mm_pause)
#endif

export import std;

export namespace common {

	// [queue-section:begin]
	// =====================================================================
	//  无锁 MPMC 双端队列
	// =====================================================================
	namespace queue_detail {

		inline std::atomic<long> g_live_nodes{ 0 };
		inline std::atomic<long> g_created_nodes{ 0 };

		using push_hook = void (*)();

		// 仅在 push 读 tail 之后插入（复现 ABA / 等待窗口用）；正常运行为 nullptr
		inline std::atomic<push_hook> g_push_hook{ nullptr };

		// 测试缝：分别在「生产者已认领槽位(writing)、尚未落盘」与「已 filled、
		// tail 尚未推进」两个窗口内被调用，用于确定性复现 pop() 的等待窗口。
		// 生产路径默认为 nullptr，只有一个 relaxed load。
		inline std::atomic<push_hook> g_writing_hook{ nullptr };
		inline std::atomic<push_hook> g_filled_hook{ nullptr };

		// 仅用于 TSan 实验 / 诊断：保留所有节点，排除"分配器地址复用"造成的噪声
#if defined(MPMC_KEEP_NODES)
		inline constexpr bool keep_nodes = true;
#else
		inline constexpr bool keep_nodes = false;
#endif

		// 自旋等待时的 CPU 让步指令
		inline void cpu_relax() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
			_mm_pause();
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
			__builtin_ia32_pause();
#else
			std::this_thread::yield();
#endif
		}
	}

	// 节点生命周期诊断（全局计数，验证用）
	struct mpmc_stats {
		// 本平台是否走 MSVC 的 lock cmpxchg16b 内建指令通道
#if defined(_MSC_VER) && defined(_M_X64)
		static constexpr bool uses_cmpxchg16b_intrinsic = true;
#else
		static constexpr bool uses_cmpxchg16b_intrinsic = false;
#endif

		// 16 字节 CAS 实际走的是哪条通道（R70）。编译期常量，供启动日志打印：
		// 三大工具链各有各的最优路径，把"现在走的是哪条"摆在日志里，
		// 换平台时退化会当场看得见。
		[[nodiscard]] static constexpr const char* atomic_backend() noexcept {
#if defined(_MSC_VER) && defined(_M_X64)
			return "MSVC intrinsic (lock cmpxchg16b)";
#elif defined(__GNUC__) && !defined(__clang__) && defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16)
			return "GCC __sync (lock cmpxchg16b)";
#else
			return "std::atomic<16B>";
#endif
		}

		[[nodiscard]] static long live_nodes() noexcept {
			return queue_detail::g_live_nodes.load(std::memory_order_relaxed);
		}

		[[nodiscard]] static long created_nodes() noexcept {
			return queue_detail::g_created_nodes.load(std::memory_order_relaxed);
		}
	};

	// 在 push 读完 tail 之后插入一个回调（复现工具用）
	inline void mpmc_set_push_hook(queue_detail::push_hook fn) noexcept {
		queue_detail::g_push_hook.store(fn, std::memory_order_relaxed);
	}

	// 仅测试用：hook 为空表示该窗口不注入
	inline void mpmc_set_slot_hooks(queue_detail::push_hook after_writing,
		queue_detail::push_hook after_filled) noexcept {
		queue_detail::g_writing_hook.store(after_writing, std::memory_order_relaxed);
		queue_detail::g_filled_hook.store(after_filled, std::memory_order_relaxed);
	}

	template <typename T>
	class mpmc_queue {
	private:
		struct node;

		struct alignas(16) counted_node_ptr {
			int external_count{ 0 };
			// 槽位代号：每次槽被替换时 +1，用于识别 pin 是否已被别人扫走（tail 槽会
			// 因 pop_tail 把前驱改造成新哨兵而出现 P -> T -> P 的指针 ABA）。
			std::uint32_t tag{ 0 };
			node* ptr{ nullptr };
		};
		static_assert(sizeof(counted_node_ptr) == 2 * sizeof(void*));
		static_assert(alignof(counted_node_ptr) == 16);
		static_assert(std::is_trivially_copyable_v<counted_node_ptr>);

#if defined(_MSC_VER) && defined(_M_X64)
		static_assert(!std::atomic<counted_node_ptr>::is_always_lock_free,
			"MSVC std::atomic<16B> 预期非 lock-free");

		class counted_node_ptr_atomic {
		public:
			static constexpr bool is_always_lock_free = true;

			[[nodiscard]] counted_node_ptr load(
				std::memory_order order = std::memory_order_seq_cst) const noexcept {
				(void)order;
				long long comparand[2]{ 0, 0 };
				(void)::_InterlockedCompareExchange128(
					reinterpret_cast<volatile long long*>(
						const_cast<counted_node_ptr*>(&value_)),
					0, 0, comparand);
				counted_node_ptr snapshot{};
				std::memcpy(&snapshot, comparand, sizeof(snapshot));
				return snapshot;
			}
			void store(counted_node_ptr desired,
				std::memory_order order = std::memory_order_seq_cst) noexcept {
				(void)order;
				counted_node_ptr expected = load(std::memory_order_relaxed);
				while (!compare_exchange_weak(expected, desired)) {
				}
			}
			bool compare_exchange_strong(
				counted_node_ptr& expected, counted_node_ptr desired,
				std::memory_order success = std::memory_order_seq_cst,
				std::memory_order failure = std::memory_order_seq_cst) noexcept {
				(void)success;
				(void)failure;
				long long comparand[2]{};
				long long exchange[2]{};
				std::memcpy(comparand, &expected, sizeof(comparand));
				std::memcpy(exchange, &desired, sizeof(exchange));
				const unsigned char exchanged = ::_InterlockedCompareExchange128(
					reinterpret_cast<volatile long long*>(&value_),
					exchange[1], exchange[0], comparand);
				if (exchanged != 0) {
					return true;
				}
				std::memcpy(&expected, comparand, sizeof(comparand));
				return false;
			}
			bool compare_exchange_weak(
				counted_node_ptr& expected, counted_node_ptr desired,
				std::memory_order success = std::memory_order_seq_cst,
				std::memory_order failure = std::memory_order_seq_cst) noexcept {
				return compare_exchange_strong(expected, desired, success, failure);
			}
		private:
			alignas(16) mutable counted_node_ptr value_{};
		};
#elif defined(__GNUC__) && !defined(__clang__) && defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16)
		// GCC：__atomic/std::atomic 对 16 字节一律走 libatomic，仅 __sync 能内联 cmpxchg16b
		class counted_node_ptr_atomic {
		public:
			static constexpr bool is_always_lock_free = true;

			[[nodiscard]] counted_node_ptr load(
				std::memory_order = std::memory_order_seq_cst) const noexcept {
				__int128 raw = __sync_val_compare_and_swap(&value_, __int128{ 0 }, __int128{ 0 });
				counted_node_ptr out{};
				std::memcpy(static_cast<void*>(&out), &raw, sizeof(out));
				return out;
			}
			void store(counted_node_ptr desired,
				std::memory_order = std::memory_order_seq_cst) noexcept {
				counted_node_ptr expected = load();
				while (!compare_exchange_weak(expected, desired)) {
				}
			}
			bool compare_exchange_strong(
				counted_node_ptr& expected, counted_node_ptr desired,
				std::memory_order = std::memory_order_seq_cst,
				std::memory_order = std::memory_order_seq_cst) noexcept {
				__int128 exp_raw, des_raw;
				std::memcpy(&exp_raw, &expected, sizeof(exp_raw));
				std::memcpy(&des_raw, &desired, sizeof(des_raw));
				if (__sync_bool_compare_and_swap(&value_, exp_raw, des_raw)) {
					return true;
				}
				exp_raw = __sync_val_compare_and_swap(&value_, exp_raw, exp_raw);
				std::memcpy(static_cast<void*>(&expected), &exp_raw, sizeof(expected));
				return false;
			}
			bool compare_exchange_weak(
				counted_node_ptr& expected, counted_node_ptr desired,
				std::memory_order success = std::memory_order_seq_cst,
				std::memory_order failure = std::memory_order_seq_cst) noexcept {
				return compare_exchange_strong(expected, desired, success, failure);
			}
		private:
			alignas(16) mutable __int128 value_{};
		};
#else
		class counted_node_ptr_atomic {
		public:
			static constexpr bool is_always_lock_free =
				std::atomic<counted_node_ptr>::is_always_lock_free;

			[[nodiscard]] counted_node_ptr load(
				std::memory_order order = std::memory_order_seq_cst) const noexcept {
				return value_.load(order);
			}
			void store(counted_node_ptr desired,
				std::memory_order order = std::memory_order_seq_cst) noexcept {
				value_.store(desired, order);
			}
			bool compare_exchange_strong(
				counted_node_ptr& expected, counted_node_ptr desired,
				std::memory_order success = std::memory_order_seq_cst,
				std::memory_order failure = std::memory_order_seq_cst) noexcept {
				return value_.compare_exchange_strong(expected, desired, success, failure);
			}
			bool compare_exchange_weak(
				counted_node_ptr& expected, counted_node_ptr desired,
				std::memory_order success = std::memory_order_seq_cst,
				std::memory_order failure = std::memory_order_seq_cst) noexcept {
				return value_.compare_exchange_weak(expected, desired, success, failure);
			}
		private:
			std::atomic<counted_node_ptr> value_{};
		};
#endif

		struct node_counter {
			// 原算法是 30+2 bit：external_counters 只有 2 bit（最多 3 个槽位引用）。
			// 双端队列里多个生产者会并发为各自的新节点登记 prev 引用，瞬时外部引用
			// 数可能超过 3；改为 56+8 bit。
			std::uint64_t internal_count : 56 { 0 };
			std::uint64_t external_counters : 8 { 0 };
		};

		enum class slot_state : std::uint8_t {
			empty,      // 空槽，可被 push 认领
			writing,    // 生产者已认领槽位，数据尚未落盘
			filled,     // 数据已提交（可能 tail 尚未推进 / 等待链接后继）
			linking,    // 已提交并独占「链接后继 + 推进 tail」阶段
			taken_head, // 被 head 端 pop() 认领（等待/帮助推进 head）
			taken_tail, // 被 tail 端 pop_tail() 认领（正在改造成新 tail 哨兵）
			retiring,   // tail 哨兵被 pop_tail() 独占，准备退役
		};

		class node_pin;
		class slot_lease;

		struct node {
			std::atomic<T*> data{ nullptr };
			std::atomic<node_counter> count{ node_counter{ 0, 2 } };
			counted_node_ptr_atomic next;
			counted_node_ptr_atomic prev;   // 链上前驱（带一份计数引用）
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
			friend class node_pin;      // 引用计数只能经由 RAII 守卫增减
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

		// 给节点的 external_counters 增减一份「槽位基线引用」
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

		// -----------------------------------------------------------------
		// node_pin —— 槽位 pin 守卫（沿用原算法语义 + tag 识别 ABA）
		// -----------------------------------------------------------------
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

			// 用无 pin 的 desired 值替换槽。成功时本 pin 的 token 随 CAS 被扫走，
			// 被替换出的值（含本 pin 与并发 pin）写入 out_old，由调用方结算
			// free_external_counter；失败（槽已被别的 CAS 换代）则归还本 pin 并返回 false。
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
						// 槽已被替换：本 pin 已被折算进 internal_count，直接归还
						if (node* const p = std::exchange(pinned_, nullptr)) {
							p->release_ref();
						}
						return false;
					}
					// 同一代仅 ec 变化（并发 pin/unpin）：expected 已刷新且仍含本 pin，重试
				}
			}

			// 槽位是否已经换代（被别的 CAS 替换）：调用方据此决定是否重绑，
			// 避免每次重试都重新 pin/unpin（共享槽上的 2 次 CAS）。
			[[nodiscard]] bool stale() const noexcept {
				if (pinned_ == nullptr) return true;
				counted_node_ptr v = slot_->load(std::memory_order_acquire);
				return v.ptr != pinned_ || v.tag != pinned_tag_;
			}

			// 先归还本 pin（换代则自动折算为 release_ref），再 pin 住槽位当前代。
			void rebind() noexcept {
				abandon();
				value_ = slot_->load(std::memory_order_acquire);
				increase_external_count(*slot_, value_);
				pinned_ = value_.ptr;
				pinned_tag_ = value_.tag;
			}

			// 放弃 pin：若槽仍是同一代（ptr + tag 未变），原位把 ec 减回去，token 不残留；
			// 若槽已被替换（tag 换代），说明本 pin 已被对方的 free_external_counter
			// 折算进 internal_count，只需 release_ref 抵消。
			// 旧实现无条件 release_ref，会把 token 留在槽里（ec 单调上涨、internal_count
			// 临时下溢），空队列反复 poll 时计数会无界漂移，直到下一次槽替换才被折算平。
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

		// -----------------------------------------------------------------
		// slot_lease —— prev 槽的精确 pin：退出时原位归还 ec，不残留 token
		// -----------------------------------------------------------------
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
							// 槽已被替换/清空：我们的 pin token 已被对方折算进 internal_count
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

			// 把槽从 expected_ptr 清成 null，并释放槽里那份基线引用（并发 pin 会被折算）。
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

		// 给尚未发布的节点 q 设置 prev -> p（带引用计数登记）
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

		// 仅当 tail 仍指向 current 时把它推进到 next（fresh pin，带 tag 校验）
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
				// 槽已被替换（pin 已在 cas_replace 内归还）：重新观察 tail
			}
		}

		// 独占 ptr 的 linking 阶段：确保 ptr->next 存在（必要时链接预先分配好的 candidate），
		// 并把 tail 从 ptr 推进到后继；完成后把 ptr 恢复为 filled。
		// candidate 由调用方在进入 linking 独占段之前分配好：
		//   - 链接成功：所有权移交队列，返回 nullptr；
		//   - ptr->next 已存在（无需链接）：撤销 prev 登记，原样返回 candidate 供复用。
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

		template <typename U>
			requires std::constructible_from<T, U&&>
		void push(U&& value) {
			std::unique_ptr<T> new_data = std::make_unique<T>(std::forward<U>(value));
			std::unique_ptr<node> spare;        // 后继节点：独占段外预分配，跨重试复用
			unsigned spins = 0;
			node_pin tail_pin(tail);            // pin 跨重试复用，仅槽位换代时才重绑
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
					// 抢到「链接后继 + 推进 tail」的独占权；若填好的槽已被 pop/pop_tail
					// 取走（state 已离开 filled），元素所有权已经交给消费者，直接结束。
					// 后继节点在进入 linking 独占段之前分配，缩短独占窗口。
					if (!spare) spare.reset(new node);
					slot_state link_expected = slot_state::filled;
					if (!ptr->state.compare_exchange_strong(
						link_expected, slot_state::linking,
						std::memory_order_acq_rel, std::memory_order_acquire)) {
						new_data.release();
						return;
					}
					if (finish_linking(ptr, spare.get()) == nullptr) {
						spare.release();            // 链接成功：所有权移交队列
					}
					new_data.release();
					return;
				}

				if (expected == slot_state::writing) {
					// 写入窗口：tail 不可能离开 ptr（推进 tail 必先经过 filled/linking），
					// 只需便宜地轮询 state，不做 16B 槽位读（GCC 下是 lock cmpxchg16b）。
					spin_backoff(spins);
					continue;
				}
				if (expected == slot_state::linking) {
					// 独占者正在链接后继；多数时间只轮询 state。独占者可能已推进 tail
					// 但尚未把 ptr 恢复 filled（或被抢占），因此每隔一段确认一次槽位换代。
					if ((spins & 0x3Fu) == 0 && tail_pin.stale()) {
						tail_pin.rebind();
					}
					spin_backoff(spins);
					continue;
				}
				if (expected == slot_state::filled) {
					// 帮忙链接前先确认 tail 没换代：别对已推进的旧 tail 白做链接/阻塞 pop。
					if (tail_pin.stale()) {
						tail_pin.rebind();
						continue;
					}
					// 协助完成该槽位的链接阶段（槽里的元素数据归更早的生产者所有），
					// 完成后回到循环，把自己的数据写进新的 tail 槽。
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
				// taken_head / taken_tail / retiring 及过渡态：tail 已换代或正被
				// pop_tail() 改造，先确认槽位是否换代，避免停留在旧节点上空转。
				if (tail_pin.stale()) {
					tail_pin.rebind();
					continue;
				}
				spin_backoff(spins);
				continue;
			}
		}

		// 语义：返回 nullptr 当且仅当此刻队列确实为空（只剩 tail 哨兵且未被认领）。
		// 队首处于"生产者正在写入 / 已写入但 tail 尚未推进 / 被 pop_tail 认领改造中"时，
		// 自旋等待（先 pause，每 1024 次退化为 yield）而非返回 nullptr。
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
					// 已独占 ptr（其它 pop() 看到 taken_head 只会等待）：
					// head 尚未离开 ptr，因此 ptr->next 指向的 next 仍由该槽引用保活。
					counted_node_ptr next = ptr->next.load(std::memory_order_acquire);
					if (next.ptr == nullptr) {
						// ptr 无后继：它是唯一节点/尾哨兵。上面的 (at_tail, st) 观察可能
						// 跨过了 pop_tail 把 ptr 改造成新 tail 哨兵、随后 push 复用该
						// 哨兵并 filled 的 ABA 窗口，导致 CAS 在 ptr 已是 tail 时抢到了
						// taken_head。此时元素确实属于本队列且已被本线程独占：取走它并把
						// 哨兵复位为 empty（head==tail==ptr 仍是一致空队列），避免 head
						// 因无后继永久卡在 taken_head。必须先取数据、后置 empty。
						T* const res = ptr->data.exchange(nullptr, std::memory_order_relaxed);
						ptr->state.store(slot_state::empty, std::memory_order_release);
						m_size.fetch_sub(1, std::memory_order_relaxed);
						return std::unique_ptr<T>(res);
					}
					T* const res = ptr->data.exchange(nullptr, std::memory_order_relaxed);
					// 先断 next->prev（去掉 ptr 的第二条入引用），再推进 head：
					// 推进后 head 就是 next 的引用，此后不再触碰 next/ptr。
					slot_lease::clear(next.ptr->prev, ptr);
					counted_node_ptr old_head{};
					if (pin.cas_replace(head, next.ptr, old_head)) {
						free_external_counter(old_head);
					}
					m_size.fetch_sub(1, std::memory_order_relaxed);
					return std::unique_ptr<T>(res);
				}
				if (at_tail && st == slot_state::empty) {
					return nullptr;                     // 真空：哨兵未被认领
				}
				// writing / linking / taken_tail / retiring / 过渡态：自旋等待
				spin_backoff(spins);
			}
		}

		// pop_tail —— 从最新端（tail）非阻塞 steal 一个元素。
		//   tail 指向空哨兵，最新已提交元素是 tail 的前驱节点。
		//   偷到后把该前驱节点直接改造成新的 tail 哨兵、旧哨兵退役回收：
		//   不产生尾端墓碑，LIFO 场景下节点可原地复用（live 节点数不随操作次数增长）。
		//   在途（tail 处于 writing/filled/linking，或前驱非 filled）及竞争失败时
		//   立即返回 nullptr；返回 nullptr 不代表队列为空，调用方应稍后重试。
		[[nodiscard]] std::unique_ptr<T> pop_tail() {
			node_pin tail_pin(tail);
			node* const t = tail_pin.get();
			slot_state expected_t = slot_state::empty;
			if (!t->state.compare_exchange_strong(
				expected_t, slot_state::retiring,
				std::memory_order_acq_rel, std::memory_order_acquire)) {
				return nullptr;                 // 在途写入 / 另一个 pop_tail 正在改造
			}
			// t 已被独占：push 看到 retiring 会退让，不会改写 t 或推进 tail
			slot_lease prev_lease(t->prev);
			node* const p = prev_lease.get();
			if (p == nullptr) {
				t->state.store(slot_state::empty, std::memory_order_release);
				return nullptr;             // 真空
			}
			slot_state expected_p = slot_state::filled;
			if (!p->state.compare_exchange_strong(
				expected_p, slot_state::taken_tail,
				std::memory_order_acq_rel, std::memory_order_acquire)) {
				t->state.store(slot_state::empty, std::memory_order_release);
				return nullptr;             // 前驱在途 / 正被 head 端取走 / 已被别的 steal 认领
			}
			// 1) 给 p 追加一份来自新 tail 槽的引用（p 变成新哨兵）
			add_external_counter_ref(p);
			// 2) tail: t -> p（CAS 替换，tag 换代）
			counted_node_ptr old_tail{};
			if (!tail_pin.cas_replace(tail, p, old_tail)) {
				// 理论不可达：t 独占 retiring 期间 tail 槽不应被替换
				remove_external_counter_ref(p);
				slot_state exp_p = slot_state::taken_tail;
				p->state.compare_exchange_strong(exp_p, slot_state::filled);
				t->state.store(slot_state::empty, std::memory_order_release);
				return nullptr;
			}
			// 此处暂不结算 old_tail（保留 t 的 tail 槽基线，防止 t 在清 t->prev 前被回收）
			// 3) 断开 p -> t，释放 t 的一条入引用
			slot_lease::clear(p->next, t);
			// 4) 断开 t -> p 的 prev，释放 p 的旧入引用
			prev_lease.release();
			slot_lease::clear(t->prev, p);
			// 5) 结算旧 tail 槽对 t 的引用（t 可能在此被释放）
			free_external_counter(old_tail);
			// 6) 完成哨兵化：清数据，状态最后置 empty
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

	template <typename T>
	void pop_chunk(mpmc_queue<T>& queue, std::vector<T>& chunk,
		std::size_t chunk_size = 256) {
		for (std::size_t count = 0; count < chunk_size; ++count) {
			auto item = queue.pop();
			if (!item) break;
			chunk.push_back(std::move(*item));
		}
	}

	template <typename T>
	void pop_all(mpmc_queue<T>& queue, std::vector<T>& batch) {
		while (auto item = queue.pop()) batch.push_back(std::move(*item));
	}

	// 「要么无锁，要么构建失败」开关。
	// 默认不开：非 x86-64 或未开 -mcx16 的构建仍然可以跑通（只是慢，走 libatomic）。
	// 定义 MPMC_REQUIRE_LOCK_FREE 之后，编译期就替你把「退化」挡在门外。
#if defined(MPMC_REQUIRE_LOCK_FREE)
	static_assert(mpmc_queue<int>::is_lock_free(),
		"16 字节 CAS 退化成了带锁实现：MSVC 需要 x64，GCC 需要 -mcx16，"
		"Clang 需要 -mcx16 或 -march=x86-64-v2 及以上");
#endif
	// [queue-section:end]

	// =====================================================================
	//  基于 mpmc_queue 的 PMR 内存池
	// =====================================================================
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

	inline std::pmr::memory_resource* get_mpmc_default_resource() {
		static mpmc_pool_resource res;
		return &res;
	}

	// =====================================================================
	//  thread_pool_detail::task —— 轻量 move-only 类型擦除任务（SBO）
	// =====================================================================
	namespace thread_pool_detail {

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

	// =====================================================================
	//  thread_pool —— 单共享任务队列（mpmc_queue）+ 推出 / 窃取 双路径
	//    * 调度两条路径：
	//        1) 推出路径 pop()：从 head 端 FIFO 取最老任务；
	//        2) 窃取路径 pop_tail()：从 tail 端 LIFO 取最新任务（热任务、低延迟）。
	//      worker 在活跃循环中走推出路径；从信号量等待唤醒后优先走窃取路径。
	//    * 同步基础设施：std::counting_semaphore + std::atomic::wait/notify（无 mutex / condition_variable）。
	//    * 任务支持普通函数（函数名直传 / 函数指针）、函数对象/lambda（含 move-only）、
	//      类成员函数（经典 &Class::method + 对象指针 / std::ref，也支持 lambda 捕获对象调用）。
	//    * 异常：worker 内 try/catch 捕获任务异常（异常已由 future 传播），
	//      默认 stop_pool 策略立即请求整池停止、唤醒所有等待线程并丢弃未开始任务，
	//      使线程快速退出；也可配置 continue_ 保持线程池继续服务。
	//    * RAII：析构自动 shutdown(cancel_pending) 并 join 全部线程（幂等）。
	// =====================================================================
	class thread_pool {
	public:
		using task_type = thread_pool_detail::task;

		enum class exception_policy {
			stop_pool,      // 任务抛异常：future 收到异常，同时立刻请求整池停止（默认）
			continue_,      // 任务抛异常：future 收到异常，线程池继续运行
		};

		enum class shutdown_policy {
			cancel_pending, // 丢弃队列中尚未开始的任务，尽快退出（默认 / 析构语义）
			drain_pending,  // 等待已入队任务全部执行完再退出
		};

		struct stats_snapshot {
			std::uint64_t submitted{ 0 };
			std::uint64_t completed{ 0 };
			std::uint64_t dequeued{ 0 };    // 推出路径 pop() 取到的任务数
			std::uint64_t stolen{ 0 };      // 窃取路径 pop_tail() 取到的任务数
			std::uint64_t exceptions{ 0 };
			std::uint64_t cancelled{ 0 };   // 被丢弃（未执行）的任务数
			std::size_t queue_size{ 0 };
			std::size_t thread_count{ 0 };
		};

		[[nodiscard]] static std::size_t default_thread_count() noexcept {
			const unsigned hc = std::thread::hardware_concurrency();
			return hc == 0 ? std::size_t{ 1 } : static_cast<std::size_t>(hc);
		}

		explicit thread_pool(std::size_t threads = 0,
			exception_policy policy = exception_policy::stop_pool)
			: exception_policy_(policy) {
			if (threads == 0) threads = default_thread_count();
			workers_.reserve(threads);
			try {
				for (std::size_t i = 0; i < threads; ++i) {
					workers_.emplace_back([this, i] { worker_loop(i); });
				}
			}
			catch (...) {
				request_stop();
				join_all();
				throw;
			}
		}

		~thread_pool() { shutdown(shutdown_policy::cancel_pending); }

		thread_pool(const thread_pool&) = delete;
		thread_pool& operator=(const thread_pool&) = delete;
		thread_pool(thread_pool&&) = delete;
		thread_pool& operator=(thread_pool&&) = delete;

		// 提交任意可调用对象，全部受支持：
		//   pool.submit(free_add, 2, 3);                           // 函数名直传（无需 &）
		//   int (*fp)(int, int) = free_add; pool.submit(fp, 2, 3); // 函数指针
		//   pool.submit(std::plus<int>{}, 2, 3);                   // 函数对象
		//   pool.submit(&Accumulator::add, &acc, 5);               // 成员函数（经典取地址写法）
		//   pool.submit([&acc](int x) { return acc.add(x); }, 5);  // 成员函数（lambda 捕获写法）
		// 内部经 std::invoke 统一调用。
		// 参数按值捕获（与 std::thread/std::async 一致）；需要传引用时用 std::ref。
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
						// 先把异常写入 future，再重新抛给 worker 的 try/catch 统一处理策略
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
			wake_.release();
			return future;
		}

		// 幂等且串行化：禁止新提交 -> （可选）等待已入队任务 -> 置停止标志/唤醒/丢弃
		// 未开始任务 -> join。注意不能在 worker 线程内部调用（会自我 join 死锁）。
		void shutdown(shutdown_policy policy = shutdown_policy::cancel_pending) noexcept {
			while (shutdown_lock_.exchange(true, std::memory_order_acquire)) {
				shutdown_lock_.wait(true, std::memory_order_acquire);
			}
			accepting_.store(false, std::memory_order_release);
			if (policy == shutdown_policy::drain_pending) {
				wait_for_idle();
			}
			request_stop();
			join_all();
			drain_cancel();             // 兜底清理：保证不遗留未析构任务
			shutdown_lock_.store(false, std::memory_order_release);
			shutdown_lock_.notify_all();
		}

		// 等待当前已提交任务全部结束（完成或异常）；不阻塞等待新任务。
		// 使用 completed_ 的 atomic::wait/notify（无轮询 / sleep_for）；stop 请求会唤醒并提前返回。
		void wait_for_idle() const noexcept {
			const std::uint64_t target = submitted_.load(std::memory_order_acquire);
			std::uint64_t done = completed_.load(std::memory_order_acquire);
			while (done < target && !stop_.load(std::memory_order_acquire)) {
				completed_.wait(done, std::memory_order_acquire);
				done = completed_.load(std::memory_order_acquire);
			}
		}

		// 阻塞到收到停止请求（std::atomic::wait，无轮询）；已停止则立即返回。
		void wait_for_stop_requested() const noexcept {
			while (!stop_.load(std::memory_order_acquire)) {
				stop_.wait(false, std::memory_order_acquire);
			}
		}

		// 阻塞到至少 count 个任务被取消/丢弃（std::atomic::wait，无轮询）。
		void wait_for_cancelled(std::uint64_t count) const noexcept {
			std::uint64_t c = cancelled_.load(std::memory_order_acquire);
			while (c < count) {
				cancelled_.wait(c, std::memory_order_acquire);
				c = cancelled_.load(std::memory_order_acquire);
			}
		}

		// 阻塞到全部 worker 进入信号量等待（std::atomic::wait；确定性同步 / 观测用）。
		void wait_until_workers_sleeping() const noexcept {
			const std::uint64_t want = static_cast<std::uint64_t>(workers_.size());
			std::uint64_t s = sleeping_workers_.load(std::memory_order_acquire);
			while (s < want && !stop_.load(std::memory_order_acquire)) {
				sleeping_workers_.wait(s, std::memory_order_acquire);
				s = sleeping_workers_.load(std::memory_order_acquire);
			}
		}

		[[nodiscard]] bool stop_requested() const noexcept {
			return stop_.load(std::memory_order_acquire);
		}
		[[nodiscard]] std::size_t thread_count() const noexcept {
			return workers_.size();
		}
		[[nodiscard]] exception_policy get_exception_policy() const noexcept {
			return exception_policy_;
		}
		[[nodiscard]] stats_snapshot snapshot() const noexcept {
			stats_snapshot s;
			s.submitted = submitted_.load(std::memory_order_relaxed);
			s.completed = completed_.load(std::memory_order_relaxed);
			s.dequeued = dequeued_.load(std::memory_order_relaxed);
			s.stolen = stolen_.load(std::memory_order_relaxed);
			s.exceptions = exceptions_.load(std::memory_order_relaxed);
			s.cancelled = cancelled_.load(std::memory_order_relaxed);
			s.queue_size = queue_.size();
			s.thread_count = workers_.size();
			return s;
		}

	private:
		// 两条调度路径：活跃循环优先推出（FIFO）；等待唤醒后优先窃取（LIFO 最新任务）。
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
					// 异常快速退出：唤醒所有等待线程、丢弃未开始任务，运行中任务返回后
					// 线程在循环顶部看到 stop 立即结束（C++ 无法安全强行抢占线程指令流）。
					request_stop();
				}
				return;
			}
			completed_.fetch_add(1, std::memory_order_release);
			completed_.notify_all();
		}

		void worker_loop(std::size_t /*index*/) noexcept {
			bool woke = false;
			for (;;) {
				if (stop_.load(std::memory_order_acquire)) break;
				task_type t = fetch(woke);
				woke = false;
				if (t) {
					execute(std::move(t));
					continue;
				}
				if (stop_.load(std::memory_order_acquire)) break;
				sleeping_workers_.fetch_add(1, std::memory_order_release);
				sleeping_workers_.notify_all();
				wake_.acquire();
				sleeping_workers_.fetch_sub(1, std::memory_order_relaxed);
				woke = true;
			}
		}

		void request_stop() noexcept {
			accepting_.store(false, std::memory_order_release);
			const bool was_stopped = stop_.exchange(true, std::memory_order_acq_rel);
			if (!was_stopped) {
				stop_.notify_all();
				completed_.notify_all();        // 唤醒停在 wait_for_idle() 的等待者
				sleeping_workers_.notify_all();
				// 唤醒全部可能阻塞在信号量上的 worker（多发的令牌无害：醒来先查 stop 退出）
				wake_.release(static_cast<std::ptrdiff_t>(workers_.size()));
				drain_cancel();
			}
		}

		void drain_cancel() noexcept {
			for (int round = 0; round < 2; ++round) {
				bool any = false;
				while (auto t = queue_.pop()) {
					t.reset();          // 先析构任务（future 立刻得到 broken_promise），再计数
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
			for (auto& w : workers_) {
				if (w.joinable()) w.join();
			}
		}

		mpmc_queue<task_type> queue_;
		std::counting_semaphore<> wake_{ 0 };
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
	};

	static_assert(!std::copy_constructible<thread_pool>);
	static_assert(!std::is_move_constructible_v<thread_pool>);

}
