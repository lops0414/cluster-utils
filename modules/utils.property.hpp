// @brief utils.property —— 跨线程响应式属性：值/引用视图、订阅派发与帧合并。
export module utils.property;

export import std;

import utils.aver;
export import utils.concurrency;

export namespace common {

	// @brief 值形态属性的约束：T 不能是引用。
	template <class T>
	concept ValueType = !std::is_reference_v<T>;

	struct LifetimeState;

	inline thread_local LifetimeState* t_currentLifetime = nullptr;

	// @brief 生命周期状态：失效后阻止在途回调继续执行。
	struct LifetimeState {
		std::atomic<bool> active{ true };
		std::atomic<int> inFlight{ 0 };

		std::atomic<bool> queued{ false };

		[[nodiscard]] bool Active() const {
			return active.load(std::memory_order_acquire);
		}

		void Invalidate() {
			active.store(false, std::memory_order_release);
			if (t_currentLifetime == this) {
				return;
			}
			while (inFlight.load(std::memory_order_acquire) != 0) {
				std::this_thread::yield();
			}
		}
	};

	inline std::uint64_t& ChangedSlotHeapAllocationCounter() {
		static std::uint64_t counter = 0;
		return counter;
	}

	inline std::uint64_t ChangedSlotHeapAllocationCount() {
		return ChangedSlotHeapAllocationCounter();
	}

	inline void NoteChangedSlotHeapAllocation() {
		++ChangedSlotHeapAllocationCounter();
	}

	// @brief 订阅令牌：记录激活状态、生命周期与断开钩子。
	struct ConnectionToken {
		std::atomic<bool> active{ true };

		std::shared_ptr<LifetimeState> lifetime;

		void (*onDisconnect)(void*, ConnectionToken*) = nullptr;
		void* onDisconnectContext = nullptr;
		std::atomic<bool> hookArmed{ false };

		bool inTable = false;

		[[nodiscard]] bool Active() const {
			if (!active.load(std::memory_order_acquire)) {
				return false;
			}
			const LifetimeState* life = lifetime.get();
			return life == nullptr || life->Active();
		}

		void Disconnect() {
			active.store(false, std::memory_order_release);
			if (!hookArmed.exchange(false, std::memory_order_acq_rel)) {
				return;
			}
			void (*hook)(void*, ConnectionToken*) = onDisconnect;
			void* context = onDisconnectContext;
			onDisconnect = nullptr;
			onDisconnectContext = nullptr;
			if (hook != nullptr) {
				hook(context, this);
			}
		}

		void DetachHook() {
			hookArmed.store(false, std::memory_order_release);
			onDisconnect = nullptr;
			onDisconnectContext = nullptr;
			active.store(false, std::memory_order_release);
		}
	};

	// @brief 回调执行期作用域：阻塞生命周期失效直到回调退出。
	class LifetimeCallbackScope {
	public:
		explicit LifetimeCallbackScope(LifetimeState* state)
			: state_(state), previous_(t_currentLifetime) {
			if (state_ != nullptr) {
				state_->inFlight.fetch_add(1, std::memory_order_acq_rel);
				t_currentLifetime = state_;
			}
		}

		~LifetimeCallbackScope() {
			if (state_ != nullptr) {
				t_currentLifetime = previous_;
				state_->inFlight.fetch_sub(1, std::memory_order_acq_rel);
			}
		}

		LifetimeCallbackScope(const LifetimeCallbackScope&) = delete;
		LifetimeCallbackScope& operator=(const LifetimeCallbackScope&) = delete;

	private:
		LifetimeState* state_ = nullptr;
		LifetimeState* previous_ = nullptr;
	};

	template <typename Callback>
	inline bool InvokeIfActive(ConnectionToken& token, Callback&& callback) {
		if (!token.Active()) {
			return false;
		}
		LifetimeState* life = token.lifetime.get();
		LifetimeCallbackScope scope(life);
		if (life != nullptr && !token.Active()) {
			return false;
		}
		callback();
		return true;
	}

	template <typename Callback>
	inline bool InvokeIfAlive(LifetimeState* state, Callback&& callback) {
		if (state != nullptr && !state->Active()) {
			return false;
		}
		LifetimeCallbackScope scope(state);
		if (state != nullptr && !state->Active()) {
			return false;
		}
		callback();
		return true;
	}

	// @brief 宿主接口：提供帧请求与宿主线程判定。
	class PropertyHost {
	public:
		virtual ~PropertyHost() = default;

		virtual void RequestFrame() noexcept = 0;

		[[nodiscard]] virtual bool IsHostThread() const noexcept = 0;
	};

	struct PropertyDispatchItem {
		void* context = nullptr;
		void (*dispatch)(void* context) = nullptr;
		std::shared_ptr<LifetimeState> alive;

		[[nodiscard]] bool Alive() const {
			return alive == nullptr || alive->Active();
		}

		void DispatchNow() const {
			if (dispatch == nullptr) {
				return;
			}
			if (alive == nullptr) {
				dispatch(context);
				return;
			}
			InvokeIfAlive(alive.get(), [this] { dispatch(context); });
		}
	};

	// @brief 有界无锁变更队列：按帧批量排空并支持取消。
	class PropertyChangeQueue {
	public:
		static constexpr std::size_t kCapacity = 2048;
		using Sink = void (*)(void* context, PropertyDispatchItem* property);

		PropertyChangeQueue() {
			for (std::size_t index = 0; index < kCapacity; ++index) {
				cells_[index].sequence.store(index, std::memory_order_relaxed);
			}
		}

		~PropertyChangeQueue() {
			Pending item;
			while (TryPop(item)) {
				item = Pending{};
			}
			CancelNode* node = cancelHead_.exchange(nullptr, std::memory_order_acq_rel);
			while (node != nullptr) {
				CancelNode* next = node->next;
				std::unique_ptr<CancelNode> owner(node);
				node = next;
			}
		}

		PropertyChangeQueue(const PropertyChangeQueue&) = delete;
		PropertyChangeQueue& operator=(const PropertyChangeQueue&) = delete;

		// @brief 设置帧末派发回调。
		void SetSink(Sink sink, void* context) {
			sinkContext_ = context;
			sink_ = sink;
		}

		[[nodiscard]] Sink GetSink() const {
			return sink_;
		}

		// @brief 投递一条变更派发项。
		bool Post(const PropertyDispatchItem& view, std::uint64_t id,
			const std::shared_ptr<std::atomic<bool>>& queued) {
			if (!TryPush(view, id, queued)) {
				rejected_.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			posted_.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		// @brief 取消指定派发 id。
		void Cancel(std::uint64_t id) {
			std::unique_ptr<CancelNode> node = std::make_unique<CancelNode>();
			node->id = id;
			node->next = cancelHead_.load(std::memory_order_relaxed);
			while (!cancelHead_.compare_exchange_weak(node->next, node.get(),
				std::memory_order_release, std::memory_order_relaxed)) {
			}
			node.release();
			canceled_.fetch_add(1, std::memory_order_relaxed);
		}

		// @brief 排空当前帧已入队的派发项。
		std::size_t Drain() {
			canceledIds_.clear();
			CancelNode* node = cancelHead_.exchange(nullptr, std::memory_order_acq_rel);
			while (node != nullptr) {
				canceledIds_.push_back(node->id);
				CancelNode* next = node->next;
				std::unique_ptr<CancelNode> owner(node);
				node = next;
			}

			const std::size_t frameEnd = enqueuePos_.load(std::memory_order_acquire);
			std::size_t drained = 0;
			Pending item;
			while (drained < kCapacity
				&& dequeuePos_.load(std::memory_order_relaxed) < frameEnd
				&& TryPop(item)) {
				if (!canceledIds_.empty()
					&& std::find(canceledIds_.begin(), canceledIds_.end(), item.id) != canceledIds_.end()) {
					skipped_.fetch_add(1, std::memory_order_relaxed);
					item = Pending{};
					continue;
				}

				if (item.queued) {
					item.queued->store(false, std::memory_order_release);
				}
				try {
					if (sink_ != nullptr) {
						if (item.view.Alive()) {
							sink_(sinkContext_, &item.view);
						}
					}
					else {
						item.view.DispatchNow();
					}
				}
				catch (...) {
					item = Pending{};
					throw;
				}
				item = Pending{};
				++drained;
				drained_.fetch_add(1, std::memory_order_relaxed);
			}
			return drained;
		}

		[[nodiscard]] std::uint64_t PostedCount() const {
			return posted_.load(std::memory_order_relaxed);
		}

		[[nodiscard]] std::uint64_t DrainedCount() const {
			return drained_.load(std::memory_order_relaxed);
		}

		[[nodiscard]] std::uint64_t RejectedCount() const {
			return rejected_.load(std::memory_order_relaxed);
		}

		[[nodiscard]] std::uint64_t CanceledCount() const {
			return canceled_.load(std::memory_order_relaxed);
		}

		[[nodiscard]] std::size_t PendingApprox() const {
			const std::uint64_t posted = posted_.load(std::memory_order_relaxed);
			const std::uint64_t drained = drained_.load(std::memory_order_relaxed);
			const std::uint64_t skipped = skipped_.load(std::memory_order_relaxed);
			return posted > drained + skipped
				? static_cast<std::size_t>(posted - drained - skipped)
				: 0;
		}

	private:
		struct Pending {
			PropertyDispatchItem view;
			std::uint64_t id = 0;
			std::shared_ptr<std::atomic<bool>> queued;
		};

		struct CancelNode {
			std::uint64_t id = 0;
			CancelNode* next = nullptr;
		};

		struct Cell {
			std::atomic<std::size_t> sequence{ 0 };

			Pending slot;
		};

		bool TryPush(const PropertyDispatchItem& view, std::uint64_t id,
			const std::shared_ptr<std::atomic<bool>>& queued) {
			std::size_t position = enqueuePos_.load(std::memory_order_relaxed);
			for (;;) {
				Cell& cell = cells_[position % kCapacity];
				const std::size_t sequence = cell.sequence.load(std::memory_order_acquire);
				const auto difference = static_cast<std::ptrdiff_t>(sequence)
					- static_cast<std::ptrdiff_t>(position);
				if (difference == 0) {
					if (enqueuePos_.compare_exchange_weak(position, position + 1,
						std::memory_order_relaxed, std::memory_order_relaxed)) {
						cell.slot.view = view;
						cell.slot.id = id;
						cell.slot.queued = queued;
						cell.sequence.store(position + 1, std::memory_order_release);
						return true;
					}
				}
				else if (difference < 0) {
					return false;
				}
				else {
					position = enqueuePos_.load(std::memory_order_relaxed);
				}
			}
		}

		bool TryPop(Pending& out) {
			std::size_t position = dequeuePos_.load(std::memory_order_relaxed);
			for (;;) {
				Cell& cell = cells_[position % kCapacity];
				const std::size_t sequence = cell.sequence.load(std::memory_order_acquire);
				const auto difference = static_cast<std::ptrdiff_t>(sequence)
					- static_cast<std::ptrdiff_t>(position + 1);
				if (difference == 0) {
					out = std::move(cell.slot);
					dequeuePos_.store(position + 1, std::memory_order_relaxed);
					cell.sequence.store(position + kCapacity, std::memory_order_release);
					return true;
				}
				if (difference < 0) {
					return false;
				}
				position = dequeuePos_.load(std::memory_order_relaxed);
			}
		}

		std::array<Cell, kCapacity> cells_{};

		alignas(64) std::atomic<std::size_t> enqueuePos_{ 0 };
		alignas(64) std::atomic<std::size_t> dequeuePos_{ 0 };
		alignas(64) std::atomic<std::uint64_t> posted_{ 0 };
		alignas(64) std::atomic<std::uint64_t> drained_{ 0 };
		alignas(64) std::atomic<std::uint64_t> skipped_{ 0 };
		alignas(64) std::atomic<std::uint64_t> rejected_{ 0 };
		alignas(64) std::atomic<std::uint64_t> canceled_{ 0 };
		alignas(64) std::atomic<CancelNode*> cancelHead_{ nullptr };

		std::vector<std::uint64_t> canceledIds_{};
		Sink sink_ = nullptr;
		void* sinkContext_ = nullptr;
	};

	inline thread_local PropertyChangeQueue* t_currentPropertyQueue = nullptr;

	// @brief 线程局部派发队列作用域。
	class PropertyDispatchScope {
	public:
		explicit PropertyDispatchScope(PropertyChangeQueue* queue)
			: previous_(t_currentPropertyQueue) {
			t_currentPropertyQueue = queue;
		}

		~PropertyDispatchScope() {
			t_currentPropertyQueue = previous_;
		}

		PropertyDispatchScope(const PropertyDispatchScope&) = delete;
		PropertyDispatchScope& operator=(const PropertyDispatchScope&) = delete;

	private:
		PropertyChangeQueue* previous_ = nullptr;
	};

	[[nodiscard]] inline PropertyChangeQueue* CurrentPropertyDispatchQueue() noexcept {
		return t_currentPropertyQueue;
	}

	inline std::atomic<PropertyChangeQueue*>& DefaultPropertyDispatchQueueSlot() {
		static std::atomic<PropertyChangeQueue*> slot{ nullptr };
		return slot;
	}

	[[nodiscard]] inline PropertyChangeQueue* DefaultPropertyDispatchQueue() noexcept {
		return DefaultPropertyDispatchQueueSlot().load(std::memory_order_acquire);
	}

	inline void SetDefaultPropertyDispatchQueue(PropertyChangeQueue* queue) noexcept {
		DefaultPropertyDispatchQueueSlot().store(queue, std::memory_order_release);
	}

	inline PropertyChangeQueue& GlobalDefaultPropertyQueue() {
		static PropertyChangeQueue queue;
		return queue;
	}

	inline std::size_t DrainDefaultPropertyDispatchQueue() {
		return GlobalDefaultPropertyQueue().Drain();
	}

	[[nodiscard]] inline bool PropertyImmediateDispatchEnabled() noexcept {
		static const bool enabled = [] {
			const char* env = std::getenv("FUSION_PROPERTY_IMMEDIATE");
			return env != nullptr && env[0] == '1' && env[1] == '\0';
		}();
		return enabled;
	}

	inline std::atomic<std::uint64_t>& NextPropertyDispatchId() {
		static std::atomic<std::uint64_t> id{ 1 };
		return id;
	}

	inline std::atomic<int> g_propertyBatchDepth{ 0 };
	inline std::atomic<bool> g_propertyCommitActive{ false };
	inline std::atomic<bool> g_propertyBatchPending{ false };

	inline std::function<void()> g_propertyBatchRequestFrame;

	class Connection;
	class Subscription;

	// @brief 手动生命周期令牌：失效后关联订阅不再触发。
	class LifetimeToken {
	public:
		LifetimeToken()
			: state_(std::make_shared<LifetimeState>()) {
		}

		~LifetimeToken() {
			Invalidate();
		}

		LifetimeToken(const LifetimeToken&) = delete;
		LifetimeToken& operator=(const LifetimeToken&) = delete;
		LifetimeToken(LifetimeToken&&) = delete;
		LifetimeToken& operator=(LifetimeToken&&) = delete;

		void Invalidate() {
			if (state_) {
				state_->Invalidate();
			}
		}

		[[nodiscard]] bool Valid() const {
			return state_ && state_->Active();
		}

		[[nodiscard]] std::shared_ptr<LifetimeState> State() const {
			return state_;
		}

	private:
		std::shared_ptr<LifetimeState> state_;
	};

	// @brief 非 RAII 订阅句柄，断开需显式调用 Disconnect。
	class Subscription {
	public:
		Subscription() = default;
		explicit Subscription(std::shared_ptr<ConnectionToken> token)
			: token_(std::move(token)) {
		}

		Subscription(Subscription&&) noexcept = default;
		Subscription& operator=(Subscription&&) noexcept = default;
		Subscription(const Subscription&) = delete;
		Subscription& operator=(const Subscription&) = delete;

		~Subscription() = default;

		void Disconnect() {
			if (token_) {
				token_->Disconnect();
			}
		}

		[[nodiscard]] bool Connected() const {
			return token_ && token_->Active();
		}

	private:
		friend class Connection;

		std::shared_ptr<ConnectionToken> TakeToken() {
			return std::move(token_);
		}

		std::shared_ptr<ConnectionToken> token_;
	};

	// @brief RAII 连接句柄，析构自动断开订阅。
	class Connection {
	public:
		Connection() = default;

		explicit Connection(std::shared_ptr<ConnectionToken> token)
			: token_(std::move(token)) {
		}

		Connection(Subscription&& subscription)
			: token_(subscription.TakeToken()), armed_(true) {
		}

		Connection(Connection&& other) noexcept
			: token_(std::move(other.token_)), armed_(other.armed_) {
			other.armed_ = false;
		}

		Connection& operator=(Connection&& other) noexcept {
			if (this != &other) {
				Disconnect();
				token_ = std::move(other.token_);
				armed_ = other.armed_;
				other.armed_ = false;
			}
			return *this;
		}

		Connection(const Connection&) = delete;
		Connection& operator=(const Connection&) = delete;

		~Connection() {
			if (armed_) {
				Disconnect();
			}
		}

		void Disconnect() {
			if (token_) {
				token_->Disconnect();
			}
			armed_ = false;
		}

		[[nodiscard]] bool Connected() const {
			return token_ && token_->Active();
		}

		struct ArmedTag {};
		Connection(std::shared_ptr<ConnectionToken> token, ArmedTag)
			: token_(std::move(token)), armed_(true) {
		}

	private:

		std::shared_ptr<ConnectionToken> token_;
		bool armed_ = false;
	};

	using ScopedConnection = Connection;

	// @brief 小对象优化的无堆分配回调包装。
	class PropertyCallback {
	public:
		static constexpr std::size_t InlineBytes = sizeof(void*) * 4;

		PropertyCallback() = default;
		PropertyCallback(std::nullptr_t) {}
		PropertyCallback(const PropertyCallback&) = delete;
		PropertyCallback& operator=(const PropertyCallback&) = delete;

		PropertyCallback(PropertyCallback&& other) noexcept {
			MoveFrom(std::move(other));
		}

		PropertyCallback& operator=(PropertyCallback&& other) noexcept {
			if (this != &other) {
				Reset();
				MoveFrom(std::move(other));
			}
			return *this;
		}

		~PropertyCallback() {
			Reset();
		}

		template <typename Callback>
			requires (std::is_invocable_r_v<void, std::decay_t<Callback>&> && sizeof(std::decay_t<Callback>) <= InlineBytes && alignof(std::decay_t<Callback>) <= alignof(std::max_align_t))
		PropertyCallback(Callback&& callback) {
			Emplace(std::forward<Callback>(callback));
		}

		explicit operator bool() const {
			return invoke_ != nullptr;
		}

		void operator()() {
			if (invoke_) {
				invoke_(storage_);
			}
		}

		template <typename Owner>
		static PropertyCallback Bind(Owner* owner, void (Owner::*method)()) {
			return PropertyCallback([owner, method]() {
				(owner->*method)();
			});
		}

	private:
		template <typename Callback>
		void Emplace(Callback&& callback) {
			using Stored = std::decay_t<Callback>;
			new (storage_) Stored(std::forward<Callback>(callback));
			invoke_ = [](void* storage) {
				(*static_cast<Stored*>(storage))();
			};
			destroy_ = [](void* storage) {
				static_cast<Stored*>(storage)->~Stored();
			};
			move_ = [](void* source, void* destination) {
				new (destination) Stored(std::move(*static_cast<Stored*>(source)));
				static_cast<Stored*>(source)->~Stored();
			};
		}

		void MoveFrom(PropertyCallback&& other) {
			if (!other.invoke_) {
				return;
			}
			other.move_(other.storage_, storage_);
			invoke_ = other.invoke_;
			destroy_ = other.destroy_;
			move_ = other.move_;
			other.invoke_ = nullptr;
			other.destroy_ = nullptr;
			other.move_ = nullptr;
		}

		void Reset() {
			if (destroy_) {
				destroy_(storage_);
			}
			invoke_ = nullptr;
			destroy_ = nullptr;
			move_ = nullptr;
		}

		alignas(std::max_align_t) unsigned char storage_[InlineBytes]{};
		void (*invoke_)(void*) = nullptr;
		void (*destroy_)(void*) = nullptr;
		void (*move_)(void*, void*) = nullptr;
	};

	// @brief OnDirty 回调的注册令牌。
	struct PropertyCallbackToken {
		std::uint32_t id = 0;

		explicit operator bool() const {
			return id != 0;
		}
	};

	template <class X>
	inline constexpr bool IsStdVector = false;
	template <class E, class A>
	inline constexpr bool IsStdVector<std::vector<E, A>> = true;

	template <class>
	inline constexpr bool always_false_v = false;

	template <class T, bool = std::is_lvalue_reference_v<T>>
	class Property;

	// @brief 默认相等比较：要求 T 支持 operator==。
	template <class T>
	struct DefaultEqual {
		bool operator()(const T& lhs, const T& rhs) const {
			if constexpr (requires { lhs == rhs; }) {
				return lhs == rhs;
			}
			else {

				static_assert(always_false_v<T>,
					"Property<T>: T 必须支持 operator==（否则脏判定恒为 true）。"
					"请补一个自由函数 `bool operator==(const T&, const T&)`。");
				return false;
			}
		}
	};

	// @brief 小平凡类型走原子槽，其余走 RCU 快照槽。
	template <class T>
	inline constexpr bool kAtomicValueSlot = sizeof(T) <= 8
		&& std::is_trivially_copyable_v<T>
		&& std::is_copy_assignable_v<T>;

	// @brief 原子值槽：适用于 ≤8 字节平凡可拷贝类型。
	template <class T>
	struct AtomicValueSlot {

		class Lease {
		public:
			Lease() = default;
			explicit Lease(T value) noexcept : value_(value) {}

			[[nodiscard]] bool Valid() const noexcept { return true; }
			explicit operator bool() const noexcept { return true; }
			[[nodiscard]] const T& Value() const noexcept { return value_; }
			[[nodiscard]] const T& operator*() const noexcept { return value_; }
			[[nodiscard]] const T* operator->() const noexcept { return &value_; }

		private:
			T value_{};
		};

		void Store(const T& value) {
			value_.store(value, std::memory_order_relaxed);
		}

		bool Load(T& out) const {
			out = value_.load(std::memory_order_relaxed);
			return true;
		}

		T Copy() const {
			return value_.load(std::memory_order_relaxed);
		}

		Lease Take() const {
			return Lease{ value_.load(std::memory_order_relaxed) };
		}

		std::atomic<T> value_{};
	};

	// @brief 线程本地块缓存 + MPMC 批量回收，服务内部小对象分配。
	namespace blockcache {

		inline constexpr std::size_t kClassCount = 4;
		inline constexpr std::size_t kClassBytes[kClassCount] = { 32, 64, 128, 256 };
		inline constexpr std::size_t kLocalCapacity = 32;
		inline constexpr std::size_t kBatchSize = 32;

		struct BlockBatch {
			std::uint32_t count = 0;
			void* items[kBatchSize]{};
		};

		inline std::size_t ClassOf(std::size_t bytes) noexcept {
			std::size_t index = 0;
			while (index < kClassCount) {
				if (bytes <= kClassBytes[index]) {
					return index;
				}
				++index;
			}
			return kClassCount;
		}

		inline mpmc_queue<BlockBatch>& Queue(std::size_t cls) {

			static mpmc_queue<BlockBatch>* const queues = new mpmc_queue<BlockBatch>[kClassCount];
			return queues[cls];
		}

		struct LocalCache {
			void* items[kClassCount][kLocalCapacity]{};
			std::uint32_t counts[kClassCount]{};

			~LocalCache() {
				for (std::size_t cls = 0; cls < kClassCount; ++cls) {
					for (std::uint32_t index = 0; index < counts[cls]; ++index) {
						::operator delete(items[cls][index]);
					}
				}
			}
		};

		template <class Tag>
		struct LocalCacheHolder {
			static LocalCache& Get() {
				static thread_local LocalCache cache;
				return cache;
			}
		};

		inline LocalCache& Cache() {
			return LocalCacheHolder<void>::Get();
		}

		inline void* Refill(std::size_t cls) {
			while (auto batch = Queue(cls).pop()) {
				const std::uint32_t count = batch->count;
				if (count == 0) {
					continue;
				}
				void* result = batch->items[0];
				LocalCache& cache = Cache();
				for (std::uint32_t index = 1; index < count; ++index) {
					if (cache.counts[cls] < kLocalCapacity) {
						cache.items[cls][cache.counts[cls]++] = batch->items[index];
					}
					else {
						::operator delete(batch->items[index]);
					}
				}
				return result;
			}
			return ::operator new(kClassBytes[cls]);
		}

		inline void* Allocate(std::size_t bytes) {
			const std::size_t cls = ClassOf(bytes);
			if (cls == kClassCount) {
				return ::operator new(bytes);
			}
			LocalCache& cache = Cache();
			if (cache.counts[cls] != 0) {
				return cache.items[cls][--cache.counts[cls]];
			}
			return Refill(cls);
		}

		inline void Release(void* block, std::size_t bytes) noexcept {
			if (block == nullptr) {
				return;
			}
			const std::size_t cls = ClassOf(bytes);
			if (cls == kClassCount) {
				::operator delete(block);
				return;
			}
			LocalCache& cache = Cache();
			if (cache.counts[cls] < kLocalCapacity) {
				cache.items[cls][cache.counts[cls]++] = block;
				return;
			}

			BlockBatch batch;
			batch.count = static_cast<std::uint32_t>(kLocalCapacity);
			std::memcpy(batch.items, cache.items[cls], sizeof(void*) * kLocalCapacity);
			cache.counts[cls] = 0;
			Queue(cls).push(std::move(batch));
		}
	}

	// @brief 基于 blockcache 的标准分配器适配。
	template <class T>
	struct BlockAllocator {
		using value_type = T;

		BlockAllocator() = default;
		template <class U>
		BlockAllocator(const BlockAllocator<U>&) noexcept {}

		[[nodiscard]] T* allocate(std::size_t count) {
			if (count == 1 && alignof(T) <= alignof(std::max_align_t)) {
				return static_cast<T*>(blockcache::Allocate(sizeof(T)));
			}
			return static_cast<T*>(::operator new(count * sizeof(T), std::align_val_t{ alignof(T) }));
		}

		void deallocate(T* p, std::size_t count) noexcept {
			if (count == 1 && alignof(T) <= alignof(std::max_align_t)) {
				blockcache::Release(p, sizeof(T));
				return;
			}
			::operator delete(p, count * sizeof(T), std::align_val_t{ alignof(T) });
		}

		template <class U>
		bool operator==(const BlockAllocator<U>&) const noexcept {
			return true;
		}
	};

	template <class T>
	struct SnapshotNode {
		T value;
	};

	template <class T>
	inline std::atomic<long> g_snapshotNodesCreated{ 0 };

	template <class T>
	inline std::atomic<long> g_snapshotNodesAlive{ 0 };

	// @brief 快照节点的线程本地对象池与存活统计。
	template <class T>
	class SnapshotNodePool {
	public:
		static constexpr std::uint32_t kLocalCapacity = 16;

		static SnapshotNode<T>* Acquire() {
			Local& local = LocalCache();
			if (local.count == 0) [[unlikely]] {
				auto* node = ::new SnapshotNode<T>{};
				g_snapshotNodesCreated<T>.fetch_add(1, std::memory_order_relaxed);
				g_snapshotNodesAlive<T>.fetch_add(1, std::memory_order_relaxed);
				return node;
			}
			return local.items[--local.count];
		}

		static void Recycle(SnapshotNode<T>* node) noexcept {
			Local& local = LocalCache();
			if (local.count >= kLocalCapacity) {
				g_snapshotNodesAlive<T>.fetch_sub(1, std::memory_order_relaxed);
				delete node;
				return;
			}
			local.items[local.count++] = node;
		}

		[[nodiscard]] static long CreatedNodes() noexcept {
			return g_snapshotNodesCreated<T>.load(std::memory_order_relaxed);
		}

		[[nodiscard]] static long AliveNodes() noexcept {
			return g_snapshotNodesAlive<T>.load(std::memory_order_relaxed);
		}

	private:
		struct Local {
			SnapshotNode<T>* items[kLocalCapacity]{};
			std::uint32_t count = 0;

			~Local() {
				g_snapshotNodesAlive<T>.fetch_sub(static_cast<long>(count), std::memory_order_relaxed);
				for (std::uint32_t index = 0; index < count; ++index) {
					delete items[index];
				}
			}
		};

		static Local& LocalCache() {
			static thread_local Local local;
			return local;
		}
	};

	template <class T>
	struct SnapshotValueSlot;

	template <class T>
	class SnapshotLease {
	public:
		SnapshotLease() noexcept = default;
		SnapshotLease(const SnapshotLease&) = delete;
		SnapshotLease& operator=(const SnapshotLease&) = delete;
		SnapshotLease(SnapshotLease&&) noexcept = default;
		SnapshotLease& operator=(SnapshotLease&&) noexcept = default;

		[[nodiscard]] bool Valid() const noexcept { return snapshot_ != nullptr; }
		explicit operator bool() const noexcept { return snapshot_ != nullptr; }
		[[nodiscard]] const T& Value() const noexcept { return *snapshot_; }
		[[nodiscard]] const T& operator*() const noexcept { return *snapshot_; }
		[[nodiscard]] const T* operator->() const noexcept { return snapshot_.get(); }

	private:
		explicit SnapshotLease(std::shared_ptr<const T> snapshot) noexcept
			: snapshot_(std::move(snapshot)) {}

		std::shared_ptr<const T> snapshot_;

		friend struct SnapshotValueSlot<T>;
	};

	// @brief 不可变快照槽：写时发布新节点，读方持 shared_ptr 租约。
	template <class T>
	struct SnapshotValueSlot {
		using Lease = SnapshotLease<T>;

		struct Releaser {
			SnapshotNode<T>* node;

			void operator()(const T*) const noexcept {
				SnapshotNodePool<T>::Recycle(node);
			}
		};

		SnapshotValueSlot() = default;
		SnapshotValueSlot(const SnapshotValueSlot&) = delete;
		SnapshotValueSlot& operator=(const SnapshotValueSlot&) = delete;

		void Store(const T& value) {
			SnapshotNode<T>* node = SnapshotNodePool<T>::Acquire();
			node->value = value;

			std::shared_ptr<const T> next(&node->value, Releaser{ node }, BlockAllocator<const T>{});
			published_.store(std::move(next), std::memory_order_release);
		}

		Lease Take() const {
			std::shared_ptr<const T> snapshot = published_.load(std::memory_order_acquire);
			if (snapshot == nullptr) {
				return Lease{};
			}
			return Lease{ std::move(snapshot) };
		}

		bool Load(T& out) const {
			Lease lease = Take();
			if (!lease) {
				return false;
			}
			out = *lease;
			return true;
		}

		T Copy() const {
			Lease lease = Take();
			if (!lease) {
				return T{};
			}
			return *lease;
		}

		std::atomic<std::shared_ptr<const T>> published_{};
	};

	// @brief 值形态属性：宿主线程读写 + 跨线程快照读 + 脏回调/订阅派发。
	template <ValueType T>
	class Property<T, false> {
	public:
		using Compare = bool (*)(const T&, const T&);
		using ChangedCallback = std::function<void(const T&)>;
		using WriteInterceptor = std::function<bool(const T&)>;
		using Slot = std::conditional_t<kAtomicValueSlot<T>, AtomicValueSlot<T>, SnapshotValueSlot<T>>;

		static constexpr std::size_t kInlineChangedSlots = 8;
		static constexpr std::size_t kMaxChangedSubscribers = kInlineChangedSlots;

		Property() = default;

		Property(T initialValue)
			: committed_(std::move(initialValue)) {
			slot_.Store(committed_);
		}

		template <typename Callback>
			requires std::is_invocable_r_v<void, std::decay_t<Callback>&>
		Property(T initialValue, Callback&& onDirty)
			: committed_(std::move(initialValue)) {
			slot_.Store(committed_);
			AddOnDirty(std::forward<Callback>(onDirty));
		}

		template <typename Callback>
			requires std::is_invocable_r_v<void, std::decay_t<Callback>&>
		Property(T initialValue, Callback&& onDirty, Compare compare)
			: committed_(std::move(initialValue)) {
			slot_.Store(committed_);
			UseEqualComparator(compare);
			AddOnDirty(std::forward<Callback>(onDirty));
		}

		template <class U>
			requires std::constructible_from<T, std::initializer_list<U>>
		Property(std::initializer_list<U> list)
			: Property(T(list)) {
		}

		template <class U>
			requires (IsStdVector<T> && !std::constructible_from<T, std::initializer_list<U>>
				&& std::constructible_from<typename T::value_type, const U&>)
		Property(std::initializer_list<U> list)
			: Property(T(list.begin(), list.end())) {
		}

		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property> && !std::same_as<std::remove_cvref_t<U>, T>) && std::constructible_from<T, U>
		Property(U&& value)
			: Property(T(std::forward<U>(value))) {
		}

		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property>) && std::constructible_from<T, U>
		Property(U&& value, Compare compare)
			: committed_(T(std::forward<U>(value))) {
			slot_.Store(committed_);
			UseEqualComparator(compare);
		}

		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property>) && std::constructible_from<T, U>
		Property(U&& value, WriteInterceptor interceptor, Compare compare)
			: committed_(T(std::forward<U>(value))) {
			slot_.Store(committed_);
			UseEqualComparator(compare);
			SetWriteInterceptor(std::move(interceptor));
		}

		Property(const Property&) = delete;
		Property& operator=(const Property&) = delete;

		Property(Property&& other) noexcept
			: committed_(std::move(other.committed_))
			, compare_(other.compare_)
			, host_(other.host_)
			, dirty_(other.dirty_.load(std::memory_order_relaxed))
			, defaultCompare_(other.defaultCompare_)
			, cold_(std::move(other.cold_)) {
			aver::verify(!other.attached_.load(std::memory_order_acquire),
				"Property 在 attach 之后被移动：派发视图持有 this，移动会让它悬垂（R63）");
			slot_.Store(committed_);
			other.ResetToDetached();
		}

		Property& operator=(Property&&) = delete;

		~Property() {
			ChangedRegistry* registry = changed_.exchange(nullptr, std::memory_order_acq_rel);
			if (registry == nullptr) {
				return;
			}
			if (registry->alive) {
				registry->alive->Invalidate();
			}
			if (registry->queue != nullptr) {
				registry->queue->Cancel(registry->dispatchId);
			}
			ReleaseChangedRegistry(*registry);

			registry->Release();
		}

		// @brief 绑定宿主；绑定后 Get() 仅限宿主线程调用。
		void AttachHost(PropertyHost* host) {
			host_ = host;
			attached_.store(true, std::memory_order_release);

			slot_.Store(committed_);
		}

		[[nodiscard]] bool Attached() const {
			return attached_.load(std::memory_order_acquire);
		}

		// @brief 宿主线程直接读取已提交值。
		const T& Get() const {
			aver::verify(host_ == nullptr || host_->IsHostThread(),
				"Property::Get() 只能在宿主/渲染线程调用；跨线程读请用 operator T() / PeekCopy()");
			return committed_;
		}

		operator T() const {
			return PeekCopy();
		}

		// @brief 跨线程安全读取一份值拷贝。
		T PeekCopy() const {

			if (host_ != nullptr && host_->IsHostThread()) {
				return committed_;
			}

			return slot_.Copy();
		}

		using ValueLease = typename Slot::Lease;

		ValueLease PeekLease() const {
			return slot_.Take();
		}

		const T* operator->() const {
			return &Get();
		}

		// @brief 写入属性；变化时通知脏回调并派发订阅者。
		Property& operator=(const T& value) {
			Assign(value);
			return *this;
		}

		Property& operator=(T&& value) {
			Assign(std::move(value));
			return *this;
		}

		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property>) && std::constructible_from<T, U>
		Property& operator=(U&& value) {
			Assign(T(std::forward<U>(value)));
			return *this;
		}

		// @brief 基于当前值做原地修改后写回。
		template <typename Mutator>
		decltype(auto) Mutate(Mutator&& mutator) {
			T next = PeekCopy();
			if constexpr (std::is_void_v<std::invoke_result_t<Mutator, T&>>) {
				mutator(next);
				Assign(std::move(next));
				return;
			}
			else {
				auto result = mutator(next);
				Assign(std::move(next));
				return result;
			}
		}

		// @brief 强制触发一次脏通知。
		void Touch() {
			NotifyDirty();
		}

		void ChangedInvolve(ChangedCallback callback) {
			EnsureCold()->changedSync = std::move(callback);
		}

		// @brief 宿主线程静默写入：不通知脏回调也不派发。
		template <typename Value>
		void StoreSilently(Value&& value) {
			aver::verify(host_ == nullptr || host_->IsHostThread(),
				"Property::StoreSilently() 只能在宿主/渲染线程调用");
			committed_ = std::forward<Value>(value);
			slot_.Store(committed_);
		}

		// @brief 宿主线程静默原地修改。
		template <typename Mutator>
		void MutateSilently(Mutator&& mutator) {
			aver::verify(host_ == nullptr || host_->IsHostThread(),
				"Property::MutateSilently() 只能在宿主/渲染线程调用");
			mutator(committed_);
			slot_.Store(committed_);
		}

		// @brief 订阅变化；返回 RAII 连接，析构自动断开。
		template <typename Callback>
			requires (std::is_invocable_v<std::decay_t<Callback>&, const T&>
				|| std::is_invocable_v<std::decay_t<Callback>&>)
		Connection OnChanged(Callback&& callback) {
			return AddChangedSubscriber(nullptr, MakeChangedCallback(std::forward<Callback>(callback)));
		}

		// @brief 带生命周期令牌的订阅：令牌失效后停止回调。
		template <typename Callback>
			requires (std::is_invocable_v<std::decay_t<Callback>&, const T&>
				|| std::is_invocable_v<std::decay_t<Callback>&>)
		Connection OnChanged(LifetimeToken& lifetime, Callback&& callback) {
			return AddChangedSubscriber(lifetime.State(), MakeChangedCallback(std::forward<Callback>(callback)));
		}

		// @brief 替换全部脏回调并注册新的 onDirty 回调。
		template <typename Callback>
			requires std::is_invocable_r_v<void, std::decay_t<Callback>&>
		PropertyCallbackToken BindOnDirty(Callback&& onDirty) {
			ClearCallbacks();
			return AddOnDirty(std::forward<Callback>(onDirty));
		}

		// @brief 追加一个 onDirty 回调。
		template <typename Callback>
			requires std::is_invocable_r_v<void, std::decay_t<Callback>&>
		PropertyCallbackToken AddOnDirty(Callback&& onDirty) {
			PropertyCallback callback(std::forward<Callback>(onDirty));
			if (!callback) {
				return {};
			}
			Cold& cold = *EnsureCold();
			PropertyCallbackToken token{ cold.nextCallbackId++ };
			if (!cold.primaryCallback) {
				cold.primaryCallback = std::move(callback);
				cold.primaryCallbackId = token.id;
				return token;
			}
			auto node = std::make_unique<CallbackNode>();
			node->token = token;
			node->callback = std::move(callback);
			node->next = std::move(cold.extraCallbacks);
			cold.extraCallbacks = std::move(node);
			return token;
		}

		// @brief 移除指定 onDirty 回调。
		bool RemoveOnDirty(PropertyCallbackToken token) {
			if (!token || cold_ == nullptr) {
				return false;
			}
			Cold& cold = *cold_;
			if (cold.primaryCallbackId == token.id) {
				cold.primaryCallback = {};
				cold.primaryCallbackId = 0;
				if (cold.extraCallbacks) {
					cold.primaryCallback = std::move(cold.extraCallbacks->callback);
					cold.primaryCallbackId = cold.extraCallbacks->token.id;
					cold.extraCallbacks = std::move(cold.extraCallbacks->next);
				}
				return true;
			}
			auto* link = &cold.extraCallbacks;
			while (*link) {
				if ((*link)->token.id == token.id) {
					*link = std::move((*link)->next);
					return true;
				}
				link = &((*link)->next);
			}
			return false;
		}

		void SetWriteInterceptor(WriteInterceptor interceptor) {
			if (!interceptor) {
				if (cold_ != nullptr) {
					cold_->interceptor = nullptr;
				}
				return;
			}
			EnsureCold()->interceptor = std::move(interceptor);
		}

		[[nodiscard]] bool HasWriteInterceptor() const {
			return cold_ != nullptr && static_cast<bool>(cold_->interceptor);
		}

		void UseEqualComparator(Compare compare) {
			compare_ = compare;
			defaultCompare_ = false;
		}

		[[nodiscard]] std::uint64_t RejectedCount() const {
			const ChangedRegistry* registry = registry_.load(std::memory_order_acquire);
			return registry != nullptr ? registry->rejected.load(std::memory_order_relaxed) : 0;
		}

		[[nodiscard]] std::size_t ChangedSubscriberCount() const {
			const ChangedRegistry* registry = changed_.load(std::memory_order_acquire);
			if (registry == nullptr) {
				return 0;
			}
			const ChangedTable* table = registry->table.load(std::memory_order_acquire);
			if (table == nullptr) {
				return 0;
			}
			const std::size_t size = table->Size();
			std::size_t count = 0;
			for (std::size_t index = 0; index < size; ++index) {
				const ChangedEntry& entry = table->Entries()[index];
				if (entry.token && entry.token->Active()) {
					++count;
				}
			}
			return count;
		}

		[[nodiscard]] std::size_t InlineChangedCount() const {
			return std::min(ChangedSubscriberCount(), kInlineChangedSlots);
		}

		[[nodiscard]] std::size_t OverflowChangedCount() const {
			const std::size_t total = ChangedSubscriberCount();
			return total > kInlineChangedSlots ? total - kInlineChangedSlots : 0;
		}

		[[nodiscard]] static std::uint64_t ChangedSlotHeapAllocations() {
			return ChangedSlotHeapAllocationCount();
		}

		[[nodiscard]] bool ForeignWriterSeen() const {
			return foreignWriter_.load(std::memory_order_acquire);
		}

	private:
		struct CallbackNode {
			PropertyCallbackToken token{};
			PropertyCallback callback{};
			std::unique_ptr<CallbackNode> next{};
		};

		struct Cold {
			ChangedCallback changedSync;
			WriteInterceptor interceptor;
			PropertyCallback primaryCallback{};
			std::uint32_t primaryCallbackId = 0;
			std::uint32_t nextCallbackId = 1;
			std::unique_ptr<CallbackNode> extraCallbacks;

			void Reset() {
				changedSync = {};
				interceptor = {};
				primaryCallback = {};
				primaryCallbackId = 0;
				nextCallbackId = 1;
				extraCallbacks.reset();
			}
		};

		struct ColdPool {
			std::vector<Cold*> free;
			~ColdPool() {
				for (Cold* cold : free) {
					delete cold;
				}
			}
		};

		static ColdPool& LocalColdPool() {
			static thread_local ColdPool pool;
			return pool;
		}

		struct ColdRecycler {
			void operator()(Cold* cold) const noexcept {
				if (cold == nullptr) {
					return;
				}
				cold->Reset();
				ColdPool& pool = LocalColdPool();
				if (pool.free.size() < 64) {
					pool.free.push_back(cold);
				}
				else {
					delete cold;
				}
			}
		};

		using ColdPtr = std::unique_ptr<Cold, ColdRecycler>;

		Cold* EnsureCold() {
			if (cold_ == nullptr) {
				ColdPool& pool = LocalColdPool();
				Cold* cold = nullptr;
				if (!pool.free.empty()) {
					cold = pool.free.back();
					pool.free.pop_back();
				}
				else {
					cold = new Cold();
				}
				cold_ = ColdPtr(cold);
			}
			return cold_.get();
		}

		void ResetToDetached() {
			committed_ = T{};
			slot_.Store(committed_);
			host_ = nullptr;
			attached_.store(false, std::memory_order_release);
			cold_.reset();
		}

		void NotifyDirty() {
			Cold* cold = cold_.get();
			if (cold == nullptr) {
				return;
			}
			if (cold->primaryCallback) {
				cold->primaryCallback();
			}
			for (auto* node = cold->extraCallbacks.get(); node; node = node->next.get()) {
				if (node->callback) {
					node->callback();
				}
			}
		}

		void ClearCallbacks() {
			Cold* cold = cold_.get();
			if (cold == nullptr) {
				return;
			}
			cold->primaryCallback = {};
			cold->primaryCallbackId = 0;
			cold->extraCallbacks.reset();
		}

		[[nodiscard]] bool Equal(const T& lhs, const T& rhs) const {
			if (defaultCompare_) [[likely]] {
				return DefaultEqual<T>{}(lhs, rhs);
			}
			return compare_(lhs, rhs);
		}

		template <typename Value>
		void Assign(Value&& value) {

			Cold* cold = cold_.get();
			if (cold != nullptr && cold->interceptor && cold->interceptor(value)) {
				return;
			}

			if constexpr (std::is_same_v<std::remove_cvref_t<Value>, T>) {
				const bool hostThread = host_ == nullptr || host_->IsHostThread();
				if (!hostThread) [[unlikely]] {
					AssignCrossThread(value, cold);
					return;
				}
				if (Equal(committed_, value)) {
					return;
				}
				slot_.Store(value);
				committed_ = std::forward<Value>(value);
			}
			else {
				T typed(std::forward<Value>(value));
				const bool hostThread = host_ == nullptr || host_->IsHostThread();
				if (!hostThread) [[unlikely]] {
					AssignCrossThread(typed, cold);
					return;
				}
				if (Equal(committed_, typed)) {
					return;
				}
				slot_.Store(typed);
				committed_ = std::move(typed);
			}

			NotifyDirty();
			if (cold != nullptr && cold->changedSync) {
				cold->changedSync(committed_);
			}
			if (hasSubscribers_.load(std::memory_order_relaxed)) {
				PublishChangedSlow();
			}
		}

		void AssignCrossThread(const T& typed, Cold* cold) {
			foreignWriter_.store(true, std::memory_order_release);
			slot_.Store(typed);
			dirty_.store(true, std::memory_order_release);
			if (host_ != nullptr) {
				host_->RequestFrame();
			}

			if (!Equal(committed_, typed)) {
				NotifyDirty();
			}
			if (cold != nullptr && cold->changedSync) {
				cold->changedSync(typed);
			}
			if (hasSubscribers_.load(std::memory_order_relaxed)) {
				PublishChangedSlow();
			}
		}

	public:

		// @brief 宿主帧末提交跨线程写入的待处理值。
		bool CommitPending() {
			if (!dirty_.exchange(false, std::memory_order_acq_rel)) {
				return false;
			}
			T value = committed_;
			if (!slot_.Load(value)) {
				dirty_.store(true, std::memory_order_release);
				return false;
			}
			if (Equal(committed_, value)) {
				return false;
			}
			committed_ = std::move(value);
			NotifyDirty();
			if (hasSubscribers_.load(std::memory_order_relaxed)) {
				PublishChangedSlow();
			}
			return true;
		}

	private:
		template <typename Callback>
		static ChangedCallback MakeChangedCallback(Callback&& callback) {
			if constexpr (std::is_invocable_v<std::decay_t<Callback>&, const T&>) {
				return ChangedCallback(std::forward<Callback>(callback));
			}
			else {
				return ChangedCallback([fn = std::decay_t<Callback>(std::forward<Callback>(callback))](const T&) mutable {
					fn();
				});
			}
		}

		struct ChangedEntry {
			std::shared_ptr<ConnectionToken> token;
			ChangedCallback callback;

			bool hasLifetime = false;
		};

		struct alignas(ChangedEntry) ChangedTable {
			std::atomic<std::size_t> count{ 0 };
			std::size_t capacity = 0;
			bool owned = false;

			ChangedTable* nextRetired = nullptr;

			[[nodiscard]] std::size_t Size() const {
				return count.load(std::memory_order_acquire);
			}

			[[nodiscard]] ChangedEntry* Entries() {
				return reinterpret_cast<ChangedEntry*>(this + 1);
			}

			[[nodiscard]] const ChangedEntry* Entries() const {
				return reinterpret_cast<const ChangedEntry*>(this + 1);
			}
		};

		static ChangedTable* CreateChangedTable(std::size_t capacity) {
			const std::size_t bytes = sizeof(ChangedTable) + capacity * sizeof(ChangedEntry);

			void* raw = blockcache::Allocate(bytes);
			ChangedTable* table = ::new (raw) ChangedTable{};
			table->capacity = capacity;
			table->owned = true;
			return table;
		}

		static void DestroyChangedTable(ChangedTable* table) noexcept {
			if (table == nullptr || !table->owned) {
				return;
			}
			const std::size_t size = table->Size();
			ChangedEntry* entries = table->Entries();
			for (std::size_t index = 0; index < size; ++index) {
				entries[index].~ChangedEntry();
			}
			const std::size_t bytes = sizeof(ChangedTable) + table->capacity * sizeof(ChangedEntry);
			table->~ChangedTable();
			blockcache::Release(table, bytes);
		}

		static ChangedEntry& AppendChangedEntry(ChangedTable* table, std::size_t index, ChangedEntry&& entry) {
			return *::new (static_cast<void*>(table->Entries() + index)) ChangedEntry(std::move(entry));
		}

		static ChangedEntry& CopyChangedEntry(ChangedTable* table, std::size_t index, const ChangedEntry& entry) {
			return *::new (static_cast<void*>(table->Entries() + index)) ChangedEntry(entry);
		}

		static ChangedTable& EmptyChangedTable() {
			static ChangedTable empty;
			return empty;
		}

		// @brief 订阅表与派发注册中心：RCU 替换 + 延迟回收。
		struct ChangedRegistry {

			std::atomic<int> refs{ 1 };

			std::mutex mutex;

			std::atomic<ChangedTable*> table{ nullptr };

			ChangedTable* retiredHead = nullptr;
			std::atomic<std::uint64_t> rejected{ 0 };

			std::size_t liveCount = 0;
			std::size_t staleCount = 0;

			std::atomic<Property*> owner{ nullptr };
			PropertyChangeQueue* queue = nullptr;
			std::uint64_t dispatchId = 0;
			std::shared_ptr<LifetimeState> alive;
			std::shared_ptr<std::atomic<bool>> queued;
			std::atomic<bool>* advertised = nullptr;

			[[nodiscard]] bool Acquire() noexcept {
				return refs.fetch_add(1, std::memory_order_acq_rel) > 0;
			}

			void Release() noexcept {
				if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
					while (retiredHead != nullptr) {
						ChangedTable* candidate = retiredHead;
						retiredHead = candidate->nextRetired;
						Property::DestroyChangedTable(candidate);
					}
					this->~ChangedRegistry();
					blockcache::Release(this, sizeof(ChangedRegistry));
				}
			}

			void Retire(ChangedTable* table) noexcept {
				table->nextRetired = retiredHead;
				retiredHead = table;
			}

			void CompactLocked() {
				const ChangedTable* current = table.load(std::memory_order_acquire);
				const std::size_t size = current != nullptr ? current->Size() : 0;

				std::size_t kept = 0;
				for (std::size_t index = 0; index < size; ++index) {
					const ChangedEntry& entry = current->Entries()[index];
					if (entry.token && entry.token->Active()) {
						++kept;
					}
				}
				if (kept == 0) {

					for (std::size_t index = 0; index < size; ++index) {
						const ChangedEntry& entry = current->Entries()[index];
						if (entry.token) {
							entry.token->inTable = false;
						}
					}
					if (advertised != nullptr) {
						advertised->store(false, std::memory_order_release);
					}
					table.store(&Property::EmptyChangedTable(), std::memory_order_release);
					liveCount = 0;
					staleCount = 0;
					return;
				}

				ChangedTable* next = CreateChangedTable(kept);
				std::size_t out = 0;
				for (std::size_t index = 0; index < size; ++index) {
					const ChangedEntry& entry = current->Entries()[index];
					if (entry.token && entry.token->Active()) {
						CopyChangedEntry(next, out, entry);
						++out;
					}
					else if (entry.token) {

						entry.token->inTable = false;
					}
				}
				next->count.store(out, std::memory_order_release);
				Retire(next);
				table.store(next, std::memory_order_release);
				liveCount = out;
				staleCount = 0;
			}

			void RemoveSubscriber(ConnectionToken* who) {
				if (who == nullptr) {
					return;
				}
				std::lock_guard<std::mutex> guard(mutex);

				if (!who->inTable) {
					return;
				}
				who->inTable = false;
				if (liveCount > 0) {
					--liveCount;
				}
				++staleCount;

				if (liveCount == 0) {

					CompactLocked();
					return;
				}

				const ChangedTable* current = table.load(std::memory_order_acquire);
				const std::size_t size = current != nullptr ? current->Size() : 0;
				if (staleCount >= 4 && staleCount * 2 >= size) {
					CompactLocked();
				}
			}
		};

		static std::mutex& RegistryCreateMutex() {
			static std::mutex mutex;
			return mutex;
		}

		ChangedRegistry* EnsureChangedRegistry() {
			ChangedRegistry* registry = changed_.load(std::memory_order_acquire);
			if (registry != nullptr) {
				return registry;
			}
			std::lock_guard<std::mutex> guard(RegistryCreateMutex());
			registry = changed_.load(std::memory_order_acquire);
			if (registry != nullptr) {
				return registry;
			}

			void* raw = blockcache::Allocate(sizeof(ChangedRegistry));
			auto* fresh = ::new (raw) ChangedRegistry{};
			fresh->table.store(&Property::EmptyChangedTable(), std::memory_order_relaxed);
			fresh->dispatchId = NextPropertyDispatchId().fetch_add(1, std::memory_order_relaxed);

			fresh->alive = std::allocate_shared<LifetimeState>(BlockAllocator<LifetimeState>{});

			fresh->queued = std::shared_ptr<std::atomic<bool>>(fresh->alive, &fresh->alive->queued);
			fresh->owner.store(this, std::memory_order_release);
			fresh->advertised = &hasSubscribers_;
			PropertyChangeQueue* queue = CurrentPropertyDispatchQueue();
			if (queue == nullptr) {
				queue = DefaultPropertyDispatchQueue();
			}
			fresh->queue = queue;
			changed_.store(fresh, std::memory_order_release);
			registry_.store(fresh, std::memory_order_release);
			return fresh;
		}

		static void ReleaseChangedSlot(void* context, ConnectionToken* token) {
			static_cast<ChangedRegistry*>(context)->RemoveSubscriber(token);
		}

		Connection AddChangedSubscriber(std::shared_ptr<LifetimeState> lifetime,
			ChangedCallback callback) {
			if (!callback) {
				return {};
			}

			auto token = std::allocate_shared<ConnectionToken>(BlockAllocator<ConnectionToken>{});
			token->lifetime = std::move(lifetime);
			const bool hasLifetime = token->lifetime != nullptr;

			ChangedRegistry* const registry = EnsureChangedRegistry();

			{
				std::lock_guard<std::mutex> guard(registry->mutex);
				ChangedTable* current = registry->table.load(std::memory_order_acquire);
				const std::size_t size = current != nullptr ? current->Size() : 0;

				if (registry->liveCount >= kInlineChangedSlots) {
					NoteChangedSlotHeapAllocation();
				}

				if (current != nullptr && current->capacity > size) {
					AppendChangedEntry(current, size, ChangedEntry{ token, std::move(callback), hasLifetime });
					current->count.store(size + 1, std::memory_order_release);

					++registry->liveCount;
					token->inTable = true;
				}
				else {

				const std::size_t liveNow = registry->liveCount;
				const std::size_t capacity = liveNow == 0 ? 2 : liveNow * 2;
					ChangedTable* next = CreateChangedTable(capacity);
					std::size_t live = 0;
					for (std::size_t index = 0; index < size; ++index) {
						const ChangedEntry& entry = current->Entries()[index];
						if (entry.token && entry.token->Active()) {
							CopyChangedEntry(next, live, entry);
							++live;
						}
						else if (entry.token) {
							entry.token->inTable = false;
						}
					}
					AppendChangedEntry(next, live, ChangedEntry{ token, std::move(callback), hasLifetime });
					next->count.store(live + 1, std::memory_order_release);
					registry->Retire(next);
					registry->table.store(next, std::memory_order_release);
					registry->liveCount = live + 1;
					registry->staleCount = 0;
					token->inTable = true;
				}

				hasSubscribers_.store(true, std::memory_order_release);
			}

			token->onDisconnect = &Property::ReleaseChangedSlot;
			token->onDisconnectContext = registry;
			token->hookArmed.store(true, std::memory_order_release);

			return Connection(Subscription(std::move(token)));
		}

		void PublishChangedSlow() {

			ChangedRegistry* registry = registry_.load(std::memory_order_acquire);
			if (registry == nullptr) {
				return;
			}

			if (registry->queue == nullptr || PropertyImmediateDispatchEnabled()) {
				DispatchChanged();
				return;
			}

			if (registry->queued->exchange(true, std::memory_order_acq_rel)) {
				return;
			}

			PropertyDispatchItem view;
			view.context = this;
			view.dispatch = &DispatchChangedThunk;
			view.alive = registry->alive;
			if (!registry->queue->Post(view, registry->dispatchId, registry->queued)) {
				registry->queued->store(false, std::memory_order_release);
				view.DispatchNow();
			}
		}

		static void DispatchChangedThunk(void* context) {
			static_cast<Property*>(context)->DispatchChanged();
		}

		void DispatchChanged() {

			ChangedRegistry* registry = changed_.load(std::memory_order_acquire);
			if (registry == nullptr || !registry->Acquire()) {
				return;
			}
			struct Guard {
				ChangedRegistry* registry;
				~Guard() { registry->Release(); }
			} guard{ registry };

			if (registry->alive && !registry->alive->Active()) {
				return;
			}
			const ChangedTable* table = registry->table.load(std::memory_order_acquire);
			if (table == nullptr || table->Size() == 0) {
				return;
			}

			const std::size_t size = table->Size();

			if constexpr (kAtomicValueSlot<T>) {
				const T value = committed_;
				for (std::size_t index = 0; index < size; ++index) {
					const ChangedEntry& entry = table->Entries()[index];
					if (!entry.token) {
						continue;
					}
					InvokeIfActive(*entry.token, [&] { entry.callback(value); });
				}
			}
			else {
				const typename Slot::Lease lease = slot_.Take();
				if (!lease) {
					return;
				}
				for (std::size_t index = 0; index < size; ++index) {
					const ChangedEntry& entry = table->Entries()[index];
					if (!entry.token) {
						continue;
					}

					InvokeIfActive(*entry.token, [&] { entry.callback(*lease); });
				}
			}
		}

		void ReleaseChangedRegistry(ChangedRegistry& registry) {
			registry.owner.store(nullptr, std::memory_order_release);
			std::lock_guard<std::mutex> guard(registry.mutex);
			const ChangedTable* table = registry.table.load(std::memory_order_acquire);
			if (table != nullptr) {

				const std::size_t size = table->Size();
				for (std::size_t index = 0; index < size; ++index) {
					if (table->Entries()[index].token) {
						table->Entries()[index].token->DetachHook();
					}
				}
			}
			registry.table.store(nullptr, std::memory_order_release);

		}

		static bool DefaultCompare(const T& lhs, const T& rhs) {
			return DefaultEqual<T>{}(lhs, rhs);
		}

		Slot slot_{};
		T committed_{};
		Compare compare_ = &Property::DefaultCompare;
		PropertyHost* host_ = nullptr;
		std::atomic<bool> dirty_{ false };
		std::atomic<bool> attached_{ false };
		std::atomic<bool> foreignWriter_{ false };
		bool defaultCompare_ = true;

		std::atomic<bool> hasSubscribers_{ false };
		std::atomic<ChangedRegistry*> registry_{ nullptr };

		std::atomic<ChangedRegistry*> changed_{ nullptr };
		ColdPtr cold_{};
	};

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

	template <ValueType T>
	[[nodiscard]] bool operator==(const Property<T>& lhs, const T& rhs) {
		return static_cast<T>(lhs) == rhs;
	}

	template <ValueType T>
	[[nodiscard]] bool operator==(const T& lhs, const Property<T>& rhs) {
		return lhs == static_cast<T>(rhs);
	}

	template <ValueType T>
	[[nodiscard]] bool operator!=(const Property<T>& lhs, const T& rhs) {
		return !(lhs == rhs);
	}

	template <ValueType T>
	[[nodiscard]] bool operator!=(const T& lhs, const Property<T>& rhs) {
		return !(lhs == rhs);
	}

	[[nodiscard]] inline bool operator==(const Property<std::wstring&>& lhs, const wchar_t* rhs) {
		return static_cast<std::wstring>(lhs) == (rhs ? rhs : L"");
	}

	[[nodiscard]] inline bool operator==(const wchar_t* lhs, const Property<std::wstring&>& rhs) {
		return (lhs ? lhs : L"") == static_cast<std::wstring>(rhs);
	}

	[[nodiscard]] inline bool operator!=(const Property<std::wstring&>& lhs, const wchar_t* rhs) {
		return !(lhs == rhs);
	}

	[[nodiscard]] inline bool operator!=(const wchar_t* lhs, const Property<std::wstring&>& rhs) {
		return !(lhs == rhs);
	}

	[[nodiscard]] inline bool operator==(const Property<std::wstring>& lhs, const wchar_t* rhs) {
		return static_cast<std::wstring>(lhs) == (rhs ? rhs : L"");
	}

	[[nodiscard]] inline bool operator==(const wchar_t* lhs, const Property<std::wstring>& rhs) {
		return (lhs ? lhs : L"") == static_cast<std::wstring>(rhs);
	}

	[[nodiscard]] inline bool operator!=(const Property<std::wstring>& lhs, const wchar_t* rhs) {
		return !(lhs == rhs);
	}

	[[nodiscard]] inline bool operator!=(const wchar_t* lhs, const Property<std::wstring>& rhs) {
		return !(lhs == rhs);
	}

	namespace property {

		// @brief 开启批量更新，抑制重复帧请求。
		inline void BatchBegin() {
			g_propertyBatchPending.store(true, std::memory_order_release);

			while (g_propertyCommitActive.load(std::memory_order_acquire)) {
				std::this_thread::yield();
			}
			g_propertyBatchDepth.fetch_add(1, std::memory_order_acq_rel);
		}

		// @brief 结束批量更新，必要时请求一帧。
		inline void BatchEnd() {
			const int depth = g_propertyBatchDepth.fetch_sub(1, std::memory_order_acq_rel) - 1;
			if (depth <= 0) {
				g_propertyBatchPending.store(false, std::memory_order_release);
				if (g_propertyBatchRequestFrame) {
					g_propertyBatchRequestFrame();
				}
			}
		}

		// @brief 批量执行一组属性更新。
		template <class Fn>
		void all(Fn&& fn) {
			BatchBegin();
			try {
				fn();
			}
			catch (...) {
				BatchEnd();
				throw;
			}
			BatchEnd();
		}

	}

}

namespace std {

	template <>
	struct formatter<common::Property<std::wstring&>, wchar_t> {
		constexpr auto parse(std::basic_format_parse_context<wchar_t>& context) {
			return context.begin();
		}

		auto format(const common::Property<std::wstring&>& value, std::wformat_context& context) const {
			return std::format_to(context.out(), L"{}", static_cast<std::wstring>(value));
		}
	};

	template <>
	struct formatter<common::Property<std::wstring>, wchar_t> {
		constexpr auto parse(std::basic_format_parse_context<wchar_t>& context) {
			return context.begin();
		}

		auto format(const common::Property<std::wstring>& value, std::wformat_context& context) const {
			return std::format_to(context.out(), L"{}", static_cast<std::wstring>(value));
		}
	};

}
