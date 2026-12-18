// ============================================================================
//  bench/console_test.cpp —— utils.console 冒烟用例 + main 启动点
//
//  验证的是 import 方视角：导出模板 / 协程（console(...) + log_future::wait）
//  被真实实例化并链接；配置走 common::Property 视图（utils.property）；
//  队列走 utils.concurrency 的 common::mpmc_queue（不再有 console 内嵌版）。
// ============================================================================
import std;
import utils.console;

#include <cstdio>

namespace {

int g_failures = 0;

#define CHECK(expr) do { \
	if (!(expr)) { \
		std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
		++g_failures; \
	} \
} while (0)

// 只提供 operator<< 的类型：验证 AsStream 包装与模块净区的 std::formatter 特化
// 在 import 方也能匹配到。
struct only_stream {
	int v;
};
std::ostream& operator<<(std::ostream& os, const only_stream& s) {
	return os << "os:" << s.v;
}

std::string dynamic_prefix() { return "[cb] "; }

static void test_usage_units() {
	CHECK(utils::usage<utils::kb>(2) == 2048);
	CHECK(utils::usage<utils::mb>(1) == 1024ULL * 1024);
	CHECK(utils::usage<utils::gb>(1.5) == 1610612736ULL);
	CHECK(utils::usage<utils::b>(7) == 7);
}

static void test_property_config() {
	auto& log = utils::log();
	log.cout_color = "";
	log.cerr_color = "";

	log.prefix = "[pfx] ";
	CHECK(std::string(log.prefix) == "[pfx] ");

	log.source_location = true;
	CHECK(static_cast<bool>(log.source_location));
	log.source_location = false;
	CHECK(!static_cast<bool>(log.source_location));

	log.memory_budget = utils::usage<utils::mb>(64);
	CHECK(log.memory_budget == utils::usage<utils::mb>(64));
}

static void test_console_format_coroutine() {
	auto& log = utils::log();
	log.cout_color = "";
	log.prefix = "[pfx] ";
	log.prefix_callback = nullptr;
	log.source_location = false;

	std::ostringstream os;
	utils::console(os, "hello {}", 42).wait();
	CHECK(os.str() == "[pfx] hello 42");

	// 显式 ostream + 空消息重载
	std::ostringstream os2;
	utils::console(os2).wait();
	CHECK(os2.str() == "[pfx] ");

	// source_location 打开：[文件:行:列 函数] 前缀
	log.source_location = true;
	std::ostringstream os3;
	utils::console(os3, "loc {}", 7).wait();
	const std::string s3 = os3.str();
	CHECK(s3.find("console_test.cpp:") != std::string::npos);
	CHECK(s3.find("loc 7") != std::string::npos);
	log.source_location = false;

	// 动态前缀优先于静态前缀
	log.prefix_callback = &dynamic_prefix;
	std::ostringstream os4;
	utils::console(os4, "cb").wait();
	CHECK(os4.str() == "[cb] cb");
	log.prefix_callback = nullptr;

	// 非控制台流过滤 ANSI 转义码
	log.prefix = "\033[93mP\033[0m ";
	std::ostringstream os5;
	utils::console(os5, "\033[31mred\033[0m").wait();
	const std::string s5 = os5.str();
	CHECK(s5.find('\033') == std::string::npos);
	CHECK(s5 == "P red");
	log.prefix = "";
}

static void test_as_stream() {
	auto& log = utils::log();
	log.prefix = "";
	log.cout_color = "";
	log.source_location = false;

	std::ostringstream os;
	utils::console(os, "as={}", only_stream{ 9 }).wait();
	CHECK(os.str() == "as=os:9");
}

static void test_console_cout() {
	auto& log = utils::log();
	log.cout_color = "";
	log.prefix = "";
	log.source_location = false;
	utils::console("\n[console_test] cout overload via coroutine\n").wait();
}

}  // namespace

int main() {
	test_usage_units();
	test_property_config();
	test_console_format_coroutine();
	test_as_stream();
	test_console_cout();

	if (g_failures == 0) {
		std::print(std::cout, "[console_test] ALL PASSED\n");
		std::cout.flush();
		return 0;
	}
	std::fprintf(stderr, "%d CHECK(S) FAILED\n", g_failures);
	return 1;
}
