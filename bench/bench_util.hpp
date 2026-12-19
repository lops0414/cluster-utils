// ============================================================================
//  bench_util.hpp —— 压测公用件（计时 / 表格 / 防优化 sinking）
//
//  本文件不做模块化：它只是个普通头文件，std 的名字由 bench .cpp 里的
//  `import std;` 提供。所以这里不写 #include <...>。
// ============================================================================
#pragma once

#if defined(_WIN32)
#define NOMINMAX   // 否则 std::max/std::min 会被 windows.h 的宏吃掉
#include <windows.h>
#endif

namespace bu {

	using Clock = std::chrono::steady_clock;

	// 防优化：把值汇进一个非原子的进程级累加器。放在循环外调用，不进入测量区。
	inline std::uint64_t& Sink() noexcept {
		static std::uint64_t sink = 0;
		return sink;
	}

	template <class T>
	inline void keep(T value) noexcept {
		if constexpr (std::is_arithmetic_v<T>) {
			Sink() += static_cast<std::uint64_t>(value);
		}
		else if constexpr (std::is_pointer_v<T>) {
			Sink() += reinterpret_cast<std::uint64_t>(value);
		}
		else {
			Sink() += 1;
		}
	}

	// 一次测量的结果：只保留「最好一次」的 ns/op（噪声最小）。
	struct sample {
		double ns = 0.0;

		[[nodiscard]] double mops() const noexcept {
			return ns > 0.0 ? 1000.0 / ns : 0.0;
		}
	};

	// timeit(iters, repeats, fn)：fn(std::size_t n) 把同一件事做 n 次。
	// 一次预热 + repeats 次测量，取最小值。
	template <class Fn>
	sample timeit(std::size_t iters, int repeats, Fn&& fn) {
		const std::size_t warm = iters / 8 + 1;
		fn(warm);

		double best = 1e18;
		for (int r = 0; r < repeats; ++r) {
			const auto t0 = Clock::now();
			fn(iters);
			const auto t1 = Clock::now();
			const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count()
				/ static_cast<double>(iters);
			if (ns < best) {
				best = ns;
			}
		}
		return sample{ best };
	}

	// 对齐打印一张表：`case  ns/op  Mops/s  note`
	class table {
	public:
		explicit table(const char* title) : title_(title) {}

		void add(const char* name, sample value, const char* note = "") {
			rows_.push_back(row{ std::string(name), value, note ? note : "" });
		}

		void print() const {
			std::cout << std::format("\n=== {} ===\n", title_);
			std::cout << std::format("{:<56} {:9} {:10}  {}\n", "case", "ns/op", "Mops/s", "note");
			for (const row& r : rows_) {
				std::cout << std::format("{:<56} {:9.3} {:10.1}  {}\n", r.name.c_str(), r.value.ns, r.value.mops(), r.note.c_str());
			}
		}

	private:
		// 名字存 std::string：调用点常用栈上的 char[96] 拼名字，
		// 存裸指针会在 add 之后立刻悬垂（第一版就踩了，五行同名）。
		struct row {
			std::string name;
			sample value;
			std::string note;
		};

		const char* title_;
		std::vector<row> rows_;
	};

	// Windows 控制台按 UTF-8 输出，中文列名不至于变问号。
	inline void init_console() {
#if defined(_WIN32)
		::SetConsoleOutputCP(CP_UTF8);
#endif
		// 不碰 C 的 stdout：import std 不提供它，且 include <cstdio> 会触发
		// GCC 15 的 std 模块 ICE（c++/124477）。表格按轮次打印，退出时统一 flush。
	}

}  // namespace bu
