// @brief utils.property —— 跨线程响应式属性：值/引用视图、订阅派发与帧合并。
export module utils.property;

import std;

import utils.aver;
import utils.primitives;

namespace common {

	namespace detail {
		struct PropertyAccess;
	}

	// @brief 属性模板主声明：引用视图形态与值形态都在本模块定义并随主模板导出。
	export template <class T, bool = std::is_lvalue_reference_v<T>>
	class Property;

	// @brief 引用视图形态：包装 getter/setter，可带写拦截与变更回调（如 thread_pool::thread_count）。
	template <class T>
	class Property<T&, true> {
	public:
		using Getter = std::function<T()>;
		using Setter = std::function<void(const T&)>;
		using WriteInterceptor = std::function<bool(const T&)>;
		using ChangedCallback = std::function<void(const T&)>;

		friend struct detail::PropertyAccess;

		Property() = default;

		explicit Property(Getter getter)
			: getter_(std::move(getter)) {
		}

		Property(Getter getter, Setter setter)
			: getter_(std::move(getter)), setter_(std::move(setter)) {
		}

		Property(const Property&) = delete;
		Property& operator=(const Property&) = delete;
		Property(Property&&) = default;
		Property& operator=(Property&&) = default;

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

	export template <class T>
	[[nodiscard]] bool operator==(const Property<T&>& lhs, const T& rhs) {
		return static_cast<T>(lhs) == rhs;
	}

	export template <class T>
	[[nodiscard]] bool operator==(const T& lhs, const Property<T&>& rhs) {
		return lhs == static_cast<T>(rhs);
	}

	export template <class T>
	[[nodiscard]] bool operator!=(const Property<T&>& lhs, const T& rhs) {
		return !(lhs == rhs);
	}

	export template <class T>
	[[nodiscard]] bool operator!=(const T& lhs, const Property<T&>& rhs) {
		return !(lhs == rhs);
	}

	// @brief 值形态属性的约束：T 不能是引用。
	template <class T>
	concept ValueType = !std::is_reference_v<T>;

	struct LifetimeState;

	namespace blockcache {
		inline void* Allocate(std::size_t bytes);
		inline void Release(void* block, std::size_t bytes) noexcept;
	}

	inline thread_local LifetimeState* t_currentLifetime = nullptr;

	// @brief 生命周期状态：失效后阻止在途回调继续执行。
	struct LifetimeState {
		std::atomic<bool> active{ true };
		std::atomic<int> inFlight{ 0 };

		[[nodiscard]] bool Active() const {
			return active.load(std::memory_order_acquire);
		}

		void Invalidate() {
			active.store(false, std::memory_order_release);
			// 当前线程若正处在同一状态的某个回调里，inFlight 含自身 1；等其余在途回调退出即可。
			const int self = (t_currentLifetime == this) ? 1 : 0;
			for (;;) {
				const int count = inFlight.load(std::memory_order_acquire);
				if (count <= self) {
					return;
				}
				inFlight.wait(count, std::memory_order_acquire);
			}
		}
	};

	inline std::atomic<std::uint64_t>& ChangedSlotHeapAllocationCounter() {
		static std::atomic<std::uint64_t> counter{ 0 };
		return counter;
	}

	inline std::uint64_t ChangedSlotHeapAllocationCount() {
		return ChangedSlotHeapAllocationCounter().load(std::memory_order_relaxed);
	}

	inline void NoteChangedSlotHeapAllocation() {
		ChangedSlotHeapAllocationCounter().fetch_add(1, std::memory_order_relaxed);
	}

	// @brief 侵入式引用计数基类：供订阅注册中心跨线程无锁持有与释放。
	struct RegistryBase {
		std::atomic<std::size_t> refs{ 1 };

		RegistryBase() = default;
		virtual ~RegistryBase() = default;
		RegistryBase(const RegistryBase&) = delete;
		RegistryBase& operator=(const RegistryBase&) = delete;

		void Retain() noexcept {
			refs.fetch_add(1, std::memory_order_relaxed);
		}

		void Release() noexcept {
			if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
				delete this;
			}
		}
	};

	// @brief 注册中心引用句柄：复制/赋值自动增减侵入式计数。
	class RegistryHandle {
	public:
		RegistryHandle() noexcept = default;
		RegistryHandle(std::nullptr_t) noexcept {}

		explicit RegistryHandle(RegistryBase* ptr) noexcept : ptr_(ptr) {
			if (ptr_ != nullptr) {
				ptr_->Retain();
			}
		}

		RegistryHandle(const RegistryHandle& other) noexcept : ptr_(other.ptr_) {
			if (ptr_ != nullptr) {
				ptr_->Retain();
			}
		}

		RegistryHandle(RegistryHandle&& other) noexcept
			: ptr_(std::exchange(other.ptr_, nullptr)) {}

		RegistryHandle& operator=(const RegistryHandle& other) noexcept {
			if (this != &other) {
				reset(other.ptr_);
			}
			return *this;
		}

		RegistryHandle& operator=(RegistryHandle&& other) noexcept {
			if (this != &other) {
				reset();
				ptr_ = std::exchange(other.ptr_, nullptr);
			}
			return *this;
		}

		RegistryHandle& operator=(RegistryBase* ptr) noexcept {
			reset(ptr);
			return *this;
		}

		~RegistryHandle() {
			reset();
		}

		void reset(RegistryBase* ptr = nullptr) noexcept {
			RegistryBase* previous = std::exchange(ptr_, nullptr);
			if (ptr != nullptr) {
				ptr->Retain();
			}
			if (previous != nullptr) {
				previous->Release();
			}
		}

		[[nodiscard]] RegistryBase* get() const noexcept { return ptr_; }
		[[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }

	private:
		RegistryBase* ptr_ = nullptr;
	};

	// @brief 订阅令牌：记录激活状态、生命周期与断开钩子。
	struct ConnectionToken {
		std::atomic<bool> active{ true };

		std::shared_ptr<LifetimeState> lifetime;

		void (*onDisconnect)(void*, ConnectionToken*) = nullptr;
		void* onDisconnectContext = nullptr;
		RegistryHandle registryKeepAlive;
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
			// onDisconnect / onDisconnectContext 只在武装前写一次，之后只读，消除与 DetachHook 的数据竞争。
			void (*hook)(void*, ConnectionToken*) = onDisconnect;
			void* context = onDisconnectContext;
			if (hook != nullptr) {
				hook(context, this);
			}
			registryKeepAlive.reset();
		}

		void DetachHook() {
			if (!hookArmed.exchange(false, std::memory_order_acq_rel)) {
				return;
			}
			active.store(false, std::memory_order_release);
			registryKeepAlive.reset();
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
				state_->inFlight.notify_all();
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
		RegistryHandle keepAlive;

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
				node->~CancelNode();
				blockcache::Release(node, sizeof(CancelNode));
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
			void* raw = blockcache::Allocate(sizeof(CancelNode));
			CancelNode* node = ::new (raw) CancelNode{};
			node->id = id;
			node->next = cancelHead_.load(std::memory_order_relaxed);
			while (!cancelHead_.compare_exchange_weak(node->next, node,
				std::memory_order_release, std::memory_order_relaxed)) {
			}
			canceled_.fetch_add(1, std::memory_order_relaxed);
		}

		// @brief 排空当前帧已入队的派发项；只允许单消费者线程调用。
		std::size_t Drain() {
			bool expected = false;
			aver::verify(draining_.compare_exchange_strong(expected, true,
				std::memory_order_acq_rel, std::memory_order_acquire),
				"PropertyChangeQueue::Drain 只允许单消费者调用");
			struct DrainGuard {
				std::atomic<bool>& flag;
				~DrainGuard() { flag.store(false, std::memory_order_release); }
			} guard{ draining_ };

			// 取消节点从无锁栈取出；异常中途退出时保留 canceledIds_ 供下次继续跳过。
			CancelNode* node = cancelHead_.exchange(nullptr, std::memory_order_acq_rel);
			while (node != nullptr) {
				canceledIds_.push_back(node->id);
				CancelNode* next = node->next;
				node->~CancelNode();
				blockcache::Release(node, sizeof(CancelNode));
				node = next;
			}
			if (!canceledIds_.empty()) {
				std::sort(canceledIds_.begin(), canceledIds_.end());
				canceledIds_.erase(std::unique(canceledIds_.begin(), canceledIds_.end()), canceledIds_.end());
			}

			const std::size_t frameEnd = enqueuePos_.load(std::memory_order_acquire);
			std::size_t drained = 0;
			Pending item;
			while (drained < kCapacity
				&& dequeuePos_.load(std::memory_order_relaxed) < frameEnd
				&& TryPop(item)) {
				if (!canceledIds_.empty()
					&& std::binary_search(canceledIds_.begin(), canceledIds_.end(), item.id)) {
					if (item.queued) {
						item.queued->store(false, std::memory_order_release);
					}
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
			canceledIds_.clear();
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
		alignas(64) std::atomic<bool> draining_{ false };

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

	// @brief 批量状态：低位深度，最高位表示存在未结束的批量作用域（pending）。
	inline std::atomic<std::uint32_t> g_propertyBatchState{ 0 };
	inline constexpr std::uint32_t kPropertyBatchPendingBit = 1u << 31;
	inline constexpr std::uint32_t kPropertyBatchDepthMask = kPropertyBatchPendingBit - 1;
	inline std::atomic<bool> g_propertyCommitActive{ false };

	struct PropertyBatchDepthView {
		[[nodiscard]] std::uint32_t load(std::memory_order = std::memory_order_seq_cst) const noexcept {
			return g_propertyBatchState.load(std::memory_order_acquire) & kPropertyBatchDepthMask;
		}
		[[nodiscard]] operator std::uint32_t() const noexcept { return load(); }
	};

	struct PropertyBatchPendingView {
		[[nodiscard]] bool load(std::memory_order = std::memory_order_seq_cst) const noexcept {
			return (g_propertyBatchState.load(std::memory_order_acquire) & kPropertyBatchPendingBit) != 0;
		}
		[[nodiscard]] operator bool() const noexcept { return load(); }
	};

	inline PropertyBatchDepthView g_propertyBatchDepth;
	inline PropertyBatchPendingView g_propertyBatchPending;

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
			requires (std::is_invocable_r_v<void, std::decay_t<Callback>&> && sizeof(std::decay_t<Callback>) <= InlineBytes && alignof(std::decay_t<Callback>) <= alignof(std::max_align_t) && std::is_nothrow_move_constructible_v<std::decay_t<Callback>>)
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

		inline thread_local bool t_poolDestroyed = false;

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
				t_poolDestroyed = true;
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
			if (t_poolDestroyed) {
				return ::operator new(kClassBytes[cls]);
			}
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
			if (cls == kClassCount || t_poolDestroyed) {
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
			if (cls == kClassCount || t_poolDestroyed) {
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
			// 纯模块写法：std::copy_n 是模板，不走 C 函数声明（GCC 15 的
			// std 模块 bug c++/124477 会让 std::memcpy 在优化阶段 ICE）。
			std::copy_n(cache.items[cls], kLocalCapacity, batch.items);
			cache.counts[cls] = 0;
			// 当前块就地留在缓存；整批旧块入队，入队失败时逐块释放，避免泄漏传入块。
			cache.items[cls][cache.counts[cls]++] = block;
			try {
				Queue(cls).push(std::move(batch));
			}
			catch (...) {
				for (std::uint32_t index = 0; index < batch.count; ++index) {
					::operator delete(batch.items[index]);
				}
			}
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

	namespace split_detail {

		inline constexpr std::int64_t kClosed = std::int64_t(1) << 40;

		// @brief 16 字节分片引用字：对象指针 + 64 位外部引用计数，由 common::atomic16（cmpxchg16b）原子操作。
		template <class T>
		struct alignas(16) Ref {
			T* ptr = nullptr;
			std::uint64_t external = 0;
		};

		static_assert(sizeof(Ref<void>) == 16, "split ref must be 16 bytes");
		static_assert(alignof(Ref<void>) == 16, "split ref must be 16-byte aligned");
		static_assert(std::is_trivially_copyable_v<Ref<void>>, "split ref must be trivially copyable");

		template <class T>
		using Atomic = ::common::atomic16<Ref<T>>;

		template <class T>
		[[nodiscard]] inline Ref<T> Exchange(Atomic<T>& slot, Ref<T> desired) noexcept {
			Ref<T> expected = slot.load(std::memory_order_acquire);
			while (!slot.compare_exchange_weak(expected, desired,
				std::memory_order_acq_rel, std::memory_order_acquire)) {
			}
			return expected;
		}
	}

	inline thread_local bool t_snapshotPoolDestroyed = false;
	inline thread_local bool t_propertyColdPoolDestroyed = false;

	template <class T>
	struct SnapshotNode {
		T value;
		std::atomic<std::int64_t> state{ 0 };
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
			if (t_snapshotPoolDestroyed) {
				auto* node = ::new SnapshotNode<T>{};
				node->state.store(0, std::memory_order_relaxed);
				g_snapshotNodesCreated<T>.fetch_add(1, std::memory_order_relaxed);
				g_snapshotNodesAlive<T>.fetch_add(1, std::memory_order_relaxed);
				return node;
			}
			Local& local = LocalCache();
			if (local.count == 0) [[unlikely]] {
				auto* node = ::new SnapshotNode<T>{};
				node->state.store(0, std::memory_order_relaxed);
				g_snapshotNodesCreated<T>.fetch_add(1, std::memory_order_relaxed);
				g_snapshotNodesAlive<T>.fetch_add(1, std::memory_order_relaxed);
				return node;
			}
			SnapshotNode<T>* node = local.items[--local.count];
			node->state.store(0, std::memory_order_relaxed);
			return node;
		}

		static void Recycle(SnapshotNode<T>* node) noexcept {
			if (node == nullptr) {
				return;
			}
			// 归还节点前释放旧值占用的动态缓冲，避免大对象内存滞留。
			T released = std::exchange(node->value, T{});
			(void)released;
			if (t_snapshotPoolDestroyed) {
				g_snapshotNodesAlive<T>.fetch_sub(1, std::memory_order_relaxed);
				delete node;
				return;
			}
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
				t_snapshotPoolDestroyed = true;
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

		SnapshotLease(SnapshotLease&& other) noexcept
			: snapshot_(other.snapshot_) {
			other.snapshot_ = nullptr;
		}

		SnapshotLease& operator=(SnapshotLease&& other) noexcept {
			if (this != &other) {
				Release();
				snapshot_ = other.snapshot_;
				other.snapshot_ = nullptr;
			}
			return *this;
		}

		~SnapshotLease() {
			Release();
		}

		[[nodiscard]] bool Valid() const noexcept { return snapshot_ != nullptr; }
		explicit operator bool() const noexcept { return snapshot_ != nullptr; }
		[[nodiscard]] const T& Value() const noexcept { return snapshot_->value; }
		[[nodiscard]] const T& operator*() const noexcept { return snapshot_->value; }
		[[nodiscard]] const T* operator->() const noexcept { return &snapshot_->value; }

	private:
		explicit SnapshotLease(SnapshotNode<T>* snapshot) noexcept
			: snapshot_(snapshot) {}

		void Release() noexcept;

		SnapshotNode<T>* snapshot_ = nullptr;

		friend struct SnapshotValueSlot<T>;
	};

	// @brief 不可变快照槽：写时发布新节点；16 字节引用字含外部计数，读方持无锁租约。
	template <class T>
	struct SnapshotValueSlot {
		using Lease = SnapshotLease<T>;

		SnapshotValueSlot() = default;
		SnapshotValueSlot(const SnapshotValueSlot&) = delete;
		SnapshotValueSlot& operator=(const SnapshotValueSlot&) = delete;

		~SnapshotValueSlot() {
			Close();
		}

		using Ref = split_detail::Ref<SnapshotNode<T>>;
		using AtomicRef = split_detail::Atomic<SnapshotNode<T>>;

		void Store(const T& value) {
			SnapshotNode<T>* node = SnapshotNodePool<T>::Acquire();
			try {
				node->value = value;
			}
			catch (...) {
				SnapshotNodePool<T>::Recycle(node);
				throw;
			}
			const Ref old = split_detail::Exchange(published_, Ref{ node, 0 });
			Retire(old);
		}

		Lease Take() const {
			Ref current = published_.load(std::memory_order_acquire);
			for (;;) {
				if (current.ptr == nullptr) {
					return Lease{};
				}
				Ref desired = current;
				++desired.external;
				if (published_.compare_exchange_weak(current, desired,
					std::memory_order_acq_rel, std::memory_order_acquire)) {
					SnapshotNode<T>* node = desired.ptr;
					// 先把租约计数记入节点自身，再归还临时槽位外部计数；租约不再依赖槽位存活。
					node->state.fetch_add(1, std::memory_order_acq_rel);
					for (;;) {
						Ref snapshot = published_.load(std::memory_order_acquire);
						if (snapshot.ptr == node && snapshot.external > 0) {
							Ref next = snapshot;
							--next.external;
							if (published_.compare_exchange_weak(snapshot, next,
								std::memory_order_acq_rel, std::memory_order_acquire)) {
								break;
							}
							continue;
						}
						// 槽位已切换到新节点：临时外部计数已并入节点 state，撤掉多记的一份。
						node->state.fetch_sub(1, std::memory_order_acq_rel);
						break;
					}
					return Lease(node);
				}
			}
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

		void Reset() noexcept {
			Close();
		}

	private:
		void Close() noexcept {
			Retire(split_detail::Exchange(published_, Ref{}));
		}

		static void Retire(Ref old) noexcept {
			auto* node = old.ptr;
			if (node == nullptr) {
				return;
			}
			const std::int64_t delta = static_cast<std::int64_t>(old.external) + split_detail::kClosed;
			const std::int64_t after = node->state.fetch_add(delta, std::memory_order_acq_rel) + delta;
			if (after == split_detail::kClosed) {
				SnapshotNodePool<T>::Recycle(node);
			}
		}

		mutable AtomicRef published_{};
	};

	template <class T>
	void SnapshotLease<T>::Release() noexcept {
		if (snapshot_ != nullptr) {
			SnapshotNode<T>* node = std::exchange(snapshot_, nullptr);
			const std::int64_t after = node->state.fetch_sub(1, std::memory_order_acq_rel) - 1;
			if (after == split_detail::kClosed) {
				SnapshotNodePool<T>::Recycle(node);
			}
		}
	}

	// @brief 线程安全帧请求回调槽：基于无锁快照槽，读取/调用/替换均无锁且无全局互斥。
	class PropertyBatchRequestFrame {
	public:
		PropertyBatchRequestFrame() = default;

		PropertyBatchRequestFrame(const PropertyBatchRequestFrame& other) {
			set(other.slot_.Copy());
		}

		PropertyBatchRequestFrame& operator=(const PropertyBatchRequestFrame& other) {
			if (this != &other) {
				set(other.slot_.Copy());
			}
			return *this;
		}

		PropertyBatchRequestFrame(PropertyBatchRequestFrame&& other) {
			MoveFrom(other);
		}

		PropertyBatchRequestFrame& operator=(PropertyBatchRequestFrame&& other) {
			if (this != &other) {
				MoveFrom(other);
			}
			return *this;
		}

		template <typename Fn>
			requires std::is_invocable_r_v<void, std::decay_t<Fn>&>
		PropertyBatchRequestFrame& operator=(Fn&& fn) {
			set(std::function<void()>(std::forward<Fn>(fn)));
			return *this;
		}

		void operator=(std::nullptr_t) noexcept {
			slot_.Reset();
		}

		[[nodiscard]] operator std::function<void()>() const {
			return slot_.Copy();
		}

		void operator()() const {
			std::function<void()> fn = slot_.Copy();
			if (fn) {
				fn();
			}
		}

		[[nodiscard]] explicit operator bool() const {
			return static_cast<bool>(slot_.Copy());
		}

	private:
		void set(std::function<void()> fn) {
			if (fn) {
				slot_.Store(fn);
			}
			else {
				slot_.Reset();
			}
		}

		void MoveFrom(PropertyBatchRequestFrame& other) {
			std::function<void()> fn = other.slot_.Copy();
			other.slot_.Reset();
			if (fn) {
				slot_.Store(fn);
			}
			else {
				slot_.Reset();
			}
		}

		SnapshotValueSlot<std::function<void()>> slot_;
	};

	PropertyBatchRequestFrame g_propertyBatchRequestFrame;

	// @brief 值形态属性：宿主线程读写 + 跨线程快照读 + 脏回调/订阅派发。
	template <ValueType T>
	class Property<T, false> {
	public:
		using Compare = bool (*)(const T&, const T&);
		using ChangedCallback = std::function<void(const T&)>;
		using WriteInterceptor = std::function<bool(const T&)>;
		using Slot = std::conditional_t<kAtomicValueSlot<T>, AtomicValueSlot<T>, SnapshotValueSlot<T>>;

		// 兼容旧调试计数：前 8 个订阅不增加堆分配计数，并不代表有内联槽或订阅上限。
		static constexpr std::size_t kInlineChangedSlots = 8;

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
			aver::verify(other.registry_.load(std::memory_order_acquire) == nullptr,
				"Property 在存在订阅者时被移动：订阅视图与队列项持有原对象指针");
			slot_.Store(committed_);
			other.ResetToDetached();
		}

		Property& operator=(Property&&) = delete;

		~Property() {
			ChangedRegistry* registry = registry_.exchange(nullptr, std::memory_order_acq_rel);
			if (registry == nullptr) {
				return;
			}
			// 先断开 owner，随后等待所有在途派发退出，再解绑订阅。
			registry->owner.store(nullptr, std::memory_order_release);
			if (registry->alive) {
				registry->alive->Invalidate();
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

		// @brief 基于当前值做原地修改后写回；读-改-写不是原子操作，仅限宿主线程或单写者使用。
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
			RegistryHandle registry(registry_.load(std::memory_order_acquire));
			if (!registry) {
				return 0;
			}
			return static_cast<ChangedRegistry*>(registry.get())->rejected.load(std::memory_order_relaxed);
		}

		[[nodiscard]] std::size_t ChangedSubscriberCount() const {
			RegistryHandle registry(registry_.load(std::memory_order_acquire));
			if (!registry) {
				return 0;
			}
			ChangedRegistry* raw = static_cast<ChangedRegistry*>(registry.get());
			ChangedTable* table = AcquireTable(raw->table);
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
			ReleaseTable(raw->table, table);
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
				t_propertyColdPoolDestroyed = true;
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
				if (t_propertyColdPoolDestroyed) {
					delete cold;
					return;
				}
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
				Cold* cold = nullptr;
				if (t_propertyColdPoolDestroyed) {
					cold = new Cold();
				}
				else {
					ColdPool& pool = LocalColdPool();
					if (!pool.free.empty()) {
						cold = pool.free.back();
						pool.free.pop_back();
					}
					else {
						cold = new Cold();
					}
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
		const bool hostThread = host_ == nullptr || host_->IsHostThread();
		if (!hostThread) [[unlikely]] {
			if constexpr (std::is_same_v<std::remove_cvref_t<Value>, T>) {
				AssignCrossThread(value);
			}
			else {
				T typed(std::forward<Value>(value));
				AssignCrossThread(typed);
			}
			return;
		}

		if constexpr (std::is_same_v<std::remove_cvref_t<Value>, T>) {
			Cold* cold = cold_.get();
			if (cold != nullptr && cold->interceptor && cold->interceptor(value)) {
				return;
			}
			if (Equal(committed_, value)) {
				return;
			}
			slot_.Store(value);
			committed_ = std::forward<Value>(value);
		}
		else {
			// 先构造一次 T，再交给拦截器，避免隐式转换重复构造。
			T typed(std::forward<Value>(value));
			Cold* cold = cold_.get();
			if (cold != nullptr && cold->interceptor && cold->interceptor(typed)) {
				return;
			}
			if (Equal(committed_, typed)) {
				return;
			}
			slot_.Store(typed);
			committed_ = std::move(typed);
		}

		Cold* cold = cold_.get();
		NotifyDirty();
		if (cold != nullptr && cold->changedSync) {
			cold->changedSync(committed_);
		}
		if (hasSubscribers_.load(std::memory_order_acquire)) {
			PublishChangedSlow();
		}
	}

	// @brief 非宿主线程写入：只更新快照与脏标记并请求帧，不触碰宿主线程独占的 committed_/cold_。
	void AssignCrossThread(const T& typed) {
		foreignWriter_.store(true, std::memory_order_release);
		slot_.Store(typed);
		dirty_.store(true, std::memory_order_release);
		if (host_ != nullptr) {
			host_->RequestFrame();
		}
	}

public:

	// @brief 宿主帧末提交跨线程写入的待处理值。
	bool CommitPending() {
		aver::verify(host_ == nullptr || host_->IsHostThread(),
			"Property::CommitPending() 只能在宿主/渲染线程调用");
		if (!dirty_.exchange(false, std::memory_order_acq_rel)) {
			return false;
		}
		typename Slot::Lease lease = slot_.Take();
		if (!lease) {
			dirty_.store(true, std::memory_order_release);
			return false;
		}
		if (Equal(committed_, *lease)) {
			return false;
		}
		T value = *lease;
		committed_ = std::move(value);
		Cold* cold = cold_.get();
		NotifyDirty();
		if (cold != nullptr && cold->changedSync) {
			cold->changedSync(committed_);
		}
		if (hasSubscribers_.load(std::memory_order_acquire)) {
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
			// 分片引用计数：读线程退出时若表已换下，用 -1 结算；写端关闭时把外部计数并入。
			std::atomic<std::int64_t> state{ 0 };
			std::atomic<std::size_t> count{ 0 };
			std::size_t capacity = 0;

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
			return table;
		}

		static void DestroyChangedTable(ChangedTable* table) noexcept {
			if (table == nullptr) {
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

		// @brief 二元信号量互斥守卫：用 acquire/release 串行化临界区。
		struct SemaphoreGuard {
			std::binary_semaphore& semaphore;

			explicit SemaphoreGuard(std::binary_semaphore& target) noexcept : semaphore(target) {
				semaphore.acquire();
			}
			~SemaphoreGuard() { semaphore.release(); }
			SemaphoreGuard(const SemaphoreGuard&) = delete;
			SemaphoreGuard& operator=(const SemaphoreGuard&) = delete;
		};

		using ChangedTableRef = split_detail::Ref<ChangedTable>;
		using ChangedTableAtomic = split_detail::Atomic<ChangedTable>;

		static ChangedTable* RawTable(const ChangedTableAtomic& slot) noexcept {
			return slot.load(std::memory_order_acquire).ptr;
		}

		// @brief 读者认领当前订阅表：16 字节 CAS 同时更新指针与 64 位外部计数，失败重试即可。
		static ChangedTable* AcquireTable(ChangedTableAtomic& slot) noexcept {
			ChangedTableRef current = slot.load(std::memory_order_acquire);
			for (;;) {
				if (current.ptr == nullptr) {
					return nullptr;
				}
				ChangedTableRef desired = current;
				++desired.external;
				if (slot.compare_exchange_weak(current, desired,
					std::memory_order_acq_rel, std::memory_order_acquire)) {
					return desired.ptr;
				}
			}
		}

		static void ReleaseTable(ChangedTableAtomic& slot, ChangedTable* table) noexcept {
			if (table == nullptr) {
				return;
			}
			ChangedTableRef current = slot.load(std::memory_order_acquire);
			for (;;) {
				if (current.ptr == table && current.external > 0) {
					ChangedTableRef desired = current;
					--desired.external;
					if (slot.compare_exchange_weak(current, desired,
						std::memory_order_acq_rel, std::memory_order_acquire)) {
						return;
					}
					continue;
				}
				// 表已被写端换下：读端释放转换为表的内部引用，最后一个离开者销毁它。
				const std::int64_t after = table->state.fetch_sub(1, std::memory_order_acq_rel) - 1;
				if (after == split_detail::kClosed) {
					DestroyChangedTable(table);
				}
				return;
			}
		}

		// @brief 写端换表，把旧表外部计数结算进旧表状态并立即回收最后一个引用。
		static void PublishTable(ChangedTableAtomic& slot, ChangedTable* next) noexcept {
			const ChangedTableRef old = split_detail::Exchange(slot, ChangedTableRef{ next, 0 });
			if (old.ptr == nullptr) {
				return;
			}
			const std::int64_t delta = static_cast<std::int64_t>(old.external)
				+ split_detail::kClosed;
			const std::int64_t after = old.ptr->state.fetch_add(delta, std::memory_order_acq_rel) + delta;
			if (after == split_detail::kClosed) {
				DestroyChangedTable(old.ptr);
			}
		}

		// @brief 订阅表与派发注册中心：分片引用计数立即回收旧表，无 retired 堆积。
		struct ChangedRegistry : RegistryBase {
			std::binary_semaphore semaphore{ 1 };
			ChangedTableAtomic table{};
			std::atomic<std::uint64_t> rejected{ 0 };

			std::size_t liveCount = 0;
			std::size_t staleCount = 0;

			std::atomic<Property*> owner{ nullptr };
			PropertyChangeQueue* queue = nullptr;
			std::uint64_t dispatchId = 0;
			std::shared_ptr<LifetimeState> alive;
			std::shared_ptr<std::atomic<bool>> queued;
			std::atomic<bool>* advertised = nullptr;

			void CompactLocked() {
				ChangedTable* current = RawTable(table);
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
							entry.token->DetachHook();
						}
					}
					if (advertised != nullptr) {
						advertised->store(false, std::memory_order_release);
					}
					PublishTable(table, nullptr);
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
						entry.token->DetachHook();
					}
				}
				next->count.store(out, std::memory_order_release);
				PublishTable(table, next);
				liveCount = out;
				staleCount = 0;
			}

			void RemoveSubscriber(ConnectionToken* who) {
				if (who == nullptr) {
					return;
				}
				SemaphoreGuard guard(semaphore);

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

				ChangedTable* current = RawTable(table);
				const std::size_t size = current != nullptr ? current->Size() : 0;
				if (staleCount >= 4 && staleCount * 2 >= size) {
					CompactLocked();
				}
			}
		};

		static std::binary_semaphore& RegistryCreateSemaphore() {
			static std::binary_semaphore semaphore{ 1 };
			return semaphore;
		}

		RegistryHandle EnsureChangedRegistry() {
			ChangedRegistry* existing = registry_.load(std::memory_order_acquire);
			if (existing != nullptr) {
				return RegistryHandle(existing);
			}
			SemaphoreGuard guard(RegistryCreateSemaphore());
			existing = registry_.load(std::memory_order_acquire);
			if (existing != nullptr) {
				return RegistryHandle(existing);
			}

			auto* fresh = new ChangedRegistry();
			fresh->dispatchId = NextPropertyDispatchId().fetch_add(1, std::memory_order_relaxed);
			fresh->alive = std::allocate_shared<LifetimeState>(BlockAllocator<LifetimeState>{});
			fresh->queued = std::make_shared<std::atomic<bool>>(false);
			fresh->owner.store(this, std::memory_order_release);
			fresh->advertised = &hasSubscribers_;
			PropertyChangeQueue* queue = CurrentPropertyDispatchQueue();
			if (queue == nullptr) {
				queue = DefaultPropertyDispatchQueue();
			}
			fresh->queue = queue;
			// 初始 refs=1 归 Property 所有；返回的句柄再 Retain 一份给调用方。
			registry_.store(fresh, std::memory_order_release);
			return RegistryHandle(fresh);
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

			RegistryHandle registry = EnsureChangedRegistry();
			ChangedRegistry* raw = static_cast<ChangedRegistry*>(registry.get());

			{
				SemaphoreGuard guard(raw->semaphore);
				ChangedTable* current = RawTable(raw->table);
				const std::size_t size = current != nullptr ? current->Size() : 0;

				if (raw->liveCount >= kInlineChangedSlots) {
					NoteChangedSlotHeapAllocation();
				}

				if (current != nullptr && current->capacity > size) {
					AppendChangedEntry(current, size, ChangedEntry{ token, std::move(callback), hasLifetime });
					current->count.store(size + 1, std::memory_order_release);

					++raw->liveCount;
					token->inTable = true;
				}
				else {
					const std::size_t liveNow = raw->liveCount;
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
							entry.token->DetachHook();
						}
					}
					AppendChangedEntry(next, live, ChangedEntry{ token, std::move(callback), hasLifetime });
					next->count.store(live + 1, std::memory_order_release);
					PublishTable(raw->table, next);
					raw->liveCount = live + 1;
					raw->staleCount = 0;
					token->inTable = true;
				}

				hasSubscribers_.store(true, std::memory_order_release);

				// 武装前先持有 registry 引用（侵入式 keepAlive），与 DetachHook 竞争 hookArmed。
				token->onDisconnect = &Property::ReleaseChangedSlot;
				token->onDisconnectContext = raw;
				token->registryKeepAlive = raw;
				token->hookArmed.store(true, std::memory_order_release);
			}

			return Connection(Subscription(std::move(token)));
		}

		void PublishChangedSlow() {
			RegistryHandle registryHandle(registry_.load(std::memory_order_acquire));
			ChangedRegistry* registry = static_cast<ChangedRegistry*>(registryHandle.get());
			if (registry == nullptr) {
				return;
			}

			if (registry->queue == nullptr || PropertyImmediateDispatchEnabled()) {
				DispatchChanged(*registry);
				return;
			}

			if (registry->queued->exchange(true, std::memory_order_acq_rel)) {
				return;
			}

			PropertyDispatchItem view;
			view.context = registry;
			view.dispatch = &DispatchChangedThunk;
			view.alive = registry->alive;
			view.keepAlive = registry;
			if (!registry->queue->Post(view, registry->dispatchId, registry->queued)) {
				registry->queued->store(false, std::memory_order_release);
				view.DispatchNow();
			}
		}

		static void DispatchChangedThunk(void* context) {
			auto* registry = static_cast<ChangedRegistry*>(context);
			Property* self = registry->owner.load(std::memory_order_acquire);
			if (self != nullptr) {
				self->DispatchChanged(*registry);
			}
		}

		void DispatchChanged(ChangedRegistry& registry) {
			InvokeIfAlive(registry.alive.get(), [&] {
				ChangedTable* table = AcquireTable(registry.table);
				if (table == nullptr) {
					return;
				}
				struct TableGuard {
					ChangedTableAtomic* slot;
					ChangedTable* table;
					~TableGuard() { ReleaseTable(*slot, table); }
				} guard{ &registry.table, table };

				const std::size_t size = table->Size();
				if (size == 0) {
					return;
				}

				if constexpr (kAtomicValueSlot<T>) {
					const T value = slot_.Copy();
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
			});
		}

		void ReleaseChangedRegistry(ChangedRegistry& registry) {
			SemaphoreGuard guard(registry.semaphore);
			ChangedTable* table = RawTable(registry.table);
			if (table != nullptr) {
				const std::size_t size = table->Size();
				for (std::size_t index = 0; index < size; ++index) {
					const ChangedEntry& entry = table->Entries()[index];
					if (entry.token) {
						entry.token->inTable = false;
						entry.token->DetachHook();
					}
				}
			}
			if (registry.advertised != nullptr) {
				registry.advertised->store(false, std::memory_order_release);
			}
			PublishTable(registry.table, nullptr);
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
		ColdPtr cold_{};
	};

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
			for (;;) {
				if (!g_propertyCommitActive.load(std::memory_order_acquire)) {
					break;
				}
				g_propertyCommitActive.wait(true, std::memory_order_acquire);
			}
			for (;;) {
				std::uint32_t state = g_propertyBatchState.load(std::memory_order_acquire);
				const std::uint32_t depth = state & kPropertyBatchDepthMask;
				aver::verify(depth < kPropertyBatchDepthMask, "Property 批量嵌套深度溢出");
				const std::uint32_t next = (depth + 1) | kPropertyBatchPendingBit;
				if (g_propertyBatchState.compare_exchange_weak(state, next,
					std::memory_order_acq_rel, std::memory_order_acquire)) {
					return;
				}
			}
		}

		// @brief 结束批量更新，必要时请求一帧。
		inline void BatchEnd() {
			for (;;) {
				std::uint32_t state = g_propertyBatchState.load(std::memory_order_acquire);
				const std::uint32_t depth = state & kPropertyBatchDepthMask;
				aver::verify(depth > 0, "Property BatchEnd 调用次数多于 BatchBegin");
				const std::uint32_t nextDepth = depth - 1;
				const std::uint32_t next = nextDepth == 0
					? 0u
					: (nextDepth | kPropertyBatchPendingBit);
				if (g_propertyBatchState.compare_exchange_weak(state, next,
					std::memory_order_acq_rel, std::memory_order_acquire)) {
					if (nextDepth == 0) {
						g_propertyBatchRequestFrame();
					}
					return;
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

namespace Test {
namespace property {

namespace detail {

constexpr std::size_t kPayloadLen = 43;

std::wstring make_payload(wchar_t head) {
	std::wstring s(kPayloadLen, L'y');
	s[0] = head;
	return s;
}

bool payload_intact(const std::wstring& s) {
	if (s.size() != kPayloadLen) {
		return false;
	}
	if (s[0] != L'x' && (s[0] < L'a' || s[0] > L'p')) {
		return false;
	}
	for (std::size_t i = 1; i < kPayloadLen; ++i) {
		if (s[i] != L'y') {
			return false;
		}
	}
	return true;
}

bool same_length_equal(const std::string& lhs, const std::string& rhs) {
	return lhs.size() == rhs.size();
}

struct test_host : common::PropertyHost {
	bool on_host_thread = true;
	int frame_requests = 0;

	void RequestFrame() noexcept override {
		frame_requests += 1;
	}

	[[nodiscard]] bool IsHostThread() const noexcept override {
		return on_host_thread;
	}
};

struct queue_counters {
	int sink_calls = 0;
	int dispatch_calls = 0;
};

void queue_sink(void* context, common::PropertyDispatchItem* item) {
	auto* counters = static_cast<queue_counters*>(context);
	++counters->sink_calls;
	item->DispatchNow();
}

} // namespace detail
using namespace detail;

// @brief 值形态基础：构造、读取、PeekLease、operator->、移动语义。
void test_value_accessors_and_move() {
	common::Property<int> default_int;
	aver::verify(default_int.Get() == 0, "默认构造成零值");
	aver::verify(default_int.PeekCopy() == 0, "默认 PeekCopy 为零值");

	common::Property<int> p(41);
	aver::verify(p.Get() == 41, "Get 返回初值");
	aver::verify(static_cast<int>(p) == 41, "operator T() 返回初值");
	aver::verify(p.PeekCopy() == 41, "PeekCopy 返回初值");
	aver::verify(p == 41 && !(p != 41), "Property<T> 与值比较");
	aver::verify(41 == p, "值与 Property<T> 比较");

	auto lease = p.PeekLease();
	aver::verify(static_cast<bool>(lease) && *lease == 41, "PeekLease 读到初值");
	p = 7;
	aver::verify(p.Get() == 7, "赋值后 Get 更新");
	aver::verify(lease && *lease == 41, "写入后旧租约仍指向旧值");
	auto moved_lease = std::move(lease);
	aver::verify(*moved_lease == 41, "原子槽租约可移动");

	common::Property<std::wstring> snap_prop(make_payload(L'a'));
	auto snap_lease = snap_prop.PeekLease();
	aver::verify(static_cast<bool>(snap_lease) && (*snap_lease)[0] == L'a', "快照租约可读");
	auto moved_snap = std::move(snap_lease);
	aver::verify(!snap_lease.Valid() && (*moved_snap)[0] == L'a', "快照租约移动后源为空");

	common::Property<std::string> text("hello");
	aver::verify(text->size() == 5 && *text->data() == 'h', "operator-> 访问宿主线程值");
	aver::verify(text == std::string("hello") && text != std::string("world"), "字符串 Property 比较");

	common::Property<int> moved_from(8);
	common::Property<int> moved_to(std::move(moved_from));
	aver::verify(moved_to.Get() == 8, "移动构造保留原值");
	aver::verify(moved_from.Get() == 0, "移动后源对象重置为默认值");
}

// @brief 赋值路径：相等不通知、写拦截器、清空拦截器、自定义比较器。
void test_assignment_equality_interceptor_comparator() {
	common::Property<int> p(10);
	int hits = 0;
	auto conn = p.OnChanged([&hits](const int&) { ++hits; });

	p = 10;
	aver::verify(hits == 0, "相同值不触发通知");
	p = 11;
	aver::verify(hits == 1, "不同值触发通知");
	p = 11;
	aver::verify(hits == 1, "重复写入相同值不再通知");

	aver::verify(!p.HasWriteInterceptor(), "默认无写拦截器");
	p.SetWriteInterceptor([](const int& value) { return value > 100; });
	aver::verify(p.HasWriteInterceptor(), "设置后 HasWriteInterceptor 为 true");
	p = 200;
	aver::verify(p.Get() == 11 && hits == 1, "拦截器拒绝大于 100 的写入");
	p = 50;
	aver::verify(p.Get() == 50 && hits == 2, "拦截器放行合法写入");
	p.SetWriteInterceptor(nullptr);
	aver::verify(!p.HasWriteInterceptor(), "清空拦截器后 HasWriteInterceptor 为 false");
	p = 200;
	aver::verify(p.Get() == 200 && hits == 3, "清空拦截器后恢复写入");

	common::Property<std::string> by_len("ab");
	int len_hits = 0;
	by_len.UseEqualComparator(&same_length_equal);
	auto len_conn = by_len.OnChanged([&len_hits](const std::string&) { ++len_hits; });
	by_len = "cd";
	aver::verify(len_hits == 0, "自定义比较器判定相等时不通知");
	by_len = "cde";
	aver::verify(len_hits == 1 && by_len.PeekCopy() == "cde", "自定义比较器判定不等时通知");
}

// @brief Mutate/MutateSilently/StoreSilently 与 operator==、!=。
void test_mutation_and_silent_paths() {
	common::Property<int> p(10);
	int hits = 0;
	auto conn = p.OnChanged([&hits](const int&) { ++hits; });

	int returned = p.Mutate([](int& v) {
		v += 5;
		return v * 2;
		});
	aver::verify(returned == 30 && p.Get() == 15, "Mutate 原地修改并返回回调结果");
	aver::verify(hits == 1, "Mutate 修改后触发通知");

	p.Mutate([](int& v) { v = 15; });
	aver::verify(hits == 1, "Mutate 结果未变化时不通知");

	p.StoreSilently(99);
	aver::verify(p.Get() == 99 && hits == 1, "StoreSilently 不触发通知");
	p.MutateSilently([](int& v) { v -= 9; });
	aver::verify(p.Get() == 90 && hits == 1, "MutateSilently 不触发通知");
}

// @brief 初始化列表构造、自定义比较构造与脏回调添加/移除/替换。
void test_initializer_list_and_dirty_callbacks() {
	common::Property<std::vector<int>> vec_prop{ 1, 2, 3 };
	const auto values = vec_prop.PeekCopy();
	aver::verify(values.size() == 3 && values[0] == 1 && values[2] == 3,
		"initializer_list 构造 vector Property");

	int dirty_a = 0;
	int dirty_b = 0;
	common::Property<int> p(0);
	auto token_a = p.AddOnDirty([&dirty_a] { ++dirty_a; });
	auto token_b = p.AddOnDirty([&dirty_b] { ++dirty_b; });
	p = 1;
	aver::verify(dirty_a == 1 && dirty_b == 1, "两个 onDirty 回调都会触发");
	aver::verify(p.RemoveOnDirty(token_a), "移除已注册的 onDirty 回调");
	aver::verify(!p.RemoveOnDirty(token_a), "重复移除返回 false");
	p = 2;
	aver::verify(dirty_a == 1 && dirty_b == 2, "移除后的 onDirty 不再触发");
	aver::verify(p.RemoveOnDirty(token_b), "移除剩余 onDirty 回调");

	int dirty_new = 0;
	auto token_new = p.BindOnDirty([&dirty_new] { ++dirty_new; });
	p = 3;
	aver::verify(dirty_new == 1, "BindOnDirty 注册的回调触发");
	aver::verify(p.RemoveOnDirty(token_new), "BindOnDirty 返回的 token 可移除");
}

// @brief ChangedInvolve 同步回调与 Touch 强制脏通知。
void test_changed_involve_and_touch() {
	common::Property<int> p(5);
	int sync_hits = 0;
	int last_value = 0;
	p.ChangedInvolve([&](const int& value) {
		++sync_hits;
		last_value = value;
		});
	p = 6;
	aver::verify(sync_hits == 1 && last_value == 6, "ChangedInvolve 同步回调收到新值");
	p = 6;
	aver::verify(sync_hits == 1, "值未变化不触发 ChangedInvolve");

	int dirty_hits = 0;
	auto token = p.AddOnDirty([&dirty_hits] { ++dirty_hits; });
	p.Touch();
	aver::verify(dirty_hits == 1, "Touch 强制触发 onDirty");
	(void)token;
}

// @brief 订阅：连接、断开、重复断开、Connection 比 Property 活得久。
void test_subscription_lifecycle() {
	common::Property<int> p(0);
	int hits = 0;
	auto conn = p.OnChanged([&hits](const int&) { ++hits; });
	aver::verify(conn.Connected(), "新连接处于已连接状态");
	aver::verify(hits == 0, "订阅本身不触发回调");

	p = 1;
	aver::verify(hits == 1, "首次写入触发订阅回调");
	aver::verify(p.ChangedSubscriberCount() == 1, "订阅计数为 1");
	conn.Disconnect();
	aver::verify(!conn.Connected(), "Disconnect 后 Connected 为 false");
	aver::verify(p.ChangedSubscriberCount() == 0, "Disconnect 后计数归零");
	conn.Disconnect();
	conn.Disconnect();
	aver::verify(true, "重复 Disconnect 安全");
	p = 2;
	aver::verify(hits == 1, "断开后不再触发回调");

	// Connection 比 Property 活得久。
	auto* heap_property = new common::Property<int>(0);
	int heap_hits = 0;
	auto outliving = heap_property->OnChanged([&heap_hits](const int&) { ++heap_hits; });
	*heap_property = 1;
	delete heap_property;
	outliving.Disconnect();
	aver::verify(heap_hits == 1 && !outliving.Connected(), "Property 析构后 Disconnect 安全");

	// Subscription 默认态与 Disconnect。
	common::Subscription empty_subscription;
	aver::verify(!empty_subscription.Connected(), "默认 Subscription 未连接");
	empty_subscription.Disconnect();
	aver::verify(true, "空 Subscription Disconnect 安全");
}

// @brief 回调内断开自己并订阅新回调；墓碑与压缩语义。
void test_reentrant_and_tombstone_compaction() {
	common::Property<int> p(0);
	int first = 0;
	int second = 0;
	common::Connection slot;
	common::Connection next;
	slot = p.OnChanged([&](const int&) {
		++first;
		slot.Disconnect();
		next = p.OnChanged([&second](const int&) { ++second; });
		});
	p = 1;
	aver::verify(first == 1 && second == 0, "回调内断开自己且本帧不派发新订阅者");
	p = 2;
	aver::verify(second == 1, "下一帧新订阅者生效");
	next.Disconnect();

	constexpr int total = 32;
	common::Property<int> many(0);
	std::vector<int> hits(total, 0);
	std::vector<common::Connection> connections;
	connections.reserve(total);
	for (int i = 0; i < total; ++i) {
		connections.push_back(many.OnChanged([&hits, i](const int&) { ++hits[static_cast<std::size_t>(i)]; }));
	}
	aver::verify(many.ChangedSubscriberCount() == total, "32 个订阅全部计入");
	many = 1;
	bool all_one = true;
	for (int i = 0; i < total; ++i) {
		if (hits[static_cast<std::size_t>(i)] != 1) {
			all_one = false;
		}
	}
	aver::verify(all_one, "32 个订阅各回调一次");

	for (int i = 0; i < total / 2; ++i) {
		connections[static_cast<std::size_t>(i)].Disconnect();
	}
	aver::verify(many.ChangedSubscriberCount() == total / 2, "断开一半后计数剩余一半");
	many = 2;
	bool exact = true;
	for (int i = 0; i < total / 2; ++i) {
		if (hits[static_cast<std::size_t>(i)] != 1) {
			exact = false;
		}
	}
	for (int i = total / 2; i < total; ++i) {
		if (hits[static_cast<std::size_t>(i)] != 2) {
			exact = false;
		}
	}
	aver::verify(exact, "墓碑压缩后活订阅者恰好各触发一次");

	int new_hits = 0;
	auto new_conn = many.OnChanged([&new_hits](const int&) { ++new_hits; });
	aver::verify(many.ChangedSubscriberCount() == total / 2 + 1, "压缩后可继续追加订阅");
	many = 3;
	aver::verify(new_hits == 1, "新增订阅者正常触发");
	new_conn.Disconnect();
	for (int i = total / 2; i < total; ++i) {
		connections[static_cast<std::size_t>(i)].Disconnect();
	}
	aver::verify(many.ChangedSubscriberCount() == 0, "全部断开后计数为 0");
}

// @brief LifetimeToken 失效会停止回调并解除订阅计数。
void test_lifetime_token() {
	common::Property<int> p(0);
	int hits = 0;
	{
		common::LifetimeToken token;
		aver::verify(token.Valid(), "新令牌有效");
		auto conn = p.OnChanged(token, [&hits](const int&) { ++hits; });
		p = 1;
		aver::verify(hits == 1 && token.Valid(), "令牌有效时收到回调");
		token.Invalidate();
		aver::verify(!token.Valid(), "Invalidate 后令牌失效");
		p = 2;
		aver::verify(hits == 1, "令牌失效后不再回调");
		aver::verify(p.ChangedSubscriberCount() == 0, "失效订阅不计入活订阅者");
	}
	aver::verify(true, "令牌析构安全");
}

// @brief 宿主绑定：AttachHost、Attached、宿主线程 Get/StoreSilently。
void test_attach_host() {
	test_host host;
	common::Property<int> p(12);
	aver::verify(!p.Attached(), "默认未绑定宿主");
	p.AttachHost(&host);
	aver::verify(p.Attached(), "AttachHost 后 Attached 为 true");
	aver::verify(p.Get() == 12, "宿主线程 Get 可读");
	p.StoreSilently(34);
	aver::verify(p.Get() == 34, "宿主线程 StoreSilently 生效");
	p.MutateSilently([](int& v) { v += 6; });
	aver::verify(p.Get() == 40, "宿主线程 MutateSilently 生效");
}

// @brief 有界派发队列：容量、拒绝计数、取消、排空与 sink 派发。
void test_property_change_queue() {
	common::PropertyChangeQueue queue;
	queue_counters counters;
	queue.SetSink(&queue_sink, &counters);
	aver::verify(queue.GetSink() == &queue_sink, "GetSink 返回已设置的 sink");

	auto keep_alive = std::make_shared<std::atomic<bool>>(false);
	common::PropertyDispatchItem view;
	view.context = &counters;
	view.dispatch = +[](void* context) { ++static_cast<queue_counters*>(context)->dispatch_calls; };

	bool posted_all = true;
	for (std::uint64_t i = 0; i < common::PropertyChangeQueue::kCapacity; ++i) {
		posted_all = queue.Post(view, i, keep_alive) && posted_all;
	}
	aver::verify(posted_all, "队列容量以内全部入队");
	aver::verify(!queue.Post(view, 9999, keep_alive), "超容量投递被拒绝");
	aver::verify(queue.RejectedCount() == 1, "RejectedCount 为 1");
	aver::verify(queue.PostedCount() == common::PropertyChangeQueue::kCapacity, "PostedCount 精确");

	constexpr std::uint64_t canceled_id = 7;
	queue.Cancel(canceled_id);
	const std::size_t drained = queue.Drain();
	aver::verify(drained == common::PropertyChangeQueue::kCapacity - 1, "Drain 派发除取消项的其余项");
	aver::verify(counters.sink_calls == static_cast<int>(common::PropertyChangeQueue::kCapacity - 1),
		"sink 实际派发次数正确");
	aver::verify(counters.dispatch_calls == static_cast<int>(common::PropertyChangeQueue::kCapacity - 1),
		"派发项的实际回调次数正确");
	aver::verify(queue.CanceledCount() == 1, "CanceledCount 为 1");
	aver::verify(queue.DrainedCount() == drained, "DrainedCount 与实际排空数一致");
	aver::verify(queue.PendingApprox() == 0, "Drain 后队列为空");

	// 无 sink 时 Drain 直接 DispatchNow。
	common::PropertyChangeQueue direct_queue;
	int direct_calls = 0;
	common::PropertyDispatchItem direct_view;
	direct_view.context = &direct_calls;
	direct_view.dispatch = +[](void* context) { ++*static_cast<int*>(context); };
	aver::verify(direct_queue.Post(direct_view, 1, keep_alive), "无 sink 队列接受投递");
	direct_queue.Drain();
	aver::verify(direct_calls == 1, "无 sink 时 Drain 直接调用 dispatch");
	aver::verify(direct_view.Alive(), "无 alive 的派发项视为存活");
}

// @brief 线程局部派发作用域：Property 订阅经队列延迟到 Drain 再派发。
void test_dispatch_scope_and_deferred_dispatch() {
	common::PropertyChangeQueue queue;
	common::PropertyDispatchScope scope(&queue);
	aver::verify(common::CurrentPropertyDispatchQueue() == &queue, "作用域内当前队列为指定队列");

	common::Property<int> p(0);
	int hits = 0;
	int last = 0;
	auto conn = p.OnChanged([&](const int& value) {
		++hits;
		last = value;
		});
	p = 5;
	aver::verify(hits == 0, "有派发队列时通知延迟到 Drain");
	aver::verify(queue.Drain() == 1, "Drain 排空一条属性变更");
	aver::verify(hits == 1 && last == 5, "Drain 后订阅收到最新值");
	p = 6;
	p = 7;
	aver::verify(hits == 1, "连续写入合并且未 Drain 时不派发");
	queue.Drain();
	aver::verify(hits == 2 && last == 7, "再次 Drain 只派发一次且值最新");
}

// @brief 批量更新接口：BatchBegin/BatchEnd/all 与帧请求回调。
void test_batch_api() {
	auto saved_frame_request = common::g_propertyBatchRequestFrame;
	int frames = 0;
	common::g_propertyBatchRequestFrame = [&frames] { ++frames; };

	common::Property<int> p(0);
	int hits = 0;
	auto conn = p.OnChanged([&hits](const int&) { ++hits; });
	common::property::all([&] {
		p = 1;
		p = 2;
		});
	aver::verify(p.Get() == 2 && hits == 2, "property::all 内写入正常生效");
	aver::verify(frames == 1, "批量结束时请求一帧");
	aver::verify(!common::g_propertyBatchPending.load(std::memory_order_acquire),
		"批量结束后 pending 复位");

	common::property::BatchBegin();
	aver::verify(common::g_propertyBatchDepth.load(std::memory_order_acquire) == 1, "BatchBegin 深度为 1");
	common::property::BatchEnd();
	aver::verify(common::g_propertyBatchDepth.load(std::memory_order_acquire) == 0, "BatchEnd 深度归零");
	common::g_propertyBatchRequestFrame = std::move(saved_frame_request);
}

// @brief 视图形态：getter/setter、写拦截、同步回调、比较与 PropertyAccess。
void test_view_property() {
	std::wstring backing = L"hello";
	int setter_calls = 0;
	int changed_calls = 0;
	std::wstring last_changed;

	common::Property<std::wstring&> view(
		[&] { return backing; },
		[&](const std::wstring& value) {
			backing = value;
			++setter_calls;
		});
	aver::verify(static_cast<std::wstring>(view) == L"hello", "视图 operator T() 调 getter");
	aver::verify(view == L"hello" && !(view != L"hello"), "视图与字面量比较");
	aver::verify(view != L"other" && L"hello" == view, "视图不等比较");

	view = L"world";
	aver::verify(backing == L"world" && setter_calls == 1, "视图赋值转发 setter");

	view.ChangedInvolve([&](const std::wstring& value) {
		++changed_calls;
		last_changed = value;
		});
	view = L"again";
	aver::verify(changed_calls == 1 && last_changed == L"again", "视图 ChangedInvolve 同步回调");

	aver::verify(!view.HasWriteInterceptor(), "视图默认无写拦截器");
	view.SetWriteInterceptor([](const std::wstring& value) { return value == L"blocked"; });
	aver::verify(view.HasWriteInterceptor(), "视图拦截器已设置");
	view = L"blocked";
	aver::verify(backing == L"again" && setter_calls == 2, "视图拦截器阻止写入且不回调");
	view = L"allowed";
	aver::verify(backing == L"allowed" && changed_calls == 2, "放行写入后更新并回调");

	aver::verify(common::detail::PropertyAccess::Writable(view), "可写视图 Writable 为 true");
	auto reader = common::detail::PropertyAccess::Reader(view);
	aver::verify(reader() == L"allowed", "PropertyAccess::Reader 可用");
	auto writer = common::detail::PropertyAccess::Writer(view);
	writer(L"via-access");
	aver::verify(backing == L"via-access", "PropertyAccess::Writer 可用");

	common::Property<std::wstring&> read_only([&] { return backing; });
	aver::verify(!common::detail::PropertyAccess::Writable(read_only), "只读视图 Writable 为 false");
	aver::verify(static_cast<std::wstring>(read_only) == L"via-access", "只读视图可读取");
}

// @brief 高频跨线程读：1 写 + 3 读，无空读、无撕裂。
void test_concurrent_read_write() {
	common::Property<std::wstring> p(make_payload(L'x'));
	std::atomic<bool> stop{ false };
	std::atomic<std::uint64_t> reads{ 0 };
	std::atomic<std::uint64_t> empties{ 0 };
	std::atomic<std::uint64_t> torn{ 0 };

	std::thread writer([&] {
		std::uint64_t n = 0;
		while (!stop.load(std::memory_order_relaxed)) {
			p = make_payload(wchar_t(L'a' + (n & 15)));
			++n;
		}
		});
	std::vector<std::thread> readers;
	for (int r = 0; r < 3; ++r) {
		readers.emplace_back([&] {
			std::uint64_t n = 0, e = 0, bad = 0;
			while (!stop.load(std::memory_order_relaxed)) {
				const std::wstring s = p.PeekCopy();
				if (s.empty()) {
					++e;
				}
				else if (!payload_intact(s)) {
					++bad;
				}
				++n;
			}
			reads.fetch_add(n, std::memory_order_relaxed);
			empties.fetch_add(e, std::memory_order_relaxed);
			torn.fetch_add(bad, std::memory_order_relaxed);
			});
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(60));
	stop.store(true);
	writer.join();
	for (auto& th : readers) {
		th.join();
	}
	aver::verify(reads.load() > 0, "并发读取有实际样本");
	aver::verify(empties.load() == 0, "并发读取无空值");
	aver::verify(torn.load() == 0, "并发读取无撕裂");
}

// @brief 快照租约：旧租约在连续覆盖写入后仍保持原值，节点不提前回收。
void test_snapshot_lease_across_overwrites() {
	common::Property<std::wstring> p(make_payload(L'a'));
	auto lease = p.PeekLease();
	for (int i = 0; i < 256; ++i) {
		p = make_payload(wchar_t(L'b' + (i & 7)));
	}
	aver::verify(static_cast<bool>(lease), "跨覆盖写入后快照租约仍有效");
	aver::verify((*lease)[0] == L'a' && payload_intact(*lease), "旧快照内容保持不变");
	auto moved = std::move(lease);
	aver::verify(!lease && moved && (*moved)[0] == L'a', "快照租约移动语义");
}

// @brief 快照租约生存期独立于 Property：Property 先析构后租约仍可安全读取与释放。
void test_snapshot_lease_outlives_property() {
	common::Property<std::wstring>::ValueLease lease;
	{
		common::Property<std::wstring> p(make_payload(L'm'));
		lease = p.PeekLease();
	}
	aver::verify(static_cast<bool>(lease) && (*lease)[0] == L'm' && payload_intact(*lease),
		"Property 析构后快照租约仍有效");
	lease = {};
	aver::verify(!lease, "快照租约可安全重置");
}

// @brief 并发首次订阅：多线程同时触发 EnsureChangedRegistry 不得产生数据竞争。
void test_concurrent_registry_creation() {
	common::Property<int> p(0);
	constexpr std::size_t threadCount = 8;
	std::vector<common::Connection> connections(threadCount);
	std::atomic<bool> go{ false };
	std::vector<std::thread> threads;
	threads.reserve(threadCount);
	for (std::size_t index = 0; index < threadCount; ++index) {
		threads.emplace_back([&, index] {
			while (!go.load(std::memory_order_acquire)) {
				std::this_thread::yield();
			}
			connections[index] = p.OnChanged([index](const int&) { (void)index; });
		});
	}
	go.store(true, std::memory_order_release);
	for (auto& th : threads) {
		th.join();
	}
	aver::verify(p.ChangedSubscriberCount() == threadCount, "并发首次订阅全部登记");
	for (auto& conn : connections) {
		conn.Disconnect();
	}
	aver::verify(p.ChangedSubscriberCount() == 0, "并发订阅断开后计数归零");
}

// @brief 队列取消：跳过时复位 queued；异常中途退出时取消记录保留。
void test_queue_cancel_and_exception_safety() {
	common::PropertyChangeQueue q;
	auto queued = std::make_shared<std::atomic<bool>>(false);
	common::PropertyDispatchItem view;
	int direct = 0;
	view.context = &direct;
	view.dispatch = +[](void* context) { ++*static_cast<int*>(context); };
	aver::verify(q.Post(view, 41, queued), "取消测试项入队");
	queued->store(true, std::memory_order_release);
	q.Cancel(41);
	aver::verify(q.Drain() == 0, "被取消项不计入 drained");
	aver::verify(!queued->load(std::memory_order_acquire), "取消跳过的项复位 queued 标志");
	aver::verify(direct == 0, "被取消项不调用回调");

	common::PropertyChangeQueue exq;
	auto q1 = std::make_shared<std::atomic<bool>>(false);
	auto q2 = std::make_shared<std::atomic<bool>>(false);
	exq.Post(view, 1, q1);
	exq.Post(view, 2, q2);
	q1->store(true, std::memory_order_relaxed);
	q2->store(true, std::memory_order_relaxed);
	exq.Cancel(2);
	int sink_calls = 0;
	exq.SetSink(+[](void* context, common::PropertyDispatchItem*) {
		int* calls = static_cast<int*>(context);
		++*calls;
		if (*calls == 1) {
			throw 7;
		}
	}, &sink_calls);
	bool threw = false;
	try {
		exq.Drain();
	}
	catch (int) {
		threw = true;
	}
	aver::verify(threw && sink_calls == 1, "sink 异常中途退出 Drain");
	exq.SetSink(nullptr, nullptr);
	aver::verify(exq.Drain() == 0, "异常后未处理的取消项仍被跳过");
	aver::verify(!q2->load(std::memory_order_acquire), "异常后取消项仍复位 queued");
	aver::verify(!q1->load(std::memory_order_acquire), "已派发项也已复位 queued");
}

// @brief 订阅表回收：断开唯一订阅后旧表与回调捕获立即释放。
void test_subscriber_table_reclamation() {
	common::Property<int> p(0);
	std::weak_ptr<int> weak;
	{
		auto payload = std::make_shared<int>(5);
		weak = payload;
		auto conn = p.OnChanged([payload](const int&) {});
		conn.Disconnect();
		payload.reset();
	}
	aver::verify(weak.expired(), "断开唯一订阅后旧表立即回收并释放回调捕获");
}

// @brief 读线程持旧表期间断开全部订阅：旧表等到读线程退出后才回收。
void test_dispatch_table_retired_while_reading() {
	common::PropertyChangeQueue q;
	common::PropertyDispatchScope scope(&q);
	common::Property<int> p(0);
	std::binary_semaphore entered{ 0 };
	std::binary_semaphore proceed{ 0 };
	auto payload = std::make_shared<int>(33);
	std::weak_ptr<int> weak = payload;
	common::Connection a = p.OnChanged([&](const int&) {
		entered.release();
		proceed.acquire();
	});
	common::Connection b = p.OnChanged([payload](const int&) {});
	payload.reset();
	p = 1;
	std::thread drainer([&] { q.Drain(); });
	entered.acquire();
	a.Disconnect();
	b.Disconnect();
	aver::verify(!weak.expired(), "读线程持旧表期间回调捕获仍存活");
	proceed.release();
	drainer.join();
	aver::verify(weak.expired(), "读线程退出后旧表立即回收");
}

// @brief 跨线程写入只更新快照与脏标记，宿主线程 CommitPending 统一通知一次。
void test_cross_thread_commit_on_host() {
	test_host host;
	host.on_host_thread = true;
	common::Property<int> p(4);
	p.AttachHost(&host);
	int hits = 0;
	int last = 0;
	int dirty = 0;
	auto conn = p.OnChanged([&](const int& value) {
		++hits;
		last = value;
	});
	auto dirty_token = p.AddOnDirty([&dirty] { ++dirty; });
	host.on_host_thread = false;
	p = 9;
	aver::verify(p.ForeignWriterSeen(), "跨线程写入置位 ForeignWriterSeen");
	aver::verify(hits == 0 && dirty == 0, "跨线程写入不在写线程直接触发宿主回调");
	aver::verify(host.frame_requests == 1, "跨线程写入请求宿主帧");
	host.on_host_thread = true;
	aver::verify(p.CommitPending(), "宿主 CommitPending 提交跨线程写入");
	aver::verify(p.Get() == 9 && hits == 1 && last == 9 && dirty == 1,
		"CommitPending 只触发一次订阅与一次脏回调");
	host.on_host_thread = false;
	p = 9;
	host.on_host_thread = true;
	aver::verify(!p.CommitPending() && hits == 1 && dirty == 1,
		"提交与已提交值相同的跨线程写入不再通知");
	(void)dirty_token;
}

// @brief PropertyCallback 只接受 nothrow move constructible 的回调类型。
void test_property_callback_constraints() {
	struct throwing_move_callback {
		throwing_move_callback() = default;
		throwing_move_callback(const throwing_move_callback&) = delete;
		throwing_move_callback(throwing_move_callback&&) noexcept(false) {}
		void operator()() {}
	};
	static_assert(!std::is_constructible_v<common::PropertyCallback, throwing_move_callback>,
		"PropertyCallback 必须要求可调用对象 nothrow move constructible");
	aver::verify(true, "PropertyCallback 约束检查通过");
}

// @brief property 模块自测入口。
export void run() {
	test_value_accessors_and_move();
	test_assignment_equality_interceptor_comparator();
	test_mutation_and_silent_paths();
	test_initializer_list_and_dirty_callbacks();
	test_changed_involve_and_touch();
	test_subscription_lifecycle();
	test_reentrant_and_tombstone_compaction();
	test_lifetime_token();
	test_attach_host();
	test_property_change_queue();
	test_dispatch_scope_and_deferred_dispatch();
	test_batch_api();
	test_view_property();
	test_concurrent_read_write();
	test_snapshot_lease_across_overwrites();
	test_snapshot_lease_outlives_property();
	test_concurrent_registry_creation();
	test_queue_cancel_and_exception_safety();
	test_subscriber_table_reclamation();
	test_dispatch_table_retired_while_reading();
	test_cross_thread_commit_on_host();
	test_property_callback_constraints();
}

} // namespace property
} // namespace Test
