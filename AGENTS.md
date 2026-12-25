# cluster-utils 开发规则

## 不要重复造轮子

- 模块里已有的类型、设施必须直接复用，禁止在其它模块另造功能重叠的副本：例如 `thread_pool::thread_count` 必须直接使用 `common::Property<std::size_t&>`，不得再造 `thread_count_view` 之类的自定义视图。
- 后台线程/工作循环一律基于 `async::thread_pool`（任务可接受注入的 `std::stop_token` 协作退出），不得自造线程组、退出闩或自管 `std::thread`（如 `console` 曾用的 `last_puller` 已删除并迁移到 `thread_pool`）。
- 需要底层能力（`mpmc_queue`、`atomic16`、`Property` 等）时直接 `import` 提供该能力的模块；缺能力就扩展原模块，而不是复制实现。
- 发现重复轮子时先收敛为唯一实现，再迁移全部调用点，最后删除旧副本。

## 注释规范

- 实体说明（类型、成员、函数、枚举、测试入口）统一写 `// @brief 单行简短描述`：`@brief` 必须单行、简短、直接说明职责，禁止换行续写或把长段实现细节塞进 `@brief`。
- 需要补充设计原因、约束或平台差异时，在 `@brief` 之后或就近代码处另起普通 `//` 注释；不要写与代码字面重复的冗余注释，也不要保留过时、残缺或与实现不一致的描述。
- 测试函数同样用单行 `// @brief` 概括覆盖点，子场景说明用普通 `//` 注释。

## 代码书写

- 禁止用裸 `(void)expr;` 消音：无副作用返回值的调用直接调用；忽略 `[[nodiscard]]` 结果用 `[[maybe_unused]] auto name = ...;`；未使用参数标 `[[maybe_unused]]`；需靠析构即时释放的对象直接用 `reset()` 或作用域临时量。
- 编译期类型约束优先用 `concept`（如 `atomic16_compatible`）写在模板参数约束上，不使用类内 `static_assert` 代替约束。
- 线程池接口命名：返 future 的投递为 `enqueue`（原 `submit`），带取消句柄的为 `enqueue_cancellable`；无结果投递统一为 `enqueue_detach`（不再使用与 C++ 新标准预备关键字冲突的 `post`），并用 `requires void_task<F>` 强制任务返回类型为 `void`（支持可选 `std::stop_token` 首参）；调度双路径 `pop()` / `pop_tail()` 的计数需有独立回归测试。
- 无锁结构内存序按最小充分序：发布/领取用 `release`/`acquire`（CAS 成功 `acq_rel` 或 `acquire`、仅用于重试判定的失败用 `relaxed`），引用计数自增用 `relaxed`、可能触发回收的递减用 `acq_rel`；禁止无依据使用 `seq_cst`，且 `mpmc_queue::pop()` 的 `tail.load(acquire)` 不得弱化（它保证 `at_tail == false` 时 `next` 已可见）。

## 同步原语

- 禁止使用重量级同步原语（`std::mutex`、`std::shared_mutex`、`std::condition_variable`）：所有等待/唤醒与轻量互斥一律优先使用 `std::atomic::wait` / `notify_one` / `notify_all` 与 `std::binary_semaphore` / `std::counting_semaphore`（超时等待使用 `std::binary_semaphore::try_acquire_until`，轻量互斥使用基于 `std::atomic::wait` 的三态原子锁或 `std::binary_semaphore`，无争用路径零内核开销）。

## 无锁结构与内存回收

- **基底是 16 字节无锁 DCAS**（`common::atomic16` / `cmpxchg16b`）：指针与计数必须打包进同一个 16 字节原子字，用一次 CAS 同时完成「指针发布/摘除 + 计数结算」；禁止「先 CAS 指针、再单独加减计数」的两步协议，也禁止用互斥锁、自旋锁或单指针 + 旁路计数替代（如 `property.hpp` 的 `split_detail::Ref<T>`：对象指针 + 64 位外部计数）。之所以必须自带 DCAS 而不用标准库：`std::atomic<std::shared_ptr<T>>` 的标准只要求“可原子访问”，不保证无锁实现（库实现可用内部锁/自旋锁），无法满足本项目的无锁与回收时机要求，也会把锁和额外开销带进热路径。
- **禁止任何延迟回收**：不得引入 hazard pointer、EBR/RCU 宽限期、retired/deferred 队列、批量延迟释放或「等读者离开后再回收」的协议；回收时机只能由引用计数归零决定。
- **必须就地删除**：最后一个引用归零的那一刻，在同一操作内直接析构并释放内存（`delete` / `Retire` 当前调用栈内完成），禁止把待回收对象挂链、入队或拖到析构/下次操作/线程退出时再清理。
- **禁止 UAF**：任何解引用裸指针前，必须已通过 DCAS 认领或租约（如 `node_pin` / `slot_lease` / 快照 `Lease`）持有一份引用计数；禁止「先 `load` 裸指针、后 `fetch_add` 保活」的窗口，也禁止在释放后访问被摘下的槽位、队列节点或旧表。
- **禁止内存堆积与泄漏**：不得用「类型稳定/节点永不归还」的池化或缓存变相规避回收，不得保留只增不减的 retired 链或待释放列表；任何引用计数遗漏递减、结计数写错都属缺陷。测试必须覆盖并断言「最后一个引用释放/断开/读线程退出后旧对象立即析构、内存立即归还」（如 `weak.expired()` 立即为真、池块数回落）。
- **走双引用计数释放**：槽位外部 64 位计数 + 节点内部计数共同持有对象；放弃槽位或临时引用时用结算值（`-1`、并入外部计数、`kClosed` 关闭位）经 DCAS 合并进节点状态，只有两侧合并后总计数归零才就地释放；禁止只减一侧、重复释放或把计数拆分到两个独立原子变量上。

## 模块分层与依赖

- 依赖方向单向、禁止成环：`utils.aver ← utils.primitives ← utils.property ← utils.concurrency`；`utils.console` 依赖 `utils.property` / `utils.concurrency` / `utils.aver`，`utils.timer` 依赖 `utils.console`；`utils.lazy` 依赖 `utils.concurrency` 与 `utils.aver`。
- 新增或移动实体前先确认所属层级；下层模块不得 `import` 上层模块。`utils.property` 需要 `mpmc_queue` / `atomic16`，因此原语归属 `utils.primitives`；`utils.concurrency` 只选择性再导出 `atomic16` / `mpmc_queue` / `mpmc_pool_resource`，并在本模块定义 `thread_pool`。
- `Property<T>`（主模板、`Property<T&>` 引用视图、`detail::PropertyAccess`、比较运算符、`Property<T,false>` 值特化）的定义文件固定为 `src/modules/property.hpp`，禁止挪到其它文件或模块。

## 导出面

- `src/modules/concurrency.hpp` 只导出 `atomic16` / `mpmc_queue` / `mpmc_pool_resource` / `thread_pool`。
- `src/modules/property.hpp` 只导出 `Property`（主模板导出后其特化与引用视图比较运算符随之导出）。
- 其余模块只导出公开 API 与 `Test::<module>::run()`；模块内部实现细节（`detail`、hook、统计缝等）保持非导出。

## 构建与验证

- MSVC（主力）：`python tools/build.py --config Release --run modules_test`，必须 `ALL PASSED`。
- Clang 21：`cmake -S . -B build-clang -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++-21` 后构建并运行 `modules_test`，必须 `ALL PASSED`。
- GCC 16：生产模块与全部 bench 可编译；`modules_test` 受已知 `utils.lazy.gcm` BMI bug 影响（见 README「已知编译器限制」）。
