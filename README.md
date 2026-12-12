# README

# utils.property 压测

对 `utils.property`（1740 行，`Property<T>` 值模式 + `Property<T&>` 视图模式 +
派发队列 + 生命周期令牌）做全接口压测。

## 跑一遍

```bash
./build.sh
./results/bench_core      # 构造/读/写/订阅/批量/死槽累积
./results/bench_view      # 视图模式全部接口
./results/bench_queue     # 队列 Post/Drain/Cancel + MPSC
./results/bench_race      # 并发读失败率 / 写争用 / 帧提交
./results/bench_seqlock   # 两种 seqlock 读判定对比 + 撕裂校验
```

## 三个最重要的结论

1. **跨线程读会拿到默认值。** 写线程高频写 `wstring` 时，`PeekCopy()` 有 78%\~99%
的概率返回 `T{}`（空串），不是注释承诺的「上次快照」。读失败率随并发上升。
失败后回退本线程上次成功值，可把可观测空值降到 0（已验证）。
2. `Get()`** 不是零成本。** 4.9 ns，而裸读 int 是 0.27 ns。原因是 `aver::verify`
把 `std::cerr` 那条失败路径整个内联进了 `Get()`（347 B）。把失败分支拆成
`[[gnu::cold, gnu::noinline]]` 后降到 1.09 ns。
3. **订阅槽永不回收。** 反复注册/断开 512 次后，一次普通赋值从 30 ns 涨到 1133 ns
（38 倍），不重启不恢复。

完整分析、机制拆解、8 张数据表、优化清单见 `REPORT.html`。

## 关于模块

原文件是 C++20 模块（`export module utils.property; export import std;`）。
本机 GCC 13 / Clang 18 都没有 `std` 模块实现，所以把模块声明替换成 `#include`
得到逐行等价版 `property.hpp`：函数体、默认参数、内存序、注释均未改动。
模块边界导致的「跨 TU 不内联」效应单独用 `[[gnu::noinline]]` 模拟。
