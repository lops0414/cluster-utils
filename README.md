# utils.property 压测 / 修复 / 代价回收

**中文** | [English](README.en.md)

`Property<T>`（值 + 订阅派发 + 跨线程同步 + 帧合并）一个模板顶六件事。
本仓库是它在**压测 → 修复 → 再优化**这条链上的全部工件：源码、压测程序、
原始输出、两份报告。

## 目录

| 路径 | 是什么 |
| --- | --- |
| `src/modules/utils.aver.hpp` | 模块接口单元 `utils.aver`（断言设施，失败路径冷化） |
| `src/modules/utils.concurrency.hpp` | 模块接口单元 `utils.concurrency`（R71：双端无锁 `mpmc_queue` + `mpmc_pool_resource` + `thread_pool`） |
| `src/modules/utils.property.hpp` | 模块接口单元 `utils.property`（R70，当前实现；R71 起队列改为引用 `utils.concurrency`） |
| `src/modules/utils.console.hpp` | 模块接口单元 `utils.console`（R72：异步控制台；配置用 `utils.property`，队列用 `utils.concurrency` 的 `mpmc_queue`） |
| `src/modules/utils.timer.hpp` | 模块接口单元 `utils.timer`（线程级定时器：超时/周期任务、句柄取消；Windows 线程调优改为 RAII 守卫自动还原） |
| `src/utils.cmake` | 外部项目可直接 `include()` 的入口：建 `utils_modules` 目标并把构建选项（`MPMC_REQUIRE_LOCK_FREE` / `-mcx16` / `/utf-8` 等）传播给宿主 |
| `test/modules_test.cpp` | 唯一测试入口：汇总五个模块内置测试集（`Test::<module>::run()`）的 `main` 启动点；测试集位于各 `src/modules/*.hpp` 末尾，断言统一用 `aver::verify` |
| `bench/bench_core.cpp` | 构造 / 读 / 写 / 订阅 / 批量 / 死槽 |
| `bench/bench_race.cpp` | 并发读扩展性 / 读失败率 / 写争用 / 帧提交 |
| `bench/bench_cost.cpp` | **只测「代价」**：R63 为正确性付出去的 9 项回退 |
| `bench/bench_probe.cpp` | 原语探针：只量分配 / 原子 / 回调单价 |
| `bench/bench_util.hpp` | 计时 / 表格 / 防优化 |
| `docs/REPORT.html` | 压测报告：它做了什么、每处设计的真实代价 |
| `docs/COST-R64.md` / `COST-R66.md` / `COST-R67.md` / `COST-R68.md` / `COST-R69.md` / `COST-R70.md` / `COST-R71.md` / `COST-R72.md` | 代价回收的机制说明（R64~R69）、队列三平台后端（R70）、双端队列 + 模块拆分（R71）与 `utils.console` 归位（R72） |
| `docs/FIXES.html` | 修复报告：10 处修复、9 项回退、接口未变 |
| `results/before/` | g++ 13 容器里 R62 的原始输出 |
| `results/after/` | g++ 13 容器里 R63 的原始输出 |
| `results/msvc/` | **本机**（MSVC 19.52）按阶段存的输出 |
| `results/README.md` | 18 份同名输出到底哪份是新的（按内容判定） |

## 构建：CMake 4.5 + C++23 模块 + MSVC

容器里那套是 `g++ 13 / -std=c++23 / 五个 g++ 命令`，且因为当时没有 `std` 模块实现，
把模块声明换成了 `#include` 头文件版。本机不一样：有 MSVC 19.52 和 CMake 4.5，
所以直接走真模块 —— `import std;` + `export module utils.property;`。

```bash
python tools/build.py                # 配置 + 编译到 build/bin
python tools/build.py --run check    # 编完直接跑回归
python tools/build.py --config RelWithDebInfo
```

`tools/build.py` 干的三件脏活（裸终端下会踩）：

1. 调 `vcvars64.bat` 把 MSVC 环境搬进当前进程；
2. 该脚本靠注册表找 Windows SDK，`reg.exe` 被安全策略挡住时会静默失败，
   于是 `rc.exe` / `kernel32.lib` 全找不到 —— 这里按 `LAB_SDK` 手动补 INCLUDE/LIB/PATH；
3. VS 自带的 `ninja.exe` 不在 vcvars 的 PATH 上，用绝对路径传给 CMake。

模块封装在 `src/utils.cmake` 里，本仓 `CMakeLists.txt` 直接 `include()` 它；
其它项目也可在同一份配置里直接引用：

```cmake
# 宿主 CMakeLists.txt（放在 add_executable / add_library 之前）
include(path/to/utils/src/utils.cmake)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE utils_modules)
```

之后 `main.cpp` 里 `import utils.aver; import utils.concurrency; import utils.property;
import utils.console; import utils.timer;` 即可使用。`src/utils.cmake` 负责：

- 设置 `CMAKE_CXX_MODULE_STD ON`，并把五个 `.hpp` 显式声明为 `LANGUAGE CXX`
  后放进 `FILE_SET CXX_MODULES`（默认扩展名表把 `.hpp` 当“头文件”不会编译）；
- 把 16 字节 CAS 的硬依赖作为 `PUBLIC` / `INTERFACE` 选项传播给宿主：
  `MPMC_REQUIRE_LOCK_FREE`（退化即编译错误）、GCC/Clang 在 x86-64 上的 `-mcx16`、
  MSVC 的 `/utf-8`，以及 `INTERFACE /DEFAULTLIB:msvcrt`。

## 跑一遍

```bash
build/bin/modules_test # 唯一测试入口：五个模块内置测试集（Test::aver_test/concurrency/property/console/timer::run）
build/bin/bench_cost   # 代价基线（体积 / 写 / 读 / 订阅 / churn / 构造 / 队列）
build/bin/bench_core   # 全接口压测
build/bin/bench_race   # 并发（会起线程，约 5 s）
build/bin/bench_probe  # 原语探针
```

旧的 `check` / `race_snapshot` / `mpmc_test` / `console_test` / `timer_test` 与更早的
`archive/` 历史文件已移到独立分支 `archive`，`master` 不再携带；需要时用
`git show archive:archive/tests/check.cpp` 或 `git checkout archive -- archive/` 取回。
它们覆盖的断言已并入各模块末尾的 `Test::<module>` 测试集。

## 三个最重要的结论（来自容器里的 g++ 13 数据）

1. **跨线程读曾经会拿到默认值。** R62 的 `PeekCopy()` 在高频写下有 78%~99.95% 的概率返回
   `T{}`（空串），不是注释承诺的「上次快照」。R63 换成不可变快照发布后归零。
2. **`Get()` 不是零成本。** 4.9 ns 里有 4.5 ns 是 `aver::verify` 把 `std::cerr` 失败路径
   整个内联进来（347 B）。拆成 `[[cold, noinline]]` 后 0.54 ns。
3. **订阅槽曾经永不回收。** 反复注册/断开 512 次后一次普通赋值从 30 ns 涨到 1133 ns（38×），
   不重启不恢复。R63 断开即摘表，churn 512 次后与干净状态一致。

## 当前的「代价」清单

R63 用体积和一次分配换来了上面三件事，代价是 9 项回退，逐条数字见
`docs/FIXES.html` 第 02 节与 `bench/bench_cost.cpp` 的输出。

**R64 已经把这些代价收回来一大半**（本机 MSVC 前后对比）：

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

机制、为什么安全、以及哪几项**故意没拿**，见 `docs/COST-R64.md`、`COST-R66.md`、
`COST-R67.md`、`COST-R68.md`、`COST-R69.md`。
R66 把控制块内存换成"每线程缓存 + 无锁 MPMC 队列 + 单次 `operator new`"：
块不属于任何线程、谁都能回收，归还时机仍是引用计数归零那一瞬时。
R67 把引用计数搬进快照节点，读侧改"借一份"（`PeekLease`，零拷贝），
并把注册路径上的四次堆分配清零；代价是快照节点必须"类型稳定"（内存永不归还）。
R68 把断开从"每次重建整表"改成"打墓碑 + 攒够再压缩"（摊销 O(1)），
并让派发借当前快照而不是拷一份 `T`。
R69 把 R67 的"类型稳定"退回去：节点计数回到 `shared_ptr` 控制块，归零就能真的
`delete`，池满即还、线程退出即销毁。代价是读侧从 1 条原子变成 2 条 ——
租约 +36%、异值写 +32%、1 写 8 读吞吐 −42%。**"读侧只写一次共享状态"与
"节点可销毁"在 x64 上不可兼得**，R69 选了后者。

**R69 是这一支的收尾版本**（验收理由与仍然存在的边界见 `docs/COST-R69.md` 第 8、9 节）：
内存全部有主、回收时机仍是引用计数归零那一瞬时、公共接口从 R63 起未变。
唯一不能称"彻底"的是**内存序只在 x86-64 上验证过** —— 换平台须先重跑
`race_snapshot`，并补 TSan / ARM64 实测。

R70 不动算法，只把无锁 MPMC 队列的 16 字节 CAS 对齐到三大工具链：MSVC 走
`_InterlockedCompareExchange128`、GCC 走 `__sync`（`std::atomic` 会落到 libatomic 的
锁表上，`-mcx16` 也拦不住）、Clang 走 `std::atomic`（`-mcx16` 以上内联
`cmpxchg16b`）。`is_lock_free()` 现在是编译期常量，`check` 启动第一行会打印实际通道；
定义 `MPMC_REQUIRE_LOCK_FREE` 后，退化会直接变成编译错误。机制与验证方式见
`docs/COST-R70.md`，跨编译器验证用 `tools/verify_queue_backends.py`。
已在 WSL 的 g++ 15.2 / 16.0-trunk 与 clang 21.1 上实测：带 `-mcx16` 时三条通道都内联出
单条 `cmpxchg16b`（25 / 26 / 16 条），不带时退化在编译期或链接期显形。
原始数据在 `results/msvc/`。

R71 把 `mpmc_test.cpp` 收进模块 `utils.concurrency`：`mpmc_queue` 升级为**双端无锁**
（`pop` 推出 + `pop_tail` 窃取、七态槽位机、`tag` 识别 ABA、`node_pin`/`slot_lease`
原位归还 pin），同模块还导出 **`mpmc_pool_resource`**（基于 `mpmc_queue` 的 PMR 内存池）
与 **`thread_pool`**（单共享任务队列 + 推出/窃取双调度、`counting_semaphore` +
`atomic::wait/notify`）。用例与 `main` 拆到 `bench/mpmc_test.cpp`（27 个用例全绿）；
`utils.property.hpp` 删除内联队列，改为 `export import utils.concurrency;`。
机制说明见 `docs/COST-R71.md`，原始输出在 `results/msvc/r71-*.txt`。

R72 把单文件版 console 归位成模块 `utils.console`（`src/modules/utils.console.hpp`，加入
`utils_modules` 文件集）：删掉内嵌的旧版单端 `mpmc_queue` 与 `mpmc_stats`，`hot_queue` /
`replay_queue` 改用 `utils.concurrency` 的 `common::mpmc_queue`（`pop_chunk` / `pop_all`
也走 `common::`）；七个配置项从"自带 getter/setter 的 Property"改成 `utils.property` 的
`common::Property<T&>` 视图（`utils.property` 的值形态没有 getter/setter 构造）。
导出面为 `console` / `log` / `log_future` / `log_format` / `usage` / `unit` / `AsStream` /
`async_print`。冒烟用例 `bench/console_test.cpp`（17 断言全绿），`check` 与 `mpmc_test`
无回归，ASan 干净。机制说明见 `docs/COST-R72.md`，原始输出在 `results/msvc/r72-*.txt`。

## vcpkg 分发（本地 registry）

本机 vcpkg 安装在 `D:/vcpkg`，本项目的端口位于独立本地 registry 仓库
`D:/vcpkg-registry`（`ports/utils`，版本 `0.1.0`，通过 `vcpkg_from_git` 拉取 `D:/utils`
的提交 `987d04d`，把 `src/utils.cmake` 与 `src/modules/*.hpp` 安装到
`include/utils/`，并导出 `utilsConfig.cmake` 与 `usage`）。

下游项目开箱即用只要三样：`vcpkg.json` 声明 `"dependencies": ["utils"]`，
`vcpkg-configuration.json` 指向该 registry（`kind: git`，`repository:
file:///D:/vcpkg-registry`，baseline 用 registry HEAD），`CMakeLists.txt` 里：

```cmake
find_package(utils CONFIG REQUIRED)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE utils_modules)
```

配置时指定 `-DCMAKE_TOOLCHAIN_FILE=D:/vcpkg/scripts/buildsystems/vcpkg.cmake` 即可；
`main.cpp` 直接 `import utils.aver; ... import utils.timer;`。`utils_modules` 的
`/utf-8`、`MPMC_REQUIRE_LOCK_FREE`、`-mcx16`、`msvcrt` 等选项会自动传播到宿主。
更新源码后需同步提升 `ports/utils` 的版本与 `portfile.cmake` 里的 `REF`，并更新
`versions/` 与下游 `vcpkg-configuration.json` 的 baseline。

