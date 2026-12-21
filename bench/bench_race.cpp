// ============================================================================
//  bench_race.cpp —— 并发：seqlock 读扩展性 / 读失败率 / 写争用 / 帧提交
//
//  重点看两件事：
//   1) 读者在写压力下 PeekCopy() 的吞吐，以及**读到 T{}（读失败）的次数**；
//   2) 多写者同时写同一个 Property 时，写者令牌 CAS 的争用代价。
// ============================================================================
module;

module utils.property;
import std;
import utils.concurrency;

#include "bench_util.hpp"

using namespace common;
using bu::keep;

namespace {

// 只有「构造它的线程」被当作宿主线程：这样别的线程写它就一定走跨线程分支
struct TestHost final : PropertyHost {
	TestHost() : owner_(std::this_thread::get_id()) {}
	void RequestFrame() noexcept override { frames.fetch_add(1, std::memory_order_relaxed); }
	[[nodiscard]] bool IsHostThread() const noexcept override {
		return std::this_thread::get_id() == owner_;
	}
	std::atomic<std::uint64_t> frames{ 0 };

private:
	std::thread::id owner_;
};

const std::wstring kPayload(43, L'x');

struct Result {
	double sec = 0;
	std::uint64_t writes = 0;
	std::uint64_t reads = 0;
	std::uint64_t emptyReads = 0;
};

// 1 个写者 + N 个读者，跑 200ms
Result run_readers(int readers, int millis) {
	Property<std::wstring> p(kPayload);
	std::atomic<bool> stop{ false };
	std::atomic<std::uint64_t> writes{ 0 }, reads{ 0 }, empties{ 0 };

	std::thread writer([&] {
		std::wstring v = kPayload;
		std::uint64_t n = 0;
		while (!stop.load(std::memory_order_relaxed)) {
			v[0] = wchar_t(L'a' + (n & 15));
			p = v;
			++n;
		}
		writes.store(n, std::memory_order_relaxed);
	});

	std::vector<std::thread> rs;
	rs.reserve(static_cast<std::size_t>(readers));
	for (int r = 0; r < readers; ++r) {
		rs.emplace_back([&] {
			std::uint64_t n = 0, e = 0;
			while (!stop.load(std::memory_order_relaxed)) {
				const std::wstring s = p.PeekCopy();
				if (s.empty()) ++e;   // seqlock 三次重试失败 → 返回 T{}（不是旧值！）
				++n;
			}
			reads.fetch_add(n, std::memory_order_relaxed);
			empties.fetch_add(e, std::memory_order_relaxed);
		});
	}

	const auto t0 = bu::Clock::now();
	std::this_thread::sleep_for(std::chrono::milliseconds(millis));
	const auto t1 = bu::Clock::now();
	stop.store(true);
	writer.join();
	for (auto& th : rs) th.join();

	Result r;
	r.sec = std::chrono::duration<double>(t1 - t0).count();
	r.writes = writes.load();
	r.reads = reads.load();
	r.emptyReads = empties.load();
	return r;
}

// N 个写者争用同一个 Property（走 seqlock 写者令牌 CAS）
Result run_writers(int writers, int millis, bool sameProperty) {
	static TestHost foreignHost;
	std::vector<std::unique_ptr<Property<int>>> own;
	std::vector<Property<int>*> targets;
	Property<int> shared(0);

	for (int i = 0; i < writers; ++i) {
		if (sameProperty) {
			targets.push_back(&shared);
		}
		else {
			own.push_back(std::make_unique<Property<int>>(0));
			targets.push_back(own.back().get());
		}
	}
	for (auto* p : targets) p->AttachHost(&foreignHost);   // 非宿主线程 → 走 slot CAS

	std::atomic<bool> stop{ false };
	std::atomic<std::uint64_t> total{ 0 };
	std::vector<std::thread> ts;
	for (int i = 0; i < writers; ++i) {
		ts.emplace_back([&, i] {
			std::uint64_t n = 0;
			while (!stop.load(std::memory_order_relaxed)) {
				*targets[static_cast<std::size_t>(i)] = int(n * 2 + 1 + i);
				++n;
			}
			total.fetch_add(n, std::memory_order_relaxed);
		});
	}
	const auto t0 = bu::Clock::now();
	std::this_thread::sleep_for(std::chrono::milliseconds(millis));
	const auto t1 = bu::Clock::now();
	stop.store(true);
	for (auto& th : ts) th.join();

	Result r;
	r.sec = std::chrono::duration<double>(t1 - t0).count();
	r.writes = total.load();
	return r;
}

}  // namespace

extern "C++" int main() {
	bu::init_console();
	std::cout << std::format("### 组 R1：1 写者 + N 读者（Property<wstring>，43 字符，200ms）\n");
	std::cout << std::format("{:<6} {:14} {:14} {:10} {:12}\n", "读者数", "写/秒", "读/秒(总)", "空读次数", "空读率");
	for (int readers : { 1, 2, 4, 8 }) {
		const Result r = run_readers(readers, 200);
		std::cout << std::format("{:<6} {:14.0} {:14.0} {:10} {:11.3}%\n", readers,
			r.writes / r.sec, r.reads / r.sec,
			static_cast<unsigned long long>(r.emptyReads),
			r.reads ? 100.0 * double(r.emptyReads) / double(r.reads) : 0.0);
	}

	std::cout << std::format("\n### 组 R2：N 写者写同一个 vs 各自独立的 Property<int>（200ms，总写/秒）\n");
	std::cout << std::format("{:<8} {:18} {:18} {:10}\n", "写者数", "争用同一属性", "各自独立", "衰减");
	for (int writers : { 1, 2, 4, 8 }) {
		const Result same = run_writers(writers, 200, true);
		const Result own = run_writers(writers, 200, false);
		const double a = same.writes / same.sec;
		const double b = own.writes / own.sec;
		std::cout << std::format("{:<8} {:18.0} {:18.0} {:9.1}%\n", writers, a, b, b > 0 ? 100.0 * (1.0 - a / b) : 0.0);
		std::cout << std::format("        （same: {:.1} ns/写, own: {:.1} ns/写）\n", same.sec / double(same.writes) * 1e9, own.sec / double(own.writes) * 1e9);
	}

	std::cout << std::format("\n### 组 R3：帧循环（跨线程写 → 宿主 CommitPending + Drain，每帧 1 次）\n");
	{
		static TestHost host;
		PropertyChangeQueue queue;
		SetDefaultPropertyDispatchQueue(&queue);
		Property<int> p(0);
		p.AttachHost(&host);

		int hits = 0;
		[[maybe_unused]] auto sub = p.OnChanged([&hits](const int&) { ++hits; });

		std::atomic<bool> stop{ false };
		std::atomic<std::uint64_t> written{ 0 };
		std::thread producer([&] {
			std::uint64_t n = 0;
			while (!stop.load(std::memory_order_relaxed)) {
				p = int(n * 2 + 1);
				++n;
			}
			written.store(n);
		});

		constexpr int kFrames = 200000;
		const auto t0 = bu::Clock::now();
		std::uint64_t commits = 0;
		for (int f = 0; f < kFrames; ++f) {
			if (p.CommitPending()) ++commits;
			queue.Drain();
		}
		const auto t1 = bu::Clock::now();
		stop.store(true);
		producer.join();

		const double sec = std::chrono::duration<double>(t1 - t0).count();
		std::cout << std::format("每帧成本 = {:.1} ns（CommitPending+Drain），生产者写了 {} 次，实际提交 {} 帧，丢弃 {} 次中间值\n", sec / kFrames * 1e9,
			static_cast<unsigned long long>(written.load()),
			static_cast<unsigned long long>(commits),
			static_cast<unsigned long long>(written.load() - commits));
		std::cout << std::format("（生产者是另一个线程 → 走 foreign 分支，RequestFrame 被调用 {} 次；", "宿主线程每帧 CommitPending 一次，把中间值合并成一次提交）\n",
			static_cast<unsigned long long>(host.frames.load()));
	}
	return 0;
}
