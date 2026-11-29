# 设计方案: 平台/编译器宏统一到 XX_*_D

## 1. 背景与目标

现状有两类重复:

1. **CMake 侧重复**: 四个自研库各自有一份 `cmake/xx_platform_macros.cmake`
   (`cxx_utilxx_base` / `cxx_utilxx` / `cxx_pluginxx` / `cxx_pluginxx_ui`),
   四份内容除注释措辞外完全相同; agentxx 顶层 `agent/CMakeLists.txt` 又内联了第三份
   同样的判定 (平台 + 编译器 + MinGW)。
2. **代码侧残留**: 大部分代码已经用 `XX_IS_*_D`, 但仍有一批直接写编译器内置宏的地方
   (约 45 处), 平台/工具链判定因此有两个来源。

目标:

- 判定逻辑只有一份, 其余项目 include 它;
- 代码统一 `XX_IS_*_D`, 例外是导出的 C ABI 接口头 (必须"仅头文件可用",
  不能要求使用方在编译命令里加 `-DXX_IS_*`)。

## 2. 现状调查

### 2.1 现在有几份推导脚本

| 文件 | 情况 |
| --- | --- |
| `cxx_utilxx_base/cmake/xx_platform_macros.cmake` | 本方案保留的唯一一份 |
| `cxx_utilxx/cmake/xx_platform_macros.cmake` | 与 base 只有两行注释不同 |
| `cxx_pluginxx/cmake/xx_platform_macros.cmake` | 同上 (与 cxx_utilxx 那份完全相同) |
| `cxx_pluginxx_ui/cmake/xx_platform_macros.cmake` | 与 base 那份完全相同 |
| `agent/CMakeLists.txt` 120~218 行 | 内联的平台/编译器/MinGW 判定 + agentxx 专有判定 |
| `agent/plugins/cmake/plugin_platform_support.cmake` | 只剩 `agentxx_plugin_platform_gate()` (用 XX_IS_*_D), **没有**本地推导 |

变量 `XX_PLATFORM_COMPILE_DEFINITIONS` 目前由各库在自己 `CMakeLists.txt` 里展开成
编译定义, 又各自在 `agent/lib/CMakeLists.txt:169`、`agent/plugins/CMakeLists.txt:186`
手抄一份 11 行的 `XX_IS_xxx=${XX_IS_xxx}` 列表。

### 2.2 编译定义怎么传给各目标 (确认可行性)

- 三个库 + ui 库: `target_compile_definitions(<target> PUBLIC ${XX_PLATFORM_COMPILE_DEFINITIONS})`
  → 使用方经 `find_package` 的 INTERFACE 也能拿到;
- `agentxx_static` / `agentxx_shared` / obj 目标: `agent/lib/CMakeLists.txt:169` 手抄列表 PUBLIC;
- client / test / benchmark: 链接 `agentxx_static`, 从 INTERFACE 拿到;
- 插件: `agent/plugins/CMakeLists.txt:186` 手抄列表经 `add_compile_definitions` 全局给出。

因此把"手抄列表"改成 `${XX_PLATFORM_COMPILE_DEFINITIONS}` 即可, 取值来源不变。

### 2.3 代码侧残留 (逐处)

| 文件 | 行 | 现在 | 改为 |
| --- | --- | --- | --- |
| `agent/lib/include/agentxx/agent/agent_runner.h` | 19 | `defined(_MSC_VER)` | `XX_IS_MSVC_D` |
| `agent/lib/src/ffi/ffi_runtime.cpp` | 27, 132 | `#ifdef _WIN32` | `XX_IS_WIN_D` |
| `agent/client/src/io/tui/tui_settings.cpp` | 10, 145 | `#ifdef _WIN32` | `XX_IS_WIN_D` |
| `agent/client/src/mode_runners.cpp` | 38, 73 | `#ifdef _WIN32` | `XX_IS_WIN_D` |
| `agent/client/src/util/open_url.cpp` | 16 | `_MSC_VER \|\| __MINGW32__` | `XX_IS_MSVC_D \|\| XX_IS_MINGW_D` |
| `agent/test/core/test_memgrowth.cpp` | 30, 63 | `#ifdef _WIN32` | `XX_IS_WIN_D` |
| 同上 | 39, 229, 352, 389 | `_MSC_VER` (crtdbg) | `XX_IS_MSVC_D` (保留 `defined(_DEBUG)`: 那是 CRT 自己的调试标记, 不是平台判定) |
| `agent/test/core/test_http.cpp` | 45, 1718 | `defined(__linux__)` | `XX_IS_LINUX_D` |
| `agent/test/client/test_thread_id.cpp` | 19, 114 | `#ifdef _WIN32` | `XX_IS_WIN_D` |
| `agent/test/client/test_ftxui_text.cpp` | 124 | `__ANDROID__ \|\| __BIONIC__` | `XX_IS_ANDROID_D` |
| `agent/test/plugin/test_plugin_resources.cpp` | 119 | `defined(__APPLE__)` | `XX_IS_MACOS_D` |
| `agent/plugins/agentxx_planning/agentxx_planning.cpp` | 31, 233 | `#ifdef _WIN32` | `XX_IS_WIN_D` |
| `agent/plugins/agentxx_system/system_impl.h` | 23 | 注释里写 `_MSC_VER` | 改成 `XX_IS_MSVC_D` 的说明 |
| `cxx_utilxx_base/include/utilxx_base/string_util.h` | 30 | `#ifdef _WIN32` | `XX_IS_WIN_D` |
| `cxx_utilxx_base/include/utilxx_base/export.h` | 19, 27, 49 | `_WIN32` / `__GNUC__` / `_MSC_VER` | `XX_IS_WIN_D` / `XX_IS_GCC_D \|\| XX_IS_CLANG_D` / `XX_IS_MSVC_D` |
| `cxx_utilxx_base/src/json.cpp` | 26 | `defined(__APPLE__)` | `XX_IS_MACOS_D \|\| XX_IS_IOS_D` (原判定同时覆盖 iOS 的部署目标) |
| `cxx_utilxx/include/utilxx/export.h` | 19, 27, 49 | 同上 | 同上 |
| `cxx_utilxx/src/net_hub_tls.cpp` | 33, 37, 54 | `_WIN32` | `XX_IS_WIN_D` |
| `cxx_pluginxx/include/pluginxx/export.h` | 19, 27, 49 | 同上 | 同上 |
| `cxx_pluginxx/include/pluginxx/runtime/plugin_thread.h` | 33, 50, 57 | `__linux__` / `__APPLE__` | `XX_IS_LINUX_D` / `XX_IS_MACOS_D \|\| XX_IS_IOS_D` |
| `cxx_pluginxx/src/manifest_targets.cpp` | 217~227 | `_M_ARM64` / `__aarch64__` 等 | 新增的架构宏 `XX_IS_*` |
| `cxx_pluginxx_ui/include/pluginxx/ui/export.h` | 8, 16 | `_WIN32` / `__GNUC__` | `XX_IS_WIN_D` / `XX_IS_GCC_D \|\| XX_IS_CLANG_D` |

### 2.4 例外 (保持内置宏, 不动)

| 文件 | 原因 |
| --- | --- |
| `agent/lib/include/agentxx/ffi_api.h` | FFI C ABI, 外部语言 (Dart 等) 只需这一个头 |
| `agent/lib/include/agentxx/plugin/api/**` (含 `agent_plugin_kit.h`) | 插件接口/SDK 头, 第三方插件按纯头文件使用 |
| `agent/third_party/cxx_pluginxx/include/pluginxx/api/**` (含 `abi.h`) | 插件框架的 C ABI 头 |
| `agent/test/plugin/dso_plugins/test_client_start_fail/*.cpp` | 该测试插件刻意只用纯 C ABI 头 (模拟第三方插件), 不能依赖我们的编译定义 |

### 2.5 架构宏 (新增)

`manifest_targets.cpp` 的上报架构名还需要架构判定, 现在用的是 `_M_ARM64` / `__aarch64__`
一类编译器宏。新增到同一份脚本 (避免又出现一份):

- `XX_IS_X86_64_D` / `XX_IS_X86_32_D` / `XX_IS_ARM64_D` / `XX_IS_ARM32_D` /
  `XX_IS_RISCV64_D` / `XX_IS_LOONGARCH64_D`
- 取值顺序: 上层已传 → 沿用; 否则按 `CMAKE_SYSTEM_PROCESSOR` 归一化
  (`amd64|x86_64|x64` → x86_64, `arm64|aarch64|arm64e` → arm64, `armv7*|arm` → arm32,
  `i386|i686|x86` → x86_32, `riscv64`, `loongarch64`)。
- 同时并进 `XX_PLATFORM_COMPILE_DEFINITIONS`, 使用方自动获得。

## 3. 方案

### 3.1 唯一的一份判定脚本

`cxx_utilxx_base/cmake/xx_platform_macros.cmake`:

- 补架构宏与归一化逻辑, 并进 `XX_PLATFORM_COMPILE_DEFINITIONS`;
- 注释改为"四个自研库 + agentxx + 插件共用", 写明"只补未定义的变量"
  (嵌套构建时上层的取值优先)。

### 3.2 其他项目怎么找到它

本库安装时把该脚本装进包目录, 并在 `cxx_utilxx_baseConfig.cmake.in` 里给出
`CXX_UTILXX_BASE_PLATFORM_MACROS`; 使用方按三步找:

1. 调用方显式传 `-DCXX_UTILXX_BASE_PLATFORM_MACROS=<path>`;
2. 同仓并列源码目录 `<本库>/../cxx_utilxx_base/cmake/xx_platform_macros.cmake`
   (本 superbuild 与"四个仓库并列 clone"的布局都命中);
3. `find_package(cxx_utilxx_base)` 已执行时用 Config 给出的变量;
4. 都没有 → `FATAL_ERROR`, 提示传参 (不退回本地复制)。

`cxx_utilxx` / `cxx_pluginxx` / `cxx_pluginxx_ui` 删掉自己的那份, 用同一段 12 行查找逻辑
include; agentxx 顶层直接 include `third_party/cxx_utilxx_base/cmake/...`;
`agent/plugins/CMakeLists.txt` 也 include (修好"独立构建 plugins 目录"时 XX_IS_* 全为空的问题)。

### 3.3 agentxx 顶层

保留 agentxx 专有判定 (IOCP 开关、Linux io_uring 版本检测、sanitizer 提示、
MinGW 交叉时强制关 hyperscan、"不支持的编译器" 报错), 删掉与之重复的平台/编译器/
MinGW 判定块, 改为 include 共享脚本。

debug/release: `option(XX_IS_RELEASE_D)` 与现有归一化放在 include 之前,
脚本的 `if (NOT DEFINED ...)` 保证不覆盖。

### 3.4 编译定义列表去重

`agent/lib/CMakeLists.txt`、`agent/plugins/CMakeLists.txt` 里手抄的 11 行
`XX_IS_xxx=${XX_IS_xxx}` 改成 `${XX_PLATFORM_COMPILE_DEFINITIONS}`
(变量由共享脚本给出, 含新增的架构宏)。

### 3.5 代码替换

按 2.3 的表逐处替换; 2.4 的例外保持原样并在文件里写明原因 (已有注释的地方补充)。

## 4. 边界与风险

- **第三方库不动**: `third_party/` 下除 `cxx_*` 以外的代码保持原样。
- **C ABI 头不动**: 保证"包含头文件即可编译", 不引入对 `-DXX_IS_*` 的依赖。
- **Cygwin 分支**: `export.h` 里原来的 `|| defined(__CYGWIN__)` 随之内联宏一起消失
  (项目不支持 Cygwin 目标; Cygwin 上会走 GCC 的 visibility 分支, 结果合理)。
- **`_DEBUG` 不是平台宏**: `test_memgrowth.cpp` 的 crtdbg 判定保留 `defined(_DEBUG)`,
  只用 `XX_IS_MSVC_D` 取代 `_MSC_VER`; 否则 RelWithDebInfo (`_DEBUG` 未定义) 会重新
  出现"CRT 宏是空宏导致变量未引用"的 C4101。
- **安装头刷新**: 改 `cxx_utilxx_base` 的脚本要重配; 内层构建目录里缓存了旧脚本路径的情况
  由"三步查找"覆盖。

## 5. 验证

1. Debug 全量重编 (`windows_debug_build.bat`), 要求 0 error;
2. Release 全量重编, 要求 0 error、本项目代码 0 警告 (沿用上一任务的基线);
3. `agentxx_test --log-level warn` 全量跑一遍;
4. 检查编译命令行里 `XX_IS_` 宏齐全 (抽查插件目标与 test 目标);
5. `boundaries` 模块 (有分层/命名规则检查) 必须仍全绿。
