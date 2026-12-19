// ============================================================================
//  GCC <= 15 模块 source_location 链接修补
//
//  GCC bug c++/118904：模块接口里折叠 std::source_location::current() 时
//  生成的临时 __impl 对象没有正确跨 TU 发射，消费者会留下若干个
//  `.Lsrc_loc<N>` 未定义符号。公开 API 的 source_location 默认参数保持原样，
//  这里只提供这些符号的统一后备定义。
//
//  布局与 libstdc++ 的 std::source_location::__impl 一致：
//      const char* file_name; const char* function_name; unsigned line, column;
// ============================================================================
#include <cstdint>

namespace utils_detail {

struct src_loc_impl {
	const char* file_name;
	const char* function_name;
	std::uint32_t line;
	std::uint32_t column;
};

} // namespace utils_detail

namespace {

constexpr char kUnknownFile[] = "<module inline assertion>";
constexpr char kUnknownFunction[] = "unknown";

} // namespace

extern "C" const utils_detail::src_loc_impl __utils_src_loc_fallback{
	kUnknownFile, kUnknownFunction, 0, 0
};
