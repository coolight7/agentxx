# 由 audio.cpp 的独立构建通过 CMAKE_PROJECT_INCLUDE 引入。
#
# 它的一部分模型源码，例如 pocket_tts 的 assets，直接写着 UTF-8 文本，MSVC 默认按
# 本地代码页解码，会报“常量中的字符太多”“字符串字面量中的换行符”这类错误。
# 上游只给个别模型目标加了 /utf-8，这里对整个构建统一加，避免逐个模型补。
if (MSVC)
  add_compile_options(/utf-8)
endif ()

# ggml 的 Vulkan 着色器生成器是构建时再配置的嵌套 CMake 工程，它的目录默认排在构建
# 目录深处；路径一长，MSBuild 的文件跟踪器就打不开跟踪日志，会报 FTK1011。放到靠上的
# 短目录里。
set_property(DIRECTORY PROPERTY EP_BASE "${CMAKE_BINARY_DIR}/ep")
