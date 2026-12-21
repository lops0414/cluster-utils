// ============================================================================
//  bench_cost.cpp —— 只测「代价」：R63 为了正确性付出去的那 9 项回退
//
//  对标 docs/FIXES.html 第 02 节「变慢的（都是拿体积/一次分配换的）」那张表。
//  这张表里的每一行都是一个**已知退步**，本程序的作用是给出它在当前机器上的
//  绝对值，好让后续优化有基线可打。
//
//  注意：数字与容器里 g++ 13 的那份不可比（编译器、std 实现、分配器都不同），
//  但同一台机器上「优化前 / 优化后」是同一条测量路径，可以比。
// ============================================================================
module;

module utils.property;
import std;
import utils.concurrency;

#include "bench_util.hpp"

using namespace common;
using bu::keep;
using bu::timeit;

namespace {

// 不装 host 的 Property 一律走「跨线程」分支：这正是 PeekCopy 最贵的路径。
struct ForeignHost final : PropertyHost {
	void RequestFrame() noexcept override {}
	[[nodiscard]] bool IsHostThread() const noexcept override { return false; }
};

ForeignHost g_foreign{};

std::wstring Payload43(wchar_t head) {
	std::wstring s(43, L'y');
	s[0] = head;
	return s;
}

void layout_section() {
	std::cout << std::format("\n=== C0：对象体积（拿体积换的那部分代价）===\n");
	std::cout << std::format("{:<52} {:10}\n", "sizeof", "bytes");
	std::cout << std::format("{:<52} {:10}\n", "Property<int>", sizeof(Property<int>));
	std::cout << std::format("{:<52} {:10}\n", "Property<std::wstring>", sizeof(Property<std::wstring>));
	std::cout << std::format("{:<52} {:10}\n", "Property<std::wstring&>（视图）", sizeof(Property<std::wstring&>));
	std::cout << std::format("{:<52} {:10}\n", "PropertyChangeQueue（2048 槽）", sizeof(PropertyChangeQueue));
}

void write_section() {
	bu::table t("C1：写路径（wstring 异值写 = 每次写发布一份新快照）");
	constexpr std::size_t N = 400000;

	{
		Property<std::wstring> p(std::wstring(L"the quick brown fox jumps over the lazy dog"));
		const std::wstring same(L"the quick brown fox jumps over the lazy dog");
		t.add("wstring 同值写（比较 43 字符，不发布）", timeit(N, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) { p = same; }
			keep(p.Get().size());
		}));
	}
	{
		Property<std::wstring> p(Payload43(L'a'));
		std::wstring v = Payload43(L'a');
		t.add("wstring 异值写（43 字符，每次一次分配）", timeit(N / 2, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				v[0] = wchar_t(L'a' + (i & 15));
				p = v;
			}
			keep(p.Get().size());
		}));
	}
	// R68：派发参数从"拷一份 committed_"改成"借当前快照"。
	// 43 字符 wstring 上一次派发原本要多付一次堆分配 + 一次 172 字节拷贝。
	{
		Property<std::wstring> p(Payload43(L'a'));
		int hits = 0;
		auto c = p.OnChanged([&hits](const std::wstring&) { ++hits; });
		std::wstring v = Payload43(L'a');
		t.add("wstring 异值写，1 订阅者（派发借快照）", timeit(N / 2, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				v[0] = wchar_t(L'a' + (i & 15));
				p = v;
			}
			keep(hits);
		}), "派发不拷贝 T，只借一次租约");
	}
	{
		Property<std::wstring> p(Payload43(L'a'));
		int hits = 0;
		std::vector<Connection> subs;
		for (int k = 0; k < 8; ++k) { subs.push_back(p.OnChanged([&hits](const std::wstring&) { ++hits; })); }
		std::wstring v = Payload43(L'a');
		t.add("wstring 异值写，8 订阅者", timeit(N / 2, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				v[0] = wchar_t(L'a' + (i & 15));
				p = v;
			}
			keep(hits);
		}));
	}
	{
		Property<int> p(0);
		t.add("int 异值写，0 订阅者", timeit(N * 4, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(p.Get());
		}));
	}
	{
		Property<int> p(0);
		int hits = 0;
		auto c = p.OnChanged([&hits](const int&) { ++hits; });
		t.add("int 异值写，1 订阅者（立即派发）", timeit(N, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(hits);
		}));
	}
	{
		Property<int> p(0);
		int hits = 0;
		std::vector<Connection> subs;
		for (int k = 0; k < 8; ++k) { subs.push_back(p.OnChanged([&hits](const int&) { ++hits; })); }
		t.add("int 异值写，8 订阅者（派发主路径）", timeit(N, 7, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(hits);
		}));
	}
	t.print();
}

void read_section() {
	bu::table t("C2：读路径（大类型跨线程读 = 取快照 + 一次拷贝）");
	constexpr std::size_t N = 4000000;

	Property<std::wstring> w[8];
	for (int k = 0; k < 8; ++k) { w[k] = Payload43(wchar_t(L'a' + k)); }
	Property<int> i0[8];
	Property<int> ih[8];
	for (int k = 0; k < 8; ++k) {
		i0[k] = 1000 + k;
		ih[k] = 1000 + k;
		ih[k].AttachHost(&g_foreign);
	}

	t.add("Get() 无 host（零拷贝）", timeit(N * 4, 7, [&](std::size_t n) {
		int s = 0;
		for (std::size_t i = 0; i < n; ++i) { s += i0[i & 7].Get(); }
		keep(s);
	}), "对照：裸读 0.15 ns");

	t.add("PeekCopy int（跨线程槽）", timeit(N * 4, 7, [&](std::size_t n) {
		int s = 0;
		for (std::size_t i = 0; i < n; ++i) { s += ih[i & 7].PeekCopy(); }
		keep(s);
	}));

	t.add("对照：裸拷贝一份 43 字符 wstring", timeit(N / 2, 7, [&](std::size_t n) {
		std::size_t s = 0;
		for (std::size_t i = 0; i < n; ++i) { const std::wstring copy = w[i & 7].Get(); s += copy.size(); }
		keep(s);
	}), "只有一次堆分配 + 172 字节拷贝");

	t.add("PeekCopy wstring（跨线程，43 字符）", timeit(N / 2, 7, [&](std::size_t n) {
		std::size_t s = 0;
		for (std::size_t i = 0; i < n; ++i) { s += w[i & 7].PeekCopy().size(); }
		keep(s);
	}), "一次快照取用 + 一次堆分配");

	t.add("operator T() wstring（同上，别名）", timeit(N / 2, 7, [&](std::size_t n) {
		std::size_t s = 0;
		for (std::size_t i = 0; i < n; ++i) { s += std::wstring(w[i & 7]).size(); }
		keep(s);
	}));

	// R67：租约路径 —— 不拷贝，只认领一次、归还一次。
	t.add("PeekLease wstring（跨线程，零拷贝）", timeit(N / 2, 7, [&](std::size_t n) {
		std::size_t s = 0;
		for (std::size_t i = 0; i < n; ++i) {
			auto lease = w[i & 7].PeekLease();
			s += lease ? lease->size() : 0;
		}
		keep(s);
	}), "两次指针比较 + 两条 CAS，无堆分配");

	t.add("PeekLease int（跨线程槽）", timeit(N * 4, 7, [&](std::size_t n) {
		int s = 0;
		for (std::size_t i = 0; i < n; ++i) {
			auto lease = ih[i & 7].PeekLease();
			s += *lease;
		}
		keep(s);
	}));

	// 对照：租约在"同一个快照上连读 8 次"时的摊薄成本（认领一次、读多次）。
	t.add("PeekLease 一次认领读 8 次（摊薄）", timeit(N / 2, 7, [&](std::size_t n) {
		std::size_t s = 0;
		for (std::size_t i = 0; i < n; ++i) {
			auto lease = w[i & 7].PeekLease();
			for (int k = 0; k < 8; ++k) { s += lease->size() + static_cast<std::size_t>(k); }
		}
		keep(s);
	}));
	t.print();
}

void subscribe_section() {
	bu::table t("C3：订阅表（注册是整表重建？派发要不要多跳一次指针）");
	constexpr std::size_t N = 20000;

	for (int count : { 1, 2, 4, 8, 16 }) {
		static std::vector<bu::sample> unused;
		const std::string name = std::format("注册 {} 个订阅者（一次性）", count);
		t.add(name.c_str(), timeit(N, 5, [count](std::size_t n) {
			for (std::size_t r = 0; r < n; ++r) {
				Property<int> p(0);
				std::vector<Connection> subs;
				subs.reserve(static_cast<std::size_t>(count));
				for (int k = 0; k < count; ++k) { subs.push_back(p.OnChanged([](const int&) {})); }
				keep(subs.size());
			}
		}));
	}

	t.add("注册 1 + 断开 1（一组）", timeit(N * 4, 5, [](std::size_t n) {
		Property<int> p(0);
		for (std::size_t r = 0; r < n; ++r) {
			auto c = p.OnChanged([](const int&) {});
			c.Disconnect();
		}
	}));

	t.add("OnChanged 注册 + Connection 析构断开", timeit(N * 4, 5, [](std::size_t n) {
		Property<int> p(0);
		for (std::size_t r = 0; r < n; ++r) {
			auto c = p.OnChanged([](const int&) {});
			keep(c.Connected());
		}
	}));
	t.print();
}

void churn_section() {
	bu::table t("C4：churn 之后的派发成本（修复前后都该是平的）");
	constexpr std::size_t N = 300000;

	auto dispatch_cost = [](int churn) {
		Property<int> p(0);
		for (int k = 0; k < churn; ++k) {
			[[maybe_unused]] auto c = p.OnChanged([](const int&) {});
		}
		int hits = 0;
		[[maybe_unused]] auto live = p.OnChanged([&hits](const int&) { ++hits; });
		return timeit(N, 5, [&](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(hits);
		});
	};

	t.add("churn=0   派发一次", dispatch_cost(0));
	t.add("churn=64  派发一次", dispatch_cost(64));
	t.add("churn=512 派发一次", dispatch_cost(512));
	t.print();
}

void ctor_section() {
	bu::table t("C5：构造（带 onDirty 要多一次 Cold 分配）");
	constexpr std::size_t N = 200000;
	alignas(Property<int>) static unsigned char buf[sizeof(Property<int>) * 4];

	t.add("Property<int>(0)", timeit(N, 7, [](std::size_t n) {
		for (std::size_t i = 0; i < n; ++i) {
			auto* p = ::new (buf) Property<int>(int(i));
			keep(p->Attached());
			p->~Property();
		}
	}));

	t.add("Property<int>(0, onDirty)", timeit(N, 7, [](std::size_t n) {
		for (std::size_t i = 0; i < n; ++i) {
			auto* p = ::new (buf) Property<int>(int(i), [] {});
			keep(p->Attached());
			p->~Property();
		}
	}));
	t.print();
}

void queue_section() {
	bu::table t("C6：帧尾队列（Post 一条 / MPSC 吞吐）");
	static PropertyChangeQueue queue;
	SetDefaultPropertyDispatchQueue(&queue);
	constexpr std::size_t N = 200000;

	t.add("Post 1 条 + Drain 1 条", timeit(N, 5, [](std::size_t n) {
		Property<int> p(0);
		int hits = 0;
		[[maybe_unused]] auto c = p.OnChanged([&hits](const int&) { ++hits; });
		for (std::size_t i = 0; i < n; ++i) {
			p = int(i * 2 + 1);
			queue.Drain();
		}
		keep(hits);
	}));

	SetDefaultPropertyDispatchQueue(nullptr);
	t.print();

	// MPSC：4 个生产者同时 Post 到同一个队列，主线程持续 Drain，固定时间窗。
	//
	// 第一版把"结束条件"写成 `posted > 200 万`，而 posted 只在生产者退出时才累加，
	// 生产者又在等 stop —— 自锁。改成跑固定时间窗，只统计**成功入队**的次数。
	{
		static PropertyChangeQueue q2;
		constexpr int kProducers = 4;
		constexpr auto kWindow = std::chrono::milliseconds(400);

		std::atomic<bool> stop{ false };
		std::atomic<std::uint64_t> attempts{ 0 };
		std::vector<std::thread> producers;
		producers.reserve(kProducers);

		std::uint64_t dispatched = 0;
		q2.SetSink([](void* ctx, PropertyDispatchItem*) {
			++*static_cast<std::uint64_t*>(ctx);
		}, &dispatched);

		std::atomic<std::uint64_t> accepted{ 0 };
		for (int k = 0; k < kProducers; ++k) {
			producers.emplace_back([&] {
				auto keepAlive = std::make_shared<std::atomic<bool>>(false);
				PropertyDispatchItem view;
				view.context = nullptr;
				view.dispatch = +[](void*) {};
				std::uint64_t ok = 0;
				while (!stop.load(std::memory_order_relaxed)) {
					if (q2.Post(view, 0, keepAlive)) { ++ok; }
					++attempts;
				}
				accepted.fetch_add(ok, std::memory_order_relaxed);
			});
		}

		const auto t0 = bu::Clock::now();
		while (std::chrono::steady_clock::now() - t0 < kWindow) {
			q2.Drain();
		}
		const auto t1 = bu::Clock::now();
		stop.store(true);
		for (auto& th : producers) { th.join(); }
		q2.Drain();

		const double sec = std::chrono::duration<double>(t1 - t0).count();
		const double total = static_cast<double>(accepted.load());
		std::cout << std::format("\nMPSC {} 生产者：{:.3} M Post/s（{:.1} ns/成功入队），尝试 {} 次，派发 {} 次\n", kProducers, total / sec / 1e6, sec / std::max(total, 1.0) * 1e9,
			static_cast<unsigned long long>(attempts.load()),
			static_cast<unsigned long long>(dispatched));
		keep(dispatched);
	}
}

}  // namespace

extern "C++" int main() {
	bu::init_console();
	std::cout << std::format("### bench_cost —— 「代价」基线（MSVC 19.52 / C++23 modules / Release）\n");

	layout_section();
	write_section();
	read_section();
	subscribe_section();
	churn_section();
	ctor_section();
	queue_section();
	return 0;
}
