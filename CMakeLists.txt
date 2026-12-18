cmake_minimum_required(VERSION 4.5)

project(property_lab LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# 让 `import std;` 可用：CMake 负责把标准库模块（MSVC: std.ixx）先编出来。
set(CMAKE_CXX_MODULE_STD ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# 生成 MAP：ASan 报的地址要能落到函数名上，否则只能靠猜。
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /MAP")

if(MSVC)
	# 源码里有中文注释，必须按 UTF-8 解析，否则 /W4 下会刷 C4819。
	# /wd4324：PropertyChangeQueue 用 alignas(64) 隔离计数器，填充是故意的；
	# C4996：模块里用了 std::getenv（跨平台写法），MSVC 只是嫌它"不安全"。
	add_compile_options(/utf-8 /W4 /wd4324 /wd4996)
	add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

# ---------------------------------------------------------------------------
#  模块库：四个接口单元（utils.aver ← utils.concurrency ← utils.property ← utils.console）
# ---------------------------------------------------------------------------
add_library(utils_modules)
# 接口单元沿用 .hpp 后缀（与源码内约定一致）。CMake 的默认扩展名表把 .hpp 当“头文件”，
# 不会被调度编译；必须显式声明为 CXX 源，再放进 CXX_MODULES 文件集。
set(UTILS_MODULE_SOURCES
	modules/utils.aver.hpp
	modules/utils.concurrency.hpp
	modules/utils.property.hpp
	modules/utils.console.hpp
)
set_source_files_properties(${UTILS_MODULE_SOURCES} PROPERTIES LANGUAGE CXX)
target_sources(utils_modules
	PUBLIC
		FILE_SET CXX_MODULES
			FILES
				${UTILS_MODULE_SOURCES}
)
target_compile_features(utils_modules PUBLIC cxx_std_23)

if(MSVC)
	# 模块里的 thread_local 对象（Cold 池、块池的每线程缓存）需要注册线程退出时
	# 析构，那份注册代码引用 __tlregdtor，而它只在 msvcrt.lib / libcmt.lib 里。
	# 默认库列表没有把它拉进来时，消费者 TU 一实例化那些内联函数就报 unresolved。
	target_link_options(utils_modules INTERFACE /DEFAULTLIB:msvcrt)
endif()

# ---------------------------------------------------------------------------
#  压测程序
# ---------------------------------------------------------------------------
add_executable(bench_core bench/bench_core.cpp)
target_link_libraries(bench_core PRIVATE utils_modules)

add_executable(bench_race bench/bench_race.cpp)
target_link_libraries(bench_race PRIVATE utils_modules)

add_executable(race_snapshot bench/race_snapshot.cpp)
target_link_libraries(race_snapshot PRIVATE utils_modules)

add_executable(bench_cost bench/bench_cost.cpp)
target_link_libraries(bench_cost PRIVATE utils_modules)

add_executable(check bench/check.cpp)
target_link_libraries(check PRIVATE utils_modules)

# 原语探针：只量分配/原子/回调的单价，用来决定"剩下的代价"还值不值得改。
add_executable(bench_probe bench/bench_probe.cpp)
target_link_libraries(bench_probe PRIVATE utils_modules)

# utils.concurrency 的用例集（队列 10 + 内存池 7 + 线程池 10）+ main 启动点。
add_executable(mpmc_test bench/mpmc_test.cpp)
target_link_libraries(mpmc_test PRIVATE utils_modules)

# utils.console 冒烟用例 + main 启动点（验证导出模板 / 协程被 import 方实例化）。
add_executable(console_test bench/console_test.cpp)
target_link_libraries(console_test PRIVATE utils_modules)
