# cluster-utils — C++23 Module Utility Library

[中文](README.md) | **English**

A zero-dependency family of C++23 infrastructure modules: async console, cross-thread reactive properties, lock-free concurrent containers, thread-level timers, coroutine-based lazy parallel evaluation, and an assertion facility. The seven module interface units are all named `utils.*` and are packaged via CMake so host projects can `import` them directly.

## Modules

| Module | File | Purpose |
| --- | --- | --- |
| `utils.aver` | `src/modules/aver.hpp` | Assertion facility `aver::verify`: compile-time and runtime checks, with a cold failure path |
| `utils.primitives` | `src/modules/primitives.hpp` | Low-level concurrency primitives: two-ended lock-free MPMC queue `mpmc_queue` (`pop` FIFO / `pop_tail` LIFO steal), PMR memory pool `mpmc_pool_resource` built on it, cross-platform 16-byte atomic wrapper `atomic16` (MSVC x64/ARM64 intrinsic, GCC `__sync`, AArch64 `__atomic`, `std::atomic_ref` fallback), and queue backend/node stats `mpmc_stats` |
| `utils.concurrency` | `src/modules/concurrency.hpp` | Shared-queue `thread_pool` (thin handle + ref-counted `core`; safe for task closures to hold `shared_ptr<thread_pool>`; `thread_count` is a `common::Property<std::size_t&>` reactive property; `enqueue` returns a future (formerly `submit`) while `enqueue_detach` accepts only `void`-returning tasks (formerly `post`/`enqueue`) via `requires void_task<F>`; injects `std::stop_token` into tasks, with pool-wide `request_stop()` and per-task `enqueue_cancellable()` cooperative cancellation); selectively re-exports `atomic16` / `mpmc_queue` / `mpmc_pool_resource` from `utils.primitives` |
| `utils.lazy` | `src/modules/lazy.hpp` | Lazy parallel evaluation on `thread_pool`: `lazy_task` (heap coroutine frames + embedded single-atomic state word + symmetric-transfer `then` chains + async `co_await` / `start_on`), `schedule_from` / `transfer` / `let_value` / `let_error` / `let_stopped`, `split` / `bulk`, `for_each` / `all` / `any` adaptors, `when_all` / `when_any` / `when_any_index`, `executor_traits` executor abstraction (`submit_work(std::move_only_function<void()>)`), flat stop propagation and completion counters |
| `utils.property` | `src/modules/property.hpp` | Cross-thread reactive property `Property<T>`: subscription dispatch, lifetime tokens, frame coalescing, immutable-snapshot cross-thread reads; the reference view `Property<T&>` is exported together with the primary template (used directly by `thread_pool::thread_count`), while dispatch-queue types remain module-internal |
| `utils.console` | `src/modules/console.hpp` | Async formatted console: `log` / `log_future` / `log_format` / `usage`, batch printing from a hot queue, over-budget spill and replay, awaitable coroutine log handles; the print / spill / replay loops run on `common::thread_pool` and exit cooperatively via injected `std::stop_token` |
| `utils.timer` | `src/modules/timer.hpp` | Thread-level timer `ThreadTimer`: one-shot timeout and interval tasks, unified `TimerHandle`, type-checked `clearTimeout` / `clearInterval`, restored-by-RAII Windows thread tuning |

Dependency chain: `utils.aver ← utils.primitives ← utils.property ← utils.concurrency`; `utils.console` depends on `utils.property` / `utils.concurrency` / `utils.aver`, `utils.timer` depends on `utils.console`, and `utils.lazy` depends on `utils.concurrency` and `utils.aver`.

Export surface: `utils.primitives` exports `atomic16` / `mpmc_queue` / `mpmc_pool_resource` / `mpmc_stats`; `utils.concurrency` exports only `atomic16` / `mpmc_queue` / `mpmc_pool_resource` (selectively re-exported from `utils.primitives`) and `thread_pool`; `utils.property` exports only `Property` (including the reference-view specialization and comparison operators); other modules export only the public types and functions listed above. `thread_pool::thread_count` is directly a `common::Property<std::size_t&>` — because `utils.property` needs `mpmc_queue` / `atomic16`, the low-level primitives live in `utils.primitives` so that `utils.concurrency` and `utils.property` never form a module dependency cycle. `Test::<module>::run()` is the unified test entry point, while the benchmarks compile as implementation units of `utils.property` so they can reach internal measurement points without widening the public export surface.

## Quick Start

### Option 1: include directly (recommended)

In your `CMakeLists.txt`, before `add_executable` / `add_library`:

```cmake
include(path/to/utils/src/utils.cmake)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE utils_modules)
```

Then in `main.cpp`:

```cpp
import utils.aver;
import utils.primitives;
import utils.concurrency;
import utils.lazy;
import utils.property;
import utils.console;
import utils.timer;
```

`src/utils.cmake` enables `CMAKE_CXX_MODULE_STD`, marks the seven `.hpp` interface units as CXX sources inside `FILE_SET CXX_MODULES`, propagates the 16-byte CAS hard requirements (`MPMC_REQUIRE_LOCK_FREE`, `-mcx16` on x86-64, `atomic` link on AArch64 GCC, MSVC `/utf-8` and `/DEFAULTLIB:msvcrt`) to the host via `PUBLIC` / `INTERFACE`, and rejects GCC 15 or older at configure time (its module bug c++/118904 cannot link cleanly).

Requirements: 64-bit target (x86-64 / ARM64), CMake 4.5+, C++23 module support (tested with MSVC 19.52+, GCC 16+, Clang 21+). GCC 16+ is mandatory: GCC 15's module `source_location::current()` bug (c++/118904) leaves undefined symbols and cannot link cleanly.

### Known compiler limitation: GCC 16 module CMI read failure

When building this repository with GCC 16, **all production modules and every bench target compile and run, but `modules_test` fails**: the translation unit importing `utils.lazy` reports `failed to read compiled module cluster …: Bad file data`, often followed by `failed to load pendings for std::_Sp_counted_ptr_inplace<std::__future_base::_State_baseV2>`. The trigger is the `std::future` instantiations exported by the `Test::lazy` section, which inflate `utils.lazy.gcm` to about 28 MB (every other module is at most ~3 MB); removing that test section shrinks the CMI to ~1.6 MB and the test passes.

**Root cause correction**: this is not CMI bloat by itself, nor the previously suspected PR c++/129229. A controlled check with a self-built GCC 16 carrying only the PR c++/129229 two-line `>`→`>=` patch (trunk commit `140f0e42`) showed that the patch fixes 129229's own minimal reproducer but **does not fix this project**. The symptom here belongs to the PR c++/125635 / 125144 class: a GCC modules cluster-streaming defect for "virtual-destructor base classes plus templates with destructors" (`set_overrun` on `tt_data_member`, introduced by the r15-98 vtable-emission ABI); its own minimal reproducer fails identically on both the stock and patched compilers.

- PR c++/125635 / 125144 have **no upstream fix to date** (zero matching commits in the gcc-mirror search; trunk `module.cc` has no related commit through 2026-12-18), so "wait for a GCC 16 release fix" will not help.
- The `-fno-module-lazy` workaround also fails (a different cluster number, same `Bad file data`).
- This repository has already narrowed its export surface to reduce the CMI; to run `modules_test`, use **MSVC 19.52+ or Clang 21+** (both fully green). The limitation affects only the test entry under GCC 16, not the production interfaces or benches.

### Option 2: vcpkg local registry

With the local registry configured (port `ports/cluster-utils` exports `utilsConfig.cmake`):

```cmake
find_package(cluster-utils CONFIG REQUIRED)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE utils_modules)
```

Add `"dependencies": ["utils"]` to `vcpkg.json`, point `vcpkg-configuration.json` at the git registry, and configure with `-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake`.

## thread_pool Lifetime

`thread_pool` separates a thin handle from a reference-counted `core`. With `shared_ptr<thread_pool>` you no longer need to hand-manage the pool's lifetime inside task closures:

```cpp
auto pool = std::make_shared<common::thread_pool>(2);
auto fut = pool->enqueue([pool] {                 // capturing shared_ptr in the closure is safe
    return pool->enqueue([] { return 21; }).get() * 2;
});
pool.reset();                                    // the closure may now hold the last reference
// fut.get() == 42; if the last shared_ptr is released on one of the pool's own workers,
// ~thread_pool() only signals stop and returns; the last exiting worker reclaims the rest.
```

- Stack pools, static pools and `thread_pool::current()` (`current() == &pool`) are unchanged; `current()` returns `nullptr` once handle destruction begins.
- Releasing the last reference on a non-worker thread still joins synchronously; releasing it on a worker switches to asynchronous reclamation (the handle destructor returns immediately and the last exiting worker joins the others and frees `core`).
- With a single worker, synchronously waiting for a nested task inside a task still needs the worker-assist path `common::for_each(...) | *raw_pool` (otherwise it is a logical deadlock); hot closures may capture a raw `thread_pool*` to save one reference-count pair.
- Mechanism and verification: [docs/THREAD-POOL-LIFETIME-2026-12-19.pdf](docs/THREAD-POOL-LIFETIME-2026-12-19.pdf) ([HTML](docs/THREAD-POOL-LIFETIME-2026-12-19.html), Chinese).

## Cooperative Cancellation in thread_pool

`shutdown(cancel_pending)` / `request_stop()` only drop queued tasks; a running task must exit cooperatively. `thread_pool` injects a real `std::stop_token`:

```cpp
common::thread_pool pool(2);

// 1) Task takes std::stop_token as its first parameter (other parameters pass through)
auto fut = pool.enqueue([](std::stop_token st, int n) {
    while (!st.stop_requested()) { /* chunked work... */ }
    return n;
}, 100);
pool.request_stop();      // reject new tasks, cancel queued ones, trigger stop_token of running tasks
fut.get();                // returns normally after cooperative exit

// 2) Per-task cancellation: returns future + cancel_handle, triggers only that task
auto [f2, cancel] = pool.enqueue_cancellable([](std::stop_token st) {
    while (!st.stop_requested()) { /* ... */ }
    return 7;
});
cancel.request_stop();    // other tasks are unaffected; pool request_stop()/shutdown() also propagates
```

- Pool-wide: `request_stop()` (non-blocking; pair with `wait_for_idle()`), `get_stop_token()` and `shutdown(cancel_pending)` all trigger running tasks' tokens; `shutdown(drain_pending)` waits for natural completion first.
- Per-task: `enqueue_cancellable()` returns `std::pair<std::future<R>, cancel_handle>`; `cancel_handle::request_stop()/stop_requested()/get_stop_token()` only affects that task and is linked to the pool-level `stop_token` (the link auto-unbinds when the task finishes).
- Naming: `enqueue` (formerly `submit`) returns a future; `enqueue_cancellable` (formerly `submit_cancellable`) returns a future plus a cancel handle; `enqueue_detach` (formerly `post`/`enqueue`, avoiding the reserved upcoming C++ keyword) posts a void-result task, constrained by `requires void_task<F>` so the task must return `void` (both plain and `std::stop_token`-first forms), and injects the pool-level token as well.
- Dual scheduling paths: a worker waking from wait first steals via `pop_tail()`, while the active loop dequeues via `pop()`; the two paths are accounted in `snapshot().stolen` and `snapshot().dequeued`, and both are covered by regression tests.
- Cooperative semantics: a task that has started observes the token and exits with a normal result; a task cancelled while still queued by `request_stop()` / `shutdown(cancel_pending)` reports `broken_promise` on its future.

## Build and Test

In this repository:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
build/bin/modules_test
```

On Windows, `python tools/build.py [--config Release|RelWithDebInfo|Debug] [--asan] [--run <target>]` wraps `vcvars64.bat`, Windows SDK paths, and the absolute ninja path while preserving MSVC default flags such as `/EHsc`; `--asan` builds the AddressSanitizer variant, and `--run modules_test` runs the tests right after building.

Targets:

- `modules_test`: the only test entry; runs the built-in suites of all seven modules (`Test::aver_test::run`, `primitives::run`, `property::run`, `concurrency::run`, `console::run`, `timer::run`, `lazy::run`). Assertions use `aver::verify`; each suite lives at the end of its `src/modules/*.hpp`.
- `bench_core` / `bench_race` / `bench_cost` / `bench_probe`: property benchmarks and cost baselines.
- `bench_components`: component benchmark for property / concurrency / console / timer (excluding `aver::verify`).

## Layout

| Path | Description |
| --- | --- |
| `src/modules/*.hpp` | Seven module interface units with built-in test suites |
| `src/utils.cmake` | Host-includable module build entry |
| `test/modules_test.cpp` | Unified test entry |
| `bench/` | Benchmark and probe programs |
| `docs/` | Historical reports, performance analyses, archived records (see [docs/HISTORY.md](docs/HISTORY.md)) |
| `results/` | Raw historical benchmark outputs |
| `tools/` | Build helpers and cross-compiler verification scripts |

## Documentation

- [docs/PERFORMANCE.md](docs/PERFORMANCE.md): component performance report excluding `aver::verify` (Chinese)
- [docs/THREAD-POOL-LIFETIME-2026-12-19.pdf](docs/THREAD-POOL-LIFETIME-2026-12-19.pdf): `thread_pool` lifetime hardening report — self-join root cause, handle/core split, verification (Chinese)
- [docs/HISTORY.md](docs/HISTORY.md): evolution record (R62 → R72), optimization history, and archived cost data (Chinese)
- `docs/REPORT.html`, `docs/FIXES.html`, `docs/COST-R*.md`: benchmark reports and per-stage mechanism notes
