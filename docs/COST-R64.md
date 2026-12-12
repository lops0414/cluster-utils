# R64：把 R63 付出去的「代价」逐项收回来

R63 为了修正确性（跨线程读不再返回空串、订阅表不再只增不减）付了 9 项性能代价，
清单在 `docs/FIXES.html` 第 02 节那张「变慢的（都是拿体积/一次分配换的）」表里。
这份文档说的是 R64 怎么把它们一项项拿回来，以及哪些**故意没拿**、为什么。

所有数字都是本机（MSVC 19.52 / CMake 4.5 / C++23 模块 / Release / 同一台机器）测的，
原始输出在 `results/msvc/`：

- 优化前：`r63-baseline-bench_cost.txt`
- 优化后：`r64-cost.txt`

容器里那套 g++ 13 的数字与这里**不可直接比**（分配器、`shared_ptr` 实现、
`atomic<shared_ptr>` 的实现都不一样），所以本文只用"本机同一条测量路径"的前后对比。

## 一句话结论

| | R63 基线 | R64 | 变化 |
| --- | --- | --- | --- |
| `sizeof(Property<int>)` | 80 B | **56 B** | −30% |
| `sizeof(Property<std::wstring>)` | 112 B | **96 B** | −14% |
| `wstring` 同值写（UI 每帧主路径） | 41.5 ns | **4.2 ns** | **−90%** |
| `wstring` 异值写（43 字符） | 120.1 ns | **103.7 ns** | −14% |
| `int` 异值写，1 订阅者 | 38.2 ns | **14.5 ns** | **−62%** |
| `int` 异值写，8 订阅者 | 64.6 ns | **46.4 ns** | −28% |
| `PeekCopy()` wstring（跨线程） | 47.8 ns | **43.7 ns** | −9% |
| 注册 8 个订阅者 | 3555 ns | **2464 ns** | −31% |
| 注册 16 个订阅者 | 7875 ns | **6068 ns** | −23% |
| churn=0 派发一次 | 38.9 ns | **14.4 ns** | **−63%** |
| churn=512 派发一次 | 38.6 ns | **14.6 ns** | **−62%** |
| `Property<int>(0, onDirty)` 构造 | 50.0 ns | **17.5 ns** | **−65%** |
| `Property<int>(0)` 构造 | 15.5 ns | **6.8 ns** | −56% |
| `Get()`（无 host） | 0.405 ns | **0.337 ns** | −17% |
| 队列 `Post` 一条 + `Drain` | 79.7 ns | **74.0 ns** | −7% |
| `sizeof(PropertyChangeQueue)` | 128 KB | 128 KB | 未动（见"故意没拿的"） |

`check` 的 9 项回归在每一步之后都跑，全绿。

## 改了什么

### 1. registry 不再用 `atomic<shared_ptr>`（派发 −24 ns，对象 −24 B）

R63 的 `Property` 用 `std::atomic<std::shared_ptr<ChangedRegistry>>` 持有订阅表。
`atomic<shared_ptr>` 的 `load()` 在 MSVC 和 libstdc++ 里**都不是免锁的**：
它要在一个锁表里挑一格、加锁、加引用计数、解锁。而"一帧一变"的属性每次写都要在派发里
`load()` 一次 —— 一次写白付一次锁。

改成裸指针 + 侵入式引用计数：

```cpp
struct ChangedRegistry {
    std::atomic<int> refs{1};     // Property 持 1 份，派发临时持 1 份
    ...
    bool Acquire() { return refs.fetch_add(1, acq_rel) > 0; }
    void Release() { if (refs.fetch_sub(1, acq_rel) == 1) { retired.clear(); delete this; } }
};
```

派发侧只剩"一次 acquire load + 一次 fetch_add"（约 3 ns）。安全性靠两道闸：

- 派发入口先用 `LifetimeState::Active()` 判活，活才进；进入后 `LifetimeCallbackScope`
  会把 `inFlight` 加一，`~Property` 的 `Invalidate()` 必须等它归零；
- 回调里析构 owner 那种情形 `Invalidate()` 不自等，但派发手里那份引用让 registry
  活到本帧派发结束 —— 顺带修掉了 R63 里 `retired.clear()` 可能在派发遍历中
  把表拆掉的隐患（原来只靠 `shared_ptr` 保 registry、保不住 `retired` 里的表）。

顺手把 `retired.clear()` 从 `~Property` 挪到"最后一个引用"的时刻，语义更硬。

因为这颗指针从 24 B（`atomic<shared_ptr>` 在 MSVC 上是 16 B 数据 + 8 B 锁表指针）
降到 8 B，`sizeof(Property<int>)` 从 80 落到 56。

### 2. 立即派发不再造 `PropertyDispatchItem`（每次写 −10 ns）

`PropertyDispatchItem` 里挂着一个 `shared_ptr<LifetimeState> alive`，它的意义是
"进队列、稍后 Drain 时还能独立证明 owner 活着"。没有队列时这条路径根本不需要它，
但 R63 仍然每次都构造一份 —— 一次原子自增、一次原子自减。

现在无队列（或 `FUSION_PROPERTY_IMMEDIATE=1`）直接调 `DispatchChanged()`，
只有真要 `Post` 进队列时才构造 view。

### 3. `Cold` 池化（带 onDirty 的构造 50 → 17.5 ns）

`Cold`（`changedSync` / `interceptor` / `primaryCallback`）是按需分配的 side table。
它把对象从 208 B 压到 64 B，但代价是"每个带 onDirty 的属性一次 malloc"——
实测这一项 35 ns 里有 34 ns 是分配。

改成线程本地空闲链 + 自定义回收器：`~Property` 时把 `Cold` 里所有 `std::function`
清空、`extraCallbacks` 释放，然后推回本线程的池子（上限 64 个，超了才真释放）。
属性通常成批创建（一个面板几十个），所以命中率很高。

### 4. 订阅表改"追加即发布"（注册 8 个 3555 → 2464 ns，去掉 O(n²) 的分配）

R63 每次注册都新建一张表：`make_shared<ChangedTable>` + `vector.reserve` + 把已有
条目逐条拷贝过去（每个条目一次 `shared_ptr` 自增 + 一次 `std::function` 拷贝）。
连续注册 n 个就是 O(n²) 次拷贝和 2n 次分配。

现在表自带容量，追加只做两步：

```cpp
current->storage[size] = ChangedEntry{ token, std::move(callback) };  // 写没人读的下标
current->count.store(size + 1, std::memory_order_release);            // 再发布长度
```

读者先取表指针、再取 `count`，只会读到"完整写过的那一段"，不需要锁。
只有容量不够、或者要摘掉某一条时才新建表（旧表进 `retired` 保活，
所以正在遍历的派发不会踩空）。

### 5. `PeekCopy()` 直接构造成返回值

原来是 `T copy{}; slot_.Load(copy); return copy;` —— 先默认构造、再赋值、
再拷给返回值（NRVO 不保证）。现在 `return slot_.Copy();`，一次拷贝到位。

### 6. 写路径去掉 lvalue 的中间临时（同值写 41 → 4.2 ns）

原来第一行是 `T typed(std::forward<Value>(value));` —— `p = v`（lvalue）时
**白拷一份 43 字符的 wstring（30 ns）**，而紧接着 `slot_.Store()` 还要再拷一份，
对比也还是拿这份临时去比。

现在按"值类型是不是就是 `T`"分两条路：

- lvalue：直接拿 `v` 比较 → 只把要发布的那一份拷进快照 → 再拷进 `committed_`；
- rvalue：先拷进快照，然后**移**进 `committed_`（一次分配）。

同值写是 UI 每帧最热的路径（几百个属性 × 60 fps 全在走它），
省掉的那次拷贝直接把它从 41 ns 打到 4.2 ns —— 剩下的 4 ns 就是真的在比 43 个字符。

## 故意没拿的，以及为什么

### 大类型异值写仍然每次一次分配（104 ns）

RCU 快照的固有代价：要让读者"永不失败、永不撕裂"，写者就必须交出一份**不可变**的值。
省掉这次分配只有两条路，两条都不能走：

- **池化快照节点**（自己管引用计数）：读者 `load` 到指针、`fetch_add` 之间有个经典窗口 ——
  节点可能已经被回收并复用，读者会读到别人刚写进去的值，甚至读到构造到一半的对象。
  `atomic<shared_ptr>` 用锁正是为了关掉这个窗口。
- **读侧返回引用而不是拷贝**：`Get()` 返回 `committed_` 的引用之所以安全，是因为
  `committed_` 只在宿主帧首变；换成返回快照的话，一次跨线程写就会让调用方手里的
  引用悬垂。语义会退步，不能换。

### 跨线程 `PeekCopy` 的 43.7 ns 里，27 ns 是"真的拷贝一份 wstring"

同一台机器上"裸拷贝一份 43 字符 wstring"（一次堆分配 + 172 字节拷贝）就是 27 ns
（`r64-cost.txt` 里那行对照）。也就是说快照机制本身只占 16 ns：一次
`atomic<shared_ptr>` 的取用 + 归还。要再压只能动这颗原子指针，而它换来的是
"跨线程读永不返回空串、永不撕裂"——这份钱不值得省。

写压力下的并发读吞吐本机波动很大（同一份二进制，单读者 4.3 ~ 8.1 M 读/秒），
和 R63 相比没有可复现的差异：纯读成本两边都是 ~48 ns。

### 注册/断开仍然各要一次小分配

`ConnectionToken` 和（容量够时不需要、但容量不够时的）表各要一次分配。
剩下的 350 ns/次里主要是分配 + 互斥锁，不是遍历。要做就得引入定尺寸内存池，
把 `make_shared` 也池化 —— 收益 ~100 ns/次、风险是生命周期，暂时不划算。

### `PropertyChangeQueue` 仍然是 128 KB

48 KB → 128 KB 是"把消息体内联进 2048 个槽位"换来的零分配 `Post`。
这个对象每个宿主一个，128 KB 完全可忽略；反过来要缩它就得把 `alive` / `queued`
两个 `shared_ptr` 换成裸指针，而队列条目在 `~Property` 之后还可能被 `Drain` 碰到 ——
直接是 UAF。不换。

## 一个顺手发现的坑

`Property<int>` 从 80 B/对齐 16 变成 56 B/对齐 8 之后，`bench_core` 里那句

```cpp
alignas(Property<int>) static unsigned char buf[sizeof(Property<int>) * 8];
```

就既不够大、也不够对齐了：`::new (buf) Property<std::vector<int>>` 会写到界外，
MSVC 下表现为 `bench_core` 一进"组 1：构造"就段错误。缓冲区现在按最大的那个
`Property` 的尺寸和 64 字节对齐来声明。这类"压测脚手架按旧尺寸写的"假设，
在对象体积优化之后必须重算一遍。

## 复验

```bash
python tools/build.py
build/bin/check        # 9 项回归，必须全绿
build/bin/bench_cost   # 对照 results/msvc/{r63-baseline-bench_cost,r64-cost}.txt
```
