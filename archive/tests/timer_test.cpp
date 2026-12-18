// @brief bench/timer_test.cpp —— utils.timer 冒烟用例与 main 启动点。
import std;
import utils.timer;

namespace {

int g_failures = 0;

#define CHECK(expr) do { \
	if (!(expr)) { \
		std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " << #expr << "\n"; \
		++g_failures; \
	} \
} while (0)

template <class Pred>
bool wait_until(Pred&& pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (std::chrono::steady_clock::now() < deadline) {
		if (pred()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return pred();
}

void test_default_ctor_and_initial_callback() {
	ThreadTimer default_timer;
	CHECK(default_timer.setTimeout([] {}, std::chrono::milliseconds(10000)).valid());

	std::atomic<bool> initialized{ false };
	ThreadTimer custom_timer([&initialized] {
		initialized.store(true, std::memory_order_release);
		});
	CHECK(wait_until([&initialized] {
		return initialized.load(std::memory_order_acquire);
		}));
}

void test_timeout_once() {
	ThreadTimer timer([] {});
	std::atomic<int> count{ 0 };

	auto handle = timer.setTimeout([&count] {
		count.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(20));
	CHECK(handle.valid());
	CHECK(wait_until([&count] {
		return count.load(std::memory_order_relaxed) >= 1;
		}));

	std::this_thread::sleep_for(std::chrono::milliseconds(60));
	CHECK(count.load(std::memory_order_relaxed) == 1);
	timer.clearTimeout(handle);
	CHECK(!handle.valid());
}

void test_cancel_pending_timeout() {
	ThreadTimer timer([] {});
	std::atomic<int> count{ 0 };

	auto handle = timer.setTimeout([&count] {
		count.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(80));
	CHECK(handle.valid());
	timer.clearTimeout(handle);
	CHECK(!handle.valid());

	std::this_thread::sleep_for(std::chrono::milliseconds(150));
	CHECK(count.load(std::memory_order_relaxed) == 0);
}

void test_interval_and_cancel() {
	ThreadTimer timer([] {});
	std::atomic<int> count{ 0 };

	auto handle = timer.setInterval([&count] {
		count.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(10));
	CHECK(handle.valid());
	CHECK(wait_until([&count] {
		return count.load(std::memory_order_relaxed) >= 3;
		}));

	timer.clearInterval(handle);
	CHECK(!handle.valid());
	std::this_thread::sleep_for(std::chrono::milliseconds(40));
	const int snapshot = count.load(std::memory_order_relaxed);
	std::this_thread::sleep_for(std::chrono::milliseconds(60));
	CHECK(count.load(std::memory_order_relaxed) == snapshot);
}

template <class Fn>
bool throws_logic_error(Fn&& fn) {
	try {
		fn();
	}
	catch (const std::logic_error&) {
		return true;
	}
	catch (...) {
	}
	return false;
}

void test_unified_handle_switch() {
	ThreadTimer timer([] {});
	std::atomic<int> timeout_hits{ 0 };
	std::atomic<int> interval_hits{ 0 };

	auto handle = timer.setTimeout([&timeout_hits] {
		timeout_hits.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(40));
	CHECK(handle.valid());
	CHECK(handle.is_timeout());
	CHECK(!handle.is_interval());
	CHECK(throws_logic_error([&] { timer.clearInterval(handle); }));
	CHECK(handle.valid());
	CHECK(handle.is_timeout());
	timer.clearTimeout(handle);
	CHECK(!handle.valid());

	handle = timer.setInterval([&interval_hits] {
		interval_hits.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(10));
	CHECK(handle.valid());
	CHECK(handle.is_interval());
	CHECK(!handle.is_timeout());
	CHECK(throws_logic_error([&] { timer.clearTimeout(handle); }));
	CHECK(handle.valid());
	CHECK(handle.is_interval());
	CHECK(wait_until([&interval_hits] {
		return interval_hits.load(std::memory_order_relaxed) >= 2;
		}));
	timer.clearInterval(handle);
	CHECK(!handle.valid());

	handle = timer.setTimeout([&timeout_hits] {
		timeout_hits.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(10));
	CHECK(handle.is_timeout());
	CHECK(wait_until([&timeout_hits] {
		return timeout_hits.load(std::memory_order_relaxed) >= 1;
		}));
	timer.clearTimeout(handle);

	handle = timer.setTimerInterval([&interval_hits] {
		interval_hits.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(10));
	CHECK(handle.is_interval());
	timer.clearInterval(handle);
	CHECK(!handle.valid());

	std::this_thread::sleep_for(std::chrono::milliseconds(60));
	CHECK(timeout_hits.load(std::memory_order_relaxed) == 1);
}

void test_destructor_stops_promptly() {
	const auto begin = std::chrono::steady_clock::now();
	{
		ThreadTimer timer([] {});
		CHECK(timer.setInterval([] {}, std::chrono::seconds(60)).valid());
	}
	const auto elapsed = std::chrono::steady_clock::now() - begin;
	CHECK(elapsed < std::chrono::seconds(1));
}

void test_queue_direct() {
	ConcurrentTimerQueue<> queue;
	const auto tp = std::chrono::steady_clock::now();
	auto e1 = std::make_shared<TimerEvent>([] {}, std::chrono::milliseconds(1), tp + std::chrono::milliseconds(5), false);
	auto e2 = std::make_shared<TimerEvent>([] {}, std::chrono::milliseconds(1), tp + std::chrono::milliseconds(10), false);
	CHECK(queue.empty());
	CHECK(queue.push(e2));
	CHECK(queue.push(e1));
	CHECK(!queue.push(std::make_shared<TimerEvent>([] {}, std::chrono::milliseconds(1), tp + std::chrono::seconds(1), false)));
	CHECK(queue.size() == 3);

	ConcurrentTimerQueue<>::value_type front;
	CHECK(queue.peek_front(front) && front == e1);
	CHECK(queue.erase(e1));
	CHECK(queue.peek_front(front) && front == e2);
	CHECK(!queue.erase(e1));
	queue.clear();
	CHECK(queue.empty());
}

} // namespace

int main() {
	test_default_ctor_and_initial_callback();
	test_timeout_once();
	test_cancel_pending_timeout();
	test_interval_and_cancel();
	test_unified_handle_switch();
	test_destructor_stops_promptly();
	test_queue_direct();

	if (g_failures != 0) {
		std::cerr << "[timer_test] " << g_failures << " 项失败\n";
		return 1;
	}
	std::cout << "[timer_test] ALL PASSED\n";
	return 0;
}
