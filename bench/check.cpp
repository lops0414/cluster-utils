// ============================================================================
//  check.cpp —— 11 项正确性回归（改性能之前先钉住语义）
//
//  这些用例对应 docs/FIXES.html 第 05 节那张表：每条都钉住"优化不能踩坏"的东西。
//  任何一项失败 → 退出码 1。
// ============================================================================
import std;
import utils.property;

#include <cstdio>

using namespace common;

namespace {

int g_failures = 0;

void expect(bool condition, const char* what) {
	if (condition) {
		std::printf("   [ok]   %s\n", what);
	}
	else {
		std::printf("   [FAIL] %s\n", what);
		++g_failures;
	}
}

// 43 字符的载荷：首字符 a..p 轮换，其余全是 'y'。混搭即为撕裂。
constexpr std::size_t kLen = 43;

std::wstring MakePayload(wchar_t head) {
	std::wstring s(kLen, L'y');
	s[0] = head;
	return s;
}

bool IsIntact(const std::wstring& s) {
	if (s.size() != kLen) {
		return false;
	}
	// 初始值是 'x'，写者用 a~p 轮换；其它首字符就是撕裂。
	if (s[0] != L'x' && (s[0] < L'a' || s[0] > L'p')) {
		return false;
	}
	for (std::size_t i = 1; i < kLen; ++i) {
		if (s[i] != L'y') {
			return false;
		}
	}
	return true;
}

// ---------------------------------------------------------------------------
//  1. 1 写者 + 4 读者，200 ms：空读必须为 0，且不能读到撕裂值
// ---------------------------------------------------------------------------
void case1_concurrent_read() {
	std::printf("1. 高频跨线程读（1 写 + 4 读，200 ms）\n");
	Property<std::wstring> p(MakePayload(L'x'));
	std::atomic<bool> stop{ false };
	std::atomic<std::uint64_t> reads{ 0 };
	std::atomic<std::uint64_t> empties{ 0 };
	std::atomic<std::uint64_t> torn{ 0 };

	std::thread writer([&] {
		std::uint64_t n = 0;
		while (!stop.load(std::memory_order_relaxed)) {
			p = MakePayload(wchar_t(L'a' + (n & 15)));
			++n;
		}
	});

	std::vector<std::thread> readers;
	for (int r = 0; r < 4; ++r) {
		readers.emplace_back([&] {
			std::uint64_t n = 0, e = 0, bad = 0;
			while (!stop.load(std::memory_order_relaxed)) {
				const std::wstring s = p.PeekCopy();
				if (s.empty()) { ++e; }
				else if (!IsIntact(s)) { ++bad; }
				++n;
			}
			reads.fetch_add(n, std::memory_order_relaxed);
			empties.fetch_add(e, std::memory_order_relaxed);
			torn.fetch_add(bad, std::memory_order_relaxed);
		});
	}

	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	stop.store(true);
	writer.join();
	for (auto& th : readers) { th.join(); }

	std::printf("   读 %llu 次，空读 %llu 次，撕裂 %llu 次\n",
		static_cast<unsigned long long>(reads.load()),
		static_cast<unsigned long long>(empties.load()),
		static_cast<unsigned long long>(torn.load()));
	expect(reads.load() > 0, "读到了东西");
	expect(empties.load() == 0, "空读 0 次（R62 这里是 78%~99%）");
	expect(torn.load() == 0, "没有撕裂");
}

// ---------------------------------------------------------------------------
//  2. 断开订阅：计数归零、不再回调、Connected() == false
// ---------------------------------------------------------------------------
void case2_disconnect() {
	std::printf("2. 断开订阅\n");
	Property<int> p(0);
	int hits = 0;
	auto c = p.OnChanged([&hits](const int&) { ++hits; });

	p = 1;
	expect(hits == 1, "断开前回调 1 次");
	expect(p.ChangedSubscriberCount() == 1, "断开前计数 1");

	c.Disconnect();
	expect(!c.Connected(), "Connected() 为 false");
	expect(p.ChangedSubscriberCount() == 0, "断开后计数 0（R62 要等析构才减）");

	p = 2;
	expect(hits == 1, "断开后不再回调");
}

// ---------------------------------------------------------------------------
//  3. 重复 Disconnect：三次不崩、不重复回调
// ---------------------------------------------------------------------------
void case3_repeat_disconnect() {
	std::printf("3. 重复 Disconnect\n");
	Property<int> p(0);
	int hits = 0;
	auto c = p.OnChanged([&hits](const int&) { ++hits; });
	c.Disconnect();
	c.Disconnect();
	c.Disconnect();
	p = 1;
	expect(hits == 0, "重复断开只生效一次，且不再回调");
}

// ---------------------------------------------------------------------------
//  4. Connection 比 Property 活得久：析构后 Disconnect 不碰已释放内存
// ---------------------------------------------------------------------------
void case4_outlive_owner() {
	std::printf("4. Connection 比 Property 活得久\n");
	auto* p = new Property<int>(0);
	int hits = 0;
	auto c = p->OnChanged([&hits](const int&) { ++hits; });
	(*p) = 1;
	delete p;
	c.Disconnect();   // 钩子已被 ~Property 拆掉，这里只能碰 token 自己
	expect(hits == 1, "析构前回调过 1 次");
	expect(!c.Connected(), "析构后 Connected() 为 false");
	expect(true, "析构后 Disconnect() 不崩");
}

// ---------------------------------------------------------------------------
//  5. 回调里断开自己 + 订阅新回调：本帧不派发新的，下一帧生效
// ---------------------------------------------------------------------------
void case5_reentrant_subscribe() {
	std::printf("5. 回调里断开自己 + 订阅新回调\n");
	Property<int> p(0);
	int first = 0;
	int second = 0;
	Connection* slot = new Connection();
	Connection* next = new Connection();   // 保持活着，否则临时 Connection 立刻断开
	*slot = p.OnChanged([&](const int&) {
		++first;
		slot->Disconnect();
		// 同一个回调里再挂一个新的
		*next = p.OnChanged([&second](const int&) { ++second; });
	});

	p = 1;
	expect(first == 1, "本帧调用自己 1 次");
	expect(second == 0, "本帧不派发新订阅者");

	p = 2;
	expect(second == 1, "下一帧新订阅者生效");

	delete slot;
	delete next;
}

// ---------------------------------------------------------------------------
//  6. 回调里析构 Property：不崩，之后还能 Disconnect
// ---------------------------------------------------------------------------
void case6_destroy_in_callback() {
	std::printf("6. 回调里析构 Property\n");
	auto* p = new Property<int>(0);
	Connection keepConnection;
	int hits = 0;
	keepConnection = p->OnChanged([&](const int&) {
		++hits;
		delete p;
		p = nullptr;
	});
	Property<int>* snapshot = p;
	(*snapshot) = 1;
	expect(hits == 1, "回调执行了 1 次");
	expect(p == nullptr, "回调里把 Property 析构掉了");
	keepConnection.Disconnect();
	expect(true, "之后 Disconnect() 不崩");
}

// ---------------------------------------------------------------------------
//  7. LifetimeToken：令牌析构后自动失效
// ---------------------------------------------------------------------------
void case7_lifetime_token() {
	std::printf("7. LifetimeToken\n");
	Property<int> p(0);
	int hits = 0;
	{
		LifetimeToken token;
		auto c = p.OnChanged(token, [&hits](const int&) { ++hits; });
		p = 1;
		expect(hits == 1, "令牌有效时回调 1 次");
		token.Invalidate();
		p = 2;
		expect(hits == 1, "令牌失效后不再回调");
		expect(p.ChangedSubscriberCount() == 0, "失效订阅不计入活订阅者");
	}
	expect(true, "令牌析构不崩");
}

// ---------------------------------------------------------------------------
//  8. 视图模式：getter / setter / 拦截器 / 比较 / ChangedInvolve
// ---------------------------------------------------------------------------
void case8_view_mode() {
	std::printf("8. 视图模式\n");
	std::wstring backing = L"hello";
	int setterCalls = 0;
	int changedCalls = 0;

	Property<std::wstring&> view(
		[&] { return backing; },
		[&](const std::wstring& v) { backing = v; ++setterCalls; });

	expect(static_cast<std::wstring>(view) == L"hello", "operator T() 读 getter");
	view = L"world";
	expect(backing == L"world" && setterCalls == 1, "operator= 转发 setter");

	expect(view == L"world", "operator==(Property<T&>, 字面量)");
	expect(view != L"other", "operator!=");
	expect(!view.HasWriteInterceptor(), "默认没有拦截器");

	view.ChangedInvolve([&changedCalls](const std::wstring&) { ++changedCalls; });
	view = L"again";
	expect(changedCalls == 1, "ChangedInvolve 同步回调");

	view.SetWriteInterceptor([](const std::wstring&) { return true; });
	expect(view.HasWriteInterceptor(), "HasWriteInterceptor() 为 true");
	view = L"blocked";
	expect(backing == L"again", "拦截器吞掉写入");
}

// ---------------------------------------------------------------------------
//  9. 队列：Cancel 生效、满队列拒绝不崩、计数正确
// ---------------------------------------------------------------------------
void case9_queue() {
	std::printf("9. PropertyChangeQueue\n");
	PropertyChangeQueue queue;
	std::uint64_t sinkCalls = 0;
	queue.SetSink([](void* ctx, PropertyDispatchItem*) {
		++*static_cast<std::uint64_t*>(ctx);
	}, &sinkCalls);

	auto keepAlive = std::make_shared<std::atomic<bool>>(false);
	PropertyDispatchItem view;
	view.context = nullptr;
	view.dispatch = +[](void*) {};

	constexpr std::uint64_t kCanceled = 7;
	bool postedAll = true;
	for (std::uint64_t i = 0; i < PropertyChangeQueue::kCapacity; ++i) {
		postedAll = queue.Post(view, i, keepAlive) && postedAll;
	}
	expect(postedAll, "前 2048 条全部入队");
	expect(!queue.Post(view, 9999, keepAlive), "第 2049 条被拒绝");
	expect(queue.RejectedCount() == 1, "RejectedCount() == 1");

	queue.Cancel(kCanceled);
	queue.Drain();
	expect(sinkCalls == PropertyChangeQueue::kCapacity - 1, "Cancel 掉的那条没有派发");
	expect(queue.CanceledCount() == 1, "CanceledCount() == 1");
	expect(queue.PostedCount() == PropertyChangeQueue::kCapacity, "PostedCount() 正确");
	expect(queue.PendingApprox() == 0, "Drain 完全排空");
}

// ---------------------------------------------------------------------------
//  10. 只读租约（R67）：零拷贝读的形状、以及"写了之后老租约还在"的存活语义
// ---------------------------------------------------------------------------
void case10_lease() {
	std::printf("10. PeekLease 只读租约\n");

	// 默认构造、从未写过 → 空租约（PeekCopy 此时返回 T{}）。
	{
		Property<std::wstring> empty;
		auto lease = empty.PeekLease();
		expect(!lease && !lease.Valid(), "从未写过 → 空租约");
		expect(empty.PeekCopy().empty(), "从未写过 → PeekCopy 是空串");
	}

	// 写过 → 有租约，值正确。
	Property<std::wstring> p(MakePayload(L'x'));
	{
		auto lease = p.PeekLease();
		expect(static_cast<bool>(lease), "写过之后租约有值");
		expect(IsIntact(*lease), "租约里读到完整值");
		expect(lease->size() == kLen, "operator-> 可用");
		expect(lease.Value() == *lease, "Value() 与 operator* 一致");
	}
	p = MakePayload(L'a');
	{
		auto lease = p.PeekLease();
		expect(static_cast<bool>(lease), "写新值后租约跟着换");
		expect(IsIntact(*lease) && (*lease)[0] == L'a', "租约读到新值");
	}
	// int 走原子槽：租约形态相同（值本身就是一次 load）。
	{
		Property<int> n(41);
		auto lease = n.PeekLease();
		expect(static_cast<bool>(lease) && *lease == 41, "小类型租约同样可用");
	}

	// 关键存活语义：拿着租约，再写两次新值 —— 老租约必须仍然指向它那份旧值
	// （节点计数归零之前不会被复用，更不会被改写）。
	{
		auto lease = p.PeekLease();
		const wchar_t held = (*lease)[0];
		p = MakePayload(L'b');
		p = MakePayload(L'c');
		expect(IsIntact(*lease) && (*lease)[0] == held, "写两次之后老租约仍指向旧值");
		auto moved = std::move(lease);
		expect(!lease.Valid() && IsIntact(*moved), "租约可移动，移出后原对象为空");
	}

	// 反复认领/归还：池子回收路径跑很多轮，不能崩、不能读到错值。
	// 同时钉住"类型稳定"的代价边界：节点内存永不还给系统，但**不随写入次数增长** ——
	// 2 万轮写之后再创建数必须一动不动（池子已经够用了）。
	{
		const long before = SnapshotNodePool<std::wstring>::CreatedNodes();
		std::uint64_t bad = 0;
		for (int round = 0; round < 20000; ++round) {
			p = MakePayload(wchar_t(L'a' + (round & 15)));
			auto lease = p.PeekLease();
			if (!lease || !IsIntact(*lease)) { ++bad; }
		}
		const long after = SnapshotNodePool<std::wstring>::CreatedNodes();
		expect(bad == 0, "2 万轮认领/归还，值始终完整");
		std::printf("   快照节点创建总数：写 2 万次前 %ld，之后 %ld（新增 %ld）\n",
			before, after, after - before);
		expect(after == before, "节点总数不随写入次数增长（池子复用）");
	}
}

// ---------------------------------------------------------------------------
//  11. 线程反复创建/退出（R67）：块池与快照池都在线程退出时归还，
//      这里专门撞"最后一个引用由退出的线程放掉"这条路径。
// ---------------------------------------------------------------------------
void case11_thread_churn() {
	std::printf("11. 线程反复创建/退出（块池 + 快照池的退出路径）\n");
	std::atomic<std::uint64_t> bad{ 0 };
	std::atomic<std::uint64_t> done{ 0 };
	// R69：节点池不再"类型稳定"，线程退出就要真的销毁节点。这里钉住这件事 ——
	// 每波退出后统计一次存活数，它必须回到基线而不是随波数堆上去。
	long aliveBaseline = -1;
	long alivePeak = 0;

	for (int wave = 0; wave < 6; ++wave) {
		std::vector<std::thread> threads;
		for (int index = 0; index < 8; ++index) {
			threads.emplace_back([&bad, &done, index] {
				for (int round = 0; round < 40; ++round) {
					Property<std::wstring> p(MakePayload(wchar_t(L'a' + ((round + index) & 15))));
					std::vector<Connection> subs;
					for (int k = 0; k < 4; ++k) {
						subs.push_back(p.OnChanged([](const std::wstring&) {}));
					}
					// 读写交替：一部分快照在别的线程上被放掉（跨线程回收）。
					for (int step = 0; step < 4; ++step) {
						p = MakePayload(wchar_t(L'a' + ((step + index) & 15)));
						auto lease = p.PeekLease();
						if (!lease || !IsIntact(*lease)) { bad.fetch_add(1, std::memory_order_relaxed); }
						const std::wstring copy = p.PeekCopy();
						if (!IsIntact(copy)) { bad.fetch_add(1, std::memory_order_relaxed); }
					}
					subs.clear();   // 断开：表回收 + 令牌归零 → 可能落在这个线程的缓存里
					done.fetch_add(1, std::memory_order_relaxed);
				}
			});
		}
		for (auto& thread : threads) { thread.join(); }

		// 线程已经全部退出，它们的本地缓存也已析构：存活节点数必须落回基线。
		const long alive = SnapshotNodePool<std::wstring>::AliveNodes();
		if (aliveBaseline < 0) { aliveBaseline = alive; }
		alivePeak = alive > alivePeak ? alive : alivePeak;
	}
	expect(done.load() == 6u * 8u * 40u, "1920 轮注册/读写/断开全部完成");
	expect(bad.load() == 0, "没有读到撕裂/空值");
	std::printf("   快照节点：创建 %ld，6 波线程退出后仍存活 %ld（峰值 %ld）\n",
		SnapshotNodePool<std::wstring>::CreatedNodes(), SnapshotNodePool<std::wstring>::AliveNodes(), alivePeak);
	expect(alivePeak <= aliveBaseline + 8, "线程退出后节点被销毁：存活数不随波数增长");
}

}  // namespace

// R68 把"断开 = 立刻重建整表"换成"打墓碑 + 墓碑过半才压缩"。压缩是延迟发生的，
// 所以这里专门钉它的语义：活订阅者一次都不能少、墓碑一次都不能多、压缩之后
// 新条目照样进得来。
void case12_tombstone_compaction() {
	std::printf("12. 墓碑 + 阈值压缩（断开 O(1) 之后语义不变）\n");
	constexpr int kTotal = 32;
	Property<int> p(0);
	std::vector<int> hits(kTotal, 0);
	std::vector<Connection> subs;
	subs.reserve(kTotal);
	for (int k = 0; k < kTotal; ++k) {
		subs.push_back(p.OnChanged([&hits, k](const int&) { ++hits[k]; }));
	}
	expect(p.ChangedSubscriberCount() == kTotal, "32 个全部计数");

	p = 1;
	bool allOne = true;
	for (int k = 0; k < kTotal; ++k) { if (hits[k] != 1) { allOne = false; } }
	expect(allOne, "32 个各回调 1 次");

	// 逐个断开一半：中途必然跨过"墓碑 >= 4 且占比过半"的阈值 → 至少压缩一次。
	for (int k = 0; k < 16; ++k) { subs[static_cast<std::size_t>(k)].Disconnect(); }
	expect(p.ChangedSubscriberCount() == 16, "断开 16 个后计数 16");

	p = 2;
	bool exact = true;
	for (int k = 0; k < 16; ++k) { if (hits[k] != 1) { exact = false; } }
	for (int k = 16; k < kTotal; ++k) { if (hits[k] != 2) { exact = false; } }
	expect(exact, "压缩之后：活订阅者各 +1，墓碑一次都不调");

	// 压缩之后表是新分配的，新条目必须能正常追加并被派发到。
	std::vector<int> second(8, 0);
	std::vector<Connection> more;
	more.reserve(8);
	for (int k = 0; k < 8; ++k) {
		more.push_back(p.OnChanged([&second, k](const int&) { ++second[k]; }));
	}
	expect(p.ChangedSubscriberCount() == 24, "再注册 8 个，计数 24");

	p = 3;
	bool appended = true;
	for (int k = 0; k < 8; ++k) { if (second[k] != 1) { appended = false; } }
	for (int k = 16; k < kTotal; ++k) { if (hits[k] != 3) { appended = false; } }
	expect(appended, "新增 8 个各回调 1 次，老订阅者各回调 3 次");

	// 全断开：计数归零，且从此不再派发。
	for (auto& c : subs) { c.Disconnect(); }
	for (auto& c : more) { c.Disconnect(); }
	expect(p.ChangedSubscriberCount() == 0, "全部断开后计数 0");

	const int before = hits[20] + second[0];
	p = 4;
	expect(hits[20] + second[0] == before, "全部断开后不再回调");

	// 断开再重注册：表里若残留墓碑，新订阅者不能受影响。
	// hits[0] 属于 subs[0]，它在 p=1 之后就被断开了，所以此后一直是 1。
	int lateHits = 0;
	auto late = p.OnChanged([&lateHits](const int&) { ++lateHits; });
	expect(p.ChangedSubscriberCount() == 1, "重新注册后计数 1");
	p = 5;
	expect(lateHits == 1, "重新注册的订阅者恰好收到 1 次");
	expect(hits[0] == 1, "旧墓碑（已断开的 subs[0]）一次都没被调");
}

int main() {
	// 失败时（尤其 ASan 直接 abort）要能看到死在哪个用例：关掉 stdout 缓冲。
	std::setvbuf(stdout, nullptr, _IONBF, 0);

	// R70：队列的 16 字节 CAS 后端。三条通道都应当是"单条指令"；
	// 若 is_lock_free 为假，说明落到了 libatomic 的锁表路径上。
	std::printf("mpmc_queue 16B CAS：%s，lock-free=%s\n",
		common::mpmc_stats::atomic_backend(),
		common::mpmc_queue<int>::is_lock_free() ? "是" : "否");
#if defined(MPMC_REQUIRE_LOCK_FREE)
	expect(common::mpmc_queue<int>::is_lock_free(), "队列 16 字节 CAS 是单条指令");
#endif

	case1_concurrent_read();
	case2_disconnect();
	case3_repeat_disconnect();
	case4_outlive_owner();
	case5_reentrant_subscribe();
	case6_destroy_in_callback();
	case7_lifetime_token();
	case8_view_mode();
	case9_queue();
	case10_lease();
	case11_thread_churn();
	case12_tombstone_compaction();

	if (g_failures == 0) {
		std::printf("\n全部通过。\n");
		return 0;
	}
	std::printf("\n%d 项失败。\n", g_failures);
	return 1;
}
