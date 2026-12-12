// ============================================================================
//  check.cpp —— 9 项正确性回归（改性能之前先钉住语义）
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

}  // namespace

int main() {
	case1_concurrent_read();
	case2_disconnect();
	case3_repeat_disconnect();
	case4_outlive_owner();
	case5_reentrant_subscribe();
	case6_destroy_in_callback();
	case7_lifetime_token();
	case8_view_mode();
	case9_queue();

	if (g_failures == 0) {
		std::printf("\n全部通过。\n");
		return 0;
	}
	std::printf("\n%d 项失败。\n", g_failures);
	return 1;
}
