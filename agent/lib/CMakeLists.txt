cmake_minimum_required(VERSION 3.10)
# find_package 使用 <PackageName>_ROOT 变量
cmake_policy(SET CMP0074 NEW)
# MSVC 运行时库标志由抽象层选择
cmake_policy(SET CMP0091 NEW)
# find_package 使用大写的 _ROOT 变量
cmake_policy(SET CMP0144 NEW)
cmake_policy(SET CMP0167 OLD)

project(agentxx VERSION ${AGENTXX_VERSION} LANGUAGES C CXX)
include(GNUInstallDirs) # CMAKE_INSTALL_*DIR

# 平台/编译器/架构宏 (XX_IS_*_D): 与主工程、其他自研库 include 同一份脚本
# - 嵌套构建时顶层已把 XX_IS_* 传进来 (见 agent/CMakeLists.txt 的公共参数),
#   脚本只补未定义的变量, 因此取值与顶层一致
# - 独立构建本目录时由脚本按 CMAKE_SYSTEM_* / 编译器 ID 本地推导
# - 脚本同时给出 XX_PLATFORM_COMPILE_DEFINITIONS (下面的 target_compile_definitions 用)
if (NOT DEFINED CXX_UTILXX_BASE_PLATFORM_MACROS)
  set(CXX_UTILXX_BASE_PLATFORM_MACROS
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/cxx_utilxx_base/cmake/xx_platform_macros.cmake")
endif ()
if (NOT CXX_UTILXX_BASE_PLATFORM_MACROS OR NOT EXISTS "${CXX_UTILXX_BASE_PLATFORM_MACROS}")
  message(FATAL_ERROR
    "[agentxx lib] 找不到平台/编译器宏脚本: ${CXX_UTILXX_BASE_PLATFORM_MACROS}"
    " —— 传 -DCXX_UTILXX_BASE_PLATFORM_MACROS=<path> 指定")
endif ()
include("${CXX_UTILXX_BASE_PLATFORM_MACROS}")
# 受检模块运行时检查: 顶层 (superbuild) 没有传入时按构建类型给默认 (Debug 开, Release 关)
if (NOT DEFINED AGENTXX_VERIFY_RUNTIME_CHECKS)
  if (XX_IS_RELEASE_D)
    set(AGENTXX_VERIFY_RUNTIME_CHECKS OFF)
  else ()
    set(AGENTXX_VERIFY_RUNTIME_CHECKS ON)
  endif ()
endif ()
# 全局版本宏注入
add_compile_definitions(
  AGENTXX_VERSION_STRING="${AGENTXX_VERSION}"
  AGENTXX_GIT_COMMIT="${AGENTXX_GIT_COMMIT}"
  AGENTXX_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
  AGENTXX_VERSION_MINOR=${PROJECT_VERSION_MINOR}
  AGENTXX_VERSION_PATCH=${PROJECT_VERSION_PATCH}
)

# 嵌套构建时由顶层传入；独立构建时自动查找
find_program(CCACHE_PROGRAM ccache)

# 建议使用 c++ 26 
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED OFF)
# 关闭 C++20 模块扫描 (本项目不用 import std / 模块单元): VS 生成器会给每个
# 工程跑 ComputeStdModulesCompileInputs / GetLibraryModuleSources, 每次构建都
# 白花时间 (实测与源文件是否修改无关)。独立构建本目录时也生效
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(XX_IS_MSVC_D)
  list(PREPEND CMAKE_FIND_LIBRARY_SUFFIXES .lib .a)
else()
  list(PREPEND CMAKE_FIND_LIBRARY_SUFFIXES .a)
endif()

file(GLOB_RECURSE agentxx_SOURCES
  CONFIGURE_DEPENDS
 "src/*.cpp" "src/*.cc" "src/*.cxx"
)

# 插件框架定向探针 (AGENTXX_ENABLE_SANITIZER, 见顶层选项说明): 对插件框架源文件
# 追加 UBSan 插桩参数 (命中即 abort)。
# - 仅非 Release 生效: UBSan 运行库由顶层"非 Release"链接参数 (-fsanitize=*) 注入,
#   Release 链接参数里没有它, 若仍插桩会因缺少 __ubsan_handle_* 而链接失败
# - GCC/Clang 下非 Release 全局已带 UBSan, 此处为定向复核保留同一开关;
#   MSVC 无 UBSan 实现, 跳过
if (AGENTXX_ENABLE_SANITIZER AND NOT XX_IS_MSVC_D AND NOT XX_IS_RELEASE_D)
  file(GLOB _agentxx_plugin_probe_sources CONFIGURE_DEPENDS
    "src/plugin/*.cpp" "src/plugin/client/*.cpp")
  set_source_files_properties(${_agentxx_plugin_probe_sources} PROPERTIES
    COMPILE_OPTIONS "-fsanitize=undefined;-fno-sanitize-recover=undefined"
  )
  unset(_agentxx_plugin_probe_sources)
endif()

# ===== 依赖查找 (顺序: 先依赖库的依赖, 再依赖库本体) =====
# 1) 工具库的条件依赖 (io_uring / HyperScan)
# - 工具库 (cxx_utilxx_base / cxx_utilxx) 的导出接口只**声明依赖库名称**
#   (PkgConfig::uring / PkgConfig::hyperscan + 裸库名 hs_runtime), 不含库文件路径;
#   静态库不携带依赖二进制, 谁链接谁解析, 故先在本机查找出这些目标, 再
#   find_package 工具库 (导出目标会校验其 INTERFACE 引用的目标是否存在)
# - 开关与工具库构建时同源 (由 superbuild 下发): io_uring ← 顶层
#   AGENTXX_LINUX_IO_URING_SUPPORTED; HyperScan ← 顶层 AGENTXX_ENABLE_HYPERSCAN
# - 缺查找时 configure 报 "PkgConfig::uring ... target not found", 或运行期 dlopen
#   报 `undefined symbol: io_uring_queue_init`
find_package(PkgConfig REQUIRED)
if (AGENTXX_LINUX_IO_URING_SUPPORTED)
  # io_uring: cxx_utilxx_base 的 asio 文件异步 I/O 探测引用其符号
  # (静态优先: 上方已把 .a 排在 CMAKE_FIND_LIBRARY_SUFFIXES 之前)
  pkg_check_modules(uring REQUIRED IMPORTED_TARGET liburing)
endif ()
if (AGENTXX_ENABLE_HYPERSCAN)
  # HyperScan: cxx_utilxx 的正则实现引用其符号 (hs_runtime 按裸库名随其接口解析)
  pkg_check_modules(hyperscan REQUIRED IMPORTED_TARGET libhs)
endif ()

# 2) 工具库本体: cxx_utilxx_base / cxx_utilxx / cxx_pluginxx
# - 拆分说明: 原 `agentxx_util` 静态库已拆为三个独立 CMake 工程
#   (`agent/third_party/cxx_utilxx_base` 基础件 + `agent/third_party/cxx_utilxx`
#   重依赖工具 + `agent/third_party/cxx_pluginxx` 插件框架核心), 由 superbuild
#   先构建安装, 本处经 find_package 引用其**静态变体** (libagentxx 与各插件各
#   链接一份, 符号互不冲突; 见 AGENTS.md 插件设计约束)
# - 依赖 (fmt/simdjson/Boost/SQLite3/OpenSSL/html2md/iconv/uchardet) 由各包 config
#   的 find_dependency 链解析; 条件依赖目标已由上方按开关查好, 不需要本处重复声明
# - 包含路径/平台宏 (XX_IS_*_D) 随 INTERFACE 传播, 调用方无需自行配置
find_package(cxx_utilxx_base REQUIRED)
find_package(cxx_utilxx REQUIRED)
find_package(cxx_pluginxx REQUIRED)
# 插件界面描述层 (TUI/GUI 共用的组件模型 + 解析 + 降级适配 + 纯文本降级)
find_package(cxx_pluginxx_ui REQUIRED)

# ===== 内置插件合并编译 =====
# - add_subdirectory(../plugins) 以内置模式收集启用的插件源文件/依赖库/
#   入口符号 (见 plugins/CMakeLists.txt 内置分支; 不创建任何插件动态库目标)
# - 生成的清单 builtin_plugins.cpp (改名后的入口符号静态表) 一并编译进
#   libagentxx, PluginManager 经 agentxx::plugin::get_builtin_plugins() 查询加载
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../plugins" agentxx_plugins_builtin)
list(APPEND agentxx_SOURCES ${AGENTXX_BUILTIN_PLUGIN_MANIFEST_SOURCE})

# ===== 目标创建 =====
# - 全部编译器都走 OBJECT 库: 源文件只编译一次, 共享库/静态库复用同一批 .obj
#   (编译时间近乎减半)。注意: 不能用 target_link_libraries(shared PRIVATE obj)
#   关联 OBJECT 库, 否则 PackageProject 生成的 install(EXPORT) 会因 obj 不在导出集中
#   而报错; 改为把 usage requirements (宏/头文件路径) 统一设置到 obj 与共享/静态库上。
#   对共享/静态库用 PUBLIC 即可: 它们无源文件可编，编译部分静默忽略，
#   INTERFACE 部分照常传播给 client/test；obj 的 INTERFACE 部分无人处理，均无害。
# - MSVC 曾经为静态/动态各编译一遍 (担心 dllexport 语义差异), 但导出标记是
#   ffi_api.h 里无条件的 `__declspec(dllexport)` (与目标无关), 而 `AGENTXX_EXPORTS`
#   宏在代码里已无引用 —— 两种产物的编译参数完全一致, 所以也共用同一批 .obj
#   (导出面未变: dumpbin /exports 仍有全部 agentxx_ffi_* 符号)

# PCH 头列表由 agentxx_pch_headers() 提供 (agent/cmake/agentxx_split_sources.cmake):
# 只预编译稳定第三方头 (std/fmt/asio/boost.exception), 项目自身头不参与,
# 避免项目头文件改动时触发全部重编

# 三件套: 一个或多个 OBJECT 目标 (源文件只编一次) + agentxx_shared (libagentxx)
# + agentxx_static (libagentxx_static; client/test/benchmark 只用它)
#
# 为什么 MSVC 要拆成多个 OBJECT 目标: VS 生成器只在"工程之间"并行编译 (见
# cmake/agentxx_split_sources.cmake 开头说明)。GCC/Clang 不拆分。
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/agentxx_split_sources.cmake")

# 每块最多 8 个源文件 (每块一个 MSBuild 工程; 块越小并行度越高, 但每块都要单独
# 生成一份 PCH, 故不宜太小)
set(_AGENTXX_OBJ_CHUNK 8)
agentxx_split_object_sources(
  agentxx ${_AGENTXX_OBJ_CHUNK} _AGENTXX_OBJ_TARGETS _AGENTXX_OBJ_FILES ${agentxx_SOURCES})

# 把各 OBJECT 目标的 .obj 合进两个产物 (共享/静态库无源文件可编)
add_library(agentxx_shared SHARED ${_AGENTXX_OBJ_FILES})
add_library(agentxx_static STATIC ${_AGENTXX_OBJ_FILES})
set(_AGENTXX_USAGE_TARGETS ${_AGENTXX_OBJ_TARGETS} agentxx_shared agentxx_static)

if (AGENTXX_ENABLE_PCH)
  agentxx_pch_headers(_AGENTXX_PCH_HEADERS)
  agentxx_apply_pch("${_AGENTXX_PCH_HEADERS}" ${_AGENTXX_OBJ_TARGETS})
endif()

# 动态库控制导出符号 (仅为向后兼容保留; 代码里已无 AGENTXX_EXPORTS 引用)
target_compile_definitions(agentxx_shared PUBLIC AGENTXX_EXPORTS)

if (XX_IS_MSVC_D)
  # 注意: 禁止在此添加 /FS /MP 等参数 ——
  # VS18/MSVC 14.51 的 FileTracker 在命令行出现重复 /FS 时会失效 (子编译进程
  # 不写 per-file 跟踪记录)，导致每次构建都判定全部源文件过期而全部重编;
  # 且参数经 superbuild 多层传递极易重复叠加，故统一不使用这两个选项
  # 注: obj 目标才是真正编译源文件的地方，POSIX 名兼容宏必须落在它们上面
  # (共享/静态库已无源文件可编, 保留 PUBLIC 只为向 client/test 等消费方继续传搪)
  foreach(_agentxx_obj_target ${_AGENTXX_OBJ_TARGETS})
    target_compile_definitions(${_agentxx_obj_target} PUBLIC
      strdup=_strdup
      strcasecmp=_stricmp
      strncasecmp=_strnicmp
    )
  endforeach()
  target_compile_definitions(agentxx_shared PUBLIC
    strdup=_strdup
    strcasecmp=_stricmp
    strncasecmp=_strnicmp
  )
  target_compile_definitions(agentxx_static PUBLIC
    strdup=_strdup
    strcasecmp=_stricmp
    strncasecmp=_strnicmp
  )
endif()
foreach(_agentxx_target ${_AGENTXX_USAGE_TARGETS})
  # XX_IS_*_D 由 cxx_utilxx_base 的 cmake/xx_platform_macros.cmake 打包给出
  # (平台/工具链/架构/调试), 这里不再手抄列表; 新增宏只需改那一处
  target_compile_definitions(${_agentxx_target} PUBLIC
    __STDC_CONSTANT_MACROS
    ${XX_PLATFORM_COMPILE_DEFINITIONS}

    NEOGRAPH_STATIC_BUILD
    NEOGRAPH_USE_BOOST_ASIO
    CPPHTTPLIB_OPENSSL_SUPPORT
  )
  if (AGENTXX_ENABLE_HYPERSCAN)
    target_compile_definitions(${_agentxx_target} PUBLIC AGENTXX_ENABLE_HYPERSCAN=1)
  endif()
  if (AGENTXX_ENABLE_BOOST_PROCESS)
    target_compile_definitions(${_agentxx_target} PUBLIC AGENTXX_ENABLE_BOOST_PROCESS=1)
  endif()
  # 受检模块运行时检查的编译开关 (0/1): 随本库的 PUBLIC 接口一起导出给消费方
  # (测试与客户端与库本身用同一个取值, 免得不一致)
  if (AGENTXX_VERIFY_RUNTIME_CHECKS)
    target_compile_definitions(${_agentxx_target} PUBLIC AGENTXX_VERIFY_RUNTIME=1)
  else ()
    target_compile_definitions(${_agentxx_target} PUBLIC AGENTXX_VERIFY_RUNTIME=0)
  endif ()
endforeach()
unset(_agentxx_target)

# 添加依赖库后应当同步更新 [packageProject:DEPENDENCIES]
# (cxx_utilxx_base/cxx_utilxx/cxx_pluginxx/cxx_pluginxx_ui 为 libagentxx 的 PUBLIC 依赖:
#  处理方 find_package agentxx_shared/agentxx_static 时经 find_dependency 传递解析)
# - 开启 AGENTXX_ENABLE_BOOST_PROCESS 时导出接口里会出现 Boost::process
#   (mcp_client 与本项目侧的 git worktree 用), 因此须在这里声明该组件;
#   工具库已不再提供 boost.process 依赖, 不能依赖它们的 config 顺带解析
if (AGENTXX_ENABLE_BOOST_PROCESS)
  set(_agentxx_boost_dependency "Boost CONFIG COMPONENTS process")
else ()
  set(_agentxx_boost_dependency "Boost CONFIG")
endif ()
set (agentxx_DEPENDENCIES "iconv CONFIG;uchardet;fmt;simdjson;ZLIB CONFIG;OpenSSL;${_agentxx_boost_dependency};yaml-cpp;CURL CONFIG;SQLite3 CONFIG;html2md;Glob;cxx_utilxx_base;cxx_utilxx;cxx_pluginxx;cxx_pluginxx_ui")
unset(_agentxx_boost_dependency)
# ===== 3) 第三方库 (本项目自编译/自带, 均安装于 AGENTXX_INSTALL_DIR 或 BOOST_ROOT,
# 经 CMAKE_PREFIX_PATH 命中) =====
# - iconv/ZLIB/SQLite3/CURL/Boost 必须显式 CONFIG 模式: 避免 CMake 内置
#   Findiconv/FindZLIB/FindSQLite3/FindCURL/FindBoost 模块 fallback 到系统库
#   (libiconv-native/zlib-ng/sqlite3-cmake/curl/boost 均安装了 config 文件)
# - OpenSSL 保持模块模式 (FindOpenSSL): 本项目 OpenSSL 为预构建目录, 无
#   OpenSSLConfig.cmake, 模块模式经 OPENSSL_ROOT_DIR 精确指向项目预构建目录
find_package(iconv CONFIG REQUIRED)
find_package(uchardet REQUIRED)
find_package(fmt REQUIRED)
find_package(simdjson REQUIRED)
find_package(ZLIB CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Boost CONFIG REQUIRED)
find_package(yaml-cpp REQUIRED)
find_package(CURL CONFIG REQUIRED)
find_package(SQLite3 CONFIG REQUIRED)
find_package(html2md REQUIRED)
find_package(Glob REQUIRED)

foreach(_agentxx_target ${_AGENTXX_USAGE_TARGETS})
  target_include_directories(${_agentxx_target} PUBLIC 
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    # 标记为 SYSTEM 防止 include 影响 warning 转 error 判断
    "${AGENTXX_INSTALL_DIR}/include/"
    # neograph 自身头 (cancel/graph 等) 经 install/include 提供, 其内部
    # json.h 依赖的 yyjson.h 经 neograph 源码 deps 目录补齐 (仅构建期,
    # 不再向插件/下游传播; Json 自主化后业务代码不再直引 yyjson)
    "$<BUILD_INTERFACE:${neograph_SOURCE_DIR}/deps/yyjson/>"
  )
  target_include_directories(${_agentxx_target} SYSTEM PUBLIC 
    "${Boost_INCLUDE_DIRS}"
    "${Boost_INCLUDE_DIRS}/boost/"
  )
  target_link_directories(${_agentxx_target} PUBLIC 
    "${BOOST_LIBRARY_DIRS}"
  )
endforeach()
unset(_agentxx_target)

# 工具库的链接依赖: 全部随各包 config 的 find_dependency 链解析 (fmt/simdjson/
# uchardet/iconv/SQLite3/OpenSSL/html2md + Boost 头), include 路径与平台宏经
# INTERFACE 传播, 本处只需链接静态变体:
# - 静态库 (archive) 按目标文件提取: 只用到的模块对应 .cpp.o 会被并入
#   libagentxx, 未使用的模块不产生任何依赖 (DT_NEEDED 实测仅系统库)
# - regex.cpp 的 hyperscan 与 asio 文件 I/O 的 io_uring 依赖由
#   cxx_utilxx(_base) 的 INTERFACE **以目标名声明** (PkgConfig::hyperscan /
#   PkgConfig::uring + 裸库名 hs_runtime), 对应目标已由上方依赖查找段按开关查好

# 统一输出名称 libagentxx
# - 不指定时，部分系统，如win可能编译输出缺少前缀 lib
if (XX_IS_DEBUG_D)
  # 生成 libagentxxd.so
  set_target_properties(agentxx_shared PROPERTIES
    OUTPUT_NAME "agentxxd"
    PUBLIC_HEADER "include/agentxx/agentxx.h"
    PREFIX "lib"
    CXX_STANDARD 26
    LINK_LIBRARIES_STRATEGY "REORDER_MINIMALLY"
  )
  # 生成 libagentxx_staticd.a
  set_target_properties(agentxx_static PROPERTIES
    OUTPUT_NAME "agentxx_staticd"
    PUBLIC_HEADER "include/agentxx/agentxx.h"
    PREFIX "lib"
    CXX_STANDARD 26
    LINK_LIBRARIES_STRATEGY "REORDER_MINIMALLY"
  )
else()
  # 生成 libagentxx.so
  set_target_properties(agentxx_shared PROPERTIES
    OUTPUT_NAME "agentxx"
    PUBLIC_HEADER "include/agentxx/agentxx.h"
    PREFIX "lib"
    CXX_STANDARD 26
    LINK_LIBRARIES_STRATEGY "REORDER_MINIMALLY"
  )
  # 生成 libagentxx_static.a
  set_target_properties(agentxx_static PROPERTIES
    OUTPUT_NAME "agentxx_static"
    PUBLIC_HEADER "include/agentxx/agentxx.h"
    PREFIX "lib"
    CXX_STANDARD 26
    LINK_LIBRARIES_STRATEGY "REORDER_MINIMALLY"
  )
endif()

# ===== FFI 导出面控制 (仅作用于 agentxx_shared) =====
# - 目标: 共享库仅导出 ffi_api.h 的 C API 符号 (见 ffi_symbols.map), 供其他
#   语言 FFI 干净调用; 内部 C++ 符号与静态链接第三方库符号全部隐藏
#   (与 plugins/CMakeLists.txt 的导出控制同构, 降低库体积与符号冲突风险)
# - ELF (Linux/Android): version script 白名单 (global: agentxx_*; local: *)
# - macOS: -exported_symbols_list (符号带 _ 前缀)
# - Windows/MSVC: 默认不自动导出, 仅 AGENTXX_FFI_EXPORT/FFI_PLUGIN_EXPORT
#   (__declspec(dllexport)) 标记的符号导出, 无需额外处理
# - agentxx_static 不受影响 (cli/test/benchmark 及 C++ 嵌入方继续用静态库)
if (XX_IS_MACOS_D OR XX_IS_IOS_D)
    # Mach-O: -exported_symbols_list (符号名带前导下划线), 从 ELF 白名单
    # (ffi_symbols.map) 自动提取 agentxx_ffi_* 符号生成 .exp 文件, 避免双份维护
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/ffi_symbols.map" _agentxx_ffi_map_lines)
    set(_agentxx_ffi_syms "")
    foreach (_line IN LISTS _agentxx_ffi_map_lines)
      string(STRIP "${_line}" _agentxx_ffi_line)
      if (_agentxx_ffi_line STREQUAL "" OR _agentxx_ffi_line MATCHES "^#")
        continue()
      endif ()
      string(REGEX MATCHALL "agentxx_ffi_[A-Za-z0-9_]+" _agentxx_ffi_matches "${_agentxx_ffi_line}")
      list(APPEND _agentxx_ffi_syms ${_agentxx_ffi_matches})
    endforeach ()
    list(REMOVE_DUPLICATES _agentxx_ffi_syms)
    set(_agentxx_ffi_exp "")
    foreach (_sym IN LISTS _agentxx_ffi_syms)
      string(APPEND _agentxx_ffi_exp "_${_sym}\n")
    endforeach ()
    set(_agentxx_ffi_exp_file "${CMAKE_CURRENT_BINARY_DIR}/ffi_symbols.exp")
    file(WRITE "${_agentxx_ffi_exp_file}" "${_agentxx_ffi_exp}")
    target_link_options(agentxx_shared PRIVATE "-Wl,-exported_symbols_list,${_agentxx_ffi_exp_file}")
    unset(_agentxx_ffi_exp_file)
    unset(_agentxx_ffi_exp)
    unset(_agentxx_ffi_syms)
    unset(_agentxx_ffi_map_lines)
elseif (NOT XX_IS_WIN_D)
    target_link_options(agentxx_shared PRIVATE
      "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/ffi_symbols.map")
endif()
target_link_directories(agentxx_shared PUBLIC "${AGENTXX_INSTALL_DIR}/lib/")
target_link_directories(agentxx_static PUBLIC "${AGENTXX_INSTALL_DIR}/lib/")

# OBJECT 库自身也要链接这些依赖 (PRIVATE):
# 依赖的 usage requirements (include 目录等) 需要作用于 obj 目标的编译，
# 否则编译期找不到 Glob/uchardet/OpenSSL/neograph 等头文件。
# 注意: 不能让共享/静态库链接这些 OBJECT 库 (见上方说明)，此处仅 obj -> 依赖。
set(_AGENTXX_OBJ_LINK_TARGETS "${_AGENTXX_OBJ_TARGETS}")

# 正则 (hyperscan / std::regex) 实现已随工具库拆分迁往 cxx_utilxx:
# 其 INTERFACE 以目标名 (PkgConfig::hyperscan + 裸库名 hs_runtime) 携带该依赖与
# UTILXX_ENABLE_HYPERSCAN 宏, 对应目标由该包 config 解析;
# libagentxx 自身不再直接引用 hs_* 符号, 故此处无需 pkg_check_modules
set(_AGENTXX_LINK_LIBS
  # === neograph vvv 链接顺序是必要的
  neograph_sqlite
  neograph_acp
  neograph_mcp
  neograph_async
  neograph_llm
  neograph_core
  # === neograph ^^^
  html2md
  Glob
  ZLIB::ZLIB
  SQLite::SQLite3
  CURL::libcurl
  yaml-cpp::yaml-cpp
  OpenSSL::SSL
  OpenSSL::Crypto
  simdjson::simdjson
  yyjson
  fmt::fmt
  Iconv::iconv
  Iconv::charset
  uchardet::libuchardet
)
# libagentxx 各目标链接基础库静态变体 (先于 _AGENTXX_LINK_LIBS 声明, 保证链接行
# 顺序: 目标文件 → cxx_utilxx*.a → 其依赖库)
# - agentxx_obj PRIVATE: 仅编译期 usage requirements (头路径/宏)
# - agentxx_shared/static PUBLIC: 目标文件并入共享库; 静态库处理者连带链接
# - cxx_pluginxx_static 加入后 (插件框架核心), 主程序侧插件实现经其获得通用运行时
# - cxx_pluginxx_ui_static (界面描述层) 提供解析/降级适配/纯文本降级
# - cxx_pluginxx_ui_host (内容主程序衔接层) 把注册表与内容运行时接起来
foreach(_agentxx_target ${_AGENTXX_OBJ_LINK_TARGETS})
  target_link_libraries(${_agentxx_target} PRIVATE cxx_utilxx_base_static cxx_utilxx_static cxx_pluginxx_static cxx_pluginxx_ui_static cxx_pluginxx_ui_host)
endforeach()
target_link_libraries(agentxx_shared PUBLIC cxx_utilxx_base_static cxx_utilxx_static cxx_pluginxx_static cxx_pluginxx_ui_static cxx_pluginxx_ui_host)
target_link_libraries(agentxx_static PUBLIC cxx_utilxx_base_static cxx_utilxx_static cxx_pluginxx_static cxx_pluginxx_ui_static cxx_pluginxx_ui_host)
foreach(_agentxx_target ${_AGENTXX_OBJ_LINK_TARGETS})
  target_link_libraries(${_agentxx_target} PRIVATE ${_AGENTXX_LINK_LIBS})
endforeach()
target_link_libraries(agentxx_shared PUBLIC ${_AGENTXX_LINK_LIBS})
target_link_libraries(agentxx_static PUBLIC ${_AGENTXX_LINK_LIBS})
unset(_AGENTXX_LINK_LIBS)
if (AGENTXX_ENABLE_BOOST_PROCESS)
  find_package(Boost CONFIG REQUIRED COMPONENTS process)
  foreach(_agentxx_target ${_AGENTXX_OBJ_LINK_TARGETS})
    target_link_libraries(${_agentxx_target} PRIVATE Boost::process)
  endforeach()
  target_link_libraries(agentxx_shared PUBLIC Boost::process)
  target_link_libraries(agentxx_static PUBLIC Boost::process)
endif()

# 内置插件合并编译: 依赖库 (quickjs/codegraph 系/平台库) 与 include 路径
# - 收集自 plugins/CMakeLists.txt 内置分支 (各插件子目录追加 PARENT_SCOPE)
# - 链接策略与 _AGENTXX_LINK_LIBS 一致 (obj PRIVATE 供编译; 共享/静态库
#   PUBLIC 保证静态库处理者连带链接)
# 内置插件 OBJECT 库目标文件合并进共享/静态库 (各插件 OBJECT 库自带
# per-plugin 编译定义/包含路径, 与 lib 自身源码互不影响)
foreach(_plugin_target ${AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS})
  target_sources(agentxx_shared PRIVATE $<TARGET_OBJECTS:${_plugin_target}>)
  target_sources(agentxx_static PRIVATE $<TARGET_OBJECTS:${_plugin_target}>)
endforeach()
# 内置插件依赖库 (quickjs/codegraph 系/平台库; 收集自 plugins 内置分支,
# 与 _AGENTXX_LINK_LIBS 相同链接策略: obj PRIVATE 供编译; 共享/静态库
# PUBLIC 保证静态库处理者连带链接)
foreach(_agentxx_target ${_AGENTXX_OBJ_LINK_TARGETS})
  target_link_libraries(${_agentxx_target} PRIVATE ${AGENTXX_BUILTIN_PLUGIN_LINK_LIBS})
endforeach()
target_link_libraries(agentxx_shared PUBLIC ${AGENTXX_BUILTIN_PLUGIN_LINK_LIBS})
target_link_libraries(agentxx_static PUBLIC ${AGENTXX_BUILTIN_PLUGIN_LINK_LIBS})
# 插件资源 (plugin.yaml 等) 先于 lib 目标产出 (运行期目录配置依赖)
if (TARGET agentxx_builtin_plugin_resources)
  add_dependencies(agentxx_shared agentxx_builtin_plugin_resources)
  add_dependencies(agentxx_static agentxx_builtin_plugin_resources)
  foreach(_agentxx_obj_target ${_AGENTXX_OBJ_TARGETS})
    add_dependencies(${_agentxx_obj_target} agentxx_builtin_plugin_resources)
  endforeach()
endif()
unset(_AGENTXX_OBJ_LINK_TARGETS)

if (XX_IS_WIN_D)
  # 仅链接 agentxx 自身需要的 Windows 系统库:
  # - ws2_32: asio 网络栈 (http_client/ws_client/http_server/ws_server) 必需
  # - mswsock: AcceptEx/GetAcceptExSockaddrs (asio win_iocp accept) 必需，MinGW 需显式链接
  # - advapi32: 链接处理器注册 (HKCU\Software\Classes) 用 RegCreateKeyExW 一类接口
  # - 插件专用库 (d3d11/dxgi/windowscodecs/mmdevapi/ole32/oleacc/user32/winhttp)
  #   由各插件 CMakeLists 声明: 独立模式经插件目标 PRIVATE 链接, 内置合并
  #   模式经 AGENTXX_BUILTIN_PLUGIN_LINK_LIBS 收集 (见各插件内置分支)
  target_link_libraries(agentxx_shared PUBLIC ws2_32 mswsock advapi32)
  target_link_libraries(agentxx_static PUBLIC ws2_32 mswsock advapi32)
endif()

if (AGENTXX_LINUX_IO_URING_SUPPORTED)
  # - libagentxx 自身 (asio 文件异步 I/O) 也引用 io_uring 符号, 用 PRIVATE 链接;
  #   静态变体的处理方 (插件/可执行程序) 由 cxx_utilxx_base 包 config 解析出的
  #   同名目标 (PkgConfig::uring) 经其 INTERFACE 连带链接
  target_link_libraries(agentxx_shared PRIVATE PkgConfig::uring)
endif()

# ===== 运行期动态库搜索路径: 优先从动态库自身所在目录搜索 =====
# release 分发会把 libstdc++.so.6 / libgcc_s.so.1 等运行库复制到 exec (与
# libagentxx.so 同目录), 不带该搜索项时加载器不会看自身目录, 目标机器上的旧版
# 系统 libstdc++ 会被优先加载 (详见 cmake/agentxx_runtime_search_path.cmake)
# - agentxx_shared: 安装到 exec, 供其他程序 (含 FFI/dlopen) 使用时优先复用
#   同目录携带的运行库
# - agentxx_static: 静态库无运行期依赖, 调用后直接返回
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/agentxx_runtime_search_path.cmake")
agentxx_set_own_dir_rpath(agentxx_shared)

install(TARGETS agentxx_shared agentxx_static
  DESTINATION "${AGENTXX_EXEC_INSTALL_PREFIX}"
)

include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/CPM.cmake")
CPMAddPackage("gh:TheLartians/PackageProject.cmake@1.6.0")
packageProject(
  NAME agentxx_shared 
  VERSION ${PROJECT_VERSION}
  BINARY_DIR "${PROJECT_BINARY_DIR}"
  INCLUDE_DIR "${PROJECT_SOURCE_DIR}/include/"
  INCLUDE_DESTINATION include/
  TARGETS agentxx_shared
  CPACK YES
  DISABLE_VERSION_SUFFIX YES
  DEPENDENCIES "${agentxx_DEPENDENCIES}"
)
packageProject(
  NAME agentxx_static 
  VERSION ${PROJECT_VERSION}
  BINARY_DIR "${PROJECT_BINARY_DIR}"
  INCLUDE_DIR "${PROJECT_SOURCE_DIR}/include/"
  INCLUDE_DESTINATION include/
  TARGETS agentxx_static
  CPACK YES
  DISABLE_VERSION_SUFFIX YES
  DEPENDENCIES "${agentxx_DEPENDENCIES}"
)
# 工具库 (cxx_utilxx_base/cxx_utilxx) 与插件框架 (cxx_pluginxx) 已拆为独立
# CMake 工程 (agent/third_party/ 下), 各自手写 config 导出 (不经 PackageProject /
# CPM, 无网络依赖): 其 config 内含完整 find_dependency 链, 处理方
# find_package(agentxx_shared/agentxx_static) 时经上方 agentxx_DEPENDENCIES
# 声明自动解析 (iconv 仍必须 "iconv CONFIG", 理由见 libiconv 相关注释)
