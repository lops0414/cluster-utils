// @brief utils.aver —— 编译期/运行期断言设施。
export module utils.aver;

import std;

namespace aver {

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
export struct source_msg {
	std::string_view text;
	std::source_location loc;

	template <class S>
		requires std::constructible_from<std::string_view, const S&>
	constexpr source_msg(const S& s, std::source_location l = std::source_location::current()) noexcept(
		std::is_nothrow_constructible_v<std::string_view, const S&>)
		: text(s), loc(l) {}

	// 禁止用临时 std::string 构造：source_msg 只借用视图，临时对象析构后即悬垂。
	source_msg(std::string&& s, std::source_location l = std::source_location::current()) = delete;
};

AVER_DETAIL_NOINLINE inline void compile_time_assertion_failed() {}

// @brief 运行期断言失败：打印位置并终止进程（冷路径）。
[[noreturn]] AVER_DETAIL_COLD inline void verify_failed(const source_msg& msg) {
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
export constexpr bool verify(bool condition, source_msg msg = "Assertion failed") noexcept {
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

namespace Test {
namespace aver_test {

// @brief verify(true) 在运行期接受条件并返回 true，可带自定义消息。
void test_verify_accepts_true() {
	aver::verify(aver::verify(true), "verify(true) 应返回 true");
	aver::verify(aver::verify(true, "custom message"), "verify 带消息也应返回 true");
}

// @brief source_msg 捕获文本与源码位置，支持 string_view 与显式位置。
void test_source_msg_text_and_location() {
	aver::source_msg msg{ "assert text" };
	aver::verify(msg.text == "assert text", "source_msg 保留断言文本");
	aver::verify(msg.loc.line() > 0, "source_msg 捕获有效行号");
	aver::verify(msg.loc.column() > 0, "source_msg 捕获有效列号");
	const char* file = msg.loc.file_name();
	aver::verify(file != nullptr && file[0] != '\0', "source_msg 捕获文件路径");

	aver::source_msg view_msg{ std::string_view{ "view text" } };
	aver::verify(view_msg.text == "view text", "source_msg 接受 string_view");

	const auto loc = std::source_location::current();
	aver::source_msg explicit_msg{ "explicit", loc };
	aver::verify(explicit_msg.loc.line() == loc.line(), "source_msg 保留显式行号");
	aver::verify(explicit_msg.loc.column() == loc.column(), "source_msg 保留显式列号");
}

// @brief source_msg 禁止临时 string 悬垂；verify_failed 属冷路径不可返回。
void test_source_msg_safety_and_cold_path() {
	static_assert(!std::is_constructible_v<aver::source_msg, std::string>,
		"source_msg 禁止用临时 std::string 构造");
	static_assert(std::is_same_v<decltype(aver::verify(true)), bool>,
		"verify 返回 bool");
	aver::verify(true, "source_msg 构造约束通过");
}

// @brief verify 支持常量求值，可用于 static_assert 场景。
void test_verify_constant_evaluation() {
	constexpr bool ok = aver::verify(true);
	static_assert(ok, "verify 在常量求值中必须返回 true");
	aver::verify(ok, "verify 的常量求值结果可用");
}

// @brief aver 模块自测入口。
export void run() {
	test_verify_accepts_true();
	test_source_msg_text_and_location();
	test_source_msg_safety_and_cold_path();
	test_verify_constant_evaluation();
}

} // namespace aver_test
} // namespace Test
