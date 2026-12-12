# results/msvc/ —— 本机（MSVC 19.52）的输出

容器里的那套（`results/before` `results/after`）是 g++ 13 打出来的，和这里**不可直接比**：
分配器、`shared_ptr`、`atomic<shared_ptr>` 的实现都不同。这里存的是物理机上的两代基线。

| 阶段 | 内容 |
| --- | --- |
| `r63-baseline-*.txt` | R63 原样（只做了构建系统迁移），作为优化的起点 |
| `r64-*.txt` | R64：把 R63 的代价回收之后 |
| `r65-*.txt` | R65：快照节点池 + 订阅表一次分配 + 控制块池 |
| `r66-cost-run{1,2,3}.txt` | R66：控制块改「每线程缓存 + 无锁 MPMC 队列」 |

两边都包含 `check`（9 项回归）、`bench_core`、`bench_race`、`bench_cost`
（`r63-baseline` 那份叫 `r63-baseline-bench_cost.txt`，`r64` 那份叫 `r64-cost.txt`）。

## 读这些数字时的三条注意事项

1. **同一台机器、同一个二进制的波动不小**：`bench_race` 的并发读吞吐在两个极端之间
   能差 60%（4.3 ~ 8.1 M 读/秒），`bench_cost` 里 `wstring` 异值写在 103~128 ns 之间跳。
   表里的数字都是"最好一次"（`timeit` 取 min），比较时看量级，别抠小数点。
2. **机位不同不能比**：容器里 `sizeof(Property<int>)` 是 64 B，这里是 56 B；
   `wstring` 异值写容器里 54 ns、这里 104 ns —— 全是 `std::wstring` 和分配器的差别。
3. `bench_race` 的"空读率"必须恒为 0.000%：这是 R63 修的那条语义，一旦不为 0 就是回归。
