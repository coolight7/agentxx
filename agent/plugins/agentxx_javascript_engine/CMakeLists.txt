# JS 解释器插件 (agentxx_javascript_engine)
# - 默认: 独立动态库, 链接 QuickJS (quickjs_repo install 的 libqjs.a)
# - 内置模式: 源文件编译为 OBJECT 库合并进
#   libagentxx, quickjs 库由 libagentxx 一并链接 (顶层 superbuild 会先构建
#   quickjs_repo)
set(PLUGIN_NAME agentxx_javascript_engine)

# quickjs 依赖查找 (两种模式共用; quickjs-ng 的库目标名为 qjs → libqjs.a)
find_library(QUICKJS_LIBRARY qjs
  PATHS "${AGENTXX_INSTALL_DIR}/lib"
  NO_DEFAULT_PATH
)
find_path(QUICKJS_INCLUDE_DIR quickjs.h
  PATHS "${AGENTXX_INSTALL_DIR}/include"
  NO_DEFAULT_PATH
)
if (NOT QUICKJS_LIBRARY OR NOT QUICKJS_INCLUDE_DIR)
  message(FATAL_ERROR
    "[agentxx_plugins] QuickJS not found in ${AGENTXX_INSTALL_DIR} "
    "(need libqjs.a + quickjs.h). Build agentxx (quickjs_repo) first, "
    "or pass -DAGENTXX_INSTALL_DIR=<path>")
endif()

# ===== 依赖查找与链接 (顺序: 先依赖库的依赖, 再依赖库本体) =====
# 工具库条件依赖 (io_uring / hyperscan) 由 plugins/CMakeLists.txt 统一查找;
# 本处只导入依赖库本体, 随后按 imported target / 裸库名链接
if (NOT TARGET cxx_utilxx_base_static)
  # 内置合并编译时 util 目标随 libagentxx 已存在 (且 install 目录尚未生成
  # config), 仅独立构建本插件时经安装 config 导入
  find_package(cxx_utilxx_base REQUIRED)
endif()

if (_AGENTXX_ADD_AS_BUILTIN)
  # ===== 内置合并编译分支 =====
  set(_target abp_${PLUGIN_NAME})
  add_library(${_target} OBJECT
    ${CMAKE_CURRENT_SOURCE_DIR}/js_value_util.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/js_engine_runtime.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/js_engine_capability.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/js_engine_agent_bridge.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/js_engine_net_bridge.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/js_engine_client_bridge.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/js_engine_callbacks.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/js_engine_entry.cpp
  )
  target_compile_definitions(${_target} PRIVATE
    "AGENTXX_PLUGIN_BUILTIN=1"
    "agentxx_agent_plugin_create=agentxx_plugin_agent_builtin_create_${PLUGIN_NAME}"
    "agentxx_agent_plugin_get_info=agentxx_plugin_agent_builtin_get_info_${PLUGIN_NAME}"
    "agentxx_agent_plugin_destroy=agentxx_plugin_agent_builtin_destroy_${PLUGIN_NAME}"
    "agentxx_agent_plugin_stop=agentxx_plugin_agent_builtin_stop_${PLUGIN_NAME}"
    "agentxx_agent_plugin_mount=agentxx_plugin_agent_builtin_mount_${PLUGIN_NAME}"
    "agentxx_agent_plugin_unmount=agentxx_plugin_agent_builtin_unmount_${PLUGIN_NAME}"
  )
  target_include_directories(${_target} PRIVATE
    "${AGENTXX_LIB_INCLUDE_DIR}"
    "${QUICKJS_INCLUDE_DIR}"
  )
  # 复用 cxx_utilxx_base_static 工具库 (libagentxx 已链接本库; 此处经 PRIVATE 链接仅
  # 传递编译宏/头路径: util 头文件依赖 XX_IS_* 宏与 include 路径)
  target_link_libraries(${_target} PRIVATE cxx_utilxx_base_static)
  set_target_properties(${_target} PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED OFF
  )
  set(AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS "${AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS}" "${_target}" PARENT_SCOPE)
  # 登记进内置插件清单 (子目录自登记: 平台不支持时本文件开头已提前 return,
  # 不会误登记; 原由父目录 plugins/CMakeLists.txt 无条件追加, 现统一走此通道)
  list(APPEND AGENTXX_BUILTIN_PLUGIN_NAMES ${PLUGIN_NAME})
  set(AGENTXX_BUILTIN_PLUGIN_NAMES "${AGENTXX_BUILTIN_PLUGIN_NAMES}" PARENT_SCOPE)
  set(AGENTXX_BUILTIN_PLUGIN_LINK_LIBS "${AGENTXX_BUILTIN_PLUGIN_LINK_LIBS}" "${QUICKJS_LIBRARY}" PARENT_SCOPE)
  # 资源: plugin.yaml (运行期目录配置推导 depends/入口)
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
# - 加载后可运行 type: js 脚本插件
# - 仅当 AGENTXX_ENABLE_PLUGIN_JS 时由 plugins/CMakeLists.txt 添加本子目录
add_library(${PLUGIN_NAME} SHARED
  js_value_util.cpp
  js_engine_runtime.cpp
  js_engine_capability.cpp
  js_engine_agent_bridge.cpp
  js_engine_net_bridge.cpp
  js_engine_client_bridge.cpp
  js_engine_callbacks.cpp
  js_engine_entry.cpp
)
target_include_directories(${PLUGIN_NAME} PRIVATE
  "${AGENTXX_LIB_INCLUDE_DIR}"
  "${QUICKJS_INCLUDE_DIR}"
)
target_link_libraries(${PLUGIN_NAME} PRIVATE
  cxx_utilxx_base_static
  "${QUICKJS_LIBRARY}"
)
set_target_properties(${PLUGIN_NAME} PROPERTIES
  PREFIX "lib"
  CXX_STANDARD 26
  CXX_STANDARD_REQUIRED OFF
  RUNTIME_OUTPUT_DIRECTORY "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
  LIBRARY_OUTPUT_DIRECTORY "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
)
foreach(config DEBUG RELEASE MINSIZEREL RELWITHDEBINFO)
  # 统一复制到 exec 目录时直接将 动态库文件 放到 插件目录下，否则可能会放到 `exec/plugins/agentxx_xxx_plugin/Debug/libxxx.dll`
  # 修正后统一放到 `exec/plugins/plugin_xxx/libxxx.dll`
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
