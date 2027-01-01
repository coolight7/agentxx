# agentxx_ggml —— 本地文本 / 音频 / 图像 / 视频 / 文字识别推理插件
#
# 三个上游项目：
#   - llama.cpp              文本生成，静态链接进插件，是插件里唯一一份 llama 的 ggml
#   - stable-diffusion.cpp   图片 / 视频生成；它用的补丁版 ggml 带有扩展算子，
#                            如 INT8 convrot、RoPE、SageAttention，与 llama.cpp 的
#                            ggml 不能共用符号，所以和 audio.cpp 一样单独编成
#                            stable-diffusion 动态库，插件通过它的 C ABI 调用
#   - audio.cpp              语音识别 / 合成，依赖自己那份带扩展的 ggml，
#                            单独编成 audiocpp 动态库，插件通过它的 C ABI 调用
#
# 默认关闭：三个工程一起编译很慢，也不适合每个构建都跑。打开方式：
#   -DAGENTXX_ENABLE_PLUGIN_GGML=ON
set(PLUGIN_NAME agentxx_ggml)

# 内置合并模式不适合这个插件：它要链接三套上游库，符号会直接并进 libagentxx
if (_AGENTXX_ADD_AS_BUILTIN)
  message(STATUS "[${PLUGIN_NAME}] builtin mode is not supported; building as a shared library")
endif ()

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/plugin_platform_support.cmake")
agentxx_plugin_platform_gate(${PLUGIN_NAME} _AGENTXX_PLATFORM_OK windows linux macos android ios)
if (NOT _AGENTXX_PLATFORM_OK)
  return()
endif ()

# 移动端 (Android / iOS) 只编 llama.cpp (带 ggml、gguf) 与 OCR 引擎:
# sd.cpp / audio.cpp 两个外部工程默认不在移动端构建, 需要时在命令行显式打开
if (XX_IS_ANDROID_D OR XX_IS_IOS_D)
  set(_GGML_MOBILE ON)
else ()
  set(_GGML_MOBILE OFF)
endif ()
if (_GGML_MOBILE)
  set(_GGML_DESKTOP_ENGINES_DEFAULT OFF)
else ()
  set(_GGML_DESKTOP_ENGINES_DEFAULT ON)
endif ()

# ===== 子模块检查 =====
set(_GGML_DIR "${CMAKE_CURRENT_LIST_DIR}")
set(_GGML_LLAMA_DIR "${_GGML_DIR}/third_party/llama.cpp")
set(_GGML_SD_DIR "${_GGML_DIR}/third_party/stable-diffusion.cpp")
set(_GGML_AUDIO_DIR "${_GGML_DIR}/third_party/audio.cpp")
# llama.cpp 提供 ggml / gguf，任何平台都要
if (NOT EXISTS "${_GGML_LLAMA_DIR}/CMakeLists.txt")
  message(STATUS "[${PLUGIN_NAME}] submodule sources not found under ${_GGML_LLAMA_DIR}; plugin skipped. "
                 "Run: git submodule update --init --recursive")
  return()
endif ()

# ===== 构建选项 =====
option(AGENTXX_GGML_AUDIO "Build audio.cpp and enable speech tools" ${_GGML_DESKTOP_ENGINES_DEFAULT})
option(AGENTXX_GGML_SD "Build stable-diffusion.cpp and enable image / video tools" ${_GGML_DESKTOP_ENGINES_DEFAULT})
option(AGENTXX_GGML_VULKAN "Build ggml with the Vulkan backend (needs a Vulkan SDK)" ON)
option(AGENTXX_GGML_METAL "Build ggml with the Metal backend" OFF)
option(AGENTXX_GGML_OPENMP "Build ggml CPU code with OpenMP" OFF)
option(AGENTXX_GGML_NATIVE_CPU "Build ggml CPU kernels with native ISA flags" OFF)
# 两个外部工程只在对应子模块存在时才编（移动端默认关，也不要求先拉这两个子模块）
if (AGENTXX_GGML_SD AND NOT EXISTS "${_GGML_SD_DIR}/CMakeLists.txt")
  message(STATUS "[${PLUGIN_NAME}] stable-diffusion.cpp submodule missing under ${_GGML_SD_DIR}; AGENTXX_GGML_SD turned off")
  set(AGENTXX_GGML_SD OFF)
endif ()
if (AGENTXX_GGML_AUDIO AND NOT EXISTS "${_GGML_AUDIO_DIR}/CMakeLists.txt")
  message(STATUS "[${PLUGIN_NAME}] audio.cpp submodule missing under ${_GGML_AUDIO_DIR}; AGENTXX_GGML_AUDIO turned off")
  set(AGENTXX_GGML_AUDIO OFF)
endif ()
# audio.cpp 的模型族在编译期挑，运行时换不了：配置里 args.family 写了没编进来的名字，
# 加载模型时只会报 unsupported family。
#   all      = 编译 audio.cpp 的全部模型族，AUDIOCPP_MODEL_SET=full，体积与编译时间都大；
#   逗号列表 = 只编这几个，例如 pocket_tts,sense_asr,qwen3_tts，AUDIOCPP_MODEL_SET=custom。
set(AGENTXX_GGML_AUDIO_MODELS
    "all"
    CACHE STRING "audio.cpp model families: all, or a comma separated list (AUDIOCPP_MODELS)")

# Vulkan 只要 SDK 里的头文件、vulkan-1.lib 与 glslc.exe，ggml 用它把着色器编成 .spv。
# 找不到就关掉后端并说清楚原因，以免没装 SDK 的机器连 CPU 版都配不出来。
if (AGENTXX_GGML_VULKAN)
  find_package(Vulkan QUIET COMPONENTS glslc)
  if (NOT Vulkan_FOUND OR NOT Vulkan_GLSLC_EXECUTABLE)
    message(STATUS "[${PLUGIN_NAME}] 没找到可用的 Vulkan SDK（需要 Bin/glslc.exe）：这次只编 CPU 后端；"
                   "装好 SDK 并把 VULKAN_SDK 指到它的根目录后重新配置就会带 Vulkan")
    set(AGENTXX_GGML_VULKAN OFF)
  else ()
    message(STATUS "[${PLUGIN_NAME}] Vulkan 着色器编译器: ${Vulkan_GLSLC_EXECUTABLE}")
  endif ()
endif ()

# llama.cpp 连同它那份 ggml 静态链接进插件。内层构建为了 libagentxx 打开了
# BUILD_SHARED_LIBS，沿用会让 llama.cpp、ggml 变成单独的 dll，插件加载时还要额外
# 找到它们。这里只改插件目录范围内的变量，插件目标本身仍然是显式的 SHARED。
set(BUILD_SHARED_LIBS OFF)

# GGML_MAX_NAME 与 sd.cpp 的上游要求一致：至少 160，两边的模型名字上限相同
add_compile_definitions(GGML_MAX_NAME=160)
if (MSVC)
  add_compile_options(/utf-8 /bigobj)
endif ()

# 构建根：内层构建目录已经很深，agentxx 的构建树里还嵌着一层。下面要用它的地方
# 都靠这个变量，不再各自写一遍。
get_filename_component(_GGML_BUILD_ROOT "${CMAKE_BINARY_DIR}/../../.." ABSOLUTE)

# ggml 的 Vulkan 着色器生成器是构建时才配置的嵌套 CMake 工程，即 ggml-vulkan 里的
# ExternalProject，它沿用父构建的 VS 生成器。MSBuild 的 FileTracker 打不开超过
# 260 字符的跟踪日志，会报 FTK1011，而插件目录在内层构建里已经很深，所以把嵌套工程
# 的目录挪到 EP_BASE 这个短路径下。
set_property(DIRECTORY PROPERTY EP_BASE "${_GGML_BUILD_ROOT}/ep")

# ===== llama.cpp，提供 ggml =====
set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_SERVER OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_COMMON OFF CACHE BOOL "" FORCE)
set(GGML_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GGML_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GGML_NATIVE ${AGENTXX_GGML_NATIVE_CPU} CACHE BOOL "" FORCE)
set(GGML_OPENMP ${AGENTXX_GGML_OPENMP} CACHE BOOL "" FORCE)
set(GGML_BACKEND_DL OFF CACHE BOOL "" FORCE)
set(GGML_VULKAN ${AGENTXX_GGML_VULKAN} CACHE BOOL "" FORCE)
set(GGML_METAL ${AGENTXX_GGML_METAL} CACHE BOOL "" FORCE)
add_subdirectory("${_GGML_LLAMA_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/llama.cpp" EXCLUDE_FROM_ALL)

# ===== stable-diffusion.cpp，独立动态库，自带补丁版 ggml =====
# 上游的补丁版 ggml 提供它要用的扩展算子，如 INT8 convrot / W4、RoPE、SageAttention 等。
# 用 llama.cpp 的 ggml，即 SD_USE_UPSTREAM_GGML=ON，会被上游拒绝加载 INT8 convrot 权重与
# F8 GGUF，也不注册这些算子，模型支持就不全；两套 ggml 的符号也不能放进同一个动态库。
# 因此和 audio.cpp 一样在自己的构建目录里单独配置，产出 stable-diffusion 动态库。
# 关掉 AGENTXX_GGML_SD 时不构建它，也不注册图片 / 视频工具（移动端默认关闭）。
set(_GGML_SD_LINK "")
set(_GGML_SD_RUNTIME "")
if (AGENTXX_GGML_SD)
set(AGENTXX_GGML_SD_BUILD_DIR
    "${_GGML_BUILD_ROOT}/ggml-sd"
    CACHE PATH "stable-diffusion.cpp (sdapi) build directory")
set(_GGML_SD_BUILD "${AGENTXX_GGML_SD_BUILD_DIR}")
if (CMAKE_CONFIGURATION_TYPES)
  set(_GGML_SD_CONFIG_DIR "/$<CONFIG>")
else ()
  set(_GGML_SD_CONFIG_DIR "")
endif ()
if (WIN32)
  # MSVC：DLL 跟着 RUNTIME_OUTPUT_DIRECTORY 进 bin/<配置>/，导入库 .lib
  # 没设 ARCHIVE 输出目录，落在构建根下的 <配置>/
  if (CMAKE_CONFIGURATION_TYPES)
    set(_GGML_SD_LINK "${_GGML_SD_BUILD}/$<CONFIG>/stable-diffusion.lib")
  else ()
    set(_GGML_SD_LINK "${_GGML_SD_BUILD}/stable-diffusion.lib")
  endif ()
  set(_GGML_SD_RUNTIME "${_GGML_SD_BUILD}/bin${_GGML_SD_CONFIG_DIR}/stable-diffusion.dll")
elseif (APPLE)
  set(_GGML_SD_LINK "${_GGML_SD_BUILD}/bin${_GGML_SD_CONFIG_DIR}/libstable-diffusion.dylib")
  set(_GGML_SD_RUNTIME "${_GGML_SD_LINK}")
else ()
  set(_GGML_SD_LINK "${_GGML_SD_BUILD}/bin${_GGML_SD_CONFIG_DIR}/libstable-diffusion.so")
  set(_GGML_SD_RUNTIME "${_GGML_SD_LINK}")
endif ()

# WebP / WebM 媒体格式：sd.cpp 用 thirdparty/libwebp、thirdparty/libwebm 两个子模块。
# 没初始化就只编 AVI 支持，和上游在缺子模块时的默认行为一致。
set(_GGML_SD_WEBP OFF)
set(_GGML_SD_WEBM OFF)
if (EXISTS "${_GGML_SD_DIR}/thirdparty/libwebp/CMakeLists.txt")
  set(_GGML_SD_WEBP ON)
endif ()
if (_GGML_SD_WEBP AND EXISTS "${_GGML_SD_DIR}/thirdparty/libwebm/CMakeLists.txt")
  set(_GGML_SD_WEBM ON)
endif ()
if (NOT _GGML_SD_WEBP)
  message(STATUS "[${PLUGIN_NAME}] sd.cpp 的 libwebp / libwebm 子模块没初始化：这次不带 "
                 "WebP / WebM 媒体格式（只支持 AVI）")
endif ()

include(ExternalProject)
set(_GGML_SD_ARGS
    -DSD_BUILD_SHARED_LIBS=ON
    -DSD_BUILD_EXAMPLES=OFF
    -DSD_BUILD_PCH=OFF
    -DSD_WEBP=${_GGML_SD_WEBP}
    -DSD_WEBM=${_GGML_SD_WEBM}
    -DSD_USE_SYSTEM_GGML=OFF
    -DSD_USE_UPSTREAM_GGML=OFF
    -DSD_VULKAN=${AGENTXX_GGML_VULKAN}
    -DSD_METAL=${AGENTXX_GGML_METAL}
    -DGGML_NATIVE=${AGENTXX_GGML_NATIVE_CPU}
    -DGGML_OPENMP=${AGENTXX_GGML_OPENMP}
    -DGGML_BUILD_TESTS=OFF
    -DGGML_BUILD_EXAMPLES=OFF)
if (CMAKE_CONFIGURATION_TYPES)
  list(APPEND _GGML_SD_ARGS -DCMAKE_CONFIGURATION_TYPES=${CMAKE_CONFIGURATION_TYPES})
else ()
  list(APPEND _GGML_SD_ARGS -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE})
endif ()

ExternalProject_Add(${PLUGIN_NAME}_sdcpp
  SOURCE_DIR "${_GGML_SD_DIR}"
  BINARY_DIR "${_GGML_SD_BUILD}"
  CMAKE_ARGS ${_GGML_SD_ARGS}
  BUILD_COMMAND "${CMAKE_COMMAND}" --build "${_GGML_SD_BUILD}" --config "$<CONFIG>" --target stable-diffusion
  INSTALL_COMMAND ""
  BUILD_ALWAYS OFF
  EXCLUDE_FROM_ALL OFF
)
endif ()

# ===== audio.cpp，独立动态库 =====
# 它自带的 ggml 有额外类型与图切分接口，与 llama.cpp 的 ggml 不能共用符号空间，
# 所以在自己的构建目录里单独配置，产出 audiocpp 动态库后由插件链接导入库。
#
# 构建目录放在构建根下，而不是插件自己的嵌套目录里：套这么多层目录，路径很快就会
# 超过 260 字符，MSBuild 的文件跟踪器会直接报错。
set(AGENTXX_GGML_AUDIO_BUILD_DIR
    "${_GGML_BUILD_ROOT}/ggml-audio"
    CACHE PATH "audio.cpp (audiocpp) build directory")
set(_GGML_AUDIO_BUILD "${AGENTXX_GGML_AUDIO_BUILD_DIR}")
set(_GGML_AUDIO_LINK "")
set(_GGML_AUDIO_RUNTIME "")
include(ExternalProject)
if (AGENTXX_GGML_AUDIO)
  if (CMAKE_CONFIGURATION_TYPES)
    set(_GGML_AUDIO_CONFIG_DIR "/$<CONFIG>")
  else ()
    set(_GGML_AUDIO_CONFIG_DIR "")
  endif ()
  if (WIN32)
    set(_GGML_AUDIO_LINK "${_GGML_AUDIO_BUILD}/bin${_GGML_AUDIO_CONFIG_DIR}/audiocpp.lib")
    set(_GGML_AUDIO_RUNTIME "${_GGML_AUDIO_BUILD}/bin${_GGML_AUDIO_CONFIG_DIR}/audiocpp.dll")
  elseif (APPLE)
    set(_GGML_AUDIO_LINK "${_GGML_AUDIO_BUILD}/bin${_GGML_AUDIO_CONFIG_DIR}/libaudiocpp.dylib")
    set(_GGML_AUDIO_RUNTIME "${_GGML_AUDIO_LINK}")
  else ()
    set(_GGML_AUDIO_LINK "${_GGML_AUDIO_BUILD}/bin${_GGML_AUDIO_CONFIG_DIR}/libaudiocpp.so")
    set(_GGML_AUDIO_RUNTIME "${_GGML_AUDIO_LINK}")
  endif ()

  # all = 用 audio.cpp 自己的 full 集合，它会自动带上各模型依赖的公共部件
  if (AGENTXX_GGML_AUDIO_MODELS STREQUAL "all" OR AGENTXX_GGML_AUDIO_MODELS STREQUAL "")
    set(_GGML_AUDIO_MODEL_ARGS -DAUDIOCPP_MODEL_SET=full)
  else ()
    set(_GGML_AUDIO_MODEL_ARGS
        -DAUDIOCPP_MODEL_SET=custom
        -DAUDIOCPP_MODELS=${AGENTXX_GGML_AUDIO_MODELS})
  endif ()
  set(_GGML_AUDIO_ARGS
      -DAUDIOCPP_BUILD_C_API=ON
      -DAUDIOCPP_BUILD_C_API_STATIC=OFF
      ${_GGML_AUDIO_MODEL_ARGS}
      -DENGINE_BUILD_EXAMPLES=OFF
      -DENGINE_BUILD_TESTS=OFF
      -DENGINE_ENABLE_NATIVE_CPU=${AGENTXX_GGML_NATIVE_CPU}
      -DENGINE_ENABLE_OPENMP=${AGENTXX_GGML_OPENMP}
      -DENGINE_ENABLE_VULKAN=${AGENTXX_GGML_VULKAN}
      -DENGINE_ENABLE_METAL=${AGENTXX_GGML_METAL}
      -DCMAKE_PROJECT_INCLUDE=${_GGML_DIR}/cmake/audio_utf8.cmake)
  if (CMAKE_CONFIGURATION_TYPES)
    list(APPEND _GGML_AUDIO_ARGS -DCMAKE_CONFIGURATION_TYPES=${CMAKE_CONFIGURATION_TYPES})
  else ()
    list(APPEND _GGML_AUDIO_ARGS -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE})
  endif ()
  # ExternalProject 会自动带上父构建的 -G/-A/-T，这里不能再写一遍

  ExternalProject_Add(${PLUGIN_NAME}_audiocpp
    SOURCE_DIR "${_GGML_AUDIO_DIR}"
    BINARY_DIR "${_GGML_AUDIO_BUILD}"
    CMAKE_ARGS ${_GGML_AUDIO_ARGS}
    BUILD_COMMAND "${CMAKE_COMMAND}" --build "${_GGML_AUDIO_BUILD}" --config "$<CONFIG>" --target audiocpp
    INSTALL_COMMAND ""
    BUILD_ALWAYS OFF
    EXCLUDE_FROM_ALL OFF
  )
endif ()

# ===== 插件目标 =====
# 纯逻辑源文件 (tav_config / tav_panel / tav_panel_source / model_pool / task_queue)
# 在 plugins/CMakeLists.txt 里编成 agentxx_ggml_logic; 这里只列引擎与运行时实现.
set(_GGML_OCR_SOURCES
  ${_GGML_DIR}/engines/paddle_ocr/ocr_program.cpp
  ${_GGML_DIR}/engines/paddle_ocr/ocr_graph.cpp
  ${_GGML_DIR}/engines/paddle_ocr/ocr_hostops.cpp
  ${_GGML_DIR}/engines/paddle_ocr/ocr_image.cpp
  ${_GGML_DIR}/engines/paddle_ocr/ocr_table_codec.cpp
  ${_GGML_DIR}/engines/paddle_ocr/ocr_orient_model.cpp
  ${_GGML_DIR}/engines/paddle_ocr/ocr_unwarp_model.cpp
  ${_GGML_DIR}/engines/paddle_ocr/ocr_layout_model.cpp
  ${_GGML_DIR}/engines/paddle_ocr/ocr_table_model.cpp
  ${_GGML_DIR}/engines/paddle_ocr/ocr_ppocr.cpp
  ${_GGML_DIR}/engines/paddle_ocr/ocr_pipeline.cpp
)

# sd / audio 两个引擎只在对应外部工程打开时编进去（移动端默认关闭）
set(_GGML_ENGINE_SOURCES
  ${_GGML_DIR}/engines/llama_engine.cpp
  ${_GGML_OCR_SOURCES}
)
if (AGENTXX_GGML_SD)
  list(APPEND _GGML_ENGINE_SOURCES ${_GGML_DIR}/engines/sd_engine.cpp)
endif ()
if (AGENTXX_GGML_AUDIO)
  list(APPEND _GGML_ENGINE_SOURCES ${_GGML_DIR}/engines/audio_engine.cpp)
endif ()

# 代码里用这两个宏判断哪些引擎编进来了
function(agentxx_ggml_engine_definitions target)
  if (AGENTXX_GGML_SD)
    target_compile_definitions(${target} PRIVATE AGENTXX_GGML_WITH_SD=1)
  else ()
    target_compile_definitions(${target} PRIVATE AGENTXX_GGML_WITH_SD=0)
  endif ()
  if (AGENTXX_GGML_AUDIO)
    target_compile_definitions(${target} PRIVATE AGENTXX_GGML_WITH_AUDIO=1)
  else ()
    target_compile_definitions(${target} PRIVATE AGENTXX_GGML_WITH_AUDIO=0)
  endif ()
endfunction()

set(_GGML_SOURCES
  ${_GGML_DIR}/agentxx_ggml.cpp
  ${_GGML_DIR}/tav_client.cpp
  ${_GGML_DIR}/runtime/ggml_env.cpp
  ${_GGML_DIR}/runtime/ggml_log.cpp
  ${_GGML_DIR}/runtime/stb_write_impl.cpp
  ${_GGML_ENGINE_SOURCES}
)

add_library(${PLUGIN_NAME} SHARED ${_GGML_SOURCES})

target_include_directories(${PLUGIN_NAME} PRIVATE
  "${_GGML_DIR}"
  "${_GGML_LLAMA_DIR}/include"
  "${_GGML_SD_DIR}/include"
  "${_GGML_SD_DIR}/thirdparty"
  "${_GGML_AUDIO_DIR}/include"
  "${AGENTXX_LIB_INCLUDE_DIR}"
  "${AGENTXX_INSTALL_DIR}/include/"
)

if (NOT TARGET cxx_utilxx_base_static)
  find_package(cxx_utilxx_base REQUIRED)
endif ()

target_link_libraries(${PLUGIN_NAME} PRIVATE
  agentxx_ggml_logic
  llama
  cxx_utilxx_base_static
)
if (AGENTXX_GGML_SD)
  target_link_libraries(${PLUGIN_NAME} PRIVATE "${_GGML_SD_LINK}")
  add_dependencies(${PLUGIN_NAME} ${PLUGIN_NAME}_sdcpp)
endif ()
agentxx_ggml_engine_definitions(${PLUGIN_NAME})

if (AGENTXX_GGML_AUDIO AND _GGML_AUDIO_LINK)
  target_link_libraries(${PLUGIN_NAME} PRIVATE "${_GGML_AUDIO_LINK}")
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
# 不进默认构建：它只调用引擎适配器，用来在没有主程序的情况下确认链接与推理流程。
#   cmake --build <build> --target agentxx_ggml_selftest
# 它把图片 / 视频 / 语音 / OCR 都走一遍，因此需要 sd.cpp 与 audio.cpp 两个引擎都在（桌面默认）。
if (AGENTXX_GGML_SD AND AGENTXX_GGML_AUDIO)
add_executable(${PLUGIN_NAME}_selftest EXCLUDE_FROM_ALL
  ${_GGML_DIR}/selftest.cpp
  ${_GGML_DIR}/runtime/ggml_env.cpp
  ${_GGML_DIR}/runtime/ggml_log.cpp
  ${_GGML_DIR}/runtime/stb_write_impl.cpp
  ${_GGML_ENGINE_SOURCES}
)
target_include_directories(${PLUGIN_NAME}_selftest PRIVATE
  "${_GGML_DIR}"
  "${_GGML_LLAMA_DIR}/include"
  "${_GGML_SD_DIR}/include"
  "${_GGML_SD_DIR}/thirdparty"
  "${_GGML_AUDIO_DIR}/include"
  "${AGENTXX_INSTALL_DIR}/include/"
)
# --panel-items 要把组件树 dump 成 JSON，用到 cxx_pluginxx_ui 的 dumpBlocks；
# 插件本体只用头文件里的构造器，不需要链接它
if (NOT TARGET cxx_pluginxx_ui_static)
  find_package(cxx_pluginxx_ui REQUIRED)
endif ()
target_link_libraries(${PLUGIN_NAME}_selftest PRIVATE
  agentxx_ggml_logic
  llama
  "${_GGML_SD_LINK}"
  cxx_utilxx_base_static
  cxx_pluginxx_ui_static
)
add_dependencies(${PLUGIN_NAME}_selftest ${PLUGIN_NAME}_sdcpp)
agentxx_ggml_engine_definitions(${PLUGIN_NAME}_selftest)
if (AGENTXX_GGML_AUDIO AND _GGML_AUDIO_LINK)
  target_link_libraries(${PLUGIN_NAME}_selftest PRIVATE "${_GGML_AUDIO_LINK}")
  add_dependencies(${PLUGIN_NAME}_selftest ${PLUGIN_NAME}_audiocpp)
endif ()
# 自检程序也放在插件目录里，语音识别的 VAD 资源跟着插件目标一起复制；
# 只编自检目标时这里补一次，保证它能直接跑 --asr。
if (AGENTXX_GGML_AUDIO)
  add_custom_command(TARGET ${PLUGIN_NAME}_selftest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      "${_GGML_AUDIO_DIR}/assets/framework/models"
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
else ()
  message(STATUS "[${PLUGIN_NAME}] selftest 需要 AGENTXX_GGML_SD 与 AGENTXX_GGML_AUDIO，未创建自检目标")
endif ()

# plugin.yaml 与 audio 运行库放到插件目录旁边
add_custom_command(TARGET ${PLUGIN_NAME} POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${_GGML_DIR}/plugin.yaml"
    "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/plugin.yaml"
  COMMENT "Copy ${PLUGIN_NAME} plugin.yaml")
if (AGENTXX_GGML_AUDIO AND _GGML_AUDIO_RUNTIME)
  # 依赖只放插件自己目录就够：主程序加载插件时用 LOAD_WITH_ALTERED_SEARCH_PATH，
  # 依赖先从这个 DLL 所在目录找（见 cxx_pluginxx/src/loader.cpp）。
  add_custom_command(TARGET ${PLUGIN_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_GGML_AUDIO_RUNTIME}"
      "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
    COMMENT "Copy audiocpp runtime next to ${PLUGIN_NAME}")
  # 语音识别默认用 audio.cpp 内置的 VAD，即 silero_vad：它按“模块目录/assets/...”查找，
  # 所以把这份小资源放在插件目录旁，插件从任何工作目录启动都能找到。
  add_custom_command(TARGET ${PLUGIN_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      "${_GGML_AUDIO_DIR}/assets/framework/models"
      "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/assets/framework/models"
    COMMENT "Copy audio.cpp bundled VAD models next to ${PLUGIN_NAME}")
endif ()
# sd.cpp 自己那份 ggml 放在它的动态库里，和 audiocpp 一样跟着插件目录走
if (AGENTXX_GGML_SD)
  add_custom_command(TARGET ${PLUGIN_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_GGML_SD_RUNTIME}"
      "${AGENTXX_EXEC_INSTALL_PREFIX}/plugins/${PLUGIN_NAME}/"
    COMMENT "Copy stable-diffusion runtime next to ${PLUGIN_NAME}")
endif ()
