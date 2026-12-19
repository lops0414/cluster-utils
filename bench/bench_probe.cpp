// ============================================================================
//  bench_probe —— 只测"原语"，不测 Property。
//
//  目的：R64 之后剩下的四个数字（wstring 异值写 101 ns、跨线程读 44 ns、
//  注册 357 ns、Post 75 ns）都是**复合**操作，看不清钱花在哪儿。这里把每个
//  复合操作拆成它由哪几个原语组成，逐个量出本机单价，再决定值不值得改。
//
//  一切数字都是"本机同一台机器、同一个 Release、同一条测量路径"下的，
//  不做跨平台比较。
// ============================================================================
module;

module utils.property;
import std;
import utils.concurrency;

#include "bench_util.hpp"

// 16 字节 CAS：判断"能不能把取指针和加计数合成一条原子操作"要用到它。
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86) || defined(_M_ARM64) || defined(_M_ARM64EC))
extern "C" unsigned char _InterlockedCompareExchange128(
	volatile long long* destination, long long exchangeHigh, long long exchangeLow,
	long long* comparandResult);
#pragma intrinsic(_InterlockedCompareExchange128)

inline bool wide_cas(volatile long long* dst, long long high, long long low,
	long long* cmp) noexcept {
	return _InterlockedCompareExchange128(dst, high, low, cmp) != 0;
}
#else
inline bool wide_cas(volatile long long* dst, long long high, long long low,
	long long* cmp) noexcept {
	using raw = __int128;
	const auto make_raw = [](long long lo, long long hi) noexcept -> raw {
		return (static_cast<raw>(static_cast<unsigned long long>(hi)) << 64)
			| static_cast<unsigned long long>(lo);
	};
	const raw expected = make_raw(cmp[0], cmp[1]);
	const raw desired = make_raw(low, high);
	// 与 atomic16 的 GCC 通道一致：x86-64 上内联为 cmpxchg16b，避免落到
	// __atomic_compare_exchange_16 的 libatomic 调用。
	return __sync_bool_compare_and_swap(
		reinterpret_cast<volatile raw*>(dst), expected, desired);
}
#endif

using bu::keep;
using bu::table;
using bu::timeit;

namespace {


namespace {

	// 这一段是 modules/property.hpp 里 SnapshotValueSlot 的**复刻**，
	// 用来分开看"池命中"与"shared_ptr 控制块"各占多少。本地类不能有静态成员，
	// 所以放在命名空间作用域。
	struct ProbeNode {
		std::wstring value;
	};

	struct ProbePool {
		static constexpr std::size_t kMax = 16;

		static std::vector<ProbeNode*>& Free() {
			thread_local std::vector<ProbeNode*> freeList;
			return freeList;
		}

		static ProbeNode* Acquire(std::uint64_t& misses) {
			std::vector<ProbeNode*>& freeList = Free();
			if (freeList.empty()) {
				++misses;
				return new ProbeNode{};
			}
			ProbeNode* node = freeList.back();
			freeList.pop_back();
			return node;
		}

		static void Recycle(void* raw) {
			std::vector<ProbeNode*>& freeList = Free();
			if (freeList.size() >= kMax) {
				delete static_cast<ProbeNode*>(raw);
				return;
			}
			freeList.push_back(static_cast<ProbeNode*>(raw));
		}
	};

	struct ProbeReleaser {
		ProbeNode* node;

		template <class U>
		void operator()(U*) const noexcept {
			ProbePool::Recycle(node);
		}
	};

	// 只量 shared_ptr 那条路径：节点被反复发布，不能交给池子（会重复入池）。
	struct NoopReleaser {
		template <class U>
		void operator()(U*) const noexcept {}
	};

}  // namespace

	std::wstring MakeText(wchar_t seed) {
		std::wstring text(43, seed);
		for (int index = 0; index < 43; ++index) {
			text[static_cast<std::size_t>(index)] = static_cast<wchar_t>(seed + index);
		}
		return text;
	}

	// 一份"已经建好、容量还在"的 wstring：用来量"赋值进热缓冲"到底多少钱。
	std::wstring& WarmBuffer() {
		static std::wstring buffer = MakeText(L'a');
		return buffer;
	}

}  // namespace

extern "C++" int main() {
	bu::init_console();

	table alloc("P0：堆分配");
	{
		alignas(16) unsigned char inlineBuf[64];
		alloc.add("operator new/delete 48B（近似一次 malloc/free）", timeit(400000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				void* block = ::operator new(48);
				keep(block);
				::operator delete(block);
			}
		}));

		// make_shared = 一次分配（控制块 + 对象同一块）+ 构造 + 析构 + 一次 free。
		alloc.add("make_shared<int> + 立刻释放", timeit(400000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				auto node = std::make_shared<int>(static_cast<int>(index));
				keep(*node);
			}
		}));

		// 43 字符 wstring 的"冷拷贝"：一次节点分配 + 一次 172 字节缓冲分配。
		alloc.add("make_shared<const wstring>(43 字符)", timeit(200000, 5, [&](std::size_t n) {
			const std::wstring source = MakeText(L'a');
			for (std::size_t index = 0; index < n; ++index) {
				auto node = std::make_shared<const std::wstring>(source);
				keep(node->size());
			}
		}));

		// 赋值进"已经有容量"的 wstring：不分配，只 memcpy。
		const std::wstring source = MakeText(L'z');
		alloc.add("赋值进已有容量的 wstring（无分配）", timeit(400000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				WarmBuffer() = source;
				keep(WarmBuffer().size());
			}
		}));

		// 裸拷贝一份 43 字符 wstring（有分配）。
		alloc.add("裸拷贝 43 字符 wstring（一次分配）", timeit(400000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				const std::wstring copy = source;
				keep(copy.size());
			}
		}));

		keep(inlineBuf[0]);
	}

	table atomic("P1：原子与锁");
	{
		std::atomic<std::shared_ptr<const int>> published{ std::make_shared<const int>(7) };
		const auto reused = std::make_shared<const int>(9);

		// 只量"发布"：对象已经存在，所以只有锁 + 引用计数增减 + 旧值归还。
		atomic.add("atomic<shared_ptr> store（对象复用，不分配）", timeit(300000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				published.store(index & 1 ? reused : reused, std::memory_order_release);
			}
		}));

		// 只量"取用"：一次 load + 一次归还（析构）。
		atomic.add("atomic<shared_ptr> load + 归还", timeit(300000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				const std::shared_ptr<const int> snapshot = published.load(std::memory_order_acquire);
				keep(snapshot.get());
			}
		}));

		// 对照：裸指针 load。
		std::atomic<const int*> rawPtr{ reused.get() };
		atomic.add("对照：裸 atomic<指针> load", timeit(3000000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				keep(rawPtr.load(std::memory_order_acquire));
			}
		}));

		// 侵入式引用计数：fetch_add + fetch_sub 一对。
		std::atomic<int> refs{ 1 };
		atomic.add("对照：fetch_add + fetch_sub 一对", timeit(3000000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				refs.fetch_add(1, std::memory_order_relaxed);
				refs.fetch_sub(1, std::memory_order_release);
			}
		}));

		std::mutex mutex;
		atomic.add("std::mutex 空闲 lock/unlock", timeit(400000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				std::lock_guard<std::mutex> guard(mutex);
				keep(index);
			}
		}));

		// 进程级共享锁（注册时那把）：同样代码，但在"别的线程也可能抢"的语义下。
		static std::mutex sharedMutex;
		atomic.add("共享 std::mutex lock/unlock（同上）", timeit(400000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				std::lock_guard<std::mutex> guard(sharedMutex);
				keep(index);
			}
		}));
	}

	table call("P2：回调与订阅条目");
	{
		int counter = 0;
		std::function<void(const int&)> probeCallback = [&counter](const int& value) { counter += value; };
		call.add("std::function 拷贝（小捕获）", timeit(400000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				std::function<void(const int&)> copy = probeCallback;
				keep(copy ? 1 : 0);
			}
		}));
		call.add("std::function 间接调用一次", timeit(400000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				probeCallback(1);
			}
		}));
		call.add("对照：裸函数指针调用一次", timeit(400000, 5, [&](std::size_t n) {
			void (*fn)(void*) = +[](void* ctx) { ++*static_cast<int*>(ctx); };
			for (std::size_t index = 0; index < n; ++index) {
				fn(&counter);
			}
		}));

		// ConnectionToken 现在长这样：两个 shared_ptr 成员（一个 LifetimeState、
		// 一个 hook 参数）+ 两个 atomic<bool>。量一下"建一个 token"的固定成本。
		struct TokenLike {
			std::atomic<bool> active{ true };
			std::shared_ptr<int> lifetime;
			void (*hook)(void*, void*) = nullptr;
			void* hookContext = nullptr;
			std::atomic<bool> armed{ false };
		};
		const auto sharedLifetime = std::make_shared<int>(0);
		call.add("make_shared<TokenLike>（≈ ConnectionToken）", timeit(300000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				auto token = std::make_shared<TokenLike>();
				token->lifetime = sharedLifetime;
				keep(token->lifetime.get());
			}
		}));
		call.add("对照：TokenLike 放栈上（不分配）", timeit(300000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				TokenLike token;
				token.lifetime = sharedLifetime;
				keep(token.lifetime.get());
			}
		}));
		keep(counter);
	}

	table lifecycle("P3：订阅生命周期拆解（用真的 Property 量增量）");
	{
		using common::Property;
		constexpr std::size_t M = 20000;

		// A：只有构造 + 析构。后面每行都拿它当基线做减法。
		auto base = timeit(M, 5, [](std::size_t n) {
			for (std::size_t r = 0; r < n; ++r) {
				Property<int> probe(0);
				keep(probe.PeekCopy());
			}
		});

		// B：构造 + 注册 1 个，**不断开**（Connection 故意泄漏，把"断开"从这一项里剔掉）。
		auto oneRegister = timeit(M, 5, [](std::size_t n) {
			for (std::size_t r = 0; r < n; ++r) {
				Property<int> probe(0);
				keep(new common::Connection(probe.OnChanged([](const int&) {})));
			}
		});

		// C：构造 + 注册 1 个 + 立刻断开。
		auto oneCycle = timeit(M, 5, [](std::size_t n) {
			for (std::size_t r = 0; r < n; ++r) {
				Property<int> probe(0);
				auto connection = probe.OnChanged([](const int&) {});
				connection.Disconnect();
				keep(connection.Connected());
			}
		});

		// D：构造 + 注册 8 个（不断开）。
		auto eightRegister = timeit(M / 2, 5, [](std::size_t n) {
			for (std::size_t r = 0; r < n; ++r) {
				Property<int> probe(0);
				for (int index = 0; index < 8; ++index) {
					keep(new common::Connection(probe.OnChanged([](const int&) {})));
				}
			}
		});

		// E：构造 + 注册 8 个 + 断开 8 个。
		auto eightCycle = timeit(M / 2, 5, [](std::size_t n) {
			for (std::size_t r = 0; r < n; ++r) {
				Property<int> probe(0);
				common::Connection connections[8];
				for (int index = 0; index < 8; ++index) {
					connections[index] = probe.OnChanged([](const int&) {});
				}
				for (int index = 0; index < 8; ++index) {
					connections[index].Disconnect();
				}
				keep(connections[0].Connected());
			}
		});

		lifecycle.add("A 构造 + 析构（基线）", base, "后面都是它之上的增量");
		lifecycle.add("B 基线 + 注册 1", oneRegister, "");
		lifecycle.add("C 基线 + 注册 1 + 断开 1", oneCycle, "");
		lifecycle.add("D 基线 + 注册 8", eightRegister, "");
		lifecycle.add("E 基线 + 注册 8 + 断开 8", eightCycle, "");
	}

	table t("P4：派发一次的成本（int，立即派发）");
	{
		using common::Property;
		constexpr std::size_t M = 400000;
		for (int subscribers : { 1, 4, 8 }) {
			const std::string name = std::format("{} 订阅者：写一次（含派发）", subscribers);
			t.add(name.c_str(), timeit(M, 5, [subscribers](std::size_t n) {
				Property<int> probe(0);
				std::vector<common::Connection> connections;
				connections.reserve(static_cast<std::size_t>(subscribers));
				for (int index = 0; index < subscribers; ++index) {
					connections.push_back(probe.OnChanged([](const int&) {}));
				}
				int value = 0;
				for (std::size_t r = 0; r < n; ++r) {
					probe = value++;
				}
				keep(connections.size());
			}));
		}
	}

	table publish("P5：发布一份 wstring 快照（三种做法）");
	{
		const std::wstring source = MakeText(L'q');
		std::atomic<std::shared_ptr<const std::wstring>> published{};
		std::uint64_t misses = 0;

		publish.add("A 老做法：make_shared<const wstring> + 发布", timeit(200000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				published.store(std::make_shared<const std::wstring>(source), std::memory_order_release);
			}
		}));

		publish.add("B 池化节点 + 复用缓冲 + 发布", timeit(200000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				ProbeNode* node = ProbePool::Acquire(misses);
				node->value = source;
				published.store(std::shared_ptr<const std::wstring>(&node->value, ProbeReleaser{ node }),
					std::memory_order_release);
			}
		}));

		// C：只算"取节点 + 赋值"，不发布也不归还 —— 把池和 shared_ptr 拆开。
		publish.add("C 只取节点 + 赋值（不发布）", timeit(200000, 5, [&](std::size_t n) {
			ProbeNode* held = new ProbeNode{};
			for (std::size_t index = 0; index < n; ++index) {
				held->value = source;
				keep(held->value.size());
			}
			delete held;
		}));

		// D：shared_ptr(ptr, deleter) 本身 + 原子发布（对象不变，池不参与）。
		ProbeNode* fixed = new ProbeNode{};
		fixed->value = source;
		publish.add("D 只有 shared_ptr(ptr,deleter) + 发布", timeit(200000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				published.store(std::shared_ptr<const std::wstring>(&fixed->value, NoopReleaser{}),
					std::memory_order_release);
			}
		}));

		std::cout << std::format("\n[P5] 池未命中次数 = {}（0 表示节点池确实在复用）\n", static_cast<unsigned long long>(misses));
		keep(fixed->value.size());
	}

	// P8：控制块"从哪块内存来"值不值得换。三种来源做同一件事：
	// 构造 shared_ptr(ptr, deleter) → 原子发布 → 析构（归还）。
	{
		table pool("P8：控制块内存来源三方对比（同一节点，只发布不换对象）");
		static ProbeNode* anchorNode = new ProbeNode{};
		anchorNode->value = MakeText(L'z');

		std::pmr::synchronized_pool_resource syncResource(
			std::pmr::pool_options{ .max_blocks_per_chunk = 64, .largest_required_pool_block = 256 });
		thread_local std::pmr::unsynchronized_pool_resource localResource(
			std::pmr::pool_options{ .max_blocks_per_chunk = 64, .largest_required_pool_block = 256 });

		using Ws = std::wstring;
		std::atomic<std::shared_ptr<const Ws>> published{};
		pool.add("A 默认 allocator（走 ::operator new）", timeit(200000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				published.store(std::shared_ptr<const Ws>(&anchorNode->value, NoopReleaser{}),
					std::memory_order_release);
			}
		}));

		pool.add("B pmr synchronized_pool_resource", timeit(200000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				published.store(std::shared_ptr<const Ws>(&anchorNode->value, NoopReleaser{},
					std::pmr::polymorphic_allocator<const Ws>(&syncResource)),
					std::memory_order_release);
			}
		}));

		pool.add("C pmr unsynchronized（线程本地资源）", timeit(200000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				published.store(std::shared_ptr<const Ws>(&anchorNode->value, NoopReleaser{},
					std::pmr::polymorphic_allocator<const Ws>(&localResource)),
					std::memory_order_release);
			}
		}));

		pool.add("D 对照：只 operator new(48) + delete", timeit(400000, 5, [&](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				void* block = ::operator new(48);
				::operator delete(block);
			}
		}));
		pool.print();
		keep(anchorNode->value.size());
	}

	// P9：派发路径里的"T 拷一份"到底值多少。
	// DispatchChanged 里有一句 `const T value = committed_;`，注释说是为了
	// "回调里析构 owner 不会 UAF"。对 int 无所谓，对 43 字符的 wstring 就是
	// 一次堆分配 + 一次 172 字节拷贝 —— 而写路径本来已经发布过一份快照了。
	{
		using common::Property;
		using common::Connection;
		table dispatchT("P9：wstring 派发时的 T 拷贝（写一次，43 字符）");
		constexpr std::size_t M = 200000;

		dispatchT.add("0 订阅者（只写，无派发）", timeit(M, 5, [](std::size_t n) {
			Property<std::wstring> probe(MakeText(L'a'));
			std::wstring value = MakeText(L'a');
			for (std::size_t r = 0; r < n; ++r) {
				value[0] = wchar_t(L'a' + (r & 15));
				probe = value;
			}
			keep(probe.Get().size());
		}));

		dispatchT.add("1 订阅者（写 + 派发）", timeit(M, 5, [](std::size_t n) {
			Property<std::wstring> probe(MakeText(L'a'));
			auto connection = probe.OnChanged([](const std::wstring&) {});
			std::wstring value = MakeText(L'a');
			for (std::size_t r = 0; r < n; ++r) {
				value[0] = wchar_t(L'a' + (r & 15));
				probe = value;
			}
			keep(connection.Connected());
		}));

		dispatchT.add("8 订阅者（写 + 派发 8 次）", timeit(M / 2, 5, [](std::size_t n) {
			Property<std::wstring> probe(MakeText(L'a'));
			std::vector<Connection> connections;
			for (int index = 0; index < 8; ++index) {
				connections.push_back(probe.OnChanged([](const std::wstring&) {}));
			}
			std::wstring value = MakeText(L'a');
			for (std::size_t r = 0; r < n; ++r) {
				value[0] = wchar_t(L'a' + (r & 15));
				probe = value;
			}
			keep(connections.size());
		}));

		// 对照：单独拷一份 43 字符 wstring
		const std::wstring source = MakeText(L'b');
		dispatchT.add("对照：拷一份 43 字符 wstring", timeit(M, 5, [&](std::size_t n) {
			std::size_t total = 0;
			for (std::size_t r = 0; r < n; ++r) {
				const std::wstring copy = source;
				total += copy.size();
			}
			keep(total);
		}));

		// 对照：从快照租约读（零拷贝）—— 派发如果改成这条路，钱就省在这里
		Property<std::wstring> leased(MakeText(L'c'));
		dispatchT.add("对照：PeekLease 读一次（零拷贝）", timeit(M, 5, [&](std::size_t n) {
			std::size_t total = 0;
			for (std::size_t r = 0; r < n; ++r) {
				auto lease = leased.PeekLease();
				total += lease ? lease->size() : 0;
			}
			keep(total);
		}));
		dispatchT.print();
	}

	// P10：租约的"认领 + 归还"值多少 —— 三种实现的同一条测量路径。
	//
	// 现状（A）是 8 字节指针 + 节点内计数：读者先 load 指针，再 CAS 加计数。
	// 这两步之间节点可能已被写者换下并销毁 —— 正是"节点内存不能还系统"的根源。
	// 要能还，只有两条路：把"取指针 + 加计数"做成一条 16 字节 CAS（B），
	// 或者退回 atomic<shared_ptr>（C）。
	{
		table claim("P10：租约认领/归还的三种实现（同一节点、同一路径）");
		constexpr std::size_t M = 1000000;
		using Node = ProbeNode;

		static Node* const anchor = new Node{};
		anchor->value = MakeText(L'z');

		struct alignas(16) WideSlot {
			void* ptr;
			std::uint64_t meta;   // 高 32 = 版本号，低 32 = 持有数（含发布那份）
		};
		static WideSlot wide{ anchor, 1 };

		static std::atomic<Node*> published{ anchor };
		static std::atomic<int> nodeRefs{ 1 };

		// A —— 现状：一条 load + 一条 8B CAS + 一条 fetch_sub。
		claim.add("A 8B 指针 + 8B CAS 认领 + fetch_sub 归还（现状）", timeit(M, 7, [](std::size_t n) {
			std::size_t hit = 0;
			for (std::size_t index = 0; index < n; ++index) {
				Node* node = published.load(std::memory_order_acquire);
				int expected = nodeRefs.load(std::memory_order_relaxed);
				while (!nodeRefs.compare_exchange_weak(expected, expected + 1,
					std::memory_order_acq_rel, std::memory_order_relaxed)) {}
				hit += node->value.size();
				nodeRefs.fetch_sub(1, std::memory_order_release);
			}
			keep(hit);
		}));

		// B —— 16B CAS：一条 CAS 同时"取指针 + 加计数"，中间没有窗口。
		//     单线程无争用，认领和归还各一次成功 —— 这是这套方案的最好情况。
		auto claimWide = [](Node* node) noexcept {
			long long expected[2] = {
				static_cast<long long>(reinterpret_cast<std::uintptr_t>(wide.ptr)),
				static_cast<long long>(wide.meta) };
			const long long desiredLow = static_cast<long long>(reinterpret_cast<std::uintptr_t>(node));
			const long long desiredHigh = static_cast<long long>(wide.meta + 1);
			return wide_cas(
				reinterpret_cast<volatile long long*>(&wide),
				desiredHigh, desiredLow, expected);
		};
		auto releaseWide = [](Node* node) noexcept {
			long long expected[2] = {
				static_cast<long long>(reinterpret_cast<std::uintptr_t>(node)),
				static_cast<long long>(wide.meta) };
			const long long desiredLow = static_cast<long long>(reinterpret_cast<std::uintptr_t>(node));
			const long long desiredHigh = static_cast<long long>(wide.meta - 1);
			return wide_cas(
				reinterpret_cast<volatile long long*>(&wide),
				desiredHigh, desiredLow, expected);
		};
		claim.add("B 16B CAS 认领 + 16B CAS 归还", timeit(M, 7, [&](std::size_t n) {
			std::size_t hit = 0;
			for (std::size_t index = 0; index < n; ++index) {
				Node* node = static_cast<Node*>(wide.ptr);
				while (!claimWide(node)) {}
				hit += node->value.size();
				while (!releaseWide(node)) {}
			}
			keep(hit);
		}));

		// C —— atomic<shared_ptr>：一次 load 自带引用计数，归零即释放，天然可还。
		std::atomic<std::shared_ptr<const Node>> shared{
			std::shared_ptr<const Node>(anchor, NoopReleaser{}) };
		claim.add("C atomic<shared_ptr> 取一份 + 出作用域释放", timeit(M, 7, [&](std::size_t n) {
			std::size_t hit = 0;
			for (std::size_t index = 0; index < n; ++index) {
				std::shared_ptr<const Node> lease = shared.load(std::memory_order_acquire);
				hit += lease->value.size();
			}
			keep(hit);
		}));

		// D/E —— 对照：单条原子指令的裸价，用来解释上面两条的差额。
		static std::atomic<int> counter{ 0 };
		claim.add("D 对照：单条 8B lock cmpxchg", timeit(M * 2, 7, [](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				int expected = counter.load(std::memory_order_relaxed);
				counter.compare_exchange_strong(expected, expected + 1);
			}
		}));
		claim.add("E 对照：单条 16B lock cmpxchg16b", timeit(M * 2, 7, [](std::size_t n) {
			for (std::size_t index = 0; index < n; ++index) {
				long long expected[2] = {
					static_cast<long long>(reinterpret_cast<std::uintptr_t>(wide.ptr)),
					static_cast<long long>(wide.meta) };
				wide_cas(
					reinterpret_cast<volatile long long*>(&wide),
					expected[1], expected[0], expected);
			}
		}));
		claim.print();
	}

	publish.print();
	alloc.print();
	atomic.print();
	call.print();
	lifecycle.print();
	t.print();
	return 0;
}
