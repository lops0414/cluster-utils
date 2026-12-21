// @brief 组件性能基准：property / concurrency / console / timer（不含 aver 断言设施）。
module;

module utils.property;
import std;
import utils.concurrency;
import utils.console;
import utils.timer;

#include "bench_util.hpp"

using namespace async;
using namespace common;
using bu::keep;
using bu::timeit;

namespace {

struct alignas(16) pair16 {
	std::uint64_t a{};
	std::uint64_t b{};
	bool operator==(const pair16&) const = default;
};

struct ForeignHost final : PropertyHost {
	void RequestFrame() noexcept override {}
	[[nodiscard]] bool IsHostThread() const noexcept override { return false; }
};

struct DiscardBuf final : std::streambuf {
	int overflow(int c) override { return c; }
};

std::wstring Payload43(wchar_t first) {
	std::wstring s(43, L'x');
	s[0] = first;
	return s;
}

void property_section() {
	std::cout << std::format("\n=== property：布局 ===\n");
	std::cout << std::format("sizeof(Property<int>)          = {} B\n", sizeof(Property<int>));
	std::cout << std::format("sizeof(Property<std::wstring>) = {} B\n", sizeof(Property<std::wstring>));

	constexpr std::size_t N = 400000;
	bu::table t("property：核心操作");

	{
		Property<int> p[8];
		for (int k = 0; k < 8; ++k) { p[k] = 1000 + k; }
		t.add("Get() int（宿主线程，零拷贝）", timeit(N * 4, 7, [&](std::size_t n) {
			int s = 0;
			for (std::size_t i = 0; i < n; ++i) { s += p[i & 7].Get(); }
			keep(s);
		}));
	}
	{
		Property<std::wstring> p[8];
		for (int k = 0; k < 8; ++k) { p[k] = Payload43(wchar_t(L'a' + k)); }
		t.add("PeekLease wstring（跨线程，零拷贝）", timeit(N / 2, 7, [&](std::size_t n) {
			std::size_t s = 0;
			for (std::size_t i = 0; i < n; ++i) {
				auto lease = p[i & 7].PeekLease();
				s += lease ? lease->size() : 0;
			}
			keep(s);
		}));
	}
	{
		Property<std::wstring> p(Payload43(L'a'));
		const std::wstring same = Payload43(L'a');
		t.add("wstring 同值写（只比较，不发布）", timeit(N, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) { p = same; }
			keep(p.Get().size());
		}));
	}
	{
		Property<std::wstring> p(Payload43(L'a'));
		std::wstring v = Payload43(L'a');
		t.add("wstring 异值写（发布新快照）", timeit(N / 2, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				v[0] = wchar_t(L'a' + (i & 15));
				p = v;
			}
			keep(p.Get().size());
		}));
	}
	{
		Property<std::wstring> p(Payload43(L'a'));
		int hits = 0;
		auto c = p.OnChanged([&hits](const std::wstring&) { ++hits; });
		std::wstring v = Payload43(L'a');
		t.add("wstring 异值写 + 1 订阅者派发", timeit(N / 2, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				v[0] = wchar_t(L'a' + (i & 15));
				p = v;
			}
			keep(hits);
		}));
	}
	{
		Property<int> p(0);
		t.add("OnChanged 注册 + 断开（1 组）", timeit(80000, 5, [&](std::size_t n) {
			for (std::size_t r = 0; r < n; ++r) {
				auto c = p.OnChanged([](const int&) {});
				c.Disconnect();
			}
		}));
	}
	{
		Property<int> p(0);
		for (int k = 0; k < 512; ++k) { [[maybe_unused]] auto c = p.OnChanged([](const int&) {}); }
		int hits = 0;
		[[maybe_unused]] auto live = p.OnChanged([&hits](const int&) { ++hits; });
		t.add("churn=512 后派发 1 次", timeit(300000, 5, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(hits);
		}));
	}
	t.print();
}

void concurrency_section() {
	std::cout << std::format("\n=== concurrency：后端 ===\n");
#if defined(_MSC_VER)
# if defined(_M_ARM64) || defined(_M_ARM64EC)
	const char* backend = "MSVC intrinsic (ARM64 ldaxp/stlxp)";
# else
	const char* backend = "MSVC intrinsic (lock cmpxchg16b)";
# endif
#elif defined(__aarch64__) || defined(_M_ARM64)
	const char* backend = "AArch64 __atomic (casp / ldaxp+stlxp)";
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
	const char* backend = "GCC __sync (lock cmpxchg16b)";
#else
	const char* backend = "std::atomic_ref<16B>";
#endif
	std::cout << std::format("atomic16 backend = {}, is_lock_free = {}\n", backend, int(mpmc_queue<int>::is_lock_free()));

	bu::table t("concurrency：单线程原语");

	{
		atomic16<pair16> atom{};
		pair16 cur{};
		t.add("atomic16 CAS 成功（16 B）", timeit(2000000, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				pair16 next{ cur.a + 1, cur.b };
				pair16 expected = cur;
				if (atom.compare_exchange_strong(expected, next)) { cur = next; }
			}
			keep(cur.a);
		}));
	}
	{
		mpmc_queue<int> q;
		t.add("mpmc_queue<int> push + pop（单线程一对）", timeit(200000, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				q.push(int(i));
				auto out = q.pop();
				keep(out ? *out : 0);
			}
		}));
	}
	{
		mpmc_queue<int> q;
		std::vector<int> chunk;
		chunk.reserve(256);
		t.add("mpmc_queue push + pop_chunk(256)（ns/批，256 元素）", timeit(4000, 5, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				for (int k = 0; k < 256; ++k) { q.push(k); }
				for (int k = 0; k < 256; ++k) {
					auto item = q.pop();
					if (!item) break;
					chunk.push_back(std::move(*item));
				}
				keep(chunk.size());
			}
		}));
	}
	{
		mpmc_pool_resource pool;
		t.add("mpmc_pool_resource alloc + dealloc 64 B", timeit(1000000, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				void* p = pool.allocate(64, 8);
				pool.deallocate(p, 64, 8);
			}
		}));
	}

	// 多生产者 / 多消费者吞吐（固定时间窗）。
	{
		constexpr int P = 4, C = 4;
		constexpr auto window = std::chrono::milliseconds(400);
		mpmc_queue<int> q;
		std::atomic<bool> stop{ false };
		std::atomic<std::uint64_t> pushes{ 0 }, pops{ 0 };
		std::vector<std::thread> threads;
		for (int i = 0; i < P; ++i) {
			threads.emplace_back([&, i] {
				std::uint64_t local = 0;
				int v = i * 1000000;
				while (!stop.load(std::memory_order_relaxed)) { q.push(++v); ++local; }
				pushes.fetch_add(local, std::memory_order_relaxed);
			});
		}
		for (int i = 0; i < C; ++i) {
			threads.emplace_back([&] {
				std::uint64_t local = 0;
				while (!stop.load(std::memory_order_relaxed)) {
					auto out = q.pop();
					if (out) { ++local; }
					else { std::this_thread::yield(); }
				}
				while (q.pop()) { ++local; }
				pops.fetch_add(local, std::memory_order_relaxed);
			});
		}
		std::this_thread::sleep_for(window);
		stop.store(true, std::memory_order_relaxed);
		for (auto& th : threads) { th.join(); }
		const double sec = std::chrono::duration<double>(window).count();
		std::cout << std::format("\n=== concurrency：4 生产者 / 4 消费者（400 ms 窗口）===\n");
		std::cout << std::format("push = {:.2} M ops/s, pop = {:.2} M ops/s（统计到 {} push / {} pop）\n", double(pushes.load()) / sec / 1e6, double(pops.load()) / sec / 1e6,
			static_cast<unsigned long long>(pushes.load()),
			static_cast<unsigned long long>(pops.load()));
	}

	// thread_pool：提交 + 完成空任务。
	{
		thread_pool pool;
		constexpr std::size_t N = 20000;
		t.add("thread_pool enqueue + wait_for_idle（空任务/个）", timeit(N, 5, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) { [[maybe_unused]] auto submitted = pool.enqueue([] {}); }
			pool.wait_for_idle();
		}), "硬件线程数");
	}
	t.print();
}

void console_section() {
	DiscardBuf buf;
	std::ostream sink(&buf);
	auto& log = utils::log();
	log.source_location = false;
	log.cout_color = "";
	log.cerr_color = "";

	bu::table t("console：异步日志");
	constexpr std::size_t N = 2000;

	t.add("单条 enqueue + wait（含后台打印，ns/条）", timeit(N, 3, [&](std::size_t n) {
		for (std::size_t i = 0; i < n; ++i) {
			utils::console(sink, "value={} tag={}", i, i).wait();
		}
	}));

	constexpr std::size_t B = 4000;
	t.add("批量 enqueue，最后统一 wait（ns/条）", timeit(B, 3, [&](std::size_t n) {
		std::vector<utils::log_future> futures;
		futures.reserve(n);
		for (std::size_t i = 0; i < n; ++i) {
			futures.push_back(utils::console(sink, "value={} tag={}", i, i));
		}
		for (auto& f : futures) { f.wait(); }
	}));
	t.print();
}

void timer_section() {
	ThreadTimer timer;

	bu::table t("timer：注册 / 取消");
	constexpr std::size_t N = 5000;

	t.add("setTimeout(10 s) + clearTimeout（一对）", timeit(N, 5, [&](std::size_t n) {
		for (std::size_t i = 0; i < n; ++i) {
			auto h = timer.setTimeout([] {}, 10000);
			timer.clearTimeout(h);
		}
	}));

	t.add("setInterval(10 s) + clearInterval（一对）", timeit(N, 5, [&](std::size_t n) {
		for (std::size_t i = 0; i < n; ++i) {
			auto h = timer.setInterval([] {}, 10000);
			timer.clearInterval(h);
		}
	}));
	t.print();

	// 触发延迟与周期抖动：真实 wait 一个超时任务。
	std::cout << std::format("\n=== timer：触发延迟与周期稳定性 ===\n");
	{
		constexpr auto delay = std::chrono::milliseconds(30);
		std::atomic<bu::Clock::time_point> fired{};
		std::atomic<bool> done{ false };
		auto t0 = bu::Clock::now();
		auto tp = t0 + delay;
		[[maybe_unused]] auto handle = timer.setTimeout([&] {
			fired.store(bu::Clock::now(), std::memory_order_release);
			done.store(true, std::memory_order_release);
		}, delay);
		while (!done.load(std::memory_order_acquire)) { std::this_thread::sleep_for(std::chrono::microseconds(50)); }
		const double late_us = std::chrono::duration<double, std::micro>(fired.load() - tp).count();
		std::cout << std::format("setTimeout(30 ms) 实际触发相对目标 : {:+.1} us\n", late_us);
	}

	{
		constexpr auto period = std::chrono::milliseconds(5);
		std::vector<bu::Clock::time_point> stamps;
		std::mutex stamp_mutex;
		std::atomic<int> count{ 0 };
		IntervalHandle handle;
		handle = timer.setInterval([&] {
			{
				std::lock_guard<std::mutex> lock(stamp_mutex);
				stamps.push_back(bu::Clock::now());
			}
			if (count.fetch_add(1) + 1 >= 20) { timer.clearInterval(handle); }
		}, period);
		const auto deadline = bu::Clock::now() + std::chrono::seconds(3);
		while (count.load() < 20 && bu::Clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		std::lock_guard<std::mutex> lock(stamp_mutex);
		std::vector<double> intervals;
		for (std::size_t i = 1; i < stamps.size(); ++i) {
			intervals.push_back(std::chrono::duration<double, std::micro>(stamps[i] - stamps[i - 1]).count());
		}
		if (!intervals.empty()) {
			double sum = 0.0, lo = 1e18, hi = 0.0;
			for (double v : intervals) { sum += v; lo = std::min(lo, v); hi = std::max(hi, v); }
			std::cout << std::format("setInterval(5 ms)，20 次触发间隔 : min {:.0} us / mean {:.0} us / max {:.0} us\n", lo, sum / intervals.size(), hi);
		}
	}
}

}  // namespace

extern "C++" int main() {
	bu::init_console();
	std::cout << std::format("=== cluster-utils 组件性能基准（排除 aver::verify）===\n");
	property_section();
	concurrency_section();
	console_section();
	timer_section();
	return 0;
}
