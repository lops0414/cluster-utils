# cluster-utils 开发规则

## 不要重复造轮子

- 模块里已有的类型、设施必须直接复用，禁止在其它模块另造功能重叠的副本：例如 `thread_pool::thread_count` 必须直接使用 `common::Property<std::size_t&>`，不得再造 `thread_count_view` 之类的自定义视图。
- 后台线程/工作循环一律基于 `common::thread_pool`（任务可接受注入的 `std::stop_token` 协作退出），不得自造线程组、退出闩或自管 `std::thread`（如 `console` 曾用的 `last_puller` 已删除并迁移到 `thread_pool`）。
- 需要底层能力（`mpmc_queue`、`atomic16`、`Property` 等）时直接 `import` 提供该能力的模块；缺能力就扩展原模块，而不是复制实现。
- 发现重复轮子时先收敛为唯一实现，再迁移全部调用点，最后删除旧副本。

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
