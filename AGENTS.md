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
