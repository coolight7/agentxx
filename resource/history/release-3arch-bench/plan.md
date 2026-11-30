# 设计与实施计划

## 1. 背景与现状

- README「实测性能」两张表: 内存表只有 Windows/Linux/Macos 三行 (macOS 数据为
  2026/09/17 批次, 且 20M~2G 五档为空), 体积表没有 iOS 行; macOS 只有 arm64 一份,
  Intel 没有数据。
- 基准程序 `agentxx_benchmark` 的资源场景 (`resource_real_tui` / `resource_tui_longctx`)
  在 Linux 读 `/proc`, Windows 用 `ProcessMemoryCountersEx` + 逐页扫描;
  **macOS/iOS 落到 Linux 分支**, `readWholeFile("/proc/...")` 恒为空 →
  `ProcMemDetail.valid = false` → 报告里 RSS/私有全是 0。
- 构建脚本: `agent/script/macos_release_build.sh` 只编本机架构; 没有 iOS 脚本,
  顶层 CMake 里 iOS 的平台宏、插件平台门都有, 但没有实际跑通过。

## 2. 方案

### 2.1 基准程序支持 macOS 内存采样 (`agent/benchmark/bench_mem_probe.h`)

`sampleProcMemDetail()` 新增 `#elif XX_IS_MACOS_D || XX_IS_IOS_D` 分支:

| 指标 | 取法 |
|---|---|
| RSS / 峰值 RSS / 虚拟大小 | `task_info(MACH_TASK_BASIC_INFO)` 的 `resident_size` / `resident_size_max` / `virtual_size` |
| 私有 (≈ top 的 RES-SHR) | `task_info(TASK_VM_INFO)` 的 `internal` (不与其它进程共享的字节) |
| 文件/共享映射 | 同上 `external` |
| 线程数 | `task_threads()` (取完 `vm_deallocate`) |
| fd 数 | `proc_pidinfo(PROC_PIDLISTFDS)` (仅 macOS) |
| 堆在用/申请量 | `malloc_zone_statistics(malloc_default_zone())` 的 `size_in_use` / `size_allocated` |
| 其它进程 | `proc_pidinfo(PROC_PIDTASKINFO)` (仅 macOS) |

CPU 时间同样加平台分支: 自身用 `MACH_TASK_BASIC_INFO` 的 user/system time,
其它进程用 `PROC_PIDTASKINFO` 的 `pti_total_user/system`; `trimReclaimableMB()`
在 macOS 走 `malloc_zone_pressure_relief`。

校验: 与 `ps -o rss` (80.6M vs 采样 80.9M)、`footprint` 的 Physical footprint
(57.3M vs 采样 59.1M) 对齐。

### 2.2 macOS arm64 release

`cmake -B build/macos-release` 带 `AGENTXX_BUILD_CLIENT/BENCHMARK=ON`、`TEST=OFF`
(基准与体积数据都用不到测试程序, 省一半编译时间与磁盘)。插件随嵌套 lib 构建一并产出。

基准运行 (真实 TUI 需要终端, 用 `script -q /dev/null` 提供 pty; 进程放独立 session
以免被工具超时杀掉):

```bash
AGENTXX_REAL_TUI_PLUGINS=1 ./agentxx_benchmark resource_real_tui   # 启动 / 100K / 200K
AGENTXX_REAL_TUI_PLUGINS=0 ./agentxx_benchmark resource_real_tui   # 不加载插件
./agentxx_benchmark resource_tui_longctx                           # 20M/100M/200M/1G/2G
```

取样点取报告的「私有」列 (README 的 macOS TIP 是 `top` 的 RES-SHR 口径),
它等于 macOS `footprint` 工具的 Physical footprint。

### 2.3 macOS x86_64 release

- 依赖: `third_party/OpenSSL-macos-build-x86_64`
  (`./Configure no-shared darwin64-x86_64-cc`)。Boost 只有头文件参与编译
  (`otool -L agentxx` 无 boost 动态库), 复用 arm64 的 `boost-macos-build-release`。
- 工具链: 临时 toolchain 文件设 `CMAKE_OSX_ARCHITECTURES=x86_64`, 经
  `CMAKE_TOOLCHAIN_FILE` 传入 —— 顶层会把它转给嵌套 ExternalProject, 否则
  fmt/zstd/curl/sqlite/quickjs 等会按 arm64 编译, 链接期就炸。
- hyperscan 关闭 (arm64 主机上没有 ragel 与 x86 目标依赖; 与 arm64 构建保持一致)。
- 运行: Rosetta 2 (`arch -x86_64` 不需要, 系统自动接管), 基准命令同 2.2。

### 2.4 iOS arm64 release

- 工具链: `CMAKE_SYSTEM_NAME=iOS` + `CMAKE_OSX_SYSROOT=iphoneos` +
  `CMAKE_OSX_ARCHITECTURES=arm64` + 部署目标 15.0。
- 只编库与插件: `AGENTXX_BUILD_CLIENT/TEST/BENCHMARK=OFF`。
- 依赖: OpenSSL `ios64-xcrun` (`third_party/OpenSSL-macos-build-ios`), Boost 头文件复用。
- 插件按各自 `agentxx_plugin_platform_gate` 声明裁剪 (filesystem / execute_command /
  system_monitor 未声明 ios, 会自动跳过)。
- 没有可运行的环境, 因此只出产物与体积, 不产出内存数据。

### 2.5 README 更新

- 内存表: 新增/替换 Macos 行, 按「私有 (RES-SHR)」口径填 启动 / 100K / 200K /
  20M / 100M / 200M / 1G / 2G / 不加载插件; 若 x86_64 数据可用, 增加一行区分架构。
- 体积表: 补 Macos 列按 arm64 重新测量, 新增 iOS 行。
- 插件体积表: 重写 Macos 列, 新增 iOS 列。

## 3. 边界与风险

- 基准程序自身 (mock LLM + 场景装配) 有固定开销, 与「真实 agentxx 进程」不同;
  README 里注明数据来自基准采样点, 口径 = 私有页。
- x86_64 走 Rosetta, 运行耗时不具参考价值, 只用内存数据。
- iOS 产物不可运行 (无设备/模拟器流程), 只报体积。
- 磁盘: 三份构建目录各 5~8 GB, 25 GB 可用; 按 arm64 → x86_64 → iOS 顺序做,
  每份测完只保留 `exec/` 产物, 删除构建目录。

## 4. 分步实施

1. 基准程序 macOS 采样实现 + 编 `agentxx_benchmark` 目标, 用 `resource_real_tui` 验证数值;
2. macOS arm64 release 编译 + 插件 + strip (`-S -x`) + 体积;
3. arm64 三个基准运行 → 内存数据;
4. x86_64 OpenSSL 依赖 + release 编译 + 两个基准运行;
5. iOS 工具链 + OpenSSL + release 编译;
6. README 两张表 + 插件表更新 (中英文 README 同步);
7. `resource/history/release-3arch-bench/work.md` 补验证清单。

## 5. 验证

- 基准报告里 `rssMB` / `privateMB` 与 `ps` / `footprint` 对齐;
- 体积用 `stat` 比对, 与构建脚本 strip 后的实际文件一致;
- 产物可运行: `agentxx --version`、`agentxx_benchmark --list`、
  `agentxx tui` 由人工在真机确认 (本次只做前两项);
- `agentxx_test` 未参与本次 release 构建 (与数据无关)。
