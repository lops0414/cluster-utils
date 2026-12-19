# ============================================================================
#  utils.cmake —— 供外部项目直接 include() 的模块整合包
#
#  用法（宿主 CMakeLists.txt，放在 add_executable / add_library 之前）：
#
#      include(path/to/utils/src/utils.cmake)
#      add_executable(app main.cpp)
#      target_link_libraries(app PRIVATE utils_modules)
#
#  main.cpp 里即可：
#      import utils.aver;
#      import utils.concurrency;
#      import utils.property;
#      import utils.console;
#      import utils.timer;
#      import utils.lazy;
#
#  16 字节 CAS 是硬依赖：
#    * 编译选项挂在 utils_modules 的 PUBLIC / INTERFACE 上，链接它的宿主目标
#      自动继承（“感染”宿主），不需要宿主再手写任何 flag；
#    * PUBLIC 定义 MPMC_REQUIRE_LOCK_FREE：宿主 TU 里也看得到该宏，并且 16B CAS
#      一旦退化成带锁实现（例如 GCC 漏了 -mcx16）就在编译期直接报错；
#    * MSVC x64 / ARM64 走 _InterlockedCompareExchange128 intrinsic（x64: cmpxchg16b；
#      ARM64: ldaxp/stlxp 序列）；
#    * GCC / Clang 在 x86-64 上由这里统一追加 -mcx16；
#    * AArch64 GCC 的 16 字节 __atomic 落到 libatomic（GCC 14+ 起为 ldaxp/stlxp / caspal
#      无锁实现），非 Apple 平台这里统一链接 atomic；Clang 直接内联，多链一份也无副作用。
# ============================================================================
if(TARGET utils_modules)
	return()
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
	message(FATAL_ERROR "utils_modules 需要 64 位目标：16 字节 CAS 强依赖 cmpxchg16b。")
endif()

# 让 `import std;` 可用：必须在宿主创建目标之前设置，目标属性由此变量初始化。
set(CMAKE_CXX_MODULE_STD ON)

set(_utils_modules_dir "${CMAKE_CURRENT_LIST_DIR}")
set(_utils_modules_sources
	"${_utils_modules_dir}/modules/aver.hpp"
	"${_utils_modules_dir}/modules/concurrency.hpp"
	"${_utils_modules_dir}/modules/property.hpp"
	"${_utils_modules_dir}/modules/console.hpp"
	"${_utils_modules_dir}/modules/timer.hpp"
	"${_utils_modules_dir}/modules/lazy.hpp"
)
set(_utils_src_loc_fallback "${_utils_modules_dir}/compat/gcc_src_loc_fallback.cpp")
# 接口单元沿用 .hpp 后缀：CMake 默认扩展名表把它当“头文件”而不调度编译，
# 必须显式声明为 CXX 源，再放进 CXX_MODULES 文件集。
set_source_files_properties(${_utils_modules_sources} PROPERTIES LANGUAGE CXX)
set_source_files_properties("${_utils_src_loc_fallback}" PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(utils_modules STATIC)
target_sources(utils_modules
	PUBLIC
		FILE_SET CXX_MODULES
			BASE_DIRS
				"${_utils_modules_dir}/modules"
			FILES
				${_utils_modules_sources}
	PRIVATE
		"${_utils_src_loc_fallback}"
)
target_compile_features(utils_modules PUBLIC cxx_std_23)

# 强制锁自由：定义 PUBLIC 传播给宿主，退化即编译失败。
target_compile_definitions(utils_modules PUBLIC MPMC_REQUIRE_LOCK_FREE)

if(MSVC)
	# 源码含中文注释，按 UTF-8 解析；PUBLIC 一并让宿主 TU 受益。
	target_compile_options(utils_modules PUBLIC /utf-8)
	# 模块里的 thread_local 析构注册引用 __tlregdtor，只在 msvcrt.lib / libcmt.lib 里。
	target_link_options(utils_modules INTERFACE /DEFAULTLIB:msvcrt)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
	if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
		# 16 字节 CAS：不内联就会落到 libatomic 的带锁实现。
		target_compile_options(utils_modules PUBLIC -mcx16)
	elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64|arm64e)$" AND NOT APPLE)
		# AArch64 GCC：16 字节 __atomic 调用 libatomic（GCC 14+ 为无锁实现）；
		# Clang 内联 ldaxp/stlxp，多链一份无副作用。
		target_link_libraries(utils_modules PUBLIC atomic)
	endif()

	# GCC <= 15 的 c++/118904：模块内联函数中的 source_location::current()
	# 会留下未定义的 .Lsrc_loc<N> 局部符号。把一段范围统一映射到后备对象；
	# 公开的 source_location 默认参数和模块内部断言写法均保持不变。
	if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND UNIX AND NOT APPLE)
		set(_utils_src_loc_defsyms "-Wl,-u,__utils_src_loc_fallback")
		foreach(_utils_src_loc_index RANGE 1 1024)
			list(APPEND _utils_src_loc_defsyms
				"-Wl,--defsym=.Lsrc_loc${_utils_src_loc_index}=__utils_src_loc_fallback")
		endforeach()
		target_link_options(utils_modules INTERFACE ${_utils_src_loc_defsyms})
		unset(_utils_src_loc_defsyms)
		unset(_utils_src_loc_index)
	endif()
endif()

unset(_utils_modules_dir)
unset(_utils_modules_sources)
unset(_utils_src_loc_fallback)
