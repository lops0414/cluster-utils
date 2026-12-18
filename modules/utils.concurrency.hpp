// @brief utils.concurrency —— 双端无锁 MPMC 队列、PMR 内存池与线程池。
export module utils.concurrency;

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
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
			__builtin_ia32_pause();
#else
			std::this_thread::yield();
#endif
		}
	}

	// @brief MPMC 队列的编译期后端信息与节点生命周期统计。
	struct mpmc_stats {

#if defined(_MSC_VER) && defined(_M_X64)
		static constexpr bool uses_cmpxchg16b_intrinsic = true;
#else
		static constexpr bool uses_cmpxchg16b_intrinsic = false;
#endif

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
	class thread_pool {
	public:
		using task_type = thread_pool_detail::task;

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

		[[nodiscard]] static std::size_t default_thread_count() noexcept {
			const unsigned hc = std::thread::hardware_concurrency();
			return hc == 0 ? std::size_t{ 1 } : static_cast<std::size_t>(hc);
		}

		// @brief 构造线程池；threads=0 时取硬件并发数。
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
			wake_.release();
			return future;
		}

		// @brief 停止接收新任务并关闭工作线程。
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
			drain_cancel();
			shutdown_lock_.store(false, std::memory_order_release);
			shutdown_lock_.notify_all();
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
			s.thread_count = workers_.size();
			return s;
		}

	private:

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

		void worker_loop(std::size_t  ) noexcept {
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
				completed_.notify_all();
				sleeping_workers_.notify_all();

				wake_.release(static_cast<std::ptrdiff_t>(workers_.size()));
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
