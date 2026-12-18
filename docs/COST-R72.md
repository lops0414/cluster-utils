# COST-R72 —— `utils.console` 独立成模块，队列与配置面统一到 concurrency / property

> R72 做的是**归位**：把上传的单文件版 console 改成模块接口单元
> `modules/utils.console.cppm` 并加入 `utils_modules` 文件集；删掉它内嵌的旧版单端
> `mpmc_queue`，改用 `utils.concurrency` 的 `common::mpmc_queue`；配置项从"自带 getter/setter
> 的 Property"改成 `utils.property` 的 `common::Property<T&>` 视图。
> 控制台的行为契约（异步打印 / 落盘 / 回放、ANSI 过滤、source_location、内存水位 PID）
> 一条未改。

## 1. 模块里有什么、导出什么

`modules/utils.console.cppm`：

```cpp
export module utils.console;

export import std;
import utils.property;     // common::Property / Property<T&> 视图
import utils.concurrency;  // common::mpmc_queue / pop_chunk / pop_all
```

- **导出面**：`console(...)`（4 个重载）、`log()`、`log_future`、`log_format`、
  `usage` / `unit`、`AsStream`、`async_print`（`log()` 的返回类型，配置属性挂在它上面）。
- **不再导出** `mpmc_queue` / `mpmc_stats`：队列与诊断量统一住在 `utils.concurrency`
  的 `namespace common`（`utils.property` 早已 `export import utils.concurrency;`）。
- **留在模块内部**：`last_puller`、`log_sync_state` / `sync_state_ptr`、`LogRecord`、
  `log_awaiter`、`promise_awaiter`、`lock_free_pid`、`wrap` / `vformat_to` 等。
- `std::formatter<utils::AsStream<T>, char>` 特化仍留在**模块净区**（非 export）：
  按语言规则它不能 export（MSVC C7760），import 方 `std::format` 实例化时照样能匹配到
  —— `console_test` 的 `only_stream` 用例就是钉这条。

## 2. 三处替换

### 2.1 内嵌队列 → `common::mpmc_queue`（utils.concurrency）

删掉的内容：`queue_detail`（`g_live_nodes` / `g_created_nodes` / `g_push_hook` / `keep_nodes`）、
`mpmc_stats`、`mpmc_set_push_hook`、`template <typename T> class mpmc_queue`（Williams 第 7 章 +
F1~F7 的单端版，约 330 行）。`pop_chunk` / `pop_all` 也不在 console 里重定义，调用点写
`common::pop_chunk(...)` / `common::pop_all(...)`（新队列的同名非成员，出队语义一致）。

成员声明：

```cpp
common::mpmc_queue<LogRecord> hot_queue, replay_queue;
```

随队列节点布局更新了水位线估算常量 `queue_node_overhead`：新节点为
`data(8) + count(8) + next(16) + prev(16) + state(1)`，16 字节对齐补齐到 **64 B**
（旧注释按单端队列 ~48 B 算的）。

**语义差异（仅一处在途情形）**：新双端队列的 `pop()` 只在真空（`head == tail` 且槽为
`empty`）时返回 `nullptr`；队首处于 `writing / filled 但 tail 未推进 / taken_tail` 时
自旋等待（先 `pause`、每 1024 次让出）。旧版在 `writing / 非 filled` 时直接返回 `nullptr`
（假空）。console 的 `spill_batch` / `drain_and_print` / `force_flush_remaining` 都按
"取到空即收工、下一轮再来"写，两种语义下都正确；新语义下更不容易漏掉在途记录。
`pop_tail()` 不在 console 里使用。

### 2.2 配置面 → `common::Property<T&>` 视图（utils.property）

单文件版声明的是 `common::Property<std::string> prefix{ getter, setter }`，
但 `utils.property` 的值形态 `Property<T>`（`<T,false>`）**没有** (getter, setter) 构造函数
—— 它拥有一个值、构造要初值；"getter + setter 转发"在 `utils.property` 里就是
`Property<T&>` 视图形态（`Property(Getter, Setter)`，`Getter = std::function<T()>`、
`Setter = std::function<void(const T&)>`）。于是七个配置项全部改为视图：

| 配置项 | 类型 |
| --- | --- |
| `prefix` / `cout_color` / `cerr_color` | `common::Property<std::string&>` |
| `prefix_callback` / `post_print` | `common::Property<PrefixFunc&>` / `Property<PostPrintFunc&>` |
| `source_location` | `common::Property<bool&>` |
| `memory_budget` | `common::Property<std::uint64_t&>` |

用法不变：`utils::log().prefix = "[bot] ";` 读 `std::string(log().prefix)`；
`log().source_location = true;`；`log().memory_budget = utils::usage<utils::mb>(64);`。
写入是同步调用 setter（落到 `async_print` 内的原子/`atomic<shared_ptr>` 存储），
与原来的 setter 行为一致。

### 2.3 16 字节 CAS 声明保留，不引 `<intrin.h>`

`sync_state_ptr::sync_state_pool` 的头指针（8 B 指针 + 8 B tag）仍是 `_InterlockedCompareExchange128`
的 16 字节 CAS 通道，只在 MSVC x64 分支；声明原型 + `#pragma intrinsic` 放在 `export module`
之后（与单文件版相同位置），GCC / Clang 分支走 `std::atomic<tagged_head>`。全局模块片段不放
任何声明（避免 MSVC C5202 / C5201）。

## 3. 迁移改了什么

| 文件 | 改动 |
| --- | --- |
| `modules/utils.console.cppm` | 新增：单文件版 console 改为接口单元；删除内嵌队列段与 `mpmc_stats`；`hot_queue` / `replay_queue` 改 `common::mpmc_queue<LogRecord>`；`pop_chunk` / `pop_all` 改 `common::` 限定；配置项改 `Property<T&>` 视图；`import utils.property; import utils.concurrency;` |
| `CMakeLists.txt` | `utils_modules` 文件集加入 `modules/utils.console.cppm`（层次：`utils.concurrency ← utils.property ← utils.console`） |
| `bench/console_test.cpp` | 新增：import 方视角的冒烟用例（17 个断言）+ `main`；覆盖 `usage/unit`、七个 Property 配置读写、格式化协程输出、source_location 前缀、动态前缀优先、非控制台流 ANSI 过滤、`AsStream` 包装、`cout` 重载 |
| `modules/utils.property.cppm` | 只改头注释里的模块层次说明（R72：`utils.console` 已在本仓） |

## 4. 验证

| 项 | 结果 |
| --- | --- |
| 构建 | `utils.console.cppm` 0 error 0 warning 编入 `utils_modules`（MSVC 14.44.35207，`/W4`） |
| `console_test` | 17 断言全过：`ALL PASSED`（含 `only_stream` 走 `AsStream`、`ostringstream` 捕获、ANSI 过滤后等于 `P red`、`[pfx] hello 42`） |
| `check` | 12 项 65 断言全绿（`全部通过`） |
| `mpmc_test` | 队列 10 + 内存池 7 + 线程池 10 全绿（`live=0`） |
| ASan（`build-asan-vs144`，`console_test`） | rc=0，`ALL PASSED`，无 ASan 报告 |

原始输出：`results/msvc/r72-console_test.txt`、`r72-console_test-asan.txt`、`r72-check.txt`、
`r72-mpmc_test.txt`。

## 5. 边界

- `last_puller` 的三条守护线程（打印 / 落盘 / 回放）仍是 detach 后靠 `exit_latch_` 与
  `instance_holder` 析构同步退出（原设计，未改）；控制台单例仍是进程内一个，退出时
  `force_flush_remaining()` 收尾。
- `spill_buffer.bin` 仍在当前工作目录生成、退出时删除（预算默认 128 MB，
  冒烟用例把预算设成 64 MB 未触发落盘）。
- 旧代码若写 `utils::mpmc_queue` / `utils::mpmc_stats`，需要改成 `common::mpmc_queue` /
  `common::mpmc_stats`（本仓内无其它引用；console 自身已全部迁移）。
- 新队列的 `pop()` 在队首在途时自旋等待（不再立即返回 `nullptr`）；依赖"假空立即返回"
  定时的外部代码需按新语义调整。
