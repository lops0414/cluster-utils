# cluster-utils —— C++23 模块工具库

**中文** | [English](README.en.md)

一组零第三方依赖的 C++23 基础设施模块：异步控制台、跨线程响应式属性、无锁并发容器、线程定时器、协程并行求值与断言设施。六个模块接口单元都以 `utils.*` 命名，通过 CMake 打包给宿主项目直接 `import`。

## 模块一览

| 模块 | 文件 | 作用 |
| --- | --- | --- |
| `utils.aver` | `src/modules/aver.hpp` | 断言设施 `aver::verify`：支持编译期常量求值与运行期校验，失败路径冷化 |
| `utils.concurrency` | `src/modules/concurrency.hpp` | 双端无锁 MPMC 队列 `mpmc_queue`（`pop` FIFO / `pop_tail` LIFO 窃取）、基于它的 PMR 内存池 `mpmc_pool_resource`、共享任务队列线程池 `thread_pool`，以及跨平台 16 字节原子封装 `atomic16` |
| `utils.lazy` | `src/modules/lazy.hpp` | 基于 `thread_pool` 的惰性并行求值：`lazy_task`（堆上协程帧 + 内嵌单原子状态字 + 对称转移 `then` 链 + 异步 `co_await` / `start_on`）、`schedule_from` / `transfer` / `let_value` / `let_error` / `let_stopped`、`split` / `bulk`、`for_each` / `all` / `any` adaptor、`when_all` / `when_any` / `when_any_index`、`executor_traits` 自定义执行器抽象（`submit_work(std::move_only_function<void()>)`）、扁平 stop 传播与完成计数 |
| `utils.property` | `src/modules/property.hpp` | 跨线程响应式属性 `Property<T>` / `Property<T&>`：值或引用视图、订阅派发、生命周期令牌、帧合并与不可变快照跨线程读 |
| `utils.console` | `src/modules/console.hpp` | 异步格式化控制台：`log` / `log_future` / `log_format` / `usage`、热队列批量打印、超预算溢写回放、可等待的协程日志句柄 |
| `utils.timer` | `src/modules/timer.hpp` | 线程级定时器 `ThreadTimer`：一次性超时与周期任务、统一句柄 `TimerHandle`、`clearTimeout` / `clearInterval` 区分类型、Windows 线程调优自动还原 |

模块依赖：`utils.aver ← utils.concurrency ← utils.property ← utils.console ← utils.timer`；`utils.lazy` 依赖 `utils.concurrency` 与 `utils.aver`。

## 快速开始

### 方式一：直接 include（推荐）

宿主 `CMakeLists.txt` 中，在 `add_executable` / `add_library` 之前：

```cmake
include(path/to/utils/src/utils.cmake)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE utils_modules)
```

`main.cpp` 中直接导入：

```cpp
import utils.aver;
import utils.concurrency;
import utils.lazy;
import utils.property;
import utils.console;
import utils.timer;
```

`src/utils.cmake` 负责：开启 `CMAKE_CXX_MODULE_STD`；把六个 `.hpp` 接口单元显式声明为 CXX 源并放入 `FILE_SET CXX_MODULES`；把 16 字节 CAS 的硬依赖（`MPMC_REQUIRE_LOCK_FREE`、x86-64 上的 `-mcx16`、MSVC `/utf-8` 与 `/DEFAULTLIB:msvcrt`）通过 `PUBLIC` / `INTERFACE` 传播给宿主。

环境要求：64 位目标、CMake 4.5+、C++23 模块支持（MSVC 19.52+ 已实测，GCC/Clang 在 WSL 验证过）。

### 方式二：vcpkg 本地 registry

若已配置本地 registry（端口 `ports/cluster-utils` 导出 `utilsConfig.cmake`）：

```cmake
find_package(cluster-utils CONFIG REQUIRED)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE utils_modules)
```

`vcpkg.json` 添加 `"dependencies": ["utils"]`，`vcpkg-configuration.json` 指向对应 git registry，配置时传入 `-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake`。

## 构建与测试

本仓库自身：

```bash
cmake -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
build/bin/modules_test
```

Windows 下也可用 `python tools/build.py [--config Release|RelWithDebInfo|Debug] [--asan] [--run <target>]`，它负责补齐 `vcvars64.bat`、Windows SDK 路径与 ninja 绝对路径，并保留 `/EHsc` 等 MSVC 默认编译选项；`--asan` 构建 AddressSanitizer 版本，`--run modules_test` 构建后直接运行测试。

可执行目标：

- `modules_test`：唯一测试入口，运行六个模块内置测试集（`Test::aver_test::run`、`concurrency::run`、`property::run`、`console::run`、`timer::run`、`lazy::run`），断言统一使用 `aver::verify`；各模块测试集位于对应 `src/modules/*.hpp` 末尾。
- `bench_core` / `bench_race` / `bench_cost` / `bench_probe`：property 性能基准与代价基线。
- `bench_components`：property / concurrency / console / timer 组件性能基准（不含 `aver::verify`）。

## 目录

| 路径 | 说明 |
| --- | --- |
| `src/modules/*.hpp` | 六个模块接口单元及内置测试集 |
| `src/utils.cmake` | 宿主可 `include()` 的模块构建入口 |
| `test/modules_test.cpp` | 统一测试入口 |
| `bench/` | 基准与探针程序 |
| `docs/` | 历史报告、性能分析与归档记录（见 [docs/HISTORY.md](docs/HISTORY.md)） |
| `results/` | 历史基准原始输出 |
| `tools/` | 构建辅助与跨编译器验证脚本 |

## 文档

- [docs/PERFORMANCE.md](docs/PERFORMANCE.md)：组件性能报告（排除 `aver::verify`）
- [docs/HISTORY.md](docs/HISTORY.md)：项目演进记录（R62 → R72）、性能调优过程与代价数据归档
- `docs/REPORT.html`、`docs/FIXES.html`、`docs/COST-R*.md`：性能报告与各阶段机制说明
