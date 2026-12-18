// ============================================================================
//  bench/mpmc_test.cpp —— utils.concurrency 的用例集 + main 启动点
//
//  来源：mpmc_test.cpp（单文件真源）。库代码已拆入 modules/utils.concurrency.cppm，
//  这里只保留用例测试（队列 10 + 内存池 7 + 线程池 10）与 main。
//
//  编译要求：C++23 模块（import std / import utils.concurrency）。
//  单独用 g++/clang++ 跑单文件版时仍需 -mcx16；本仓构建由
//  tools/verify_queue_backends.py 负责三通道验证。
// ============================================================================
import std;
import utils.concurrency;

// stdout / stderr 是 <cstdio> 的宏，std 模块不导出宏；CHECK 失败输出要用它。
#include <cstdio>

using namespace common;

namespace {

int g_failures = 0;

#define CHECK(expr) do { \
	if (!(expr)) { \
		std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
		++g_failures; \
	} \
} while (0)

void flush_default() noexcept {
	std::cout.flush();
	std::fflush(stdout);
}

// 确定性同步辅助：std::atomic<bool> 的 wait / notify（替代 yield / sleep_for 轮询）
static void wait_flag_set(const std::atomic<bool>& flag) {
	while (!flag.load(std::memory_order_acquire)) {
		flag.wait(false, std::memory_order_acquire);
	}
}
static void set_flag(std::atomic<bool>& flag) {
	flag.store(true, std::memory_order_release);
	flag.notify_all();
}

static void test_queue_basic() {
	std::print("[queue basic]         ");
	mpmc_queue<int> q;
	CHECK(q.empty());
	CHECK(q.size() == 0);
	CHECK(q.pop() == nullptr);
	q.push(42);
	q.push(7);
	CHECK(q.size() == 2);
	auto a = q.pop();
	CHECK(a && *a == 42);
	auto b = q.pop();
	CHECK(b && *b == 7);
	CHECK(q.pop() == nullptr);
	CHECK(q.empty());
	std::print("ok\n");
}

static void test_queue_perfect_forward() {
	std::print("[queue perfect fwd]   ");
	mpmc_queue<std::string> q;
	std::string s = "hello world, this is a longer string to defeat SSO";
	q.push(std::move(s));
	auto p = q.pop();
	CHECK(p && *p == "hello world, this is a longer string to defeat SSO");
	CHECK(s.empty());
	std::print("ok\n");
}

static void test_queue_multithread() {
	std::print("[queue multithread]   ");
	mpmc_queue<int> q;
	constexpr int N_threads = 4;
	constexpr int N_items = 10'000;

	std::vector<std::thread> producers;
	producers.reserve(N_threads);
	for (int t = 0; t < N_threads; ++t) {
		producers.emplace_back([&q, t] {
			for (int i = 0; i < N_items; ++i) q.push(t * N_items + i);
		});
	}
	for (auto& th : producers) th.join();

	std::atomic<long long> sum{ 0 };
	std::atomic<int> cnt{ 0 };
	std::vector<std::thread> consumers;
	consumers.reserve(N_threads);
	for (int t = 0; t < N_threads; ++t) {
		consumers.emplace_back([&q, &sum, &cnt] {
			long long local_sum = 0;
			int local_cnt = 0;
			while (auto p = q.pop()) {
				local_sum += *p;
				++local_cnt;
			}
			sum.fetch_add(local_sum, std::memory_order_relaxed);
			cnt.fetch_add(local_cnt, std::memory_order_relaxed);
		});
	}
	for (auto& th : consumers) th.join();

	long long expected = 0;
	for (int i = 0; i < N_threads * N_items; ++i) expected += i;
	CHECK(cnt.load() == N_threads * N_items);
	CHECK(sum.load() == expected);
	std::print("ok\n");
}

// 边产边消：生产者与消费者同时在跑，消费者遇到 nullptr 要双检（生产已结束）才退出。
// 校验总数/总和精确、结束后队列真空、无节点泄漏。
static void test_queue_concurrent_produce_consume() {
	std::print("[queue 边产边消 4P/4C] ");
	constexpr int NP = 4, NC = 4, N = 20'000;
	const long live_before = mpmc_stats::live_nodes();
	{
		mpmc_queue<int> q;
		std::atomic<int> producers_done{ 0 };
		std::atomic<long long> cnt{ 0 }, sum{ 0 };
		std::vector<std::thread> ps, cs;
		ps.reserve(NP);
		cs.reserve(NC);
		for (int t = 0; t < NP; ++t) {
			ps.emplace_back([&q, &producers_done, t] {
				for (int i = 0; i < N; ++i) q.push(t * N + i);
				producers_done.fetch_add(1, std::memory_order_release);
			});
		}
		for (int t = 0; t < NC; ++t) {
			cs.emplace_back([&q, &producers_done, &cnt, &sum] {
				long long c = 0, s = 0;
				for (;;) {
					if (auto p = q.pop()) {
						++c;
						s += *p;
					}
					else if (producers_done.load(std::memory_order_acquire) == NP) {
						if (auto p2 = q.pop()) {
							++c;
							s += *p2;
						}
						else {
							break;
						}
					}
				}
				cnt.fetch_add(c, std::memory_order_relaxed);
				sum.fetch_add(s, std::memory_order_relaxed);
			});
		}
		for (auto& th : ps) th.join();
		for (auto& th : cs) th.join();
		while (auto p = q.pop()) {
			cnt.fetch_add(1, std::memory_order_relaxed);
			sum.fetch_add(*p, std::memory_order_relaxed);
		}

		long long expected = 0;
		for (int i = 0; i < NP * N; ++i) expected += i;
		CHECK(cnt.load() == 1LL * NP * N);
		CHECK(sum.load() == expected);
		CHECK(q.empty());
		CHECK(q.pop() == nullptr);
	}
	if constexpr (!queue_detail::keep_nodes) {
		CHECK(mpmc_stats::live_nodes() == live_before);   // 队列析构后节点全部回收
	}
	std::print("ok\n");
}

namespace {
	std::atomic<bool> g_gate{ false };
	std::atomic<bool> g_entered{ false };
	void hook_block_until_gate() {
		set_flag(g_entered);
		wait_flag_set(g_gate);
	}
}

// 确定性复现两个"伪空"窗口，断言 pop() 等待而不是返回 nullptr：
//   窗口 A：生产者已认领槽位(writing)、数据尚未落盘；
//   窗口 B：数据已 filled，但 tail 尚未推进（head==tail 且 state==filled）。
// 旧实现下消费者会在这两个窗口立刻拿到 nullptr，本用例会因 done==true 直接失败。
static void test_queue_pop_waits_for_in_flight_write() {
	std::print("[queue pop 等在途写入] ");
	struct window {
		queue_detail::push_hook writing_hook;
		queue_detail::push_hook filled_hook;
		const char* name;
	} cases[] = {
		{ &hook_block_until_gate, nullptr, "writing" },
		{ nullptr, &hook_block_until_gate, "filled" },
	};
	for (const auto& c : cases) {
		mpmc_queue<int> q;
		g_gate.store(false, std::memory_order_release);
		g_entered.store(false, std::memory_order_release);
		mpmc_set_slot_hooks(c.writing_hook, c.filled_hook);

		std::thread prod([&q] { q.push(42); });
		wait_flag_set(g_entered);

		std::atomic<bool> done{ false };
		int got = -1;
		std::thread cons([&q, &done, &got] {
			auto p = q.pop();
			got = p ? *p : -1;
			done.store(true, std::memory_order_release);
		});

		std::this_thread::sleep_for(std::chrono::milliseconds(50));   // 负向断言：时间窗口内不得返回
		CHECK(!done.load());                    // 关键断言：不得提前返回 nullptr

		set_flag(g_gate);                       // 放行生产者
		prod.join();
		cons.join();
		CHECK(done.load());
		CHECK(got == 42);
		CHECK(q.pop() == nullptr);
	}
	mpmc_set_slot_hooks(nullptr, nullptr);
	std::print("ok\n");
}

// pop_tail 基础语义：从最新端取出（LIFO），与 pop() 的头端 FIFO 互不干扰。
static void test_queue_pop_tail_basic() {
	std::print("[queue pop_tail 基础] ");
	mpmc_queue<int> q;
	CHECK(q.pop_tail() == nullptr);
	for (int i = 0; i < 5; ++i) q.push(i);
	CHECK(q.size() == 5);
	auto a = q.pop();
	CHECK(a && *a == 0);
	auto b = q.pop_tail();
	CHECK(b && *b == 4);
	auto c = q.pop_tail();
	CHECK(c && *c == 3);
	auto d = q.pop();
	CHECK(d && *d == 1);
	auto e = q.pop_tail();
	CHECK(e && *e == 2);
	CHECK(q.pop_tail() == nullptr);
	CHECK(q.empty());
	CHECK(q.size() == 0);
	CHECK(q.pop() == nullptr);
	std::print("ok\n");
}

// LIFO 复用：反复 push + pop_tail，尾哨兵退役、节点原地复用，
// live 节点数不随操作次数增长（不存在尾端墓碑累积）。
static void test_queue_pop_tail_no_tombstone_growth() {
	std::print("[queue pop_tail 复用] ");
	const long live_before = mpmc_stats::live_nodes();
	{
		mpmc_queue<int> q;
		for (int i = 0; i < 20'000; ++i) {
			q.push(i);
			auto p = q.pop_tail();
			CHECK(p && *p == i);
			CHECK(q.empty());
			if constexpr (!queue_detail::keep_nodes) {
				CHECK(mpmc_stats::live_nodes() <= live_before + 4);
			}
		}
		if constexpr (!queue_detail::keep_nodes) {
			CHECK(mpmc_stats::live_nodes() <= live_before + 2);
		}
	}
	if constexpr (!queue_detail::keep_nodes) {
		CHECK(mpmc_stats::live_nodes() == live_before);
	}
	std::print("ok\n");
}

// steal 语义关键点：tail 在途（writing / filled 但 tail 未推进）时，
// pop_tail 必须立刻返回 nullptr，绝不能像 pop() 那样等待。
static void test_queue_pop_tail_does_not_wait() {
	std::print("[queue pop_tail 不等待在途] ");
	struct window {
		queue_detail::push_hook writing_hook;
		queue_detail::push_hook filled_hook;
		const char* name;
	} cases[] = {
		{ &hook_block_until_gate, nullptr, "writing" },
		{ nullptr, &hook_block_until_gate, "filled" },
	};
	for (const auto& c : cases) {
		mpmc_queue<int> q;
		g_gate.store(false, std::memory_order_release);
		g_entered.store(false, std::memory_order_release);
		mpmc_set_slot_hooks(c.writing_hook, c.filled_hook);

		std::thread prod([&q] { q.push(42); });
		wait_flag_set(g_entered);

		std::atomic<bool> done{ false };
		int got = -2;
		std::thread thief([&q, &done, &got] {
			auto p = q.pop_tail();
			got = p ? *p : -1;
			done.store(true, std::memory_order_release);
		});

		std::this_thread::sleep_for(std::chrono::milliseconds(50));   // 负向断言：50ms 内必须已返回
		CHECK(done.load());                 // 关键断言：必须已在窗口内返回
		CHECK(got == -1);                   // 且偷不到（元素尚未提交）

		set_flag(g_gate);
		prod.join();
		thief.join();
		auto p = q.pop_tail();
		CHECK(p && *p == 42);               // 提交后可从 tail 端偷到
		CHECK(q.pop_tail() == nullptr);
		CHECK(q.empty());
	}
	mpmc_set_slot_hooks(nullptr, nullptr);
	std::print("ok\n");
}

// 并发 steal：生产者边推，消费者混用 pop()（head 端）与 pop_tail()（tail 端）。
static void test_queue_pop_tail_steal_concurrent() {
	std::print("[queue steal 4P/4混]  ");
	constexpr int NP = 4, NC = 4, N = 20'000;
	const long live_before = mpmc_stats::live_nodes();
	{
		mpmc_queue<int> q;
		std::atomic<int> producers_done{ 0 };
		std::atomic<long long> cnt{ 0 }, sum{ 0 };
		std::vector<std::thread> ps, cs;
		ps.reserve(NP);
		cs.reserve(NC);
		for (int t = 0; t < NP; ++t) {
			ps.emplace_back([&q, &producers_done, t] {
				for (int i = 0; i < N; ++i) q.push(t * N + i);
				producers_done.fetch_add(1, std::memory_order_release);
			});
		}
		for (int t = 0; t < NC; ++t) {
			cs.emplace_back([&q, &producers_done, &cnt, &sum, t] {
				long long c = 0, s = 0;
				const bool tail_side = (t & 1) != 0;
				for (;;) {
					auto p = tail_side ? q.pop_tail() : q.pop();
					if (p) {
						++c;
						s += *p;
						continue;
					}
					if (producers_done.load(std::memory_order_acquire) == NP) {
						// 生产已结束：另一端再兜底试几次后退出
						if (auto p2 = q.pop_tail()) { ++c; s += *p2; continue; }
						if (auto p3 = q.pop()) { ++c; s += *p3; continue; }
						break;
					}
					std::this_thread::yield();
				}
				cnt.fetch_add(c, std::memory_order_relaxed);
				sum.fetch_add(s, std::memory_order_relaxed);
			});
		}
		for (auto& th : ps) th.join();
		for (auto& th : cs) th.join();
		while (auto p = q.pop()) {
			cnt.fetch_add(1, std::memory_order_relaxed);
			sum.fetch_add(*p, std::memory_order_relaxed);
		}

		long long expected = 0;
		for (int i = 0; i < NP * N; ++i) expected += i;
		CHECK(cnt.load() == 1LL * NP * N);
		CHECK(sum.load() == expected);
		CHECK(q.empty());
		CHECK(q.pop_tail() == nullptr);
	}
	if constexpr (!queue_detail::keep_nodes) {
		CHECK(mpmc_stats::live_nodes() == live_before);
	}
	std::print("ok\n");
}

// 纯 tail 端并发：生产者 + 全部 pop_tail 消费者，重点压 tail 哨兵的
// retiring / taken_tail / 截断替换 与 push 的竞争。
static void test_queue_pop_tail_concurrent() {
	std::print("[queue pop_tail 4P/4T] ");
	constexpr int NP = 4, NT = 4, N = 10'000;
	const long live_before = mpmc_stats::live_nodes();
	{
		mpmc_queue<int> q;
		std::atomic<int> producers_done{ 0 };
		std::atomic<long long> cnt{ 0 }, sum{ 0 };
		std::vector<std::thread> ps, ts;
		ps.reserve(NP);
		ts.reserve(NT);
		for (int t = 0; t < NP; ++t) {
			ps.emplace_back([&q, &producers_done, t] {
				for (int i = 0; i < N; ++i) q.push(t * N + i);
				producers_done.fetch_add(1, std::memory_order_release);
			});
		}
		for (int t = 0; t < NT; ++t) {
			ts.emplace_back([&q, &producers_done, &cnt, &sum] {
				long long c = 0, s = 0;
				for (;;) {
					if (auto p = q.pop_tail()) {
						++c;
						s += *p;
						continue;
					}
					if (producers_done.load(std::memory_order_acquire) == NP) {
						if (auto p2 = q.pop_tail()) { ++c; s += *p2; continue; }
						if (auto p3 = q.pop_tail()) { ++c; s += *p3; continue; }
						break;
					}
					std::this_thread::yield();
				}
				cnt.fetch_add(c, std::memory_order_relaxed);
				sum.fetch_add(s, std::memory_order_relaxed);
			});
		}
		for (auto& th : ps) th.join();
		for (auto& th : ts) th.join();
		while (auto p = q.pop()) {
			cnt.fetch_add(1, std::memory_order_relaxed);
			sum.fetch_add(*p, std::memory_order_relaxed);
		}

		long long expected = 0;
		for (int i = 0; i < NP * N; ++i) expected += i;
		CHECK(cnt.load() == 1LL * NP * N);
		CHECK(sum.load() == expected);
		CHECK(q.empty());
	}
	if constexpr (!queue_detail::keep_nodes) {
		CHECK(mpmc_stats::live_nodes() == live_before);
	}
	std::print("ok\n");
}

static void test_pool_basic() {
	std::print("[pool basic]          ");
	mpmc_pool_resource pool;
	void* p = pool.allocate(64);
	CHECK(p != nullptr);
	std::memset(p, 0xAB, 64);
	pool.deallocate(p, 64);

	void* p2 = pool.allocate(64);
	CHECK(p2 != nullptr);
	CHECK(pool.free_count(3) > 0);
	pool.deallocate(p2, 64);
	std::print("ok\n");
}

static void test_pool_pmr_vector() {
	std::print("[pool pmr::vector]    ");
	mpmc_pool_resource pool;
	std::pmr::vector<int> v(&pool);
	for (int i = 0; i < 10'000; ++i) v.push_back(i);
	CHECK(v.size() == 10'000);
	long long sum = 0;
	for (int x : v) sum += x;
	CHECK(sum == 10'000LL * 9'999 / 2);

	std::pmr::string s(&pool);
	s.assign(200, 'x');
	CHECK(s.size() == 200);
	std::print("ok\n");
}

static void test_pool_fallback_alignment() {
	std::print("[pool over-aligned]   ");
	mpmc_pool_resource pool;
	void* p = pool.allocate(64, 128);
	CHECK(p != nullptr);
	CHECK(reinterpret_cast<std::uintptr_t>(p) % 128 == 0);
	pool.deallocate(p, 64, 128);
	std::print("ok\n");
}

static void test_pool_fallback_large() {
	std::print("[pool large block]    ");
	mpmc_pool_resource pool;
	constexpr std::size_t big = 1u << 20;
	void* p = pool.allocate(big);
	CHECK(p != nullptr);
	std::memset(p, 0, big);
	pool.deallocate(p, big);
	std::print("ok\n");
}

static void test_pool_is_a_unsync_pool() {
	std::print("[pool is-a unsync]    ");
	mpmc_pool_resource pool;
	std::pmr::unsynchronized_pool_resource& base = pool;
	(void)base;

	std::pmr::memory_resource* mr = &pool;
	void* p = mr->allocate(32);
	CHECK(p != nullptr);
	mr->deallocate(p, 32);
	std::print("ok\n");
}

static void test_pool_multithread() {
	std::print("[pool multithread]    ");
	mpmc_pool_resource pool;
	constexpr int N_threads = 4;
	constexpr int N_iters = 2'000;

	std::vector<std::thread> ts;
	ts.reserve(N_threads);
	for (int t = 0; t < N_threads; ++t) {
		ts.emplace_back([&pool] {
			std::pmr::polymorphic_allocator<int> la(&pool);
			for (int k = 0; k < N_iters; ++k) {
				std::pmr::vector<int> v(la);
				for (int i = 0; i < 64; ++i) v.push_back(i);
				long long s = 0;
				for (int x : v) s += x;
				if (s != 64LL * 63 / 2) std::abort();
			}
		});
	}
	for (auto& th : ts) th.join();
	std::print("ok\n");
}

static void test_pool_release() {
	std::print("[pool release]        ");
	mpmc_pool_resource pool;
	void* p1 = pool.allocate(64);
	void* p2 = pool.allocate(64);
	pool.deallocate(p1, 64);
	pool.deallocate(p2, 64);
	CHECK(pool.free_count(3) > 0);
	pool.release();
	CHECK(pool.free_count(3) == 0);
	std::print("ok\n");
}

int free_add(int a, int b) { return a + b; }
std::string free_greet(std::string name) { return "hello " + name; }
void free_store(int& out, int v) { out = v; }

struct Accumulator {
	int value{ 0 };
	int add(int x) { value += x; return value; }
	int peek() const { return value; }
	int add_const(int x) const { return value + x; }
};

// 1) 队列基线：FIFO 推出 + tail 窃取 + 节点回收
static void test_base_queue_sanity() {
	const long live_before = mpmc_stats::live_nodes();
	{
		mpmc_queue<int> q;
		for (int i = 0; i < 100; ++i) q.push(i);
		CHECK(q.size() == 100);
		auto t1 = q.pop_tail();
		CHECK(t1 && *t1 == 99);
		auto h1 = q.pop();
		CHECK(h1 && *h1 == 0);
		auto t2 = q.pop_tail();
		CHECK(t2 && *t2 == 98);
		auto h2 = q.pop();
		CHECK(h2 && *h2 == 1);
		int eh = 2, et = 97;
		while (eh <= et) {
			auto h = q.pop();
			CHECK(h && *h == eh);
			++eh;
			if (eh > et) break;
			auto t = q.pop_tail();
			CHECK(t && *t == et);
			--et;
		}
		CHECK(q.pop() == nullptr);
		CHECK(q.pop_tail() == nullptr);
		CHECK(q.size() == 0);
	}
	if constexpr (!queue_detail::keep_nodes) {
		CHECK(mpmc_stats::live_nodes() == live_before);
	}
}

// 2) 可调用对象传递方式总览（全部受支持）
static void test_pool_basic_invocation() {
	thread_pool pool(2);

	// A. 自由函数名直传（模板推导为函数引用，内部 decay 为函数指针）
	auto fa1 = pool.submit(free_add, 2, 3);
	CHECK(fa1.get() == 5);
	auto fa2 = pool.submit(free_greet, std::string("pool"));
	CHECK(fa2.get() == "hello pool");

	// B. 函数指针变量
	int (*fp_add)(int, int) = free_add;
	auto fb = pool.submit(fp_add, 4, 6);
	CHECK(fb.get() == 10);

	// C. lambda：mutable 捕获 / move-only 捕获 / move-only 参数 / 无参 void
	int base = 10;
	auto fc1 = pool.submit([base](int x) mutable { base += x; return base; }, 7);
	CHECK(fc1.get() == 17);

	auto ptr = std::make_unique<int>(42);
	auto fc2 = pool.submit([p = std::move(ptr)] { return *p; });
	CHECK(fc2.get() == 42);
	auto fc3 = pool.submit([](std::unique_ptr<int> p) { return *p + 1; },
		std::make_unique<int>(41));
	CHECK(fc3.get() == 42);

	std::atomic<int> flag{ 0 };
	pool.submit([&flag] { flag.fetch_add(1, std::memory_order_relaxed); }).get();
	CHECK(flag.load() == 1);

	// D. 函数对象
	auto fd = pool.submit(std::plus<int>{}, 20, 22);
	CHECK(fd.get() == 42);

	// E. 类成员函数：经典取地址写法（&Class::method + 对象）
	Accumulator acc;
	auto fe1 = pool.submit(&Accumulator::add, &acc, 5);          // 对象指针
	CHECK(fe1.get() == 5);
	auto fe2 = pool.submit(&Accumulator::add, std::ref(acc), 7); // 对象引用包装
	CHECK(fe2.get() == 12);
	auto fe3 = pool.submit(&Accumulator::peek, std::ref(acc));
	CHECK(fe3.get() == 12);
	auto fe4 = pool.submit(&Accumulator::add_const, &acc, 3);    // const 成员函数
	CHECK(fe4.get() == 15);

	// 成员函数指针 + 按值对象副本（与 std::thread / std::async 的 decay-copy 语义一致）
	Accumulator copy_src;
	copy_src.value = 100;
	auto fe5 = pool.submit(&Accumulator::peek, copy_src);
	CHECK(fe5.get() == 100);

	// F. 类成员函数：lambda 捕获对象调用（与 E 等价，无需成员指针取地址）
	auto ff = pool.submit([&acc](int x) { return acc.add(x); }, 10);
	CHECK(ff.get() == 22);   // acc.value: 12 -> 22

	// G. 引用参数用 std::ref 传递；其余参数按值捕获
	int out = 0;
	auto fg = pool.submit(free_store, std::ref(out), 99);
	fg.get();
	CHECK(out == 99);
}

// 3) 线程数量可配置；n 个线程可真正并行执行 n 个任务
static void test_pool_thread_count_and_parallelism() {
	{
		thread_pool one(1);
		CHECK(one.thread_count() == 1);
		std::atomic<unsigned long long> id{ 0 };
		one.submit([&id] {
			id.store(
				static_cast<unsigned long long>(std::hash<std::thread::id>{}(std::this_thread::get_id())),
				std::memory_order_relaxed);
		}).get();
		CHECK(id.load() != 0);
	}
	{
		thread_pool p(3);
		CHECK(p.thread_count() == 3);
		std::latch gate(3);
		std::vector<std::future<std::thread::id>> futs;
		for (int i = 0; i < 3; ++i) {
			futs.push_back(p.submit([&gate] {
				gate.arrive_and_wait();
				return std::this_thread::get_id();
			}));
		}
		std::array<std::thread::id, 3> ids{ futs[0].get(), futs[1].get(), futs[2].get() };
		int distinct = 0;
		for (int i = 0; i < 3; ++i) {
			bool seen = false;
			for (int j = 0; j < i; ++j) {
				if (ids[i] == ids[j]) seen = true;
			}
			if (!seen) ++distinct;
		}
		CHECK(distinct == 3);
	}
	{
		thread_pool def;
		CHECK(def.thread_count() == thread_pool::default_thread_count());
		CHECK(def.thread_count() >= 1);
	}
	{
		thread_pool def0(0, thread_pool::exception_policy::continue_);
		CHECK(def0.thread_count() == thread_pool::default_thread_count());
		CHECK(def0.get_exception_policy() == thread_pool::exception_policy::continue_);
	}
}

// 4) 调度双路径：等待唤醒走窃取 pop_tail()，活跃循环走推出 pop()
static void test_pool_dispatch_two_paths() {
	thread_pool pool(1);

	CHECK(pool.submit([] { return 1; }).get() == 1);
	pool.wait_for_idle();               // 确定性等 completed 计数收敛
	pool.wait_until_workers_sleeping(); // 确定性等 worker 阻塞在信号量上（无 sleep_for）

	// 被信号量唤醒：优先窃取 tail 端的最新任务
	CHECK(pool.submit([] { return 2; }).get() == 2);
	const auto s1 = pool.snapshot();
	CHECK(s1.stolen >= 1);

	// 连续投递：worker 活跃循环中走 FIFO 推出路径
	constexpr int N = 2000;
	std::atomic<long long> sum{ 0 };
	std::vector<std::future<void>> futs;
	futs.reserve(N);
	for (int i = 0; i < N; ++i) {
		futs.push_back(pool.submit([&sum, i] {
			sum.fetch_add(i, std::memory_order_relaxed);
		}));
	}
	for (auto& f : futs) f.get();
	pool.wait_for_idle();   // future 唤醒先于 worker 的 completed 计数，等计数收敛

	CHECK(sum.load() == 1LL * N * (N - 1) / 2);
	const auto s2 = pool.snapshot();
	CHECK(s2.dequeued >= 1);
	CHECK(s2.dequeued + s2.stolen == s2.completed);
	CHECK(s2.completed == s2.submitted);
	CHECK(s2.queue_size == 0);
	std::print("  dispatch stats: submitted={} dequeued={} stolen={}\n",
		static_cast<unsigned long long>(s2.submitted),
		static_cast<unsigned long long>(s2.dequeued),
		static_cast<unsigned long long>(s2.stolen));
}

// 5) 异常默认策略 stop_pool：异常传播 + 丢弃未开始任务 + 快速打断线程退出
static void test_pool_exception_stop_policy() {
	thread_pool pool(2);   // 默认 stop_pool
	std::atomic<bool> spinner_started{ false };
	std::atomic<bool> spinner_exited{ false };
	std::atomic<bool> bad_started{ false };
	std::atomic<bool> bad_release{ false };

	// 运行中的任务 A：阻塞等待停止通知后快速返回（atomic::wait，无轮询）
	auto spinner = pool.submit([&] {
		set_flag(spinner_started);
		pool.wait_for_stop_requested();
		set_flag(spinner_exited);
	});
	wait_flag_set(spinner_started);

	// 任务 B 占住另一个 worker，放行后抛异常
	// 用 shared_future 持有共享状态（get() 后仍保持存活，避免异常对象引用跨越 state 析构）
	std::shared_future<int> bad = pool.submit([&]() -> int {
		set_flag(bad_started);
		wait_flag_set(bad_release);
		throw std::runtime_error("boom");
	}).share();
	wait_flag_set(bad_started);

	// 两个 worker 都在忙：这 5 个任务必定停留在队列中等待被取消
	std::vector<std::future<int>> pendings;
	for (int i = 0; i < 5; ++i) {
		pendings.push_back(pool.submit([i] { return i; }));
	}

	set_flag(bad_release);
	bool caught = false;
	try {
		(void)bad.get();
	}
	catch (const std::runtime_error& e) {
		caught = (std::string(e.what()) == "boom");
	}
	CHECK(caught);

	pool.wait_for_cancelled(5);    // 确定性等待取消完成（atomic::wait，无 sleep_for 轮询）
	CHECK(pool.stop_requested());
	CHECK(pool.snapshot().cancelled == 5);

	// 被丢弃任务的 future 立即变为 broken_promise
	for (auto& f : pendings) {
		CHECK(f.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
		bool broken = false;
		try {
			(void)f.get();
		}
		catch (const std::future_error& e) {
			broken = (e.code() == std::future_errc::broken_promise);
		}
		CHECK(broken);
	}

	// 停止后拒绝新提交（不阻塞等待队列）
	bool rejected = false;
	try {
		(void)pool.submit([] { return 1; });
	}
	catch (const std::runtime_error&) {
		rejected = true;
	}
	CHECK(rejected);

	const auto t0 = std::chrono::steady_clock::now();
	pool.shutdown();
	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - t0).count();
	CHECK(ms < 500);
	CHECK(spinner_exited.load(std::memory_order_acquire));
	spinner.get();

	const auto s = pool.snapshot();
	CHECK(s.exceptions >= 1);
	CHECK(s.completed == 2);    // spinner + bad
}

// 6) 异常 continue_ 策略：捕获异常后线程池继续服务
static void test_pool_exception_continue_policy() {
	thread_pool pool(2, thread_pool::exception_policy::continue_);

	std::shared_future<int> bad = pool.submit([]() -> int { throw 42; }).share();
	bool caught_int = false;
	try {
		(void)bad.get();
	}
	catch (int v) {
		caught_int = (v == 42);
	}
	CHECK(caught_int);

	auto ok = pool.submit([] { return 7; });
	CHECK(ok.get() == 7);
	CHECK(!pool.stop_requested());

	// future 就绪（promise.set_value）先于 worker 的 completed 计数，
	// 必须用确定性等待（atomic::wait）等计数收敛，不能直接 snapshot。
	pool.wait_for_idle();
	const auto s = pool.snapshot();
	CHECK(s.exceptions == 1);
	CHECK(s.completed == 2);
}

// 7) cancel_pending：丢弃未开始任务，future 得到 broken_promise，快速退出
static void test_pool_shutdown_cancel_pending() {
	thread_pool pool(1);
	std::atomic<bool> gate_started{ false };
	std::atomic<bool> gate_release{ false };

	auto blocker = pool.submit([&] {
		set_flag(gate_started);
		wait_flag_set(gate_release);
	});
	wait_flag_set(gate_started);

	std::vector<std::future<int>> pendings;
	for (int i = 0; i < 5; ++i) {
		pendings.push_back(pool.submit([i] { return i; }));
	}

	std::atomic<bool> closer_go{ false };
	std::thread closer([&] {
		set_flag(closer_go);
		pool.shutdown(thread_pool::shutdown_policy::cancel_pending);
	});
	wait_flag_set(closer_go);
	pool.wait_for_cancelled(5);    // 确定性等 5 个任务被丢弃（atomic::wait，无 sleep_for 轮询）
	const auto mid = pool.snapshot();
	CHECK(mid.cancelled == 5);
	CHECK(pool.stop_requested());

	set_flag(gate_release);
	closer.join();

	for (auto& f : pendings) {
		CHECK(f.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
		bool broken = false;
		try {
			(void)f.get();
		}
		catch (const std::future_error& e) {
			broken = (e.code() == std::future_errc::broken_promise);
		}
		CHECK(broken);
	}
	blocker.get();
	CHECK(pool.snapshot().completed == 1);
}

// 8) drain_pending：等待已入队任务全部完成再退出
static void test_pool_shutdown_drain_pending() {
	thread_pool pool(3);
	constexpr int N = 200;
	std::atomic<int> done{ 0 };
	std::vector<std::future<int>> futs;
	futs.reserve(N);
	for (int i = 0; i < N; ++i) {
		futs.push_back(pool.submit([&done, i] {
			std::this_thread::sleep_for(std::chrono::microseconds(100));
			done.fetch_add(1, std::memory_order_relaxed);
			return i;
		}));
	}
	pool.shutdown(thread_pool::shutdown_policy::drain_pending);
	CHECK(done.load() == N);
	for (int i = 0; i < N; ++i) {
		CHECK(futs[static_cast<std::size_t>(i)].get() == i);
	}
	const auto s = pool.snapshot();
	CHECK(s.completed == N);
	CHECK(s.cancelled == 0);
	CHECK(s.dequeued + s.stolen == static_cast<std::uint64_t>(N));
}

// 9) RAII：析构自动回收线程与队列节点
static void test_pool_raii_and_node_reclaim() {
	const long live_before = mpmc_stats::live_nodes();
	{
		thread_pool pool(4);
		constexpr int N = 4000;
		std::atomic<long long> sum{ 0 };
		std::vector<std::future<void>> fs;
		fs.reserve(N);
		for (int i = 0; i < N; ++i) {
			fs.push_back(pool.submit([&sum, i] {
				sum.fetch_add(i, std::memory_order_relaxed);
			}));
		}
		for (auto& f : fs) f.get();
		pool.wait_for_idle();
		CHECK(sum.load() == 1LL * N * (N - 1) / 2);
		const auto s = pool.snapshot();
		CHECK(s.completed == static_cast<std::uint64_t>(N));
		CHECK(s.dequeued + s.stolen == static_cast<std::uint64_t>(N));
	}
	if constexpr (!queue_detail::keep_nodes) {
		CHECK(mpmc_stats::live_nodes() == live_before);
	}
}

// 10) 并发提交压力：多线程同时 submit，校验总数、求和、逐值唯一
static void test_pool_concurrent_submit_stress() {
	const long live_before = mpmc_stats::live_nodes();
	{
		thread_pool pool(4);
		constexpr int PRODUCERS = 4;
		constexpr int PER = 2000;
		constexpr int TOTAL = PRODUCERS * PER;
		std::vector<std::future<int>> futs(static_cast<std::size_t>(TOTAL));
		std::atomic<long long> sum{ 0 };

		std::vector<std::thread> subs;
		subs.reserve(PRODUCERS);
		for (int p = 0; p < PRODUCERS; ++p) {
			subs.emplace_back([&, p] {
				for (int i = 0; i < PER; ++i) {
					const int v = p * PER + i;
					futs[static_cast<std::size_t>(v)] =
						pool.submit([&sum, v] {
						sum.fetch_add(v, std::memory_order_relaxed);
						return v;
					});
				}
			});
		}
		for (auto& th : subs) th.join();

		long long expected = 0;
		for (int i = 0; i < TOTAL; ++i) {
			const int v = futs[static_cast<std::size_t>(i)].get();
			if (v != i) { CHECK(v == i); break; }
			expected += v;
		}
		CHECK(expected == 1LL * TOTAL * (TOTAL - 1) / 2);
		CHECK(sum.load() == expected);
		pool.wait_for_idle();

		const auto s = pool.snapshot();
		CHECK(s.submitted == static_cast<std::uint64_t>(TOTAL));
		CHECK(s.completed == static_cast<std::uint64_t>(TOTAL));
		CHECK(s.dequeued + s.stolen == static_cast<std::uint64_t>(TOTAL));
		CHECK(s.cancelled == 0);
		CHECK(s.exceptions == 0);
	}
	if constexpr (!queue_detail::keep_nodes) {
		CHECK(mpmc_stats::live_nodes() == live_before);
	}
}

#define RUN_TEST(fn)                                                                \
	do {                                                                            \
		const int before = g_failures;                                              \
		const auto t0 = std::chrono::steady_clock::now();                           \
		fn();                                                                       \
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(      \
			std::chrono::steady_clock::now() - t0).count();                         \
		std::print("[{}] {:<44} ({} ms)\n",                                         \
			g_failures == before ? "PASS" : "FAIL", #fn,                            \
			static_cast<long long>(ms));                                            \
		flush_default();                                                            \
	} while (0)

} // namespace

int main() {
	// 失败时（尤其 ASan 直接 abort）要能看到死在哪个用例：关掉缓冲。
	std::setvbuf(stdout, nullptr, _IONBF, 0);

	std::print("=== mpmc_test: mpmc_queue + mpmc_pool_resource + thread_pool ===\n");
	std::print("cmpxchg16b intrinsic : {}\n",
		mpmc_stats::uses_cmpxchg16b_intrinsic ? "yes" : "no");
	std::print("16B CAS backend      : {} (lock_free={})\n",
		mpmc_stats::atomic_backend(),
		mpmc_queue<int>::is_lock_free() ? "yes" : "no");
	std::print("thread_pool default threads: {}\n\n",
		thread_pool::default_thread_count());

	// ---- mpmc_queue 用例 ----
	test_queue_basic();
	test_queue_perfect_forward();
	test_queue_multithread();
	test_queue_concurrent_produce_consume();
	test_queue_pop_waits_for_in_flight_write();
	test_queue_pop_tail_basic();
	test_queue_pop_tail_no_tombstone_growth();
	test_queue_pop_tail_does_not_wait();
	test_queue_pop_tail_steal_concurrent();
	test_queue_pop_tail_concurrent();

	// ---- mpmc_pool_resource 用例 ----
	test_pool_basic();
	test_pool_pmr_vector();
	test_pool_fallback_alignment();
	test_pool_fallback_large();
	test_pool_is_a_unsync_pool();
	test_pool_multithread();
	test_pool_release();

	// ---- thread_pool 用例 ----
	std::print("\n--- thread_pool ---\n");
	RUN_TEST(test_base_queue_sanity);
	RUN_TEST(test_pool_basic_invocation);
	RUN_TEST(test_pool_thread_count_and_parallelism);
	RUN_TEST(test_pool_dispatch_two_paths);
	RUN_TEST(test_pool_exception_stop_policy);
	RUN_TEST(test_pool_exception_continue_policy);
	RUN_TEST(test_pool_shutdown_cancel_pending);
	RUN_TEST(test_pool_shutdown_drain_pending);
	RUN_TEST(test_pool_raii_and_node_reclaim);
	RUN_TEST(test_pool_concurrent_submit_stress);

	std::print("\nmpmc_stats: live={} created={}\n",
		mpmc_stats::live_nodes(), mpmc_stats::created_nodes());
	if (g_failures == 0) {
		std::print("ALL TESTS PASSED\n");
		return 0;
	}
	std::print("{} CHECK(S) FAILED\n", g_failures);
	return 1;
}
