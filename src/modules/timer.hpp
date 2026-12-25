// @brief utils.timer —— 线程级定时器：thread_pool 驱动、索引最小堆、句柄取消与 Windows 高精度设置。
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
import utils.primitives;
import utils.concurrency;

namespace common {

// @brief 定时队列条件出队的结果状态。
enum class TryPopStatus {
	Empty,
	ConditionFalse,
	Success
};

using AtomicLock = atomic_lock;
using AtomicLockGuard = std::lock_guard<atomic_lock>;

// @brief 可唤醒工作线程的事件：三态原子标志 + binary_semaphore 消除丢失唤醒且无 mutex/cv 开销。
class WakeEvent {
	static constexpr std::uint8_t kIdle = 0;
	static constexpr std::uint8_t kSignaled = 1;
	static constexpr std::uint8_t kWaiting = 2;

	std::atomic<std::uint8_t> state_{ kIdle };
	std::binary_semaphore sem_{ 0 };

public:
	// @brief 唤醒等待方。
	void wake() noexcept {
		std::uint8_t s = state_.load(std::memory_order_acquire);
		for (;;) {
			if (s == kSignaled) return;
			if (s == kWaiting) {
				if (state_.compare_exchange_weak(s, kIdle, std::memory_order_acq_rel, std::memory_order_relaxed)) {
					sem_.release();
					return;
				}
				continue;
			}
			if (state_.compare_exchange_weak(s, kSignaled, std::memory_order_acq_rel, std::memory_order_relaxed)) {
				return;
			}
		}
	}

	// @brief 最多等待到指定时间点，收到唤醒返回 true。
	template<class Rep, class Per>
	bool wait_until(const std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<Rep, Per>>& tp) {
		std::uint8_t s = state_.load(std::memory_order_acquire);
		for (;;) {
			if (s == kSignaled) {
				if (state_.compare_exchange_weak(s, kIdle, std::memory_order_acq_rel, std::memory_order_relaxed)) {
					return true;
				}
				continue;
			}
			if (s == kIdle) {
				if (state_.compare_exchange_weak(s, kWaiting, std::memory_order_acq_rel, std::memory_order_relaxed)) {
					break;
				}
				continue;
			}
			state_.wait(s, std::memory_order_acquire);
			s = state_.load(std::memory_order_acquire);
		}
		if (sem_.try_acquire_until(tp)) {
			return true;
		}
		std::uint8_t expected = kWaiting;
		if (state_.compare_exchange_strong(expected, kIdle, std::memory_order_acq_rel, std::memory_order_relaxed)) {
			return false;
		}
		// wake() 已抢先将状态从 kWaiting 改出并即将 release，吞掉该信号返回 true。
		sem_.acquire();
		return true;
	}

	// @brief 阻塞等待一次唤醒。
	void wait() noexcept {
		std::uint8_t s = state_.load(std::memory_order_acquire);
		for (;;) {
			if (s == kSignaled) {
				if (state_.compare_exchange_weak(s, kIdle, std::memory_order_acq_rel, std::memory_order_relaxed)) {
					return;
				}
				continue;
			}
			if (s == kIdle) {
				if (state_.compare_exchange_weak(s, kWaiting, std::memory_order_acq_rel, std::memory_order_relaxed)) {
					sem_.acquire();
					return;
				}
				continue;
			}
			state_.wait(s, std::memory_order_acquire);
			s = state_.load(std::memory_order_acquire);
		}
	}
};

// @brief 超时定时器标签类型。
struct TimeoutTag {};
// @brief 周期定时器标签类型。
struct IntervalTag {};

// @brief 定时事件：回调、周期、到期时间、堆索引与取消标记。
struct TimerEvent {
	static constexpr std::size_t kNoIndex = static_cast<std::size_t>(-1);

	std::move_only_function<void()> fn;
	std::chrono::steady_clock::duration interval;
	std::chrono::steady_clock::time_point tp;
	bool is_interval;
	std::size_t heap_index{ kNoIndex };
	std::atomic<bool> cancelled{ false };

	template <typename F>
	TimerEvent(F&& _fn, std::chrono::steady_clock::duration _interval,
		std::chrono::steady_clock::time_point _tp, bool _is_interval)
		: fn(std::forward<F>(_fn)), interval(_interval), tp(_tp), is_interval(_is_interval) {}
};

// @brief 按触发时间升序、同时间按对象地址升序的严格全序比较器。
struct TimerEventCompare {
	using is_transparent = void;
	bool operator()(const std::shared_ptr<TimerEvent>& lhs, const std::shared_ptr<TimerEvent>& rhs) const noexcept {
		if (lhs->tp != rhs->tp) return lhs->tp < rhs->tp;
		return std::less<const TimerEvent*>{}(lhs.get(), rhs.get());
	}
};

// @brief 线程安全定时事件索引最小堆：O(1) 窥探、O(log N) 插入与按索引删除、零红黑树节点分配。
template <class Mutex = AtomicLock>
class ConcurrentTimerQueue {
public:
	using value_type = std::shared_ptr<TimerEvent>;
	using size_type = std::size_t;

	// @brief 插入事件，返回其是否成为最早到期项。
	bool push(value_type val) {
		std::lock_guard lock(mtx_);
		const TimerEvent* raw = val.get();
		const std::size_t idx = heap_.size();
		val->heap_index = idx;
		heap_.push_back(std::move(val));
		sift_up(idx);
		return heap_.front().get() == raw;
	}

	// @brief 在持锁下重新设置周期事件下次到期时间并入堆，消除 tp 数据竞争。
	bool requeue_interval(value_type val, std::chrono::steady_clock::time_point next_tp) {
		std::lock_guard lock(mtx_);
		if (!val || val->cancelled.load(std::memory_order_acquire)) return false;
		val->tp = next_tp;
		TimerEvent* raw = val.get();
		const std::size_t idx = heap_.size();
		val->heap_index = idx;
		heap_.push_back(std::move(val));
		sift_up(idx);
		return heap_.front().get() == raw;
	}

	// @brief 按索引 O(log N) 物理移除指定事件，返回其是否为最早到期项。
	bool erase(const value_type& val) {
		std::lock_guard lock(mtx_);
		if (!val || val->heap_index == TimerEvent::kNoIndex || val->heap_index >= heap_.size()) {
			return false;
		}
		const std::size_t idx = val->heap_index;
		if (heap_[idx].get() != val.get()) return false;
		const bool was_earliest = (idx == 0);
		remove_at(idx);
		return was_earliest;
	}

	// @brief 对最早事件做条件出队。
	template <typename Pred, typename OnConditionFalse>
	TryPopStatus try_pop_if(Pred&& pred, value_type& out_result, OnConditionFalse&& on_cond_false) {
		std::lock_guard lock(mtx_);
		if (heap_.empty()) return TryPopStatus::Empty;
		if (pred(heap_.front())) {
			out_result = heap_.front();
			remove_at(0);
			return TryPopStatus::Success;
		}
		on_cond_false(heap_.front());
		return TryPopStatus::ConditionFalse;
	}

	void clear() {
		std::lock_guard lock(mtx_);
		for (auto& e : heap_) e->heap_index = TimerEvent::kNoIndex;
		heap_.clear();
	}

	bool peek_front(value_type& result) const {
		std::lock_guard lock(mtx_);
		if (heap_.empty()) return false;
		result = heap_.front();
		return true;
	}

	[[nodiscard]] bool empty() const {
		std::lock_guard lock(mtx_);
		return heap_.empty();
	}

	[[nodiscard]] size_type size() const {
		std::lock_guard lock(mtx_);
		return heap_.size();
	}

private:
	void swap_nodes(std::size_t a, std::size_t b) noexcept {
		std::swap(heap_[a], heap_[b]);
		heap_[a]->heap_index = a;
		heap_[b]->heap_index = b;
	}

	void sift_up(std::size_t idx) noexcept {
		while (idx > 0) {
			const std::size_t parent = (idx - 1) >> 1;
			if (!comp_(heap_[idx], heap_[parent])) break;
			swap_nodes(idx, parent);
			idx = parent;
		}
	}

	void sift_down(std::size_t idx) noexcept {
		const std::size_t n = heap_.size();
		for (;;) {
			const std::size_t left = (idx << 1) + 1;
			const std::size_t right = left + 1;
			std::size_t smallest = idx;
			if (left < n && comp_(heap_[left], heap_[smallest])) smallest = left;
			if (right < n && comp_(heap_[right], heap_[smallest])) smallest = right;
			if (smallest == idx) break;
			swap_nodes(idx, smallest);
			idx = smallest;
		}
	}

	void remove_at(std::size_t idx) noexcept {
		const std::size_t last = heap_.size() - 1;
		heap_[idx]->heap_index = TimerEvent::kNoIndex;
		if (idx == last) {
			heap_.pop_back();
			return;
		}
		heap_[idx] = std::move(heap_[last]);
		heap_[idx]->heap_index = idx;
		heap_.pop_back();
		if (idx > 0 && comp_(heap_[idx], heap_[(idx - 1) >> 1])) sift_up(idx);
		else sift_down(idx);
	}

	std::vector<value_type> heap_;
	[[no_unique_address]] TimerEventCompare comp_{};
	mutable Mutex mtx_;
};

// @brief timer 内部平台细节：工作线程调优与进程级高精度引用计数守卫。
namespace timer_detail {

#if defined(_WIN32)
using zw_set_timer_resolution_fn = NTSTATUS(__stdcall*)(ULONG, BOOLEAN, PULONG);

inline zw_set_timer_resolution_fn zw_set_timer_resolution() noexcept {
	static const auto fn = reinterpret_cast<zw_set_timer_resolution_fn>(
		GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "ZwSetTimerResolution"));
	return fn;
}

inline std::atomic<int> g_active_timer_tuners{ 0 };
inline AtomicLock g_timer_process_lock{};
inline PROCESS_POWER_THROTTLING_STATE g_saved_throttling{};
inline bool g_throttling_saved = false;

// @brief 定时器精度调优 RAII 守卫：进程级分辨率与功耗策略按活跃实例引用计数共享。
class timer_tuning_guard {
public:
	timer_tuning_guard() noexcept {
		{
			AtomicLockGuard lock(g_timer_process_lock);
			if (g_active_timer_tuners.fetch_add(1, std::memory_order_acq_rel) == 0) {
				if (const auto set_res = zw_set_timer_resolution()) {
					ULONG cur = 0;
					set_res(10000, TRUE, &cur);
				}
				g_saved_throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
				if (GetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
					&g_saved_throttling, sizeof(g_saved_throttling))) {
					PROCESS_POWER_THROTTLING_STATE state{};
					state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
					state.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
					state.StateMask = 0;
					if (SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
						&state, sizeof(state))) {
						g_throttling_saved = true;
					}
				}
			}
		}

		HANDLE thread = GetCurrentThread();
		DWORD_PTR proc_mask = 0, sys_mask = 0;
		if (GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask) && proc_mask != 0) {
			DWORD_PTR desired = proc_mask & ~static_cast<DWORD_PTR>(1);
			if (desired == 0) desired = proc_mask;
			const DWORD_PTR old = SetThreadAffinityMask(thread, desired);
			if (old != 0) { old_affinity_ = old; affinity_changed_ = true; }
		}
		const int old_prio = GetThreadPriority(thread);
		if (old_prio != THREAD_PRIORITY_ERROR_RETURN && SetThreadPriority(thread, THREAD_PRIORITY_ABOVE_NORMAL)) {
			old_priority_ = old_prio; priority_changed_ = true;
		}
	}

	~timer_tuning_guard() noexcept {
		if (priority_changed_) SetThreadPriority(GetCurrentThread(), old_priority_);
		if (affinity_changed_) SetThreadAffinityMask(GetCurrentThread(), old_affinity_);

		AtomicLockGuard lock(g_timer_process_lock);
		if (g_active_timer_tuners.fetch_sub(1, std::memory_order_acq_rel) == 1) {
			if (g_throttling_saved) {
				SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
					&g_saved_throttling, sizeof(g_saved_throttling));
				g_throttling_saved = false;
			}
			if (const auto set_res = zw_set_timer_resolution()) {
				ULONG cur = 0;
				set_res(10000, FALSE, &cur);
			}
		}
	}

	timer_tuning_guard(const timer_tuning_guard&) = delete;
	timer_tuning_guard& operator=(const timer_tuning_guard&) = delete;

private:
	DWORD_PTR old_affinity_ = 0;
	bool affinity_changed_ = false;
	int old_priority_ = THREAD_PRIORITY_NORMAL;
	bool priority_changed_ = false;
};
#endif

struct no_settle_guard {};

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
	[[nodiscard]] bool valid() const noexcept { return event != nullptr; }
	[[nodiscard]] bool is_timeout() const noexcept { return event != nullptr && !event->is_interval; }
	[[nodiscard]] bool is_interval() const noexcept { return event != nullptr && event->is_interval; }
};

export using TimeoutHandle = TimerHandle;
export using IntervalHandle = TimerHandle;

// @brief 线程级定时器：基于 async::thread_pool 与索引最小堆执行超时和周期任务。
export class ThreadTimer {
private:
	struct Prop {
		ConcurrentTimerQueue<AtomicLock> timer_queue;
		WakeEvent worker_event;
		std::move_only_function<void()> initial;
	};

	std::shared_ptr<Prop> prop;
	async::thread_pool worker_pool_{ 1 };

	template<class DefaultDur = std::chrono::milliseconds, class TimeType, class F, class... Args>
	std::shared_ptr<TimerEvent> create_timer(bool is_interval, F&& f, TimeType time, Args&&... args) {
		auto resolved_time = [&]() -> std::chrono::steady_clock::duration {
			if constexpr (std::is_arithmetic_v<std::decay_t<TimeType>>) {
				const auto clamped = time < 0 ? static_cast<TimeType>(0) : time;
				return DefaultDur(static_cast<long long>(clamped));
			} else {
				return time < std::chrono::steady_clock::duration::zero()
					? std::chrono::steady_clock::duration::zero()
					: std::chrono::duration_cast<std::chrono::steady_clock::duration>(time);
			}
		}();

		const auto tp = std::chrono::steady_clock::now() + resolved_time;
		auto fn = [f = std::forward<F>(f), ...args = std::forward<Args>(args)]() mutable {
			std::invoke(f, args...);
		};
		auto ev = std::make_shared<TimerEvent>(std::move(fn), resolved_time, tp, is_interval);
		if (prop->timer_queue.push(ev)) {
			prop->worker_event.wake();
		}
		return ev;
	}

	void cancel_timer(TimerHandle& handle) {
		if (handle.valid()) {
			handle.event->cancelled.store(true, std::memory_order_release);
			if (prop->timer_queue.erase(handle.event)) {
				prop->worker_event.wake();
			}
			handle.event.reset();
		}
	}

	static void worker_main(std::shared_ptr<Prop> p, std::stop_token st) {
		[[maybe_unused]] auto tuning = timer_detail::apply_timer_tuning();
		if (p->initial) {
			try { p->initial(); } catch (...) {}
		}
		while (!st.stop_requested()) {
			const auto now = std::chrono::steady_clock::now();
			std::chrono::steady_clock::time_point next_tp{};
			std::shared_ptr<TimerEvent> item;

			const auto status = p->timer_queue.try_pop_if(
				[now](const std::shared_ptr<TimerEvent>& elem) noexcept { return elem->tp <= now; },
				item,
				[&next_tp](const std::shared_ptr<TimerEvent>& elem) noexcept { next_tp = elem->tp; });

			if (status == TryPopStatus::Empty) {
				p->worker_event.wait();
				continue;
			}
			if (status == TryPopStatus::ConditionFalse) {
				p->worker_event.wait_until(next_tp);
				continue;
			}
			if (st.stop_requested()) break;
			if (item->cancelled.load(std::memory_order_acquire)) continue;

			try {
				item->fn();
			} catch (...) {}

			if (item->is_interval && !item->cancelled.load(std::memory_order_acquire)) {
				p->timer_queue.requeue_interval(std::move(item), std::chrono::steady_clock::now() + item->interval);
			}
		}
		p->timer_queue.clear();
	}

public:
	template<class F>
	explicit ThreadTimer(F&& f) : prop(std::make_shared<Prop>()) {
		prop->initial = std::forward<F>(f);
		worker_pool_.enqueue_detach([p = prop](std::stop_token st) {
			ThreadTimer::worker_main(std::move(p), st);
		});
	}

	ThreadTimer() : ThreadTimer([] {}) {}

	~ThreadTimer() {
		if (prop) {
			worker_pool_.request_stop();
			prop->worker_event.wake();
		}
		worker_pool_.shutdown(async::thread_pool::shutdown_policy::cancel_pending);
	}

	template<class DefaultDur = std::chrono::milliseconds, class TimeType, class F, class... Args>
	TimeoutHandle setTimeout(F&& f, TimeType time, Args&&... args) {
		return TimeoutHandle{ create_timer<DefaultDur>(false, std::forward<F>(f), time, std::forward<Args>(args)...) };
	}

	template<class DefaultDur = std::chrono::milliseconds, class TimeType, class F, class... Args>
	IntervalHandle setInterval(F&& f, TimeType time, Args&&... args) {
		return IntervalHandle{ create_timer<DefaultDur>(true, std::forward<F>(f), time, std::forward<Args>(args)...) };
	}

	template<class DefaultDur = std::chrono::milliseconds, class TimeType, class F, class... Args>
	IntervalHandle setTimerInterval(F&& f, TimeType time, Args&&... args) {
		return setInterval<DefaultDur>(std::forward<F>(f), time, std::forward<Args>(args)...);
	}

	void clearTimeout(TimerHandle& handle) {
		if (!handle.valid()) return;
		if (!handle.is_timeout()) throw std::logic_error("clearTimeout: handle refers to an interval timer");
		cancel_timer(handle);
	}

	void clearInterval(TimerHandle& handle) {
		if (!handle.valid()) return;
		if (!handle.is_interval()) throw std::logic_error("clearInterval: handle refers to a timeout timer");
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

// @brief 负时长钳制为 0、回调抛异常不杀死工作循环、WakeEvent 并发唤醒不丢失。
void test_negative_duration_and_exception_isolation() {
	ThreadTimer timer;
	std::atomic<bool> neg_fired{ false };
	aver::verify(timer.setTimeout([&neg_fired] {
		neg_fired.store(true, std::memory_order_release);
	}, -25).valid(), "负时长定时任务注册成功");
	aver::verify(wait_until([&neg_fired] { return neg_fired.load(std::memory_order_acquire); }),
		"负时长钳制为 0 后立即触发");

	std::atomic<bool> threw{ false }, after_throw{ false };
	timer.setTimeout([&threw] {
		threw.store(true, std::memory_order_release);
		throw std::runtime_error("timer callback failure");
	}, 5);
	aver::verify(wait_until([&threw] { return threw.load(std::memory_order_acquire); }),
		"抛异常回调已执行");
	timer.setTimeout([&after_throw] {
		after_throw.store(true, std::memory_order_release);
	}, 15);
	aver::verify(wait_until([&after_throw] { return after_throw.load(std::memory_order_acquire); }),
		"回调异常不终止 timer 工作循环");

	WakeEvent ev;
	std::atomic<int> woke{ 0 };
	std::atomic<bool> stop{ false };
	std::thread waker([&] {
		for (int i = 0; i < 200; ++i) {
			ev.wake();
			std::this_thread::yield();
		}
		stop.store(true, std::memory_order_release);
		ev.wake();
	});
	while (!stop.load(std::memory_order_acquire)) {
		if (ev.wait_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(1))) {
			woke.fetch_add(1, std::memory_order_relaxed);
		}
	}
	waker.join();
	ev.wake();
	ev.wait();
	aver::verify(woke.load(std::memory_order_relaxed) >= 1, "WakeEvent 并发唤醒与超时竞争无死锁");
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
	test_negative_duration_and_exception_isolation();
}

} // namespace timer
} // namespace Test
