# R68 —— 断开摊薄到 O(1)、派发不再拷 `T`

> 这一轮收的是 R67 结尾剩下的两条时间代价：
> ① 断开一个订阅者要新建整表 + 复制全部活条目（从 64 个里摘 1 个 = 复制 63 条）；
> ② 派发时 `const T value = committed_;` 白拷一份值（43 字符 `wstring` 上是 27.6 ns）。
> 约束不变：**不引入 hazard pointer / EBR 一类延迟回收**，回收时机仍由引用计数归零决定。

## 1. 断开：从"立刻重建整表"到"打墓碑 + 攒够再压缩"

R63~R67 的断开路径是这样的（`RemoveSubscriber`）：

```text
锁内遍历整表 → 数出活条目 kept → CreateChangedTable(kept) → 逐条 CopyChangedEntry
→ 发布新表，旧表进退场链
```

语义很干净（表长度恒等于活订阅者数），代价是**每次断开都 O(n)**：一次表分配、
n−1 次 `shared_ptr` 自增、n−1 次 `std::function` 拷贝。一个 64 个观察者的面板上
反复增删一个控件，就是反复重建 64 条。

R68 改成两步：

**第一步（每次断开，O(1)）**：把 `who->inTable` 翻成 false，`liveCount -= 1`，
`staleCount += 1`，然后就返回。表**不动** —— 那条 dead 条目的 `token->active`
在 `ConnectionToken::Disconnect()` 里已经置 false，派发本来就会跳过它。

**第二步（墓碑攒够，摊销 O(1)）**：只有满足

```cpp
if (staleCount >= 4 && staleCount * 2 >= size) CompactLocked();
```

才真正重建表。`CompactLocked` 仍然只复制活条目，并且顺手把被丢掉的条目的
`inTable` 置 false —— 它们以后再被 `Disconnect` 也不会重复减计数。

于是"从 n 个里摘 1 个"的成本从 `O(n)` 变成 `O(1)`，而每 n/2 次断开才付一次 `O(n)` 的压缩。

### 为什么墓碑是安全的

* **表仍然不可变**：墓碑不是"原地改条目"，而是"条目自己说自己失效了"——
  `ConnectionToken::active` 本来就是 `Disconnect()` 要写的原子量，R68 没有新增写入路径。
  读者遍历到它，`InvokeIfActive` 判一次 `Active()` 就跳过，和不压缩时的行为完全一致。
* **计数器全部住在一把锁下**：`liveCount` / `staleCount` / `inTable` 只在
  `ChangedRegistry::mutex` 临界区里读写（注册、断开、压缩三条路径都在锁内）。
  所以 `inTable` 是普通 `bool`，不是 `atomic<bool>`：每次 `Disconnect` 少一条带
  lock 前缀的指令，正好抵掉新增记账的大半成本（见第 3 节的数字）。
* **重复断开只减一次**：`if (!who->inTable) return;` 是唯一入口。
  压缩搬走的条目、被换空表丢掉的条目，`inTable` 都已经先行置 false。

### `liveCount` 与 `hasSubscribers_`

`liveCount` 归零时直接 `CompactLocked()`：`kept == 0` 分支把表指回
`EmptyChangedTable()` 静态单例（零分配），并把 `advertised`（即
`Property::hasSubscribers_`）置 false —— 派发热路径从此只看到 `size == 0` 就返回。

`liveCount` 有一个已知的"会偏大"的情形：`LifetimeToken` 自然消亡（owner 析构）时，
条目是"逻辑失效"而不是走 `Disconnect()`，计数器不知道。这时 `liveCount > 0` 但实际
全是墓碑 —— 派发只是多走几条空条目，不会漏派发、也不会崩；下一次 `Disconnect()`
或注册触发压缩时，`CompactLocked` 会按 `Active()` 重算精确值，自然收敛。
判据里用 `size`（表长度）而不是 `liveCount` 正是为了这一点：不依赖记账的精确性。

## 2. 派发：借快照，不拷 `T`

`DispatchChanged` 原来是：

```cpp
const T value = committed_;      // 为了"回调里析构 owner 不会 UAF"
for (...) { entry.callback(value); }
```

对 `int` 无所谓，对 43 字符的 `wstring` 就是**一次堆分配 + 一次 172 字节拷贝**。
探针 `P9` 把这笔账拆开了（0 订阅者 vs 1 订阅者）：

| | 0 订阅者 | 1 订阅者 | 差值 = 派发一次 |
| --- | --- | --- | --- |
| R67 | 45.7 ns | 91.8 ns | **46.1 ns** |
| R68 | 46.5 ns | 73.6 ns | **27.1 ns** |

46.1 ns 里 27.6 ns 是那次拷贝（探针直接量了"拷一份 43 字符 wstring"），剩下 18.5 ns
是 `Acquire`/`Release` + 表读 + 回调。而写路径**刚刚**才把同一份值发布成快照，
这次拷贝完全是重复劳动。

R68 改成借当前快照：

```cpp
const typename Slot::Lease lease = slot_.Take();   // 零拷贝，两条原子操作
for (...) { entry.callback(*lease); }
```

### 为什么借快照和拷一份一样安全

* 节点由引用计数钉住：租约期内既不会被写者换下，也不会回池；
* 它**不属于** `Property`，所以回调里析构 owner 也不影响它（这正是原来那次拷贝
  想解决的问题，只是用错了工具）；
* 语义上更准：`PeekCopy` / `PeekLease` 读到的就是"已发布的那一份"，拿它当派发参数
  比 `committed_` 更贴近读侧 —— 宿主提交之后两者相同，提交之前快照是更新的那个。

`lease` 为空只可能出现在"构造后、第一份快照之前"，那时退回拷 `committed_`。

**小类型不走这条路**：`kAtomicValueSlot<T>`（≤8 B 且可平凡复制）用
`if constexpr` 保留 `const T value = committed_` —— 一次 8 字节 load 比"租约对象 +
一次原子 load"便宜，实测 `int` 8 订阅者派发因此没有退化。

## 3. 数字（本机 MSVC 19.52，R67 与 R68 二进制**交错**各跑 5 次取最好）

| 指标 | R67 | R68 | 变化 |
| --- | --- | --- | --- |
| 注册 1 个订阅者 | 170.6 ns | 166.0 ns | −2.7% |
| 注册 2 个订阅者 | 254.8 ns | 244.7 ns | −3.9% |
| 注册 4 个订阅者 | 537.2 ns | **445.6 ns** | **−17.0%** |
| 注册 8 个订阅者 | 1336.3 ns | **925.7 ns** | **−30.7%** |
| 注册 16 个订阅者 | 3634.5 ns | **1797.7 ns** | **−50.5%** |
| 注册 1 + 断开 1（一组） | 163.7 ns | 154.1 ns | −5.9% |
| `OnChanged` 注册 + `Connection` 析构断开 | 175.3 ns | 175.6 ns | 持平 |
| wstring 异值写（0 订阅者） | 47.2 ns | 46.5 ns | 波动内 |
| wstring 异值写，1 订阅者 | 91.8 ns | **73.6 ns** | **−20%** |
| wstring 异值写，8 订阅者 | 114.5 ns | **88.7 ns** | **−22.5%** |
| int 异值写，8 订阅者 | 34.0 ns | 35.3 ns | 波动内 |
| churn=512 之后派发一次 | 14.2 ns | 14.7 ns | 波动内 |
| `Post 1 条 + Drain 1 条` | 82.7 ns | 77.9 ns | −5.9%（波动） |
| `Property<int>(0)` / `(0, onDirty)` | 6.55 / 17.4 ns | 6.55 / 17.4 ns | 持平 |

"注册 N 个"那一列为什么改善这么大：这个基准的 lambda 里 `std::vector<Connection>`
是在**同一轮迭代内析构**的，也就是 N 次注册后面紧跟 N 次断开。
R67 的 N 次断开各要重建一张表，R68 的第一次断开之后其余都是 O(1) 记账。

单次注册（注册 1 个）没有退化：`inTable` 用普通 `bool` 之后，新增记账成本落在噪声内。

## 4. 正确性

`check` 新增第 12 项，专门钉墓碑语义（因为压缩是**延迟**发生的，不能只靠"结果对"）：

```
12. 墓碑 + 阈值压缩（断开 O(1) 之后语义不变）
   [ok] 32 个全部计数
   [ok] 32 个各回调 1 次
   [ok] 断开 16 个后计数 16
   [ok] 压缩之后：活订阅者各 +1，墓碑一次都不调
   [ok] 再注册 8 个，计数 24
   [ok] 新增 8 个各回调 1 次，老订阅者各回调 3 次
   [ok] 全部断开后计数 0
   [ok] 全部断开后不再回调
   [ok] 重新注册后计数 1
   [ok] 重新注册的订阅者恰好收到 1 次
   [ok] 旧墓碑（已断开的 subs[0]）一次都没被调
```

| 验证 | 结果 |
| --- | --- |
| `check`（现 12 项，63 个断言） | 全绿 |
| `race_snapshot` 九阶段 | 撕裂 0 / 长度错 0 / 空读 0 |
| ASan：`check` | 全绿（63 个断言，无 UAF / overflow） |
| ASan：`race_snapshot` | 九阶段全 OK |
| `bench_core` / `bench_race` | 与 R67 同一水平 |

## 5. 还没解决

* `PeekCopy` 仍是"一次分配 + 一次拷贝"（约 40 ns），要省只能用 `PeekLease`。
* 压缩与扩容仍是一次新表 + 一次整表复制 —— 只是从"每次断开"变成"每 n/2 次断开一次"
  （摊销 O(1)，峰值仍是 O(n)）。
* 墓碑会让派发短暂多走几条空条目，上界是"表长度 ≤ 2 × 活条目数 + 4"。
* `PropertyChangeQueue` 仍是 128 KB（把消息体内联进 2048 个槽换来的零分配）。
  想瘦身就得把 `Pending` 里的两个 `shared_ptr` 换成裸指针 + 队列自己持引用，
  那会把 `Post` 的两次原子减变成两次原子增 —— 用时间换空间，本机测不出收益，暂不做。
