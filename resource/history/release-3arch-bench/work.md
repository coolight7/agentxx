# 实施记录

## 进度

- [x] 基准程序 macOS 内存/CPU 采样 (bench_mem_probe.h)
- [x] macOS arm64 release 编译 (client + benchmark + 插件), strip 后体积
- [x] macOS arm64 基准: real_tui (含插件 / 不含插件)、tui_longctx 五档
- [x] macOS x86_64 release 编译 (含 OpenSSL / Boost x86_64 依赖)
- [x] macOS x86_64 基准 (Rosetta 下)
- [x] iOS arm64 release 编译 (库 + 插件)
- [x] 新增 iOS / macOS x86_64 构建脚本
- [x] README (zh-cn / en) 内存表、体积表、插件表更新

## 1. 基准程序的 macOS 采样

改 `agent/benchmark/bench_mem_probe.h`:

- `sampleProcMemDetail()` 新增 `#elif XX_IS_MACOS_D || XX_IS_IOS_D`
  - 自身: `task_info(MACH_TASK_BASIC_INFO)` → RSS / 峰值 RSS / 虚拟大小;
    `task_info(TASK_VM_INFO)` → `internal` (私有, 口径 ≈ top 的 RES-SHR) / `external`;
    `task_threads` → 线程数; `proc_pidinfo(PROC_PIDLISTFDS)` → fd;
    `malloc_zone_statistics` → 堆在用/申请量
  - 其它进程: `proc_pidinfo(PROC_PIDTASKINFO)`
- `procCpuTimeMs()` 同样分平台: 自身用 `MACH_TASK_BASIC_INFO` 的 user/system time,
  其它进程用 `pti_total_user/system`
- `trimReclaimableMB()` 在 macOS 走 `malloc_zone_pressure_relief`

字段名踩坑: 内核结构里是 `task_vm_info.internal` / `.external` (字节),
不是 `internal_page_count` (macOS 26 SDK 里没有这个字段)。

验证 (2G 档运行中, 同时抓外部工具):

| 工具 | 值 | 采样 |
|---|---|---|
| `ps -o rss` | 80,656 KB (78.8M) | RSS 80.98M |
| `footprint` (Physical footprint) | 57.3M | 私有 59.12M |

CPU 采样同理可用 (`-1.0` 是"未开启窗口采样"的占位, 采样点显示 0.0 属正常)。

## 2. macOS arm64 release

- 依赖: 复用 `third_party/boost-macos-build-release` 与 `OpenSSL-macos-build` (arm64)。
- 配置: `AGENTXX_BUILD_CLIENT=ON` / `BENCHMARK=ON` / `TEST=OFF`、`HYPERSCAN=OFF`、
  `CMAKE_BUILD_TYPE=Release`、`XX_IS_RELEASE_D=1`。全量编译约 10 分钟 (8 核, `--parallel 5`)。
- 体积 (strip 后):

| 文件 | 大小 |
|---|---|
| `agentxx` | 24.91M |
| `libagentxx.dylib` | 19.90M |
| `libagentxx_static.a` | 85.90M |

- 插件 (MiB): chatbot 7.33 / codegraph 38.13 / execute_command 1.99 / filesystem 2.57 /
  javascript_engine 1.69 / llm_uncensored 0.40 / math 0.50 / planning 0.78 /
  rag_search 1.74 / string 1.83 / system 0.51 / system_monitor 0.87 / websearch 1.77;
  示例插件 example_* 0.23~0.86。
  macOS 上未编译: computer_use / screen_capture / text_selection_monitor (仅 Windows)、
  audio_stream (无平台实现)。
- strip 说明: 脚本原本 `strip -S` 只去调试信息 (39.24M), 加 `-x` (去本地符号) 后 24.91M;
  改动已写进 `agent/script/macos_release_build.sh`, 裁剪后照旧 ad-hoc 重签名。
  `agentxx --version` 与 `agentxx_benchmark string_util` 在裁剪后均正常。

## 3. macOS arm64 基准 (私有 = macOS footprint)

报告: `agent/build/macos-release/exec/bench/bench_20261130_120152.*` (real_tui)、
`bench_20261130_120412.*` (longctx)、`bench_20261130_120830.*` (real_tui 无插件)。

| 采样点 | RSS | 私有 | 峰值 RSS | 堆在用 | 线程 |
|---|---|---|---|---|---|
| startup_ready (含 5 插件) | 23.31 | 7.83 | 23.33 | 1.17 | 15 |
| startup (首轮对话后) | 28.39 | 9.19 | 28.41 | 1.94 | 25 |
| ctx100k | 32.84 | 12.78 | 32.86 | 4.57 | 25 |
| ctx200k | 36.83 | 16.72 | 36.84 | 6.42 | 25 |
| startup_ready (不加载插件) | 18.34 | 6.27 | 18.34 | 0.77 | 15 |

长上下文五档 (history 模式, 2MB 真实轮次 + 注入历史; 会话库落盘 27.9M→2.14G):

| 采样点 | 累计内容 | RSS | 私有 | 峰值 RSS | 堆在用 | 帧均 |
|---|---|---|---|---|---|---|
| ctx20mb | 20.0MB | 80.91 | 59.06 | 80.92 | 13.26 | 0.025 ms |
| ctx100mb | 100.0MB | 80.92 | 59.06 | 80.94 | 13.30 | 0.021 ms |
| ctx200mb | 200.0MB | 80.92 | 59.06 | 80.94 | 13.33 | 0.021 ms |
| ctx1gb | 1.00GB | 80.97 | 59.11 | 80.98 | 13.36 | 0.023 ms |
| ctx2gb | 2.00GB | 80.98 | 59.12 | 81.00 | 13.40 | 0.026 ms |

说明: 20M 起就已经到平台 (注入 2GB 与注入 18MB 的常驻一致)。
`process_base` 9.39 → `agent_init_done` 20.58 → `warmup_turn_done` 25.27 →
`ctx20mb` 80.92, 之后五档只差 0.06MB。macOS 上堆不主动归还系统
(`footprint` 里 MALLOC_SMALL 占大头), 所以数值明显高于 Windows 同场景。

运行方式: 真实 TUI 需要终端, 用 `script -q /dev/null` 提供 pty, 进程放独立 session。

## 4. macOS x86_64

- OpenSSL x86_64: `./Configure no-shared darwin64-x86_64-cc` → `third_party/OpenSSL-macos-build-x86_64`
  (源码内构建, `make distclean` 后用同一份源码目录, arm64 产物在 `OpenSSL-macos-build` 不受影响)。
- Boost: arm64 那份只有头文件可用, 链接期需要 `libboost_process.a` 等 6 个静态库
  (arm64 的会被 ld 按架构忽略, 报 `Undefined symbols`)。x86_64 版用 b2 单独编到
  `third_party/boost-macos-build-release-x86_64`:
  `architecture=x86 address-model=64 --with-atomic --with-container --with-context
  --with-date_time --with-filesystem --with-process`。
  另外嵌套构建的 `Boost_DIR` 是 CMakeCache 里的值, 顶层换 `-DBOOST_ROOT` 不会改写它 ——
  本次为省一次全量重编, 把 arm64 目录里的这 7 个 `.a` 用 `lipo -create` 合成 arm64+x86_64
  的通库; 新脚本 `macos_x64_release_build.sh` 用独立 BOOST_ROOT 的全新构建目录, 不需要这一步。
- 工具链: 临时 `macos-x86_64.cmake` 设 `CMAKE_OSX_ARCHITECTURES=x86_64`; 顶层会把
  `CMAKE_TOOLCHAIN_FILE` 转给嵌套 ExternalProject, 依赖库因此也是 x86_64。
- 体积 (strip 后): `agentxx` 27.73M, `libagentxx.dylib` 21.96M; 插件比 arm64 大 5%~25%
  (codegraph 38.42 / chatbot 8.07 / filesystem 2.82 / execute_command 2.22 / websearch 1.93 /
  javascript_engine 1.92 / rag_search 1.91 / string 2.02 / system_monitor 1.05 / planning 0.94 /
  system 0.65 / math 0.62 / llm_uncensored 0.52)。
- 运行: 本机经 Rosetta 2 直接跑 (`./agentxx --version` → `Agentxx v2026.1011.0`)。
- 基准 (私有, MB; 与 arm64 同一套命令):

| 采样点 | RSS | 私有 | 峰值 RSS |
|---|---|---|---|
| startup_ready (5 插件) | 20.93 | 8.06 | 20.94 |
| startup | 28.44 | 10.04 | 28.45 |
| ctx100k | 33.50 | 14.74 | 33.51 |
| ctx200k | 39.31 | 20.53 | 39.32 |
| startup_ready (不加载插件) | 16.05 | 7.52 | 16.06 |
| ctx20mb | 101.20 | 79.88 | 101.21 |
| ctx100mb | 106.63 | 85.28 | 106.64 |
| ctx200mb | 106.64 | 85.29 | 106.65 |
| ctx1gb | 125.21 | 103.86 | 125.22 |
| ctx2gb | 125.22 | 103.87 | 125.23 |

- Rosetta 下数值明显高于 arm64 原生: 翻译后的代码页与 JIT 缓存计入私有页,
  且长上下文跑到 1G/2G 时翻译代码更多 (20M→2G 不是一条平线, 而是两段台阶)。
  原生 Intel 机器的真实值会更低, README 里已注明“经 Rosetta 2 运行, 含翻译代码”。

## 5. iOS arm64

- OpenSSL iOS: `./Configure no-shared ios64-xcrun` → `third_party/OpenSSL-macos-build-ios`
  (`xcrun -sdk iphoneos cc -arch arm64`), 产物 `libssl.a/libcrypto.a` 为 arm64。
- 工具链: `CMAKE_SYSTEM_NAME=iOS` + `iphoneos` sysroot + `arm64` +
  `CMAKE_OSX_DEPLOYMENT_TARGET=16.4`; 顶层会把工具链文件转给嵌套依赖。
- 只编库与插件: `AGENTXX_BUILD_CLIENT/TEST/BENCHMARK=OFF`; `libagentxx.dylib` 的
  `LC_BUILD_VERSION` 为 `platform 2` (iOS) / `minos 16.4` / `sdk 26.5`, 插件同;
  没有 `agentxx` 可执行文件 (它属于 client 目标)。
- 体积 (strip 后): `libagentxx.dylib` 19.81M, `libagentxx_static.a` 83.50M;
  插件: chatbot 7.31 / js_engine 1.69 / rag_search 1.73 / string 1.83 / websearch 1.77 /
  planning 0.78 / system 0.51 / math 0.48 / llm_uncensored 0.38 (MiB)。

### 为编过 iOS 修的三个问题

1. **`std::from_chars` 的浮点重载要 iOS 26**
   (`cxx_pluginxx/src/manifest.cpp`, 清单 YAML→JSON 标量转换): 改成 `strtod` + 整段消耗判定,
   整数仍用 `from_chars`。顺带覆盖了 `+1.5` 这类 from_chars 不接受、strtod 接受的写法。
2. **`std::to_chars` 的浮点重载要 iOS 16.3** (neograph 的 canonical JSON):
   不改编第三方代码, 把部署目标提到 16.4 (对外说明也会同步)。
3. **httplib 在 Apple 平台默认读 macOS 钥匙串根证书**
   (`SecTrustCopyAnchorCertificates`, iOS 上没有): 顶层 CMake 对 iOS 追加
   `-DCPPHTTPLIB_DISABLE_MACOSX_AUTOMATIC_ROOT_CERTIFICATES=1`。
4. **codegraph 编译不过** (FSEvents 只有 macOS 有): iOS 构建关闭该插件
   (`-DAGENTXX_ENABLE_PLUGIN_CODEGRAPH=OFF`); filesystem / execute_command /
   system_monitor 本来就没在插件平台门里声明 ios, 自动跳过。

## 6. 构建脚本

- `agent/script/macos_release_build.sh`: strip 改为 `strip -S -x` (体积 39.2M → 24.9M),
  仍照旧 ad-hoc 重签名。
- 新增 `agent/script/macos_x64_release_build.sh`: 在 Apple Silicon 上产 x86_64 产物
  (自动准备 x86_64 Boost/OpenSSL 与工具链文件); 本机是 Intel 时转交 macos_release_build.sh。
- 新增 `agent/script/ios_release_build.sh`: 生成 iOS 工具链文件、按需自建 iOS OpenSSL、
  只编库与插件并 strip。两个脚本都用现有构建目录跑过一遍 (增量) 验证。

## 7. 验证与遗留

- 基准程序 macOS 采样与 `ps` / `footprint` 对齐 (见第 1 节)。
- arm64 / x86_64 / iOS 三份产物 `file`、`otool -l` 架构与平台都对;
  arm64 与 x86_64 的 `agentxx --version`、`agentxx_benchmark --list|string_util` 正常。
- **测试**: 为了核对 `cxx_pluginxx/src/manifest.cpp` 的改动, 在 arm64 构建目录加了
  `AGENTXX_BUILD_TEST=ON` 编出 `agentxx_test` (release) 并跑了
  `plugin_sdk` / `plugin_runtime` / `plugin_multi_mount` / `client_plugins`:
  1971 通过 / 2 失败, 失败都在 `client_plugins` 第 36 段 (工具行内容: 期望 1 次生成、
  实际 2 次且第一次没有 `part` 变量)。把 manifest.cpp 还原成 `from_chars` 版本、
  重新编译后**同样失败** → 与本改动无关, 是 macOS 上遗留的用例问题
  (同一段日志里能看到 `destroy entry finished` 超时被保留加载的插件实例,
  怀疑与卸载时序有关, 本次不处理)。
- 确认过 objcet 一致性: 那次还原/还原回来后重新 `strip -S -x` 的产物体积与 README 写入值
  完全一致 (`agentxx` 24.91M / `libagentxx.dylib` 19.90M / 插件同上表)。
- 原始基准报告 (JSON + MD) 存在 `resource/history/release-3arch-bench/bench/`:
  `macos-arm64_real_tui` / `macos-arm64_longctx` / `macos-arm64_real_tui_noplugins` /
  `macos-x86_64_*` 六份。
- 遗留 (本次未做):
  - macOS 模块级内存分解 (`smaps` 那套) 仍是 Linux/Windows 专属, macOS 报告里显示“分解不可用”。
  - `xx_platform_macros.cmake` 的架构判定取 `CMAKE_SYSTEM_PROCESSOR`, macOS 跨架构编译时
    仍是主机架构 (日志里 `arch: arm64=1`); 不影响本工程 (没有代码用 arch 宏),
    但开 x86_64 hyperscan 前要先修。
  - iOS 的 `manifest.cpp` 修复在 **cxx_pluginxx 子模块**里, 需要在该子模块单独提交
    (主仓再更新子模块指针), 否则换机器 clone 后 iOS 又编不过。
  - `client_plugins` 第 36 段的 2 个失败为既有问题 (见上)。
  - iOS 只在编译层面验证 (无真机/模拟器运行验证)。


