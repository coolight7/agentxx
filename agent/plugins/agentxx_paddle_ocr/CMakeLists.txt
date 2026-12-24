# agentxx_paddle_ocr —— PaddleOCR 文字识别插件
# - 默认: 独立动态库 (SHARED)
# - 内置模式: 源文件编译为 OBJECT 库合并进 libagentxx
# - 推理运行时: ONNX Runtime 动态库 (官方发布形态), 构建链接导入库, 运行期把
#   onnxruntime.dll 放在主程序目录; 静态库分支保留, 放好静态库就自动改链静态库
set(PLUGIN_NAME agentxx_paddle_ocr)

# ===== 平台支持判定 =====
# 五个平台共用同一份源码与插件参数: 模型档位与路径全部由配置决定, 不按平台区分
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/plugin_platform_support.cmake")
agentxx_plugin_platform_gate(${PLUGIN_NAME} _AGENTXX_PLATFORM_OK windows linux macos android ios)
if (NOT _AGENTXX_PLATFORM_OK)
  return()
endif ()

# ===== ONNX Runtime =====
# 目录布局 (resource/libs/onnxruntime):
#   include/                              头文件
#   onnxruntime.dll / .lib / .so          动态库与导入库 (当前使用的形态)
#   static/<平台>-<架构>/libonnxruntime.a  静态库 (可选, 从源码自己编)
set(AGENTXX_PADDLE_OCR_ORT_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../resource/libs/onnxruntime"
    CACHE PATH "ONNX Runtime 目录: include/ 头文件, static/<平台>-<架构>/ 静态库")
set(AGENTXX_PADDLE_OCR_ORT_STATIC_LIB
    ""
    CACHE FILEPATH "显式指定 ONNX Runtime 静态库; 留空时在 ORT 目录里按平台查找")
set(AGENTXX_PADDLE_OCR_ORT_EXTRA_LIBS
    ""
    CACHE STRING "静态链接时追加的库 (例如厂商运行时), 用分号分隔")
set(AGENTXX_PADDLE_OCR_REQUIRE_STATIC
    OFF
    CACHE BOOL "为 ON 时找不到静态库就跳过本插件")

# 平台-架构标签: 静态库放在 static/<标签>/ 下
set(_ORT_ARCH "${CMAKE_SYSTEM_PROCESSOR}")
if (XX_IS_ANDROID_D AND CMAKE_ANDROID_ARCH_ABI)
  if (CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
    set(_ORT_ARCH "arm64")
  elseif (CMAKE_ANDROID_ARCH_ABI STREQUAL "armeabi-v7a")
    set(_ORT_ARCH "armv7")
  else ()
    set(_ORT_ARCH "${CMAKE_ANDROID_ARCH_ABI}")
  endif ()
elseif (APPLE AND CMAKE_OSX_ARCHITECTURES)
  list(GET CMAKE_OSX_ARCHITECTURES 0 _ORT_ARCH)
endif ()
string(TOLOWER "${_ORT_ARCH}" _ORT_ARCH)
if (_ORT_ARCH STREQUAL "amd64" OR _ORT_ARCH STREQUAL "x86_64")
  set(_ORT_ARCH "x64")
elseif (_ORT_ARCH STREQUAL "arm64ec")
  set(_ORT_ARCH "arm64")
endif ()

if (XX_IS_WIN_D)
  set(_ORT_PLATFORM "win")
elseif (XX_IS_ANDROID_D)
  set(_ORT_PLATFORM "android")
elseif (XX_IS_IOS_D)
  set(_ORT_PLATFORM "ios")
elseif (XX_IS_MACOS_D)
  set(_ORT_PLATFORM "macos")
else ()
  set(_ORT_PLATFORM "linux")
endif ()
set(_ORT_TAG "${_ORT_PLATFORM}-${_ORT_ARCH}")

if (XX_IS_WIN_D)
  set(_ORT_STATIC_NAMES "onnxruntime.lib")
else ()
  set(_ORT_STATIC_NAMES "libonnxruntime.a" "onnxruntime.a")
endif ()

set(_ORT_LINK "")
set(_ORT_LINK_IS_STATIC OFF)
set(_ORT_SHARED_RUNTIME "")

if (AGENTXX_PADDLE_OCR_ORT_STATIC_LIB)
  if (NOT EXISTS "${AGENTXX_PADDLE_OCR_ORT_STATIC_LIB}")
    message(FATAL_ERROR "[${PLUGIN_NAME}] AGENTXX_PADDLE_OCR_ORT_STATIC_LIB not found: "
                        "${AGENTXX_PADDLE_OCR_ORT_STATIC_LIB}")
  endif ()
  set(_ORT_LINK "${AGENTXX_PADDLE_OCR_ORT_STATIC_LIB}")
  set(_ORT_LINK_IS_STATIC ON)
else ()
  foreach (_dir IN ITEMS "${AGENTXX_PADDLE_OCR_ORT_DIR}/static/${_ORT_TAG}"
    "${AGENTXX_PADDLE_OCR_ORT_DIR}/static")
    if (_ORT_LINK)
      break()
    endif ()
    foreach (_name IN LISTS _ORT_STATIC_NAMES)
      if (EXISTS "${_dir}/${_name}")
        set(_ORT_LINK "${_dir}/${_name}")
        set(_ORT_LINK_IS_STATIC ON)
        break()
      endif ()
    endforeach ()
  endforeach ()
endif ()

if (NOT _ORT_LINK)
  # 移动端不加载第三方动态库: 没有静态库就直接跳过, 不退回动态链接
  if (XX_IS_ANDROID_D OR XX_IS_IOS_D OR AGENTXX_PADDLE_OCR_REQUIRE_STATIC)
    message(STATUS "[${PLUGIN_NAME}] static ONNX Runtime not found under "
                   "${AGENTXX_PADDLE_OCR_ORT_DIR}/static/${_ORT_TAG}; plugin skipped")
    return()
  endif ()
  if (XX_IS_WIN_D)
    set(_ORT_LINK "${AGENTXX_PADDLE_OCR_ORT_DIR}/onnxruntime.lib")
    set(_ORT_SHARED_RUNTIME "${AGENTXX_PADDLE_OCR_ORT_DIR}/onnxruntime.dll")
  elseif (APPLE)
    set(_ORT_LINK "${AGENTXX_PADDLE_OCR_ORT_DIR}/libonnxruntime.dylib")
    set(_ORT_SHARED_RUNTIME "${_ORT_LINK}")
  else ()
    set(_ORT_LINK "${AGENTXX_PADDLE_OCR_ORT_DIR}/libonnxruntime.so")
    set(_ORT_SHARED_RUNTIME "${_ORT_LINK}")
  endif ()
  if (NOT EXISTS "${_ORT_LINK}")
    message(STATUS "[${PLUGIN_NAME}] ONNX Runtime not found under "
                   "${AGENTXX_PADDLE_OCR_ORT_DIR}; plugin skipped "
                   "(put a static library into static/${_ORT_TAG}/)")
    return()
  endif ()
  message(STATUS "[${PLUGIN_NAME}] linking shared ONNX Runtime; the plugin needs "
                 "${_ORT_SHARED_RUNTIME} next to the executable (a static library under "
                 "static/${_ORT_TAG}/ would be linked instead)")
else ()
  message(STATUS "[${PLUGIN_NAME}] linking static ONNX Runtime: ${_ORT_LINK}")
endif ()

# ===== 依赖 =====
# yaml-cpp: 解析模型自带的 inference.yml (项目已有的静态依赖)
find_package(yaml-cpp REQUIRED)

# 链接 ONNX Runtime 及其在目标平台上需要的系统库
function(agentxx_paddle_ocr_link_runtime target)
  target_link_libraries(${target} PRIVATE "${_ORT_LINK}" ${CMAKE_DL_LIBS})
  if (NOT _ORT_LINK_IS_STATIC)
    return()
  endif ()
  if (XX_IS_WIN_D)
    target_link_libraries(${target} PRIVATE
      advapi32 shell32 ole32 ws2_32 dbghelp shlwapi userenv crypt32)
  elseif (XX_IS_ANDROID_D)
    target_link_libraries(${target} PRIVATE log android)
  elseif (XX_IS_IOS_D OR XX_IS_MACOS_D)
    target_link_libraries(${target} PRIVATE
      "-framework Foundation" "-framework CoreFoundation"
      "-framework CoreML" "-framework Accelerate")
  else ()
    target_link_libraries(${target} PRIVATE pthread m)
  endif ()
  if (AGENTXX_PADDLE_OCR_ORT_EXTRA_LIBS)
    target_link_libraries(${target} PRIVATE ${AGENTXX_PADDLE_OCR_ORT_EXTRA_LIBS})
  endif ()
endfunction()

# 纯逻辑源文件 (ocr_layout / ocr_config / image_io / model_yaml / table_codec) 在
# plugins/CMakeLists.txt 里编成 agentxx_paddle_ocr_logic; 这里只列依赖 ONNX Runtime
# 的核与引擎实现.
set(_OCR_CORE_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/ocr_service.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/ocr_worker.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/image_ops.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/layout_engine.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/onnx_runtime.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/orient_engine.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/ppocr_engine.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/table_engine.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/unwarp_engine.cpp
)
set(_OCR_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/agentxx_paddle_ocr.cpp
  ${_OCR_CORE_SOURCES}
)

set(_OCR_INCLUDES
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/onnxruntime"
  "${AGENTXX_PADDLE_OCR_ORT_DIR}/include"
  "${AGENTXX_LIB_INCLUDE_DIR}"
  "${AGENTXX_INSTALL_DIR}/include/"
)

# 动态链接时把运行库放到主程序目录: 插件加载器用的是普通 LoadLibraryW, 依赖库按
# "可执行文件目录 → 系统目录 → PATH" 的顺序查找, 插件目录不在其中
function(agentxx_paddle_ocr_copy_runtime target)
  if (NOT _ORT_SHARED_RUNTIME OR NOT EXISTS "${_ORT_SHARED_RUNTIME}")
    return()
  endif ()
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_ORT_SHARED_RUNTIME}" "${AGENTXX_EXEC_INSTALL_PREFIX}/"
    COMMENT "Copy ONNX Runtime next to the executable")
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_ORT_SHARED_RUNTIME}" "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
    COMMENT "Copy ONNX Runtime next to ${PLUGIN_NAME}")
endfunction()

if (_AGENTXX_ADD_AS_BUILTIN)
  # ===== 内置合并编译分支 =====
  set(_target abp_${PLUGIN_NAME})
  add_library(${_target} OBJECT ${_OCR_SOURCES} ${AGENTXX_PADDLE_OCR_LOGIC_SOURCES})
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
  target_link_libraries(${_target} PRIVATE cxx_utilxx_base_static yaml-cpp::yaml-cpp)
  agentxx_paddle_ocr_link_runtime(${_target})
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
  return()
endif ()

# ===== 独立动态库编译 (默认) =====
add_library(${PLUGIN_NAME} SHARED ${_OCR_SOURCES})

if (NOT TARGET cxx_utilxx_base_static)
  find_package(cxx_utilxx_base REQUIRED)
endif ()

target_include_directories(${PLUGIN_NAME} PRIVATE ${_OCR_INCLUDES})
target_link_libraries(${PLUGIN_NAME} PRIVATE agentxx_paddle_ocr_logic cxx_utilxx_base_static yaml-cpp::yaml-cpp)
agentxx_paddle_ocr_link_runtime(${PLUGIN_NAME})
target_link_directories(${PLUGIN_NAME} PRIVATE "${AGENTXX_INSTALL_DIR}/lib/")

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

agentxx_paddle_ocr_copy_runtime(${PLUGIN_NAME})

# ===== 开发自检程序 (不参与 ALL, 用 --target agentxx_paddle_ocr_selftest 构建) =====
add_executable(agentxx_paddle_ocr_selftest EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_SOURCE_DIR}/selftest.cpp
  ${_OCR_CORE_SOURCES}
)
target_include_directories(agentxx_paddle_ocr_selftest PRIVATE ${_OCR_INCLUDES})
target_link_libraries(agentxx_paddle_ocr_selftest PRIVATE agentxx_paddle_ocr_logic cxx_utilxx_base_static yaml-cpp::yaml-cpp)
agentxx_paddle_ocr_link_runtime(agentxx_paddle_ocr_selftest)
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
agentxx_paddle_ocr_copy_runtime(agentxx_paddle_ocr_selftest)
