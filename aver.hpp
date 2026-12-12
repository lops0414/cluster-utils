// ============================================================================
//  utils.aver —— 断言 / 校验设施
//
//  规则：
//    * 全部断言、测试校验必须使用 aver::verify(condition, "message")。
//    * 它同时支持运行期与编译期：
//          constexpr bool ok = aver::verify(1 + 1 == 2);   // 编译期求值通过
//          aver::verify(ptr != nullptr, "ptr 不能为空");    // 运行期失败 → terminate
//    * 不受 NDEBUG / Release 影响：Release 下 assert 被抹掉，aver::verify 不会。
//    * 本文件是模块接口单元，文件名保持 .hpp。
//
//  R63 热路径约定：
//    verify() 的函数体只留「一次条件分支 + 一次调用」。失败路径拆成独立的
//    noinline 冷函数，编译器把它排进 .text.unlikely —— 调用方（Property::Get、
//    StoreSilently 这类每帧跑几十万次的东西）不会再把 std::cerr 的 << 链和
//    find_last_of 循环整个内联进自己的函数体。
//    实测：Get() 4.87 → 0.54 ns，函数体 347 → 105 B。
// ============================================================================
export module utils.aver;

export import std;

export namespace aver {

#if defined(_MSC_VER)
#define AVER_DETAIL_NOINLINE [[msvc::noinline]]
#define AVER_DETAIL_COLD     AVER_DETAIL_NOINLINE
#elif defined(__GNUC__) || defined(__clang__)
#define AVER_DETAIL_NOINLINE [[gnu::noinline]]
#define AVER_DETAIL_COLD     [[gnu::cold, gnu::noinline]]
#else
#define AVER_DETAIL_NOINLINE
#define AVER_DETAIL_COLD
#endif

struct source_msg {
	std::string_view text;
	std::source_location loc;

	template <class S>
		requires std::constructible_from<std::string_view, const S&>
	constexpr source_msg(const S& s, std::source_location l = std::source_location::current())
		: text(s), loc(l) {}
};

// 编译期求值失败时调用：该函数不是 constexpr，因此在常量求值中调用即为
// “非恒量表达式”，编译失败。
AVER_DETAIL_NOINLINE inline void compile_time_assertion_failed() {}

// 运行期失败路径。单独成函数有三个作用：
//   1) verify() 只剩「判条件 + 跳转」，热路径不再背 prologue 的寄存器保存；
//   2) 这段代码被排进冷区，不会把热代码挤出同一个 cache line；
//   3) 每个调用点省掉约 240 B 代码（原本 find_last_of + cerr << 六连发整块内联）。
AVER_DETAIL_COLD inline void verify_failed(const source_msg& msg) {
	const std::string_view full_path = msg.loc.file_name();
	const auto pos = full_path.find_last_of("\\/");
	const std::string_view file_name =
		(pos == std::string_view::npos) ? full_path : full_path.substr(pos + 1);
	std::cerr << "[ASSERTION FAILED] " << msg.text << "\n  at [" << file_name << ":"
		<< msg.loc.line() << ":" << msg.loc.column() << " "
		<< msg.loc.function_name() << "]\n";
	std::cerr.flush();
	std::terminate();
}

constexpr bool verify(bool condition, source_msg msg = "Assertion failed") {
	if (!condition) [[unlikely]] {
		if (std::is_constant_evaluated()) {
			compile_time_assertion_failed();
		}
		else {
			verify_failed(msg);
		}
	}
	return true;
}

#undef AVER_DETAIL_COLD
#undef AVER_DETAIL_NOINLINE

}  // namespace aver
