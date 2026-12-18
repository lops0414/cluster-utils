# utils —— C++23 Module Utility Family: Stress Testing, Fixes, Cost Recovery

[中文](README.md) | **English**

`Property<T>` bundles value storage, subscription dispatch, cross-thread
synchronization, and frame coalescing into a single template. This repository
contains the full history of its **stress test → fix → re-optimization** chain:
source code, benchmarks, raw outputs, and reports.

## Layout

| Path | What it is |
| --- | --- |
| `src/modules/utils.aver.hpp` | Module interface unit `utils.aver` (assertion facility with cold failure path) |
| `src/modules/utils.concurrency.hpp` | Module interface unit `utils.concurrency` (R71: two-ended lock-free `mpmc_queue` + `mpmc_pool_resource` + `thread_pool`) |
| `src/modules/utils.property.hpp` | Module interface unit `utils.property` (R70, current implementation; since R71 its queue comes from `utils.concurrency`) |
| `src/modules/utils.console.hpp` | Module interface unit `utils.console` (R72: async console; config via `utils.property`, queue via `utils.concurrency`'s `mpmc_queue`) |
| `src/modules/utils.timer.hpp` | Module interface unit `utils.timer` (thread-level timer: timeout/interval tasks, handle cancellation; Windows thread tuning is an RAII guard that restores state) |
| `src/utils.cmake` | Entry point other projects can `include()` directly: creates the `utils_modules` target and propagates required options (`MPMC_REQUIRE_LOCK_FREE` / `-mcx16` / `/utf-8`, etc.) to the host |
| `test/modules_test.cpp` | The only test entry: `main` that runs the built-in test suites of all five modules (`Test::<module>::run()`) located at the end of each `src/modules/*.hpp`; all assertions use `aver::verify` |
| `bench/bench_core.cpp` | Construct / read / write / subscribe / batch / dead slots |
| `bench/bench_race.cpp` | Concurrent read scaling / read failure rate / write contention / frame commit |
| `bench/bench_cost.cpp` | **Costs only**: the 9 regressions paid for correctness in R63 |
| `bench/bench_probe.cpp` | Primitive probe: allocation / atomic / callback unit costs |
| `bench/bench_util.hpp` | Timing / tables / anti-optimization helpers |
| `docs/REPORT.html` | Benchmark report: what it does and the real cost of each design choice |
| `docs/COST-R64.md` / `COST-R66.md` / `COST-R67.md` / `COST-R68.md` / `COST-R69.md` / `COST-R70.md` / `COST-R71.md` / `COST-R72.md` | Mechanism notes for cost recovery (R64–R69), three-platform queue backends (R70), two-ended queue + module split (R71), and `utils.console` integration (R72) |
| `docs/FIXES.html` | Fix report: 10 fixes, 9 regressions, unchanged interface |
| `results/before/` | Raw R62 output from the g++ 13 container |
| `results/after/` | Raw R63 output from the g++ 13 container |
| `results/msvc/` | Per-stage outputs captured on **this machine** (MSVC 19.52) |
| `results/README.md` | Which of the 18 same-named outputs is the newer one (by content) |

## Build: CMake 4.5 + C++23 modules + MSVC

The container setup uses `g++ 13 / -std=c++23 / five g++ commands`, and because
there was no `std` module implementation at that time, module declarations were
replaced with `#include` header versions. This machine is different: it has
MSVC 19.52 and CMake 4.5, so real modules are used — `import std;` +
`export module utils.property;`.

```bash
python tools/build.py                # configure + build into build/bin
python tools/build.py --run check    # build and run a program
python tools/build.py --config RelWithDebInfo
```

Three awkward details `tools/build.py` handles (they bite in a bare terminal):

1. Invokes `vcvars64.bat` to bring the MSVC environment into the current process.
2. The script locates the Windows SDK through the registry; when `reg.exe` is
   blocked by security policy it fails silently and `rc.exe` / `kernel32.lib`
   cannot be found — this script fills INCLUDE/LIB/PATH manually via `LAB_SDK`.
3. VS's bundled `ninja.exe` is not on the vcvars PATH, so its absolute path is
   passed to CMake.

Module packaging lives in `src/utils.cmake`; this repository's `CMakeLists.txt`
`include()`s it directly, and other projects can do the same:

```cmake
# In your CMakeLists.txt (before add_executable / add_library)
include(path/to/utils/src/utils.cmake)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE utils_modules)
```

Then in `main.cpp`, `import utils.aver; import utils.concurrency;
import utils.property; import utils.console; import utils.timer;` is all you
need. `src/utils.cmake` is responsible for:

- Setting `CMAKE_CXX_MODULE_STD ON`, explicitly marking the five `.hpp` files as
  `LANGUAGE CXX`, and putting them into `FILE_SET CXX_MODULES` (the default
  extension table treats `.hpp` as a header and will not compile it);
- Propagating the 16-byte CAS hard requirements to the host as `PUBLIC` /
  `INTERFACE` options: `MPMC_REQUIRE_LOCK_FREE` (a fallback becomes a compile
  error), `-mcx16` on GCC/Clang x86-64, `/utf-8` on MSVC, plus
  `INTERFACE /DEFAULTLIB:msvcrt`.

## Running

```bash
build/bin/modules_test # only test entry: built-in suites of all five modules (Test::aver_test/concurrency/property/console/timer::run)
build/bin/bench_cost   # cost baseline (size / write / read / subscribe / churn / construct / queue)
build/bin/bench_core   # full-interface benchmark
build/bin/bench_race   # concurrency benchmark (spawns threads, ~5 s)
build/bin/bench_probe  # primitive probe
```

The old `check` / `race_snapshot` / `mpmc_test` / `console_test` / `timer_test`
and earlier `archive/` history have been moved to the separate `archive` branch
and are no longer in `master`; retrieve them with
`git show archive:archive/tests/check.cpp` or
`git checkout archive -- archive/`. Their assertions have been folded into the
`Test::<module>` suites at the end of each module.

## Three Most Important Findings (from g++ 13 container data)

1. **Cross-thread reads used to return the default value.** In R62,
   `PeekCopy()` returned `T{}` (empty string) 78%–99.95% of the time under
   heavy writes, not the "last snapshot" promised by the comments. Publishing
   immutable snapshots in R63 reduced this to zero.
2. **`Get()` was not free.** Of 4.9 ns, 4.5 ns came from `aver::verify`
   inlining the entire `std::cerr` failure path (347 B). Splitting it into
   `[[cold, noinline]]` brought it to 0.54 ns.
3. **Subscription slots were never reclaimed.** After 512 register/unregister
   cycles, a normal assignment went from 30 ns to 1133 ns (38×) and never
   recovered without restarting. R63 removes the slot on disconnect; after 512
   churn cycles it matches the clean state.

## Current Cost List

R63 traded size and one allocation for the three properties above, at the cost
of 9 regressions; item-by-item numbers are in `docs/FIXES.html` section 02 and
the output of `bench/bench_cost.cpp`.

**R64 already recovers most of that cost** (MSVC before/after on this machine):

| | R63 | R64 | R66 | R67 | R68 | R69 |
| --- | --- | --- | --- | --- | --- | --- |
| `sizeof(Property<int>)` | 80 B | **56 B** | 56 B | 56 B | 56 B | 56 B |
| `sizeof(Property<wstring>)` | — | — | 96 B | **88 B** | 88 B | 96 B |
| Same-value write wstring (UI hot path) | 41.5 ns | 4.2 ns | 4.1 ns | 3.9 ns | 4.1 ns | **4.1 ns** |
| Different-value write wstring (publish snapshot) | 104 ns | 77.9 ns | 60.0 ns | 45.2 ns | **44.3 ns** | 58.4 ns |
| Different-value write wstring, 1 subscriber | — | — | — | 91.8 ns | **69.7 ns** | 87.8 ns |
| Different-value write wstring, 8 subscribers | — | — | — | 114.5 ns | **87.3 ns** | 109.7 ns |
| Cross-thread read wstring: `PeekCopy` | 43.7 ns | — | 42.9 ns | 38.4 ns | **39.2 ns** | 47.0 ns |
| Cross-thread read wstring: `PeekLease` (zero-copy) | — | — | — | 13.5 ns | **11.5 ns** | 15.7 ns |
| 1-subscriber dispatch (int, immediate) | 38.2 ns | 14.5 ns | 14.3 ns | 14.3 ns | 14.3 ns | **14.6 ns** |
| Dispatch after churn=512 | 38.6 ns | 16.3 ns | 13.8 ns | 14.2 ns | 14.4 ns | **14.3 ns** |
| `Property<int>(0, onDirty)` | 50.0 ns | 17.5 ns | 17.2 ns | 16.4 ns | 17.1 ns | **16.9 ns** |
| Register 1 subscriber | — | — | 260 ns | 162 ns | 166.7 ns | **165.6 ns** |
| Register 8 subscribers | 3555 ns | 2464 ns | 1542 ns | 1298 ns | **867 ns** | 922 ns |
| Register 16 subscribers | — | — | — | 3456 ns | **1715 ns** | 1788 ns |
| Register 1 + unregister 1 | — | — | 293 ns | 146 ns | **145.9 ns** | 166.8 ns |
| Group R1: 1 writer 1 reader reads/sec | — | — | — | — | **8.02 M** | 4.68 M |

For mechanisms, why they are safe, and which items were **deliberately not
recovered**, see `docs/COST-R64.md`, `COST-R66.md`, `COST-R67.md`,
`COST-R68.md`, and `COST-R69.md`.
R66 replaces control-block memory with "per-thread cache + lock-free MPMC queue
+ one `operator new`": blocks belong to no thread and anyone can reclaim them;
the return point is still the instant the refcount hits zero.
R67 moves the refcount into the snapshot node, switches the reader to borrowing
(`PeekLease`, zero-copy), and eliminates four heap allocations on the
registration path; the trade-off is that snapshot nodes must be
"type-stable" (memory never returned).
R68 changes disconnect from "rebuild the whole table each time" to "tombstone +
compact when enough accumulate" (amortized O(1)), and lets dispatch borrow the
current snapshot instead of copying `T`.
R69 reverts R67's "type-stable" property: node counting returns to the
`shared_ptr` control block, so zero refcount can truly `delete`; pool pressure
is returned immediately and thread exit destroys them. The cost is that the
reader goes from 1 atomic to 2 — lease +36%, different-value write +32%, 1
writer 8 readers throughput −42%. **"Write shared state only once on the read
side" and "nodes can be destroyed" cannot both hold on x64**; R69 chose the
latter.

**R69 is the closing version of this branch** (acceptance rationale and
remaining boundaries in `docs/COST-R69.md` sections 8 and 9): all memory has an
owner, reclamation is still at the instant refcount hits zero, and the public
interface has been unchanged since R63. The only thing not "complete" is that
**memory ordering has only been verified on x86-64** — changing platforms
requires rerunning `race_snapshot` and adding TSan / ARM64 tests.

R70 leaves the algorithm unchanged and aligns the 16-byte CAS of the lock-free
MPMC queue with all three major toolchains: MSVC uses
`_InterlockedCompareExchange128`, GCC uses `__sync` (`std::atomic` falls onto
libatomic's locked table and `-mcx16` does not prevent that), and Clang uses
`std::atomic` (inlines `cmpxchg16b` with `-mcx16` or above). `is_lock_free()` is
now a compile-time constant, and the first line of `check` prints the actual
backend; defining `MPMC_REQUIRE_LOCK_FREE` turns a fallback into a compile
error. See `docs/COST-R70.md` for mechanism and verification;
`tools/verify_queue_backends.py` verifies across compilers. Tested on WSL with
g++ 15.2 / 16.0-trunk and clang 21.1: with `-mcx16`, all three backends inline a
single `cmpxchg16b` (25 / 26 / 16 occurrences); without it, degradation shows
up at compile or link time. Raw data is in `results/msvc/`.

R71 folds `mpmc_test.cpp` into module `utils.concurrency`: `mpmc_queue` is
upgraded to a **two-ended lock-free** queue (`pop` from head + `pop_tail` steal
from tail, seven-state slot machine, `tag` ABA detection, `node_pin` /
`slot_lease` returning pins in place). The same module also exports
**`mpmc_pool_resource`** (a PMR memory pool built on `mpmc_queue`) and
**`thread_pool`** (single shared task queue with push/steal dual scheduling,
`counting_semaphore` + `atomic::wait/notify`). Tests and `main` were split into
`bench/mpmc_test.cpp` (27 cases all green); `utils.property.hpp` drops its
inline queue and uses `export import utils.concurrency;`. See
`docs/COST-R71.md`, raw output in `results/msvc/r71-*.txt`.

R72 integrates the single-file console as module `utils.console`
(`src/modules/utils.console.hpp`, added to the `utils_modules` file set): the
embedded old single-ended `mpmc_queue` and `mpmc_stats` are removed; `hot_queue`
/ `replay_queue` now use `utils.concurrency`'s `common::mpmc_queue` (including
`pop_chunk` / `pop_all` via `common::`); the seven configuration properties move
from ad-hoc getter/setter `Property` to `utils.property`'s
`common::Property<T&>` view (the value form has no getter/setter constructor).
Exported surface: `console` / `log` / `log_future` / `log_format` / `usage` /
`unit` / `AsStream` / `async_print`. Smoke tests `bench/console_test.cpp` (17
assertions green); `check` and `mpmc_test` show no regressions; ASan is clean.
See `docs/COST-R72.md`, raw output in `results/msvc/r72-*.txt`.

## vcpkg Distribution (local registry)

vcpkg is installed at `D:/vcpkg`; this project's port lives in the separate
local registry repository `D:/vcpkg-registry` (`ports/utils`, version `0.1.0`,
using `vcpkg_from_git` to fetch commit `987d04d` of `D:/utils` and install
`src/utils.cmake` + `src/modules/*.hpp` into `include/utils/`, along with
`utilsConfig.cmake` and `usage`).

Out-of-the-box consumption needs three files: `vcpkg.json` declaring
`"dependencies": ["utils"]`, `vcpkg-configuration.json` pointing at this
registry (`kind: git`, `repository: file:///D:/vcpkg-registry`, baseline = the
registry HEAD), and in `CMakeLists.txt`:

```cmake
find_package(utils CONFIG REQUIRED)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE utils_modules)
```

Configure with `-DCMAKE_TOOLCHAIN_FILE=D:/vcpkg/scripts/buildsystems/vcpkg.cmake`;
then `main.cpp` can directly `import utils.aver; ... import utils.timer;`.
Options such as `/utf-8`, `MPMC_REQUIRE_LOCK_FREE`, `-mcx16`, and `msvcrt` on
`utils_modules` propagate to the host automatically. After updating source,
bump the `ports/utils` version and the `REF` in `portfile.cmake`, update
`versions/`, and update the downstream `vcpkg-configuration.json` baseline.
