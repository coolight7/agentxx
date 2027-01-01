cmake_minimum_required(VERSION 3.10)
# find_package 使用 <PackageName>_ROOT 变量
cmake_policy(SET CMP0074 NEW)
# MSVC 运行时库标志由抽象层选择
cmake_policy(SET CMP0091 NEW)
# find_package 使用大写的 _ROOT 变量
cmake_policy(SET CMP0144 NEW)
# 移除 cmake 内置的 FindBoost 模块
cmake_policy(SET CMP0167 OLD)

project(agentxx_plugins VERSION ${AGENTXX_VERSION} LANGUAGES C CXX)
include(GNUInstallDirs)

# 平台/编译器/架构宏 (XX_IS_*_D): 全项目同一份脚本 (cxx_utilxx_base 里)
# - 经 libagentxx 加入 (add_subdirectory) 时变量已就绪, 脚本只补未定义的;
#   独立构建本目录时由脚本自己推导 (以前独立构建会得到空值, 插件全被平台
#   gate 跳过)
if (NOT DEFINED CXX_UTILXX_BASE_PLATFORM_MACROS)
  set(CXX_UTILXX_BASE_PLATFORM_MACROS
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/cxx_utilxx_base/cmake/xx_platform_macros.cmake")
endif ()
if (NOT CXX_UTILXX_BASE_PLATFORM_MACROS OR NOT EXISTS "${CXX_UTILXX_BASE_PLATFORM_MACROS}")
  message(FATAL_ERROR
    "[agentxx_plugins] 找不到平台/编译器宏脚本: ${CXX_UTILXX_BASE_PLATFORM_MACROS}"
    " —— 传 -DCXX_UTILXX_BASE_PLATFORM_MACROS=<path> 指定")
endif ()
include("${CXX_UTILXX_BASE_PLATFORM_MACROS}")

# 由顶层 superbuild 传入 (见 agent/CMakeLists.txt)，独立构建本目录时取默认值
option(AGENTXX_ENABLE_PLUGIN_EXAMPLE "Build example plugin." ON)
option(AGENTXX_ENABLE_PLUGIN_JS "Build QuickJS JS plugin engine (agentxx_javascript_engine)." ON)
option(AGENTXX_ENABLE_PLUGIN_CODEGRAPH "Build agentxx_codegraph plugin (requires codegraph libs)." ON)
option(AGENTXX_ENABLE_PLUGIN_COMPUTER_USE "Build agentxx_computer_use plugin (ui_control)." ON)
option(AGENTXX_ENABLE_PLUGIN_SCREEN_CAPTURE "Build agentxx_screen_capture plugin (screen capture)." ON)
option(AGENTXX_ENABLE_PLUGIN_SYSTEM_MONITOR "Build agentxx_system_monitor plugin (CPU/GPU usage)." ON)
option(AGENTXX_ENABLE_PLUGIN_AUDIO_STREAM "Build agentxx_audio_stream plugin (audio capture)." ON)
option(AGENTXX_ENABLE_PLUGIN_TEXT_SELECTION "Build agentxx_text_selection_monitor plugin (text selection)." ON)
option(AGENTXX_ENABLE_PLUGIN_PLANNING "Build agentxx_planning plugin (task planning write tool)." ON)
option(AGENTXX_ENABLE_PLUGIN_FILESYSTEM "Build agentxx_filesystem plugin (list/read/write/edit/glob/grep)." ON)
option(AGENTXX_ENABLE_PLUGIN_EXECUTE_COMMAND "Build agentxx_execute_command plugin (bash/windows command)." ON)
option(AGENTXX_ENABLE_PLUGIN_STRING "Build agentxx_string plugin (html2markdown/regexp)." ON)
option(AGENTXX_ENABLE_PLUGIN_MATH "Build agentxx_math plugin (math calculation)." ON)
option(AGENTXX_ENABLE_PLUGIN_SYSTEM "Build agentxx_system plugin (current date/time)." ON)
option(AGENTXX_ENABLE_PLUGIN_WEBSEARCH "Build agentxx_websearch plugin (search/fetch url)." ON)
option(AGENTXX_ENABLE_PLUGIN_RAG_SEARCH "Build agentxx_rag_search plugin (embedding based docs search)." ON)
option(AGENTXX_ENABLE_PLUGIN_LLM_UNCENSORED "Build agentxx_llm_uncensored plugin (extra system prompt injection)." ON)
option(AGENTXX_ENABLE_PLUGIN_CHATBOT "Build agentxx_chatbot plugin (chat platform bridge, QQ first)." ON)
option(AGENTXX_ENABLE_PLUGIN_PADDLE_OCR "Build agentxx_paddle_ocr plugin (local PaddleOCR text recognition)." ON)
option(AGENTXX_ENABLE_PLUGIN_MEDIAXX "Build agentxx_mediaxx plugin (attachment format convert/detect via ffmpeg)." ON)
# 三个 ggml 推理工程一起编译很慢，默认关闭；子模块未初始化时插件自身会跳过
option(AGENTXX_ENABLE_PLUGIN_GGML "Build agentxx_ggml plugin (llama.cpp + audio.cpp + stable-diffusion.cpp)." OFF)

# ===== 插件平台支持 =====
# 各插件并非全平台适配: 源码无对应平台的真实实现时 (仅有 "not supported/
# not implemented" 桩) 跳过编译该插件, 避免产出无功能意义的动态库。
# - 判定逻辑分散在各插件自身 CMakeLists.txt 开头 (仅插件清楚自己的实现情况):
#   声明支持的平台列表并经 cmake/plugin_platform_support.cmake 的
#   agentxx_plugin_platform_gate() 判定, 不支持则提前 return() 跳过本目录全部
#   目标; 内置合并模式下的清单登记 (AGENTXX_BUILTIN_PLUGIN_NAMES) 也由此天然
#   保持正确 (提前 return 时不会误登记)
# - 平台支持情况说明与依据: docs/zh-cn/design/plugins.md §14

# 依赖库查找路径 (独立构建本目录时生效; 嵌套构建时顶层已传 CMAKE_PREFIX_PATH)
list(PREPEND CMAKE_PREFIX_PATH "${AGENTXX_INSTALL_DIR}")

# 插件仅依赖纯 C ABI 头 (见 plugin_api.h)
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED OFF)

# 静态库优先 (与 lib/CMakeLists.txt 一致): pkg_check_modules 的 find_library
# 默认先找系统动态库 (如 liburing.so), 会导致插件动态库产生动态依赖
# (DT_NEEDED); 优先 .a 使 uring/hyperscan 等条件依赖全部静态链接
if (XX_IS_MSVC_D)
  list(PREPEND CMAKE_FIND_LIBRARY_SUFFIXES .lib .a)
else()
  list(PREPEND CMAKE_FIND_LIBRARY_SUFFIXES .a)
endif()

# 工具库条件依赖 (hyperscan / io_uring) 的查找 (顺序: 先依赖库的依赖, 再依赖库本体):
# - 工具库 (cxx_utilxx_base / cxx_utilxx) 的导出接口只**声明依赖库名称**
#   (PkgConfig::uring / PkgConfig::hyperscan + 裸库名 hs_runtime), 不写死库文件路径;
#   hyperscan 属 cxx_utilxx (正则实现), io_uring 属 cxx_utilxx_base (system.cpp
#   在 asio io_uring 模式下直接调用 io_uring_queue_init) —— 静态库不携带依赖二进制,
#   故先在本目录查找出这些目标, 各插件子目录随后 find_package 工具库时即已就绪;
#   缺查找时插件 dlopen 会报 `undefined symbol: io_uring_queue_init`
# - 开关由顶层下发 (AGENTXX_LINUX_IO_URING_SUPPORTED / AGENTXX_ENABLE_HYPERSCAN),
#   与工具库构建时同源; 因此插件侧不需要逐插件配置, 也不依赖处理方预定义目标
if (AGENTXX_LINUX_IO_URING_SUPPORTED OR AGENTXX_ENABLE_HYPERSCAN)
  # 独立构建本目录 (不经 lib) 时 pkg_check_modules 尚不可用, 需先找到 pkg-config
  find_package(PkgConfig REQUIRED)
endif ()
if (AGENTXX_LINUX_IO_URING_SUPPORTED)
  # io_uring: cxx_utilxx_base 的 asio 文件异步 I/O 探测引用其符号
  pkg_check_modules(uring REQUIRED IMPORTED_TARGET liburing)
endif ()
if (AGENTXX_ENABLE_HYPERSCAN)
  # HyperScan: cxx_utilxx 的正则实现引用其符号 (hs_runtime 按裸库名随其接口解析)
  pkg_check_modules(hyperscan REQUIRED IMPORTED_TARGET libhs)
endif ()

# ===== 插件动态库导出符号控制 =====
# - 目标: 严格限制导出面, 仅主程序 dlsym/GetProcAddress 按名查找的入口符号
#   (agentxx_agent_plugin_get_info/create/destroy + agentxx_client_plugin_get_info/create/destroy,
#   见 plugin_api.h AGENTXX_PLUGIN_EXPORT) 导出, 其余全部隐藏:
#   - 插件自身 C++ 内部符号 (STL/异常/typeinfo 等)
#   - 第三方静态库符号 (simdjson/tree_sitter/io_uring/uchardet 等), 避免
#     污染主程序动态符号表、多插件同名符号冲突、以及主程序符号误绑定到插件副本
# - Linux/Android (ELF): 编译期 -fvisibility=hidden + 链接期 version script
#   (--version-script, global 白名单 + local: *); 两者都需, 前者隐藏插件
#   自身符号, 后者负责隐藏静态库中按默认可见性编译的符号
# - macOS: -exported_symbols_list (符号带 _ 前缀)
# - Windows/MSVC: 不自动导出 (CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS 默认 OFF),
#   仅 AGENTXX_PLUGIN_EXPORT (__declspec(dllexport)) 标记的入口符号导出;
#   静态库链接进 DLL 的符号默认不导出, 无需额外处理
# - 内置合并编译模式下插件符号直接并入 libagentxx, 本分支不生效 (见上)
if (XX_IS_ANDROID_D OR XX_IS_LINUX_D)
  add_compile_options(-fvisibility=hidden -fvisibility-inlines-hidden)
  # ELF (Linux/Android): version script 白名单, local: * 隐藏其余全部符号
  # - 使用通配符而非精确符号名: 单端插件仅定义 agent 入口 (或 client 入口)
  #   之一, 精确名白名单在 Android lld (-Wl,--fatal-warnings, NDK 默认) 下
  #   会因 "symbol not defined" 报错; GNU ld 静默忽略但 lld 不会。
  #   通配符未匹配时不报错, 且仍保证非 agentxx_agent_plugin_/agentxx_client_plugin_
  #   前缀的符号全部隐藏
  set(_AGENTXX_EXPORT_SYMS_FILE "${CMAKE_CURRENT_BINARY_DIR}/plugin_symbols.map")
  file(WRITE "${_AGENTXX_EXPORT_SYMS_FILE}" "# agentxx 插件动态库导出符号白名单
# 主程序仅经 dlsym/GetProcAddress 按名查找以下入口符号 (见 plugin_api.h
# AGENTXX_PLUGIN_EXPORT); local: * 隐藏其余全部符号 (含第三方静态库符号);
# 通配符形式兼容单端插件 (仅定义 agent 或 client 之一) 在 lld 下的链接
{
global:
  agentxx_agent_plugin_*;
  agentxx_client_plugin_*;
local: *;
};
")
  add_link_options("-Wl,--version-script=${_AGENTXX_EXPORT_SYMS_FILE}")
  unset(_AGENTXX_EXPORT_SYMS_FILE)
elseif (XX_IS_MACOS_D OR XX_IS_IOS_D)
  # Mach-O (macOS/iOS): -fvisibility=hidden 隐藏插件自身 C++ 符号, 链接期再用
  # -exported_symbols_list 白名单负责隐藏静态链接进来的第三方库符号
  # (与 ELF 的 -fvisibility + version script 组合对应)。
  # 注意: ld64 的 -exported_symbols_list 不支持通配符, 且列表中未定义的符号会被
  # 当作 <initial-undefines> 直接报错 (ELF version script 通配符可容忍缺失) ——
  # 单端插件 (仅 agent 或仅 client 入口) 用合并的 10 符号列表会链接失败, 故按
  # 各插件源码实际使用的导出宏, 逐插件生成仅含其真实入口的 .exp
  add_compile_options(-fvisibility=hidden -fvisibility-inlines-hidden)

  # 逐插件生成 Mach-O 导出白名单 (仅列出插件实际提供的入口符号)
  # - [target] 插件动态库目标; [src_base] 该插件源文件所在目录
  function(agentxx_macos_gen_plugin_exports target src_base)
    if (NOT TARGET ${target})
      return()
    endif ()
    get_target_property(_srcs ${target} SOURCES)
    if (NOT _srcs)
      return()
    endif ()
    set(_has_agent FALSE)
    set(_has_client FALSE)
    foreach (_src IN LISTS _srcs)
      if (IS_ABSOLUTE "${_src}")
        set(_src_path "${_src}")
      else ()
        set(_src_path "${src_base}/${_src}")
      endif ()
      if (NOT EXISTS "${_src_path}")
        continue()
      endif ()
      file(READ "${_src_path}" _content)
      # 入口符号由 AGENTXX_PLUGIN_{AGENT,CLIENT}_EXPORT / _LIFECYCLE_EXPORT 宏生成
      if (_content MATCHES "AGENTXX_PLUGIN_AGENT_(EXPORT|LIFECYCLE_EXPORT)")
        set(_has_agent TRUE)
      endif ()
      if (_content MATCHES "AGENTXX_PLUGIN_CLIENT_(EXPORT|LIFECYCLE_EXPORT)")
        set(_has_client TRUE)
      endif ()
    endforeach ()
    # 两端都未检出时不写白名单 (避免空白名单隐藏全部入口), 仅靠可见性控制
    if (NOT _has_agent AND NOT _has_client)
      return()
    endif ()
    set(_exp_file "${CMAKE_CURRENT_BINARY_DIR}/plugin_symbols_${target}.exp")
    set(_exp_content "# agentxx 插件动态库导出符号白名单 (Mach-O): ${target}\n")
    if (_has_agent)
      foreach (_entry get_info create stop destroy mount unmount)
        string(APPEND _exp_content "_agentxx_agent_plugin_${_entry}\n")
      endforeach ()
    endif ()
    if (_has_client)
      foreach (_entry get_info create stop destroy)
        string(APPEND _exp_content "_agentxx_client_plugin_${_entry}\n")
      endforeach ()
    endif ()
    file(WRITE "${_exp_file}" "${_exp_content}")
    target_link_options(${target} PRIVATE "-Wl,-exported_symbols_list,${_exp_file}")
  endfunction()
endif()

# libagentxx 头文件搜索路径 (插件不链接 libagentxx, 仅依赖纯 C ABI 头)
set(AGENTXX_LIB_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../lib/include")
if (NOT EXISTS "${AGENTXX_LIB_INCLUDE_DIR}")
  message(FATAL_ERROR "[agentxx_plugins] libagentxx include dir not found: ${AGENTXX_LIB_INCLUDE_DIR}")
endif()

add_compile_definitions(
  __STDC_CONSTANT_MACROS
  # 平台/工具链/架构/调试宏由 cxx_utilxx_base 的 cmake/xx_platform_macros.cmake
  # 打包给出 (含新增的架构宏), 这里不再手抄列表
  ${XX_PLATFORM_COMPILE_DEFINITIONS}

  NEOGRAPH_STATIC_BUILD
  NEOGRAPH_USE_BOOST_ASIO
  CPPHTTPLIB_OPENSSL_SUPPORT
)

# ===== 与 libagentxx 一致的特性宏 =====
# 拆分前这些宏经 agentxx_util 的 PUBLIC INTERFACE 传播给插件; 工具库拆分后
# 由 cxx_utilxx(-_base) 提供平台/asio 宏, 特性开关宏在该库中已改名为
# UTILXX_* (本库自用), 插件侧仍需按主程序构建配置选择实现路径, 故在此显式定义。
# 例: agentxx_execute_command 按 AGENTXX_ENABLE_BOOST_PROCESS 在
#   boost.process v2 直传 argv / _popen 回退 两条实现路径间选择
if (AGENTXX_ENABLE_BOOST_PROCESS)
  add_compile_definitions(AGENTXX_ENABLE_BOOST_PROCESS=1)
endif()
if (AGENTXX_ENABLE_HYPERSCAN)
  add_compile_definitions(AGENTXX_ENABLE_HYPERSCAN=1)
endif()

# (历史: 此处曾全局 include neograph yyjson 头; 自 Json 自主化重构起移除,
#  插件统一经 agentxx_util 获得 Json/JsonView + simdjson, 不再直连图引擎)
include_directories(
  "${AGENTXX_LIB_INCLUDE_DIR}"
  "${AGENTXX_INSTALL_DIR}/include"
  # 插件 include 的 `agentxx/util/exception.h` 内部引用图引擎头
  # (neograph/graph/types.h → neograph/json.h), 其 yyjson.h 位于 neograph 源码
  # deps 目录 (仅构建期; 与 libagentxx 自身的处理一致)
  "$<BUILD_INTERFACE:${neograph_SOURCE_DIR}/deps/yyjson/>"
  "${neograph_SOURCE_DIR}/deps/yyjson/"
)

# --- 名单解析: AGENTXX_PLUGIN_BUILTIN_LIST → ALL 标志 / 具名名单 ---
set(_AGENTXX_BUILTIN_ALL OFF)
set(_AGENTXX_BUILTIN_NAMED "")
if ("${AGENTXX_PLUGIN_BUILTIN_LIST}" STREQUAL "all")
  set(_AGENTXX_BUILTIN_ALL ON)
else()
  # 宽容处理: 逗号分隔同样接受 (命令行 -D 传分号列表需转义, 逗号更方便)
  string(REPLACE "," ";" _AGENTXX_BUILTIN_NAMED "${AGENTXX_PLUGIN_BUILTIN_LIST}")
  list(REMOVE_ITEM _AGENTXX_BUILTIN_NAMED "")
endif()

# --- 每插件内置判定 + 统一加载 ---
# macro (非 function): 不产生新变量作用域, 子目录内置分支的 PARENT_SCOPE
# 收集变量直接回到本目录作用域; _AGENTXX_ADD_AS_BUILTIN 为目录作用域变量,
# add_subdirectory 后子目录继承本次判定值 (各插件 CMakeLists 开头处理),
# 实现"名单内插件内置合并 / 名单外插件独立动态库"的混合模式
macro(agentxx_load_plugin _dir_name _enable_var)
  if (${_enable_var})
    set(_AGENTXX_ADD_AS_BUILTIN OFF)
    if ((_AGENTXX_BUILTIN_ALL OR "${_dir_name}" IN_LIST _AGENTXX_BUILTIN_NAMED))
      set(_AGENTXX_ADD_AS_BUILTIN ON)
    endif()
    add_subdirectory(${_dir_name})
    # 独立动态库模式的插件目标: 记入清单 (供 build_plugins.sh/.ps1 读, 目标发现只留这一份来源);
    # 子目录没有建出目标 (平台开关/依赖条件跳过) 的不登记
    if (NOT _AGENTXX_ADD_AS_BUILTIN AND TARGET ${_dir_name})
      list(APPEND _AGENTXX_PLUGIN_DLL_TARGETS "${_dir_name}")
    endif()
    # macOS/iOS 独立动态库: 生成逐插件 Mach-O 导出白名单 (内置合并模式无独立库)
    if ((XX_IS_MACOS_D OR XX_IS_IOS_D) AND NOT _AGENTXX_ADD_AS_BUILTIN)
      agentxx_macos_gen_plugin_exports(${_dir_name} "${CMAKE_CURRENT_SOURCE_DIR}/${_dir_name}")
    endif()
  endif()
endmacro()

# 内置收集变量初始化 (各插件内置分支追加, 经 PARENT_SCOPE/目录作用域传播
# 回本目录; 汇总后整体传回 libagentxx 合并进共享/静态库)
# MSVC: 插件 OBJECT 库多目标并行编译时 PDB 写 (MSPDBSRV) 偶发 C1041
# 竞态; 调试信息直接嵌入 .obj (/Z7, 不生成目标 PDB), 从根上消除
if (MSVC)
  add_compile_options(/Z7)
endif()

set(AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS "")
set(_AGENTXX_PLUGIN_DLL_TARGETS "")
set(AGENTXX_BUILTIN_PLUGIN_LINK_LIBS "")
set(AGENTXX_BUILTIN_PLUGIN_NAMES "")
set(AGENTXX_BUILTIN_PLUGIN_MANIFEST_DECLS "")
set(AGENTXX_BUILTIN_PLUGIN_MANIFEST_ENTRIES "")

# ===== 插件动态库运行期动态库搜索路径 =====
# 插件动态库 (独立动态库模式) 由各插件 CMakeLists 直接输出到
# ${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/<插件名>/ (不经 install(TARGETS)),
# 运行期应从 "插件自身所在目录" 与 exec 目录 ("../../") 搜索动态库依赖:
# release 分发把 libstdc++.so.6 / libgcc_s.so.1 等复制到 exec, 主程序 dlopen 插件
# 时优先复用其中的运行库, 而不是先命中系统库 (与可执行文件/共享库
# agentxx/agentxx_test/agentxx_benchmark/libagentxx.so 的处理一致);
# 传入的相对子目录 "../.." 即 exec 目录 (插件位于 exec/plugins/<插件名>/)
# - 目录级默认值: 对本目录及插件子目录 "之后创建" 的目标生效, 故须在下方
#   agentxx_load_plugin() 之前调用 (见 cmake/agentxx_runtime_search_path.cmake)
# - 内置合并编译模式 (OBJECT 库) 无运行期依赖, 设置后不生效亦无副作用
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/agentxx_runtime_search_path.cmake")
agentxx_set_own_dir_rpath_defaults("../..")

# ===== 插件界面描述层 (cxx_pluginxx_ui) =====
# 插件不手写组件 JSON: 用描述层的构建器 / kit 组装组件项 (见 agentxx/plugin/api/
# plugin_kit.h), 客户端按能力适配后自行渲染。
# - 内置合并模式下目标由 libagentxx 的 find_package 引入, 经 add_subdirectory 可见;
#   单独构建本目录 (独立动态库插件) 时在此按安装目录查找
# - 目录级链接 (对本目录及子目录"之后创建"的目标生效, 故须在各插件
#   add_subdirectory 之前调用): 插件因此也可用 pluginxx::ui 的解析与纯文本降级
if (NOT TARGET cxx_pluginxx_ui_static)
  find_package(cxx_pluginxx_ui REQUIRED)
endif ()
link_libraries(cxx_pluginxx_ui_static)

# ===== 插件纯逻辑静态库 =====
# 测试程序直接测试这几组插件的纯逻辑实现 (无需模型文件或外部服务), 这里把它们
# 编成静态库并随安装前缀导出 (agentxx_plugin_logic 包): 测试链接库, 插件动态库
# 也链接同一份, 不在测试目标里重复编译插件源码。
# 目标与插件开关无关, 插件关闭时测试仍能链接到它们。
if (NOT TARGET cxx_utilxx_base_static)
  find_package(cxx_utilxx_base REQUIRED)
endif ()
if (NOT TARGET cxx_utilxx_static)
  find_package(cxx_utilxx REQUIRED)
endif ()
find_package(yaml-cpp REQUIRED)

set(AGENTXX_CHATBOT_LOGIC_SOURCES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/chatbot_core.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/chatbot_time.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/chatbot_types.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/chatbot_config.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/chatbot_router.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/chatbot_outbound.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/chatbot_panel.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/chatbot_panel_ui.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/chatbot_task.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/platform/qq/qq_normalize.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/platform/qq/qq_media_request.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/chatbot_net.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/platform/qq/qq_api.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/platform/qq/qq_media.cpp"
)
set(AGENTXX_PADDLE_OCR_LOGIC_SOURCES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr/ocr_layout.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr/ocr_config.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr/image_io.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr/model_yaml.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr/table_codec.cpp"
)
set(AGENTXX_GGML_LOGIC_SOURCES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/tav_capability.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/tav_config.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/tav_panel.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/tav_panel_source.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/runtime/model_pool.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/runtime/task_queue.cpp"
)

add_library(agentxx_chatbot_logic STATIC ${AGENTXX_CHATBOT_LOGIC_SOURCES})
target_include_directories(agentxx_chatbot_logic PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(agentxx_chatbot_logic PUBLIC cxx_utilxx_static yaml-cpp::yaml-cpp)

add_library(agentxx_paddle_ocr_logic STATIC ${AGENTXX_PADDLE_OCR_LOGIC_SOURCES})
target_include_directories(agentxx_paddle_ocr_logic PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(agentxx_paddle_ocr_logic PUBLIC cxx_utilxx_base_static yaml-cpp::yaml-cpp)

add_library(agentxx_ggml_logic STATIC ${AGENTXX_GGML_LOGIC_SOURCES})
target_include_directories(agentxx_ggml_logic PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/agentxx_ggml>
)
target_link_libraries(agentxx_ggml_logic PUBLIC cxx_utilxx_base_static)

set_target_properties(agentxx_chatbot_logic agentxx_paddle_ocr_logic agentxx_ggml_logic PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_STANDARD 26
  CXX_STANDARD_REQUIRED OFF
)
if (XX_IS_DEBUG_D)
  set_target_properties(agentxx_chatbot_logic PROPERTIES OUTPUT_NAME "agentxx_chatbot_logicd")
  set_target_properties(agentxx_paddle_ocr_logic PROPERTIES OUTPUT_NAME "agentxx_paddle_ocr_logicd")
  set_target_properties(agentxx_ggml_logic PROPERTIES OUTPUT_NAME "agentxx_ggml_logicd")
else ()
  set_target_properties(agentxx_chatbot_logic PROPERTIES OUTPUT_NAME "agentxx_chatbot_logic")
  set_target_properties(agentxx_paddle_ocr_logic PROPERTIES OUTPUT_NAME "agentxx_paddle_ocr_logic")
  set_target_properties(agentxx_ggml_logic PROPERTIES OUTPUT_NAME "agentxx_ggml_logic")
endif ()

install(TARGETS agentxx_chatbot_logic agentxx_paddle_ocr_logic agentxx_ggml_logic
  EXPORT agentxx_plugin_logicTargets
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  RUNTIME DESTINATION "${CMAKE_INSTALL_LIBDIR}"
)
install(EXPORT agentxx_plugin_logicTargets
  NAMESPACE ""
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/agentxx_plugin_logic"
)
include(CMakePackageConfigHelpers)
configure_package_config_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/agentxx_plugin_logicConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/agentxx_plugin_logicConfig.cmake"
  INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/agentxx_plugin_logic"
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/agentxx_plugin_logicConfig.cmake"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/agentxx_plugin_logic"
)

# ===== 测试用插件头文件 =====
# 测试直接包含插件的 *_impl.h 与纯逻辑头文件 (与插件共用同一份实现). 统一装到
# 安装前缀的 include/ 下, 测试以安装前缀为包含根, 不再把插件源目录当作包含根。
# 与插件开关无关: 插件关闭时这些头文件仍然安装, 测试源码保持可编译。
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_chatbot/"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/agentxx_chatbot"
  FILES_MATCHING PATTERN "*.h"
)
install(FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr/image_io.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr/model_yaml.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr/ocr_config.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr/ocr_layout.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr/ocr_types.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr/table_codec.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/agentxx_paddle_ocr"
)
install(FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/tav_config.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/tav_panel.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/tav_panel_source.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/agentxx_ggml"
)
install(FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/runtime/engine.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/runtime/ggml_env.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/runtime/model_pool.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/runtime/path_util.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_ggml/runtime/task_queue.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/agentxx_ggml/runtime"
)
install(FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_filesystem/agentxx_fs_plugin.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_filesystem/filesystem_impl.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/agentxx_filesystem"
)
install(FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_execute_command/execute_command_env.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_execute_command/execute_command_impl.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/agentxx_execute_command"
)
install(FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_system/system_impl.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/agentxx_system"
)
install(FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_math/math_impl.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/agentxx_math"
)
install(FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_rag_search/rag_search_impl.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/agentxx_rag_search"
)
install(FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_string/string_impl.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/agentxx_string"
)
install(FILES
  "${CMAKE_CURRENT_SOURCE_DIR}/agentxx_websearch/websearch_impl.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/agentxx_websearch"
)

# ===== 各插件加载 (启用开关判定 + 内置/动态库双模式) =====
# - 平台不支持时由各插件自身 CMakeLists 开头的判定提前 return() 跳过
#   (见 cmake/plugin_platform_support.cmake 与各插件声明处); 内置清单登记
#   由各插件 builtin 分支自行追加, 提前 return 时天然不会误登记
# - [AGENTXX_PLUGIN_BUILTIN_LIST] 控制内嵌编译插件列表
agentxx_load_plugin(example_plugin AGENTXX_ENABLE_PLUGIN_EXAMPLE)
# 多挂载示例: 一次加载、多个 agent 各挂一份状态 (计数按挂载隔离)
agentxx_load_plugin(example_multi_mount AGENTXX_ENABLE_PLUGIN_EXAMPLE)
agentxx_load_plugin(example_resources AGENTXX_ENABLE_PLUGIN_EXAMPLE)
agentxx_load_plugin(example_graph_node AGENTXX_ENABLE_PLUGIN_EXAMPLE)
# 会话运行时示例插件 (插件内挂自己的根 agent + 驱动会话通道)
agentxx_load_plugin(example_runtime AGENTXX_ENABLE_PLUGIN_EXAMPLE)
# 功能点示例插件 (声明点 / 登记实现 / 调用点)
agentxx_load_plugin(example_feature AGENTXX_ENABLE_PLUGIN_EXAMPLE)
# 事件中心示例插件 (声明事件源 / 发布值 / 替会话登记等待)
agentxx_load_plugin(example_event AGENTXX_ENABLE_PLUGIN_EXAMPLE)
# JS 相关 (example_js 依赖 quickjs 引擎目标)
agentxx_load_plugin(agentxx_javascript_engine AGENTXX_ENABLE_PLUGIN_JS)
agentxx_load_plugin(example_js AGENTXX_ENABLE_PLUGIN_EXAMPLE)
agentxx_load_plugin(example_js_execute_command AGENTXX_ENABLE_PLUGIN_EXAMPLE)

# agentxx_computer_use (运行时依赖 agentxx_screen_capture)
agentxx_load_plugin(agentxx_screen_capture AGENTXX_ENABLE_PLUGIN_SCREEN_CAPTURE)
agentxx_load_plugin(agentxx_computer_use AGENTXX_ENABLE_PLUGIN_COMPUTER_USE)

agentxx_load_plugin(agentxx_codegraph AGENTXX_ENABLE_PLUGIN_CODEGRAPH)
agentxx_load_plugin(agentxx_system_monitor AGENTXX_ENABLE_PLUGIN_SYSTEM_MONITOR)
# audio_stream: 实现未启用 (见 audio_stream.cpp 的条件编译与自身 CMakeLists 的平台
# gate), 全平台跳过编译, 不进入构建产物; 开关保留以便实现完成后直接启用
agentxx_load_plugin(agentxx_audio_stream AGENTXX_ENABLE_PLUGIN_AUDIO_STREAM)
agentxx_load_plugin(agentxx_text_selection_monitor AGENTXX_ENABLE_PLUGIN_TEXT_SELECTION)
agentxx_load_plugin(agentxx_string AGENTXX_ENABLE_PLUGIN_STRING)
agentxx_load_plugin(agentxx_math AGENTXX_ENABLE_PLUGIN_MATH)

agentxx_load_plugin(agentxx_planning AGENTXX_ENABLE_PLUGIN_PLANNING)
agentxx_load_plugin(agentxx_filesystem AGENTXX_ENABLE_PLUGIN_FILESYSTEM)
agentxx_load_plugin(agentxx_execute_command AGENTXX_ENABLE_PLUGIN_EXECUTE_COMMAND)
agentxx_load_plugin(agentxx_system AGENTXX_ENABLE_PLUGIN_SYSTEM)
agentxx_load_plugin(agentxx_websearch AGENTXX_ENABLE_PLUGIN_WEBSEARCH)
agentxx_load_plugin(agentxx_rag_search AGENTXX_ENABLE_PLUGIN_RAG_SEARCH)
# 聊天平台桥接 (QQ): 人设 = 插件自己的根, 每个群/私聊一个会话
agentxx_load_plugin(agentxx_chatbot AGENTXX_ENABLE_PLUGIN_CHATBOT)
# 附加系统提示词注入 (说话方式要求: 不搬产品黑话、不逐字直译)
agentxx_load_plugin(agentxx_llm_uncensored AGENTXX_ENABLE_PLUGIN_LLM_UNCENSORED)
# 本地 OCR (PP-OCRv6 ONNX + 可选 PaddleOCR-VL 文档 markdown)
agentxx_load_plugin(agentxx_paddle_ocr AGENTXX_ENABLE_PLUGIN_PADDLE_OCR)
# 媒体工具 (ffmpeg 转格式 / ffprobe 识别): 附件功能埋点的实现方, 只有 Windows 产物
agentxx_load_plugin(agentxx_mediaxx AGENTXX_ENABLE_PLUGIN_MEDIAXX)
# 本地文本 / 音频 / 图像推理 (llama.cpp + audio.cpp + stable-diffusion.cpp)
agentxx_load_plugin(agentxx_ggml AGENTXX_ENABLE_PLUGIN_GGML)

# ===== 独立动态库插件目标清单 =====
# 供 agent/script/build_plugins.sh 与 build_plugins.ps1 读 (每行一个目标名, 按名排序):
# 目标探测只在这里做一份, 两个脚本不再各自扫目录 / 解析构建系统目标名
list(SORT _AGENTXX_PLUGIN_DLL_TARGETS)
set(_agentxx_plugin_targets_text "")
foreach(_pt IN LISTS _AGENTXX_PLUGIN_DLL_TARGETS)
  string(APPEND _agentxx_plugin_targets_text "${_pt}\n")
endforeach()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/agentxx_plugin_targets.txt" "${_agentxx_plugin_targets_text}")

# ===== 内置清单生成 =====
# 说明: 各插件子目录只登记"插件名 + 需要改名的入口符号"(避免合并编译时符号冲突),
# 清单内容在这里统一生成 —— 子目录不再各自生成清单片段 (曾出现两处生成、其中一处
# 被覆盖的重复实现)。
list(LENGTH AGENTXX_BUILTIN_PLUGIN_NAMES AGENTXX_BUILTIN_PLUGIN_COUNT)
set(AGENTXX_BUILTIN_PLUGIN_MANIFEST_DECLS "")
set(AGENTXX_BUILTIN_PLUGIN_MANIFEST_ENTRIES "")
set(AGENTXX_BUILTIN_PLUGIN_MANIFEST_YAML_ARRAY "")
foreach(_bp IN LISTS AGENTXX_BUILTIN_PLUGIN_NAMES)
  set(AGENTXX_BUILTIN_PLUGIN_MANIFEST_DECLS
    "${AGENTXX_BUILTIN_PLUGIN_MANIFEST_DECLS}
extern \"C\" int32_t PLUGINXX_CALL agentxx_plugin_agent_builtin_get_info_${_bp}(PluginxxInfo* out);
extern \"C\" void PLUGINXX_CALL agentxx_plugin_agent_builtin_create_${_bp}(const PluginxxHost* host, void** plugin_ctx, const PluginxxOperatorNotify* notify, PluginxxString* err);
extern \"C\" void PLUGINXX_CALL agentxx_plugin_agent_builtin_stop_${_bp}(void* plugin_ctx, const PluginxxOperatorNotify* notify, PluginxxString* err);
extern \"C\" void PLUGINXX_CALL agentxx_plugin_agent_builtin_destroy_${_bp}(void* plugin_ctx, const PluginxxOperatorNotify* notify, PluginxxString* err);
extern \"C\" void* PLUGINXX_CALL agentxx_plugin_agent_builtin_mount_${_bp}(void* plugin_ctx, const struct AgentxxPluginAgentMountSpec* spec, const PluginxxOperatorNotify* notify, PluginxxString* err);
extern \"C\" void PLUGINXX_CALL agentxx_plugin_agent_builtin_unmount_${_bp}(void* plugin_ctx, void* mount_ud, const PluginxxOperatorNotify* notify, PluginxxString* err);")
  set(AGENTXX_BUILTIN_PLUGIN_MANIFEST_ENTRIES
    "${AGENTXX_BUILTIN_PLUGIN_MANIFEST_ENTRIES}
    { { \"${_bp}\", sizeof(\"${_bp}\") - 1 }, agentxx_plugin_agent_builtin_get_info_${_bp}, agentxx_plugin_agent_builtin_create_${_bp}, agentxx_plugin_agent_builtin_stop_${_bp}, agentxx_plugin_agent_builtin_destroy_${_bp}, reinterpret_cast<void*>(agentxx_plugin_agent_builtin_mount_${_bp}), reinterpret_cast<void*>(agentxx_plugin_agent_builtin_unmount_${_bp}) },")

  set(_yaml_path "${CMAKE_CURRENT_SOURCE_DIR}/${_bp}/plugin.yaml")
  if(EXISTS "${_yaml_path}")
    file(READ "${_yaml_path}" _yaml_raw)
    # 使用 raw string R"AGENTXX_YAML(... )AGENTXX_YAML" 包裹, 避免转义
    # 若 yaml 自身包含 )AGENTXX_YAML" 则退化为空串 (极罕见, 视作无清单)
    if(_yaml_raw MATCHES "\\)AGENTXX_YAML\"")
      message(WARNING "[agentxx_plugins] ${_bp}/plugin.yaml contains raw delimiter, embedding as empty")
      string(APPEND AGENTXX_BUILTIN_PLUGIN_MANIFEST_YAML_ARRAY "    { { \"${_bp}\", sizeof(\"${_bp}\") - 1 }, { \"\", 0 } },\n")
    else()
      string(APPEND AGENTXX_BUILTIN_PLUGIN_MANIFEST_YAML_ARRAY "    { { \"${_bp}\", sizeof(\"${_bp}\") - 1 }, { R\"AGENTXX_YAML(${_yaml_raw})AGENTXX_YAML\", sizeof(R\"AGENTXX_YAML(${_yaml_raw})AGENTXX_YAML\") - 1 } },\n")
    endif()
  else()
    message(WARNING "[agentxx_plugins] ${_bp}/plugin.yaml not found, embedding as empty")
    string(APPEND AGENTXX_BUILTIN_PLUGIN_MANIFEST_YAML_ARRAY "    { { \"${_bp}\", sizeof(\"${_bp}\") - 1 }, { \"\", 0 } },\n")
  endif()
endforeach()
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/builtin_plugins.cpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/builtin_plugins.cpp"
  @ONLY
)

message("[agentxx_plugins] Builtin plugins (merged into libagentxx): ${AGENTXX_BUILTIN_PLUGIN_NAMES}")

# 收集结果传回 libagentxx (add_subdirectory 的父作用域)
set(AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS "${AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS}" PARENT_SCOPE)
set(AGENTXX_BUILTIN_PLUGIN_LINK_LIBS "${AGENTXX_BUILTIN_PLUGIN_LINK_LIBS}" PARENT_SCOPE)
set(AGENTXX_BUILTIN_PLUGIN_MANIFEST_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/builtin_plugins.cpp" PARENT_SCOPE)
