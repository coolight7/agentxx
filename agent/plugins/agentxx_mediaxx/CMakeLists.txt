# agentxx_mediaxx —— libmediaxx 媒体工具插件
# - 默认: 独立动态库 (SHARED)
# - 内置模式: 源文件编译为 OBJECT 库合并进 libagentxx
#
# 随插件分发三个文件: ffmpeg.exe / ffprobe.exe / libmediaxx.dll (来源:
# resource/ffmpeg, 可用 -DAGENTXX_MEDIAXX_BIN_DIR=<目录> 指向别处)。
# 三者必须在同一目录: 两个可执行文件的导入表里有 libmediaxx.dll。
#
# 平台: 当前只有 Windows 产物, 其它平台直接跳过 (放好对应平台的文件后,
# 在下面的平台判定里加上平台名即可)。
set(PLUGIN_NAME agentxx_mediaxx)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/plugin_platform_support.cmake")
agentxx_plugin_platform_gate(${PLUGIN_NAME} _AGENTXX_PLATFORM_OK windows)
if (NOT _AGENTXX_PLATFORM_OK)
  return()
endif ()

# ===== 媒体程序目录 =====
set(AGENTXX_MEDIAXX_BIN_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../resource/ffmpeg"
    CACHE PATH "Directory that holds ffmpeg.exe / ffprobe.exe / libmediaxx.dll")

set(_MEDIAXX_FFMPEG "${AGENTXX_MEDIAXX_BIN_DIR}/ffmpeg.exe")
set(_MEDIAXX_FFPROBE "${AGENTXX_MEDIAXX_BIN_DIR}/ffprobe.exe")
set(_MEDIAXX_LIBRARY "${AGENTXX_MEDIAXX_BIN_DIR}/libmediaxx.dll")
foreach (_file IN ITEMS "${_MEDIAXX_FFMPEG}" "${_MEDIAXX_FFPROBE}" "${_MEDIAXX_LIBRARY}")
  if (NOT EXISTS "${_file}")
    message(STATUS "[${PLUGIN_NAME}] missing: ${_file}; plugin skipped "
                   "(put the three files into AGENTXX_MEDIAXX_BIN_DIR)")
    return()
  endif ()
endforeach ()

set(_MEDIAXX_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/agentxx_mediaxx.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/mediaxx_attachment.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/mediaxx_config.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/mediaxx_library.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/mediaxx_ops.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/mediaxx_paths.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/mediaxx_worker.cpp
)

set(_MEDIAXX_INCLUDES
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${AGENTXX_LIB_INCLUDE_DIR}"
  "${AGENTXX_INSTALL_DIR}/include/"
)

# 三个文件拷到插件目录下的 bin/: 插件按"自己所在目录/bin"解析它们
function(agentxx_mediaxx_copy_binaries target)
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
      "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/bin"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_MEDIAXX_FFMPEG}" "${_MEDIAXX_FFPROBE}" "${_MEDIAXX_LIBRARY}"
      "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/bin/"
    COMMENT "Copy mediaxx binaries next to ${PLUGIN_NAME}")
endfunction()

if (_AGENTXX_ADD_AS_BUILTIN)
  # ===== 内置合并编译分支 =====
  set(_target abp_${PLUGIN_NAME})
  add_library(${_target} OBJECT ${_MEDIAXX_SOURCES})
  target_compile_definitions(${_target} PRIVATE
    "AGENTXX_PLUGIN_BUILTIN=1"
    "agentxx_agent_plugin_create=agentxx_plugin_agent_builtin_create_${PLUGIN_NAME}"
    "agentxx_agent_plugin_get_info=agentxx_plugin_agent_builtin_get_info_${PLUGIN_NAME}"
    "agentxx_agent_plugin_destroy=agentxx_plugin_agent_builtin_destroy_${PLUGIN_NAME}"
    "agentxx_agent_plugin_stop=agentxx_plugin_agent_builtin_stop_${PLUGIN_NAME}"
    "agentxx_agent_plugin_mount=agentxx_plugin_agent_builtin_mount_${PLUGIN_NAME}"
    "agentxx_agent_plugin_unmount=agentxx_plugin_agent_builtin_unmount_${PLUGIN_NAME}"
  )
  target_include_directories(${_target} PRIVATE ${_MEDIAXX_INCLUDES})
  target_link_libraries(${_target} PRIVATE cxx_utilxx_base_static)
  set_target_properties(${_target} PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED OFF
  )
  set(AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS "${AGENTXX_BUILTIN_PLUGIN_OBJECT_TARGETS}" "${_target}" PARENT_SCOPE)
  list(APPEND AGENTXX_BUILTIN_PLUGIN_NAMES ${PLUGIN_NAME})
  set(AGENTXX_BUILTIN_PLUGIN_NAMES "${AGENTXX_BUILTIN_PLUGIN_NAMES}" PARENT_SCOPE)

  set(_res_stamp "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/.builtin_res_stamp")
  add_custom_command(OUTPUT "${_res_stamp}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${CMAKE_CURRENT_SOURCE_DIR}/plugin.yaml"
      "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/plugin.yaml"
    COMMAND ${CMAKE_COMMAND} -E make_directory
      "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/bin"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_MEDIAXX_FFMPEG}" "${_MEDIAXX_FFPROBE}" "${_MEDIAXX_LIBRARY}"
      "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/bin/"
    COMMAND ${CMAKE_COMMAND} -E touch "${_res_stamp}"
    DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/plugin.yaml"
      "${_MEDIAXX_FFMPEG}"
      "${_MEDIAXX_FFPROBE}"
      "${_MEDIAXX_LIBRARY}"
    COMMENT "Copy ${PLUGIN_NAME} plugin resources (builtin mode)")
  add_custom_target(${PLUGIN_NAME}_builtin_resources ALL DEPENDS "${_res_stamp}")
  return()
endif ()

# ===== 独立动态库编译 (默认) =====
add_library(${PLUGIN_NAME} SHARED ${_MEDIAXX_SOURCES})

if (NOT TARGET cxx_utilxx_base_static)
  find_package(cxx_utilxx_base REQUIRED)
endif ()

target_include_directories(${PLUGIN_NAME} PRIVATE ${_MEDIAXX_INCLUDES})
target_link_libraries(${PLUGIN_NAME} PRIVATE cxx_utilxx_base_static)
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
agentxx_mediaxx_copy_binaries(${PLUGIN_NAME})

# ===== 开发自检程序 (不参与 ALL, 用 --target agentxx_mediaxx_selftest 构建) =====
# 直接链接 libmediaxx 的导入库, 跑六个操作看结果; 用的是同一份 mediaxx_* 源码
# - 产物放在 exec 根目录: Debug 构建带 ASan, 运行库 (clang_rt.asan_dynamic_*.dll)
#   只部署在 exec 下, 放到插件子目录里会因找不到运行库而无法启动
add_executable(agentxx_mediaxx_selftest EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_SOURCE_DIR}/selftest.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/mediaxx_config.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/mediaxx_library.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/mediaxx_ops.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/mediaxx_paths.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/mediaxx_worker.cpp
)
target_include_directories(agentxx_mediaxx_selftest PRIVATE ${_MEDIAXX_INCLUDES})
target_link_libraries(agentxx_mediaxx_selftest PRIVATE cxx_utilxx_base_static)
set_target_properties(agentxx_mediaxx_selftest PROPERTIES
  CXX_STANDARD 26
  CXX_STANDARD_REQUIRED OFF
  RUNTIME_OUTPUT_DIRECTORY "${AGENTXX_EXEC_INSTALL_PREFIX}/"
)
foreach(_config DEBUG RELEASE MINSIZEREL RELWITHDEBINFO)
  set_target_properties(agentxx_mediaxx_selftest PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_${_config} "${AGENTXX_EXEC_INSTALL_PREFIX}/"
  )
endforeach()
agentxx_mediaxx_copy_binaries(agentxx_mediaxx_selftest)
