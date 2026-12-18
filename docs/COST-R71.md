# COST-R71 —— 队列升级为双端无锁 + 独立成 `utils.concurrency` 模块

> R71 做的是**结构与能力的搬迁**：把 `mpmc_test.cpp` 里的三件东西（`mpmc_queue` /
> `mpmc_pool_resource` / `thread_pool`）收进模块 `modules/utils.concurrency.cppm`，
> 用例与 `main` 留在 `bench/mpmc_test.cpp`；`utils.property` 删掉内联队列，改为
> `export import utils.concurrency;` 直接用它的 `mpmc_queue`。
> Property 的接口、语义与 12 项回归零改动。

## 1. 模块里现在有哪三件

全部导出在 `namespace common` 下（与 `utils.property` 同一命名空间；`utils.property`
又把它 `export import` 出去，所以 `import utils.property;` 的消费者也能直接看到）：

| 组件 | 位置 | 作用 |
| --- | --- | --- |
| `mpmc_queue<T>` | `utils.concurrency.cppm:138` | 双端无锁队列：`push` / `pop`（head 端 FIFO 推出）/ `pop_tail`（tail 端 LIFO 窃取） |
| `mpmc_pool_resource` | `utils.concurrency.cppm:906` | 基于 `mpmc_queue` 的 PMR 内存池（继承 `std::pmr::unsynchronized_pool_resource`，28 档 size class，32 块一批） |
| `thread_pool` | `utils.concurrency.cppm:1157` | 单共享任务队列（`mpmc_queue`）+ 推出/窃取双调度路径；`counting_semaphore` + `atomic::wait/notify`，无 mutex/condition_variable |
| `thread_pool_detail::task` | `utils.concurrency.cppm:1035` | 64 B SBO 的 move-only 类型擦除任务 |
| `pop_chunk` / `pop_all` | `utils.concurrency.cppm:879/889` | 批量出队辅助 |
| `mpmc_stats` / hooks | `utils.concurrency.cppm:70` 起 | 节点存活/创建计数、`atomic_backend()`、测试缝 hook |

用例同样三组齐全（`bench/mpmc_test.cpp`）：**队列 10 + 内存池 7 + 线程池 10 = 27**。

## 2. 队列相对 R70 的算法变化

R70 那版是单端 Williams 队列（只有 `pop()`）。R71 接入的是双端版本：

- **`pop_tail()`**：从 tail 端取最新元素；偷到后把前驱节点原地改造成新的 tail 哨兵、
  旧哨兵退役回收 —— 不产生尾端墓碑，LIFO 场景下 live 节点数不随操作次数增长
  （用例 `test_queue_pop_tail_no_tombstone_growth` 钉住 2 万轮 push+pop_tail）。
- **槽位状态机七态**：`empty / writing / filled / linking / taken_head / taken_tail / retiring`；
  `push` 新增「独占 `linking` 段」：先抢 `filled → linking`，再链接后继并推进 tail，最后恢复
  `filled`；并发 `push`/`pop` 会帮忙或退让。
- **`counted_node_ptr` 带 32 位 `tag`**（4B `external_count` + 4B `tag` + 8B `ptr` = 16B）：
  每次槽替换 `tag + 1`，识别 tail 槽因 `pop_tail` 改造前驱而出现的 `P → T → P` 指针 ABA。
- **`node_counter` 扩为 56 + 8 bit**：双端队列里多个生产者可并发登记 `prev` 引用，
  原来的 2 bit `external_counters`（最多 3 个槽引用）会溢出。
- **引用计数只经 RAII 守卫**：`node_pin`（槽位 pin）与 `slot_lease`（`prev` 槽精确 pin），
  退出时**原位**把 `external_count` 减回去，不残留 pin token（空队列反复 poll 不会让计数漂移）。
- **`pop()` 语义**：返回 `nullptr` 当且仅当真空（`head == tail` 且槽为 `empty`）；
  队首处于 `writing / filled 但 tail 未推进 / taken_tail / retiring` 时自旋等待
  （先 `pause`，每 1024 次让出）。`pop_tail()` 对在途状态**不等待**，立刻返回 `nullptr`。
- **新增测试缝**：`mpmc_set_push_hook`（复现 ABA）与 `mpmc_set_slot_hooks`（在 `writing` 与
  `filled` 两个窗口注入），生产路径默认 `nullptr`，只有一个 relaxed load。

**未变的**就是 R70 冻结的那部分：16 字节 CAS 三条通道（MSVC intrinsic / GCC `__sync` /
Clang `std::atomic`）、`is_lock_free()` 编译期常量、`MPMC_REQUIRE_LOCK_FREE` 开关、
`mpmc_stats::atomic_backend()` 与 `uses_lock_free_intrinsic` 诊断量，全部原样保留。

## 3. 迁移改了什么

| 文件 | 改动 |
| --- | --- |
| `modules/utils.concurrency.cppm` | 新增：`export module utils.concurrency; export import std;`，库代码全部放在 `export namespace common` 下（用 `[queue-section:begin/end]` 标出队列段边界） |
| `bench/mpmc_test.cpp` | 新增：原 `mpmc_test.cpp` 的 27 个用例 + `main`（`main` 只能留在普通 TU，模块接口单元写不了 `main`）；改用 `import std; import utils.concurrency;` |
| `modules/utils.property.cppm` | 删除内联队列约 460 行（`queue_detail` / `mpmc_stats` / `mpmc_queue` / `pop_chunk` / `static_assert`）与全局片段的 `_InterlockedCompareExchange128` 声明；改为 `export import utils.concurrency;`。`blockcache` 里的 `mpmc_queue<BlockBatch>` 自动解析到新模块的同名类型 |
| `CMakeLists.txt` | `utils_modules` 增加 `utils.concurrency.cppm`；新增 `mpmc_test` 目标 |
| `tools/verify_queue_backends.py` | 抽取源改为 `modules/utils.concurrency.cppm`，按显式 `[queue-section:begin/end]` 边界抠出队列段（只验 CAS 后端，不连带内存池/线程池） |

## 4. 验证

| 项 | 结果 |
| --- | --- |
| `mpmc_test`（队列 10 + 内存池 7 + 线程池 10） | 全部通过；`16B CAS backend: MSVC intrinsic (lock cmpxchg16b) (lock_free=yes)`；结束 `live=0` |
| `check`（Property 12 项 65 断言） | 全部通过 |
| `verify_queue_backends.py`（WSL：g++-15 / g++-16 / clang++-21） | 12 个用例全绿：`+mcx16` 时 `cmpxchg16b` 内联（38~45 条）、无 libatomic 引用；默认退化在编译期或链接期显形；`MPMC_REQUIRE_LOCK_FREE` 如期拦截 |
| ASan（`build-asan-vs144`，`mpmc_test` + `check`） | 两者 rc=0：`ALL TESTS PASSED` / `全部通过`，无 ASan 报告 |

原始输出：

- `results/msvc/r71-mpmc_test.txt` / `r71-mpmc_test-asan.txt`
- `results/msvc/r71-check.txt` / `r71-check-asan.txt`
- `results/msvc/r71-queue-backends.txt`

## 5. 边界与注意事项

- **本机工具集临时缺 cl.exe**：`14.52.37025/bin/Hostx64/x64` 只剩 14 个文件（缺 `cl.exe`），
  本次用 `VCToolsVersion=14.44.35207` 构建到 `build-vs144` / `build-asan-vs144`；源代码与
  构建脚本未因此改动。工具集恢复后 `python tools/build.py` 照旧。
- 内存序仍然只在 x86-64（TSO）上验证过 —— 双端新增的 `prev` 计数、`tag` ABA 与 `slot_lease`
  同样没有 TSan / ARM64 实测，换平台前仍应先跑 `race_snapshot` 与 `mpmc_test` 并补 TSan。
- `mpmc_queue` 现在是双端算法（比 R70 单端多 `prev` 槽与 tag），单个节点的原子读更多；
  R70 的微基准（`bench_cost` 的队列项）不需要重测，因为它走的是 `blockcache` 的批接口，
  但 `bench_cost` 的 `churn512` / `Post` 数据是 R69 的旧值，若要更新需重跑记录。
