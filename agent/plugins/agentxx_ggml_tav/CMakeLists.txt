# agentxx_ggml_tav —— 本地文本 / 音频 / 图像推理插件
#
# 三个上游项目：
#   - llama.cpp              文本生成，提供插件里唯一的一份 ggml
#   - stable-diffusion.cpp   图片生成，使用 llama.cpp 的 ggml（上游有现成开关）
#   - audio.cpp              语音识别 / 合成，依赖自己那份带扩展的 ggml，
#                            单独编成 audiocpp 动态库，插件通过它的 C ABI 调用
#
# 默认关闭：三个工程一起编译很慢，也不适合每个构建都跑。打开方式：
#   -DAGENTXX_ENABLE_PLUGIN_GGML_TAV=ON
set(PLUGIN_NAME agentxx_ggml_tav)

# 内置合并模式不适合这个插件：它要链接三套上游库，符号会直接并进 libagentxx
if (_AGENTXX_ADD_AS_BUILTIN)
  message(STATUS "[${PLUGIN_NAME}] builtin mode is not supported; building as a shared library")
endif ()

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/plugin_platform_support.cmake")
agentxx_plugin_platform_gate(${PLUGIN_NAME} _AGENTXX_PLATFORM_OK windows linux macos)
if (NOT _AGENTXX_PLATFORM_OK)
  return()
endif ()

# ===== 子模块检查 =====
set(_TAV_DIR "${CMAKE_CURRENT_LIST_DIR}")
set(_TAV_LLAMA_DIR "${_TAV_DIR}/third_party/llama.cpp")
set(_TAV_SD_DIR "${_TAV_DIR}/third_party/stable-diffusion.cpp")
set(_TAV_AUDIO_DIR "${_TAV_DIR}/third_party/audio.cpp")
foreach (_dir IN ITEMS "${_TAV_LLAMA_DIR}" "${_TAV_SD_DIR}" "${_TAV_AUDIO_DIR}")
  if (NOT EXISTS "${_dir}/CMakeLists.txt")
    message(STATUS "[${PLUGIN_NAME}] submodule sources not found under ${_dir}; plugin skipped. "
                   "Run: git submodule update --init --recursive")
    return()
  endif ()
endforeach ()

# ===== 构建选项 =====
option(AGENTXX_GGML_TAV_AUDIO "Build audio.cpp and enable speech tools" ON)
option(AGENTXX_GGML_TAV_CUDA "Build ggml with the CUDA backend" OFF)
option(AGENTXX_GGML_TAV_VULKAN "Build ggml with the Vulkan backend" OFF)
option(AGENTXX_GGML_TAV_METAL "Build ggml with the Metal backend" OFF)
option(AGENTXX_GGML_TAV_OPENMP "Build ggml CPU code with OpenMP" OFF)
option(AGENTXX_GGML_TAV_NATIVE_CPU "Build ggml CPU kernels with native ISA flags" OFF)
set(AGENTXX_GGML_TAV_AUDIO_MODELS
    "pocket_tts,sense_asr"
    CACHE STRING "audio.cpp model families to compile (AUDIOCPP_MODELS)")

# sd.cpp 从 ggml 目标的 SOURCE_DIR 取私有头；该属性在新策略下只读
cmake_policy(SET CMP0160 OLD)

# 三个上游库一律静态链接进插件。内层构建为了 libagentxx 打开了 BUILD_SHARED_LIBS，
# 沿用会让 llama.cpp、ggml 变成单独的 dll，插件加载时还要额外找到它们。
# 这里只改插件目录范围内的变量，插件目标本身仍然是显式的 SHARED。
set(BUILD_SHARED_LIBS OFF)

# 三个工程共用一份 ggml：GGML_MAX_NAME 必须全程一致（sd.cpp 要求至少 160）
add_compile_definitions(GGML_MAX_NAME=160)
if (MSVC)
  add_compile_options(/utf-8 /bigobj)
endif ()

# ===== llama.cpp（提供 ggml）=====
set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_SERVER OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_COMMON OFF CACHE BOOL "" FORCE)
set(GGML_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GGML_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GGML_NATIVE ${AGENTXX_GGML_TAV_NATIVE_CPU} CACHE BOOL "" FORCE)
set(GGML_OPENMP ${AGENTXX_GGML_TAV_OPENMP} CACHE BOOL "" FORCE)
set(GGML_BACKEND_DL OFF CACHE BOOL "" FORCE)
set(GGML_CUDA ${AGENTXX_GGML_TAV_CUDA} CACHE BOOL "" FORCE)
set(GGML_VULKAN ${AGENTXX_GGML_TAV_VULKAN} CACHE BOOL "" FORCE)
set(GGML_METAL ${AGENTXX_GGML_TAV_METAL} CACHE BOOL "" FORCE)
add_subdirectory("${_TAV_LLAMA_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/llama.cpp" EXCLUDE_FROM_ALL)

# sd.cpp 的 cmake/ggml.cmake 要求目标属性 SOURCE_DIR 下有 ggml-impl.h
set_target_properties(ggml PROPERTIES SOURCE_DIR "${_TAV_LLAMA_DIR}/ggml/src")

# ===== stable-diffusion.cpp（复用同一份 ggml）=====
set(SD_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SD_BUILD_PCH OFF CACHE BOOL "" FORCE)
set(SD_WEBP OFF CACHE BOOL "" FORCE)
set(SD_WEBM OFF CACHE BOOL "" FORCE)
set(SD_USE_SYSTEM_GGML ON CACHE BOOL "" FORCE)
set(SD_USE_UPSTREAM_GGML ON CACHE BOOL "" FORCE)
set(SD_GGML_SOURCE_DIR "${_TAV_LLAMA_DIR}/ggml" CACHE PATH "" FORCE)
add_subdirectory("${_TAV_SD_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/stable-diffusion.cpp" EXCLUDE_FROM_ALL)

# ===== audio.cpp（独立动态库）=====
# 它自带的 ggml 有额外类型与图切分接口，与 llama.cpp 的 ggml 不能共用符号空间，
# 所以在自己的构建目录里单独配置，产出 audiocpp 动态库后由插件链接导入库。
#
# 构建目录放在外层构建根下（而不是插件自己的嵌套目录里）：内层构建目录已经很深，
# 再叠加 MSBuild 的临时工程会超过 260 字符，文件跟踪器会直接报错。
get_filename_component(_TAV_BUILD_ROOT "${CMAKE_BINARY_DIR}/../../.." ABSOLUTE)
set(AGENTXX_GGML_TAV_AUDIO_BUILD_DIR
    "${_TAV_BUILD_ROOT}/ggml-tav-audio"
    CACHE PATH "audio.cpp (audiocpp) build directory")
set(_TAV_AUDIO_BUILD "${AGENTXX_GGML_TAV_AUDIO_BUILD_DIR}")
set(_TAV_AUDIO_LINK "")
set(_TAV_AUDIO_RUNTIME "")
if (AGENTXX_GGML_TAV_AUDIO)
  include(ExternalProject)
  set(_TAV_AUDIO_ARGS
      -DAUDIOCPP_BUILD_C_API=ON
      -DAUDIOCPP_BUILD_C_API_STATIC=OFF
      -DAUDIOCPP_MODEL_SET=custom
      -DAUDIOCPP_MODELS=${AGENTXX_GGML_TAV_AUDIO_MODELS}
      -DENGINE_BUILD_EXAMPLES=OFF
      -DENGINE_BUILD_TESTS=OFF
      -DENGINE_ENABLE_NATIVE_CPU=${AGENTXX_GGML_TAV_NATIVE_CPU}
      -DENGINE_ENABLE_OPENMP=${AGENTXX_GGML_TAV_OPENMP}
      -DENGINE_ENABLE_CUDA=${AGENTXX_GGML_TAV_CUDA}
      -DENGINE_ENABLE_VULKAN=${AGENTXX_GGML_TAV_VULKAN}
      -DENGINE_ENABLE_METAL=${AGENTXX_GGML_TAV_METAL}
      -DCMAKE_PROJECT_INCLUDE=${_TAV_DIR}/cmake/audio_utf8.cmake)
  if (CMAKE_CONFIGURATION_TYPES)
    list(APPEND _TAV_AUDIO_ARGS -DCMAKE_CONFIGURATION_TYPES=${CMAKE_CONFIGURATION_TYPES})
  else ()
    list(APPEND _TAV_AUDIO_ARGS -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE})
  endif ()
  # ExternalProject 会自动带上父构建的 -G/-A/-T，这里不能再写一遍

  if (CMAKE_CONFIGURATION_TYPES)
    set(_TAV_AUDIO_CONFIG_DIR "/$<CONFIG>")
  else ()
    set(_TAV_AUDIO_CONFIG_DIR "")
  endif ()
  if (WIN32)
    set(_TAV_AUDIO_LINK "${_TAV_AUDIO_BUILD}/bin${_TAV_AUDIO_CONFIG_DIR}/audiocpp.lib")
    set(_TAV_AUDIO_RUNTIME "${_TAV_AUDIO_BUILD}/bin${_TAV_AUDIO_CONFIG_DIR}/audiocpp.dll")
  elseif (APPLE)
    set(_TAV_AUDIO_LINK "${_TAV_AUDIO_BUILD}/bin${_TAV_AUDIO_CONFIG_DIR}/libaudiocpp.dylib")
    set(_TAV_AUDIO_RUNTIME "${_TAV_AUDIO_LINK}")
  else ()
    set(_TAV_AUDIO_LINK "${_TAV_AUDIO_BUILD}/bin${_TAV_AUDIO_CONFIG_DIR}/libaudiocpp.so")
    set(_TAV_AUDIO_RUNTIME "${_TAV_AUDIO_LINK}")
  endif ()

  ExternalProject_Add(${PLUGIN_NAME}_audiocpp
    SOURCE_DIR "${_TAV_AUDIO_DIR}"
    BINARY_DIR "${_TAV_AUDIO_BUILD}"
    CMAKE_ARGS ${_TAV_AUDIO_ARGS}
    BUILD_COMMAND "${CMAKE_COMMAND}" --build "${_TAV_AUDIO_BUILD}" --config "$<CONFIG>" --target audiocpp
    INSTALL_COMMAND ""
    BUILD_ALWAYS OFF
    EXCLUDE_FROM_ALL OFF
  )
endif ()

# ===== 插件目标 =====
set(_TAV_SOURCES
  ${_TAV_DIR}/agentxx_ggml_tav.cpp
  ${_TAV_DIR}/tav_config.cpp
  ${_TAV_DIR}/tav_panel.cpp
  ${_TAV_DIR}/tav_panel_source.cpp
  ${_TAV_DIR}/tav_client.cpp
  ${_TAV_DIR}/runtime/ggml_env.cpp
  ${_TAV_DIR}/runtime/model_pool.cpp
  ${_TAV_DIR}/runtime/stb_write_impl.cpp
  ${_TAV_DIR}/runtime/task_queue.cpp
  ${_TAV_DIR}/engines/llama_engine.cpp
  ${_TAV_DIR}/engines/sd_engine.cpp
  ${_TAV_DIR}/engines/audio_engine.cpp
)

add_library(${PLUGIN_NAME} SHARED ${_TAV_SOURCES})

target_include_directories(${PLUGIN_NAME} PRIVATE
  "${_TAV_DIR}"
  "${_TAV_LLAMA_DIR}/include"
  "${_TAV_SD_DIR}/include"
  "${_TAV_SD_DIR}/thirdparty"
  "${_TAV_AUDIO_DIR}/include"
  "${AGENTXX_LIB_INCLUDE_DIR}"
  "${AGENTXX_INSTALL_DIR}/include/"
)

if (NOT TARGET cxx_utilxx_base_static)
  find_package(cxx_utilxx_base REQUIRED)
endif ()

target_link_libraries(${PLUGIN_NAME} PRIVATE
  llama
  stable-diffusion
  cxx_utilxx_base_static
)

if (AGENTXX_GGML_TAV_AUDIO AND _TAV_AUDIO_LINK)
  target_link_libraries(${PLUGIN_NAME} PRIVATE "${_TAV_AUDIO_LINK}")
  add_dependencies(${PLUGIN_NAME} ${PLUGIN_NAME}_audiocpp)
endif ()

target_link_directories(${PLUGIN_NAME} PRIVATE "${AGENTXX_INSTALL_DIR}/lib/")

set_target_properties(${PLUGIN_NAME} PROPERTIES
  PREFIX "lib"
  CXX_STANDARD 26
  CXX_STANDARD_REQUIRED OFF
  RUNTIME_OUTPUT_DIRECTORY "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
  LIBRARY_OUTPUT_DIRECTORY "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
)
foreach (_config DEBUG RELEASE MINSIZEREL RELWITHDEBINFO)
  set_target_properties(${PLUGIN_NAME} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_${_config} "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
    LIBRARY_OUTPUT_DIRECTORY_${_config} "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
  )
endforeach()

# ===== 自检程序 =====
# 不进默认构建：它只调用引擎适配器，用来在没有主程序的情况下确认链接与推理链路。
#   cmake --build <build> --target agentxx_ggml_tav_selftest
add_executable(${PLUGIN_NAME}_selftest EXCLUDE_FROM_ALL
  ${_TAV_DIR}/selftest.cpp
  ${_TAV_DIR}/tav_config.cpp
  ${_TAV_DIR}/tav_panel.cpp
  ${_TAV_DIR}/tav_panel_source.cpp
  ${_TAV_DIR}/runtime/ggml_env.cpp
  ${_TAV_DIR}/runtime/model_pool.cpp
  ${_TAV_DIR}/runtime/stb_write_impl.cpp
  ${_TAV_DIR}/runtime/task_queue.cpp
  ${_TAV_DIR}/engines/llama_engine.cpp
  ${_TAV_DIR}/engines/sd_engine.cpp
  ${_TAV_DIR}/engines/audio_engine.cpp
)
target_include_directories(${PLUGIN_NAME}_selftest PRIVATE
  "${_TAV_DIR}"
  "${_TAV_LLAMA_DIR}/include"
  "${_TAV_SD_DIR}/include"
  "${_TAV_SD_DIR}/thirdparty"
  "${_TAV_AUDIO_DIR}/include"
  "${AGENTXX_INSTALL_DIR}/include/"
)
target_link_libraries(${PLUGIN_NAME}_selftest PRIVATE
  llama
  stable-diffusion
  cxx_utilxx_base_static
)
if (AGENTXX_GGML_TAV_AUDIO AND _TAV_AUDIO_LINK)
  target_link_libraries(${PLUGIN_NAME}_selftest PRIVATE "${_TAV_AUDIO_LINK}")
  add_dependencies(${PLUGIN_NAME}_selftest ${PLUGIN_NAME}_audiocpp)
endif ()
# 自检程序也放在插件目录里，语音识别的 VAD 资源跟着插件目标一起复制；
# 只编自检目标时这里补一次，保证它能直接跑 --asr。
if (AGENTXX_GGML_TAV_AUDIO)
  add_custom_command(TARGET ${PLUGIN_NAME}_selftest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      "${_TAV_AUDIO_DIR}/assets/framework/models"
      "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/assets/framework/models"
    COMMENT "Copy audio.cpp bundled VAD models next to ${PLUGIN_NAME}_selftest")
endif ()
set_target_properties(${PLUGIN_NAME}_selftest PROPERTIES
  CXX_STANDARD 26
  CXX_STANDARD_REQUIRED OFF
  RUNTIME_OUTPUT_DIRECTORY "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
)
foreach (_config DEBUG RELEASE MINSIZEREL RELWITHDEBINFO)
  set_target_properties(${PLUGIN_NAME}_selftest PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_${_config} "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
  )
endforeach()

# plugin.yaml 与 audio 运行库放到插件目录旁边
add_custom_command(TARGET ${PLUGIN_NAME} POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${_TAV_DIR}/plugin.yaml"
    "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/plugin.yaml"
  COMMENT "Copy ${PLUGIN_NAME} plugin.yaml")
if (AGENTXX_GGML_TAV_AUDIO AND _TAV_AUDIO_RUNTIME)
  add_custom_command(TARGET ${PLUGIN_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_TAV_AUDIO_RUNTIME}"
      "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
    COMMENT "Copy audiocpp runtime next to ${PLUGIN_NAME}")
  if (WIN32)
    # Windows 的 LoadLibrary 只按“主程序目录 -> 系统目录 -> PATH”找依赖，不会搜插件
    # 自己所在的目录；audiocpp.dll 还要在主程序目录放一份，插件才能被加载。
    # Linux / macOS 由插件自带的 $ORIGIN / @loader_path 搜到同目录的那一份。
    add_custom_command(TARGET ${PLUGIN_NAME} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${_TAV_AUDIO_RUNTIME}"
        "${AGENTXX_EXEC_INSTALL_PREFIX}/"
      COMMENT "Copy audiocpp runtime next to the main program (Windows loader)")
  endif ()
  # 语音识别默认用 audio.cpp 内置的 VAD（silero_vad）：它按“模块目录/assets/...”查找，
  # 所以把这份小资源放在插件目录旁，插件从任何工作目录启动都能找到。
  add_custom_command(TARGET ${PLUGIN_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      "${_TAV_AUDIO_DIR}/assets/framework/models"
      "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/assets/framework/models"
    COMMENT "Copy audio.cpp bundled VAD models next to ${PLUGIN_NAME}")
endif ()
