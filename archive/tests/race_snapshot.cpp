// ============================================================================
//  race_snapshot.cpp —— 快照读写的正确性压力验证
//
//  bench_race 只看"读到的字符串是不是空的"，抓不到撕裂和踩内存：
//   · 快照节点写完之后被复用到下一个值；
//   · 读者的"取到指针"和"拷完内容"之间，写者已经换了两代；
//   · ~Property 放掉最后一个快照时，读者可能正在拷它。
//  这三种情况下如果协议写错了，读者拿到的 wstring 会是"半新半旧"，
//  或者内部缓冲已经被 free 掉（读到垃圾）。
//
//  所以这里的读者不看吞吐，只**校验不变式**：
//  写者每次写 43 个**同一个字母**；读者拿到的必须长度 43 且 43 个字符全相同。
//  任何一次撕裂（比如前半是 'a' 后半是 'b'）或读了已释放的缓冲，都会立刻破坏它。
//
//  三个阶段：单属性高压、多属性并发、以及"边写边析构"的属性轮换。
// ============================================================================
import std;
import utils.property;

#include "bench_util.hpp"

using namespace common;
using bu::keep;

namespace {

	constexpr std::size_t kLength = 43;

	// 只有「构造它的线程」被当作宿主线程：别的线程读写它都走跨线程分支。
	struct TestHost final : PropertyHost {
		TestHost() : owner_(std::this_thread::get_id()) {}
		void RequestFrame() noexcept override {}
		[[nodiscard]] bool IsHostThread() const noexcept override {
			return std::this_thread::get_id() == owner_;
		}

	private:
		std::thread::id owner_;
	};

	std::wstring MakeUniform(std::uint64_t counter) {
		// 全部字符相同 → 任何撕裂都会让"43 个字符全相同"不成立。
		return std::wstring(kLength, static_cast<wchar_t>(L'a' + (counter & 15)));
	}

	struct Verdict {
		std::uint64_t reads = 0;
		std::uint64_t torn = 0;
		std::uint64_t wrongSize = 0;
		std::uint64_t emptyReads = 0;
	};

	// 校验一条读到的字符串是否满足写者的不变式。
	void Check(const std::wstring& value, Verdict& verdict) {
		++verdict.reads;
		if (value.empty()) {
			++verdict.emptyReads;
			return;
		}
		if (value.size() != kLength) {
			++verdict.wrongSize;
			return;
		}
		const wchar_t first = value[0];
		if (first < L'a' || first > L'p') {
			++verdict.torn;
			return;
		}
		for (std::size_t index = 1; index < kLength; ++index) {
			if (value[index] != first) {
				++verdict.torn;
				return;
			}
		}
	}

	void Report(const char* title, const Verdict& verdict) {
		const bool clean = verdict.torn == 0 && verdict.wrongSize == 0 && verdict.emptyReads == 0;
		std::printf("%-34s 读 %10llu  撕裂 %llu  长度错 %llu  空读 %llu  %s\n",
			title,
			static_cast<unsigned long long>(verdict.reads),
			static_cast<unsigned long long>(verdict.torn),
			static_cast<unsigned long long>(verdict.wrongSize),
			static_cast<unsigned long long>(verdict.emptyReads),
			clean ? "OK" : "**失败**");
	}

	// 阶段一：1 写者 + N 读者，同一个 Property<wstring>。
	void SingleProperty(int readers, int millis) {
		Property<std::wstring> property(MakeUniform(0));
		std::atomic<bool> stop{ false };
		std::atomic<std::uint64_t> writes{ 0 };

		std::thread writer([&] {
			std::uint64_t counter = 0;
			while (!stop.load(std::memory_order_relaxed)) {
				property = MakeUniform(++counter);
			}
			writes.store(counter, std::memory_order_relaxed);
		});

		std::vector<Verdict> verdicts(static_cast<std::size_t>(readers));
		std::vector<std::thread> readThreads;
		readThreads.reserve(static_cast<std::size_t>(readers));
		for (int index = 0; index < readers; ++index) {
			readThreads.emplace_back([&property, &stop, &verdicts, index] {
				Verdict& verdict = verdicts[static_cast<std::size_t>(index)];
				while (!stop.load(std::memory_order_relaxed)) {
					Check(property.PeekCopy(), verdict);
				}
			});
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(millis));
		stop.store(true);
		writer.join();
		for (auto& thread : readThreads) {
			thread.join();
		}

		Verdict total;
		for (const Verdict& verdict : verdicts) {
			total.reads += verdict.reads;
			total.torn += verdict.torn;
			total.wrongSize += verdict.wrongSize;
			total.emptyReads += verdict.emptyReads;
		}
		char title[96];
		std::snprintf(title, sizeof title, "阶段一 %d 读者 / 写 %llu 次", readers,
			static_cast<unsigned long long>(writes.load()));
		Report(title, total);
	}

	// 阶段二：N 个属性各自 1 写 1 读（多线程各自的池 + 回收队列同时工作）。
	void MultiProperty(int groups, int millis) {
		static TestHost host;
		struct Cell {
			std::unique_ptr<Property<std::wstring>> property;
			Verdict verdict;
		};
		std::vector<Cell> cells(static_cast<std::size_t>(groups));
		for (Cell& cell : cells) {
			cell.property = std::make_unique<Property<std::wstring>>(MakeUniform(0));
			cell.property->AttachHost(&host);
		}

		std::atomic<bool> stop{ false };
		std::vector<std::thread> threads;
		for (Cell& cell : cells) {
			Property<std::wstring>* property = cell.property.get();
			threads.emplace_back([property, &stop] {
				std::uint64_t counter = 0;
				while (!stop.load(std::memory_order_relaxed)) {
					*property = MakeUniform(++counter);
				}
			});
			Verdict* verdict = &cell.verdict;
			threads.emplace_back([property, &stop, verdict] {
				while (!stop.load(std::memory_order_relaxed)) {
					Check(property->PeekCopy(), *verdict);
				}
			});
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(millis));
		stop.store(true);
		for (auto& thread : threads) {
			thread.join();
		}

		Verdict total;
		for (const Cell& cell : cells) {
			total.reads += cell.verdict.reads;
			total.torn += cell.verdict.torn;
			total.wrongSize += cell.verdict.wrongSize;
			total.emptyReads += cell.verdict.emptyReads;
		}
		char title[96];
		std::snprintf(title, sizeof title, "阶段二 %d 组（各写各读）", groups);
		Report(title, total);
	}

	// 阶段三：属性被反复创建/写入/析构（每个析构都会放掉最后一个快照），
	// 同时别的线程在同一份线程本地节点池上做读 —— 最容易暴露"复用太早"。
	void PropertyChurn(int workers, int millis) {
		static TestHost host;
		std::atomic<bool> stop{ false };
		std::atomic<std::uint64_t> alive{ 0 };
		std::vector<Verdict> verdicts(static_cast<std::size_t>(workers));
		std::vector<std::thread> threads;

		for (int index = 0; index < workers; ++index) {
			Verdict* verdict = &verdicts[static_cast<std::size_t>(index)];
			threads.emplace_back([&stop, verdict, &alive] {
				std::uint64_t counter = 0;
				while (!stop.load(std::memory_order_relaxed)) {
					auto property = std::make_unique<Property<std::wstring>>(MakeUniform(counter));
					property->AttachHost(&host);
					alive.fetch_add(1, std::memory_order_relaxed);
					for (int round = 0; round < 8; ++round) {
						*property = MakeUniform(++counter);
						Check(property->PeekCopy(), *verdict);   // 宿主线程读 → committed_
						Check(static_cast<std::wstring>(*property), *verdict);   // 走快照
					}
					alive.fetch_sub(1, std::memory_order_relaxed);
				}
			});
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(millis));
		stop.store(true);
		for (auto& thread : threads) {
			thread.join();
		}

		Verdict total;
		for (const Verdict& verdict : verdicts) {
			total.reads += verdict.reads;
			total.torn += verdict.torn;
			total.wrongSize += verdict.wrongSize;
			total.emptyReads += verdict.emptyReads;
		}
		Report("阶段三 属性轮换（边写边析构）", total);
	}

	// 阶段四：另一种大类型（vector），确认读写协议与 T 无关。
	void VectorPayload(int readers, int millis) {
		Property<std::vector<int>> property(std::vector<int>(64, 0));
		std::atomic<bool> stop{ false };
		std::atomic<std::uint64_t> torn{ 0 };
		std::atomic<std::uint64_t> reads{ 0 };

		std::thread writer([&] {
			std::vector<int> value(64, 0);
			std::uint64_t counter = 0;
			while (!stop.load(std::memory_order_relaxed)) {
				const int fill = static_cast<int>(++counter & 1023);
				std::fill(value.begin(), value.end(), fill);
				property = value;
			}
		});

		std::vector<std::thread> readThreads;
		for (int index = 0; index < readers; ++index) {
			readThreads.emplace_back([&property, &stop, &torn, &reads] {
				std::uint64_t local = 0;
				while (!stop.load(std::memory_order_relaxed)) {
					const std::vector<int> snapshot = property.PeekCopy();
					if (snapshot.size() != 64) {
						torn.fetch_add(1, std::memory_order_relaxed);
						continue;
					}
					for (int element : snapshot) {
						if (element != snapshot[0]) {
							torn.fetch_add(1, std::memory_order_relaxed);
							break;
						}
					}
					++local;
				}
				reads.fetch_add(local, std::memory_order_relaxed);
			});
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(millis));
		stop.store(true);
		writer.join();
		for (auto& thread : readThreads) {
			thread.join();
		}

		char title[96];
		std::snprintf(title, sizeof title, "阶段四 vector<int>(64) / %d 读者", readers);
		Report(title, Verdict{ reads.load(), torn.load(), 0, 0 });
	}

	// 阶段五（R67）：读者走**租约**而不是拷贝 —— 写者每代换一个节点，
	// 读者在节点上直接读 43 个字符。这条路径最怕的情形是"认领到的节点其实已经
	// 回池、正被下一个写者赋值"（计数 ABA），那会立刻读到半新半旧的值。
	void LeaseReaders(int readers, int millis) {
		Property<std::wstring> property(MakeUniform(0));
		std::atomic<bool> stop{ false };
		std::atomic<std::uint64_t> writes{ 0 };

		std::thread writer([&] {
			std::uint64_t counter = 0;
			while (!stop.load(std::memory_order_relaxed)) {
				property = MakeUniform(++counter);
			}
			writes.store(counter, std::memory_order_relaxed);
		});

		std::vector<Verdict> verdicts(static_cast<std::size_t>(readers));
		std::vector<std::thread> readThreads;
		for (int index = 0; index < readers; ++index) {
			readThreads.emplace_back([&property, &stop, &verdicts, index] {
				Verdict& verdict = verdicts[static_cast<std::size_t>(index)];
				while (!stop.load(std::memory_order_relaxed)) {
					auto lease = property.PeekLease();
					if (!lease) {
						++verdict.emptyReads;
						continue;
					}
					// 在租约上多读几遍：租约期内值必须完全不变（不可变快照）。
					for (int repeat = 0; repeat < 4; ++repeat) {
						Check(*lease, verdict);
					}
				}
			});
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(millis));
		stop.store(true);
		writer.join();
		for (auto& thread : readThreads) {
			thread.join();
		}

		Verdict total;
		for (const Verdict& verdict : verdicts) {
			total.reads += verdict.reads;
			total.torn += verdict.torn;
			total.wrongSize += verdict.wrongSize;
			total.emptyReads += verdict.emptyReads;
		}
		char title[96];
		std::snprintf(title, sizeof title, "阶段五 租约读 %d 读者 / 写 %llu 次", readers,
			static_cast<unsigned long long>(writes.load()));
		Report(title, total);
	}

}  // namespace

int main() {
	bu::init_console();
	std::printf("### race_snapshot —— 快照读写的正确性验证（不变式：43 个同字母）\n\n");

	SingleProperty(1, 700);
	SingleProperty(4, 700);
	SingleProperty(8, 700);
	MultiProperty(4, 700);
	PropertyChurn(4, 700);
	VectorPayload(4, 700);
	LeaseReaders(1, 700);
	LeaseReaders(4, 700);
	LeaseReaders(8, 700);

	std::printf("\n（撕裂/长度错/空读都必须为 0；非 0 说明快照读写协议有问题）\n");
	keep(0);
	return 0;
}
