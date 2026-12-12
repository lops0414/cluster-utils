# results/ —— 两份原始输出与「哪份是最新的」

容器里一共有 18 份 txt 输出，文件名只有 `-2` `-3` 后缀，靠后缀判断不出先后。
下表是按**内容特征**判定的（不靠文件名），判定依据写在同一行。

## 结论先说

| 你要的东西 | 就是这个文件 |
| --- | --- |
| 修复后的实现源码 | `modules/utils.property.cppm`（R63，1892 行） |
| 修复前的实现源码 | `archive/r62/property.hpp`（R62 头文件版，1765 行） |
| 修复后的压测数字 | `results/after/` |
| 修复前的压测数字 | `results/before/` |
| 问题清单与机制拆解 | `docs/REPORT.html`（压测报告）/ `docs/FIXES.html`（修复报告） |

## 源码版本

| 文件 | 版本 | 形态 | 判定依据 |
| --- | --- | --- | --- |
| `modules/utils.property.cppm` ← 原 `property-2.hpp` | **R63** | `export module utils.property;` + `export import std;` + `import utils.aver;` | 文件头写 R63，存储是 `SnapshotValueSlot`（RCU 快照） |
| `archive/r62/property.hpp` | R62 | `#pragma once` + `#include <...>`（容器里为了能编先去掉模块声明） | 文件头写 R62，存储是 seqlock 双槽 |
| `modules/utils.aver.cppm` ← 原 `aver.hpp` | **R63** | `export module utils.aver;` | 失败路径已拆成 `verify_failed` 冷函数 |

**`property.hpp` 不是最新的那份**：它 1765 行、`#pragma once`、seqlock 双槽，是"修复前"的逐行等价头文件版，
`docs/README-R63.md` 里说"文件名叫 `property.hpp`"是它自己的口径，与磁盘上的实际内容不一致，以本表为准。

## 输出文件

### after/（R63）

| 文件 | 关键证据 |
| --- | --- |
| `after/core.txt` ← 原 `core-2.txt` | `sizeof(Property<int>) = 64 B`、`Get() = 0.547 ns` |
| `after/race.txt` ← 原 `race-3.txt` | 空读率 **每行都是 0.000%** |
| `after/queue.txt` ← 原 `queue-2.txt` | `Post 1 条（内联槽位，零分配）`、满队列拒绝 6.9 ns |
| `after/verify.txt` ← 原 `verify-2.txt` | `修复后 get = 0.69 ns` |
| `after/check.txt` | 9 项回归"全部通过"，111.9 万次并发读 0 异常 |

### before/（R62）

| 文件 | 关键证据 |
| --- | --- |
| `before/core-run1.txt` ← 原 `core.txt` | `sizeof(Property<int>) = 208 B`、`Get() = 4.635 ns` |
| `before/core-run2.txt` ← 原 `core-3.txt` | 同上，208 B / 4.869 ns —— 只是重跑一次 |
| `before/race-run1.txt` ← 原 `race.txt` | 空读率 83.6% / 61.6% |
| `before/race-run2.txt` ← 原 `race-2.txt` | 空读率 89.4% / 50.9%（README 引用的就是这组） |
| `before/queue-run1.txt` ← 原 `queue.txt` | `Post 1 条（含 make_shared<Pending>）` 41.8 ns |
| `before/queue-run2.txt` ← 原 `queue-3.txt` | 同上，41.4 ns |
| `before/view-run1.txt` / `view-run2.txt` | 视图模式**两版没改**，两份差异只在测量噪声（±0.1 ns） |
| `before/seqlock-run1.txt` / `-run2.txt` | 两种读判定（`after==before` vs `after<=before+2`）的对比，两次跑 |
| `before/verify.txt` | 原版 `get = 4.93 ns` vs 冷路径外提 `1.09 ns` |
| `before/probe-cache-fallback.txt` | 早期验证："加一行本线程缓存"能把空值率从 88.7% 压到 0 |

**注意 `-2` / `-3` 后缀语义是反的**：`core-2`、`race-3`、`queue-2` 是**修复后**，
`core-3`、`race-2`、`queue-3` 是**修复前的重跑**。按后缀大小排序会排错。

## 这些数字的出处与局限

- 全部数字来自 **Ubuntu 22.04 容器 / g++ 13.3 / C++23 / `-O2 -DNDEBUG` / 8 vCPU**。
- 当时本机没有 `std` 模块实现，所以压测用的是去掉模块声明后的头文件版 —— 跨 TU 内联会被影响，
  类内逻辑、内存序、热路径形状不受影响。
- 迁移到物理机后（MSVC 19.52 + CMake 4.5 + 真模块），**绝对数字不可直接比**，
  `before/` `after/` 只作"同一台机器、同一编译器"的对照基线使用。
