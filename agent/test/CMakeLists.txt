cmake_minimum_required(VERSION 3.10)
# find_package 使用 <PackageName>_ROOT 变量
cmake_policy(SET CMP0074 NEW)
# MSVC 运行时库标志由抽象层选择
cmake_policy(SET CMP0091 NEW)
# find_package 使用大写的 _ROOT 变量
cmake_policy(SET CMP0144 NEW)
# 移除 cmake 内置的 FindBoost 模块
cmake_policy(SET CMP0167 OLD)

project(agentxx_test VERSION ${AGENTXX_VERSION} LANGUAGES C CXX)
include(GNUInstallDirs)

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
# 关闭 C++20 模块扫描 (不用 import std / 模块单元, 见 lib/CMakeLists.txt 同名段)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(XX_IS_MSVC_D)
  list(PREPEND CMAKE_FIND_LIBRARY_SUFFIXES .lib .a)
else()
  list(PREPEND CMAKE_FIND_LIBRARY_SUFFIXES .a)
endif()

add_executable(agentxx_test)
# 测试源文件累到这里, 末尾统一拆成若干 OBJECT 目标并行编译
# (VS 生成器同一 .vcxproj 内是串行的, 见 cmake/agentxx_split_sources.cmake)
set(agentxx_test_SOURCES "")

# 注: 示例插件 (example_plugin/javascript_engine/example_js) 已独立到 agent/plugins/
# 独立编译 (每个插件子目录自带 CMakeLists.txt), 见 plugins/CMakeLists.txt;
# 插件动态库输出到 ${AGENTXX_EXEC_INSTALL_PREFIX} (与测试可执行同目录),
# 供 test_plugins 加载, 由顶层 ExternalProject 构建。

# 测试源按目录划分:
# - 根目录: 入口 test.cpp (模块注册)
# - core/:   agentxx (lib) 核心测试
# - plugin/: 插件测试 (插件系统 PluginManager / 具体插件集成:
#            plugins, plugin_resources, client_plugins, screen_capture,
#            text_selection_monitor, cpu_gpu_use(system_monitor), codegraph)
# - client/: client (TUI/CLI) 测试, 仅 AGENTXX_BUILD_CLIENT 时编译其中的
#            client/src 实现源码 (见下方 AGENTXX_BUILD_CLIENT 分支)
# - fixtures/: 各测试共用的夹具实现 (假 provider / HTTP 录制回放 / 本地 LLM 模拟器 /
#             host 端点夹具 / 外部写锁等)
# 测试头文件与上述划分一一对应, 位于 include/agentxx-test/{,core/,plugin/,client/,fixtures/}
file(GLOB test_root_SOURCES
	CONFIGURE_DEPENDS
	"${CMAKE_CURRENT_SOURCE_DIR}/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/*.cc" "${CMAKE_CURRENT_SOURCE_DIR}/*.cxx"
)
file(GLOB test_core_SOURCES 
	CONFIGURE_DEPENDS
	"${CMAKE_CURRENT_SOURCE_DIR}/core/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/core/*.cc" "${CMAKE_CURRENT_SOURCE_DIR}/core/*.cxx"
)
file(GLOB test_plugin_SOURCES 
	CONFIGURE_DEPENDS
	"${CMAKE_CURRENT_SOURCE_DIR}/plugin/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/plugin/*.cc" "${CMAKE_CURRENT_SOURCE_DIR}/plugin/*.cxx"
)
file(GLOB test_fixtures_SOURCES
	CONFIGURE_DEPENDS
	"${CMAKE_CURRENT_SOURCE_DIR}/fixtures/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/*.cc" "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/*.cxx"
)
# C17 ABI 检查翻译单元: 必须用 C 编译器 (而不是 C++) 编译, 且开启 -pedantic-errors,
# 才能证明 plugin_api.h / client_plugin_api.h 是真正的纯 C 头 (见 plugin.md 11.1)
file(GLOB test_plugin_C_SOURCES
	CONFIGURE_DEPENDS
	"${CMAKE_CURRENT_SOURCE_DIR}/plugin/*.c"
)

# ===== 插件框架定向探针 (AGENTXX_ENABLE_SANITIZER) =====
# 插件运行时核心 (OpCore/InstanceLifetime/Operation 表) 是 header-only: 其
# UBSan 覆盖由"用 -fsanitize=undefined 编译插件测试 TU"获得; 主程序 lib 侧插件
# 源文件另由 lib/CMakeLists.txt 同选项插桩 (见顶层选项说明)。
# 仅非 Release 生效: Release 编译/链接参数里都没有 -fsanitize=*, 单独插桩会因缺少
# UBSan 运行库 (__ubsan_handle_*) 而链接失败; MSVC 无 UBSan, 跳过。
if (AGENTXX_ENABLE_SANITIZER AND NOT XX_IS_MSVC_D AND NOT XX_IS_RELEASE_D)
	set(_agentxx_plugin_probe_test_sources
		"${CMAKE_CURRENT_SOURCE_DIR}/plugin/test_plugin_runtime.cpp"
		"${CMAKE_CURRENT_SOURCE_DIR}/plugin/test_plugin_sdk.cpp"
		"${CMAKE_CURRENT_SOURCE_DIR}/plugin/test_plugins.cpp"
		"${CMAKE_CURRENT_SOURCE_DIR}/plugin/test_plugin_resources.cpp"
		"${CMAKE_CURRENT_SOURCE_DIR}/plugin/test_plugin_multi_instance.cpp"
		"${CMAKE_CURRENT_SOURCE_DIR}/plugin/test_client_plugins.cpp"
	)
	set_source_files_properties(${_agentxx_plugin_probe_test_sources} PROPERTIES
		COMPILE_OPTIONS "-fsanitize=undefined;-fno-sanitize-recover=undefined"
	)
	# 独立构建 (不经顶层) 时补齐 UBSan 运行库; 嵌套构建链接参数已由顶层传递,
	# 重复追加无副作用。
	target_link_options(agentxx_test PRIVATE -fsanitize=undefined)
	unset(_agentxx_plugin_probe_test_sources)
endif()

list(APPEND agentxx_test_SOURCES
	${test_root_SOURCES}
	${test_core_SOURCES}
	${test_plugin_SOURCES}
	${test_plugin_C_SOURCES}
	${test_fixtures_SOURCES}
)

# execute_command 插件的提示词资源: 测试直接包含 execute_command_env.h, 同样需要
# 由 prompts/*.txt 生成的提示词头文件
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/agentxx_embed_text_header.cmake")
set(AGENTXX_EXECUTE_COMMAND_PROMPT_INCLUDE_DIR
	"${CMAKE_CURRENT_BINARY_DIR}/generated_execute_command_prompts")
agentxx_embed_text_header(
	"${CMAKE_CURRENT_SOURCE_DIR}/../plugins/agentxx_execute_command/prompts"
	"execute_command_prompts.g.h"
	"${AGENTXX_EXECUTE_COMMAND_PROMPT_INCLUDE_DIR}"
	"agentxx_execmd_plugin::prompts"
)
if(test_plugin_C_SOURCES)
	if(XX_IS_MSVC_D)
		# MSVC 没有 -pedantic-errors; /W4 下同样禁止隐式声明等违规写法
		set_source_files_properties(${test_plugin_C_SOURCES} PROPERTIES
			COMPILE_OPTIONS "/std:c17;/W4"
			SKIP_PRECOMPILE_HEADERS ON
		)
	else()
		# 纯 C17 ABI 测试源文件必须跳过 C++ 预编译头 (PCH), 避免 C 编译器包含 C++ STL 头
		set_source_files_properties(${test_plugin_C_SOURCES} PROPERTIES
			COMPILE_OPTIONS "-std=c17;-pedantic-errors;-Wall;-Wextra"
			SKIP_PRECOMPILE_HEADERS ON
		)
	endif()
endif()
# include path: 测试自身头文件统一放在 include/ 下, 并以 `agentxx-test/` 前缀引用
# (include/agentxx-test/{,core/,plugin/,client/,fixtures/}*.h), 与源码目录分离:
# 测试源码一律写 #include "agentxx-test/core/test_agent.h" 这类完整路径,
# 不再把源码目录本身当 include 根, 避免与其它库的同名头文件产生歧义
# neograph/json.h 内部 #include <yyjson.h> (构建期头, 见 lib/client 说明)
if (DEFINED neograph_SOURCE_DIR)
  target_include_directories(agentxx_test PRIVATE "${neograph_SOURCE_DIR}/deps/yyjson/")
endif()
target_include_directories(agentxx_test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${AGENTXX_EXECUTE_COMMAND_PROMPT_INCLUDE_DIR}"
  # 迁移至插件的内置工具实现 (filesystem/string/system/websearch/rag_search/
  # execute_command 的 *_impl.h): 测试直测插件同一实现, 保证行为一致;
  # 以 plugins/ 为单一 include 根, 源码用 "agentxx_xxx/xxx_impl.h" 完整路径,
  # 避免逐插件添加过深的 ../plugins/agentxx_xxx/ 目录
  "${CMAKE_CURRENT_SOURCE_DIR}/../plugins/"
)

# chatbot 插件的纯逻辑部分 (切分/命令解析/配置解析与校验/路由表/QQ 事件规范化) 直接编进测试:
# 这些源文件不碰网络也不碰主程序, 与其他内置工具的 *_impl.h 同一思路 ——
# 测的是插件真实实现 (源码始终在仓库里, 与插件是否启用编译无关)
# 例外: qq_api.cpp / qq_media.cpp 会发 HTTP, 但只打本地模拟服务端 (见 chatbot_media_io)
set(AGENTXX_CHATBOT_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../plugins/agentxx_chatbot")
list(APPEND agentxx_test_SOURCES
  "${AGENTXX_CHATBOT_SOURCE_DIR}/chatbot_core.cpp"
  # 时间与时区: 时间戳解析 (带时区后缀) + 按配置时区显示, 纯逻辑
  "${AGENTXX_CHATBOT_SOURCE_DIR}/chatbot_time.cpp"
  "${AGENTXX_CHATBOT_SOURCE_DIR}/chatbot_types.cpp"
  "${AGENTXX_CHATBOT_SOURCE_DIR}/chatbot_config.cpp"
  "${AGENTXX_CHATBOT_SOURCE_DIR}/chatbot_router.cpp"
  # 出站: 切分入队 / 被动回复序号 / 窗口过期改 @ 主动消息 (异步回调都由测试自己驱动,
  # 不碰网络也不碰主程序), 见 `chatbot_core` 的 `testOutboundPassiveFallback`
  "${AGENTXX_CHATBOT_SOURCE_DIR}/chatbot_outbound.cpp"
  # 侧边栏「机器人」栏: 快照 JSON (panel) 与组件树 (panel_ui) 也是纯逻辑
  "${AGENTXX_CHATBOT_SOURCE_DIR}/chatbot_panel.cpp"
  "${AGENTXX_CHATBOT_SOURCE_DIR}/chatbot_panel_ui.cpp"
  # 后台任务业务层: 提交/事件/取消/渲染都是纯逻辑 (执行与额度在主程序)
  "${AGENTXX_CHATBOT_SOURCE_DIR}/chatbot_task.cpp"
  "${AGENTXX_CHATBOT_SOURCE_DIR}/platform/qq/qq_normalize.cpp"
  # 富媒体上传的请求体与分片规划: 纯逻辑 (不碰网络), 见 `chatbot_media` 用例
  "${AGENTXX_CHATBOT_SOURCE_DIR}/platform/qq/qq_media_request.cpp"
  # 富媒体上传完整流程 (预上传/PUT/分片完成/合并/直传): 由本地模拟服务端驱动的
  # `chatbot_media_io` 用例直测同一实现 (只起 127.0.0.1 本地服务, 不访问外网)
  # 网络经主程序的 `<应用名>.net` 表, 测试里由本目录的 `TestNet` 接一个本地 NetHub
  "${AGENTXX_CHATBOT_SOURCE_DIR}/chatbot_net.cpp"
  "${AGENTXX_CHATBOT_SOURCE_DIR}/platform/qq/qq_api.cpp"
  "${AGENTXX_CHATBOT_SOURCE_DIR}/platform/qq/qq_media.cpp"
)

# PaddleOCR 插件的纯逻辑部分 (文本框整理 / 参数解析 / 图片字节工具): 不需要模型文件
set(AGENTXX_PADDLE_OCR_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../plugins/agentxx_paddle_ocr")
list(APPEND agentxx_test_SOURCES
  "${AGENTXX_PADDLE_OCR_SOURCE_DIR}/ocr_layout.cpp"
  "${AGENTXX_PADDLE_OCR_SOURCE_DIR}/ocr_config.cpp"
  "${AGENTXX_PADDLE_OCR_SOURCE_DIR}/image_io.cpp"
  "${AGENTXX_PADDLE_OCR_SOURCE_DIR}/model_yaml.cpp"
  "${AGENTXX_PADDLE_OCR_SOURCE_DIR}/table_codec.cpp"
)

# ggml 插件的纯逻辑部分 (配置解析 / 模型池 / 任务队列 / 面板快照): 引擎加载由
# 测试里的替身实现 (test_ggml_runtime.cpp 提供 GgmlEnv 的内存数字)
set(AGENTXX_GGML_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../plugins/agentxx_ggml")
list(APPEND agentxx_test_SOURCES
  "${AGENTXX_GGML_SOURCE_DIR}/tav_config.cpp"
  "${AGENTXX_GGML_SOURCE_DIR}/tav_panel.cpp"
  "${AGENTXX_GGML_SOURCE_DIR}/tav_panel_source.cpp"
  "${AGENTXX_GGML_SOURCE_DIR}/runtime/model_pool.cpp"
  "${AGENTXX_GGML_SOURCE_DIR}/runtime/task_queue.cpp"
)
# ggml 源码内的头文件按插件根目录相对引用 (runtime/engine.h 等)
target_include_directories(agentxx_test PRIVATE "${AGENTXX_GGML_SOURCE_DIR}")

# 注意: 不要添加 /FS /MP 编译选项 —— 顶层已统一管理; 命令行出现重复 /FS 时
# VS18 FileTracker 失效，每次构建都会全部重编 (勿删此注释)

if (AGENTXX_BUILD_CLIENT)
  # build client test
  file(GLOB test_client_SOURCES 
    CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/client/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/client/*.cc" "${CMAKE_CURRENT_SOURCE_DIR}/client/*.cxx"
  )
  set(AGENTXX_CLIENT_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../client/")
  file(GLOB_RECURSE client_SOURCES 
    CONFIGURE_DEPENDS
    "${AGENTXX_CLIENT_SOURCE_DIR}/src/*.cpp" "${AGENTXX_CLIENT_SOURCE_DIR}/src/*.cc" "${AGENTXX_CLIENT_SOURCE_DIR}/src/*.cxx"
  )
  list(APPEND agentxx_test_SOURCES
    ${test_client_SOURCES}
    ${client_SOURCES}
  )
  target_include_directories(agentxx_test PRIVATE 
    "${AGENTXX_CLIENT_SOURCE_DIR}/include/"
  )
  # UI 快照基线目录: 固定尺寸纯文本画面 + 命中区清单存在仓库内,
  # 一键更新用 AGENTXX_UPDATE_UI_SNAPSHOTS=1 (见 include/agentxx-test/client/ui_snapshot.h)
  target_compile_definitions(agentxx_test PRIVATE
    AGENTXX_UI_SNAPSHOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/snapshots/ui"
  )
endif()

# Wire 协议字段清单生成物: 模块 wire_schema 把生成结果与仓库内
# 生成物逐字节比对, 不一致即失败; 一键更新用 AGENTXX_UPDATE_WIRE_SCHEMA=1
target_compile_definitions(agentxx_test PRIVATE
  AGENTXX_WIRE_SCHEMA_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../schema/wire-schema.json"
  AGENTXX_WIRE_SCHEMA_DOC_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../../docs/zh-cn/design/wire-protocol-fields.md"
)

# 配置键目录生成物: 模块 config_keys 生成并逐字节比对, 一键更新用
# AGENTXX_UPDATE_CONFIG_KEYS=1 (生成后人工 review diff 再提交)
target_compile_definitions(agentxx_test PRIVATE
  AGENTXX_CONFIG_KEYS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../schema/config-keys.json"
  AGENTXX_CONFIG_KEYS_DOC_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../../docs/zh-cn/design/config-keys.md"
)

# agent 源码根目录 (含 lib/client/plugins/test): 少数测试要读源码本身做自检
# (config_keys 扫 config_loader*.cpp 与 config_loader_yaml.h 的键名, boundaries 查分层规则)。
# 不能用 `__FILE__` 推导: 构建脚本打开的 ccache 规范化 (CCACHE_BASEDIR) 会把编译器
# 收到的源文件路径改写成相对路径, `__FILE__` 跟着变成相对路径, 从任意工作目录都
# 推不出源码树。故构建期把绝对路径写成宏传进去 (见 test_framework.h 的 sourceRootDir)
get_filename_component(AGENTXX_TEST_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
target_compile_definitions(agentxx_test PRIVATE
  AGENTXX_TEST_SOURCE_ROOT="${AGENTXX_TEST_SOURCE_ROOT}"
)

# PCH: 只预编译稳定第三方头，加速测试编译 (与 lib 保持一致)
# 第三方头须用 <...> 形式 (见 lib/CMakeLists.txt 说明)
# 注: 真正编译源文件的是下面拆出来的 OBJECT 目标, 所以 PCH 在末尾统一挂到它们上

# ===== 依赖查找 (顺序: 先依赖库的依赖, 再依赖库本体) =====
# 1) 工具库的条件依赖 (io_uring / HyperScan): 工具库导出接口只声明目标名,
#    故先在本机查找出这些目标, 再 find_package 工具库 / agentxx_static
#    (开关与工具库构建时同源, 详见 lib/CMakeLists.txt 同名段落)
find_package(PkgConfig REQUIRED)
if (AGENTXX_LINUX_IO_URING_SUPPORTED)
  # io_uring: cxx_utilxx_base 的 asio 文件异步 I/O 探测引用其符号
  pkg_check_modules(uring REQUIRED IMPORTED_TARGET liburing)
endif ()
if (AGENTXX_ENABLE_HYPERSCAN)
  # HyperScan: cxx_utilxx 的正则实现引用其符号 (hs_runtime 按裸库名随其接口解析)
  pkg_check_modules(hyperscan REQUIRED IMPORTED_TARGET libhs)
endif ()

# 2) 第三方库: 一律用本项目自编译/自带的库 (安装于 AGENTXX_INSTALL_DIR 或
#    BOOST_ROOT, 经 CMAKE_PREFIX_PATH 命中): iconv/ZLIB/SQLite3/CURL/Boost 必须
#    CONFIG 模式 (避免内置 Find* 模块 fallback 到系统库); OpenSSL 为预构建目录
#    (无 config) 故用模块模式, 经 OPENSSL_ROOT_DIR 精确指向
find_package(iconv CONFIG REQUIRED)
find_package(uchardet REQUIRED)
find_package(fmt REQUIRED)
find_package(simdjson REQUIRED)
find_package(ZLIB CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Boost CONFIG REQUIRED)
if (AGENTXX_ENABLE_BOOST_PROCESS)
  find_package(Boost CONFIG REQUIRED COMPONENTS process)
endif()
find_package(yaml-cpp REQUIRED)
find_package(CURL CONFIG REQUIRED)
find_package(SQLite3 CONFIG REQUIRED)
find_package(html2md REQUIRED)
find_package(Glob REQUIRED)
if (AGENTXX_BUILD_CLIENT)
  # 编译 client 源码 (TUI/CLI) 时需其界面库
  find_package(ftxui REQUIRED)
  find_package(markdown-ui REQUIRED)
endif()

# 3) 依赖库本体: 工具库 (config 内含 find_dependency 链) 与 libagentxx
find_package(cxx_utilxx_base REQUIRED)
find_package(cxx_utilxx REQUIRED)
find_package(cxx_pluginxx REQUIRED)
# 插件界面描述层 (组件层解析/容器渲染用例)
find_package(cxx_pluginxx_ui REQUIRED)
find_package(agentxx_static REQUIRED)

target_link_directories(agentxx_test PUBLIC
  "${AGENTXX_INSTALL_DIR}/lib/"
)

target_link_libraries(agentxx_test PRIVATE
  # === neograph vvv 链接顺序是必要的
  neograph_sqlite
  neograph_acp
  neograph_mcp
  neograph_async
  neograph_llm
  neograph_core
  # === neograph ^^^
  yyjson
  # 工具库静态变体: 测试直测其实现 (如 regex/aho_corasick/diff 等模块)
  cxx_utilxx_static
  # 界面描述层静态变体: 组件层解析/降级适配用例直测其实现
  cxx_pluginxx_ui_static
	agentxx_static
)
# 条件依赖显式链接 (目标已在依赖查找段按开关查出; hs_runtime 为 HyperScan
# 运行期库, 按裸库名经 cxx_utilxx 的 link 目录解析)
if (AGENTXX_ENABLE_HYPERSCAN)
  target_link_libraries(agentxx_test PRIVATE
    PkgConfig::hyperscan
    hs_runtime
  )
endif()
if (AGENTXX_LINUX_IO_URING_SUPPORTED)
  target_link_libraries(agentxx_test PRIVATE
    PkgConfig::uring
  )
endif()
if (AGENTXX_BUILD_CLIENT)
  target_link_libraries(agentxx_test PRIVATE ftxui::ftxui markdown::markdown-ui)
  # 供 test.cpp 条件注册依赖 client 的测试模块
  # AGENTXX_TUI_TEST_ACCESS: 打开 TUI 组件头里的测试辅助方法 (正式构建不编入)
  target_compile_definitions(agentxx_test PRIVATE AGENTXX_BUILD_CLIENT=1 AGENTXX_TUI_TEST_ACCESS=1)
endif()

# ===== 加载期 start 失败回滚用例: 测试专用插件动态库 =====
# 仅用于 test_plugins 的"start 全注册后失败 → 主程序回滚"真实 DSO 用例:
# - 源码只用纯 C ABI 头 (plugin_api.h), 不需要链接 libagentxx;
# - 入口符号经 AGENTXX_PLUGIN_EXPORT 导出, 其余符号隐藏;
# - 路径经编译定义传给测试, 运行时直接 dlopen 该文件。
add_library(agentxx_test_start_fail_plugin SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/plugin/dso_plugins/test_start_fail/test_start_fail.cpp"
)
target_include_directories(agentxx_test_start_fail_plugin PRIVATE
  "${AGENTXX_INSTALL_DIR}/include"
)
set_target_properties(agentxx_test_start_fail_plugin PROPERTIES
  PREFIX ""
  OUTPUT_NAME "test_start_fail_plugin"
  CXX_STANDARD 26
  CXX_STANDARD_REQUIRED OFF
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/dso_plugins"
)
if (XX_IS_MSVC_D)
  # MSVC 不自动导出, 入口函数已带 dllexport
else()
  target_compile_options(agentxx_test_start_fail_plugin PRIVATE -fvisibility=hidden)
endif()
target_compile_definitions(agentxx_test PRIVATE
  AGENTXX_TEST_START_FAIL_PLUGIN_PATH="$<TARGET_FILE:agentxx_test_start_fail_plugin>"
)
add_dependencies(agentxx_test agentxx_test_start_fail_plugin)

# ===== 客户端加载期 start 失败回滚用例: 客户端测试专用插件动态库 =====
# 仅用于 test_client_plugins 的"UI 全注册后失败 → 主程序回滚"真实 DSO 用例:
# - 源码只用纯 C ABI 头 (client_plugin_api.h), 不需要链接 libagentxx;
# - 入口符号经 AGENTXX_PLUGIN_EXPORT 导出, 其余符号隐藏;
# - 行为受环境变量 AGENTXX_TEST_CLIENT_START_OK 控制 (测试内先失败后成功)。
add_library(agentxx_test_client_start_fail_plugin SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/plugin/dso_plugins/test_client_start_fail/test_client_start_fail.cpp"
)
target_include_directories(agentxx_test_client_start_fail_plugin PRIVATE
  "${AGENTXX_INSTALL_DIR}/include"
)
set_target_properties(agentxx_test_client_start_fail_plugin PROPERTIES
  PREFIX ""
  OUTPUT_NAME "test_client_start_fail_plugin"
  CXX_STANDARD 26
  CXX_STANDARD_REQUIRED OFF
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/dso_plugins"
)
if (XX_IS_MSVC_D)
  # MSVC 不自动导出, 入口函数已带 dllexport
else()
  target_compile_options(agentxx_test_client_start_fail_plugin PRIVATE -fvisibility=hidden)
endif()
target_compile_definitions(agentxx_test PRIVATE
  AGENTXX_TEST_CLIENT_START_FAIL_PLUGIN_PATH="$<TARGET_FILE:agentxx_test_client_start_fail_plugin>"
)
add_dependencies(agentxx_test agentxx_test_client_start_fail_plugin)

if (XX_IS_MSVC_D)
	target_compile_options(agentxx_test PRIVATE 
		"/bigobj"
	)
	target_compile_definitions(agentxx_test PRIVATE
		strdup=_strdup
		strcasecmp=_stricmp
		strncasecmp=_strnicmp
	)
endif ()
# ===== 运行期动态库搜索路径: 优先从可执行文件所在目录搜索 =====
# release 分发会把 libstdc++.so.6 / libgcc_s.so.1 等运行库复制到 exec (与
# agentxx_test 同目录), 不带该搜索项时加载器不会看自身目录, 目标机器上的旧版
# 系统 libstdc++ 会被优先加载 (详见 cmake/agentxx_runtime_search_path.cmake)
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/agentxx_runtime_search_path.cmake")
agentxx_set_own_dir_rpath(agentxx_test)

# ===== 内存分配器: mimalloc (见 cmake/agentxx_mimalloc.cmake) =====
# 静态链接 (默认) 时分配器并入 agentxx_test; 动态链接时额外把分配器动态库
# 装到 exec 目录 (与产物同目录, 随产物分发)
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/agentxx_mimalloc.cmake")
agentxx_mimalloc_attach(agentxx_test)

# ===== 测试源文件拆成多个 OBJECT 目标并行编译 =====
# - VS 生成器只在工程之间并行, 单个 .vcxproj 内的编译是串行的 (150+ 个 TU 串行
#   构建实测要 25 分钟); GCC/Clang 的 -j 本身就按文件并行, 不拆
# - 编译/链接要求用生成器表达式从 agentxx_test 上拷, 所以本段放在文件末尾
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/agentxx_split_sources.cmake")
agentxx_split_object_sources(
  agentxx_test 8 _agentxx_test_obj_targets _agentxx_test_obj_files ${agentxx_test_SOURCES})
target_sources(agentxx_test PRIVATE ${_agentxx_test_obj_files})
agentxx_inherit_usage_requirements(agentxx_test ${_agentxx_test_obj_targets})
if (AGENTXX_ENABLE_PCH)
  agentxx_pch_headers(_agentxx_test_pch_headers)
  agentxx_apply_pch("${_agentxx_test_pch_headers}" ${_agentxx_test_obj_targets})
endif()

install(TARGETS agentxx_test DESTINATION "${AGENTXX_EXEC_INSTALL_PREFIX}")
