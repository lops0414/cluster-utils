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

	// @brief 引用视图形态：包装 getter/setter，可带写拦截与变更回调（如 async::thread_pool::thread_count）。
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
			: getter_(std::move(getter)) {}

		Property(Getter getter, Setter setter)
			: getter_(std::move(getter)), setter_(std::move(setter)) {}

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

		void ChangedInvolve(ChangedCallback callback) { changed_ = std::move(callback); }
		void SetWriteInterceptor(WriteInterceptor interceptor) { interceptor_ = std::move(interceptor); }
		[[nodiscard]] bool HasWriteInterceptor() const { return static_cast<bool>(interceptor_); }
		operator T() const { return getter_ ? getter_() : T{}; }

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
	inline thread_local LifetimeState* t_currentLifetime = nullptr;

	// @brief 生命周期状态：失效后阻止在途回调继续执行。
	struct LifetimeState {
		std::atomic<bool> active{ true };
		std::atomic<int> inFlight{ 0 };

		[[nodiscard]] bool Active() const noexcept {
			return active.load(std::memory_order_acquire);
		}

		void Invalidate() noexcept {
			active.store(false, std::memory_order_release);
			const int self = (t_currentLifetime == this) ? 1 : 0;
			for (;;) {
				const int count = inFlight.load(std::memory_order_acquire);
				if (count <= self) return;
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

	// @brief 侵入式引用计数基类：供订阅注册中心跨线程无锁持有与就地释放。
	struct RegistryBase {
		std::atomic<std::size_t> refs{ 1 };

		RegistryBase() = default;
		virtual ~RegistryBase() = default;
		RegistryBase(const RegistryBase&) = delete;
		RegistryBase& operator=(const RegistryBase&) = delete;

		void Retain() noexcept { refs.fetch_add(1, std::memory_order_relaxed); }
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
			if (ptr_ != nullptr) ptr_->Retain();
		}
		RegistryHandle(const RegistryHandle& other) noexcept : ptr_(other.ptr_) {
			if (ptr_ != nullptr) ptr_->Retain();
		}
		RegistryHandle(RegistryHandle&& other) noexcept
			: ptr_(std::exchange(other.ptr_, nullptr)) {}

		RegistryHandle& operator=(const RegistryHandle& other) noexcept {
			if (this != &other) reset(other.ptr_);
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
		~RegistryHandle() { reset(); }

		void reset(RegistryBase* ptr = nullptr) noexcept {
			// 修复原实现 exchange(ptr_, nullptr) 导致传入非空指针时泄漏的 bug。
			RegistryBase* previous = std::exchange(ptr_, ptr);
			if (ptr != nullptr) ptr->Retain();
			if (previous != nullptr) previous->Release();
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

		[[nodiscard]] bool Active() const noexcept {
			if (!active.load(std::memory_order_acquire)) return false;
			const LifetimeState* life = lifetime.get();
			return life == nullptr || life->Active();
		}

		void Disconnect() {
			active.store(false, std::memory_order_release);
			if (!hookArmed.exchange(false, std::memory_order_acq_rel)) return;
			void (*hook)(void*, ConnectionToken*) = onDisconnect;
			void* context = onDisconnectContext;
			if (hook != nullptr) hook(context, this);
			registryKeepAlive.reset();
		}

		void DetachHook() noexcept {
			if (!hookArmed.load(std::memory_order_relaxed)) return;
			if (!hookArmed.exchange(false, std::memory_order_acq_rel)) return;
			active.store(false, std::memory_order_release);
			registryKeepAlive.reset();
		}
	};

	// @brief 回调执行期作用域：阻塞生命周期失效直到回调退出。
	class LifetimeCallbackScope {
	public:
		explicit LifetimeCallbackScope(LifetimeState* state) noexcept
			: state_(state), previous_(t_currentLifetime) {
			if (state_ != nullptr) {
				state_->inFlight.fetch_add(1, std::memory_order_acq_rel);
				t_currentLifetime = state_;
			}
		}

		~LifetimeCallbackScope() noexcept {
			if (state_ != nullptr) {
				t_currentLifetime = previous_;
				state_->inFlight.fetch_sub(1, std::memory_order_acq_rel);
				// 仅在已失效时唤醒等待方，消除热路径无条件 notify 系统调用。
				if (!state_->active.load(std::memory_order_acquire)) {
					state_->inFlight.notify_all();
				}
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
		if (!token.Active()) return false;
		LifetimeState* life = token.lifetime.get();
		LifetimeCallbackScope scope(life);
		if (life != nullptr && !token.Active()) return false;
		callback();
		return true;
	}

	template <typename Callback>
	inline bool InvokeIfAlive(LifetimeState* state, Callback&& callback) {
		if (state != nullptr && !state->Active()) return false;
		LifetimeCallbackScope scope(state);
		if (state != nullptr && !state->Active()) return false;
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

		[[nodiscard]] bool Alive() const noexcept {
			return alive == nullptr || alive->Active();
		}

		void DispatchNow() const {
			if (dispatch == nullptr) return;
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
			while (TryPop(item)) item = Pending{};
			CancelNode* node = cancelHead_.exchange(nullptr, std::memory_order_acq_rel);
			while (node != nullptr) {
				CancelNode* next = node->next;
				delete node;
				node = next;
			}
		}

		PropertyChangeQueue(const PropertyChangeQueue&) = delete;
		PropertyChangeQueue& operator=(const PropertyChangeQueue&) = delete;

		void SetSink(Sink sink, void* context) { sinkContext_ = context; sink_ = sink; }
		[[nodiscard]] Sink GetSink() const noexcept { return sink_; }

		bool Post(const PropertyDispatchItem& view, std::uint64_t id,
			const std::shared_ptr<std::atomic<bool>>& queued) {
			if (!TryPush(view, id, queued)) {
				rejected_.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			posted_.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		void Cancel(std::uint64_t id) {
			auto* node = new CancelNode{ id, cancelHead_.load(std::memory_order_relaxed) };
			while (!cancelHead_.compare_exchange_weak(node->next, node,
				std::memory_order_release, std::memory_order_relaxed)) {}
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

			CancelNode* node = cancelHead_.exchange(nullptr, std::memory_order_acq_rel);
			while (node != nullptr) {
				canceledIds_.push_back(node->id);
				CancelNode* next = node->next;
				delete node;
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
					if (item.queued) item.queued->store(false, std::memory_order_release);
					skipped_.fetch_add(1, std::memory_order_relaxed);
					item = Pending{};
					continue;
				}
				if (item.queued) item.queued->store(false, std::memory_order_release);
				try {
					if (sink_ != nullptr) {
						if (item.view.Alive()) sink_(sinkContext_, &item.view);
					} else {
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

		[[nodiscard]] std::uint64_t PostedCount() const noexcept { return posted_.load(std::memory_order_relaxed); }
		[[nodiscard]] std::uint64_t DrainedCount() const noexcept { return drained_.load(std::memory_order_relaxed); }
		[[nodiscard]] std::uint64_t RejectedCount() const noexcept { return rejected_.load(std::memory_order_relaxed); }
		[[nodiscard]] std::uint64_t CanceledCount() const noexcept { return canceled_.load(std::memory_order_relaxed); }

		[[nodiscard]] std::size_t PendingApprox() const noexcept {
			const std::uint64_t posted = posted_.load(std::memory_order_relaxed);
			const std::uint64_t drained = drained_.load(std::memory_order_relaxed);
			const std::uint64_t skipped = skipped_.load(std::memory_order_relaxed);
			return posted > drained + skipped ? static_cast<std::size_t>(posted - drained - skipped) : 0;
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
				const auto difference = static_cast<std::ptrdiff_t>(sequence) - static_cast<std::ptrdiff_t>(position);
				if (difference == 0) {
					if (enqueuePos_.compare_exchange_weak(position, position + 1,
						std::memory_order_relaxed, std::memory_order_relaxed)) {
						cell.slot.view = view;
						cell.slot.id = id;
						cell.slot.queued = queued;
						cell.sequence.store(position + 1, std::memory_order_release);
						return true;
					}
				} else if (difference < 0) {
					return false;
				} else {
					position = enqueuePos_.load(std::memory_order_relaxed);
				}
			}
		}

		bool TryPop(Pending& out) {
			std::size_t position = dequeuePos_.load(std::memory_order_relaxed);
			for (;;) {
				Cell& cell = cells_[position % kCapacity];
				const std::size_t sequence = cell.sequence.load(std::memory_order_acquire);
				const auto difference = static_cast<std::ptrdiff_t>(sequence) - static_cast<std::ptrdiff_t>(position + 1);
				if (difference == 0) {
					out = std::move(cell.slot);
					dequeuePos_.store(position + 1, std::memory_order_relaxed);
					cell.sequence.store(position + kCapacity, std::memory_order_release);
					return true;
				}
				if (difference < 0) return false;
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
		explicit PropertyDispatchScope(PropertyChangeQueue* queue) noexcept
			: previous_(t_currentPropertyQueue) { t_currentPropertyQueue = queue; }
		~PropertyDispatchScope() noexcept { t_currentPropertyQueue = previous_; }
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
		LifetimeToken() : state_(std::make_shared<LifetimeState>()) {}
		~LifetimeToken() { Invalidate(); }
		LifetimeToken(const LifetimeToken&) = delete;
		LifetimeToken& operator=(const LifetimeToken&) = delete;
		LifetimeToken(LifetimeToken&&) = delete;
		LifetimeToken& operator=(LifetimeToken&&) = delete;

		void Invalidate() { if (state_) state_->Invalidate(); }
		[[nodiscard]] bool Valid() const noexcept { return state_ && state_->Active(); }
		[[nodiscard]] std::shared_ptr<LifetimeState> State() const { return state_; }
	private:
		std::shared_ptr<LifetimeState> state_;
	};

	// @brief 非 RAII 订阅句柄，断开需显式调用 Disconnect。
	class Subscription {
	public:
		Subscription() = default;
		explicit Subscription(std::shared_ptr<ConnectionToken> token) : token_(std::move(token)) {}
		Subscription(Subscription&&) noexcept = default;
		Subscription& operator=(Subscription&&) noexcept = default;
		Subscription(const Subscription&) = delete;
		Subscription& operator=(const Subscription&) = delete;
		~Subscription() = default;

		void Disconnect() { if (token_) token_->Disconnect(); }
		[[nodiscard]] bool Connected() const noexcept { return token_ && token_->Active(); }
	private:
		friend class Connection;
		std::shared_ptr<ConnectionToken> TakeToken() noexcept { return std::move(token_); }
		std::shared_ptr<ConnectionToken> token_;
	};

	// @brief RAII 连接句柄，析构自动断开订阅。
	class Connection {
	public:
		Connection() = default;
		explicit Connection(std::shared_ptr<ConnectionToken> token) : token_(std::move(token)) {}
		Connection(Subscription&& subscription) : token_(subscription.TakeToken()), armed_(true) {}
		Connection(Connection&& other) noexcept
			: token_(std::move(other.token_)), armed_(std::exchange(other.armed_, false)) {}
		Connection& operator=(Connection&& other) noexcept {
			if (this != &other) {
				Disconnect();
				token_ = std::move(other.token_);
				armed_ = std::exchange(other.armed_, false);
			}
			return *this;
		}
		Connection(const Connection&) = delete;
		Connection& operator=(const Connection&) = delete;
		~Connection() { if (armed_) Disconnect(); }

		void Disconnect() {
			if (token_) token_->Disconnect();
			armed_ = false;
		}
		[[nodiscard]] bool Connected() const noexcept { return token_ && token_->Active(); }
		struct ArmedTag {};
		Connection(std::shared_ptr<ConnectionToken> token, ArmedTag)
			: token_(std::move(token)), armed_(true) {}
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
		PropertyCallback(PropertyCallback&& other) noexcept { MoveFrom(std::move(other)); }
		PropertyCallback& operator=(PropertyCallback&& other) noexcept {
			if (this != &other) {
				Reset();
				MoveFrom(std::move(other));
			}
			return *this;
		}
		~PropertyCallback() { Reset(); }

		template <typename Callback>
			requires (std::is_invocable_r_v<void, std::decay_t<Callback>&> &&
			          sizeof(std::decay_t<Callback>) <= InlineBytes &&
			          alignof(std::decay_t<Callback>) <= alignof(std::max_align_t) &&
			          std::is_nothrow_move_constructible_v<std::decay_t<Callback>>)
		PropertyCallback(Callback&& callback) { Emplace(std::forward<Callback>(callback)); }

		explicit operator bool() const noexcept { return invoke_ != nullptr; }
		void operator()() { if (invoke_) invoke_(storage_); }

		template <typename Owner>
		static PropertyCallback Bind(Owner* owner, void (Owner::*method)()) {
			return PropertyCallback([owner, method]() { (owner->*method)(); });
		}

	private:
		template <typename Callback>
		void Emplace(Callback&& callback) {
			using Stored = std::decay_t<Callback>;
			::new (storage_) Stored(std::forward<Callback>(callback));
			invoke_ = [](void* s) { (*static_cast<Stored*>(s))(); };
			destroy_ = [](void* s) { static_cast<Stored*>(s)->~Stored(); };
			move_ = [](void* src, void* dst) {
				::new (dst) Stored(std::move(*static_cast<Stored*>(src)));
				static_cast<Stored*>(src)->~Stored();
			};
		}
		void MoveFrom(PropertyCallback&& other) noexcept {
			if (!other.invoke_) return;
			other.move_(other.storage_, storage_);
			invoke_ = std::exchange(other.invoke_, nullptr);
			destroy_ = std::exchange(other.destroy_, nullptr);
			move_ = std::exchange(other.move_, nullptr);
		}
		void Reset() noexcept {
			if (destroy_) destroy_(storage_);
			invoke_ = nullptr; destroy_ = nullptr; move_ = nullptr;
		}

		alignas(std::max_align_t) unsigned char storage_[InlineBytes]{};
		void (*invoke_)(void*) = nullptr;
		void (*destroy_)(void*) = nullptr;
		void (*move_)(void*, void*) = nullptr;
	};

	struct PropertyCallbackToken {
		std::uint32_t id = 0;
		explicit operator bool() const noexcept { return id != 0; }
	};

	template <class X> inline constexpr bool IsStdVector = false;
	template <class E, class A> inline constexpr bool IsStdVector<std::vector<E, A>> = true;
	template <class> inline constexpr bool always_false_v = false;

	template <class T>
	struct DefaultEqual {
		bool operator()(const T& lhs, const T& rhs) const {
			if constexpr (requires { lhs == rhs; }) {
				return lhs == rhs;
			} else {
				static_assert(always_false_v<T>, "Property<T>: T 必须支持 operator==");
				return false;
			}
		}
	};

	// @brief 小平凡类型走原子槽，其余复用 utils.primitives 的 DCAS split_ref_slot。
	template <class T>
	inline constexpr bool kAtomicValueSlot = sizeof(T) <= 8
		&& std::is_trivially_copyable_v<T>
		&& std::is_copy_assignable_v<T>;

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

		AtomicValueSlot() noexcept {
			[[maybe_unused]] auto& pool = default_mpmc_pool_resource();
		}
		void Store(const T& value) noexcept { value_.store(value, std::memory_order_relaxed); }
		bool Load(T& out) const noexcept { out = value_.load(std::memory_order_relaxed); return true; }
		T Copy() const noexcept { return value_.load(std::memory_order_relaxed); }
		Lease Take() const noexcept { return Lease{ value_.load(std::memory_order_relaxed) }; }
		std::atomic<T> value_{};
	};

	// @brief 线程安全帧请求回调槽：直接复用无锁 DCAS split_ref_slot。
	class PropertyBatchRequestFrame {
	public:
		PropertyBatchRequestFrame() = default;
		PropertyBatchRequestFrame(const PropertyBatchRequestFrame& other) { set(other.slot_.copy()); }
		PropertyBatchRequestFrame& operator=(const PropertyBatchRequestFrame& other) {
			if (this != &other) set(other.slot_.copy());
			return *this;
		}
		PropertyBatchRequestFrame(PropertyBatchRequestFrame&& other) noexcept { MoveFrom(other); }
		PropertyBatchRequestFrame& operator=(PropertyBatchRequestFrame&& other) noexcept {
			if (this != &other) MoveFrom(other);
			return *this;
		}
		template <typename Fn>
			requires std::is_invocable_r_v<void, std::decay_t<Fn>&>
		PropertyBatchRequestFrame& operator=(Fn&& fn) {
			set(std::function<void()>(std::forward<Fn>(fn)));
			return *this;
		}
		void operator=(std::nullptr_t) noexcept { slot_.reset(); }
		[[nodiscard]] operator std::function<void()>() const { return slot_.copy(); }
		void operator()() const { if (auto fn = slot_.copy()) fn(); }
		[[nodiscard]] explicit operator bool() const { return static_cast<bool>(slot_.copy()); }

	private:
		void set(std::function<void()> fn) {
			if (fn) slot_.store(std::move(fn));
			else slot_.reset();
		}
		void MoveFrom(PropertyBatchRequestFrame& other) noexcept {
			auto l = other.slot_.take();
			other.slot_.reset();
			if (l && *l) slot_.store(*l);
			else slot_.reset();
		}
		split_ref_slot<std::function<void()>> slot_;
	};

	inline PropertyBatchRequestFrame g_propertyBatchRequestFrame;

	// @brief 值形态属性：宿主线程零拷贝读、非原子类型单拷贝发布、跨线程无锁 DCAS 租约读。
	template <ValueType T>
	class Property<T, false> {
	public:
		using Compare = bool (*)(const T&, const T&);
		using ChangedCallback = std::function<void(const T&)>;
		using WriteInterceptor = std::function<bool(const T&)>;
		using Slot = std::conditional_t<kAtomicValueSlot<T>, AtomicValueSlot<T>, split_ref_slot<T>>;
		using ValueLease = typename Slot::Lease;
		static constexpr std::size_t kInlineChangedSlots = 8;

	private:
#if defined(_MSC_VER)
		__declspec(noinline)
#else
		__attribute__((noinline))
#endif
		static const T& DefaultValue() noexcept {
			static const T empty{};
			return empty;
		}

		void InitCommitted(T value) {
			if constexpr (kAtomicValueSlot<T>) {
				committed_ = value;
				slot_.Store(committed_);
			} else {
				slot_.publish_replace(committed_, std::move(value));
			}
		}

		[[nodiscard]] const T& CommittedRef() const noexcept {
			if constexpr (kAtomicValueSlot<T>) {
				return committed_;
			} else {
				if (committed_.valid()) [[likely]] return committed_.value();
				return DefaultValue();
			}
		}

	public:
		Property() = default;

		Property(T initialValue) { InitCommitted(std::move(initialValue)); }

		template <typename Callback>
			requires std::is_invocable_r_v<void, std::decay_t<Callback>&>
		Property(T initialValue, Callback&& onDirty) {
			InitCommitted(std::move(initialValue));
			AddOnDirty(std::forward<Callback>(onDirty));
		}

		template <typename Callback>
			requires std::is_invocable_r_v<void, std::decay_t<Callback>&>
		Property(T initialValue, Callback&& onDirty, Compare compare) {
			InitCommitted(std::move(initialValue));
			UseEqualComparator(compare);
			AddOnDirty(std::forward<Callback>(onDirty));
		}

		template <class U>
			requires std::constructible_from<T, std::initializer_list<U>>
		Property(std::initializer_list<U> list) : Property(T(list)) {}

		template <class U>
			requires (IsStdVector<T> && !std::constructible_from<T, std::initializer_list<U>>
				&& std::constructible_from<typename T::value_type, const U&>)
		Property(std::initializer_list<U> list) : Property(T(list.begin(), list.end())) {}

		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property> && !std::same_as<std::remove_cvref_t<U>, T>) &&
			         std::constructible_from<T, U>
		Property(U&& value) : Property(T(std::forward<U>(value))) {}

		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property>) && std::constructible_from<T, U>
		Property(U&& value, Compare compare) {
			InitCommitted(T(std::forward<U>(value)));
			UseEqualComparator(compare);
		}

		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property>) && std::constructible_from<T, U>
		Property(U&& value, WriteInterceptor interceptor, Compare compare) {
			InitCommitted(T(std::forward<U>(value)));
			UseEqualComparator(compare);
			SetWriteInterceptor(std::move(interceptor));
		}

		Property(const Property&) = delete;
		Property& operator=(const Property&) = delete;

		Property(Property&& other) noexcept
			: compare_(other.compare_)
			, host_(other.host_)
			, dirty_(other.dirty_.load(std::memory_order_relaxed))
			, cold_(std::move(other.cold_)) {
			aver::verify(!other.attached_.load(std::memory_order_acquire),
				"Property 在 attach 之后被移动：派发视图持有 this，移动会让它悬垂");
			aver::verify(other.registry_.load(std::memory_order_acquire) == nullptr,
				"Property 在存在订阅者时被移动：订阅视图与队列项持有原对象指针");
			if constexpr (kAtomicValueSlot<T>) {
				committed_ = std::move(other.committed_);
				slot_.Store(committed_);
			} else {
				if (other.committed_) {
					slot_.publish_replace(committed_, *other.committed_);
				}
			}
			other.ResetToDetached();
		}

		Property& operator=(Property&&) = delete;

		~Property() {
			ChangedRegistry* registry = registry_.exchange(nullptr, std::memory_order_acq_rel);
			if (registry == nullptr) return;
			registry->owner.store(nullptr, std::memory_order_release);
			if (registry->alive) registry->alive->Invalidate();
			ReleaseChangedRegistry(*registry);
			registry->Release();
		}

		void AttachHost(PropertyHost* host) {
			host_ = host;
			attached_.store(true, std::memory_order_release);
			if constexpr (kAtomicValueSlot<T>) {
				slot_.Store(committed_);
			} else if (committed_) {
				slot_.publish_replace(committed_, *committed_);
			}
		}

		[[nodiscard]] bool Attached() const noexcept { return attached_.load(std::memory_order_acquire); }

		[[noreturn]]
#if defined(_MSC_VER)
		__declspec(noinline)
#else
		__attribute__((noinline))
#endif
		static void VerifyFailed(const char* msg,
			std::source_location loc = std::source_location::current()) noexcept {
			aver::verify(false, aver::source_msg(msg, loc));
			std::abort();
		}

		const T& Get() const {
			if (host_ != nullptr) [[unlikely]] {
				if (!host_->IsHostThread()) [[unlikely]] {
					VerifyFailed("Property::Get() 只能在宿主/渲染线程调用；跨线程读请用 operator T() / PeekCopy()");
				}
			}
			return CommittedRef();
		}

		operator T() const { return PeekCopy(); }

		T PeekCopy() const {
			if (host_ != nullptr && host_->IsHostThread()) return CommittedRef();
			return slot_.Copy();
		}

		ValueLease PeekLease() const { return slot_.Take(); }
		const T* operator->() const { return &Get(); }

		Property& operator=(const T& value) { Assign(value); return *this; }
		Property& operator=(T&& value) { Assign(std::move(value)); return *this; }

		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property>) && std::constructible_from<T, U>
		Property& operator=(U&& value) { Assign(T(std::forward<U>(value))); return *this; }

		template <typename Mutator>
		decltype(auto) Mutate(Mutator&& mutator) {
			T next = PeekCopy();
			if constexpr (std::is_void_v<std::invoke_result_t<Mutator, T&>>) {
				mutator(next);
				Assign(std::move(next));
				return;
			} else {
				auto result = mutator(next);
				Assign(std::move(next));
				return result;
			}
		}

		void Touch() { NotifyDirty(); }
		void ChangedInvolve(ChangedCallback callback) { EnsureCold()->changedSync = std::move(callback); }

		template <typename Value>
		void StoreSilently(Value&& value) {
			if (host_ != nullptr) [[unlikely]] {
				if (!host_->IsHostThread()) [[unlikely]] {
					VerifyFailed("Property::StoreSilently() 只能在宿主/渲染线程调用");
				}
			}
			if constexpr (kAtomicValueSlot<T>) {
				committed_ = std::forward<Value>(value);
				slot_.Store(committed_);
			} else {
				slot_.publish_replace(committed_, std::forward<Value>(value));
			}
		}

		template <typename Mutator>
		void MutateSilently(Mutator&& mutator) {
			if (host_ != nullptr) [[unlikely]] {
				if (!host_->IsHostThread()) [[unlikely]] {
					VerifyFailed("Property::MutateSilently() 只能在宿主/渲染线程调用");
				}
			}
			if constexpr (kAtomicValueSlot<T>) {
				mutator(committed_);
				slot_.Store(committed_);
			} else {
				T next = CommittedRef();
				mutator(next);
				slot_.publish_replace(committed_, std::move(next));
			}
		}

		template <typename Callback>
			requires (std::is_invocable_v<std::decay_t<Callback>&, const T&> || std::is_invocable_v<std::decay_t<Callback>&>)
		Connection OnChanged(Callback&& callback) {
			return AddChangedSubscriber(nullptr, MakeChangedCallback(std::forward<Callback>(callback)));
		}

		template <typename Callback>
			requires (std::is_invocable_v<std::decay_t<Callback>&, const T&> || std::is_invocable_v<std::decay_t<Callback>&>)
		Connection OnChanged(LifetimeToken& lifetime, Callback&& callback) {
			return AddChangedSubscriber(lifetime.State(), MakeChangedCallback(std::forward<Callback>(callback)));
		}

		template <typename Callback>
			requires std::is_invocable_r_v<void, std::decay_t<Callback>&>
		PropertyCallbackToken BindOnDirty(Callback&& onDirty) {
			ClearCallbacks();
			return AddOnDirty(std::forward<Callback>(onDirty));
		}

		template <typename Callback>
			requires std::is_invocable_r_v<void, std::decay_t<Callback>&>
		PropertyCallbackToken AddOnDirty(Callback&& onDirty) {
			PropertyCallback callback(std::forward<Callback>(onDirty));
			if (!callback) return {};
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

		bool RemoveOnDirty(PropertyCallbackToken token) {
			if (!token || cold_ == nullptr) return false;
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
				if (cold_ != nullptr) cold_->interceptor = nullptr;
				return;
			}
			EnsureCold()->interceptor = std::move(interceptor);
		}
		[[nodiscard]] bool HasWriteInterceptor() const noexcept {
			return cold_ != nullptr && static_cast<bool>(cold_->interceptor);
		}
		void UseEqualComparator(Compare compare) noexcept { compare_ = compare; }

		[[nodiscard]] std::uint64_t RejectedCount() const {
			RegistryHandle registry(registry_.load(std::memory_order_acquire));
			if (!registry) return 0;
			return static_cast<ChangedRegistry*>(registry.get())->rejected.load(std::memory_order_relaxed);
		}

		[[nodiscard]] std::size_t ChangedSubscriberCount() const {
			RegistryHandle registry(registry_.load(std::memory_order_acquire));
			if (!registry) return 0;
			ChangedRegistry* raw = static_cast<ChangedRegistry*>(registry.get());
			ChangedTable* table = raw->table.acquire();
			if (table == nullptr) return 0;
			const std::size_t size = table->Size();
			std::size_t count = 0;
			for (std::size_t index = 0; index < size; ++index) {
				const ChangedEntry& entry = table->Entries()[index];
				if (entry.token && entry.token->Active()) ++count;
			}
			ChangedTableSlot::release(table);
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
		[[nodiscard]] bool ForeignWriterSeen() const noexcept {
			return foreignWriter_.load(std::memory_order_acquire);
		}

		// @brief 宿主帧末提交跨线程写入的待处理值（尊重写拦截器且非原子类型零拷贝）。
		bool CommitPending() {
			if (host_ != nullptr) [[unlikely]] {
				if (!host_->IsHostThread()) [[unlikely]] {
					VerifyFailed("Property::CommitPending() 只能在宿主/渲染线程调用");
				}
			}
			if (!dirty_.exchange(false, std::memory_order_acq_rel)) return false;
			ValueLease lease = slot_.Take();
			if (!lease) {
				dirty_.store(true, std::memory_order_release);
				return false;
			}
			Cold* cold = cold_.get();
			if (cold != nullptr && cold->interceptor && cold->interceptor(*lease)) {
				return false;
			}
			if (Equal(CommittedRef(), *lease)) return false;
			if constexpr (kAtomicValueSlot<T>) {
				committed_ = *lease;
			} else {
				committed_ = std::move(lease);
			}
			NotifyDirty();
			if (cold != nullptr && cold->changedSync) cold->changedSync(CommittedRef());
			if (hasSubscribers_.load(std::memory_order_acquire)) PublishChangedSlow();
			return true;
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
		};

		Cold* EnsureCold() {
			if (!cold_) cold_ = std::make_unique<Cold>();
			return cold_.get();
		}

		void ResetToDetached() noexcept {
			if constexpr (kAtomicValueSlot<T>) {
				committed_ = T{};
				slot_.Store(committed_);
			} else {
				committed_.reset();
				slot_.reset();
			}
			host_ = nullptr;
			attached_.store(false, std::memory_order_release);
			cold_.reset();
		}

		void NotifyDirty() {
			Cold* cold = cold_.get();
			if (cold == nullptr) return;
			if (cold->primaryCallback) cold->primaryCallback();
			for (auto* node = cold->extraCallbacks.get(); node; node = node->next.get()) {
				if (node->callback) node->callback();
			}
		}

		void ClearCallbacks() noexcept {
			Cold* cold = cold_.get();
			if (cold == nullptr) return;
			cold->primaryCallback = {};
			cold->primaryCallbackId = 0;
			cold->extraCallbacks.reset();
		}

		[[nodiscard]] bool Equal(const T& lhs, const T& rhs) const {
			if (compare_ == nullptr) [[likely]] return DefaultEqual<T>{}(lhs, rhs);
			return compare_(lhs, rhs);
		}

		template <typename Value>
		void Assign(Value&& value) {
			if (host_ != nullptr) [[unlikely]] {
				if (!host_->IsHostThread()) [[unlikely]] {
					AssignCrossThreadSlow(std::forward<Value>(value));
					return;
				}
			}
			if constexpr (std::is_same_v<std::remove_cvref_t<Value>, T>) {
				if (cold_ != nullptr) [[unlikely]] {
					if (cold_->interceptor && cold_->interceptor(value)) return;
				}
				if (Equal(CommittedRef(), value)) return;
				AssignCommitSlow(std::forward<Value>(value));
			} else {
				AssignConvertSlow(std::forward<Value>(value));
			}
		}

		template <typename Value>
#if defined(_MSC_VER)
		__declspec(noinline)
#else
		__attribute__((noinline))
#endif
		void AssignCrossThreadSlow(Value&& value) {
			if constexpr (std::is_same_v<std::remove_cvref_t<Value>, T>) {
				AssignCrossThread(std::forward<Value>(value));
			} else {
				AssignCrossThread(T(std::forward<Value>(value)));
			}
		}

		template <typename Value>
#if defined(_MSC_VER)
		__declspec(noinline)
#else
		__attribute__((noinline))
#endif
		void AssignCommitSlow(Value&& value) {
			if constexpr (kAtomicValueSlot<T>) {
				slot_.Store(value);
				committed_ = std::forward<Value>(value);
			} else {
				slot_.publish_replace(committed_, std::forward<Value>(value));
			}
			if (cold_ != nullptr) [[unlikely]] {
				NotifyDirty();
				if (cold_->changedSync) cold_->changedSync(CommittedRef());
			}
			if (hasSubscribers_.load(std::memory_order_acquire)) PublishChangedSlow();
		}

		template <typename Value>
#if defined(_MSC_VER)
		__declspec(noinline)
#else
		__attribute__((noinline))
#endif
		void AssignConvertSlow(Value&& value) {
			T typed(std::forward<Value>(value));
			if (cold_ != nullptr) [[unlikely]] {
				if (cold_->interceptor && cold_->interceptor(typed)) return;
			}
			if (Equal(CommittedRef(), typed)) return;
			AssignCommitSlow(std::move(typed));
		}

		template <typename Value>
		void AssignCrossThread(Value&& typed) {
			foreignWriter_.store(true, std::memory_order_release);
			slot_.Store(std::forward<Value>(typed));
			dirty_.store(true, std::memory_order_release);
			if (host_ != nullptr) host_->RequestFrame();
		}

		template <typename Callback>
		static ChangedCallback MakeChangedCallback(Callback&& callback) {
			if constexpr (std::is_invocable_v<std::decay_t<Callback>&, const T&>) {
				return ChangedCallback(std::forward<Callback>(callback));
			} else {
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
			std::atomic<std::int64_t> state{ 0 };
			std::atomic<std::size_t> count{ 0 };
			std::size_t capacity = 0;

			[[nodiscard]] std::size_t Size() const noexcept { return count.load(std::memory_order_acquire); }
			[[nodiscard]] ChangedEntry* Entries() noexcept { return reinterpret_cast<ChangedEntry*>(this + 1); }
			[[nodiscard]] const ChangedEntry* Entries() const noexcept { return reinterpret_cast<const ChangedEntry*>(this + 1); }
		};

		struct ChangedTableDeleter {
			void operator()(ChangedTable* table) const noexcept {
				if (table == nullptr) return;
				const std::size_t size = table->Size();
				const std::size_t bytes = sizeof(ChangedTable) + table->capacity * sizeof(ChangedEntry);
				ChangedEntry* entries = table->Entries();
				for (std::size_t index = 0; index < size; ++index) entries[index].~ChangedEntry();
				table->~ChangedTable();
				default_mpmc_pool_resource().deallocate_fast(table, bytes, alignof(ChangedTable));
			}
		};

		using ChangedTableSlot = split_ptr_slot<ChangedTable, ChangedTableDeleter>;

		static ChangedTable* CreateChangedTable(std::size_t capacity) {
			const std::size_t bytes = sizeof(ChangedTable) + capacity * sizeof(ChangedEntry);
			void* raw = default_mpmc_pool_resource().allocate_fast(bytes, alignof(ChangedTable));
			ChangedTable* table = ::new (raw) ChangedTable{};
			table->capacity = capacity;
			return table;
		}

		using LockGuard = std::lock_guard<atomic_lock>;

		// @brief 订阅表与派发注册中心：直接复用 split_ptr_slot 实现 DCAS 分片引用计数即时回收。
		struct ChangedRegistry : RegistryBase {
			atomic_lock lock{};
			ChangedTableSlot table{};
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
				ChangedTable* current = table.raw();
				const std::size_t size = current != nullptr ? current->Size() : 0;
				std::size_t kept = 0;
				for (std::size_t i = 0; i < size; ++i) {
					const ChangedEntry& e = current->Entries()[i];
					if (e.token && e.token->Active()) ++kept;
				}
				if (kept == 0) {
					for (std::size_t i = 0; i < size; ++i) {
						const ChangedEntry& e = current->Entries()[i];
						if (e.token) { e.token->inTable = false; e.token->DetachHook(); }
					}
					if (advertised != nullptr) advertised->store(false, std::memory_order_release);
					table.publish(nullptr);
					liveCount = 0; staleCount = 0;
					return;
				}
				ChangedTable* next = CreateChangedTable(kept);
				std::size_t out = 0;
				for (std::size_t i = 0; i < size; ++i) {
					const ChangedEntry& e = current->Entries()[i];
					if (e.token && e.token->Active()) {
						::new (static_cast<void*>(next->Entries() + out)) ChangedEntry(e);
						++out;
					} else if (e.token) {
						e.token->inTable = false; e.token->DetachHook();
					}
				}
				next->count.store(out, std::memory_order_release);
				table.publish(next);
				liveCount = out; staleCount = 0;
			}

			void RemoveSubscriber(ConnectionToken* who) {
				if (who == nullptr) return;
				LockGuard guard(lock);
				if (!who->inTable) return;
				who->inTable = false;
				if (liveCount > 0) --liveCount;
				++staleCount;
				if (liveCount == 0) { CompactLocked(); return; }
				ChangedTable* current = table.raw();
				const std::size_t size = current != nullptr ? current->Size() : 0;
				if (staleCount >= 4 && staleCount * 2 >= size) CompactLocked();
			}
		};

		static atomic_lock& RegistryCreateLock() {
			static atomic_lock lock{};
			return lock;
		}

		ChangedRegistry* EnsureChangedRegistry() {
			ChangedRegistry* existing = registry_.load(std::memory_order_acquire);
			if (existing != nullptr) return existing;
			LockGuard guard(RegistryCreateLock());
			existing = registry_.load(std::memory_order_acquire);
			if (existing != nullptr) return existing;
			auto* fresh = new ChangedRegistry();
			fresh->dispatchId = NextPropertyDispatchId().fetch_add(1, std::memory_order_relaxed);
			fresh->alive = std::make_shared<LifetimeState>();
			fresh->queued = std::make_shared<std::atomic<bool>>(false);
			fresh->owner.store(this, std::memory_order_release);
			fresh->advertised = &hasSubscribers_;
			PropertyChangeQueue* queue = CurrentPropertyDispatchQueue();
			fresh->queue = queue ? queue : DefaultPropertyDispatchQueue();
			registry_.store(fresh, std::memory_order_release);
			return fresh;
		}

		static void ReleaseChangedSlot(void* context, ConnectionToken* token) {
			static_cast<ChangedRegistry*>(context)->RemoveSubscriber(token);
		}

		Connection AddChangedSubscriber(std::shared_ptr<LifetimeState> lifetime, ChangedCallback callback) {
			if (!callback) return {};
			std::pmr::polymorphic_allocator<ConnectionToken> tokenAlloc(&default_mpmc_pool_resource());
			auto token = std::allocate_shared<ConnectionToken>(tokenAlloc);
			token->lifetime = std::move(lifetime);
			const bool hasLifetime = token->lifetime != nullptr;

			ChangedRegistry* raw = EnsureChangedRegistry();

			{
				LockGuard guard(raw->lock);
				ChangedTable* current = raw->table.raw();
				const std::size_t size = current != nullptr ? current->Size() : 0;
				if (raw->liveCount >= kInlineChangedSlots) NoteChangedSlotHeapAllocation();

				if (current != nullptr && current->capacity > size) {
					::new (static_cast<void*>(current->Entries() + size)) ChangedEntry{ token, std::move(callback), hasLifetime };
					current->count.store(size + 1, std::memory_order_release);
					++raw->liveCount;
					token->inTable = true;
				} else {
					const std::size_t liveNow = raw->liveCount;
					const std::size_t capacity = liveNow == 0 ? 2
						: (liveNow > std::numeric_limits<std::size_t>::max() / 2 ? liveNow + 1 : liveNow * 2);
					ChangedTable* next = CreateChangedTable(capacity);
					std::size_t live = 0;
					for (std::size_t i = 0; i < size; ++i) {
						const ChangedEntry& e = current->Entries()[i];
						if (e.token && e.token->Active()) {
							::new (static_cast<void*>(next->Entries() + live)) ChangedEntry(e);
							++live;
						} else if (e.token) {
							e.token->inTable = false; e.token->DetachHook();
						}
					}
					::new (static_cast<void*>(next->Entries() + live)) ChangedEntry{ token, std::move(callback), hasLifetime };
					next->count.store(live + 1, std::memory_order_release);
					raw->table.publish(next);
					raw->liveCount = live + 1;
					raw->staleCount = 0;
					token->inTable = true;
				}

				hasSubscribers_.store(true, std::memory_order_release);
				token->onDisconnect = &Property::ReleaseChangedSlot;
				token->onDisconnectContext = raw;
				token->registryKeepAlive = raw;
				token->hookArmed.store(true, std::memory_order_release);
			}
			return Connection(Subscription(std::move(token)));
		}

		void PublishChangedSlow() {
			ChangedRegistry* registry = registry_.load(std::memory_order_acquire);
			if (registry == nullptr) return;
			if (registry->queue == nullptr || PropertyImmediateDispatchEnabled()) {
				DispatchChanged(*registry, true);
				return;
			}
			RegistryHandle registryHandle(registry);
			if (registry->queued->exchange(true, std::memory_order_acq_rel)) return;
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
			if (Property* self = registry->owner.load(std::memory_order_acquire)) {
				self->DispatchChanged(*registry, false);
			}
		}

		void DispatchChanged(ChangedRegistry& registry, bool hostImmediate = false) {
			InvokeIfAlive(registry.alive.get(), [&] {
				ChangedTable* table = registry.table.acquire();
				if (table == nullptr) return;
				struct TableGuard {
					ChangedTable* t;
					~TableGuard() { ChangedTableSlot::release(t); }
				} guard{ table };

				const std::size_t size = table->Size();
				if (size == 0) return;

				if constexpr (kAtomicValueSlot<T>) {
					const T value = hostImmediate ? committed_ : slot_.Copy();
					for (std::size_t i = 0; i < size; ++i) {
						const ChangedEntry& e = table->Entries()[i];
						ConnectionToken* tok = e.token.get();
						if (tok == nullptr) continue;
						if (!e.hasLifetime) [[likely]] {
							if (tok->active.load(std::memory_order_acquire)) e.callback(value);
						} else {
							InvokeIfActive(*tok, [&] { e.callback(value); });
						}
					}
				} else {
					const ValueLease lease = (hostImmediate && committed_.valid()) ? committed_.clone() : slot_.Take();
					if (!lease) return;
					const T& value = *lease;
					for (std::size_t i = 0; i < size; ++i) {
						const ChangedEntry& e = table->Entries()[i];
						ConnectionToken* tok = e.token.get();
						if (tok == nullptr) continue;
						if (!e.hasLifetime) [[likely]] {
							if (tok->active.load(std::memory_order_acquire)) e.callback(value);
						} else {
							InvokeIfActive(*tok, [&] { e.callback(value); });
						}
					}
				}
			});
		}

		void ReleaseChangedRegistry(ChangedRegistry& registry) {
			LockGuard guard(registry.lock);
			if (ChangedTable* table = registry.table.raw()) {
				const std::size_t size = table->Size();
				for (std::size_t i = 0; i < size; ++i) {
					const ChangedEntry& e = table->Entries()[i];
					if (e.token) { e.token->inTable = false; e.token->DetachHook(); }
				}
			}
			if (registry.advertised != nullptr) registry.advertised->store(false, std::memory_order_release);
			registry.table.publish(nullptr);
		}

		using CommittedStorage = std::conditional_t<kAtomicValueSlot<T>, T, ValueLease>;

		Slot slot_{};
		CommittedStorage committed_{};
		PropertyHost* host_ = nullptr;
		std::unique_ptr<Cold> cold_{};
		Compare compare_ = nullptr;
		std::atomic<ChangedRegistry*> registry_{ nullptr };
		std::atomic<bool> dirty_{ false };
		std::atomic<bool> attached_{ false };
		std::atomic<bool> foreignWriter_{ false };
		std::atomic<bool> hasSubscribers_{ false };
	};

	template <ValueType T>
	[[nodiscard]] bool operator==(const Property<T>& lhs, const T& rhs) { return static_cast<T>(lhs) == rhs; }
	template <ValueType T>
	[[nodiscard]] bool operator==(const T& lhs, const Property<T>& rhs) { return lhs == static_cast<T>(rhs); }
	template <ValueType T>
	[[nodiscard]] bool operator!=(const Property<T>& lhs, const T& rhs) { return !(lhs == rhs); }
	template <ValueType T>
	[[nodiscard]] bool operator!=(const T& lhs, const Property<T>& rhs) { return !(lhs == rhs); }

	[[nodiscard]] inline bool operator==(const Property<std::wstring&>& lhs, const wchar_t* rhs) {
		return static_cast<std::wstring>(lhs) == (rhs ? rhs : L"");
	}
	[[nodiscard]] inline bool operator==(const wchar_t* lhs, const Property<std::wstring&>& rhs) {
		return (lhs ? lhs : L"") == static_cast<std::wstring>(rhs);
	}
	[[nodiscard]] inline bool operator!=(const Property<std::wstring&>& lhs, const wchar_t* rhs) { return !(lhs == rhs); }
	[[nodiscard]] inline bool operator!=(const wchar_t* lhs, const Property<std::wstring&>& rhs) { return !(lhs == rhs); }

	[[nodiscard]] inline bool operator==(const Property<std::wstring>& lhs, const wchar_t* rhs) {
		return static_cast<std::wstring>(lhs) == (rhs ? rhs : L"");
	}
	[[nodiscard]] inline bool operator==(const wchar_t* lhs, const Property<std::wstring>& rhs) {
		return (lhs ? lhs : L"") == static_cast<std::wstring>(rhs);
	}
	[[nodiscard]] inline bool operator!=(const Property<std::wstring>& lhs, const wchar_t* rhs) { return !(lhs == rhs); }
	[[nodiscard]] inline bool operator!=(const wchar_t* lhs, const Property<std::wstring>& rhs) { return !(lhs == rhs); }

	namespace property {
		inline void BatchBegin() {
			while (g_propertyCommitActive.load(std::memory_order_acquire)) {
				g_propertyCommitActive.wait(true, std::memory_order_acquire);
			}
			std::uint32_t state = g_propertyBatchState.load(std::memory_order_acquire);
			for (;;) {
				const std::uint32_t depth = state & kPropertyBatchDepthMask;
				aver::verify(depth < kPropertyBatchDepthMask, "Property 批量嵌套深度溢出");
				if (g_propertyBatchState.compare_exchange_weak(state, (depth + 1) | kPropertyBatchPendingBit,
					std::memory_order_acq_rel, std::memory_order_acquire)) {
					return;
				}
			}
		}

		inline void BatchEnd() {
			std::uint32_t state = g_propertyBatchState.load(std::memory_order_acquire);
			for (;;) {
				const std::uint32_t depth = state & kPropertyBatchDepthMask;
				aver::verify(depth > 0, "Property BatchEnd 调用次数多于 BatchBegin");
				const std::uint32_t nextDepth = depth - 1;
				const std::uint32_t next = nextDepth == 0 ? 0u : (nextDepth | kPropertyBatchPendingBit);
				if (g_propertyBatchState.compare_exchange_weak(state, next,
					std::memory_order_acq_rel, std::memory_order_acquire)) {
					if (nextDepth == 0) g_propertyBatchRequestFrame();
					return;
				}
			}
		}

		template <class Fn>
		void all(Fn&& fn) {
			BatchBegin();
			try { fn(); }
			catch (...) { BatchEnd(); throw; }
			BatchEnd();
		}
	}
}

namespace std {
	template <>
	struct formatter<common::Property<std::wstring&>, wchar_t> {
		constexpr auto parse(std::basic_format_parse_context<wchar_t>& context) { return context.begin(); }
		auto format(const common::Property<std::wstring&>& value, std::wformat_context& context) const {
			return std::format_to(context.out(), L"{}", static_cast<std::wstring>(value));
		}
	};
	template <>
	struct formatter<common::Property<std::wstring>, wchar_t> {
		constexpr auto parse(std::basic_format_parse_context<wchar_t>& context) { return context.begin(); }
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
	[[maybe_unused]] auto token = p.AddOnDirty([&dirty_hits] { ++dirty_hits; });
	p.Touch();
	aver::verify(dirty_hits == 1, "Touch 强制触发 onDirty");
}

// @brief 订阅：连接、断开、重复断开的生命周期行为。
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
			connections[index] = p.OnChanged([](const int&) {});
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
	[[maybe_unused]] auto dirty_token = p.AddOnDirty([&dirty] { ++dirty; });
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

// @brief 回归测试：RegistryHandle 不泄漏、CommitPending 尊重拦截器、4096 无限订阅者派发与即时回收。
void test_regressions_and_unlimited_subscribers() {
	// RegistryHandle::reset 赋值非空指针不再泄漏。
	struct probe_reg : common::RegistryBase {
		std::atomic<int>* alive;
		explicit probe_reg(std::atomic<int>* a) : alive(a) { a->fetch_add(1, std::memory_order_relaxed); }
		~probe_reg() override { alive->fetch_sub(1, std::memory_order_relaxed); }
	};
	std::atomic<int> alive{ 0 };
	{
		auto* r1 = new probe_reg(&alive);
		auto* r2 = new probe_reg(&alive);
		common::RegistryHandle h(r1);
		h.reset(r2);
		r1->Release();
		r2->Release();
		aver::verify(alive.load() == 1, "RegistryHandle::reset 立即释放旧对象并持有新对象");
	}
	aver::verify(alive.load() == 0, "RegistryHandle 析构无泄漏");

	// CommitPending 尊重 WriteInterceptor。
	test_host host;
	common::Property<int> hp(4);
	hp.AttachHost(&host);
	hp.SetWriteInterceptor([](const int& v) { return v == 99; });
	host.on_host_thread = false;
	hp = 99;
	host.on_host_thread = true;
	aver::verify(!hp.CommitPending() && hp.Get() == 4, "CommitPending 尊重 WriteInterceptor");
	host.on_host_thread = false;
	hp = 9;
	host.on_host_thread = true;
	aver::verify(hp.CommitPending() && hp.Get() == 9, "CommitPending 放行合法值");

	// 无限订阅规模回归：4096 订阅者全量派发、半数断开后精准派发、全部断开后即时回收。
	{
		common::PropertyDispatchScope immediate(nullptr);
		constexpr std::size_t kSubCount = 4096;
		common::Property<int> many(0);
		std::size_t hits = 0;
		auto cap_big = std::make_shared<int>(1234);
		std::weak_ptr<int> big_weak = cap_big;
		std::vector<common::Connection> conns;
		conns.reserve(kSubCount);
		conns.push_back(many.OnChanged([&hits, cap_big](const int&) { ++hits; }));
		cap_big.reset();
		for (std::size_t i = 1; i < kSubCount; ++i) {
			conns.push_back(many.OnChanged([&hits](const int&) { ++hits; }));
		}
		aver::verify(many.ChangedSubscriberCount() == kSubCount, "4096 订阅者全部注册");
		many = 1;
		aver::verify(hits == kSubCount, "4096 订阅者全部触发");

		hits = 0;
		for (std::size_t i = kSubCount / 2; i < kSubCount; ++i) conns[i].Disconnect();
		aver::verify(many.ChangedSubscriberCount() == kSubCount / 2, "半数断开后计数正确");
		many = 2;
		aver::verify(hits == kSubCount / 2, "半数断开后仅剩余订阅者触发");

		for (std::size_t i = 0; i < kSubCount / 2; ++i) conns[i].Disconnect();
		aver::verify(many.ChangedSubscriberCount() == 0, "全部断开后计数归零");
		aver::verify(big_weak.expired(), "大规模订阅表全部断开后立即回收");
	}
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
	test_regressions_and_unlimited_subscribers();
}

} // namespace property
} // namespace Test
