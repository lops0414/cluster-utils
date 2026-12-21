// ============================================================================
//  bench_core.cpp —— Property<T> 值模式：构造 / 读 / 写 / 订阅 / 批量
//  每个用例都保证「条件成立」，不会触发 aver::verify 终止。
// ============================================================================
module;

module utils.property;
import std;
import utils.aver;
import utils.concurrency;

#include "bench_util.hpp"

using namespace common;
using bu::keep;
using bu::timeit;

namespace {

struct TestHost final : PropertyHost {
	explicit TestHost(bool hostThread) : hostThread_(hostThread) {}
	void RequestFrame() noexcept override { frames.fetch_add(1, std::memory_order_relaxed); }
	[[nodiscard]] bool IsHostThread() const noexcept override { return hostThread_; }
	std::atomic<int> frames{ 0 };

private:
	bool hostThread_;
};

TestHost g_host{ true };    // 假装自己是宿主线程
TestHost g_other{ false };  // 假装自己是工作线程

struct Big {
	char data[64]{};
	bool operator==(const Big& other) const { return std::memcmp(data, other.data, sizeof data) == 0; }
};

// 给「注册 N 个订阅者」用的极小回调
struct Sink {
	int hits = 0;
	void operator()(const int&) { ++hits; }
};

constexpr std::size_t kCtorIters = 300000;

}  // namespace

extern "C++" int main() {
	bu::init_console();
	std::cout << std::format("=== 组 0：对象布局（这决定了 cache 压力）===\n");
	std::cout << std::format("sizeof(Property<int>)            = {:4} B   alignof={}\n", sizeof(Property<int>), alignof(Property<int>));
	std::cout << std::format("sizeof(Property<double>)         = {:4} B\n", sizeof(Property<double>));
	std::cout << std::format("sizeof(Property<Big/64B>)        = {:4} B\n", sizeof(Property<Big>));
	std::cout << std::format("sizeof(Property<std::wstring>)   = {:4} B\n", sizeof(Property<std::wstring>));
	std::cout << std::format("sizeof(Property<std::wstring&>)  = {:4} B  (视图，两个 std::function)\n", sizeof(Property<std::wstring&>));
	std::cout << std::format("sizeof(PropertyChangeQueue)      = {:4} B  (2048 槽)\n", sizeof(PropertyChangeQueue));
	std::cout << std::format("sizeof(LifetimeToken)            = {:4} B\n", sizeof(LifetimeToken));
	std::cout << std::format("sizeof(Connection)               = {:4} B\n", sizeof(Connection));

	// ---------------------------------------------------------------- 构造
	{
		bu::table t("组 1：构造 + 析构（placement new / 显式析构，含全部重载）");
		// 缓冲区的尺寸和对齐要按"最大的那个 Property"来算，而不是按 Property<int>：
		// R64 把 Property<int> 从 80 B 压到 56 B、alignof 从 16 降到 8，原来的
		// alignas(Property<int>) + sizeof(Property<int>)*8 缓冲区就既不够大也不够对齐，
		// placement new 一个 Property<vector<int>> 会直接踩到界外。
		alignas(64) static unsigned char buf[1024];
		alignas(64) static unsigned char wbuf[1024];

		t.add("默认构造 Property<int>()", timeit(kCtorIters, 7, [](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				auto* p = ::new (buf + (i & 7) * sizeof(Property<int>)) Property<int>();
				keep(p->Attached());
				p->~Property();
			}
		}));

		t.add("Property<int>(42)", timeit(kCtorIters, 7, [](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				auto* p = ::new (buf + (i & 7) * sizeof(Property<int>)) Property<int>(int(i));
				keep(p->Attached());
				p->~Property();
			}
		}));

		t.add("Property<int>(42, onDirty)  ← 内联 PropertyCallback", timeit(kCtorIters, 7, [](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				auto* p = ::new (buf + (i & 7) * sizeof(Property<int>)) Property<int>(int(i), [] {});
				keep(p->Attached());
				p->~Property();
			}
		}));

		t.add("Property<int>(42, onDirty, cmp)", timeit(kCtorIters, 7, [](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				auto* p = ::new (buf + (i & 7) * sizeof(Property<int>)) Property<int>(
					int(i), [] {}, +[](const int& a, const int& b) { return a == b; });
				keep(p->Attached());
				p->~Property();
			}
		}));

		t.add("Property<int>(short)  ← 转换构造", timeit(kCtorIters, 7, [](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				auto* p = ::new (buf + (i & 7) * sizeof(Property<int>)) Property<int>(static_cast<short>(i));
				keep(p->Attached());
				p->~Property();
			}
		}));

		t.add("Property<vector<int>>{1,2,3} ← initializer_list", timeit(kCtorIters / 4, 7, [](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				auto* p = ::new (buf) Property<std::vector<int>>({ 1, 2, 3 });
				keep(p->Attached());
				p->~Property();
			}
		}));

		t.add("Property<wstring>(L\"hello world\")", timeit(kCtorIters / 4, 7, [](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				auto* p = ::new (wbuf + (i & 7) * sizeof(Property<std::wstring>))
					Property<std::wstring>(std::wstring(L"hello world"));
				keep(p->Attached());
				p->~Property();
			}
		}));

		t.add("move ctor（detached，含一次 verify）", timeit(kCtorIters, 7, [](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				auto* a = ::new (buf) Property<int>(int(i));
				auto* b = ::new (buf + sizeof(Property<int>)) Property<int>(std::move(*a));
				keep(b->Attached());
				a->~Property();
				b->~Property();
			}
		}));
		t.print();
	}

	// ---------------------------------------------------------------- 读
	{
		bu::table t("组 2：读路径（Get / operator T / PeekCopy / operator->）");
		// 8 个实例轮转：地址随 i 变化，编译器无法把 load 提升到循环外，
		// 也无法合并成一次读 —— 这是「一堆属性轮流读」的真实形状。
		Property<int> ring[8];
		for (int k = 0; k < 8; ++k) ring[k] = 1000 + k;
		Property<int> hring[8];
		for (int k = 0; k < 8; ++k) { hring[k] = 1000 + k; hring[k].AttachHost(&g_host); }
		int raw[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

		Property<std::wstring> wring[8];
		for (int k = 0; k < 8; ++k) wring[k] = std::wstring(L"the quick brown fox jumps over the lazy dog");
		Property<std::wstring> whring[8];
		for (int k = 0; k < 8; ++k) {
			whring[k] = std::wstring(L"the quick brown fox jumps over the lazy dog");
			whring[k].AttachHost(&g_host);
		}

		t.add("基线：裸 int 数组读 + 累加", timeit(30000000, 7, [&](std::size_t n) {
			int s = 0;
			for (std::size_t i = 0; i < n; ++i) { s += raw[i & 7]; }
			keep(s);
		}), "同结构的对照组");

		t.add("Get()        无 host（短路 verify）", timeit(30000000, 7, [&](std::size_t n) {
			int s = 0;
			for (std::size_t i = 0; i < n; ++i) { s += ring[i & 7].Get(); }
			keep(s);
		}), "零拷贝，返回 const T&");

		t.add("Get()        有 host（虚函数 IsHostThread）", timeit(30000000, 7, [&](std::size_t n) {
			int s = 0;
			for (std::size_t i = 0; i < n; ++i) { s += hring[i & 7].Get(); }
			keep(s);
		}), "多一次虚调用");

		t.add("operator->()", timeit(30000000, 7, [&](std::size_t n) {
			int s = 0;
			for (std::size_t i = 0; i < n; ++i) { s += *hring[i & 7].operator->(); }
			keep(s);
		}));

		t.add("PeekCopy()   int，宿主线程（直读 committed_）", timeit(30000000, 7, [&](std::size_t n) {
			int s = 0;
			for (std::size_t i = 0; i < n; ++i) { s += hring[i & 7].PeekCopy(); }
			keep(s);
		}));

		t.add("PeekCopy()   int，无 host（走 seqlock 槽）", timeit(30000000, 7, [&](std::size_t n) {
			int s = 0;
			for (std::size_t i = 0; i < n; ++i) { s += ring[i & 7].PeekCopy(); }
			keep(s);
		}), "seq load + 值 load + 复核");

		t.add("operator T() int，无 host（= PeekCopy）", timeit(30000000, 7, [&](std::size_t n) {
			int s = 0;
			for (std::size_t i = 0; i < n; ++i) { s += int(ring[i & 7]); }
			keep(s);
		}));

		t.add("PeekCopy()   wstring，宿主线程（拷贝 43 字符）", timeit(5000000, 7, [&](std::size_t n) {
			std::size_t s = 0;
			for (std::size_t i = 0; i < n; ++i) { s += whring[i & 7].PeekCopy().size(); }
			keep(s);
		}), "每次一次堆分配");

		t.add("PeekCopy()   wstring，无 host（seqlock 双槽拷贝）", timeit(5000000, 7, [&](std::size_t n) {
			std::size_t s = 0;
			for (std::size_t i = 0; i < n; ++i) { s += wring[i & 7].PeekCopy().size(); }
			keep(s);
		}), "多两次 seq acquire");
		t.print();
	}

	// ---------------------------------------------------------------- 写
	{
		bu::table t("组 3：写路径（同值 / 异值 / 订阅者数量 / 静默写）");
		constexpr std::size_t N = 3000000;

		t.add("operator= 同值 int（compare 命中 → 直接返回）", timeit(N, 7, [](std::size_t n) {
			Property<int> p(7);
			for (std::size_t i = 0; i < n; ++i) { p = 7; }
			keep(p.Get());
		}), "UI 每帧同步的主路径");

		t.add("operator= 异值 int，无订阅者", timeit(N, 7, [](std::size_t n) {
			Property<int> p(0);
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(p.Get());
		}));

		t.add("operator= 异值 int，1 订阅者（立即派发）", timeit(N / 3, 7, [](std::size_t n) {
			Property<int> p(0);
			int hits = 0;
			auto c = p.OnChanged([&hits](const int&) { ++hits; });
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(hits);
		}));

		t.add("operator= 异值 int，8 订阅者（内联槽满）", timeit(N / 3, 7, [](std::size_t n) {
			Property<int> p(0);
			int hits = 0;
			std::vector<Connection> subs;
			for (int k = 0; k < 8; ++k) {
				subs.push_back(p.OnChanged([&hits](const int&) { ++hits; }));
			}
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(hits);
		}));

		t.add("operator= 异值 int，9 订阅者（1 个进堆链）", timeit(N / 3, 7, [](std::size_t n) {
			Property<int> p(0);
			int hits = 0;
			std::vector<Connection> subs;
			for (int k = 0; k < 9; ++k) {
				subs.push_back(p.OnChanged([&hits](const int&) { ++hits; }));
			}
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(hits);
		}));

		t.add("operator= 同值 int，8 订阅者（不派发）", timeit(N, 7, [](std::size_t n) {
			Property<int> p(7);
			int hits = 0;
			std::vector<Connection> subs;
			for (int k = 0; k < 8; ++k) {
				subs.push_back(p.OnChanged([&hits](const int&) { ++hits; }));
			}
			for (std::size_t i = 0; i < n; ++i) { p = 7; }
			keep(hits);
		}));

		t.add("Mutate(v += 1)", timeit(N / 3, 7, [](std::size_t n) {
			Property<int> p(0);
			for (std::size_t i = 0; i < n; ++i) { p.Mutate([](int& v) { v += 1; }); }
			keep(p.Get());
		}));

		t.add("Mutate 返回值（int → int）", timeit(N / 3, 7, [](std::size_t n) {
			Property<int> p(0);
			int last = 0;
			for (std::size_t i = 0; i < n; ++i) { last = p.Mutate([](int& v) { return ++v; }); }
			keep(last);
		}));

		t.add("StoreSilently（不标脏不派发）", timeit(N, 7, [](std::size_t n) {
			Property<int> p(0);
			p.AttachHost(&g_host);
			for (std::size_t i = 0; i < n; ++i) { p.StoreSilently(int(i * 2 + 1)); }
			keep(p.Get());
		}));

		t.add("MutateSilently（不标脏不派发）", timeit(N, 7, [](std::size_t n) {
			Property<int> p(0);
			p.AttachHost(&g_host);
			for (std::size_t i = 0; i < n; ++i) { p.MutateSilently([](int& v) { ++v; }); }
			keep(p.Get());
		}));

		t.add("Touch() 无订阅者", timeit(N, 7, [](std::size_t n) {
			Property<int> p(7);
			for (std::size_t i = 0; i < n; ++i) { p.Touch(); }
		}));

		t.add("Touch() 1 订阅者（强制派发，不看值）", timeit(N / 3, 7, [](std::size_t n) {
			Property<int> p(7);
			int hits = 0;
			auto c = p.OnChanged([&hits](const int&) { ++hits; });
			for (std::size_t i = 0; i < n; ++i) { p.Touch(); }
			keep(hits);
		}));

		t.add("CommitPending（无脏 → 立即 false）", timeit(N, 7, [](std::size_t n) {
			Property<int> p(7);
			p.AttachHost(&g_host);
			for (std::size_t i = 0; i < n; ++i) { keep(p.CommitPending()); }
		}));

		t.add("跨线程写（has host，走 RequestFrame）", timeit(N / 3, 7, [](std::size_t n) {
			Property<int> p(0);
			p.AttachHost(&g_other);
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(p.ForeignWriterSeen());
		}), "每写一次 RequestFrame");

		t.add("wstring 同值写（比较 43 字符）", timeit(N / 4, 7, [](std::size_t n) {
			Property<std::wstring> p(std::wstring(L"the quick brown fox jumps over the lazy dog"));
			const std::wstring same(L"the quick brown fox jumps over the lazy dog");
			for (std::size_t i = 0; i < n; ++i) { p = same; }
			keep(p.Get().size());
		}));

		t.add("wstring 异值写（seqlock 双槽复制）", timeit(N / 8, 7, [](std::size_t n) {
			Property<std::wstring> p(std::wstring(L"x"));
			std::wstring v;
			v.reserve(64);
			for (std::size_t i = 0; i < n; ++i) {
				v.assign(43, wchar_t(L'a' + (i & 15)));
				p = v;
			}
			keep(p.Get().size());
		}));
		t.print();
	}

	// ---------------------------------------------------------------- 订阅
	{
		bu::table t("组 4：订阅 / 注销 / 拦截器 / 计数器");
		constexpr std::size_t N = 400000;

		t.add("OnChanged 注册 + Connection 析构断开", timeit(N, 7, [](std::size_t n) {
			Property<int> p(0);
			for (std::size_t i = 0; i < n; ++i) {
				auto c = p.OnChanged([](const int&) {});
				keep(c.Connected());
			}
		}), "每次 1 个 shared_ptr 分配");

		t.add("OnChanged 注册 8 个（内联槽）", timeit(N / 8, 7, [](std::size_t n) {
			for (std::size_t r = 0; r < n; ++r) {
				Property<int> p(0);
				std::vector<Connection> subs;
				for (int k = 0; k < 8; ++k) subs.push_back(p.OnChanged([](const int&) {}));
				keep(subs.size());
			}
		}));

		t.add("OnChanged 注册 9 个（第 9 个进堆链）", timeit(N / 9, 7, [](std::size_t n) {
			for (std::size_t r = 0; r < n; ++r) {
				Property<int> p(0);
				std::vector<Connection> subs;
				for (int k = 0; k < 9; ++k) subs.push_back(p.OnChanged([](const int&) {}));
				keep(subs.size());
			}
		}));

		t.add("BindOnDirty + RemoveOnDirty", timeit(N, 7, [](std::size_t n) {
			Property<int> p(0);
			for (std::size_t i = 0; i < n; ++i) {
				auto tok = p.BindOnDirty([] {});
				keep(p.RemoveOnDirty(tok));
			}
		}));

		t.add("AddOnDirty 叠加 4 个（走 extraCallbacks_ 堆链）", timeit(N / 4, 7, [](std::size_t n) {
			for (std::size_t r = 0; r < n; ++r) {
				Property<int> p(0);
				for (int k = 0; k < 4; ++k) keep(p.AddOnDirty([] {}).id);
			}
		}));

		t.add("SetWriteInterceptor 后写（拦截器放行）", timeit(N, 7, [](std::size_t n) {
			Property<int> p(0);
			p.SetWriteInterceptor([](const int&) { return false; });
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(p.Get());
		}), "每写一次 std::function 间接调用");

		t.add("SetWriteInterceptor 后写（拦截器吞掉）", timeit(N, 7, [](std::size_t n) {
			Property<int> p(0);
			p.SetWriteInterceptor([](const int&) { return true; });
			for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
			keep(p.Get());
		}));

		t.add("ChangedSubscriberCount()（遍历 8 槽）", timeit(N, 7, [](std::size_t n) {
			Property<int> p(0);
			auto c = p.OnChanged([](const int&) {});
			for (std::size_t i = 0; i < n; ++i) { keep(p.ChangedSubscriberCount()); }
		}));

		t.add("RejectedCount()（需 registry 存在）", timeit(N, 7, [](std::size_t n) {
			Property<int> p(0);
			auto c = p.OnChanged([](const int&) {});
			for (std::size_t i = 0; i < n; ++i) { keep(p.RejectedCount()); }
		}));
		t.print();
	}

	// ---------------------------------------------------------------- 批量
	{
		bu::table t("组 5：批量提交 property::BatchBegin/BatchEnd/all");
		constexpr std::size_t N = 2000000;
		t.add("BatchBegin + BatchEnd", timeit(N, 7, [](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) {
				property::BatchBegin();
				property::BatchEnd();
			}
		}));
		t.add("property::all(空 lambda)", timeit(N, 7, [](std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) { property::all([] {}); }
		}));
		t.print();
	}

	// ---------------------------------------------------------------- 死槽累积
	{
		bu::table t("组 6：反复注册/断开后的「死槽」对派发成本的影响");
		constexpr std::size_t N = 200000;

		auto dispatch_cost = [](int churn) {
			Property<int> p(0);
			for (int k = 0; k < churn; ++k) {
				// Connection 析构 → Disconnect，但槽位不回收
				[[maybe_unused]] auto c = p.OnChanged([](const int&) {});
			}
			int hits = 0;
			auto live = p.OnChanged([&hits](const int&) { ++hits; });
			return timeit(N, 5, [&](std::size_t n) {
				for (std::size_t i = 0; i < n; ++i) { p = int(i * 2 + 1); }
				keep(hits);
			});
		};

		t.add("churn=0   （干净）", dispatch_cost(0), "每次写的派发成本");
		t.add("churn=8   （内联槽被吃掉）", dispatch_cost(8), "");
		t.add("churn=64  （堆链 56 个死节点）", dispatch_cost(64), "");
		t.add("churn=512 （堆链 504 个死节点）", dispatch_cost(512), "");
		t.print();
	}

	std::cout << std::format("\n=== 组 7：订阅槽堆分配计数 ===\n");
	{
		const auto before = Property<int>::ChangedSlotHeapAllocations();
		{
			Property<int> p(0);
			std::vector<Connection> subs;
			for (int k = 0; k < 8; ++k) subs.push_back(p.OnChanged([](const int&) {}));
			const auto after8 = Property<int>::ChangedSlotHeapAllocations();
			std::cout << std::format("注册 8 个订阅者后新增堆分配 = {} （期望 0：全在内联槽）\n", static_cast<unsigned long long>(after8 - before));
			subs.push_back(p.OnChanged([](const int&) {}));
			const auto after9 = Property<int>::ChangedSlotHeapAllocations();
			std::cout << std::format("第 9 个订阅者新增堆分配     = {} （期望 1：溢出链节点）\n", static_cast<unsigned long long>(after9 - after8));
			std::cout << std::format("ChangedSubscriberCount()    = {}\n", p.ChangedSubscriberCount());
			keep(p.ChangedSubscriberCount());
		}
	}

	// ---------------------------------------------------------------- 派发队列挂在 Property 上
	{
		bu::table t("组 8：走 PropertyChangeQueue（默认队列）的写 → 攒帧 → Drain");
		constexpr std::size_t N = 200000;
		t.add("写一次 + Post（队列派发，含 1 次 make_shared）", timeit(N, 5, [](std::size_t n) {
			PropertyChangeQueue q;
			SetDefaultPropertyDispatchQueue(&q);
			Property<int> p(0);
			int hits = 0;
			auto c = p.OnChanged([&hits](const int&) { ++hits; });
			for (std::size_t i = 0; i < n; ++i) {
				p = int(i * 2 + 1);
				q.Drain();
			}
			SetDefaultPropertyDispatchQueue(nullptr);
			keep(hits);
		}), "典型「一帧一变」");

		t.add("写 16 次 + Drain 一次（攒批）", timeit(N / 16, 5, [](std::size_t n) {
			PropertyChangeQueue q;
			SetDefaultPropertyDispatchQueue(&q);
			Property<int> p(0);
			int hits = 0;
			auto c = p.OnChanged([&hits](const int&) { ++hits; });
			for (std::size_t i = 0; i < n; ++i) {
				for (int k = 0; k < 16; ++k) { p = int(i * 32 + k * 2 + 1); }
				q.Drain();
			}
			SetDefaultPropertyDispatchQueue(nullptr);
			keep(hits);
		}), "写 16 次只派发最后一次");
		t.print();
	}
	return 0;
}
