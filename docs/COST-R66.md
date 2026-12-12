# R66 —— 控制块内存：无锁队列回收

> 目标：把"每写一次快照"里那对 `malloc/free` 的往返（实测约 48 ns）拿掉，
> 同时**不引入任何延迟回收机制**（不碰 hazard pointer / EBR，也不写"等读者离开"的协议）。

## 1. 为什么不是 `std::pmr`

先说两条实测结论（`bench/bench_probe.cpp` 的 P8 段，本机 MSVC 19.52）：

| 控制块内存来源 | 一次 `shared_ptr(ptr,deleter)` 构造 + 发布 + 析构 |
| --- | --- |
| 默认 `operator new` / `delete` | 42.8 ns |
| `pmr::synchronized_pool_resource` | 52.0 ns（每档一次 mutex） |
| `pmr::unsynchronized_pool_resource`（线程本地） | 23.6 ns |

`synchronized` 在 MSVC 里就是给 `do_allocate`/`do_deallocate` 套了一层 `mutex`
（见 `<memory_resource>` 的 `synchronized_pool_resource` 实现），比直接 malloc 还慢，
直接否掉。

`unsynchronized` 快得多，但它是**每线程一份资源**才快，而它的块记账（free list、
chunk 归属）绑在创建它的那份资源上：A 线程池里切出来的块**不能**还给 B 线程的池。
控制块恰恰会跨线程归还 —— 最后一个读者常常不在写者线程上。绕开这一点只有两条路：

* 交回所有者线程（我上一版写的 `returned_` 隐藏指针 + 无锁栈）：能跑，但它引入
  了一套"块属于谁"的簿记和一个"所有者线程已经退出"的洞；
* 让块**不属于任何池** —— 单次分配、谁都能回收、谁都能再用。

选了后者，于是也不需要 `pmr` 了。

## 2. 结构：三层，从热到冷

```
Allocate/Release
   ├─ 1. 每线程缓存（栈式数组，32/64/128/256 四档，每档 32 个）
   │      命中：一次减法 + 一次取指针，零原子操作
   ├─ 2. 进程级无锁 MPMC 队列（每档一条，元素是"一批 32 个块"）
   │      缓存空了从这里搬一批；缓存满了整批送回去
   └─ 3. 上游：::operator new（只在某个块第一次出现时发生）
```

三条要点：

1. **块不属于任何线程**。`::operator new` 一次分配一块，回收就是把它放进全局队列，
   任何线程下一次都能拿去用 —— 跨线程归还不再需要"交回所有者"的协议。
2. **回收时机没变**。`deallocate` 被调用的那一刻引用计数已经归零，块立刻进入可用状态
   （进入本线程缓存或全局队列），不存在"等所有读者离开"的窗口。
3. **队列元素是批量，不是单块**。队列自己的 `push`/`pop` 每个元素还要分配一个节点和
   一个 `T`；按单块送进去比直接 malloc 还贵。按 32 个一批送，摊到每块约 3 ns。

## 3. 队列本身

用 `utils.property` 里内嵌的 `common::mpmc_queue<T>`（Williams 第 7 章 + 7 处修复：
16 字节对齐的 `counted_node_ptr`、初始 external_count、pop 空分支的 `release_ref`、
节点 ctor/dtor、`EMPTY→WRITING→FILLED→CONSUMED` 槽位状态机解 ABA、seq_cst 计数链）。
MSVC x64 走 `lock cmpxchg16b` 内建指令，其余工具链退回 `std::atomic<counted_node_ptr>`。

## 4. 一个例外：快照节点不共用这套池

快照节点 `SnapshotNode<T>` 里住着一个**活着的 T**（`wstring` 的堆缓冲留在里面），
下一次赋值直接复用缓冲 —— 实测 4.7 ns，而"析构 + 重造"是 27.8 ns。

所以节点不能进按尺寸分档的共用队列（32 B 档里既有令牌又有节点，回收时无法确定
该不该析构 T，还会踩类型别名）。节点按 `T` 分开、池化时**不析构 T**，仍走线程本地链。

这是被数据逼出来的：第一版让节点也走共用池（回收时析构 T），
`wstring 异值写`从 60 ns 反弹到 90 ns，因为每次写都要重新分配 43 字符的缓冲。

## 5. 数字（本机，三次取最好，`results/msvc/r66-cost-run*.txt`）

| 指标 | R65 | R66 |
| --- | --- | --- |
| `wstring` 异值写（每次发布一份新快照） | 77.9 ns | **60.0 ns** |
| `wstring` 同值写（不发布） | 4.8 ns | 4.1 ns |
| churn=512 之后派发一次 | 16.3 ns | **13.8 ns** |
| 注册 8 个订阅者 | 1704 ns | **1542 ns** |
| 注册 16 个订阅者 | 4036 ns | **3769 ns** |
| `Property<int>(0, onDirty)` | 17.3 ns | 17.2 ns |
| `PeekCopy wstring`（跨线程读） | 43.1 ns | 45.6 ns（波动内，见下） |
| `Post 1 条 + Drain 1 条` | 77.1 ns | 77.6 ns |

读路径只是取一次快照 + 拷一次字符串，没有块分配；45.6 与 43.1 的差在本机波动范围内
（同一份二进制三次跑能到 43 / 48 / 52）。

## 6. 正确性

* `check` 9 项回归全绿；
* `race_snapshot` 四个阶段共约 3300 万次读：撕裂 0、长度错 0、空读 0
  （控制块与节点都在这套回收路径上，跨线程归还正是它压的东西）；
* ASan（`python tools/build.py --asan --build-dir build-asan`）下 `check` 与
  `bench_cost` 全绿，无 heap-use-after-free / overflow。

## 7. 一个工具链坑（值得记下来）

`blockcache::Cache()` 最初写成普通 inline 函数里的 `static thread_local LocalCache cache;
（带析构）`。MSVC 为它发射了一条 `__tlregdtor` 调用，而这个符号在消费者 TU 里
**解析不了** —— `msvcrt.lib` 里确实有 `__tlregdtor`，`/DEFAULTLIB:msvcrt` 也加了，
仍然 LNK2019（`check.exe` / `bench_race.exe` 直接链不过）。

把它放进类模板的静态成员函数（`LocalCacheHolder<Tag>::Get()`）就正常了 ——
和原有的 `ColdPool` / `SnapshotNodePool` 走同一条发射路径。所以那个模板不是修饰，
是绕开链接器的一个具体缺陷。
