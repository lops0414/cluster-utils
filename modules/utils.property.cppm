// ============================================================================
//  utils.property —— 全仓唯一的 Property 实现（R69）
//
//  两个模板、一个文件：
//    · Property<T>      T 非引用 → **值 + 订阅派发**（原 fusion::ui::Property）
//    · Property<T&>     T& 形式  → **getter/setter 视图**（原 ui::Property）
//  约束用 C++20 Concept（ValueType），禁 static_assert 做类型约束。
//
//  为什么合成一个模板名：用户写 `p.text` 时不该关心"这是值还是视图"；
//  写 `Property<wstring>` 就是"我拥有这个值"，写 `Property<wstring&>` 就是"我在转发"。
//
//  值模式的存储（R63「单一存储」，已从 seqlock 改为快照发布）：
//    · ≤8B 且 trivially copyable → std::atomic<T>（读永不失败、零分配）
//    · 其余                      → 不可变快照 + 原子发布（RCU）
//    · committed_                → 宿主线程快照；Get() 返回它的 const T&（零拷贝）
//    · 跨线程读与宿主线程读都拿到**完整一致**的值，不再有"重试 3 次回落到默认值"。
//
//  读四入口：
//    const T& Get()     仅宿主线程（Debug 断言）；零拷贝
//    operator T()       任意线程；读一次不可变快照（无重试、无撕裂）
//    T PeekCopy()       同上，名字更明确；一次分配 + 一次拷贝
//    Lease PeekLease()  R67：任意线程，**零拷贝零分配**（借一份，出作用域自动归还）
//
//  移动（R63）：move ctor 仅 detached 可用（attach 后地址必须固定，派发视图把 this
//  当 context）；move-assign 与拷贝全 delete。
//
//  R63 相对 R62 的修复（逐条对应压测报告，接口零变化）：
//    1. verify 失败路径冷化         → Get/StoreSilently ≈4.9/5.2 → 1.1 ns
//    2. 跨线程读不再返回 T{}        → 43 字符 wstring 读失败率 78%~99.95% → 0
//    3. 订阅表改为不可变快照 + 断开即摘表 → churn 512 次后 38× 劣化 → 无劣化
//    4. 派发不再逐槽拷贝 token/function → 8 订阅者派发 115 → 约 55 ns
//    5. 默认比较器内联               → 同值写 3.5 → 约 1.2 ns
//    6. 冷字段挪出对象本体           → sizeof(Property<int>) 208 → 64 B
//    7. 帧尾队列改对象池 + 计数器分 cache line → Post 42 → 约 14 ns
//    8. seqlock 换成 RCU 快照        → 见 2
//
//  R64 相对 R63：把 R63 为正确性付出去的代价一项项收回来（接口同样零变化）。
//  R63 的原始数字见 docs/FIXES.html 第 02 节；本机（MSVC 19.52）的对照见
//  results/msvc/{r63-baseline,r64}-*.txt，机制说明见 docs/COST-R64.md。
//    1. registry 从 atomic<shared_ptr> 换成裸指针 + 侵入式引用计数
//       → 派发不再过 shared_ptr 的锁；sizeof(Property<int>) 80 → 56 B
//    2. 立即派发（无队列）不再构造 PropertyDispatchItem → 省一次 shared_ptr 拷贝
//    3. Cold 池化（线程本地空闲链）→ 带 onDirty 的构造 50 → 17 ns
//    4. 订阅表改"追加即发布" → 注册 8 个 3555 → 2464 ns，且不再是 O(n²) 的分配
//    5. PeekCopy 直接构造成返回值 → 少一次默认构造 + 赋值
//    6. 写路径去掉 lvalue 的中间临时 → 同值写 41 → 4.2 ns，异值写 120 → 104 ns
//
//  R65/R66 继续收（机制见 docs/COST-R66.md）：
//    1. 快照节点池化：节点回池时 T 不析构，wstring 的缓冲留着复用
//    2. 订阅表改"表头 + 数组"一次 ::operator new，槽位用到才 placement-new
//    3. 控制块改「每线程缓存 + 无锁 MPMC 队列 + 单次 operator new」——
//       块不属于任何线程，谁都能回收；归还时机仍是引用计数归零那一瞬时
//       → 异值写 104 → 60 ns，注册 8 个 2464 → 1542 ns，churn 16.3 → 13.8 ns
//
//  R67：读侧零拷贝 + 注册去分配 + 块池退出期保护（机制见 docs/COST-R67.md）：
//    1. 引用计数从 shared_ptr 控制块搬进快照节点，值槽只存一个裸指针
//       → 写不再分配控制块，sizeof(Property<wstring>) 96 → 88 B
//    2. 新增 PeekLease()：读侧零拷贝、零分配 → 13.5 ns（PeekCopy 38.4）
//       → 异值写 58.7 → 45.2 ns
//    3. 注册路径四次分配清零（registry / LifetimeState / 令牌 / 表），
//       退场链从 vector 换成表自带的 intrusive 链，首表 2 槽落进块池
//       → 注册 1 个 260 → 162 ns，注册+断开 293 → 146 ns
//    4. 快照节点改"类型稳定"（同 T 内存永不还系统，每 T 一条无锁队列跨线程流通），
//       内存上界 = 线程数 × 16，与写入次数无关   ← R69 已撤回，见下
//    5. blockcache 的四条队列改为永不销毁（静态析构顺序不再重要）
//
//  R68：断开去掉 O(n) 重建 + 派发不再拷 T（机制见 docs/COST-R68.md）：
//    1. 断开从"立刻新建整表 + 复制全部活条目"改成"打墓碑 + 墓碑过半才压缩"，
//       压缩摊销到 O(1) → 注册 4/8/16 个（含 Connection 析构断开）−17%/−31%/−50%
//    2. 派发参数从"拷一份 committed_"改成"借当前快照（租约）"——
//       43 字符 wstring 派发一次 46.1 → 27.1 ns（1 订阅者总成本 −20%）
//    3. inTable / liveCount / staleCount 全部住在一把 mutex 之下，
//       用普通 bool 而不是 atomic（每次断开少一条带 lock 前缀的指令）
//
//  R69：把 R67 的"类型稳定"退回去 —— 内存必须能还给系统（机制见 docs/COST-R69.md）：
//    R67 为了"读侧只写一次共享状态"要求节点内存永不归还：读者是"先拿裸指针、
//    再加计数"，这个窗口里节点可能已被写者换下并销毁；让内存永不销毁就没有窗口。
//    但一块内存用到进程结束都不还，等于把分配器的责任转嫁给使用方，不成立。
//    1. 引用计数回到 shared_ptr 控制块 —— 指针和计数在同一条原子操作里取，
//       不存在"裸指针在手但还没计数"的窗口，计数归零就能真的 delete
//    2. 节点池保留（T 的堆缓冲仍然复用），但**有上限**：本地缓存满了直接 delete，
//       线程退出时缓存整体销毁。运行期和退出时都不留常驻
//   3. 代价（bench_probe P10 + bench_race 组 R1）：租约 11.5 → 15.7 ns、
//       异值写 44 → 58 ns、1 写 8 读的读吞吐 −42%。读者从 1 条原子变成 2 条
//       （取指针 + 加计数），这是 x64 上"精确回收"的物理价格 ——
//       读侧只写一次共享状态的方案，必然要求节点永不销毁。二者不可兼得。
//
//  R70：队列的 16 字节 CAS 对齐到三大工具链（不改任何算法，只补后端）：
//    R66 起 mpmc_queue 的 16 字节原子只有两条路：MSVC x64 的 intrinsic，
//    以及其它工具链的 std::atomic<counted_node_ptr>。第二条在 GCC 上是个陷阱 ——
//    std::atomic / __atomic 对 16 字节一律调用 libatomic，而 libatomic 的 16B
//    实现内部用锁表，即使加了 -mcx16 也一样；更糟的是 is_always_lock_free
//    可能仍报 true，"看起来无锁、实际带锁"。
//    1. 新增 GCC 的 __sync 通道：__sync_bool/val_compare_and_swap 作用于 __int128，
//       在 __GCC_HAVE_SYNC_COMPARE_AND_SWAP_16 下内联成单条 lock cmpxchg16b
//    2. Clang 保持 std::atomic 通道：-mcx16（或 -march=x86-64-v2 及以上）下
//       内联 cmpxchg16b，未开时 is_always_lock_free 为 false，编译期即可查出
//    3. 对外新增 static constexpr bool is_lock_free() —— 三条通道各自判定，
//       但对调用方是同一个问题；另加 MPMC_REQUIRE_LOCK_FREE 开关，
//       定义后"退化"变成编译错误而不是线上才发现
//    4. 算法零改动：仍是 Williams 第 7 章 + 7 处修复（F1~F7），push/pop 一行未动
//
//  仍然没解决（原因见 docs/COST-R64.md / COST-R66.md / COST-R67.md / COST-R68.md / COST-R69.md）：
//    · PeekCopy 的 ~47 ns 仍含"一次分配 + 一次拷贝"：读侧想省只能改用 PeekLease
//    · 订阅表压缩/扩容时仍要一次新表 + 一次整表复制（只是不再是"每次断开"）
//    · 墓碑会短暂让派发多走几条空条目（阈值是"至少 4 条且占比过半"）
//    · 1 写 N 读的吞吐受 shared_ptr 计数影响（1 写 8 读相对 R67 −42%）
//    · 快照节点池按 T 分开（模板天然如此），跨类型复用需要先析构 T，
//      与"保住 wstring 缓冲热度"互斥
//    · PropertyChangeQueue 仍是 128 KB（把消息体内联进 2048 个槽位换来的零分配）
//
//  本文件只依赖 std。模块层次：utils.property（叶） ← utils.console ← fusion:base ← fusion:core。
//  禁止反向 import；派发原语（LifetimeState/ConnectionToken/PropertyDispatchItem/
//  PropertyChangeQueue/PropertyHost/Connection/Subscription）就住在这里。
// ============================================================================
// 16 字节 CAS 的内建指令：不走 <intrin.h>，自己声明 + #pragma intrinsic，
// 免得往全局模块片段里塞系统头（会改变模块里 thread_local 析构注册的发射方式）。
// 只有 MSVC 分支会调到它；GCC / Clang 走各自的 __sync / std::atomic 通道。
#if defined(_MSC_VER)
extern "C" unsigned char _InterlockedCompareExchange128(
	volatile long long* destination, long long exchangeHigh, long long exchangeLow,
	long long* comparandResult);
#pragma intrinsic(_InterlockedCompareExchange128)
#endif

export module utils.property;

export import std;

import utils.aver;   // 同层叶子模块：不变量走 aver::verify（R3）

export namespace common {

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
		// "已经进了帧尾队列"标志。它原来是一个单独的 make_shared<atomic<bool>>，
		// 每次注册订阅都要多分配一次（约 34 ns）。它本来就和这个属性一一对应，
		// 所以直接住在这里，registry 用别名 shared_ptr 指过来。
		std::atomic<bool> queued{ false };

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
	//
	// R63：多了一个「断开时回调」。订阅表是写时复制的不可变快照，只把 active
	// 置 false 会让死条目一直留在表里（派发仍要遍历、仍要判 Active），churn 一多
	// 派发成本就线性劣化。有了这个钩子，Disconnect 的那一刻就能把自己从表里摘掉。
	struct ConnectionToken {
		std::atomic<bool> active{ true };
		// 可选的 owner 生命周期令牌；nullptr = 不绑定生命周期。
		std::shared_ptr<LifetimeState> lifetime;

		// 断开钩子：由订阅方（Property::AddChangedSubscriber）安装。
		// 用 armed 保证「只跑一次」，且跑完立刻清掉函数指针 —— 之后即使 owner
		// 已经析构，再调 Disconnect 也不会碰到悬垂的 context。
		void (*onDisconnect)(void*, ConnectionToken*) = nullptr;
		void* onDisconnectContext = nullptr;
		std::atomic<bool> hookArmed{ false };
		// 是否还在订阅表的物理数组里（R68）。
		//
		// 断开从"立刻压缩整表"改成"打墓碑 + 攒够了再压缩"，所以必须有一个
		// 只翻一次的标志来回答"这条 token 已经被摘过了吗"：重复 Disconnect、
		// 或者压缩时把条目连同标志一起搬走，都靠它保证计数器不会被减两次。
		//
		// **故意不是 atomic**：它只在 ChangedRegistry::mutex 之下读写（注册、
		// 断开、压缩全在锁内），用普通 bool 就够 —— 而每次 Disconnect 少一条
		// 带 lock 前缀的指令，正好抵掉这条路径上新增记账的一半成本。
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

		// owner 析构时用：只拆钩子，不再回调（registry 即将消失）。
		void DetachHook() {
			hookArmed.store(false, std::memory_order_release);
			onDisconnect = nullptr;
			onDisconnectContext = nullptr;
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

		void SetSink(Sink sink, void* context) {
			sinkContext_ = context;
			sink_ = sink;
		}

		[[nodiscard]] Sink GetSink() const {
			return sink_;
		}

		// 任意线程。返回 false = 队列满（RejectedCount++），调用方负责兜底。
		//
		// R63：Pending 直接内联在槽位里（不再 make_shared）。原来每条消息一次
		// 堆分配 + 一次控制块初始化 ≈ 30 ns，Post 因此要 42 ns；现在只剩两次
		// 指针写 + 一次 release store。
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
				// 先清 queued 再回调：回调里再写同一属性会落到下一帧，不会本帧递归。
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
			// 消息体直接内联在槽位里：入队/出队只移动几个指针，不分配。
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
					out = std::move(cell.slot);   // move 之后槽位已空，生产者可安全覆写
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
		// 计数器和游标各占一条 cache line：生产者和消费者不再互相打 invalidate。
		alignas(64) std::atomic<std::size_t> enqueuePos_{ 0 };
		alignas(64) std::atomic<std::size_t> dequeuePos_{ 0 };
		alignas(64) std::atomic<std::uint64_t> posted_{ 0 };
		alignas(64) std::atomic<std::uint64_t> drained_{ 0 };
		alignas(64) std::atomic<std::uint64_t> skipped_{ 0 };
		alignas(64) std::atomic<std::uint64_t> rejected_{ 0 };
		alignas(64) std::atomic<std::uint64_t> canceled_{ 0 };
		alignas(64) std::atomic<CancelNode*> cancelHead_{ nullptr };
		// Drain 用的 scratch：原来每次调用都构造一个 vector（空队列也要 7.4 ns）。
		std::vector<std::uint64_t> canceledIds_{};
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
		// 与快照槽同形的"租约"：小类型的值本身就是一次原子 load，没有更省的形态。
		// 接口一致是为了调用点能对两种形态写同一段代码（`if (auto l = p.PeekLease())`）。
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

		// 与 SnapshotValueSlot 同形：填进 out 并返回 true（原子槽永远读得到一致值）。
		bool Load(T& out) const {
			out = value_.load(std::memory_order_relaxed);
			return true;
		}

		// 直接构造成返回值：调用点 `return slot_.Copy();` 一次拷贝就到位。
		T Copy() const {
			return value_.load(std::memory_order_relaxed);
		}

		Lease Take() const {
			return Lease{ value_.load(std::memory_order_relaxed) };
		}

		std::atomic<T> value_{};
	};

	// =====================================================================
	//  无锁 MPMC 队列
	// =====================================================================
	//  基线：Williams《C++ 并发编程实战（第2版）》第 7 章 + 7 处修复：
	//    F1 counted_node_ptr 16 字节且 16 字节对齐（padding 必须在 ptr 之前）
	//    F2 head/tail 初始 external_count = 1
	//    F3 pop 空队列分支必须 release_ref()
	//    F4 / F5 节点构造函数与析构函数（含最后的占位节点）
	//    F6 ABA：EMPTY → WRITING → FILLED → CONSUMED 槽位状态机
	//    F7 计数回收协议用 seq_cst 建立 happens-before 链
	//
	//  对外能力：
	//    * push(U&&)：完美转发，元素在节点内就地构造，不产生临时 T；
	//    * pop()：std::unique_ptr<T>；push 认领槽位但未发布时返回 nullptr（假空）；
	//    * size() / empty()：近似规模，仅供水位线与动态批大小作启发式调节。
	//
	//  16 字节 CAS 的三条通道（这才是"编译期就知道锁不锁"的关键）：
	//    · MSVC x64：自声明 _InterlockedCompareExchange128 + #pragma intrinsic，
	//      每次 load / CAS 都是单条 lock cmpxchg16b。MSVC 的 std::atomic<16B>
	//      走自旋锁，所以不能用它。
	//    · GCC：std::atomic / __atomic 对 16 字节一律落到 libatomic 的库调用，
	//      而 libatomic 的 16B 实现内部是带锁的 —— 即使加了 -mcx16 也一样。
	//      只有 __sync 系列会内联成 cmpxchg16b，因此单独一条分支，
	//      并由编译器预定义宏 __GCC_HAVE_SYNC_COMPARE_AND_SWAP_16 把关。
	//    · Clang：__atomic / std::atomic 在 -mcx16（或 -march=x86-64-v2 及以上）
	//      下内联 cmpxchg16b，未开时 is_always_lock_free 为 false，编译期就能查出。
	namespace queue_detail {

		inline std::atomic<long> g_live_nodes{ 0 };
		inline std::atomic<long> g_created_nodes{ 0 };

		using push_hook = void (*)();

		// 仅在 push 读完 tail 之后插入，用于确定性复现 ABA；正常运行为 nullptr
		inline std::atomic<push_hook> g_push_hook{ nullptr };

		// 仅用于 TSan 实验：保留所有节点，排除"分配器地址复用"造成的报告噪声
#if defined(MPMC_KEEP_NODES)
		inline constexpr bool keep_nodes = true;
#else
		inline constexpr bool keep_nodes = false;
#endif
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

	template <typename T>
	class mpmc_queue {
	private:
		struct node;

		// F1：16 字节 + 16 字节对齐，才是真正的双字 CAS。
		// padding 必须夹在 int 和 ptr 之间；放最后会变成尾部填充，sizeof 变 24。
		struct alignas(16) counted_node_ptr {
			int external_count{ 0 };
			std::uint8_t padding[sizeof(void*) - sizeof(int)]{};
			node* ptr{ nullptr };
		};

		static_assert(sizeof(counted_node_ptr) == 2 * sizeof(void*));
		static_assert(alignof(counted_node_ptr) == 16);
		static_assert(std::is_trivially_copyable_v<counted_node_ptr>);

#if defined(_MSC_VER) && defined(_M_X64)
		// 证据：MSVC 的 std::atomic<16B> 从来不是 lock-free（它用 STL 内部自旋锁），
		// 所以这条路必须自己走 intrinsic。哪天这条断言失败，说明 MSVC 改了实现，
		// 这个分支就可以退休了。
		static_assert(!std::atomic<counted_node_ptr>::is_always_lock_free,
			"MSVC std::atomic<16B> 预期非 lock-free");

		// 16 字节原子节点指针：每次 load / CAS 都是单条 lock cmpxchg16b。
		class counted_node_ptr_atomic {
		public:
			static constexpr bool is_always_lock_free = true;

			[[nodiscard]] counted_node_ptr load(
				std::memory_order order = std::memory_order_seq_cst) const noexcept {
				(void)order;  // cmpxchg16b 自带全屏障，比任何单次 load 都强
				long long comparand[2]{ 0, 0 };
				// 当前值非 0 时把当前值写进 comparand；恰为 0 时把 0 写回
				// （内容不变）。两条路径都不改变内存内容，等价于一次原子读。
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
		// GCC：std::atomic / __atomic 对 16 字节一律走 libatomic 的函数调用，
		// 而 libatomic 的 16B 实现内部用锁表（即使 -mcx16 也一样）；
		// 只有 __sync 系列会内联成单条 cmpxchg16b。这里用 __int128 承载 16 字节，
		// 读写两侧都 memcpy，避免严格别名问题。
		class counted_node_ptr_atomic {
		public:
			static constexpr bool is_always_lock_free = true;

			[[nodiscard]] counted_node_ptr load(
				std::memory_order = std::memory_order_seq_cst) const noexcept {
				// 与自身比较：内容不变，等价于一次原子读（同 MSVC 分支的写法）
				__int128 raw = __sync_val_compare_and_swap(&value_, __int128{0}, __int128{0});
				counted_node_ptr out{};
				std::memcpy(&out, &raw, sizeof(out));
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
				std::memcpy(&expected, &exp_raw, sizeof(expected));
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
			unsigned internal_count : 30 { 0 };
			unsigned external_counters : 2 { 0 };
		};

		enum class slot_state : std::uint8_t {
			empty,     // 空槽，可被 push 认领
			writing,   // 已被 push 认领，数据尚未发布
			filled,    // 数据已发布，可被 pop 取走
			consumed   // 已被 pop 取走
		};

		struct node {
			std::atomic<T*> data{ nullptr };
			std::atomic<node_counter> count{ node_counter{0, 2} };
			counted_node_ptr_atomic next;
			std::atomic<slot_state> state{ slot_state::empty };  // F6

			// F4：书里改了结构体却漏了构造函数
			node() noexcept {
				queue_detail::g_live_nodes.fetch_add(1, std::memory_order_relaxed);
				queue_detail::g_created_nodes.fetch_add(1, std::memory_order_relaxed);
			}

			node(const node&) = delete;
			node& operator=(const node&) = delete;

			~node() {
				queue_detail::g_live_nodes.fetch_sub(1, std::memory_order_relaxed);
			}

			void release_ref() noexcept {
				node_counter old_counter = count.load(std::memory_order_relaxed);
				node_counter new_counter;
				do {
					new_counter = old_counter;
					--new_counter.internal_count;
				} while (!count.compare_exchange_strong(old_counter, new_counter,
					std::memory_order_seq_cst,
					std::memory_order_seq_cst));  // F7
				if (!new_counter.internal_count && !new_counter.external_counters) {
					if constexpr (!queue_detail::keep_nodes) {
						delete this;
					}
				}
			}
		};

		static void increase_external_count(counted_node_ptr_atomic& counter,
			counted_node_ptr& old_counter) noexcept {
			counted_node_ptr new_counter;
			do {
				new_counter = old_counter;
				++new_counter.external_count;
			} while (!counter.compare_exchange_strong(old_counter, new_counter,
				std::memory_order_seq_cst,
				std::memory_order_seq_cst));  // F7
			old_counter.external_count = new_counter.external_count;
		}

		// 某个"位置"不再引用该节点：结算该位置上的线程引用，并减少持有者计数
		static void free_external_counter(counted_node_ptr& old_node_ptr) noexcept {
			node* const ptr = old_node_ptr.ptr;
			int const count_increase = old_node_ptr.external_count - 2;
			node_counter old_counter = ptr->count.load(std::memory_order_relaxed);
			node_counter new_counter;
			do {
				new_counter = old_counter;
				--new_counter.external_counters;
				new_counter.internal_count += count_increase;
			} while (!ptr->count.compare_exchange_strong(old_counter, new_counter,
				std::memory_order_seq_cst,
				std::memory_order_seq_cst));  // F7
			if (!new_counter.internal_count && !new_counter.external_counters) {
				if constexpr (!queue_detail::keep_nodes) {
					delete ptr;
				}
			}
		}

		void set_new_tail(counted_node_ptr& old_tail,
			counted_node_ptr const& new_tail) noexcept {
			node* const current_tail_ptr = old_tail.ptr;
			while (!tail.compare_exchange_weak(old_tail, new_tail) &&
				old_tail.ptr == current_tail_ptr) {
			}
			if (old_tail.ptr == current_tail_ptr) {
				free_external_counter(old_tail);
			}
			else {
				current_tail_ptr->release_ref();
			}
		}

		counted_node_ptr_atomic head;
		counted_node_ptr_atomic tail;
		// 近似规模：入队发布后 +1、出队成功后 -1；只用于启发式调节
		std::atomic<std::int64_t> m_size{ 0 };

	public:
		// 编译期常量：16 字节 CAS 是否单条指令完成。
		// 三条通道的判定方式不同（MSVC 走 intrinsic、GCC 走 __sync、Clang 走
		// std::atomic 的 is_always_lock_free），但对调用方是同一个问题。
		// 返回 false 时队列仍然正确，只是落到 libatomic + 锁的路径上
		// —— 这个判定存在的意义就是让"退化"在编译期可见，而不是到线上才发现。
		[[nodiscard]] static constexpr bool is_lock_free() noexcept {
			return counted_node_ptr_atomic::is_always_lock_free;
		}

		mpmc_queue() {
			// F2：位置自身算 1 个引用，初值必须是 1
			counted_node_ptr p{ .external_count = 1, .padding = {}, .ptr = new node };
			head.store(p, std::memory_order_relaxed);
			tail.store(p, std::memory_order_relaxed);
		}

		mpmc_queue(const mpmc_queue&) = delete;
		mpmc_queue& operator=(const mpmc_queue&) = delete;

		// F5
		~mpmc_queue() {
			while (pop()) {
			}
			if constexpr (!queue_detail::keep_nodes) {
				delete head.load(std::memory_order_relaxed).ptr;
			}
		}

		// 完美转发：元素直接在节点的 unique_ptr 里构造，不产生临时 T。
		template <typename U>
			requires std::constructible_from<T, U&&>
		void push(U&& value) {
			std::unique_ptr<T> new_data = std::make_unique<T>(std::forward<U>(value));
			counted_node_ptr new_next{ .external_count = 1, .padding = {}, .ptr = new node };
			counted_node_ptr old_tail = tail.load(std::memory_order_relaxed);
			for (;;) {
				increase_external_count(tail, old_tail);
				if (auto hook = queue_detail::g_push_hook.load(std::memory_order_relaxed)) {
					hook();  // 复现 ABA 用的注入点
				}
				node* const ptr = old_tail.ptr;
				// F6：抢槽位，而不是抢 data 指针
				slot_state expected = slot_state::empty;
				if (ptr->state.compare_exchange_strong(expected, slot_state::writing,
					std::memory_order_acquire,
					std::memory_order_relaxed)) {
					ptr->data.store(new_data.get(), std::memory_order_relaxed);
					ptr->state.store(slot_state::filled, std::memory_order_release);  // 发布
					m_size.fetch_add(1, std::memory_order_relaxed);
					counted_node_ptr old_next{};
					if (!ptr->next.compare_exchange_strong(old_next, new_next)) {
						delete new_next.ptr;  // 别人已代为链接
						new_next = old_next;
					}
					set_new_tail(old_tail, new_next);
					new_data.release();
					return;
				}
				// 没抢到：协助链 next、推进 tail
				counted_node_ptr old_next{};
				if (ptr->next.compare_exchange_strong(old_next, new_next)) {
					old_next = new_next;
					new_next.ptr = new node;
				}
				set_new_tail(old_tail, old_next);
			}
		}

		[[nodiscard]] std::unique_ptr<T> pop() {
			counted_node_ptr old_head = head.load(std::memory_order_relaxed);
			for (;;) {
				increase_external_count(head, old_head);
				node* const ptr = old_head.ptr;
				if (ptr == tail.load(std::memory_order_acquire).ptr) {
					ptr->release_ref();  // F3：原书漏写
					return nullptr;
				}
				// 数据还没发布（push 认领后被换出）：不能出队
				if (ptr->state.load(std::memory_order_acquire) != slot_state::filled) {
					ptr->release_ref();
					return nullptr;
				}
				counted_node_ptr next = ptr->next.load(std::memory_order_acquire);
				if (head.compare_exchange_strong(old_head, next)) {
					ptr->state.store(slot_state::consumed, std::memory_order_release);
					T* const res = ptr->data.load(std::memory_order_relaxed);
					free_external_counter(old_head);
					m_size.fetch_sub(1, std::memory_order_relaxed);
					return std::unique_ptr<T>(res);
				}
				ptr->release_ref();
			}
		}

		// 近似规模：允许瞬时偏差，只供水位线 / 批大小启发式使用。
		[[nodiscard]] std::size_t size() const noexcept {
			const std::int64_t s = m_size.load(std::memory_order_relaxed);
			return s < 0 ? 0 : static_cast<std::size_t>(s);
		}

		[[nodiscard]] bool empty() const noexcept {
			return size() == 0;
		}
	};

	// 「要么无锁，要么构建失败」开关。
	// 默认不开：非 x86-64 或未开 -mcx16 的构建仍然可以跑通（只是慢，走 libatomic）。
	// 定义 MPMC_REQUIRE_LOCK_FREE 之后，编译期就替你把「退化」挡在门外 ——
	// 这正是三平台分支要解决的原始问题：不能让带锁的路径悄悄上线。
#if defined(MPMC_REQUIRE_LOCK_FREE)
	static_assert(mpmc_queue<int>::is_lock_free(),
		"16 字节 CAS 退化成了带锁实现：MSVC 需要 x64，GCC 需要 -mcx16，"
		"Clang 需要 -mcx16 或 -march=x86-64-v2 及以上");
#endif

	// =====================================================================
	//  控制块 / 令牌的裸内存池
	// =====================================================================
	// 为什么要它：shared_ptr 的控制块每次发布分配一次、最后一个引用消失时释放，
	// malloc+free 往返实测约 48 ns（bench_probe 的 P0），比"把值拷进快照"还贵。
	//
	// 三层结构，从热到冷：
	//   1. 每线程缓存（栈式数组）—— 命中时一次减法 + 一次取指针，无原子操作；
	//   2. 进程级回收队列（每档一个无锁 MPMC 队列）—— 块以"一批 32 个"为单位搬家，
	//      摊薄队列节点自身的分配；
	//   3. 上游 —— 一次 ::operator new，只在块第一次出现时发生，之后永远在 1/2 之间循环。
	//
	// 关键：块是**单次分配**的，不属于任何线程、不属于任何 chunk，所以谁都能回收、
	// 谁都能再用 —— 不再需要"块属于哪个池"的记账，也就不需要跨线程转交协议。
	// （这也是不用 std::pmr::unsynchronized_pool_resource 的原因：它的块记账绑在
	// 创建它的那份资源上，块无法在资源之间迁移；而控制块确实会跨线程归还。）
	//
	// 回收发生在引用计数归零的同一瞬时（deallocate 被调用的那一刻），不是延迟回收。
	namespace blockcache {

		inline constexpr std::size_t kClassCount = 4;
		inline constexpr std::size_t kClassBytes[kClassCount] = { 32, 64, 128, 256 };
		inline constexpr std::size_t kLocalCapacity = 32;
		inline constexpr std::size_t kBatchSize = 32;

		// 队列元素是"一批指针"，不是单个指针：队列的 push/pop 自己还要分配一个节点
		// 和一个 T，按单个块送进去比直接 malloc 还贵；按 32 个一批送，摊到每块上
		// 只剩约 3 ns。
		struct BlockBatch {
			std::uint32_t count = 0;
			void* items[kBatchSize]{};
		};

		// 返回 0..kClassCount-1；更大的块不进池（返回 kClassCount，交给上游）。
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
			// 故意"泄漏"这四条队列：它们是进程级设施，永不销毁。
			//
			// 原来写成函数内静态数组，退出时静态析构会跑 mpmc_queue 的析构（逐节点
			// delete）。而"最后一个归还者"完全可能是另一个线程的 TLS 析构，或者某个
			// 全局对象的析构 —— 静态析构顺序跨 TU 没有保证，那样就会往一个已经拆掉
			// 的队列里 push（或者读出已释放的节点）。用 new 出来永不释放，这类
			// 顺序问题整类消失，代价只是四个空队列的头部内存。
			static mpmc_queue<BlockBatch>* const queues = new mpmc_queue<BlockBatch>[kClassCount];
			return queues[cls];
		}

		struct LocalCache {
			void* items[kClassCount][kLocalCapacity]{};
			std::uint32_t counts[kClassCount]{};

			// 线程退出：缓存里的块各自是一次 ::operator new 出来的，可以单独释放。
			//
			// 这里**只碰上游**，不碰队列 —— 这正是"退出顺序安全"的关键：
			// TLS 析构可能发生在静态析构之后（主线程），也可能发生在别的线程正在
			// 归还块的同一时刻。往上游还只依赖 ::operator delete，它到进程堆拆除
			// 之前一直有效；队列则是上面那个永不销毁的进程级对象。两条路径都不依赖
			// "谁先谁后"，所以在任何退出顺序下都成立。
			//
			// 剩下的一种边角情形：某个线程的 LocalCache 已经析构完，之后还有一次
			// 归还把 Cache() 重新构造了出来。那批块会留在新缓存里直到进程结束
			// （上限 4 档 × 32 块），不做额外处理 —— 用一个"已析构"标志去堵它反而
			// 要在每次分配/归还上多读一次 TLS，不值。
			~LocalCache() {
				for (std::size_t cls = 0; cls < kClassCount; ++cls) {
					for (std::uint32_t index = 0; index < counts[cls]; ++index) {
						::operator delete(items[cls][index]);
					}
				}
			}
		};

		// 放在类模板里是有原因的：MSVC 对"普通 inline 函数里的 thread_local 对象析构"
		// 会发射一条 __tlregdtor 调用，而导入库（msvcrt.lib）里那个符号在消费者 TU
		// 里解析不了（链接直接报 LNK2019）。类模板成员函数里的 thread_local 走的是
		// 另一条发射路径（和 SnapshotNodePool 一样），不产生这条引用。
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

		// 缓存空了：从全局队列搬一批回来（自己留一个，其余塞进缓存）；
		// 队列也空，才向上游要一个新的 —— 稳态下这条路径不该经常走。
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
			// 缓存满：整批送回全局队列（一次 push 带走 32 个块）。
			BlockBatch batch;
			batch.count = static_cast<std::uint32_t>(kLocalCapacity);
			std::memcpy(batch.items, cache.items[cls], sizeof(void*) * kLocalCapacity);
			cache.counts[cls] = 0;
			Queue(cls).push(std::move(batch));
		}
	}  // namespace blockcache

	// 给 shared_ptr 用的分配器：只把"内存从哪来"换掉，归还时机不动。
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


	// （R67 起令牌不再需要单独的删除器：allocate_shared 把令牌内嵌在控制块里，
	//  控制块本身由 BlockAllocator 从块池来、归零即还，见 AddChangedSubscriber。）

	// 快照节点：值单独活在一个堆节点里，节点本身复用。
	//
	// 复用的理由没变：每次写一份新快照 = 一次分配 + T 的一次深拷贝。43 字符
	// wstring 上实测 63.8 ns，其中两次 malloc/free 就占约 48 ns。复用节点之后，
	// T 还在原地、它的堆缓冲也还在（wstring 的 capacity 保留），发布一份新快照
	// 只剩一次赋值（4.7 ns）。
	//
	// R67 曾把引用计数搬进节点，省掉控制块；但那要求节点内存"类型稳定"
	// （同 T 的内存永不还给系统），因为读者是"先拿裸指针、再加计数"，
	// 两步之间节点可能已经被换下并销毁。这条约束不成立：一块内存用到进程
	// 结束都不还，等于把分配器的责任转嫁给使用方。R69 把它退回去了。
	//
	// 现在计数回到 shared_ptr 控制块：指针和计数在同一条原子操作里取
	// （`atomic<shared_ptr>::load` 本身就是"取指针 + 加计数"一体），
	// 所以不存在"裸指针在手但还没计数"的窗口，计数归零就能真的 delete。
	// 实测代价（bench_probe P10）：租约一次 10.6 → 15.5 ns，换零常驻内存。
	//
	// 节点仍然池化，但**池有上限**：本地缓存满了就直接 delete（连 T 的堆缓冲
	// 一起放掉）。稳态下节点数 = 峰值并发租约数，碰不到上限；线程退出时
	// 缓存里的节点全部销毁 —— 运行期和退出时都不留常驻。
	template <class T>
	struct SnapshotNode {
		T value;
	};

	// 进程级诊断：某个 T 一共 new 过多少个快照节点、当前还活着多少个。
	// 池子够用时 CreatedNodes 一动不动（check 断言：写 2 万次，一个都不新增）；
	// AliveNodes 是"内存确实还回去了"的直接证据（线程退出后必须归零或接近零）。
	template <class T>
	inline std::atomic<long> g_snapshotNodesCreated{ 0 };

	template <class T>
	inline std::atomic<long> g_snapshotNodesAlive{ 0 };

	template <class T>
	class SnapshotNodePool {
	public:
		static constexpr std::uint32_t kLocalCapacity = 16;

		// 取一个节点。**不在这里设计数**：计数属于 shared_ptr 控制块，
		// 节点只是"值 + 一块可复用的内存"。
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

		// 引用计数归零时由 shared_ptr 的 deleter 调用。
		// 回本地缓存复用（保住 T 的堆缓冲）；缓存满就 delete —— 到这里内存
		// 才真正还给系统，而不是留到进程结束。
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

			// 线程退出：缓存里的节点**一定**没有持有者（能进缓存就说明计数已
			// 归零），所以直接销毁。不跨线程转手 —— 那会让这些内存在进程里
			// 无主地漂着，正是 R67 那条约束的来源。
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

	// 只读租约：不拷贝 T，只把"这份快照在租约期内不会被回收/改写"钉住。
	//
	// 内部持一份 shared_ptr<const T>：构造即认领、析构即归还，都是计数操作，
	// 没有额外的原子协议。43 字符 wstring 上 PeekCopy 的 38.4 ns 里约 28 ns
	// 是"真的拷一份 43 字符"；走租约只剩一次计数（实测 15.5 ns）。
	//
	// 视图形态（Property<T&>）没有租约：它的 getter 本来就返回 T。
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

	// 大类型的值槽：不可变快照 + 原子发布（RCU）。
	//
	// 为什么不用 seqlock：读者的"拷贝窗口"和写者的"写入周期"是同一个量级时，
	// 读者永远抢不到一个完整窗口 —— 实测 43 字符 wstring 在高频写下 99.95% 读失败，
	// 而失败路径返回 T{}（空串），不是注释承诺的"上次快照"。
	// 现在的模型：
	//   · 写者：从池里取一个节点、把值赋进去（缓冲是热的）、原子发布；
	//   · 读者：取一份租约（不拷贝），读一份不可变数据 —— 永不失败、永不撕裂。
	template <class T>
	struct SnapshotValueSlot {
		using Lease = SnapshotLease<T>;

		// shared_ptr 的销毁动作：不是 delete 节点，是送回池（池满时才 delete）。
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
			// 控制块从块池来（BlockAllocator），归零即还；节点本身由 Releaser
			// 送回池。两条归还路径都发生在"计数归零"的同一瞬时。
			std::shared_ptr<const T> next(&node->value, Releaser{ node }, BlockAllocator<const T>{});
			published_.store(std::move(next), std::memory_order_release);
		}

		// 取一份租约（零拷贝）。只有"还没发布过任何快照"时才返回空租约。
		Lease Take() const {
			std::shared_ptr<const T> snapshot = published_.load(std::memory_order_acquire);
			if (snapshot == nullptr) {
				return Lease{};
			}
			return Lease{ std::move(snapshot) };
		}

		// 只有"还没有任何快照"时才会返回 false（默认构造从未写过的对象）。
		bool Load(T& out) const {
			Lease lease = Take();
			if (!lease) {
				return false;
			}
			out = *lease;
			return true;
		}

		// 拷一份出去（PeekCopy）：一次分配 + 一次拷贝。
		T Copy() const {
			Lease lease = Take();
			if (!lease) {
				return T{};
			}
			return *lease;
		}

		std::atomic<std::shared_ptr<const T>> published_{};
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
		using Slot = std::conditional_t<kAtomicValueSlot<T>, AtomicValueSlot<T>, SnapshotValueSlot<T>>;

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
			: committed_(std::move(initialValue)) {
			slot_.Store(committed_);
			UseEqualComparator(compare);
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
			: committed_(T(std::forward<U>(value))) {
			slot_.Store(committed_);
			UseEqualComparator(compare);
		}

		template <typename U>
			requires (!std::same_as<std::remove_cvref_t<U>, Property>) && std::constructible_from<T, U>
		Property(U&& value, WriteInterceptor interceptor, Compare compare)   // NOLINT(google-explicit-constructor)
			: committed_(T(std::forward<U>(value))) {
			slot_.Store(committed_);
			UseEqualComparator(compare);
			SetWriteInterceptor(std::move(interceptor));
		}

		Property(const Property&) = delete;
		Property& operator=(const Property&) = delete;

		// move 只允许 detached（attach 后地址必须固定：派发视图把 this 当 context）。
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
			// 交出 owner 的那一份引用。若此刻还有派发在飞（回调里析构 owner 的情形），
			// 它手里那一份会让 registry 活到派发结束 —— 于是 ReleaseChangedRegistry
			// 清掉 retired 表也不会把正在被遍历的表拆掉。
			registry->Release();
		}

		// ---- 宿主注入（attach）----
		void AttachHost(PropertyHost* host) {
			host_ = host;
			attached_.store(true, std::memory_order_release);
			// 组件内部属性：把已存在的值同步进值槽（构造期写的是 committed_）。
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

		// 任意线程：读一次不可变快照（无重试、无撕裂、不返回默认值）。
		operator T() const {
			return PeekCopy();
		}

		// 任意线程：读一次不可变快照。
		//
		// R62 这里写的是"seqlock 拷贝（≤3 次重试；失败回落上次提交的快照）"，
		// 但实现是 `copy = T{}` —— 于是高频写下 43 字符的 wstring 有 78%~99.95%
		// 的读拿到空串。R63 换成快照发布后，Load 只在"还没有任何快照"时失败，
		// 而那只会发生在默认构造 + 从未写过的对象上，此时 T{} 恰好就是它的值。
		T PeekCopy() const {
			// 宿主线程：直接读 committed_（零拷贝，无原子操作）。
			if (host_ != nullptr && host_->IsHostThread()) {
				return committed_;
			}
			// 其它线程：只读值槽，绝不碰 committed_（它可能正被宿主写）。
			return slot_.Copy();
		}

		// 任意线程：取一份**只读租约**（零拷贝、零分配）。这是跨线程读的最省形态。
		//
		//   if (auto lease = p.PeekLease()) { use(*lease); }   // 出作用域自动归还
		//
		// 租约活着期间：这份值不会被改写、不会被回收（引用计数把节点钉住），
		// 析构时那一刻才可能回池 —— 仍是"计数归零即回收"，没有延迟窗口。
		// 注意不要在租约之外保存 `*lease` 的引用（那是节点的内存）。
		// 只有"默认构造、从未写过"的 Property 会拿到空租约（此时 PeekCopy 返回 T{}）。
		using ValueLease = typename Slot::Lease;

		ValueLease PeekLease() const {
			return slot_.Take();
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
			EnsureCold()->changedSync = std::move(callback);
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

		// 视图层遗留接口（值模式也保留：transition 会装写拦截器）。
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

		// 只有传了自定义比较函数才关掉"内联默认比较"快路径。
		void UseEqualComparator(Compare compare) {
			compare_ = compare;
			defaultCompare_ = false;
		}

		[[nodiscard]] std::uint64_t RejectedCount() const {
			const ChangedRegistry* registry = registry_.load(std::memory_order_acquire);
			return registry != nullptr ? registry->rejected.load(std::memory_order_relaxed) : 0;
		}

		// 订阅表现在是一张"追加即可发布"的表，断开只是给条目打墓碑（R68），
		// 所以**表长度不等于活订阅者数** —— 这里仍然逐条判 Active()，语义不变。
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

		// 这两个名字保留是为了接口不变：语义映射成"前 8 个 / 第 9 个起"。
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

		// ------------------------------------------------------------------
		//  冷字段 side table。
		//
		//  changedSync / interceptor / primaryCallback 这三样在绝大多数属性上
		//  一辈子都不赋值，却原来每个实例都常驻 120 B。改成按需 new 之后，
		//  sizeof(Property<int>) 从 208 B 降到 64 B（10 万个属性省 14 MB）。
		//  热路径上只多一次 "cold_ 是不是空" 的判断，且这个指针和被访问的字段
		//  在同一条 cache line 上。
		// ------------------------------------------------------------------
		struct Cold {
			ChangedCallback changedSync;          // ChangedInvolve（同步，写线程）
			WriteInterceptor interceptor;         // 隐式过渡用
			PropertyCallback primaryCallback{};   // onDirty 快路径（内联存储，无堆分配）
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

		// Cold 的空闲链（每线程、每实例化一条）。
		//
		// 为什么值得池化：带 onDirty 的构造要分配一块 Cold，实测 15 → 50 ns，
		// 也就是说 35 ns 全是 malloc。属性通常成批创建（一个面板几十个），
		// 这块内存的寿命又长，把它们回收进线程本地链表能把这一项退回十几 ns。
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
				if (pool.free.size() < 64) {   // 上限：别让池子变成泄漏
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
			slot_.Store(committed_);   // moved-from：值槽也清空，跨线程读不会读到原值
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

		// 默认比较器直接内联 operator==；只有用户显式传了 Compare 才走函数指针。
		// 同值写是 UI 每帧最热的路径（几百个属性 × 60 fps），这一次间接调用的
		// 差别是 3.5 ns 和 1.2 ns。
		[[nodiscard]] bool Equal(const T& lhs, const T& rhs) const {
			if (defaultCompare_) [[likely]] {
				return DefaultEqual<T>{}(lhs, rhs);
			}
			return compare_(lhs, rhs);
		}

		template <typename Value>
		void Assign(Value&& value) {
			// 注意：未 attach（没有宿主）时**不是**"只写本地"——无宿主工具/测试里
			// 写值必须照常标脏 + 立即派发（与改造前一致）。attached_ 只用来守 move。
			Cold* cold = cold_.get();
			if (cold != nullptr && cold->interceptor && cold->interceptor(value)) {
				return;
			}

			// 值类型就是 T 时不要先造临时：原来那条 `T typed(std::forward<Value>(value))`
			// 在 `p = v`（lvalue）上等于白拷一份 43 字符的 wstring（30 ns），
			// 而紧接着 slot_.Store 还要再拷一份。现在 lvalue 直接对 v 比较 + 拷贝，
			// rvalue 则拷进快照后把它移进 committed_ —— 只需一次分配。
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
			// 跨线程写不改 committed_（宿主帧首才提交），但 dirty 回调仍在写线程触发，
			// 语义与改造前一致（组件用它在写线程标脏）。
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
			// 注册时就知道"这条订阅绑没绑生命周期"，派发就不必每次都去
			// token->lifetime.get() 再判一次空（8 个订阅者就是 8 次多余加载）。
			bool hasLifetime = false;
		};

		// 订阅表：**追加即可发布**的定容数组。
		//
		// 为什么要换掉"8 个内联槽 + 一条只加不删的溢出链"：
		//   claimed[index] 一旦置 true 就再没有复位路径，断开的订阅者仍留在表里，
		//   派发每次都要遍历它们、判它们的 Active()。实测反复注册/断开 512 次后，
		//   一次普通赋值从 29.9 ns 涨到 1132.7 ns（38 倍），且不重启不恢复。
		// 换成快照后：断开的那一刻条目就没了，派发长度恒等于活订阅者数。
		//
		// R64 为什么不是"每次注册整表重建"：
		//   重建的代价是 O(n) 次 shared_ptr 自增 + O(n) 次 std::function 拷贝 + 两次
		//   分配，而连续注册 n 个订阅者就是 O(n²)。实测注册 16 个要 8.8 µs。
		// R65 把"两次分配"压成一次：
		//   原来是 make_shared<ChangedTable> + vector::resize(capacity)：两次 malloc
		//   （各约 24 ns），而且 resize 会把 capacity 个 80 字节的 ChangedEntry
		//   全部默认构造一遍（8 个就是 640 字节 memset）—— 这些槽绝大多数永远用不到。
		//   现在表头和数组一次 ::operator new，槽位**用到才构造**：追加只做
		//     1) placement-new 到 entries()[count]（没有任何活读者会读这个下标）；
		//     2) count.store(count+1, release)。
		//   读者先取表指针、再取 count，只会读到"完整写过的那一段"。
		struct alignas(ChangedEntry) ChangedTable {
			std::atomic<std::size_t> count{ 0 };
			std::size_t capacity = 0;
			bool owned = false;   // 空表单例是静态对象，不能被 delete
			// 表链（R67）：**每一张发布过的表**都在这里 —— 表一发布就入链，永不摘下，
			// 等 registry 归零时一起销毁。所以"换表"不需要额外记录旧表：旧表是上一次
			// 入链的那一个。用表自带的指针而不是 std::vector<ChangedTable*>：注册路径上
			// 原来还有一次"vector 扩容"的堆分配，现在彻底没有第三条分配了。
			ChangedTable* nextRetired = nullptr;

			[[nodiscard]] std::size_t Size() const {
				return count.load(std::memory_order_acquire);
			}

			// 数组紧跟在表头之后：alignas(ChangedEntry) 保证 this+1 是对齐的。
			[[nodiscard]] ChangedEntry* Entries() {
				return reinterpret_cast<ChangedEntry*>(this + 1);
			}

			[[nodiscard]] const ChangedEntry* Entries() const {
				return reinterpret_cast<const ChangedEntry*>(this + 1);
			}
		};

		static ChangedTable* CreateChangedTable(std::size_t capacity) {
			const std::size_t bytes = sizeof(ChangedTable) + capacity * sizeof(ChangedEntry);
			// 走块池：≤256 B 的表（1~2 个订阅者）从线程缓存里直接拿，不必过上游。
			// 更大的表 ClassOf 会返回 kClassCount，Allocate 就退回 ::operator new。
			void* raw = blockcache::Allocate(bytes);
			ChangedTable* table = ::new (raw) ChangedTable{};
			table->capacity = capacity;
			table->owned = true;
			return table;   // 槽位一个都没构造，等 Append 时再 placement-new
		}

		static void DestroyChangedTable(ChangedTable* table) noexcept {
			if (table == nullptr || !table->owned) {
				return;   // 空表单例：静态存储，不归我们管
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

		// 追加一条：槽位在此之前从未构造过，所以用 placement-new 而不是赋值。
		static ChangedEntry& AppendChangedEntry(ChangedTable* table, std::size_t index, ChangedEntry&& entry) {
			return *::new (static_cast<void*>(table->Entries() + index)) ChangedEntry(std::move(entry));
		}

		// 复制一条到新表（压缩用）：同样是构造而不是赋值。
		static ChangedEntry& CopyChangedEntry(ChangedTable* table, std::size_t index, const ChangedEntry& entry) {
			return *::new (static_cast<void*>(table->Entries() + index)) ChangedEntry(entry);
		}

		// 空表只有一个实例：断开最后一个订阅者时直接指回它，不再分配。
		static ChangedTable& EmptyChangedTable() {
			static ChangedTable empty;
			return empty;
		}

		struct ChangedRegistry {
			// 引用计数（侵入式）。原来 Property 用 atomic<shared_ptr<ChangedRegistry>>
			// 持有它：MSVC/libstdc++ 的 atomic<shared_ptr> 内部分配器锁，load 一次
			// 就要过锁 + 加一次引用计数，实测约 15 ns —— 而"一帧一变"的属性每次写
			// 都要在派发里 load 一次。换成裸指针 + 一个 atomic<int> 之后，
			// 派发侧只剩一次 acquire load + 一次 fetch_add（约 3 ns），
			// 语义不变：注册/取消都只碰一把锁，派发仍然不持锁。
			std::atomic<int> refs{ 1 };

			// 只有注册 / 断开走这把锁；派发完全不持锁（读的是不可变快照）。
			std::mutex mutex;
			// 裸指针 + retired 链：派发侧只做一次 acquire load（约 1 ns），
			// 不碰 shared_ptr 的引用计数。旧表不立刻释放，等 registry 一起回收 ——
			// 它只增长在"注册/断开次数"这个维度上，与派发成本无关。
			std::atomic<ChangedTable*> table{ nullptr };
			// 裸指针：表由 CreateChangedTable 一次分配，销毁时机确定在 registry
			// 的最后一个引用归零时，不需要 shared_ptr 的引用计数。
			// 退场链的表头（表自己带 nextRetired，不额外分配）。
			ChangedTable* retiredHead = nullptr;
			std::atomic<std::uint64_t> rejected{ 0 };

			// 订阅表记账（R68，全部在 mutex 保护下）：
			//   liveCount  = 活条目数（用来判"最后一个订阅者走了没有"）
			//   staleCount = 表里已知失效、但还没搬走的墓碑数（用来判该不该压缩）
			std::size_t liveCount = 0;
			std::size_t staleCount = 0;

			std::atomic<Property*> owner{ nullptr };   // ~Property 会先置空
			PropertyChangeQueue* queue = nullptr;
			std::uint64_t dispatchId = 0;
			std::shared_ptr<LifetimeState> alive;
			std::shared_ptr<std::atomic<bool>> queued;
			std::atomic<bool>* advertised = nullptr;   // 指向 Property::hasSubscribers_

			[[nodiscard]] bool Acquire() noexcept {
				return refs.fetch_add(1, std::memory_order_acq_rel) > 0;
			}

			// 最后一份引用负责销毁：此时已不可能有派发在遍历退场链上的表。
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

			// 表入链：只是把一个指针塞到链头，不分配、不扩容。
			// 调用点都持有 mutex（CompactLocked / AddChangedSubscriber 的临界区）。
			//
			// 名字沿用 Retire，但它入链的是**刚发布的新表**：发布过的表一律活到
			// registry 归零，这样"谁在读一张旧表"永远不会成为需要回答的问题。
			void Retire(ChangedTable* table) noexcept {
				table->nextRetired = retiredHead;
				retiredHead = table;
			}

			// 把表里的活条目搬进一张正好大小的新表（压缩）。
			//
			// 压缩是 O(n) 的（新表一次分配 + 每个活条目一次 shared_ptr 自增 +
			// 一次 function 拷贝），所以**不能**在每次断开时都做 —— 那是 R63~R67
			// 的做法：从 64 个订阅者里摘掉 1 个，要重建一张 63 槽的表并复制 63 条。
			// 现在只在墓碑攒够了才做（见 RemoveSubscriber）。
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
					// 一个活的都没有：直接指回空表单例，连表都不用分配。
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

				// 压缩只能在新数组里做：旧表还有读者正在遍历，绝不能原地挪条目。
				ChangedTable* next = CreateChangedTable(kept);
				std::size_t out = 0;
				for (std::size_t index = 0; index < size; ++index) {
					const ChangedEntry& entry = current->Entries()[index];
					if (entry.token && entry.token->Active()) {
						CopyChangedEntry(next, out, entry);
						++out;
					}
					else if (entry.token) {
						// 墓碑：token 还活着（Connection 可能还攥在用户手里），
						// 但它已经不在任何一张表里了 —— 下次 Disconnect 不该再减计数。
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
				// 只摘一次：重复 Disconnect、或者这条早就被压缩搬走 / 被换空表丢掉，
				// 都不该再动计数器。
				if (!who->inTable) {
					return;   // 已经摘过、或者这条从来就没进过表
				}
				who->inTable = false;
				if (liveCount > 0) {
					--liveCount;
				}
				++staleCount;

				if (liveCount == 0) {
					// 最后一个活订阅者走了：无论表里还剩多少墓碑，都指回空表。
					// （派发热路径从此只看到 size==0 就返回。）
					CompactLocked();
					return;
				}

				// 墓碑还不够多就留着：摘一条 = 两次记账，不再分配、不再复制整表。
				// 阈值取"至少 4 条且占比过半" —— 派发最多多走一倍的空条目，
				// 而断开的成本从 O(n) 摊薄成 O(1)。
				const ChangedTable* current = table.load(std::memory_order_acquire);
				const std::size_t size = current != nullptr ? current->Size() : 0;
				if (staleCount >= 4 && staleCount * 2 >= size) {
					CompactLocked();
				}
			}
		};

		// 建 registry 用的进程级锁：这件事每个属性只做一次，但必须原子。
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

			// registry 本身也走块池：它是"每个属性一次"的分配，但注册发生在热路径上
			// 的批量动作里（一个面板几十个控件），能省一次上游分配就省一次。
			void* raw = blockcache::Allocate(sizeof(ChangedRegistry));
			auto* fresh = ::new (raw) ChangedRegistry{};
			fresh->table.store(&Property::EmptyChangedTable(), std::memory_order_relaxed);
			fresh->dispatchId = NextPropertyDispatchId().fetch_add(1, std::memory_order_relaxed);
			// 存活状态也走块池（一次 allocate_shared 把控制块和对象合成一块）。
			fresh->alive = std::allocate_shared<LifetimeState>(BlockAllocator<LifetimeState>{});
			// queued 标志就住在 LifetimeState 里：用别名构造（aliasing constructor）
			// 让这个 shared_ptr 与 alive 共用同一个控制块 —— 原来是第二次
			// make_shared（约 34 ns），现在零分配、零额外引用计数。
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
			// 令牌与订阅者同寿，但每次注册都要一次干净状态。
			// R67：令牌和控制块合成一次分配（allocate_shared 把对象内嵌在控制块里），
			// 而且这块内存走块池 —— 原来是「令牌一块 + 控制块一块」，两次命中池子。
			// 归还时机不变：引用计数归零那一刻 → 块池 → 线程缓存。
			auto token = std::allocate_shared<ConnectionToken>(BlockAllocator<ConnectionToken>{});
			token->lifetime = std::move(lifetime);
			const bool hasLifetime = token->lifetime != nullptr;

			ChangedRegistry* const registry = EnsureChangedRegistry();

			{
				std::lock_guard<std::mutex> guard(registry->mutex);
				ChangedTable* current = registry->table.load(std::memory_order_acquire);
				const std::size_t size = current != nullptr ? current->Size() : 0;

				// 第 9 个起才计入"溢出分配"，保持 ChangedSlotHeapAllocations 的语义：
				// 前 8 个订阅者不产生"订阅槽"堆节点。
				// 判据用**活条目数**而不是表长度 —— R68 之后表里可能躺着墓碑，
				// 拿 size 判会让"断开 8 个又注册 1 个"被误记成溢出。
				if (registry->liveCount >= kInlineChangedSlots) {
					NoteChangedSlotHeapAllocation();
				}

				// 快路径：表还有空位 → 追加。写 Entries()[size] 时没有任何读者会读
				// 这个下标（他们都只读到旧 count 为止），所以不需要重建整表。
				// 槽位从未构造过（见 CreateChangedTable），所以这里用 placement-new。
				if (current != nullptr && current->capacity > size) {
					AppendChangedEntry(current, size, ChangedEntry{ token, std::move(callback), hasLifetime });
					current->count.store(size + 1, std::memory_order_release);
					// 记账放在 count 发布之后也没问题：这两个字段只在 mutex 下被读写，
					// 派发路径根本不看它们。
					++registry->liveCount;
					token->inTable = true;
				}
				else {
					// 首表给 2 个槽 —— 理由不是"够用"，而是**块池分档**：
				//   sizeof(ChangedTable) 32 + 2 × sizeof(ChangedEntry) 88 = 208 ≤ 256，
				//   正好落在块池最后一档，首次注册不用过上游堆。
				//   给 4 个槽是 384 B（越过 256 档 → malloc，每次多约 40 ns）；
				//   给 8 个是 736 B，还越过了 Windows 堆的 512 B 快档，单次分配要多
				//   ~200 ns（实测：首表 8 槽让"注册 1 个"从 176 涨到 489）。
				//   而"一个属性一个观察者"是最常见的形态，就按它优化；第 3 个订阅者
				//   才付一次"复制 2 条"的整表复制（每条 = shared_ptr 自增 + function 拷贝）。
				// 扩容按**活条目数**算，不按原表长度算：原表里可能有墓碑（R68 的
				// "攒够再压缩"），拿 size*2 会让表一路虚胖。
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
				// 和 RemoveSubscriber 的"置 false"在同一把锁下，避免
				// 「先注册置 true、后断开置 false」的顺序错乱导致新订阅者收不到回调。
				hasSubscribers_.store(true, std::memory_order_release);
			}

			// 断开钩子：Disconnect / ~Connection 的那一刻就把自己从表里摘掉。
			token->onDisconnect = &Property::ReleaseChangedSlot;
			token->onDisconnectContext = registry;
			token->hookArmed.store(true, std::memory_order_release);

			return Connection(Subscription(std::move(token)));
		}

		void PublishChangedSlow() {
			// 走裸指针：registry 一旦建立就活到 ~Property，这里不需要 shared_ptr 的
			// 引用计数（每次约 10 ns，而"一帧一变"的属性每次写都要走这条路）。
			ChangedRegistry* registry = registry_.load(std::memory_order_acquire);
			if (registry == nullptr) {
				return;
			}

			// 立即派发路径不造 PropertyDispatchItem：那玩意里有个 shared_ptr<LifetimeState>，
			// 构造一次就是一次原子自增 + 一次原子自减（约 10 ns），而它只对"进队列、
			// 稍后 Drain"有意义（队列里的条目必须能独立地证明 owner 还活着）。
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
			// 进来时 owner 一定还活着（调用方已经验过 alive / 或者就在本线程写值），
			// 所以 changed_ 这个裸指针此刻有效；拿一份引用计数把 registry 钉住，
			// 于是回调里析构 owner 也不会把正在遍历的表拆掉。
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
			// 派发参数**借**当前快照，不再拷一份 T。
			//
			// 原来这里是 `const T value = committed_;`，理由是"回调里析构 owner
			// 不会 UAF"。代价呢：43 字符 wstring 上一次派发 = 一次堆分配 + 一次
			// 172 字节拷贝，实测 27.6 ns —— 而写路径**刚刚**才把同一份值发布成快照。
			// 探针 P9 的账：0 订阅者 49.3 ns，1 订阅者 91.1 ns，多出来的 41.8 ns 里
			// 有 27.6 ns 是这次白拷贝。
			//
			// 借快照为什么同样安全：节点由引用计数钉住，租约期间既不会被写者换掉、
			// 也不会回池；它**不属于** Property，所以回调里析构 owner 也不影响它。
			// 而"已发布的那一份"本来就是外部可读的最新值（PeekCopy/PeekLease 读到的
			// 就是它），拿它当派发参数比拿 committed_ 更贴近读侧语义。
			//
			// 唯一需要兜底的是"从来没发布过快照"（只可能出现在构造后、第一份快照
			// 之前）—— 那时 Lease 为空，退回拷 committed_。
			const std::size_t size = table->Size();
			// 小类型（≤8 B 且可平凡复制）不值得走租约：一句 `const T value = committed_`
			// 就是一次 8 字节 load，而租约在原子槽上还要多一次 load + 一层对象。
			// 大类型才借快照 —— 那里一次拷贝是 27.6 ns，租约只要 13 ns。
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
					// 直接引用表里的 token / callback：不可变快照保证它们在本次派发
					// 期间不会被改，也就不需要每个订阅者再各拷一份 shared_ptr + function。
					InvokeIfActive(*entry.token, [&] { entry.callback(*lease); });
				}
			}
		}

		void ReleaseChangedRegistry(ChangedRegistry& registry) {
			registry.owner.store(nullptr, std::memory_order_release);   // 先切断派发回的指针
			std::lock_guard<std::mutex> guard(registry.mutex);
			const ChangedTable* table = registry.table.load(std::memory_order_acquire);
			if (table != nullptr) {
				// 拆钩子：token 可能比 Property 活得久（用户手里还攥着 Connection），
				// 之后它再 Disconnect 也不能回头找这块已经没了的内存。
				const std::size_t size = table->Size();
				for (std::size_t index = 0; index < size; ++index) {
					if (table->Entries()[index].token) {
						table->Entries()[index].token->DetachHook();
					}
				}
			}
			registry.table.store(nullptr, std::memory_order_release);
			// retired 不在这里清：此刻可能还有派发在遍历它（回调里析构 owner 的情形）。
			// 交给 ChangedRegistry::Release() —— 那是"最后一个引用"的确定性时刻。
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
		bool defaultCompare_ = true;   // true = 用内联的 DefaultEqual，不查 compare_
		// 热路径只看这一个 bool（和 defaultCompare_ 同一条 cache line），
		// 不去碰 changed_ 那个 shared_ptr（它的 load 要过锁 + 引用计数，约 10 ns）。
		std::atomic<bool> hasSubscribers_{ false };
		std::atomic<ChangedRegistry*> registry_{ nullptr };
		// 和 registry_ 指向同一个对象，但语义不同：registry_ 是"热路径缓存"，
		// changed_ 是"所有者指针"（~Property 用 exchange 原子地取走它）。
		// 两者都是裸指针，对象生命周期由 ChangedRegistry::refs 决定。
		std::atomic<ChangedRegistry*> changed_{ nullptr };
		ColdPtr cold_{};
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
