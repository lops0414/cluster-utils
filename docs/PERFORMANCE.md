# 组件性能报告（排除 aver::verify）

- 采集日期：2026-12-18
- 环境：Windows 11 家庭版 / Intel Core Ultra 7 155H（16 核 22 逻辑处理器）/ MSVC 14.52.37025 / CMake 4.5 / Release（`/O2 /DNDEBUG`）
- 范围：`property`、`concurrency`、`console`、`timer` 四个模块；`aver::verify` 不在本次测量范围内。
- 方法：`bench/bench_components.cpp`（新增，覆盖四个模块）取多轮最小值；`property` 完整表取自 `bench/bench_cost.cpp`；并发/日志/定时取 3 次运行中位数（括号内为 3 次范围）。本机为共享/节能调度环境，同一操作跨运行波动较大，数据用于同机同构建下的相对比较。

## 1. property（值/引用视图、快照、订阅）

布局：

| 类型 | sizeof |
| --- | --- |
| `Property<int>` | 56 B |
| `Property<std::wstring>` | 96 B |
| `Property<std::wstring&>`（视图） | 256 B |
| `PropertyChangeQueue`（2048 槽） | 131584 B |

核心操作（`bench_cost` 本次运行）：

| 场景 | ns/op | 说明 |
| --- | --- | --- |
| `Get()` int（宿主线程，零拷贝） | 0.61 | 对照裸读约 0.15 ns |
| `PeekLease` wstring（跨线程，零拷贝） | 19.5 | 租约路径，无堆分配 |
| `PeekCopy` wstring（跨线程，43 字符） | 78.2 | 快照取用 + 一次堆分配 |
| wstring 同值写（比较 43 字符） | 4.3 | UI 每帧主路径 |
| wstring 异值写（发布新快照） | 84.1 | 每次一次分配 |
| wstring 异值写 + 1 订阅者派发 | 122.7 | 派发借快照，不拷贝 T |
| wstring 异值写 + 8 订阅者 | 175.4 | |
| int 异值写，0 订阅者 | 2.9 | |
| int 异值写，1 订阅者（立即派发） | 22.7 | |
| int 异值写，8 订阅者 | 54.1 | |
| 注册 1 个订阅者 | 182.2 | |
| 注册 8 个订阅者 | 1372.2 | |
| 注册 1 + 断开 1 | 183.2 | |
| churn=512 后派发 1 次 | 26.9 | 对比 churn=0 的 17.1（噪声范围内基本持平） |
| `Property<int>(0)` | 6.9 | |
| `Property<int>(0, onDirty)` | 18.2 | |
| `Post 1 条 + Drain 1 条` | 163.6 | 帧尾队列 |

并发与帧合并（`bench_race`）：

| 场景 | 结果 |
| --- | --- |
| 帧循环：CommitPending + Drain 每帧成本 | 289.6 ns |
| 合并率 | 生产者写 273669 次 → 实际提交 107359 帧（丢弃 166310 次中间值，约 61%） |
| MPSC 4 生产者 Post | 2.545 M Post/s（392.9 ns/成功入队） |

## 2. concurrency（16B CAS、MPMC 队列、内存池、线程池）

| 场景 | 结果（中位数；范围） | 说明 |
| --- | --- | --- |
| 后端 | `MSVC intrinsic (lock cmpxchg16b)`，`is_lock_free = 1` | 编译期常量 |
| `atomic16` CAS 成功（16 B） | 12.9 ns（12.2–14.4） | 87.9 Mops/s |
| `mpmc_queue<int>` push + pop（单线程一对） | 372.8 ns（346.6–373.4） | 约 186 ns/次，含节点与数据分配 |
| `mpmc_queue` push + `pop_chunk(256)` | 约 100 us / 批（76–120 us） | 约 390 ns/元素，与单条路径一致 |
| 4 生产者 / 4 消费者（400 ms 窗口） | 0.41 M ops/s push 与 pop（0.36–0.50） | 争用下吞吐受 CAS/分配路径限制 |
| `mpmc_pool_resource` alloc + dealloc 64 B | 408 ns（276–460） | |
| `thread_pool` submit + `wait_for_idle`（空任务/个） | 3.38 us（1.40–5.10） | 硬件线程数，含唤醒与等待 |

## 3. console（异步格式化日志）

输出重定向到丢弃 streambuf（无终端 IO），关闭源码位置与颜色前缀，格式为 `"value={} tag={}"`：

| 场景 | 结果（中位数；范围） |
| --- | --- |
| 单条 `console(...).wait()`（含后台打印） | 2.96 us/条（2.18–4.36） |
| 批量入队 N 条后统一 wait | 1.02 us/条（0.89–1.35） |

说明：格式化在调用线程完成，入队与后台批量输出异步进行；单条即等包含线程唤醒与等待成本。

## 4. timer（线程级定时器）

| 场景 | 结果（中位数；范围） |
| --- | --- |
| `setTimeout(10 s)` + `clearTimeout`（一对） | 207 ns（179–590） |
| `setInterval(10 s)` + `clearInterval`（一对） | 293 ns（165–552） |
| `setTimeout(30 ms)` 实际触发相对目标 | +985 us 偏晚（763–2102 us） |
| `setInterval(5 ms)` 20 次间隔 | min 5.04 ms / mean 5.95 ms / max 7.03 ms |

说明：`ThreadTimer` 工作线程每次触发会通过 `utils::console` 打印 `passed time` 并重新入队，周期抖动与触发延迟包含这部分日志成本以及 Windows 调度精度，不能直接等同于裸 `sleep_until` 精度。

## 备注

- `aver::verify` 仅作为断言/测试设施，不纳入本报告。
- 原始输出保存在 `results/perf-2026-12-18/`；`property` 的完整多组数据可由 `build-perf/bin/bench_cost.exe`、`bench_core.exe`、`bench_race.exe` 复现，其余三模块由 `build-perf/bin/bench_components.exe` 复现。
