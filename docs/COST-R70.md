# R70 —— 队列的 16 字节 CAS：把「无锁」变成编译期可判定的事实

> R69 收尾时留了唯一一条不说「彻底」的地方：内存序只在 x86-64 上验证过。
> R70 不动算法，动的是**平台后端**：`mpmc_queue` 的 16 字节 CAS 从「MSVC 一条路、
> 其它工具链一条兜底」改成三条**各自在编译期成立**的通道，并且把判定暴露成
> `static constexpr bool is_lock_free()`。
>
> 起因不是理论洁癖，是一个具体的坑：GCC 上 `std::atomic<16B>` 会调用 libatomic，
> 而 libatomic 的 16 字节实现内部是**带锁的锁表** —— 但 `is_always_lock_free`
> 可能仍然报 `true`。这等于"看起来无锁、实际带锁"，而且没有任何编译期信号。

## 1. 三段代码，三个世界

`counted_node_ptr` 是 `{int external_count; padding; node* ptr}`，16 字节、16 对齐。
对它做原子操作的通道有三条，互不通用：

| 工具链 | 通道 | 为什么必须单独开一条 |
| --- | --- | --- |
| MSVC x64 | `_InterlockedCompareExchange128`（`#pragma intrinsic`） | MSVC 的 `std::atomic<16B>` 走 STL 内部自旋锁，`is_always_lock_free` 为 false。已用 `static_assert` 钉住这条事实 |
| GCC | `__sync_bool/val_compare_and_swap`（`__int128`） | GCC 的 `std::atomic` / `__atomic` 对 16 字节**一律**走 libatomic 调用，`-mcx16` 也拦不住；只有 `__sync` 系列会内联 `cmpxchg16b` |
| Clang | `std::atomic<counted_node_ptr>` | `-mcx16`（或 `-march=x86-64-v2` 及以上）下内联 `cmpxchg16b`；没开时 `is_always_lock_free` 就是 false，编译期查得出来 |

第三条不是"兜底"，是 Clang 的正路：它的 `__atomic` 与 `std::atomic` 同源，开了
`-mcx16` 就是单条指令。GCC 则相反 —— 同一个语义，`__atomic` 走库、`__sync` 走指令，
这是两家实现路线不同，不是 GCC 有 bug。

GCC 那条用 `__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16` 把关：这个宏由编译器在**目标真的
支持 16 字节 CAS 时**预定义，所以"有没有这条通道"是编译期事实，不是运行期探测。

## 2. 新增的对外契约

```cpp
static constexpr bool mpmc_queue<T>::is_lock_free() noexcept;   // 编译期常量
static constexpr const char* mpmc_stats::atomic_backend() noexcept; // "走的是哪条通道"
```

`is_lock_free()` 三处判定写法不同（intrinsic / 宏 + `__sync` / `is_always_lock_free`），
但对调用方是同一个问题。它存在的意义是让**退化在编译期可见**：

```cpp
#define MPMC_REQUIRE_LOCK_FREE      // 可选：定义后，退化直接编译失败
```

不定义时行为与 R69 完全一致（非 x86-64、未开 `-mcx16` 的构建照样能跑，只是慢）；
定义后，`static_assert` 会带着"MSVC 需要 x64 / GCC 需要 -mcx16 / Clang 需要 -mcx16 或
-march=x86-64-v2"的提示把构建拦下来。

`check.exe` 启动第一行现在会打印实际通道：

```text
mpmc_queue 16B CAS：MSVC intrinsic (lock cmpxchg16b)，lock-free=是
```

换平台时第一眼就能看出有没有悄悄换通道 —— 这比翻反汇编省事。

## 3. 算法一行没动

仍是 Williams 第 7 章 + 7 处修复（F1~F7：16 字节对齐的 `counted_node_ptr`、
`external_count` 初值、空队列 `release_ref`、节点构造/析构、ABA 的
`EMPTY→WRITING→FILLED→CONSUMED` 槽位状态机、计数回收用 seq_cst）。
`push` / `pop` 的每一行与 R69 相同 —— 这次只换"怎么原子地读写那 16 字节"。

所以性能上没有可期待的变化，也不该有。`bench_cost` 复核：

| 指标 | R69 | R70 |
| --- | --- | --- |
| churn=0 / 512 派发 | 14.6 / 14.3 ns | 15.1 / 14.9 ns |
| `Post 1 条` | 75.9 ns | 76.7 ns |

差异在噪声内（同二进制重复跑能差 ±20%）。

## 4. 验证到哪一步

| 通道 | 验证方式 | 结果 |
| --- | --- | --- |
| MSVC x64 | `check` 12 项 65 断言 + ASan；启动行打印后端 | 全绿，`lock-free=是` |
| MSVC x64（独立 TU） | 从模块里抽出 `mpmc_queue` 单独编译运行 | 4 生产者 × 4 消费者 8 万条，校验和一致 |
| GCC / Clang | `tools/verify_queue_backends.py`（本机没有 g++/clang++，未跑） | 待在有这两者的机器上补 |

`tools/verify_queue_backends.py` 不是抄一份测试代码，而是**从
`modules/utils.property.cppm` 里按标记抠出 `mpmc_queue` 那一段**再编译 —— 验证的永远
是真身，不会出现"测试与实现漂移"。每个编译器跑两遍（带 / 不带 `-mcx16`），检查三件事：

1. `is_lock_free()` 的输出；
2. 二进制里是否真有 `cmpxchg16b`（`objdump`）；
3. 未定义符号里是否有 `__atomic_*_16` 或 `pthread_mutex_lock`（有就是退化成带锁路径）。

"不带 `-mcx16`"那一遍的合格标准是**退化必须显形**：要么编译期打印 `lock_free=no`，
要么链接期因缺 libatomic 符号而失败。悄悄带锁通过，才是唯一的失败。

## 5. 仍然没答的问题

- 内存序依然只在 x86-64（TSO）上验证过，这与 R70 无关 —— 队列里的 `seq_cst` 是
  Williams 协议的硬要求，属于"正确性依赖最强的那一档"，换平台应配合 TSan 复核；
- R70 没有在真实 GCC / Clang 机器上跑过，只保证代码与已实测的
  `mpmc_pool_test.cpp` 逐段一致（差异仅换行风格与一处 `out{}` 初始化）；
- 32 位 x86 / ARM64 上 `__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16` 的可用性取决于目标
  （ARMv8.1 LSE 的 `casp` 才有 16 字节 CAS），届时 `is_lock_free()` 会如实报 false。
