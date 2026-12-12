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

## 4. 验证：三条通道都在真编译器上跑过了

环境：Windows 物理机（MSVC 19.52）+ WSL2 里的 Ubuntu 26.04（g++ 15.2.0、g++ 16.0.1-trunk、
clang 21.1.8）。验证物不是另抄的测试代码，而是 `tools/verify_queue_backends.py`
**从 `modules/utils.property.cppm` 里把 `mpmc_queue` 那一段抠出来**编译 —— 验的是真身。

| 编译器 | 用例 | 结果 | 运行时输出 | 指令检查 |
| --- | --- | --- | --- | --- |
| MSVC 19.52 x64 | `check` 12 项 65 断言 + ASan | 通过 | `lock_free=yes` | intrinsic 通道 |
| MSVC 19.52 x64 | 抽出的独立 TU，4 生产者 × 4 消费者 | 通过 | 8 万条校验和一致 | |
| g++ 15.2.0 | `+mcx16` | 通过 | `GCC __sync`，`lock_free=yes` | `cmpxchg16b×25`，无 libatomic |
| g++ 15.2.0 | 默认 | 链接期暴露 | 缺 libatomic 符号 | |
| g++ 16.0.1 | `+mcx16` | 通过 | `GCC __sync`，`lock_free=yes` | `cmpxchg16b×26`，无 libatomic |
| g++ 16.0.1 | 默认 | 退化已显形 | `std::atomic<16B>`，`lock_free=no` | `cmpxchg16b×0`，引用 `__atomic_load_16` 等 |
| clang 21.1.8 | `+mcx16` | 通过 | `std::atomic<16B>`，`lock_free=yes` | `cmpxchg16b×16`，无 libatomic |
| clang 21.1.8 | 默认 | 链接期暴露 | 缺 libatomic 符号 | |
| 三者 | `-DMPMC_REQUIRE_LOCK_FREE` + `-mcx16` | 通过 | 编译通过 | |
| 三者 | `-DMPMC_REQUIRE_LOCK_FREE` 默认 | 如期失败 | `static_assert` 拦下 | |

三个值得记下来的事实：

1. **`-mcx16` 是 GCC 分支的开关。** 不加它，`__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16`
   不定义，代码落到 `std::atomic` 通道，二进制里一条 `cmpxchg16b` 都没有 —— 这不是
   "变慢"，是**换了一条实现**。
2. **g++-15 与 g++-16 在"退化"上的表现不同，但都合格。** 15.2.0 不加 `-mcx16`
   时链接期就因缺 libatomic 符号失败；16.0.1（trunk）会**链接成功、跑起来、报
   `lock_free=no`、并真的调用 libatomic 的锁实现**。后者正是 `MPMC_REQUIRE_LOCK_FREE`
   存在的理由：不检查 `is_lock_free()` 的构建会静默带锁，而这不是崩溃，是"偶尔卡一下"，
   线上几乎查不出来。
3. **Clang 不需要 `__sync`。** 加了 `-mcx16` 后 `std::atomic` 自己就内联出 16 条
   `cmpxchg16b`，`is_always_lock_free` 为真。GCC 需要 `__sync` 是因为它的
   `__atomic` 对 16 字节固定走 libatomic，两家实现路线不同，不是谁有 bug。

`--compiler` 可以指定具体编译器，便于在 CI 里钉版本：

```bash
python3 tools/verify_queue_backends.py --compiler g++-16 --compiler clang++-21 --keep
```

## 5. 仍然没答的问题

- 内存序依然只在 x86-64（TSO）上验证过 —— 队列里的 `seq_cst` 是 Williams 协议的硬要求，
  属于"正确性依赖最强的那一档"，换平台应配合 TSan 复核；
- 实测覆盖的是 x86-64 上的 MSVC 19.52 / g++ 15.2.0 / g++ 16.0.1 / clang 21.1.8，
  **没有覆盖 clang-cl**（它同时定义 `_MSC_VER` 与 `__clang__`，会命中 MSVC 分支，
  调 `_InterlockedCompareExchange128`；该 intrinsic 在 clang-cl 下需要目标支持 cx16）；
- 32 位 x86 / ARM64 上 `__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16` 的可用性取决于目标
  （ARMv8.1 LSE 的 `casp` 才有 16 字节 CAS），届时 `is_lock_free()` 会如实报 false。

## 6. 验收

R70 被接受。验收标准与 R69 同一条：不看数字，看**有没有把判断责任推给使用方**。

- 三条通道各自在编译期成立，不存在"看起来无锁、实际带锁"的第三态 ——
  `is_lock_free()` 是 `constexpr`，能不能锁自由在编译期就有答案；
- 退化有明确信号，不靠"记得加 `-mcx16`"：`is_lock_free()` 报 false、
  `atomic_backend()` 打印实际通道、`MPMC_REQUIRE_LOCK_FREE` 可以把退化变成构建失败；
- 算法与接口零改动 —— `push` / `pop` / `size` / `empty` 自 R66 起一行未动，这次只换了
  "怎么原子地读写那 16 字节"；
- 三条通道都在真编译器上跑过（MSVC 19.52、g++ 15.2.0、g++ 16.0.1、clang 21.1.8），
  验证物是从模块里抠出来的真身，不是副本。

留给下一轮的仍是第 5 节那三条。其中最硬的一条不在队列上，而在整份实现上：
**内存序只在 x86-64（TSO）上验证过** —— 快照发布与队列共用这条缺口，换平台之前
必须补 TSan（或 ARM64 实机）复核，否则 TSO 会替我们把 `relaxed` 用错的地方藏起来。
