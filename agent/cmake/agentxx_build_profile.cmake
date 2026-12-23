# 构建配置预设: 按 -DAGENTXX_BUILD_PROFILE=<名字> 给出一套开关默认值
#
# 平台构建脚本只传 -DAGENTXX_BUILD_PROFILE=<名字> 与平台特有参数 (工具链文件、
# 依赖目录、生成器等); 各平台通用的开关集中在这里维护。
# 用户显式在命令行传了某个变量 (-DAGENTXX_BUILD_TEST=OFF 等) 时保留用户的值。
#
# 行格式 (使用 | 分隔, 避免与 CMake 列表的 ; 混淆):
#   名字|BUILD_CLIENT|BUILD_TEST|BUILD_BENCHMARK|ENABLE_HYPERSCAN|ENABLE_BOOST_PROCESS|
#   ENABLE_PCH|XX_IS_RELEASE_D|CMAKE_BUILD_TYPE|ENABLE_MIMALLOC|MIMALLOC_LINK|
#   ENABLE_PLUGIN_CODEGRAPH|LINKER

set(_agentxx_build_profile_rows
  "linux-debug|ON|ON|OFF|ON|ON|OFF|0|Debug|OFF|STATIC|ON|auto"
  "linux-release|ON|ON|ON|ON|ON|ON|1|Release|OFF|STATIC|ON|auto"
  "macos-debug|ON|ON|OFF|ON|ON|OFF|0|Debug|OFF|STATIC|ON|auto"
  "macos-release|ON|ON|ON|ON|ON|ON|1|Release|OFF|STATIC|ON|auto"
  "macos-x64-release|ON|OFF|ON|OFF|ON|ON|1|Release|OFF|STATIC|ON|auto"
  "ios-release|OFF|OFF|OFF|OFF|OFF|ON|1|Release|OFF|STATIC|OFF|auto"
  "android-release|ON|OFF|OFF|OFF|ON|ON|1|Release|OFF|STATIC|ON|auto"
  "cross-windows-release|ON|ON|ON|OFF|ON|ON|1|Release|OFF|STATIC|ON|bfd"
  "windows-debug|ON|ON|OFF|ON|ON|ON|0|Debug|OFF|SHARED|ON|auto"
  "windows-release|ON|ON|ON|ON|ON|ON|1|Release|OFF|SHARED|ON|auto"
)

function(_agentxx_profile_set_cache name value type)
  if (NOT DEFINED ${name})
    set(${name} "${value}" CACHE ${type} "" FORCE)
  endif ()
endfunction()

function(agentxx_apply_build_profile)
  if (NOT DEFINED AGENTXX_BUILD_PROFILE OR "${AGENTXX_BUILD_PROFILE}" STREQUAL "")
    return()
  endif ()
  set(_profile "${AGENTXX_BUILD_PROFILE}")
  set(_known "")
  set(_matched FALSE)
  foreach (_row IN LISTS _agentxx_build_profile_rows)
    string(REPLACE "|" ";" _cols "${_row}")
    list(GET _cols 0 _name)
    list(APPEND _known "${_name}")
    if (NOT _name STREQUAL _profile)
      continue()
    endif ()
    set(_matched TRUE)
    list(GET _cols 1 _client)
    list(GET _cols 2 _test)
    list(GET _cols 3 _bench)
    list(GET _cols 4 _hyper)
    list(GET _cols 5 _boost_proc)
    list(GET _cols 6 _pch)
    list(GET _cols 7 _release)
    list(GET _cols 8 _build_type)
    list(GET _cols 9 _mimalloc)
    list(GET _cols 10 _mimalloc_link)
    list(GET _cols 11 _codegraph)
    list(GET _cols 12 _linker)
    break()
  endforeach ()
  if (NOT _matched)
    string(REPLACE ";" ", " _known_text "${_known}")
    message(FATAL_ERROR
      "[agentxx] 未知的构建配置 AGENTXX_BUILD_PROFILE=${_profile} (可用: ${_known_text})")
  endif ()

  _agentxx_profile_set_cache(AGENTXX_BUILD_CLIENT "${_client}" BOOL)
  _agentxx_profile_set_cache(AGENTXX_BUILD_TEST "${_test}" BOOL)
  _agentxx_profile_set_cache(AGENTXX_BUILD_BENCHMARK "${_bench}" BOOL)
  _agentxx_profile_set_cache(AGENTXX_ENABLE_HYPERSCAN "${_hyper}" BOOL)
  _agentxx_profile_set_cache(AGENTXX_ENABLE_BOOST_PROCESS "${_boost_proc}" BOOL)
  _agentxx_profile_set_cache(AGENTXX_ENABLE_PCH "${_pch}" BOOL)
  _agentxx_profile_set_cache(XX_IS_RELEASE_D "${_release}" BOOL)
  _agentxx_profile_set_cache(CMAKE_BUILD_TYPE "${_build_type}" STRING)
  _agentxx_profile_set_cache(AGENTXX_ENABLE_MIMALLOC "${_mimalloc}" BOOL)
  _agentxx_profile_set_cache(AGENTXX_MIMALLOC_LINK "${_mimalloc_link}" STRING)
  _agentxx_profile_set_cache(AGENTXX_ENABLE_PLUGIN_CODEGRAPH "${_codegraph}" BOOL)
  _agentxx_profile_set_cache(AGENTXX_LINKER "${_linker}" STRING)
  message("[agentxx] Build profile: ${_profile}")
endfunction()

agentxx_apply_build_profile()
unset(_agentxx_build_profile_rows)
