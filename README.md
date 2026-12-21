# cluster-utils —— C++23 模块工具库

**中文** | [English](README.en.md)

一组零第三方依赖的 C++23 基础设施模块：异步控制台、跨线程响应式属性、无锁并发容器、线程定时器、协程并行求值与断言设施。七个模块接口单元都以 `utils.*` 命名，通过 CMake 打包给宿主项目直接 `import`。

## 模块一览

| 模块 | 文件 | 作用 |
| --- | --- | --- |
| `utils.aver` | `src/modules/aver.hpp` | 断言设施 `aver::verify`：支持编译期常量求值与运行期校验，失败路径冷化 |
| `utils.primitives` | `src/modules/primitives.hpp` | 底层并发原语：双端无锁 MPMC 队列 `mpmc_queue`（`pop` FIFO / `pop_tail` LIFO 窃取）、基于它的 PMR 内存池 `mpmc_pool_resource`、跨平台 16 字节原子封装 `atomic16`（MSVC x64/ARM64 intrinsic、GCC `__sync`、AArch64 `__atomic`、`std::atomic_ref` 兜底）、队列后端与节点统计 `mpmc_stats` |
| `utils.concurrency` | `src/modules/concurrency.hpp` | 共享任务队列线程池 `thread_pool`（薄句柄 + 引用计数 `core`，任务闭包可安全持有 `shared_ptr<thread_pool>`；`thread_count` 直接使用 `common::Property<std::size_t&>` 响应式属性；自动向任务注入 `std::stop_token`，支持池级 `request_stop()` 与单任务 `enqueue_cancellable()` 协作取消；`enqueue` 返回 future（原 `submit`），`enqueue_detach` 仅接受返回 `void` 的任务（原 `post`/`enqueue`）且约束为 `requires void_task<F>`）；选择性再导出 `utils.primitives` 的 `atomic16` / `mpmc_queue` / `mpmc_pool_resource` |
| `utils.lazy` | `src/modules/lazy.hpp` | 基于 `thread_pool` 的惰性并行求值：`lazy_task`（堆上协程帧 + 内嵌单原子状态字 + 对称转移 `then` 链 + 异步 `co_await` / `start_on`）、`schedule_from` / `transfer` / `let_value` / `let_error` / `let_stopped`、`split` / `bulk`、`for_each` / `all` / `any` adaptor、`when_all` / `when_any` / `when_any_index`、`executor_traits` 自定义执行器抽象（`submit_work(std::move_only_function<void()>)`）、扁平 stop 传播与完成计数 |
| `utils.property` | `src/modules/property.hpp` | 跨线程响应式属性 `Property<T>`：订阅派发、生命周期令牌、帧合并与不可变快照跨线程读；引用视图 `Property<T&>` 与主模板一并导出（`thread_pool::thread_count` 直接使用），派发队列类型保留为模块内部实现 |
| `utils.console` | `src/modules/console.hpp` | 异步格式化控制台：`log` / `log_future` / `log_format` / `usage`、热队列批量打印、超预算溢写回放、可等待的协程日志句柄；打印 / 溢写 / 回放三个后台循环直接跑在 `common::thread_pool` 上，经注入的 `std::stop_token` 协作退出 |
| `utils.timer` | `src/modules/timer.hpp` | 线程级定时器 `ThreadTimer`：一次性超时与周期任务、统一句柄 `TimerHandle`、`clearTimeout` / `clearInterval` 区分类型、Windows 线程调优自动还原 |

模块依赖：`utils.aver ← utils.primitives ← utils.property ← utils.concurrency`；`utils.console` 依赖 `utils.property` / `utils.concurrency` / `utils.aver`，`utils.timer` 依赖 `utils.console`；`utils.lazy` 依赖 `utils.concurrency` 与 `utils.aver`。

导出面：`utils.primitives` 导出 `atomic16` / `mpmc_queue` / `mpmc_pool_resource` / `mpmc_stats`；`utils.concurrency` 只导出 `atomic16` / `mpmc_queue` / `mpmc_pool_resource`（自 `utils.primitives` 选择性再导出）与 `thread_pool`；`utils.property` 只导出 `Property`（含引用视图特化与比较运算符）；其余模块只导出上表列出的公开类型与函数。`thread_pool::thread_count` 直接是 `common::Property<std::size_t&>`——`utils.property` 需要 `mpmc_queue` / `atomic16`，因此底层原语下沉到 `utils.primitives`，避免 `utils.concurrency` 与 `utils.property` 形成模块循环依赖。`Test::<module>::run()` 是统一测试入口；压测程序作为 `utils.property` 的实现单元编译，以便访问内部测量点而不扩大对外导出面。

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
import utils.primitives;
import utils.concurrency;
import utils.lazy;
import utils.property;
import utils.console;
import utils.timer;
```

`src/utils.cmake` 负责：开启 `CMAKE_CXX_MODULE_STD`；把七个 `.hpp` 接口单元显式声明为 CXX 源并放入 `FILE_SET CXX_MODULES`；把 16 字节 CAS 的硬依赖（`MPMC_REQUIRE_LOCK_FREE`、x86-64 上的 `-mcx16`、AArch64 GCC 的 `atomic` 链接、MSVC `/utf-8` 与 `/DEFAULTLIB:msvcrt`）通过 `PUBLIC` / `INTERFACE` 传播给宿主，并在配置期拒绝 GCC 15 及以下（其模块 bug c++/118904 无法干净链接）。

环境要求：64 位目标（x86-64 / ARM64）、CMake 4.5+、C++23 模块支持（MSVC 19.52+、GCC 16+、Clang 21+ 均已实测）。GCC 必须用 16 及以上：GCC 15 的 `source_location::current()` 模块 bug（c++/118904）会留下未定义符号，无法干净链接。

### 已知编译器限制：GCC 16 的模块 CMI 读取失败

在 GCC 16 上构建本仓库时，**生产模块与全部 bench 均可编译运行，但 `modules_test` 会失败**：导入 `utils.lazy` 的测试单元报 `failed to read compiled module cluster …: Bad file data`，常伴随 `failed to load pendings for std::_Sp_counted_ptr_inplace<std::__future_base::_State_baseV2>`。触发点是 `Test::lazy` 段导出的 `std::future` 实例化把 `utils.lazy.gcm` 撑到约 28 MB（其余模块最大约 3 MB）；删除该测试段后 CMI 降到约 1.6 MB 且测试通过。

**根因更正**：这不是 CMI 体积膨胀本身，也不是先前怀疑的 PR c++/129229。已用自建 GCC 16（仅打 PR c++/129229 的两行 `>`→`>=` 补丁，trunk 提交 `140f0e42`）做对照验证——该补丁能修好 129229 官方最小复现，但**修不好本项目**。本项目症状属于 PR c++/125635 / 125144 一类：GCC modules 对「虚析构基类 + 带析构函数的模板」的簇流式化缺陷（`tt_data_member` 的 `set_overrun`，由 r15-98 的 vtable emission ABI 引入），其官方最小复现同样失败，原版与打补丁版均失败。

- PR c++/125635 / 125144 **至今没有上游修复提交**（gcc-mirror 全库搜索为 0，trunk `module.cc` 截至 2026-12-18 无相关提交），因此「等 GCC 16 正式版修复」的预期不成立。
- `-fno-module-lazy` 绕行同样失败（换一个 cluster 号仍报 `Bad file data`）。
- 本仓库已通过收窄导出面减小 CMI；若需运行 `modules_test`，请使用 **MSVC 19.52+ 或 Clang 21+**（均全绿）。该限制只影响 GCC 16 下的测试入口，不影响生产接口与 bench。

### 方式二：vcpkg 本地 registry

若已配置本地 registry（端口 `ports/cluster-utils` 导出 `utilsConfig.cmake`）：

```cmake
find_package(cluster-utils CONFIG REQUIRED)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE utils_modules)
```

`vcpkg.json` 添加 `"dependencies": ["utils"]`，`vcpkg-configuration.json` 指向对应 git registry，配置时传入 `-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake`。

## 线程池生命周期

`thread_pool` 采用「薄句柄 + 引用计数 `core`」结构，使用 `shared_ptr<thread_pool>` 时无需再手工避免“任务闭包持有池自身引用”的陷阱：

```cpp
auto pool = std::make_shared<common::thread_pool>(2);
auto fut = pool->enqueue([pool] {                 // 闭包直接捕获 shared_ptr 也安全
    return pool->enqueue([] { return 21; }).get() * 2;
});
pool.reset();                                    // 闭包持有最后一份引用也可放手
// fut.get() == 42；若最后一份 shared_ptr 在池自身 worker 上释放，句柄析构只发出
// 停止信号并立即返回，由最后退出的 worker 完成其余线程回收，不会自 join。
```

- 栈对象、静态池与 `thread_pool::current()`（`current() == &pool`）语义不变；`current()` 在句柄析构开始后返回 `nullptr`。
- 非 worker 线程释放最后一份引用时仍同步 `join`；在 worker 上释放时改为异步收尾（句柄析构立即返回，当前任务结束、worker 退出后由最后一个 worker 回收线程与 `core`）。
- 仅 1 个 worker 时，任务内同步等待嵌套任务仍需走 `common::for_each(...) | *raw_pool` 的 worker-assist 路径（否则是逻辑死锁）；此类热点闭包可用裸指针 `thread_pool*` 省一次引用计数。
- 机制与验证数据见 [docs/THREAD-POOL-LIFETIME-2026-12-19.pdf](docs/THREAD-POOL-LIFETIME-2026-12-19.pdf)（[HTML](docs/THREAD-POOL-LIFETIME-2026-12-19.html)）。

## 线程池协作取消

`shutdown(cancel_pending)` / `request_stop()` 只丢弃队列中未执行的任务，正在执行的任务必须协作退出。`thread_pool` 直接注入 `std::stop_token`：

```cpp
common::thread_pool pool(2);

// 1) 任务把 std::stop_token 作为首参（其余参数照常透传），自动注入池级令牌
auto fut = pool.enqueue([](std::stop_token st, int n) {
    while (!st.stop_requested()) { /* 分片工作... */ }
    return n;
}, 100);
pool.request_stop();      // 拒绝新任务、取消排队任务、触发所有在跑任务的 stop_token
fut.get();                // 协作退出后正常返回

// 2) 单任务取消：返回 future + cancel_handle，仅触发该任务的令牌
auto [f2, cancel] = pool.enqueue_cancellable([](std::stop_token st) {
    while (!st.stop_requested()) { /* ... */ }
    return 7;
});
cancel.request_stop();    // 其它任务不受影响；池级 request_stop()/shutdown() 也会联动触发
```

- 池级：`request_stop()`（不阻塞，配合 `wait_for_idle()` 等待任务结束）、`get_stop_token()`、`shutdown(cancel_pending)` 都会触发运行中任务的令牌；`shutdown(drain_pending)` 先等任务自然完成再停止。
- 单任务：`enqueue_cancellable()` 返回 `std::pair<std::future<R>, cancel_handle>`；`cancel_handle::request_stop()/stop_requested()/get_stop_token()` 只影响该任务，且与池级 `stop_token` 联动（回调随任务存活自动解绑）。
- 接口命名：`enqueue`（原 `submit`）返回 future；`enqueue_cancellable`（原 `submit_cancellable`）返回 future + 取消句柄；`enqueue_detach`（原 `post`/`enqueue`，避开 C++ 新标准预备关键字）投递无结果任务，以 `requires void_task<F>` 约束任务返回类型必须为 `void`（支持无参或 `std::stop_token` 首参形式），并同样注入池级令牌。
- 调度双路径：worker 在等待中被唤醒时先走 `pop_tail()` 窃取，活跃循环中走 `pop()` 推出；两条路径分别计入 `snapshot().stolen` 与 `snapshot().dequeued`，均有回归测试覆盖。
- 协作语义：已开始执行的任务感知令牌后自行退出并正常产出结果；仍在队列中就被 `request_stop()` / `shutdown(cancel_pending)` 取消的任务，其 future 报 `broken_promise`。

## 构建与测试

本仓库自身：

```bash
cmake -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
build/bin/modules_test
```

Windows 下也可用 `python tools/build.py [--config Release|RelWithDebInfo|Debug] [--asan] [--run <target>]`，它负责补齐 `vcvars64.bat`、Windows SDK 路径与 ninja 绝对路径，并保留 `/EHsc` 等 MSVC 默认编译选项；`--asan` 构建 AddressSanitizer 版本，`--run modules_test` 构建后直接运行测试。

可执行目标：

- `modules_test`：唯一测试入口，运行七个模块内置测试集（`Test::aver_test::run`、`primitives::run`、`property::run`、`concurrency::run`、`console::run`、`timer::run`、`lazy::run`），断言统一使用 `aver::verify`；各模块测试集位于对应 `src/modules/*.hpp` 末尾。
- `bench_core` / `bench_race` / `bench_cost` / `bench_probe`：property 性能基准与代价基线。
- `bench_components`：property / concurrency / console / timer 组件性能基准（不含 `aver::verify`）。

## 目录

| 路径 | 说明 |
| --- | --- |
| `src/modules/*.hpp` | 七个模块接口单元及内置测试集 |
| `src/utils.cmake` | 宿主可 `include()` 的模块构建入口 |
| `test/modules_test.cpp` | 统一测试入口 |
| `bench/` | 基准与探针程序 |
| `docs/` | 历史报告、性能分析与归档记录（见 [docs/HISTORY.md](docs/HISTORY.md)） |
| `results/` | 历史基准原始输出 |
| `tools/` | 构建辅助与跨编译器验证脚本 |

## 文档

- [docs/PERFORMANCE.md](docs/PERFORMANCE.md)：组件性能报告（排除 `aver::verify`）
- [docs/THREAD-POOL-LIFETIME-2026-12-19.pdf](docs/THREAD-POOL-LIFETIME-2026-12-19.pdf)：`thread_pool` 生命周期加固报告（自 join 根因、句柄/状态分离设计与验证）
- [docs/HISTORY.md](docs/HISTORY.md)：项目演进记录（R62 → R72）、性能调优过程与代价数据归档
- `docs/REPORT.html`、`docs/FIXES.html`、`docs/COST-R*.md`：性能报告与各阶段机制说明
