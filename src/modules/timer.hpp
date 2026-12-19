// @brief utils.timer —— 线程级定时器：超时/周期任务、句柄取消与 Windows 高精度设置。
module;

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
#endif

export module utils.timer;

import std;
import utils.aver;
import utils.console;

namespace common {

// @brief 定时队列条件出队的结果状态。
enum class TryPopStatus {
	Empty,
	ConditionFalse,
	Success
};

// @brief 可唤醒工作线程的事件：唤醒标记加二元信号量。
class WakeEvent {
	std::binary_semaphore sem{ 0 };
	std::atomic<bool> signaled{ false };
public:
	// @brief 唤醒等待方；已置位时走 TTAS 快速路径。
	void wake() {
		if (signaled.load(std::memory_order_relaxed)) {
			return;
		}
		bool expected = false;
		if (signaled.compare_exchange_strong(expected, true, std::memory_order_release, std::memory_order_relaxed)) {
			sem.release();
		}
	}

	// @brief 最多等待到指定时间点，收到唤醒返回 true。
	template<class Rep, class Per>
	bool wait_until(const std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<Rep, Per>>& tp) {
		if (sem.try_acquire_until(tp)) {
			signaled.store(false, std::memory_order_relaxed);
			return true;
		}
		return false;
	}

	// @brief 阻塞等待一次唤醒。
	void wait() {
		sem.acquire();
		signaled.store(false, std::memory_order_relaxed);
	}
};

// @brief 超时定时器标签类型。
struct TimeoutTag {};
// @brief 周期定时器标签类型。
struct IntervalTag {};

// @brief 定时事件：回调、周期、到期时间与取消标记。
struct TimerEvent {
	std::function<void()> fn;
	std::chrono::steady_clock::duration interval;
	std::chrono::steady_clock::time_point tp;
	bool is_interval;
	std::atomic<bool> cancelled{ false };

	template <typename F>
	TimerEvent(F&& _fn, std::chrono::steady_clock::duration _interval,
		std::chrono::steady_clock::time_point _tp, bool _is_interval)
		: fn(std::forward<F>(_fn)), interval(_interval), tp(_tp), is_interval(_is_interval) {
	}
};

// @brief 按触发时间升序、同时间按对象地址升序的严格全序比较器。
struct TimerEventCompare {
	using is_transparent = void;
	bool operator()(const std::shared_ptr<TimerEvent>& lhs, const std::shared_ptr<TimerEvent>& rhs) const noexcept {
		if (lhs->tp != rhs->tp) {
			return lhs->tp < rhs->tp;
		}
		return std::less<const TimerEvent*>{}(lhs.get(), rhs.get());
	}
};

// @brief 线程安全定时事件队列：读写锁保护的按到期时间排序集合。
template <class Mutex = std::shared_mutex>
class ConcurrentTimerQueue {
public:
	using value_type = std::shared_ptr<TimerEvent>;
	using size_type = typename std::set<value_type, TimerEventCompare>::size_type;

	ConcurrentTimerQueue() = default;
	~ConcurrentTimerQueue() = default;

	// @brief 插入事件，返回其是否成为最早到期项。
	bool push(value_type val) {
		std::unique_lock lock(mtx_);
		bool is_new_earliest = tree_.empty() || comp_(val, *tree_.begin());
		tree_.insert(std::move(val));
		return is_new_earliest;
	}

	// @brief 物理移除指定事件，返回其是否为最早到期项。
	bool erase(const value_type& val) {
		std::unique_lock lock(mtx_);
		if (tree_.empty() || !val) {
			return false;
		}
		auto it = tree_.find(val);
		if (it != tree_.end()) {
			bool was_earliest = (it == tree_.begin());
			tree_.erase(it);
			return was_earliest;
		}
		return false;
	}

	// @brief 对最早事件做条件出队；成功时通过节点提取移交所有权。
	template <typename Pred, typename OnConditionFalse>
	TryPopStatus try_pop_if(Pred&& pred, value_type& out_result, OnConditionFalse&& on_cond_false) {
		std::unique_lock lock(mtx_);
		if (tree_.empty()) {
			return TryPopStatus::Empty;
		}

		auto it = tree_.begin();
		const auto& earliest = *it;
		if (pred(earliest)) {
			auto node = tree_.extract(it);
			out_result = std::move(node.value());
			return TryPopStatus::Success;
		}

		on_cond_false(earliest);
		return TryPopStatus::ConditionFalse;
	}

	// @brief 清空全部事件。
	void clear() {
		std::unique_lock lock(mtx_);
		tree_.clear();
	}

	// @brief 读取最早到期事件快照。
	bool peek_front(value_type& result) const {
		std::shared_lock lock(mtx_);
		if (tree_.empty()) {
			return false;
		}
		result = *tree_.begin();
		return true;
	}

	// @brief 队列是否为空。
	[[nodiscard]] bool empty() const {
		std::shared_lock lock(mtx_);
		return tree_.empty();
	}

	// @brief 队列中的事件数量。
	[[nodiscard]] size_type size() const {
		std::shared_lock lock(mtx_);
		return tree_.size();
	}

private:
	std::set<value_type, TimerEventCompare> tree_;
	[[no_unique_address]] TimerEventCompare comp_{};
	mutable Mutex mtx_;
};

// @brief timer 内部平台细节：工作线程调优与定时器精度守卫。
namespace timer_detail {

#if defined(_WIN32)
using zw_set_timer_resolution_fn = NTSTATUS(__stdcall*)(ULONG, BOOLEAN, PULONG);

// @brief 解析 ntdll 的 ZwSetTimerResolution 入口，失败返回空指针。
static zw_set_timer_resolution_fn zw_set_timer_resolution() noexcept {
	static const auto fn = reinterpret_cast<zw_set_timer_resolution_fn>(
		GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "ZwSetTimerResolution"));
	return fn;
}

// @brief 进程定时器分辨率的 RAII 守卫：构造请求精度，析构恢复。
class timer_resolution_guard {
public:
	explicit timer_resolution_guard(float milliseconds = 1.0f) noexcept {
		const auto set_resolution = zw_set_timer_resolution();
		if (!set_resolution) {
			return;
		}
		resolution_100ns_ = static_cast<ULONG>(milliseconds * 10000.0f);
		ULONG current = 0;
		if (set_resolution(resolution_100ns_, TRUE, &current) >= 0) {
			active_ = true;
		}
	}

	~timer_resolution_guard() noexcept {
		if (!active_) {
			return;
		}
		const auto set_resolution = zw_set_timer_resolution();
		if (set_resolution) {
			ULONG current = 0;
			(void)set_resolution(resolution_100ns_, FALSE, &current);
		}
	}

	timer_resolution_guard(const timer_resolution_guard&) = delete;
	timer_resolution_guard& operator=(const timer_resolution_guard&) = delete;
	timer_resolution_guard(timer_resolution_guard&&) = delete;
	timer_resolution_guard& operator=(timer_resolution_guard&&) = delete;

private:
	ULONG resolution_100ns_ = 0;
	bool active_ = false;
};

// @brief 定时器精度调优 RAII 守卫：构造时提升分辨率、线程优先级、亲和性与功耗策略，析构时逐项还原。
class timer_tuning_guard {
public:
	timer_tuning_guard() noexcept : resolution_(1.0f) {
		HANDLE thread = GetCurrentThread();

		DWORD_PTR process_mask = 0;
		DWORD_PTR system_mask = 0;
		if (GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask)
			&& process_mask != 0) {
			DWORD_PTR desired = process_mask & ~static_cast<DWORD_PTR>(1);
			if (desired == 0) {
				desired = process_mask;
			}
			const DWORD_PTR old = SetThreadAffinityMask(thread, desired);
			if (old != 0) {
				old_affinity_mask_ = old;
				affinity_changed_ = true;
			}
		}

		const int old_priority = GetThreadPriority(thread);
		if (old_priority != THREAD_PRIORITY_ERROR_RETURN
			&& SetThreadPriority(thread, THREAD_PRIORITY_ABOVE_NORMAL)) {
			old_priority_ = old_priority;
			priority_changed_ = true;
		}

		old_throttling_.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
		if (GetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
			&old_throttling_, sizeof(old_throttling_))) {
			PROCESS_POWER_THROTTLING_STATE state{};
			state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
			state.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
			state.StateMask = 0;
			if (SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
				&state, sizeof(state))) {
				throttling_changed_ = true;
			}
		}
	}

	~timer_tuning_guard() noexcept {
		if (throttling_changed_) {
			(void)SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
				&old_throttling_, sizeof(old_throttling_));
		}
		if (priority_changed_) {
			(void)SetThreadPriority(GetCurrentThread(), old_priority_);
		}
		if (affinity_changed_) {
			(void)SetThreadAffinityMask(GetCurrentThread(), old_affinity_mask_);
		}
	}

	timer_tuning_guard(const timer_tuning_guard&) = delete;
	timer_tuning_guard& operator=(const timer_tuning_guard&) = delete;
	timer_tuning_guard(timer_tuning_guard&&) = delete;
	timer_tuning_guard& operator=(timer_tuning_guard&&) = delete;

private:
	timer_resolution_guard resolution_;
	DWORD_PTR old_affinity_mask_ = 0;
	bool affinity_changed_ = false;
	int old_priority_ = THREAD_PRIORITY_NORMAL;
	bool priority_changed_ = false;
	PROCESS_POWER_THROTTLING_STATE old_throttling_{};
	bool throttling_changed_ = false;
};
#endif

// @brief 非 Windows 平台的空守卫占位。
struct no_settle_guard {};

// @brief 构造当前线程的系统调优守卫，随作用域结束自动还原。
inline auto apply_timer_tuning() noexcept {
#if defined(_WIN32)
	return timer_tuning_guard{};
#else
	return no_settle_guard{};
#endif
}

} // namespace timer_detail

// @brief 统一计时器句柄：可持有超时或周期事件，支持跨类型重新赋值。
export struct TimerHandle {
	std::shared_ptr<TimerEvent> event;
	// @brief 句柄当前是否有效。
	[[nodiscard]] bool valid() const noexcept { return event != nullptr; }
	// @brief 是否指向一次性超时事件。
	[[nodiscard]] bool is_timeout() const noexcept { return event != nullptr && !event->is_interval; }
	// @brief 是否指向周期事件。
	[[nodiscard]] bool is_interval() const noexcept { return event != nullptr && event->is_interval; }
};

export using TimeoutHandle = TimerHandle;
export using IntervalHandle = TimerHandle;

// @brief 线程级定时器：后台线程按到期时间执行超时与周期任务。
export class ThreadTimer {
private:
	struct Prop {
		ConcurrentTimerQueue<std::shared_mutex> timer_queue;
		WakeEvent worker_event;
		std::function<void()> initial;
	};

	std::shared_ptr<Prop> prop;
	std::jthread worker_thread;

	template<class DefaultDur = std::chrono::milliseconds, class TimeType, class F, class... Args>
	std::shared_ptr<TimerEvent> create_timer(bool is_interval, F&& f, TimeType time, Args&&... args) {
		auto resolved_time = [&]() {
			if constexpr (std::is_arithmetic_v<std::decay_t<TimeType>>) {
				return DefaultDur(static_cast<std::size_t>(time));
			}
			else {
				return time;
			}
			}();

		auto tp = std::chrono::steady_clock::now() + resolved_time;

		auto fn = [f = std::forward<F>(f), ...args = std::forward<Args>(args)]() mutable {
			std::invoke(f, args...);
			};

		auto ev = std::make_shared<TimerEvent>(std::move(fn), resolved_time, tp, is_interval);
		auto ev_ret = ev;

		if (prop->timer_queue.push(std::move(ev))) {
			prop->worker_event.wake();
		}

		return ev_ret;
	}

	template<typename HandleType>
	void cancel_timer(HandleType& handle) {
		if (handle.valid()) {
			handle.event->cancelled.store(true, std::memory_order_release);

			if (prop->timer_queue.erase(handle.event)) {
				prop->worker_event.wake();
			}

			handle.event.reset();
		}
	}

	// @brief 工作线程主循环：守卫随线程存活，到期执行回调并按需重排。
	static void worker_main(std::shared_ptr<Prop> p, std::stop_token st) {
		[[maybe_unused]] auto tuning = timer_detail::apply_timer_tuning();
		p->initial();

		while (!st.stop_requested()) {
			auto now = std::chrono::steady_clock::now();
			std::chrono::steady_clock::time_point next_tp{};
			std::shared_ptr<TimerEvent> item;

			auto status = p->timer_queue.try_pop_if(
				[now](const std::shared_ptr<TimerEvent>& elem) noexcept {
					return elem->tp <= now;
				},
				item,
				[&next_tp](const std::shared_ptr<TimerEvent>& elem) noexcept {
					next_tp = elem->tp;
				}
			);

			if (status == TryPopStatus::Empty) {
				p->worker_event.wait();
				continue;
			}

			if (status == TryPopStatus::ConditionFalse) {
				p->worker_event.wait_until(next_tp);
				continue;
			}

			if (st.stop_requested()) {
				break;
			}

			if (item->cancelled.load(std::memory_order_acquire)) {
				continue;
			}

			utils::console("passed time: {}    expected: {}\n",
				std::chrono::duration_cast<std::chrono::milliseconds>(now - (item->tp - item->interval)),
				std::chrono::duration_cast<std::chrono::milliseconds>(item->interval)
			);

			item->fn();

			if (item->is_interval && !item->cancelled.load(std::memory_order_acquire)) {
				item->tp = std::chrono::steady_clock::now() + item->interval;
				p->timer_queue.push(std::move(item));
			}
		}

		p->timer_queue.clear();
	}

public:
	template<class F>
	explicit ThreadTimer(F&& f) {
		prop = std::make_shared<Prop>();
		prop->initial = std::forward<F>(f);

		worker_thread = std::jthread([p = prop](std::stop_token st) {
			ThreadTimer::worker_main(p, st);
			});
	}

	// @brief 默认构造：使用默认初始化并关闭彩色日志。
	ThreadTimer() : ThreadTimer([]() {}) { utils::log().cout_color = ""; }

	~ThreadTimer() {
		if (prop) {
			worker_thread.request_stop();
			prop->worker_event.wake();
		}
	}

	// @brief 注册一次性超时任务。
	template<class DefaultDur = std::chrono::milliseconds, class TimeType, class F, class... Args>
	TimeoutHandle setTimeout(F&& f, TimeType time, Args&&... args) {
		return TimeoutHandle{ create_timer<DefaultDur>(false, std::forward<F>(f), time, std::forward<Args>(args)...) };
	}

	// @brief 注册周期任务。
	template<class DefaultDur = std::chrono::milliseconds, class TimeType, class F, class... Args>
	IntervalHandle setInterval(F&& f, TimeType time, Args&&... args) {
		return IntervalHandle{ create_timer<DefaultDur>(true, std::forward<F>(f), time, std::forward<Args>(args)...) };
	}

	// @brief setInterval 的同义方法。
	template<class DefaultDur = std::chrono::milliseconds, class TimeType, class F, class... Args>
	IntervalHandle setTimerInterval(F&& f, TimeType time, Args&&... args) {
		return setInterval<DefaultDur>(std::forward<F>(f), time, std::forward<Args>(args)...);
	}

	// @brief 只取消超时句柄；句柄指向周期事件时抛出 std::logic_error，空句柄直接返回。
	void clearTimeout(TimerHandle& handle) {
		if (!handle.valid()) {
			return;
		}
		if (!handle.is_timeout()) {
			throw std::logic_error("clearTimeout: handle refers to an interval timer");
		}
		cancel_timer(handle);
	}
	// @brief 只取消周期句柄；句柄指向超时事件时抛出 std::logic_error，空句柄直接返回。
	void clearInterval(TimerHandle& handle) {
		if (!handle.valid()) {
			return;
		}
		if (!handle.is_interval()) {
			throw std::logic_error("clearInterval: handle refers to a timeout timer");
		}
		cancel_timer(handle);
	}
};

} // namespace common

namespace Test {
namespace timer {

using namespace common;

namespace detail {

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

std::shared_ptr<TimerEvent> make_event(std::chrono::steady_clock::time_point tp, bool interval = false) {
	return std::make_shared<TimerEvent>(
		[] {},
		std::chrono::milliseconds(1),
		tp,
		interval);
}

} // namespace detail
using namespace detail;

// @brief WakeEvent：定时等待超时、wake 后立即返回、wait 阻塞唤醒与重复 wake 快速路径。
void test_wake_event() {
	WakeEvent event;
	const auto past = std::chrono::steady_clock::now();
	aver::verify(!event.wait_until(past), "未唤醒时 wait_until 过去时间点超时返回 false");
	event.wake();
	aver::verify(event.wait_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(100)),
		"wake 后 wait_until 立即成功");
	aver::verify(!event.wait_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(1)),
		"消费一次唤醒后标记复位");

	event.wake();
	event.wake();
	event.wait();
	aver::verify(true, "重复 wake 走 TTAS 快速路径且 wait 可返回");
}

// @brief TimerEventCompare：按触发时间升序，时间相同按地址全序。
void test_timer_event_compare() {
	const auto now = std::chrono::steady_clock::now();
	auto early = make_event(now + std::chrono::milliseconds(5));
	auto late = make_event(now + std::chrono::milliseconds(10));
	TimerEventCompare compare;
	aver::verify(compare(early, late) && !compare(late, early), "按触发时间升序比较");
	aver::verify(!compare(early, early), "相同对象不小于自身");

	auto same_a = make_event(now + std::chrono::milliseconds(5));
	auto same_b = make_event(now + std::chrono::milliseconds(5));
	aver::verify(compare(same_a, same_b) != compare(same_b, same_a),
		"触发时间相同时按指针地址构成严格全序");
}

// @brief ConcurrentTimerQueue：插入/最早项判断、查询、精准抹除、条件出队与清空。
void test_concurrent_timer_queue() {
	ConcurrentTimerQueue<> queue;
	aver::verify(queue.empty() && queue.size() == 0, "新定时队列为空");

	const auto now = std::chrono::steady_clock::now();
	auto e1 = make_event(now + std::chrono::milliseconds(5));
	auto e2 = make_event(now + std::chrono::milliseconds(10));
	auto e3 = make_event(now + std::chrono::milliseconds(20));

	aver::verify(queue.push(e2), "首个插入项成为最早项");
	aver::verify(queue.push(e1), "更早插入项成为最早项");
	aver::verify(!queue.push(e3), "更晚插入项不改变最早项");
	aver::verify(queue.size() == 3, "队列 size 为 3");

	ConcurrentTimerQueue<>::value_type front;
	aver::verify(queue.peek_front(front) && front == e1, "peek_front 返回最早项 e1");
	aver::verify(queue.erase(e1), "抹除最早项返回 true");
	aver::verify(queue.peek_front(front) && front == e2, "抹除后最早项变为 e2");
	aver::verify(!queue.erase(e1), "抹除不存在项返回 false");

	// 条件不满足：返回 ConditionFalse 并通过回调报告最早项。
	std::chrono::steady_clock::time_point reported{};
	auto status_false = queue.try_pop_if(
		[](const std::shared_ptr<TimerEvent>&) { return false; },
		front,
		[&reported](const std::shared_ptr<TimerEvent>& elem) { reported = elem->tp; });
	aver::verify(status_false == TryPopStatus::ConditionFalse, "条件不满足返回 ConditionFalse");
	aver::verify(reported == e2->tp, "ConditionFalse 时回调收到最早项时间点");
	aver::verify(queue.size() == 2, "ConditionFalse 不出队");

	// 条件满足：返回 Success 并移出元素。
	auto status_success = queue.try_pop_if(
		[](const std::shared_ptr<TimerEvent>&) { return true; },
		front,
		[](const std::shared_ptr<TimerEvent>&) {});
	aver::verify(status_success == TryPopStatus::Success && front == e2, "条件满足返回 Success 并移出最早项");
	aver::verify(queue.size() == 1, "Success 后 size 减 1");

	queue.clear();
	aver::verify(queue.empty(), "clear 后队列为空");
	aver::verify(queue.try_pop_if(
		[](const std::shared_ptr<TimerEvent>&) { return true; },
		front,
		[](const std::shared_ptr<TimerEvent>&) {}) == TryPopStatus::Empty,
		"空队列返回 Empty");
}

// @brief 默认构造与自定义初始化回调：工作线程启动时执行 initial。
void test_thread_timer_initial_callback() {
	ThreadTimer default_timer;
	aver::verify(default_timer.setTimeout([] {}, std::chrono::milliseconds(10000)).valid(),
		"默认构造可注册超时任务");

	std::atomic<bool> initialized{ false };
	ThreadTimer custom_timer([&initialized] {
		initialized.store(true, std::memory_order_release);
		});
	aver::verify(wait_until([&initialized] {
		return initialized.load(std::memory_order_acquire);
		}), "自定义初始化回调被工作线程执行");
}

// @brief 超时任务只触发一次，触发后仍可 clearTimeout 清空句柄。
void test_timeout_once() {
	ThreadTimer timer([] {});
	std::atomic<int> count{ 0 };

	auto handle = timer.setTimeout([&count] {
		count.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(20));
	aver::verify(handle.valid() && handle.is_timeout(), "setTimeout 返回有效超时句柄");
	aver::verify(wait_until([&count] { return count.load(std::memory_order_relaxed) >= 1; }),
		"超时任务按预期触发");
	std::this_thread::sleep_for(std::chrono::milliseconds(40));
	aver::verify(count.load(std::memory_order_relaxed) == 1, "超时任务只触发一次");
	timer.clearTimeout(handle);
	aver::verify(!handle.valid(), "clearTimeout 后句柄失效");
}

// @brief 取消尚未触发的超时任务：回调不执行。
void test_cancel_pending_timeout() {
	ThreadTimer timer([] {});
	std::atomic<int> count{ 0 };

	auto handle = timer.setTimeout([&count] {
		count.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(80));
	timer.clearTimeout(handle);
	aver::verify(!handle.valid(), "取消后句柄立即失效");
	std::this_thread::sleep_for(std::chrono::milliseconds(140));
	aver::verify(count.load(std::memory_order_relaxed) == 0, "已取消的超时任务不会执行");
}

// @brief 周期任务：重复触发，clearInterval 后停止。
void test_interval_and_cancel() {
	ThreadTimer timer([] {});
	std::atomic<int> count{ 0 };

	auto handle = timer.setInterval([&count] {
		count.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(10));
	aver::verify(handle.valid() && handle.is_interval(), "setInterval 返回有效周期句柄");
	aver::verify(wait_until([&count] { return count.load(std::memory_order_relaxed) >= 3; }),
		"周期任务重复触发");

	timer.clearInterval(handle);
	aver::verify(!handle.valid(), "clearInterval 后句柄失效");
	std::this_thread::sleep_for(std::chrono::milliseconds(30));
	const int snapshot = count.load(std::memory_order_relaxed);
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	aver::verify(count.load(std::memory_order_relaxed) == snapshot, "取消周期任务后不再触发");
}

// @brief 统合句柄：超时/周期可反复切换，类型判断准确，错误 clear 抛异常且不改句柄。
void test_unified_handle_switch_and_clear_tags() {
	ThreadTimer timer([] {});
	std::atomic<int> timeout_hits{ 0 };
	std::atomic<int> interval_hits{ 0 };

	auto handle = timer.setTimeout([&timeout_hits] {
		timeout_hits.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(40));
	aver::verify(handle.valid() && handle.is_timeout() && !handle.is_interval(),
		"超时句柄类型判断正确");
	aver::verify(throws_logic_error([&] { timer.clearInterval(handle); }),
		"对超时句柄调用 clearInterval 抛出 std::logic_error");
	aver::verify(handle.valid() && handle.is_timeout(), "抛异常后句柄保持有效且标签不变");
	timer.clearTimeout(handle);
	aver::verify(!handle.valid(), "正确 clearTimeout 后句柄失效");
	timer.clearTimeout(handle);
	aver::verify(!handle.valid(), "空句柄重复 clearTimeout 为幂等空操作");

	handle = timer.setInterval([&interval_hits] {
		interval_hits.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(10));
	aver::verify(handle.valid() && handle.is_interval() && !handle.is_timeout(),
		"句柄可切换为周期事件");
	aver::verify(throws_logic_error([&] { timer.clearTimeout(handle); }),
		"对周期句柄调用 clearTimeout 抛出 std::logic_error");
	aver::verify(handle.valid() && handle.is_interval(), "抛异常后周期句柄保持不变");
	aver::verify(wait_until([&interval_hits] { return interval_hits.load(std::memory_order_relaxed) >= 2; }),
		"切换后的周期任务正常运行");
	timer.clearInterval(handle);
	aver::verify(!handle.valid(), "正确 clearInterval 后句柄失效");

	handle = timer.setTimeout([&timeout_hits] {
		timeout_hits.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(10));
	aver::verify(handle.is_timeout(), "句柄可再次切换回超时事件");
	aver::verify(wait_until([&timeout_hits] { return timeout_hits.load(std::memory_order_relaxed) >= 1; }),
		"切回后的超时任务正常触发");
	timer.clearTimeout(handle);

	handle = timer.setTimerInterval([&interval_hits] {
		interval_hits.fetch_add(1, std::memory_order_relaxed);
		}, std::chrono::milliseconds(10));
	aver::verify(handle.is_interval(), "setTimerInterval 创建周期句柄");
	timer.clearInterval(handle);
	aver::verify(!handle.valid(), "setTimerInterval 句柄可正常清除");
	std::this_thread::sleep_for(std::chrono::milliseconds(40));
	aver::verify(timeout_hits.load(std::memory_order_relaxed) == 1, "超时任务总共只执行一次");
}

// @brief 参数绑定、算术时长与显式 duration 时长。
void test_timer_arguments_and_durations() {
	ThreadTimer timer([] {});
	std::atomic<int> captured{ 0 };
	auto handle = timer.setTimeout([&captured](int value) {
		captured.store(value, std::memory_order_release);
		}, 15, 77);
	aver::verify(handle.valid(), "算术时长加参数的任务注册成功");
	aver::verify(wait_until([&captured] { return captured.load(std::memory_order_acquire) == 77; }),
		"定时回调收到绑定参数");

	std::atomic<bool> duration_fired{ false };
	auto handle2 = timer.setTimeout([&duration_fired] {
		duration_fired.store(true, std::memory_order_release);
		}, std::chrono::milliseconds(10));
	aver::verify(handle2.valid(), "显式 chrono 时长任务注册成功");
	aver::verify(wait_until([&duration_fired] { return duration_fired.load(std::memory_order_acquire); }),
		"显式 chrono 时长任务按时触发");
}

// @brief 析构 ThreadTimer 能及时停止工作线程（长周期任务不会拖慢退出）。
void test_destructor_stops_promptly() {
	const auto begin = std::chrono::steady_clock::now();
	{
		ThreadTimer timer([] {});
		aver::verify(timer.setInterval([] {}, std::chrono::seconds(60)).valid(), "注册 60 秒周期任务");
	}
	const auto elapsed = std::chrono::steady_clock::now() - begin;
	aver::verify(elapsed < std::chrono::seconds(1), "ThreadTimer 析构在一秒内完成");
}

// @brief timer 模块自测入口。
export void run() {
	test_wake_event();
	test_timer_event_compare();
	test_concurrent_timer_queue();
	test_thread_timer_initial_callback();
	test_timeout_once();
	test_cancel_pending_timeout();
	test_interval_and_cancel();
	test_unified_handle_switch_and_clear_tags();
	test_timer_arguments_and_durations();
	test_destructor_stops_promptly();
}

} // namespace timer
} // namespace Test
