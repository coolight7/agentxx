# 脚本模式入口: 读取 INPUT_DIR 下的 *.txt, 生成 OUTPUT_FILE 头文件
# 由 agentxx_embed_text_header.cmake 在配置阶段经 cmake -P 调用
if (NOT DEFINED INPUT_DIR OR NOT DEFINED OUTPUT_FILE OR NOT DEFINED HEADER_NAMESPACE)
  message(FATAL_ERROR "INPUT_DIR / OUTPUT_FILE / HEADER_NAMESPACE are required")
endif ()

file(GLOB _files "${INPUT_DIR}/*.txt")
list(SORT _files)
if (NOT _files)
  message(FATAL_ERROR "no .txt resource in: ${INPUT_DIR}")
endif ()

get_filename_component(_out_dir "${OUTPUT_FILE}" DIRECTORY)
file(MAKE_DIRECTORY "${_out_dir}")

set(_body "// 生成物, 不要手改: 由 agent/cmake/agentxx_embed_text_header.cmake 根据文本资源生成\n")
string(APPEND _body "#pragma once\n")
string(APPEND _body "#include <string_view>\n\n")
string(APPEND _body "namespace ${HEADER_NAMESPACE} {\n")

foreach(_file IN LISTS _files)
  get_filename_component(_stem "${_file}" NAME_WE)
  string(REPLACE "_" ";" _words "${_stem}")
  set(_name "k")
  foreach(_word IN LISTS _words)
    string(SUBSTRING "${_word}" 0 1 _first)
    string(TOUPPER "${_first}" _first)
    string(SUBSTRING "${_word}" 1 -1 _rest)
    string(APPEND _name "${_first}${_rest}")
  endforeach ()

  file(READ "${_file}" _text)
  string(REPLACE "\r\n" "\n" _text "${_text}")
  # 文本文件末尾的换行属于文件行尾, 不进入模板正文
  string(REGEX REPLACE "\n$" "" _text "${_text}")

  # 原始字符串分隔符不能出现在正文里; 出现了就换一个更长的
  set(_delim "AGENTXX_TEXT")
  set(_suffix 0)
  while (TRUE)
    string(FIND "${_text}" ")${_delim}\"" _hit)
    if (_hit EQUAL -1)
      break()
    endif ()
    math(EXPR _suffix "${_suffix} + 1")
    set(_delim "AGENTXX_TEXT_${_suffix}")
  endwhile ()

  string(APPEND _body
    "inline constexpr std::string_view ${_name} = R\"${_delim}(${_text})${_delim}\";\n")
endforeach ()

string(APPEND _body "} // namespace ${HEADER_NAMESPACE}\n")
file(WRITE "${OUTPUT_FILE}" "${_body}")
