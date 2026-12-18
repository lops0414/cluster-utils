# results/msvc/ —— 本机（MSVC 19.52）的输出

容器里的那套（`results/before` `results/after`）是 g++ 13 打出来的，和这里**不可直接比**：
分配器、`shared_ptr`、`atomic<shared_ptr>` 的实现都不同。这里存的是物理机上的两代基线。

| 阶段 | 内容 |
| --- | --- |
| `r63-baseline-*.txt` | R63 原样（只做了构建系统迁移），作为优化的起点 |
| `r64-*.txt` | R64：把 R63 的代价回收之后 |
| `r65-*.txt` | R65：快照节点池 + 订阅表一次分配 + 控制块池 |
| `r66-cost-run{1,2,3}.txt` | R66：控制块改「每线程缓存 + 无锁 MPMC 队列」 |
| `r67-*.txt` | R67：读侧零拷贝（`PeekLease`）+ 注册路径零分配 + 快照节点类型稳定 |
| `r68-*.txt` | R68：断开打墓碑 + 阈值压缩、派发借快照（不再拷 `T`） |
| `r69-*.txt` | R69：节点计数回到 `shared_ptr` 控制块，池满即还、线程退出即销毁 |
| `r71-*.txt` | R71：`utils.concurrency` 模块（双端 `mpmc_queue` + `mpmc_pool_resource` + `thread_pool`），含 `r71-mpmc_test.txt` / `r71-mpmc_test-asan.txt` / `r71-check.txt` / `r71-check-asan.txt` / `r71-queue-backends.txt` |
| `r72-*.txt` | R72：`utils.console` 独立成模块（内嵌队列改 `common::mpmc_queue`、配置改 `common::Property<T&>`），含 `r72-console_test.txt` / `r72-console_test-asan.txt` / `r72-check.txt` / `r72-mpmc_test.txt` |

`r69` 是这一支的**收尾基线**：往后再谈"更快的跨线程读"，只能走 `PeekLease` 的租约，
不能再靠"节点常驻"换（那会被 `check` 第 11 项直接否掉）。

`r67` 之后还多了 `race_snapshot`（快照协议不变式：撕裂/长度错/空读必须全 0）
与 `*-asan`（AddressSanitizer 下的同一份回归）。
`check` 的项数随轮次增长：R63 是 9 项，R67 是 11 项，R68 起是 12 项。

两边都包含 `check`、`bench_core`、`bench_race`、`bench_cost`
（`r63-baseline` 那份叫 `r63-baseline-bench_cost.txt`，`r64` 那份叫 `r64-cost.txt`）。

## 读这些数字时的三条注意事项

1. **同一台机器、同一个二进制的波动不小**：`bench_race` 的并发读吞吐在两个极端之间
   能差 60%（4.3 ~ 8.1 M 读/秒），`bench_cost` 里 `wstring` 异值写在 103~128 ns 之间跳。
   表里的数字都是"最好一次"（`timeit` 取 min），比较时看量级，别抠小数点。
2. **机位不同不能比**：容器里 `sizeof(Property<int>)` 是 64 B，这里是 56 B；
   `wstring` 异值写容器里 54 ns、这里 104 ns —— 全是 `std::wstring` 和分配器的差别。
3. `bench_race` 的"空读率"必须恒为 0.000%：这是 R63 修的那条语义，一旦不为 0 就是回归。
