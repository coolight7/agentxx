# 实施记录

## 进度

- [x] 现状调查: 四份 `xx_platform_macros.cmake` (内容只在注释上不同) + agentxx 顶层内联一份
- [x] 判定脚本收敛为一份 (`cxx_utilxx_base/cmake/xx_platform_macros.cmake`), 补架构宏
- [x] 三个库删掉自己那份, 改为按"调用方传入 → 同仓并列目录 → 已安装包"查找后 include
- [x] agentxx 顶层、`agent/lib`、`agent/plugins` 改为 include 同一份
- [x] 编译定义列表去重 (`XX_PLATFORM_COMPILE_DEFINITIONS`)
- [x] 代码里的内置平台宏替换为 `XX_IS_*_D` (约 45 处, 保留 C ABI 头例外)
- [x] `boundaries` 新增规则 17 "平台宏" 拦回退
- [x] `boundaries` 新增规则 17 "平台宏" 拦回退 (已用临时探针验证能拦住)
- [x] Debug 验证: `debug_platform3.log` exit=0, 0 error, 本项目代码 0 warning
- [x] Release 验证: `release_platform1.log` exit=0 (5254s), 0 error, 本项目代码 0 warning
      (279 条警告全在 third_party: uchardet / quickjs / codegraph / hyperscan)
- [x] 测试: debug 全量 148 模块 / 44369 通过 / 2 失败 (ffi_c_api 的“回调内提交+取消”用例,
      单跑 487/0 通过, 属既有抖动); **release 全量 148 模块 / 44370 全过**

## 具体改动

### CMake

- `cxx_utilxx_base/cmake/xx_platform_macros.cmake`
  - 定位从"三个自研库共用"改成"全项目唯一一份"; 注释写清查找顺序、不能各自复制的原因,
    以及"纯 C ABI 头例外"的规则;
  - 新增架构判定 `XX_IS_X86_64_D` / `XX_IS_X86_32_D` / `XX_IS_ARM64_D` / `XX_IS_ARM32_D` /
    `XX_IS_RISCV64_D` / `XX_IS_LOONGARCH64_D`: 上层未传时按 `CMAKE_SYSTEM_PROCESSOR`
    归一化 (`amd64|x86_64|x64` / `i[3-6]86|x86` / `aarch64|arm64|arm64e` / `arm|armv[4-9].*` /
    `riscv64` / `loongarch64`);
  - 架构宏并进 `XX_PLATFORM_COMPILE_DEFINITIONS`, 使用方自动获得。
- `cxx_utilxx_base/CMakeLists.txt` + `cmake/cxx_utilxx_baseConfig.cmake.in`:
  脚本随包安装, 并导出变量 `CXX_UTILXX_BASE_PLATFORM_MACROS`。
- `cxx_utilxx` / `cxx_pluginxx` / `cxx_pluginxx_ui`: 删掉本地 `cmake/xx_platform_macros.cmake`,
  改为"调用方传入 → `../cxx_utilxx_base/cmake/...` → 已安装包"三步查找后 include;
  都找不到时 `FATAL_ERROR` 并提示传参 (不退回本地复制)。
- `agent/CMakeLists.txt`: 删掉内联的平台/编译器/MinGW 判定, 改为 include 共享脚本;
  保留 agentxx 自己的判定 (IOCP 开关、Linux io_uring 版本检测、"不支持的编译器" 报错)。
  公共参数 `_AGENTXX_COMMON_CMAKE_ARGS` 增加 `-DCXX_UTILXX_BASE_PLATFORM_MACROS=...`,
  嵌套构建拿到绝对路径, 不依赖并列目录布局。
- `agent/lib/CMakeLists.txt`: 顶部 include 共享脚本 (它作为独立 ExternalProject 配置,
  拿不到顶层变量), 编译定义改用 `${XX_PLATFORM_COMPILE_DEFINITIONS}`。
- `agent/plugins/CMakeLists.txt`: 同样 include 共享脚本 (顺带修好"独立构建 plugins 目录时
  XX_IS_* 全为空, 插件全被平台 gate 跳过"的问题), 编译定义改用它。

### 代码 (统一 XX_IS_*_D)

- lib: `agent_runner.h` (`AGENTXX_NOINLINE`), `ffi/ffi_runtime.cpp` (2 处 getpid/PID)。
- client: `io/tui/tui_settings.cpp` (2), `mode_runners.cpp` (2), `util/open_url.cpp`
  (`_MSC_VER || __MINGW32__` → `XX_IS_MSVC_D || XX_IS_MINGW_D`)。
- test: `test_memgrowth.cpp` (5, 其中 crtdbg 三处写成 `XX_IS_MSVC_D && defined(_DEBUG)`
  —— `_DEBUG` 是 CRT 的调试标记, 不是平台判定, 换成 `XX_IS_DEBUG_D` 会在
  RelWithDebInfo 下重新出现"CRT 宏为空导致变量未引用"的 C4101), `test_http.cpp` (2),
  `test_thread_id.cpp` (2), `test_ftxui_text.cpp` (`__ANDROID__ || __BIONIC__` →
  `XX_IS_ANDROID_D`), `test_plugin_resources.cpp` (`__APPLE__` → `XX_IS_MACOS_D`)。
- plugins: `agentxx_planning.cpp` (2), `agentxx_system/system_impl.h` (注释措辞)。
- cxx_utilxx_base: `utilxx_base/export.h` (导出宏 + 警告开关), `string_util.h` (`windows.h`
  包含段), `src/json.cpp` (`__APPLE__` → `XX_IS_MACOS_D || XX_IS_IOS_D`, 原判定同时覆盖
  iOS 部署目标)。
- cxx_utilxx: `utilxx/export.h`, `src/net_hub_tls.cpp` (3)。
- cxx_pluginxx: `pluginxx/export.h`, `runtime/plugin_thread.h` (3),
  `src/manifest_targets.cpp` 的架构上报改用新宏。
- cxx_pluginxx_ui: `pluginxx/ui/export.h` (2)。

### 例外 (保持编译器内置宏)

| 文件 | 原因 |
| --- | --- |
| `lib/include/agentxx/ffi_api.h` | FFI C ABI, 外部语言只需要这一个头 |
| `lib/include/agentxx/plugin/api/**` | 插件接口/SDK 头 (含 `agent_plugin_kit.h`) |
| `third_party/cxx_pluginxx/include/pluginxx/api/**` | 插件框架 C ABI 头 (含 `abi.h`) |
| `test/plugin/dso_plugins/**` | 刻意只用纯 C ABI 头的测试插件 (模拟第三方插件) |

### 测试

- `boundaries` 新增规则 17 "平台宏": 扫 `lib` / `client` / `test` / `benchmark` / `plugins`
  与四个 `cxx_*` 目录的源文件, 只看 `#if` / `#elif` 指令行, 命中拦截名单
  (`_WIN32` / `_MSC_VER` / `__linux__` / `__APPLE__` / `__ANDROID__` / `__GNUC__` /
  `__clang__` / `__MINGW32__` / `_M_X64` / `_M_ARM*` / `_M_IX86` / `__x86_64__` /
  `__aarch64__` / `__i386__` / `__arm__` / `__riscv` / `__loongarch64`) 即报;
  例外路径按前缀放行; 标识符边界判定避免 `_WIN32_WINNT` 一类误报;
  规则表数量断言 16 → 17, 另加扫描量下限 300 个文件。

## 验证数据

| 构建 | 日志 | 结果 | 本项目代码警告 |
| --- | --- | --- | --- |
| Debug (ASan) 增量 | `debug_platform3.log` | exit=0 (98s) | 0 |
| Release (LTO) 增量 | `release_platform1.log` | exit=0 (5254s) | 0 (279 条全为第三方) |

测试:

- debug 全量: 148 个模块, `passed=44369 failed=2`, 失败的两条都在 `ffi_c_api`
  (回调线程内 `agentxx_ffi_call` + `call_cancel` 返回 -999); 单跑该模块两次都是
  `passed=487 failed=0`, 属既有的顺序/时序相关抖动, 与本次改动无关;
- release 全量: 148 个模块, `passed=44370 failed=0` (`test_release.log`, exit=0);
- release 定向: `boundaries` / `plugin_runtime` / `plugin_sdk` / `plugin_bridge` /
  `plugin_host_mount` / `ffi_c_api` / `regex` / `string_util` 共 2392 条断言全过;
- 规则 17 有效性: 临时放一个 `#if defined(_WIN32)` 探针文件 → `boundaries` 报
  `规则 17: 平台宏` 并定位到行, 删除后 22/22 通过。

1. **子模块被合到新 ABI, 与本仓代码不匹配 (与本任务无关的既有问题)**:
   任务进行中 `cxx_pluginxx` 被合到上游 main, `PluginxxHostVtable` 前面多了
   `struct_size` / `version` 两个表头字段 (`alloc` 偏移 0 → 8), 并新增
   `pluginxx_host_vtable_usable/alloc/free/query_interface` 与
   `PLUGINXX_HOST_VTABLE_VERSION` 等。本仓 8 处 `PluginxxHostVtable` 初始化
   (lib 两处主程序表 + 测试 6 处) 与 `test/plugin/test_plugin_abi_c17.c` 的偏移断言
   还是旧布局, 编译直接失败。已按新头补齐 (表头两字段 + 断言 0/4/8/16/24),
   未改动上游或接口语义; 上游新增的 `pluginxx_host_*` 入口未强制替换我们现有的
   `host->vtable->xxx` 直调 (行为不变)。
2. `agent/lib` 是独立 ExternalProject (SOURCE_DIR 就是 `agent/lib`), 顶层那个
   `XX_PLATFORM_COMPILE_DEFINITIONS` 传不进来; 最初直接用变量会导致编译定义全空,
   所以改成在 `agent/lib/CMakeLists.txt` 顶部自己 include 共享脚本。
3. 首次改 `test_http.cpp` 时把整段 `__linux__` 块替换成了占位文字 (编辑工具的
   old_str 写错), 立即发现并改回真内容; 提醒: 替换整块时要一次写全。
4. 内层构建用安装目录里的头 (`agentxx-project-install/include`), 只编内层目录不会
   刷新它; 这类改动要跑顶层构建 (install 步骤) 才能生效。
