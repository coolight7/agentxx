# agentxx_paddle_ocr —— PaddleOCR 文字识别插件
# - 默认: 独立动态库 (SHARED)
# - 内置模式: 源文件编译为 OBJECT 库合并进 libagentxx
# - 推理运行时: ONNX Runtime 动态库 (运行期按路径加载, 不链接导入库)
set(PLUGIN_NAME agentxx_paddle_ocr)

# ===== 平台支持判定 =====
# ONNX Runtime 与 llama-server 只在桌面平台验证; 移动端没有对应运行时
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/plugin_platform_support.cmake")
agentxx_plugin_platform_gate(${PLUGIN_NAME} _AGENTXX_PLATFORM_OK windows linux macos)
if (NOT _AGENTXX_PLATFORM_OK)
  return()
endif ()

set(_OCR_CORE_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/ocr_config.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/ocr_layout.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/ocr_service.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/image_io.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/http_util.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/onnx_engine.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/ppocr_engine.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/vl_client.cpp
)
set(_OCR_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr.cpp
  ${_OCR_CORE_SOURCES}
)

set(_OCR_INCLUDES
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/onnxruntime"
  "${AGENTXX_LIB_INCLUDE_DIR}"
  "${AGENTXX_INSTALL_DIR}/include/"
)

# ===== ONNX Runtime 运行库 =====
# 只复制动态库 (插件运行期 LoadLibrary/dlopen), 不链接导入库。
# 目录可用 -DAGENTXX_PADDLE_OCR_ORT_DIR=<dir> 覆盖; 解压 ONNX Runtime 时
# 取 runtimes/win-x64/native/onnxruntime.dll (Windows)。
set(AGENTXX_PADDLE_OCR_ORT_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../resource/libs/onnxruntime"
    CACHE PATH "Directory that contains the ONNX Runtime shared library")
if (WIN32)
  set(_ORT_LIBRARY "${AGENTXX_PADDLE_OCR_ORT_DIR}/onnxruntime.dll")
elseif (APPLE)
  set(_ORT_LIBRARY "${AGENTXX_PADDLE_OCR_ORT_DIR}/libonnxruntime.dylib")
else ()
  set(_ORT_LIBRARY "${AGENTXX_PADDLE_OCR_ORT_DIR}/libonnxruntime.so")
endif ()

if (_AGENTXX_ADD_AS_BUILTIN)
  # ===== 内置合并编译分支 =====
  set(_target abp_${PLUGIN_NAME})
  add_library(${_target} OBJECT ${_OCR_SOURCES})
  target_compile_definitions(${_target} PRIVATE
    "AGENTXX_PLUGIN_BUILTIN=1"
    "agentxx_agent_plugin_create=agentxx_plugin_agent_builtin_create_${PLUGIN_NAME}"
    "agentxx_agent_plugin_get_info=agentxx_plugin_agent_builtin_get_info_${PLUGIN_NAME}"
    "agentxx_agent_plugin_destroy=agentxx_plugin_agent_builtin_destroy_${PLUGIN_NAME}"
    "agentxx_agent_plugin_stop=agentxx_plugin_agent_builtin_stop_${PLUGIN_NAME}"
    "agentxx_agent_plugin_mount=agentxx_plugin_agent_builtin_mount_${PLUGIN_NAME}"
    "agentxx_agent_plugin_unmount=agentxx_plugin_agent_builtin_unmount_${PLUGIN_NAME}"
  )
  target_include_directories(${_target} PRIVATE ${_OCR_INCLUDES})
  target_link_libraries(${_target} PRIVATE cxx_utilxx_base_static ${CMAKE_DL_LIBS})
  set_target_properties(${_target} PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED OFF
  )
  set(AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS "${AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS}" "${_target}" PARENT_SCOPE)
  list(APPEND AGENTXX_BUILTIN_PLUGIN_NAMES ${PLUGIN_NAME})
  set(AGENTXX_BUILTIN_PLUGIN_NAMES "${AGENTXX_BUILTIN_PLUGIN_NAMES}" PARENT_SCOPE)

  set(_res "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/plugin.yaml")
  add_custom_target(${PLUGIN_NAME}_builtin_resources ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${CMAKE_CURRENT_SOURCE_DIR}/plugin.yaml" "${_res}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/plugin.yaml"
    COMMENT "Copy ${PLUGIN_NAME} plugin resource (builtin mode)")
  # 内置模式没有插件目录: ONNX Runtime 放在可执行文件旁
  if (EXISTS "${_ORT_LIBRARY}")
    add_custom_target(${PLUGIN_NAME}_builtin_runtime ALL
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${_ORT_LIBRARY}" "${AGENTXX_EXEC_INSTALL_PREFIX}/"
      DEPENDS "${_ORT_LIBRARY}"
      COMMENT "Copy ONNX Runtime next to the executable (builtin mode)")
  else ()
    message(STATUS "[${PLUGIN_NAME}] ONNX Runtime not found at ${_ORT_LIBRARY}; "
                   "copy it next to the executable before using the plugin")
  endif ()
  return()
endif()

# ===== 独立动态库编译 (默认) =====
add_library(${PLUGIN_NAME} SHARED ${_OCR_SOURCES})

if (NOT TARGET cxx_utilxx_base_static)
  find_package(cxx_utilxx_base REQUIRED)
endif ()

target_include_directories(${PLUGIN_NAME} PRIVATE ${_OCR_INCLUDES})
target_link_directories(${PLUGIN_NAME} PRIVATE "${AGENTXX_INSTALL_DIR}/lib/")
target_link_libraries(${PLUGIN_NAME} PRIVATE cxx_utilxx_base_static ${CMAKE_DL_LIBS})

set_target_properties(${PLUGIN_NAME} PROPERTIES
  PREFIX "lib"
  CXX_STANDARD 26
  CXX_STANDARD_REQUIRED OFF
  RUNTIME_OUTPUT_DIRECTORY "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
  LIBRARY_OUTPUT_DIRECTORY "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
)
foreach(_config DEBUG RELEASE MINSIZEREL RELWITHDEBINFO)
  set_target_properties(${PLUGIN_NAME} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_${_config} "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
    LIBRARY_OUTPUT_DIRECTORY_${_config} "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
  )
endforeach()

add_custom_command(TARGET ${PLUGIN_NAME} POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/plugin.yaml"
    "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/plugin.yaml"
  COMMENT "Copy ${PLUGIN_NAME} plugin resources")

if (EXISTS "${_ORT_LIBRARY}")
  add_custom_command(TARGET ${PLUGIN_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_ORT_LIBRARY}" "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
    COMMENT "Copy ONNX Runtime next to ${PLUGIN_NAME}")
else ()
  message(STATUS "[${PLUGIN_NAME}] ONNX Runtime not found at ${_ORT_LIBRARY}; "
                 "the plugin will look for it in the plugin directory and PATH")
endif ()

# ===== 开发自检程序 (不参与 ALL, 用 --target agentxx_paddle_ocr_selftest 构建) =====
add_executable(agentxx_paddle_ocr_selftest EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_SOURCE_DIR}/selftest.cpp
  ${_OCR_CORE_SOURCES}
)
target_include_directories(agentxx_paddle_ocr_selftest PRIVATE ${_OCR_INCLUDES})
target_link_libraries(agentxx_paddle_ocr_selftest PRIVATE cxx_utilxx_base_static ${CMAKE_DL_LIBS})
set_target_properties(agentxx_paddle_ocr_selftest PROPERTIES
  CXX_STANDARD 26
  CXX_STANDARD_REQUIRED OFF
  RUNTIME_OUTPUT_DIRECTORY "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
)
foreach(_config DEBUG RELEASE MINSIZEREL RELWITHDEBINFO)
  set_target_properties(agentxx_paddle_ocr_selftest PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_${_config} "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
  )
endforeach()
