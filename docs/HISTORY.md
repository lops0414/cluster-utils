# 项目演进与归档记录

本文件归档原先堆在 `README.md` 中的历史内容：`Property<T>` 从压测、修复到代价回收的演进（R62 → R72）、性能对比数据、旧测试归档说明与本地 vcpkg 端口维护细节。README 只保留项目是什么、怎么用。

更早的分阶段快照见 `docs/README-R62.md`、`docs/README-R63.md`。

## Property<T> 的三条原始结论（g++ 13 容器数据）

1. **跨线程读曾经会拿到默认值。** R62 的 `PeekCopy()` 在高频写下有 78%~99.95% 的概率返回 `T{}`（空串），不是注释承诺的「上次快照」。R63 换成不可变快照发布后归零。
2. **`Get()` 不是零成本。** 4.9 ns 里有 4.5 ns 是 `aver::verify` 把 `std::cerr` 失败路径整个内联进来（347 B）。拆成 `[[cold, noinline]]` 后 0.54 ns。
3. **订阅槽曾经永不回收。** 反复注册/断开 512 次后一次普通赋值从 30 ns 涨到 1133 ns（38×），不重启不恢复。R63 断开即摘表，churn 512 次后与干净状态一致。

## 代价清单与回收（R63 → R69）

R63 用体积和一次分配换来了上面三件事，代价是 9 项回退，逐条数字见 `docs/FIXES.html` 第 02 节与 `bench/bench_cost.cpp` 的输出。

**R64 把这些代价收回来一大半**（本机 MSVC 前后对比）：

| | R63 | R64 | R66 | R67 | R68 | R69 |
| --- | --- | --- | --- | --- | --- | --- |
| `sizeof(Property<int>)` | 80 B | **56 B** | 56 B | 56 B | 56 B | 56 B |
| `sizeof(Property<wstring>)` | — | — | 96 B | **88 B** | 88 B | 96 B |
| 同值写 wstring（UI 每帧主路径） | 41.5 ns | 4.2 ns | 4.1 ns | 3.9 ns | 4.1 ns | **4.1 ns** |
| 异值写 wstring（每次发布快照） | 104 ns | 77.9 ns | 60.0 ns | 45.2 ns | **44.3 ns** | 58.4 ns |
| 异值写 wstring，1 订阅者 | — | — | — | 91.8 ns | **69.7 ns** | 87.8 ns |
| 异值写 wstring，8 订阅者 | — | — | — | 114.5 ns | **87.3 ns** | 109.7 ns |
| 跨线程读 wstring：`PeekCopy` | 43.7 ns | — | 42.9 ns | 38.4 ns | **39.2 ns** | 47.0 ns |
| 跨线程读 wstring：`PeekLease`（零拷贝） | — | — | — | 13.5 ns | **11.5 ns** | 15.7 ns |
| 1 订阅者派发（int，立即派发） | 38.2 ns | 14.5 ns | 14.3 ns | 14.3 ns | 14.3 ns | **14.6 ns** |
| churn=512 后派发 | 38.6 ns | 16.3 ns | 13.8 ns | 14.2 ns | 14.4 ns | **14.3 ns** |
| `Property<int>(0, onDirty)` | 50.0 ns | 17.5 ns | 17.2 ns | 16.4 ns | 17.1 ns | **16.9 ns** |
| 注册 1 个订阅者 | — | — | 260 ns | 162 ns | 166.7 ns | **165.6 ns** |
| 注册 8 个订阅者 | 3555 ns | 2464 ns | 1542 ns | 1298 ns | **867 ns** | 922 ns |
| 注册 16 个订阅者 | — | — | — | 3456 ns | **1715 ns** | 1788 ns |
| 注册 1 + 断开 1 | — | — | 293 ns | 146 ns | **145.9 ns** | 166.8 ns |
| 组 R1：1 写 1 读 读/秒 | — | — | — | — | **8.02 M** | 4.68 M |

机制、为什么安全、以及哪几项**故意没拿**，见 `docs/COST-R64.md`、`COST-R66.md`、`COST-R67.md`、`COST-R68.md`、`COST-R69.md`：

- R66 把控制块内存换成「每线程缓存 + 无锁 MPMC 队列 + 单次 `operator new`」：块不属于任何线程、谁都能回收，归还时机仍是引用计数归零那一瞬时。
- R67 把引用计数搬进快照节点，读侧改「借一份」（`PeekLease`，零拷贝），并把注册路径上的四次堆分配清零；代价是快照节点必须「类型稳定」（内存永不归还）。
- R68 把断开从「每次重建整表」改成「打墓碑 + 攒够再压缩」（摊销 O(1)），并让派发借当前快照而不是拷一份 `T`。
- R69 把 R67 的「类型稳定」退回去：节点计数回到 `shared_ptr` 控制块，归零就能真的 `delete`，池满即还、线程退出即销毁。代价是读侧从 1 条原子变成 2 条 —— 租约 +36%、异值写 +32%、1 写 8 读吞吐 −42%。「读侧只写一次共享状态」与「节点可销毁」在 x64 上不可兼得，R69 选了后者。

**R69 是这一支的收尾版本**（验收理由与仍然存在的边界见 `docs/COST-R69.md` 第 8、9 节）：内存全部有主、回收时机仍是引用计数归零那一瞬时、公共接口从 R63 起未变。唯一不能称「彻底」的是**内存序只在 x86-64 上验证过** —— 换平台须先重跑 `race_snapshot`，并补 TSan / ARM64 实测。

## R70：16 字节 CAS 三通道

R70 不动算法，只把无锁 MPMC 队列的 16 字节 CAS 对齐到三大工具链：MSVC 走 `_InterlockedCompareExchange128`、GCC 走 `__sync`（`std::atomic` 会落到 libatomic 的锁表上，`-mcx16` 也拦不住）、Clang 走 `std::atomic`（`-mcx16` 以上内联 `cmpxchg16b`）。`is_lock_free()` 现在是编译期常量；定义 `MPMC_REQUIRE_LOCK_FREE` 后，退化会直接变成编译错误。机制与验证方式见 `docs/COST-R70.md`，跨编译器验证用 `tools/verify_queue_backends.py`。已在 WSL 的 g++ 15.2 / 16.0-trunk 与 clang 21.1 上实测：带 `-mcx16` 时三条通道都内联出单条 `cmpxchg16b`（25 / 26 / 16 条）。原始数据在 `results/msvc/`。

## R71：并发模块收拢

R71 把 `mpmc_test.cpp` 收进模块 `utils.concurrency`：`mpmc_queue` 升级为**双端无锁**（`pop` 推出 + `pop_tail` 窃取、七态槽位机、`tag` 识别 ABA、`node_pin`/`slot_lease` 原位归还 pin），同模块还导出 **`mpmc_pool_resource`**（基于 `mpmc_queue` 的 PMR 内存池）与 **`thread_pool`**（单共享任务队列 + 推出/窃取双调度、`counting_semaphore` + `atomic::wait/notify`）。`utils.property.hpp` 删除内联队列，改为 `export import utils.concurrency;`。机制说明见 `docs/COST-R71.md`，原始输出在 `results/msvc/r71-*.txt`。

## R72：console 模块归位

R72 把单文件版 console 归位成模块 `utils.console`：删掉内嵌的旧版单端 `mpmc_queue` 与 `mpmc_stats`，`hot_queue` / `replay_queue` 改用 `utils.concurrency` 的 `common::mpmc_queue`；七个配置项改成 `utils.property` 的 `common::Property<T&>` 视图。导出面为 `console` / `log` / `log_future` / `log_format` / `usage` / `unit` / `AsStream` / `async_print`。机制说明见 `docs/COST-R72.md`，原始输出在 `results/msvc/r72-*.txt`。

## 旧测试与 archive 分支

旧的 `check` / `race_snapshot` / `mpmc_test` / `console_test` / `timer_test` 与更早的 `archive/` 历史文件已移到独立分支 `archive`，`master` 不再携带；需要时用 `git show archive:archive/tests/check.cpp` 或 `git checkout archive -- archive/` 取回。它们覆盖的断言已并入各模块末尾的 `Test::<module>` 测试集。

## 构建脚本与本机环境备注

- 早期容器里是 `g++ 13 / -std=c++23 / 五个 g++ 命令`，且当时没有 `std` 模块实现，模块声明换成了 `#include` 头文件版；本机 MSVC 19.52 + CMake 4.5 直接走真模块（`import std;` + `export module ...;`）。
- `tools/build.py` 处理三件裸终端会踩的事：调 `vcvars64.bat` 把 MSVC 环境搬进当前进程；`reg.exe` 被安全策略挡住导致找不到 `rc.exe` / `kernel32.lib` 时按 `LAB_SDK` 手动补 INCLUDE/LIB/PATH；VS 自带 `ninja.exe` 不在 vcvars PATH 上，用绝对路径传给 CMake。
- 接口单元沿用 `.hpp` 后缀：CMake 默认扩展名表把它当「头文件」不调度编译，必须显式 `LANGUAGE CXX` 再放进 `FILE_SET CXX_MODULES` 并给出 `BASE_DIRS`，否则外部 `include()` 会报 "must be in base directories"。
- Clang 要求 `export module` 必须是 TU 第一条语句，MSVC intrinsic 声明与 `#ifndef` 宏需放在它之后。

## vcpkg 本地端口维护

本机 vcpkg 安装在 `D:/vcpkg`，端口位于独立本地 registry 仓库 `D:/vcpkg-registry`（`ports/cluster-utils`，版本 `0.1.0`，通过 `vcpkg_from_git` 拉取 `D:/utils` 的提交 `987d04d`，把 `src/utils.cmake` 与 `src/modules/*.hpp` 安装到 `include/utils/`，并导出 `utilsConfig.cmake` 与 `usage`）。

更新源码后需同步提升 `ports/cluster-utils` 的版本与 `portfile.cmake` 里的 `REF`，并更新 `versions/` 与下游 `vcpkg-configuration.json` 的 baseline（`versions/c-/cluster-utils.json` 与 `baseline.json` 不要带 `paths` 字段，否则 schema 校验会拒绝）。
