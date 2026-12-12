# README

# utils.property R63 —— 修复版

对 `utils.property` 压测报告（`../aver-lab/REPORT.html`）里列出的 8 项问题做了全部修复，
另修了 2 处顺手发现的生命周期缺陷。**公开接口一个都没改**，包括默认参数、常量、回调签名。

## 换哪两个文件

| 文件 | 目标 |
| --- | --- |
| `aver.hpp` | 模块接口单元 `export module utils.aver;` —— 只改了 `verify` 的失败分支 |
| `property.hpp` | 模块接口单元 `export module utils.property;` —— 存储 / 订阅表 / 队列 / 成员布局 |

原样覆盖即可。文件名若在你们工程里是 `.cppm` / `.ixx` / `.cpp`，改扩展名就行，内容不用动。

`local/` 目录下那两份是脚本（`tools/to_flat.py`）机械转换出来的头文件版本，**只给本机压测编译用，不要拿去替换**。
转换只做三件事：`export module` → `#pragma once`、`export import std;` → 一组 `#include`、
`export namespace N` → `namespace N`。已用脚本校验过：模块版与头文件版的命名空间主体**逐字节一致**，
所以下面所有压测数字对应的就是你要替换的那份代码。

## 改了什么

| # | 问题 | 改法 |
| --- | --- | --- |
| 1 | 跨线程读返回 `T{}`，不是"上次快照" | 大类型的值槽由 seqlock 双槽改为**不可变快照 + 原子发布** |
| 2 | 订阅槽只加不删，派发随使用时长线性劣化 | 订阅表改为**不可变快照 + 断开即摘表** |
| 3 | `verify` 失败路径整块内联 | 拆成 `[[gnu::cold, gnu::noinline]]` + `[[unlikely]]` |
| 4 | 派发时逐订阅者拷 `shared_ptr` + `std::function` | 直接引用不可变表条目 |
| 5 | `compare_` 函数指针，同值写白付一次间接调用 | 默认比较器内联 `operator==` |
| 6 | 208 B 里 120 B 是冷字段 | 挪进按需分配的 `Cold`，对象降到 64 B |
| 7 | 队列每条消息一次 `make_shared`，计数器共享 cache line | `Pending` 内联进槽位 + 计数器 `alignas(64)` |
| 8 | 热路径每次写都 load `atomic<shared_ptr>` | 加 `hasSubscribers_` 布尔标志 |
| 9 | 回调里析构 owner 时 `DispatchChanged` 读悬垂 `this` | 值先拷成局部量，registry 用引用计数保活 |
| 10 | Connection 比 Property 活得久时 `Disconnect()` 回头访问已释放内存 | `~Property` 给每个 token `DetachHook()` |

## 关键数字（同机同参数，g++ 13 / C++23 / -O2 -DNDEBUG）

| 指标 | 修复前 | 修复后 |
| --- | --- | --- |
| `sizeof(Property<int>)` | 208 B | **64 B** |
| `sizeof(Property<wstring>)` | 304 B | **104 B** |
| `Get()`（无 host） | 4.87 ns | **0.54 ns** |
| `StoreSilently` | 5.13 ns | **0.54 ns** |
| 同值写 int | 2.46 ns | **1.58 ns** |
| 异值写 int（8 订阅者） | 69.5 ns | **43.5 ns** |
| 跨线程读空值率（1 写 1 读） | 89.4% | **0%** |
| 跨线程读空值率（1 写 8 读） | 50.9% | **0%** |
| churn 512 次后一次普通赋值 | 1083 ns | **31.7 ns** |
| 队列 MPSC（4 生产者） | 2.69 M/s | **4.85 M/s** |

变慢的地方（都是拿体积/一次分配换的，报告里有完整说明）：`wstring` 异值写 33 → 54 ns、
跨线程 `PeekCopy` 15 → 25 ns（**修复前那个 15 ns 是假的**，89% 的读直接返回空串没拷数据）、
单订阅者派发 23 → 32 ns、`sizeof(PropertyChangeQueue)` 48 → 128 KB。

## 跑验证

```bash
./build.sh

./results/check         # 9 项正确性回归（含 111.9 万次并发读，0 异常）
./results/bench_core    # 布局 + 构造 + 读 + 写 + 订阅 + 死槽
./results/bench_queue   # Post / Drain / Cancel / MPSC
./results/bench_race    # 并发读失败率 / 写争用 / 帧提交
./results/bench_view    # 视图模式（未改动，应与旧版一致）
```

`results/before/` 与 `results/after/` 是两份原始输出，可以直接 diff。

## 需要留意的行为变化

1. `PeekCopy()` / `operator T()` **不再返回空值**。以前高频写下会给 `T{}`，现在给真实历史快照。
如果某段代码靠"读到空串就跳过本帧"来规避，那段逻辑可以删掉。
2. `ChangedSubscriberCount()` 变成精确值，断开当时就减一（以前要等 Property 析构）。
3. `ChangedSlotHeapAllocations()` 语义保留：前 8 个订阅者 0 次，第 9 个 +1。
4. `Property<T>` 的大类型（非 ≤8B trivially copyable）每次写会多一次分配（发布快照）。
