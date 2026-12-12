// ============================================================================
//  utils.property —— 全仓唯一的 Property 实现（R62）
//
//  两个模板、一个文件：
//    · Property<T>      T 非引用 → **值 + 订阅派发**（原 fusion::ui::Property）
//    · Property<T&>     T& 形式  → **getter/setter 视图**（原 ui::Property）
//  约束用 C++20 Concept（ValueType），禁 static_assert 做类型约束。
//
//  为什么合成一个模板名：用户写 `p.text` 时不该关心"这是值还是视图"；
//  写 `Property<wstring>` 就是"我拥有这个值"，写 `Property<wstring&>` 就是"我在转发"。
//
//  值模式的存储（R62「单一存储」）：
//    · ≤8B 且 trivially copyable → std::atomic<T>
//    · 其余                      → seqlock 双槽（写者令牌 CAS，读者 ≤3 次重试）
//    · committed_                → 宿主线程快照；Get() 返回它的 const T&（零拷贝）
//    · 于是跨线程写（R4）与宿主线程读共用同一份数据，**不再需要 WidgetCell**。
//
//  读三入口（R62）：
//    const T& Get()     仅宿主线程（Debug 断言）；零拷贝
//    operator T()       任意线程；seqlock 拷贝（≤3 次重试后回落最后一次快照）
//    T PeekCopy()       同上，名字更明确
//
//  移动（R62）：move ctor 仅 detached 可用（attach 后地址必须固定，派发视图把 this
//  当 context）；move-assign 与拷贝全 delete。
//
//  本文件只依赖 std。模块层次：utils.property（叶） ← utils.console ← fusion:base ← fusion:core。
//  禁止反向 import；派发原语（LifetimeState/ConnectionToken/PropertyDispatchItem/
//  PropertyChangeQueue/PropertyHost/Connection/Subscription）就住在这里。
// ============================================================================
#pragma once
// 由 utils.property 模块版逐行转换而来（仅替换模块声明为头文件包含），
// 用于本机压测。逻辑、注释、默认参数、内存序一律未改。
#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <format>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#ifndef AVER_HEADER
#define AVER_HEADER "aver.hpp"
#endif
#include AVER_HEADER



namespace common {

	// ---------------------------------------------------------------------
	//  约束：值类型（非引用）。Property<int&&> 不匹配 T& 偏特化，会被这条拒绝。
	// ---------------------------------------------------------------------
	template <class T>
	concept ValueType = !std::is_reference_v<T>;

	// ---------------------------------------------------------------------
	//  生命周期令牌（Signal / Property / Connection 共用）
	// ---------------------------------------------------------------------
	struct LifetimeState;

	// 当前线程正在执行绑定到哪个 LifetimeState 的回调（用于"回调里析构 owner"时
	// 不让 Invalidate() 自等自）。
	inline thread_local LifetimeState* t_currentLifetime = nullptr;

	struct LifetimeState {
		std::atomic<bool> active{ true };
		std::atomic<int> inFlight{ 0 };

		[[nodiscard]] bool Active() const {
			return active.load(std::memory_order_acquire);
		}

		// owner 析构：先关闸，再等已经进入的回调退出。
		// 允许在回调内部析构 owner（t_currentLifetime == this）：此时不等待，
		// 但派发端会在下一个回调前复查 active，不会继续进用户代码。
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

	// Property 订阅槽的堆分配计数（进程级）：内联 8 槽是内嵌节点，不计；
	// 只有溢出链节点才 ++。测试用它证明"8 个以内零堆分配"（R4 订阅槽无上限）。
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

	// Signal / Property / Connection 共享的取消标志。
	struct ConnectionToken {
		std::atomic<bool> active{ true };
		// 可选的 owner 生命周期令牌；nullptr = 不绑定生命周期。
		std::shared_ptr<LifetimeState> lifetime;

		[[nodiscard]] bool Active() const {
			if (!active.load(std::memory_order_acquire)) {
				return false;
			}
			const LifetimeState* life = lifetime.get();
			return life == nullptr || life->Active();
		}

		void Disconnect() {
			active.store(false, std::memory_order_release);
		}
	};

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

	// 调用前复查令牌；绑定了 LifetimeToken 的订阅在回调期间登记 inFlight。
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

	// 只有 alive 令牌（没有 ConnectionToken）的派发：给 Property 的帧尾队列用。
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

	// ---------------------------------------------------------------------
	//  PropertyHost —— 取代 facade 层 173 处 requestRedraw / 23 处 requestLayout 的 DI
	//
	//  每个 App/宿主实现一份；Property attach 时注入。多 App 各自持有自己的 host，
	//  不用全局函数指针（R31：多窗口不得串帧）。
	// ---------------------------------------------------------------------
	class PropertyHost {
	public:
		virtual ~PropertyHost() = default;
		// 任意线程可调、不阻塞（R4）。只负责"叫醒渲染线程"。
		virtual void RequestFrame() noexcept = 0;
		// 宿主/渲染线程判定：只有该线程可以走 Get() 的零拷贝读。
		[[nodiscard]] virtual bool IsHostThread() const noexcept = 0;
	};

	// ---------------------------------------------------------------------
	//  帧尾派发队列（每宿主一个实例）
	// ---------------------------------------------------------------------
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
			std::shared_ptr<Pending> item;
			while (TryPop(item)) {
				item.reset();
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

		void SetSink(Sink sink, void* context) {
			sinkContext_ = context;
			sink_ = sink;
		}

		[[nodiscard]] Sink GetSink() const {
			return sink_;
		}

		// 任意线程。返回 false = 队列满（RejectedCount++），调用方负责兜底。
		bool Post(const PropertyDispatchItem& view, std::uint64_t id,
			const std::shared_ptr<std::atomic<bool>>& queued) {
			auto item = std::make_shared<Pending>();
			item->view = view;
			item->id = id;
			item->queued = queued;
			if (!TryPush(std::move(item))) {
				rejected_.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			posted_.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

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

		std::size_t Drain() {
			std::vector<std::uint64_t> canceledIds;
			CancelNode* node = cancelHead_.exchange(nullptr, std::memory_order_acq_rel);
			while (node != nullptr) {
				canceledIds.push_back(node->id);
				CancelNode* next = node->next;
				std::unique_ptr<CancelNode> owner(node);
				node = next;
			}

			const std::size_t frameEnd = enqueuePos_.load(std::memory_order_acquire);
			std::size_t drained = 0;
			std::shared_ptr<Pending> item;
			while (drained < kCapacity
				&& dequeuePos_.load(std::memory_order_relaxed) < frameEnd
				&& TryPop(item)) {
				if (!canceledIds.empty()
					&& std::find(canceledIds.begin(), canceledIds.end(), item->id) != canceledIds.end()) {
					skipped_.fetch_add(1, std::memory_order_relaxed);
					item.reset();
					continue;
				}
				// 先清 queued 再回调：回调里再写同一属性会落到下一帧，不会本帧递归。
				if (item->queued) {
					item->queued->store(false, std::memory_order_release);
				}
				if (sink_ != nullptr) {
					if (item->view.Alive()) {
						sink_(sinkContext_, &item->view);
					}
				}
				else {
					item->view.DispatchNow();
				}
				item.reset();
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
			std::shared_ptr<Pending> item;
		};

		bool TryPush(std::shared_ptr<Pending> item) {
			std::size_t position = enqueuePos_.load(std::memory_order_relaxed);
			for (;;) {
				Cell& cell = cells_[position % kCapacity];
				const std::size_t sequence = cell.sequence.load(std::memory_order_acquire);
				const auto difference = static_cast<std::ptrdiff_t>(sequence)
					- static_cast<std::ptrdiff_t>(position);
				if (difference == 0) {
					if (enqueuePos_.compare_exchange_weak(position, position + 1,
						std::memory_order_relaxed, std::memory_order_relaxed)) {
						cell.item = std::move(item);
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

		bool TryPop(std::shared_ptr<Pending>& item) {
			std::size_t position = dequeuePos_.load(std::memory_order_relaxed);
			for (;;) {
				Cell& cell = cells_[position % kCapacity];
				const std::size_t sequence = cell.sequence.load(std::memory_order_acquire);
				const auto difference = static_cast<std::ptrdiff_t>(sequence)
					- static_cast<std::ptrdiff_t>(position + 1);
				if (difference == 0) {
					item = std::move(cell.item);
					cell.item = {};
					dequeuePos_.store(position + 1, std::memory_order_relaxed);
					cell.sequence.store(position + kCapacity, std::memory_order_release);
					return true;
				}
				if (difference < 0) {
					item = {};
					return false;
				}
				position = dequeuePos_.load(std::memory_order_relaxed);
			}
		}

		std::array<Cell, kCapacity> cells_{};
		std::atomic<std::size_t> enqueuePos_{ 0 };
		std::atomic<std::size_t> dequeuePos_{ 0 };
		std::atomic<std::uint64_t> posted_{ 0 };
		std::atomic<std::uint64_t> drained_{ 0 };
		std::atomic<std::uint64_t> skipped_{ 0 };
		std::atomic<std::uint64_t> rejected_{ 0 };
		std::atomic<std::uint64_t> canceled_{ 0 };
		std::atomic<CancelNode*> cancelHead_{ nullptr };
		Sink sink_ = nullptr;
		void* sinkContext_ = nullptr;
	};

	// 当前线程的宿主派发上下文（宿主帧首/帧尾/场景构建期间设置）。
	inline thread_local PropertyChangeQueue* t_currentPropertyQueue = nullptr;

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

	// 进程级默认队列：只有"显式安装全局默认 sink"或无宿主的工具用。
	inline PropertyChangeQueue& GlobalDefaultPropertyQueue() {
		static PropertyChangeQueue queue;
		return queue;
	}

	inline std::size_t DrainDefaultPropertyDispatchQueue() {
		return GlobalDefaultPropertyQueue().Drain();
	}

	// FUSION_PROPERTY_IMMEDIATE=1 → 恢复"写线程立即派发"（A/B 对比）。
	[[nodiscard]] inline bool PropertyImmediateDispatchEnabled() noexcept {
		static const bool enabled = [] {
			const char* env = std::getenv("FUSION_PROPERTY_IMMEDIATE");
			return env != nullptr && env[0] == '1' && env[1] == '\0';
		}();
		return enabled;
	}

	// 每个 Property 一个派发 id（取消/诊断用；0 保留）。
	inline std::atomic<std::uint64_t>& NextPropertyDispatchId() {
		static std::atomic<std::uint64_t> id{ 1 };
		return id;
	}

	// ---------------------------------------------------------------------
	//  Property 批量提交（R4）：批内写仍在调用线程直接落 seqlock，
	//  但帧首提交推迟到整批结束后的下一帧，渲染线程不会看到"一半新一半旧"。
	// ---------------------------------------------------------------------
	inline std::atomic<int> g_propertyBatchDepth{ 0 };
	inline std::atomic<bool> g_propertyCommitActive{ false };
	inline std::atomic<bool> g_propertyBatchPending{ false };
	// 宿主注入：整批结束后叫醒渲染线程（不依赖 platform）。
	inline std::function<void()> g_propertyBatchRequestFrame;

	// ---------------------------------------------------------------------
	//  Connection / Subscription / LifetimeToken
	// ---------------------------------------------------------------------
	class Connection;
	class Subscription;

	// owner 生命周期令牌：作为 Connect/OnChanged 的第一个参数。
	//   LifetimeToken token;            // 通常是订阅者对象的成员
	//   auto c = widget.onClick.Connect(token, [this] { ... });
	//   ~LifetimeToken() -> Invalidate(); 之后回调不再触发。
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

		// 幂等；可在任意线程调用。
		void Invalidate() {
			if (state_) {
				state_->Invalidate();
			}
		}

		[[nodiscard]] bool Valid() const {
			return state_ && state_->Active();
		}

		// 内部接口（Signal/Property 绑定 owner 生命周期用）。
		[[nodiscard]] std::shared_ptr<LifetimeState> State() const {
			return state_;
		}

	private:
		std::shared_ptr<LifetimeState> state_;
	};

	// 非持有句柄：析构不断开。Signal::Listen 返回它。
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

		~Subscription() = default;   // 非持有：不断开。

		// 幂等；任意线程。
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

	// 持有句柄：析构自动断开（仅限"武装"的 Connection）。
	class Connection {
	public:
		Connection() = default;

		explicit Connection(std::shared_ptr<ConnectionToken> token)
			: token_(std::move(token)) {
		}

		// Subscription -> Connection：升级成持有句柄（析构自动断开）。
		Connection(Subscription&& subscription)   // NOLINT(google-explicit-constructor)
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

		// 幂等；任意线程。
		void Disconnect() {
			if (token_) {
				token_->Disconnect();
			}
			armed_ = false;
		}

		[[nodiscard]] bool Connected() const {
			return token_ && token_->Active();
		}

		// Signal::Connect(token, cb) 专用：武装（析构自动断开）。
		// ArmedTag 公开是为了让 Signal（在 fusion:core，别的命名空间）能构造它；
		// 用户代码不该直接用（要用时走 Signal::Connect / Property::OnChanged）。
		struct ArmedTag {};
		Connection(std::shared_ptr<ConnectionToken> token, ArmedTag)
			: token_(std::move(token)), armed_(true) {
		}

	private:

		std::shared_ptr<ConnectionToken> token_;
		bool armed_ = false;
	};

	// 旧名字：作用域自动断开。现在等价于"武装的 Connection"。
	using ScopedConnection = Connection;

	// ---------------------------------------------------------------------
	//  PropertyCallback —— onDirty 回调的内联存储（≤4 指针，零堆分配）
	// ---------------------------------------------------------------------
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

	struct PropertyCallbackToken {
		std::uint32_t id = 0;

		explicit operator bool() const {
			return id != 0;
		}
	};

	// ---------------------------------------------------------------------
	//  默认比较：有 operator== 就用，否则"恒不等"（每写必脏）。
	//  没有 operator== 的值类型（D2D1_COLOR_F / D2D1_RECT_F / FontSpec / TextStyle…）
	//  **必须在构造/别名处显式传比较函数**（R62），否则每帧标脏。
	// ---------------------------------------------------------------------
	// Property<T> 的"花括号逐元素构造"只对 std::vector 开放。
	template <class X>
	inline constexpr bool IsStdVector = false;
	template <class E, class A>
	inline constexpr bool IsStdVector<std::vector<E, A>> = true;

	template <class>
	inline constexpr bool always_false_v = false;

	template <class T, bool = std::is_lvalue_reference_v<T>>
	class Property;

	template <class T>
	struct DefaultEqual {
		bool operator()(const T& lhs, const T& rhs) const {
			if constexpr (requires { lhs == rhs; }) {
				return lhs == rhs;
			}
			else {
				// 兜底：T 不可比较时**永远判为脏**（每次写都触发回调）——语义与性能
				// 双重隐患，所以编译期就拦住（见 docs/FACADE_MIGRATION.md 坑 3 / 坑 12）。
				static_assert(always_false_v<T>,
					"Property<T>: T 必须支持 operator==（否则脏判定恒为 true）。"
					"请补一个自由函数 `bool operator==(const T&, const T&)`。");
				return false;
			}
		}
	};

	// 值模式的存储：≤8B 且 trivially copyable → 单原子；否则 seqlock 双槽。
	template <class T>
	inline constexpr bool kAtomicValueSlot = sizeof(T) <= 8
		&& std::is_trivially_copyable_v<T>
		&& std::is_copy_assignable_v<T>;

	template <class T>
	struct AtomicValueSlot {
		void Store(const T& value) {
			value_.store(value, std::memory_order_relaxed);
		}

		// 与 SeqValueSlot 同形：填进 out 并返回 true（原子槽永远读得到一致值）。
		bool Load(T& out) const {
			out = value_.load(std::memory_order_relaxed);
			return true;
		}

		std::atomic<T> value_{};
	};

	template <class T>
	struct SeqValueSlot {
		// 写者令牌：seq 偶数 = 无写者；奇数 = 正在写。CAS 抢令牌，抢不到就等。
		void Store(const T& value) {
			std::uint64_t seq = seq_.load(std::memory_order_relaxed);
			for (;;) {
				if ((seq & 1u) == 0) {
					if (seq_.compare_exchange_weak(seq, seq + 1,
						std::memory_order_acquire, std::memory_order_relaxed)) {
						break;
					}
				}
				else {
					seq = seq_.load(std::memory_order_relaxed);
				}
			}
			slots_[((seq >> 1) + 1) & 1u] = value;
			seq_.store(seq + 2, std::memory_order_release);
		}

		// 读者有界重试 3 次；失败返回 false（调用方回落到上次提交的快照）。
		bool Load(T& out) const {
			for (unsigned attempt = 0; attempt < 3; ++attempt) {
				const std::uint64_t before = seq_.load(std::memory_order_acquire);
				if ((before & 1u) != 0) {
					continue;
				}
				T copy = slots_[(before >> 1) & 1u];
				if (seq_.load(std::memory_order_acquire) == before) {
					out = std::move(copy);
					return true;
				}
			}
			return false;
		}

		std::atomic<std::uint64_t> seq_{ 0 };
		T slots_[2]{};
	};

	// =====================================================================
	//  Property<T> —— 值 + 订阅派发（T 非引用）
	//
	//  线程契约（R4）：
	//   | 操作          | 允许线程 | 同步机制                          | 最坏阻塞      |
	//   | operator=     | 任意     | seqlock 写者令牌 CAS + store      | 一次 CAS      |
	//   | Mutate        | 任意     | 同上（读-改-写走同一把写令牌）    | 一次 CAS      |
	//   | operator T()  | 任意     | seqlock seq-slot-seq（≤3 次重试） | 0（有界重试） |
	//   | Get()         | 宿主线程 | 直接读 committed_                 | 0             |
	//   | OnChanged     | 任意     | 惰性建 registry + 队列 CAS        | 一次 CAS      |
	// =====================================================================
	// 两形态共用同一个名字：第二个参数只是形态标签（实现细节，用户永远只写 Property<T>）。
	// MSVC 实测：带约束的主模板 + 无约束的 Property<T&> 偏特化不被接受（偏特化会被忽略，
	// `Property<wstring&>` 直接撞主模板约束）。所以主模板只声明，两种形态各自偏特化：
	//   Property<T>   → <T,false>，由 ValueType 约束拒绝 rvalue 引用（Property<int&&> 编译失败）
	//   Property<T&>  → <T&,true>，视图
	template <ValueType T>
	class Property<T, false> {
	public:
		using Compare = bool (*)(const T&, const T&);
		using ChangedCallback = std::function<void(const T&)>;
		using WriteInterceptor = std::function<bool(const T&)>;
		using Slot = std::conditional_t<kAtomicValueSlot<T>, AtomicValueSlot<T>, SeqValueSlot<T>>;

		static constexpr std::size_t kInlineChangedSlots = 8;
		static constexpr std::size_t kMaxChangedSubscribers = kInlineChangedSlots;

		Property() = default;

		Property(T initialValue)   // NOLINT(google-explicit-constructor)：Options{ .text = ... } 要能复制列表初始化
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
			: committed_(std::move(initialValue)), compare_(compare) {
			slot_.Store(committed_);
			AddOnDirty(std::forward<Callback>(onDirty));
		}

		// 花括号初始化（`Options{ .styledRanges = { {...}, {...} } }`）：
		// 模板推导不出 initializer_list，必须单独给一个。
		template <class U>
			requires std::constructible_from<T, std::initializer_list<U>>
		Property(std::initializer_list<U> list)   // NOLINT(google-explicit-constructor)
			: Property(T(list)) {
		}

		// 元素类型不同、但可逐元素转换的花括号（`{.items = { L"首页", L"控件" }}`
		// 对应 `std::vector<std::wstring>`）：走 range 构造。**只对 vector 生效**，
		// 否则 `wstring{it, it}` 这类会被误选进来。
		template <class U>
			requires (IsStdVector<T> && !std::constructible_from<T, std::initializer_list<U>>
				&& std::constructible_from<typename T::value_type, const U&>)
		Property(std::initializer_list<U> list)   // NOLINT(google-explicit-constructor)
			: Property(T(list.begin(), list.end())) {
		}

		// 转换构造：让 `{.text = L"Hi"}` 这类指定初始化能隐式建成 Property。
		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property> && !std::same_as<std::remove_cvref_t<U>, T>) && std::constructible_from<T, U>
		Property(U&& value)   // NOLINT(google-explicit-constructor)
			: Property(T(std::forward<U>(value))) {
		}

		// 值 + 比较函数（D2D1_COLOR_F / FontSpec 等没有 operator== 的类型必须走这条）。
		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property>) && std::constructible_from<T, U>
		Property(U&& value, Compare compare)   // NOLINT(google-explicit-constructor)
			: committed_(T(std::forward<U>(value))), compare_(compare) {
			slot_.Store(committed_);
		}

		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property>) && std::constructible_from<T, U>
		Property(U&& value, WriteInterceptor interceptor, Compare compare)   // NOLINT(google-explicit-constructor)
			: committed_(T(std::forward<U>(value))), compare_(compare) {
			slot_.Store(committed_);
			interceptor_ = std::move(interceptor);
		}

		Property(const Property&) = delete;
		Property& operator=(const Property&) = delete;

		// move 只允许 detached（attach 后地址必须固定：派发视图把 this 当 context）。
		Property(Property&& other) noexcept
			: committed_(std::move(other.committed_))
			, compare_(other.compare_)
			, host_(other.host_)
			, primaryCallback_(std::move(other.primaryCallback_))
			, primaryCallbackId_(other.primaryCallbackId_)
			, nextCallbackId_(other.nextCallbackId_)
			, extraCallbacks_(std::move(other.extraCallbacks_)) {
			aver::verify(!other.attached_.load(std::memory_order_acquire),
				"Property 在 attach 之后被移动：派发视图持有 this，移动会让它悬垂（R62）");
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
			ReleaseChangedRegistry(registry);
			changedOwner_.reset();
		}

		// ---- 宿主注入（attach）----
		void AttachHost(PropertyHost* host) {
			host_ = host;
			attached_.store(true, std::memory_order_release);
			// 组件内部属性：把已存在的值同步进 seqlock 槽（构造期写的是 committed_）。
			slot_.Store(committed_);
		}

		[[nodiscard]] bool Attached() const {
			return attached_.load(std::memory_order_acquire);
		}

		// ---- 读 ----
		// 宿主线程专用：零拷贝。跨线程写者存在时，Debug 断言会抓到误用。
		const T& Get() const {
			aver::verify(host_ == nullptr || host_->IsHostThread(),
				"Property::Get() 只能在宿主/渲染线程调用；跨线程读请用 operator T() / PeekCopy()");
			return committed_;
		}

		// 任意线程：seqlock 拷贝（≤3 次重试；失败回落上次提交的快照）。
		operator T() const {
			return PeekCopy();
		}

		T PeekCopy() const {
			// 宿主线程：直接读快照（零拷贝）。
			if (host_ != nullptr && host_->IsHostThread()) {
				return committed_;
			}
			// 其它线程：**只读 seqlock 值槽**，绝不碰 committed_（它可能正被宿主写，
			// 读它就是数据竞争——测试里 5000 次并发写会立刻踩到）。
			T copy{};
			if (!slot_.Load(copy)) {
				copy = T{};
			}
			return copy;
		}

		const T* operator->() const {
			return &Get();
		}

		// ---- 写 ----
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

		void Touch() {
			NotifyDirty();
		}

		// 同步变更通知（视图 ChangedInvolve 的值形态对应物）：**写入线程、写完值之后**
		// 立刻回调，不排队、不跨帧合并。壳层的"数字跳一下动画"就靠它立刻起。
		void ChangedInvolve(ChangedCallback callback) {
			changedSync_ = std::move(callback);
		}

		// ------------------------------------------------------------------
		//  静默写（原 `ValueRef() =` 的语义）：就地改值，**不标脏、不派发**。
		//
		//  为什么要它：组件内部有些写不是"用户改了这个属性"，而是**归一化/回声**
		//  （例如 SpinButton 的 onDirty 里把值 clamp 回合法区间）。这类写如果走
		//  会派发的 operator=/Mutate，就会自己通知自己，导致同一次修改回调两次。
		//  调用方必须自己负责后续通知（组件通常是紧接着调 CommitValueChange）。
		//
		//  线程契约：**宿主线程专用**（与 Get() 同级）；跨线程写请用 operator=。
		// ------------------------------------------------------------------
		template <typename Value>
		void StoreSilently(Value&& value) {
			aver::verify(host_ == nullptr || host_->IsHostThread(),
				"Property::StoreSilently() 只能在宿主/渲染线程调用");
			committed_ = std::forward<Value>(value);
			slot_.Store(committed_);
		}

		template <typename Mutator>
		void MutateSilently(Mutator&& mutator) {
			aver::verify(host_ == nullptr || host_->IsHostThread(),
				"Property::MutateSilently() 只能在宿主/渲染线程调用");
			mutator(committed_);
			slot_.Store(committed_);
		}

		// ---- 订阅（接口与原值模式一致）----
		template <typename Callback>
			requires (std::is_invocable_v<std::decay_t<Callback>&, const T&>
				|| std::is_invocable_v<std::decay_t<Callback>&>)
		Connection OnChanged(Callback&& callback) {
			return AddChangedSubscriber(nullptr, MakeChangedCallback(std::forward<Callback>(callback)));
		}

		template <typename Callback>
			requires (std::is_invocable_v<std::decay_t<Callback>&, const T&>
				|| std::is_invocable_v<std::decay_t<Callback>&>)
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
			if (!callback) {
				return {};
			}
			PropertyCallbackToken token{ nextCallbackId_++ };
			if (!primaryCallback_) {
				primaryCallback_ = std::move(callback);
				primaryCallbackId_ = token.id;
				return token;
			}
			auto node = std::make_unique<CallbackNode>();
			node->token = token;
			node->callback = std::move(callback);
			node->next = std::move(extraCallbacks_);
			extraCallbacks_ = std::move(node);
			return token;
		}

		bool RemoveOnDirty(PropertyCallbackToken token) {
			if (!token) {
				return false;
			}
			if (primaryCallbackId_ == token.id) {
				primaryCallback_ = {};
				primaryCallbackId_ = 0;
				if (extraCallbacks_) {
					primaryCallback_ = std::move(extraCallbacks_->callback);
					primaryCallbackId_ = extraCallbacks_->token.id;
					extraCallbacks_ = std::move(extraCallbacks_->next);
				}
				return true;
			}
			auto* link = &extraCallbacks_;
			while (*link) {
				if ((*link)->token.id == token.id) {
					*link = std::move((*link)->next);
					return true;
				}
				link = &((*link)->next);
			}
			return false;
		}

		// 视图层遗留接口（值模式也保留：transition 会装写拦截器）。
		void SetWriteInterceptor(WriteInterceptor interceptor) {
			interceptor_ = std::move(interceptor);
		}

		[[nodiscard]] bool HasWriteInterceptor() const {
			return static_cast<bool>(interceptor_);
		}

		void UseEqualComparator(Compare compare) {
			compare_ = compare;
		}

		[[nodiscard]] std::uint64_t RejectedCount() const {
			const ChangedRegistry* registry = changed_.load(std::memory_order_acquire);
			return registry != nullptr ? registry->rejected.load(std::memory_order_relaxed) : 0;
		}

		[[nodiscard]] std::size_t ChangedSubscriberCount() const {
			return InlineChangedCount() + OverflowChangedCount();
		}

		[[nodiscard]] std::size_t InlineChangedCount() const {
			const ChangedRegistry* registry = changed_.load(std::memory_order_acquire);
			if (registry == nullptr) {
				return 0;
			}
			std::size_t count = 0;
			for (const auto& slot : registry->slots) {
				const ChangedSlot* existing = slot.load(std::memory_order_acquire);
				if (existing != nullptr && existing->token && existing->token->Active()) {
					++count;
				}
			}
			return count;
		}

		[[nodiscard]] std::size_t OverflowChangedCount() const {
			const ChangedRegistry* registry = changed_.load(std::memory_order_acquire);
			if (registry == nullptr) {
				return 0;
			}
			std::size_t count = 0;
			for (const ChangedSlot* node = registry->overflowHead.load(std::memory_order_acquire);
				node != nullptr; node = node->nextOverflow) {
				if (node->token && node->token->Active()) {
					++count;
				}
			}
			return count;
		}

		[[nodiscard]] static std::uint64_t ChangedSlotHeapAllocations() {
			return ChangedSlotHeapAllocationCount();
		}

		// 跨线程写者标记（A-R1）：非宿主线程第一次写就置位；Get() 据此断言误用。
		[[nodiscard]] bool ForeignWriterSeen() const {
			return foreignWriter_.load(std::memory_order_acquire);
		}

	private:
		struct CallbackNode {
			PropertyCallbackToken token{};
			PropertyCallback callback{};
			std::unique_ptr<CallbackNode> next{};
		};

		void ResetToDetached() {
			committed_ = T{};
			slot_.Store(committed_);   // moved-from：值槽也清空，跨线程读不会读到原值
			host_ = nullptr;
			attached_.store(false, std::memory_order_release);
			primaryCallback_ = {};
			primaryCallbackId_ = 0;
			extraCallbacks_.reset();
		}

		void NotifyDirty() {
			if (primaryCallback_) {
				primaryCallback_();
			}
			for (auto* node = extraCallbacks_.get(); node; node = node->next.get()) {
				if (node->callback) {
					node->callback();
				}
			}
		}

		void ClearCallbacks() {
			primaryCallback_ = {};
			primaryCallbackId_ = 0;
			extraCallbacks_.reset();
		}

		template <typename Value>
		void Assign(Value&& value) {
			// 注意：未 attach（没有宿主）时**不是**"只写本地"——无宿主工具/测试里
			// 写值必须照常标脏 + 立即派发（与改造前一致）。attached_ 只用来守 move。
			T typed(std::forward<Value>(value));
			if (interceptor_ && interceptor_(typed)) {
				return;
			}
			const bool hostThread = host_ == nullptr || host_->IsHostThread();
			if (!hostThread) {
				foreignWriter_.store(true, std::memory_order_release);
				slot_.Store(typed);
				dirty_.store(true, std::memory_order_release);
				if (host_ != nullptr) {
					host_->RequestFrame();
				}
				// 跨线程写不改 committed_（宿主帧首才提交），但 dirty 回调仍在写线程触发，
				// 语义与改造前一致（组件用它在写线程标脏）。
				if (!compare_(committed_, typed)) {
					NotifyDirty();
				}
				if (changedSync_) {
					changedSync_(typed);
				}
				if (changed_.load(std::memory_order_relaxed) != nullptr) {
					PublishChangedSlow();
				}
				return;
			}
			if (!compare_(committed_, typed)) {
				slot_.Store(typed);
				committed_ = std::move(typed);
				NotifyDirty();
				if (changedSync_) {
					changedSync_(committed_);
				}
				if (changed_.load(std::memory_order_relaxed) != nullptr) {
					PublishChangedSlow();
				}
			}
		}

	public:
		// 宿主帧首：把跨线程写的值提交进 committed_（WidgetCell::Commit 的替代）。
		// 返回是否真的提交了。阶段 1 还没有全局脏表，由宿主显式调用。
		bool CommitPending() {
			if (!dirty_.exchange(false, std::memory_order_acq_rel)) {
				return false;
			}
			T value = committed_;
			if (!slot_.Load(value)) {
				dirty_.store(true, std::memory_order_release);
				return false;
			}
			if (compare_(committed_, value)) {
				return false;
			}
			committed_ = std::move(value);
			NotifyDirty();
			if (changed_.load(std::memory_order_relaxed) != nullptr) {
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

		struct ChangedSlot {
			std::shared_ptr<ConnectionToken> token;
			ChangedCallback callback;
			ChangedSlot* nextOwned = nullptr;
			ChangedSlot* nextOverflow = nullptr;
			bool heapOwned = false;
		};

		struct ChangedRegistry {
			std::array<std::atomic<ChangedSlot*>, kInlineChangedSlots> slots{};
			std::array<ChangedSlot, kInlineChangedSlots> inlineNodes{};
			std::array<std::atomic<bool>, kInlineChangedSlots> claimed{};
			std::atomic<ChangedSlot*> overflowHead{ nullptr };
			std::atomic<std::uint64_t> rejected{ 0 };
			std::atomic<ChangedSlot*> owned{ nullptr };

			PropertyChangeQueue* queue = nullptr;
			std::uint64_t dispatchId = 0;
			std::shared_ptr<LifetimeState> alive;
			std::shared_ptr<std::atomic<bool>> queued;
		};

		ChangedRegistry* EnsureChangedRegistry() {
			ChangedRegistry* registry = changed_.load(std::memory_order_acquire);
			if (registry != nullptr) {
				return registry;
			}
			std::shared_ptr<ChangedRegistry> fresh = std::make_shared<ChangedRegistry>();
			fresh->dispatchId = NextPropertyDispatchId().fetch_add(1, std::memory_order_relaxed);
			fresh->alive = std::make_shared<LifetimeState>();
			fresh->queued = std::make_shared<std::atomic<bool>>(false);
			PropertyChangeQueue* queue = CurrentPropertyDispatchQueue();
			if (queue == nullptr) {
				queue = DefaultPropertyDispatchQueue();
			}
			fresh->queue = queue;
			ChangedRegistry* candidate = fresh.get();
			if (changed_.compare_exchange_strong(registry, candidate,
				std::memory_order_acq_rel, std::memory_order_acquire)) {
				changedOwner_ = std::move(fresh);
				return candidate;
			}
			return registry;
		}

		Connection AddChangedSubscriber(std::shared_ptr<LifetimeState> lifetime,
			ChangedCallback callback) {
			if (!callback) {
				return {};
			}
			auto token = std::make_shared<ConnectionToken>();
			token->lifetime = std::move(lifetime);

			ChangedRegistry* registry = EnsureChangedRegistry();

			for (std::size_t index = 0; index < kInlineChangedSlots; ++index) {
				bool expected = false;
				if (!registry->claimed[index].compare_exchange_strong(expected, true,
					std::memory_order_acq_rel, std::memory_order_relaxed)) {
					continue;
				}
				ChangedSlot& node = registry->inlineNodes[index];
				node.token = token;
				node.callback = std::move(callback);
				node.heapOwned = false;
				LinkOwned(*registry, node);
				registry->slots[index].store(&node, std::memory_order_release);
				return Connection(Subscription(std::move(token)));
			}

			auto nodeOwner = std::make_unique<ChangedSlot>();
			ChangedSlot* raw = nodeOwner.get();
			raw->token = token;
			raw->callback = std::move(callback);
			raw->heapOwned = true;
			LinkOwned(*registry, *raw);
			nodeOwner.release();
			NoteChangedSlotHeapAllocation();
			ChangedSlot* head = registry->overflowHead.load(std::memory_order_relaxed);
			do {
				raw->nextOverflow = head;
			} while (!registry->overflowHead.compare_exchange_weak(head, raw,
				std::memory_order_release, std::memory_order_relaxed));
			return Connection(Subscription(std::move(token)));
		}

		static void LinkOwned(ChangedRegistry& registry, ChangedSlot& node) {
			ChangedSlot* head = registry.owned.load(std::memory_order_relaxed);
			do {
				node.nextOwned = head;
			} while (!registry.owned.compare_exchange_weak(head, &node,
				std::memory_order_release, std::memory_order_relaxed));
		}

		void PublishChangedSlow() {
			ChangedRegistry* registry = changed_.load(std::memory_order_acquire);
			if (registry == nullptr) {
				return;
			}
			PropertyDispatchItem view;
			view.context = this;
			view.dispatch = &DispatchChangedThunk;
			view.alive = registry->alive;

			if (registry->queue == nullptr || PropertyImmediateDispatchEnabled()) {
				view.DispatchNow();
				return;
			}
			if (registry->queued->exchange(true, std::memory_order_acq_rel)) {
				return;
			}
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
			if (registry == nullptr) {
				return;
			}
			if (registry->alive && !registry->alive->Active()) {
				return;
			}
			// 派发读"当前提交值"：跨线程写还没提交时读 committed_，与改造前一致。
			const T& value = committed_;
			for (std::size_t index = 0; index < kInlineChangedSlots; ++index) {
				ChangedSlot* slot = registry->slots[index].load(std::memory_order_acquire);
				if (slot == nullptr) {
					continue;
				}
				DispatchSlot(*slot, value);
			}
			for (ChangedSlot* node = registry->overflowHead.load(std::memory_order_acquire);
				node != nullptr; node = node->nextOverflow) {
				DispatchSlot(*node, value);
			}
		}

		static void DispatchSlot(ChangedSlot& slot, const T& value) {
			if (!slot.token || !slot.token->Active()) {
				return;
			}
			std::shared_ptr<ConnectionToken> token = slot.token;
			ChangedCallback callback = slot.callback;
			InvokeIfActive(*token, [&] { callback(value); });
		}

		void ReleaseChangedRegistry(ChangedRegistry* registry) {
			if (registry == nullptr) {
				return;
			}
			for (ChangedSlot* slot = registry->owned.load(std::memory_order_acquire);
				slot != nullptr; slot = slot->nextOwned) {
				if (slot->token) {
					slot->token->Disconnect();
				}
			}
			ChangedSlot* slot = registry->owned.exchange(nullptr, std::memory_order_acq_rel);
			while (slot != nullptr) {
				ChangedSlot* next = slot->nextOwned;
				if (slot->heapOwned) {
					std::unique_ptr<ChangedSlot> nodeOwner(slot);
				}
				slot = next;
			}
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
		ChangedCallback changedSync_;   // ChangedInvolve（同步，写线程）
		PropertyCallback primaryCallback_{};
		std::uint32_t primaryCallbackId_ = 0;
		std::uint32_t nextCallbackId_ = 1;
		std::unique_ptr<CallbackNode> extraCallbacks_{};
		WriteInterceptor interceptor_{};
		std::atomic<ChangedRegistry*> changed_{ nullptr };
		std::shared_ptr<ChangedRegistry> changedOwner_;
	};


	namespace detail {
		struct PropertyAccess;
	}

	// =====================================================================
	//  Property<T&> —— getter/setter 视图（偏特化；只非拥有，禁止值构造）
	//
	//  语义与改造前的 ui::Property<T> 完全一致：不存值，只转发 getter/setter，
	//  另可装写拦截器（隐式过渡用）与变更回调（ChangedInvolve）。
	//  线程契约：读/写都在调用线程完成，同步由绑定的目标对象负责。
	// =====================================================================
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

		// 赋值：任意线程。落地由绑定的 setter 负责（标脏 + 下一帧生效）。
		// 安装写拦截器后（隐式过渡），外部首先经过拦截器；动画/布局等内部写走
		// detail::PropertyAccess::Writer 的原始 setter，不经过这里（不会回环）。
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

		// 注册属性变更回调（例如 text 变化后写 translateY/opacity 触发 transition）。
		void ChangedInvolve(ChangedCallback callback) {
			changed_ = std::move(callback);
		}

		// facade 内部接口：安装/清除写拦截器（返回 true 表示拦截器已处理本次写）。
		void SetWriteInterceptor(WriteInterceptor interceptor) {
			interceptor_ = std::move(interceptor);
		}

		[[nodiscard]] bool HasWriteInterceptor() const {
			return static_cast<bool>(interceptor_);
		}

		// 隐式读取：`std::wstring s = w.text;`
		// 返回**值**：TextInput 的文本必须走 LockRead() 复制一份，不能暴露内部引用。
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
	}  // namespace detail

	// ---- 比较：自由函数 + ADL（R29）。视图与值两种形态都支持，两边顺序都支持 ----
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

	// 字符串字面量：没有这两对精确重载时，`p == L"x"` 会同时看到
	// `operator==(Property, const std::wstring&)` 与 `std::operator==(wstring, wchar_t*)`
	// → 二义。const wchar_t* 精确匹配消除二义。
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

	// ---------------------------------------------------------------------
	//  批量提交（R4）：批内写仍直接落 seqlock，但帧首提交推迟到整批结束后的下一帧。
	// ---------------------------------------------------------------------
	namespace property {

		inline void BatchBegin() {
			g_propertyBatchPending.store(true, std::memory_order_release);
			// 只等"正在提交"的这一小段，不阻塞帧循环。
			while (g_propertyCommitActive.load(std::memory_order_acquire)) {
				std::this_thread::yield();
			}
			g_propertyBatchDepth.fetch_add(1, std::memory_order_acq_rel);
		}

		inline void BatchEnd() {
			const int depth = g_propertyBatchDepth.fetch_sub(1, std::memory_order_acq_rel) - 1;
			if (depth <= 0) {
				g_propertyBatchPending.store(false, std::memory_order_release);
				if (g_propertyBatchRequestFrame) {
					g_propertyBatchRequestFrame();
				}
			}
		}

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

	}  // namespace property

}  // namespace common

// std::formatter 特化按语言规则不能 export（MSVC C7760），留在模块净区：
// import 方在 std::format 实例化时仍能匹配到这两份特化。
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

}  // namespace std