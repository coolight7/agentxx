# agentxx_execute_command —— 命令执行工具插件 (bash / windows)
# - 默认: 独立动态库 (MODULE), 仅依赖纯 C ABI 头 + cxx_utilxx_base_static + asio/boost.process
# - 内置模式:
#   源文件编译为 OBJECT 库合并进 libagentxx
set(PLUGIN_NAME agentxx_execute_command)

# ===== 平台支持判定 =====
# Linux/Windows/macOS 有真实实现 (macOS 仅 bash); Android 复用 Linux 分支
# (bash 可用); 平台支持情况说明见 docs/zh-cn/design/plugins.md §14
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/plugin_platform_support.cmake")
agentxx_plugin_platform_gate(${PLUGIN_NAME} _AGENTXX_PLATFORM_OK windows linux android macos)
if (NOT _AGENTXX_PLATFORM_OK)
  return()
endif ()

# 提示词文本资源: prompts/*.txt 在配置阶段生成头文件 (两个分支共用)
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/agentxx_embed_text_header.cmake")
set(_EXEC_COMMAND_PROMPT_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_prompts")
agentxx_embed_text_header(
  "${CMAKE_CURRENT_SOURCE_DIR}/prompts"
  "execute_command_prompts.g.h"
  "${_EXEC_COMMAND_PROMPT_INCLUDE_DIR}"
  "agentxx_execmd_plugin::prompts"
)

if (_AGENTXX_ADD_AS_BUILTIN)
  # ===== 内置合并编译分支 =====
  set(_target abp_${PLUGIN_NAME})
  add_library(${_target} OBJECT
    ${CMAKE_CURRENT_SOURCE_DIR}/agentxx_execute_command.cpp
  )
  find_package(Boost CONFIG REQUIRED COMPONENTS process)
  target_compile_definitions(${_target} PRIVATE
    "AGENTXX_PLUGIN_BUILTIN=1"
    "agentxx_agent_plugin_create=agentxx_plugin_agent_builtin_create_${PLUGIN_NAME}"
    "agentxx_agent_plugin_get_info=agentxx_plugin_agent_builtin_get_info_${PLUGIN_NAME}"
    "agentxx_agent_plugin_destroy=agentxx_plugin_agent_builtin_destroy_${PLUGIN_NAME}"
    "agentxx_agent_plugin_stop=agentxx_plugin_agent_builtin_stop_${PLUGIN_NAME}"
    "agentxx_agent_plugin_mount=agentxx_plugin_agent_builtin_mount_${PLUGIN_NAME}"
    "agentxx_agent_plugin_unmount=agentxx_plugin_agent_builtin_unmount_${PLUGIN_NAME}"
    "agentxx_client_plugin_create=agentxx_plugin_client_builtin_create_${PLUGIN_NAME}"
    "agentxx_client_plugin_get_info=agentxx_plugin_client_builtin_get_info_${PLUGIN_NAME}"
    "agentxx_client_plugin_destroy=agentxx_plugin_client_builtin_destroy_${PLUGIN_NAME}"
    "agentxx_client_plugin_stop=agentxx_plugin_client_builtin_stop_${PLUGIN_NAME}"
  )
  target_include_directories(${_target} PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"          # agentxx_execmd_plugin.h / execute_command_impl.h
    "${AGENTXX_LIB_INCLUDE_DIR}"           # agentxx/plugin/plugin_api.h
    "${AGENTXX_INSTALL_DIR}/include"       # cxx_utilxx_base_static (Json/JsonView)
    "${_EXEC_COMMAND_PROMPT_INCLUDE_DIR}"  # 生成的提示词资源头 (prompts/*.txt)
  )
  target_include_directories(${_target} SYSTEM PRIVATE
    "${Boost_INCLUDE_DIRS}"
    "${Boost_INCLUDE_DIRS}/boost/"
  )
  target_link_libraries(${_target} PRIVATE cxx_utilxx_base_static Boost::process)
  # 补链项用 imported target 文件路径而非裸库名 boost_process: 裸名经 -L
  # 解析可能命中动态库 (.so) 引入动态依赖; 生成器表达式取 Boost::process
  # 的静态归档绝对路径 (与独立分支 target_link_libraries(Boost::process)
  # 展开一致)
  set(AGENTXX_BUILTIN_PLUGIN_LINK_LIBS
    "${AGENTXX_BUILTIN_PLUGIN_LINK_LIBS}" "$<TARGET_FILE:Boost::process>" PARENT_SCOPE)
  if (XX_IS_WIN_D)
    set(AGENTXX_BUILTIN_PLUGIN_LINK_LIBS
      "${AGENTXX_BUILTIN_PLUGIN_LINK_LIBS}" ws2_32 mswsock bcrypt PARENT_SCOPE)
  endif()
  set_target_properties(${_target} PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED OFF
  )
  set(AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS "${AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS}" "${_target}" PARENT_SCOPE)
  list(APPEND AGENTXX_BUILTIN_PLUGIN_NAMES ${PLUGIN_NAME})
  set(AGENTXX_BUILTIN_PLUGIN_NAMES "${AGENTXX_BUILTIN_PLUGIN_NAMES}" PARENT_SCOPE)
  set(_res "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/plugin.yaml")
  # 资源拷贝 (自包含 ALL 目标: 跨目录 OUTPUT 不进构建图, 见 plugins.md;
  # ALL 保证随 libagentxx 构建执行; 仅内置合并分支存在本目标)
  add_custom_target(${PLUGIN_NAME}_builtin_resources ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${CMAKE_CURRENT_SOURCE_DIR}/plugin.yaml" "${_res}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/plugin.yaml"
    COMMENT "Copy ${PLUGIN_NAME} plugin resource (builtin mode)")
  return()
endif()

# ===== 独立动态库编译 (默认) =====
add_library(${PLUGIN_NAME} SHARED
  agentxx_execute_command.cpp
)

# ===== 依赖查找与链接 (顺序: 先依赖库的依赖, 再依赖库本体) =====
# 工具库条件依赖 (io_uring / hyperscan) 由 plugins/CMakeLists.txt 统一查找;
# 本处只导入依赖库本体, 随后按 imported target / 裸库名链接
if (NOT TARGET cxx_utilxx_base_static)
  # 内置合并编译时 util 目标随 libagentxx 已存在 (且 install 目录尚未生成
  # config), 仅独立构建本插件时经安装 config 导入
  find_package(cxx_utilxx_base REQUIRED)
endif()

target_include_directories(${PLUGIN_NAME} PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"          # agentxx_execmd_plugin.h / execute_command_impl.h
  "${AGENTXX_LIB_INCLUDE_DIR}"           # agentxx/plugin/plugin_api.h
  "${AGENTXX_INSTALL_DIR}/include/"      # cxx_utilxx_base_static (Json/JsonView)
  "${_EXEC_COMMAND_PROMPT_INCLUDE_DIR}"  # 生成的提示词资源头 (prompts/*.txt)
)

find_package(Boost CONFIG REQUIRED COMPONENTS process)
target_include_directories(${PLUGIN_NAME} SYSTEM PRIVATE
  "${Boost_INCLUDE_DIRS}"
  "${Boost_INCLUDE_DIRS}/boost/"
)

# 裸库名依赖 (如 hs_runtime) 的解析目录: 与 cxx_utilxx* 导出接口的 link 目录一致
target_link_directories(${PLUGIN_NAME} PRIVATE
  "${AGENTXX_INSTALL_DIR}/lib/"
)

target_link_libraries(${PLUGIN_NAME} PRIVATE
  cxx_utilxx_base_static
)
# Boost::process imported target —— 自动携带传递系统库 (ws2_32/bcrypt/
# advapi32/ntdll/shell32/user32/synchronization) 与 BOOST_ALL_NO_LIB 宏
# (禁用 MSVC 自动链接), 无需再手动补链
if (XX_IS_WIN_D)
  # mswsock 为 asio AcceptEx 等扩展所需 (boost.process 传递依赖之外)
  target_link_libraries(${PLUGIN_NAME} PRIVATE Boost::process mswsock)
else()
  target_link_libraries(${PLUGIN_NAME} PRIVATE Boost::process)
endif()
set_target_properties(${PLUGIN_NAME} PROPERTIES
  PREFIX "lib"
  CXX_STANDARD 26
  CXX_STANDARD_REQUIRED OFF
  RUNTIME_OUTPUT_DIRECTORY "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
  LIBRARY_OUTPUT_DIRECTORY "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
)
foreach(config DEBUG RELEASE MINSIZEREL RELWITHDEBINFO)
  set_target_properties(${PLUGIN_NAME} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_${config} "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
    LIBRARY_OUTPUT_DIRECTORY_${config} "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
  )
endforeach()
add_custom_command(TARGET ${PLUGIN_NAME} POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/plugin.yaml"
    "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/plugin.yaml"
  COMMENT "Copy ${PLUGIN_NAME} plugin resources to ${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}"
)
