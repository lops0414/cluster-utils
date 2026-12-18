// @brief utils.aver —— 编译期/运行期断言设施。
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

// @brief 断言消息：文本与调用点源码位置。
struct source_msg {
	std::string_view text;
	std::source_location loc;

	template <class S>
		requires std::constructible_from<std::string_view, const S&>
	constexpr source_msg(const S& s, std::source_location l = std::source_location::current())
		: text(s), loc(l) {}
};

AVER_DETAIL_NOINLINE inline void compile_time_assertion_failed() {}

// @brief 运行期断言失败：打印位置并终止进程（冷路径）。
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

// @brief 断言校验：支持编译期与运行期，失败即终止。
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

}
