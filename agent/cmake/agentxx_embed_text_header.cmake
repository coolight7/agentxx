# 把文本资源生成为 C++ 头文件 (供插件提示词使用)
#
# 用法 (在 CMakeLists.txt 里 include 本文件后调用):
#   agentxx_embed_text_header(<输入目录> <头文件名> <输出目录> <命名空间>)
#
# - 输入目录下每个 *.txt 生成一个 `inline constexpr std::string_view` 常量,
#   常量名按文件名转驼峰并加 k 前缀 (full_output_arg.txt -> kFullOutputArg)
# - 模板里的 {{name}} 占位由调用方在运行时替换 (见 execute_command_env.h 的 fillPrompt)
# - 文本文件末尾的一个换行不进入常量值; 换行统一转成 LF
#
# 头文件在 CMake 配置阶段生成; 输入目录与文件都登记到 CMAKE_CONFIGURE_DEPENDS,
# 改文本资源后重新构建会触发配置并刷新头文件。
include_guard(GLOBAL)

set(AGENTXX_EMBED_TEXT_HEADER_SCRIPT
    "${CMAKE_CURRENT_LIST_DIR}/agentxx_embed_text_header_impl.cmake")

function(agentxx_embed_text_header input_dir header_name output_dir header_namespace)
  file(GLOB _txt_files CONFIGURE_DEPENDS "${input_dir}/*.txt")
  if (NOT _txt_files)
    message(FATAL_ERROR "[agentxx_embed_text_header] no .txt resource in: ${input_dir}")
  endif ()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_txt_files})
  file(MAKE_DIRECTORY "${output_dir}")
  set(_header "${output_dir}/${header_name}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}"
      "-DINPUT_DIR=${input_dir}"
      "-DOUTPUT_FILE=${_header}"
      "-DHEADER_NAMESPACE=${header_namespace}"
      -P "${AGENTXX_EMBED_TEXT_HEADER_SCRIPT}"
    RESULT_VARIABLE _rc
  )
  if (NOT _rc EQUAL 0)
    message(FATAL_ERROR "[agentxx_embed_text_header] failed (${_rc}): ${_header}")
  endif ()
endfunction()
