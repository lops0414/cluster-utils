cmake_minimum_required(VERSION 4.5)

project(property_lab LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# 生成 MAP：ASan 报的地址要能落到函数名上，否则只能靠猜（MSVC 专用选项）。
if(MSVC)
	set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /MAP")
endif()

if(MSVC)
	# 源码里有中文注释，必须按 UTF-8 解析，否则 /W4 下会刷 C4819。
	# /wd4324：PropertyChangeQueue 用 alignas(64) 隔离计数器，填充是故意的；
	# C4996：模块里用了 std::getenv（跨平台写法），MSVC 只是嫌它"不安全"。
	add_compile_options(/utf-8 /W4 /wd4324 /wd4996)
	add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

# ---------------------------------------------------------------------------
#  模块库：七个接口单元（utils.aver ← utils.primitives ← utils.property ← utils.concurrency；
#  utils.console 依赖 property/concurrency/aver，utils.timer 依赖 console，utils.lazy 依赖 concurrency/aver）
#  统一由 src/utils.cmake 引入：外部项目可直接 include() 同一份配置，
#  它会设置 CMAKE_CXX_MODULE_STD、把 .hpp 显式声明为 CXX 源，并把
#  -mcx16 / MPMC_REQUIRE_LOCK_FREE / msvcrt 这些强依赖选项传给宿主。
# ---------------------------------------------------------------------------
include("${CMAKE_CURRENT_LIST_DIR}/src/utils.cmake")

# ---------------------------------------------------------------------------
#  压测程序（仅性能基准，正确性用例统一在 test/ 与各模块内置测试集里）
# ---------------------------------------------------------------------------
add_executable(bench_core bench/bench_core.cpp)
target_link_libraries(bench_core PRIVATE utils_modules)

add_executable(bench_race bench/bench_race.cpp)
target_link_libraries(bench_race PRIVATE utils_modules)

add_executable(bench_cost bench/bench_cost.cpp)
target_link_libraries(bench_cost PRIVATE utils_modules)

# 原语探针：只量分配/原子/回调的单价，用来决定"剩下的代价"还值不值得改。
add_executable(bench_probe bench/bench_probe.cpp)
target_link_libraries(bench_probe PRIVATE utils_modules)

# ---------------------------------------------------------------------------
#  测试（唯一入口：七个模块内置测试集 Test::<module>::run()）
# ---------------------------------------------------------------------------
# 组件性能基准：property / concurrency / console / timer（不含 aver）。
add_executable(bench_components bench/bench_components.cpp)
target_link_libraries(bench_components PRIVATE utils_modules)

if(MSVC)
	# 基准程序是 utils.property 的实现单元；bench_util.hpp 在全局模块片段里包含 windows.h。
	foreach(bench_target bench_core bench_race bench_cost bench_probe bench_components)
		target_compile_options(${bench_target} PRIVATE /wd5244)
	endforeach()
endif()

add_executable(modules_test test/modules_test.cpp)
target_link_libraries(modules_test PRIVATE utils_modules)
