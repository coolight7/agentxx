# macOS arm64 / macOS x86_64 / iOS arm64 release 编译 + TUI 五档长上下文基准

## 基准

- 日期：2026-11-30
- 提交：`edb4b440`
- 难度：B
- 分类：基准

## 目标

1. 编译三份 release 产物: macOS arm64 (本机)、macOS x86_64 (Intel 兼容)、iOS arm64;
2. 对能运行的两种 macOS 产物各跑一遍 TUI 长上下文基准 (累计内容 20M/100M/200M/1G/2G)
   与 real_tui 采样点, 采集常驻内存;
3. 把体积 (agentxx / libagentxx / 各插件动态库) 与内存数据更新到 `README.md`。

## 结论

- 三份 release 产物全部编译通过 (2026/11/30, 基线 commit `edb4b440`):
  macOS arm64 (`agent/build/macos-release/exec`)、macOS x86_64
  (`agent/build/macos-release-x86_64/exec`)、iOS arm64 (`agent/build/ios-release/exec`,
  只出库与插件)。
- 体积 (strip -S -x): macOS arm64 `agentxx` 24.9M / `libagentxx` 19.9M;
  macOS x86_64 27.7M / 22.0M; iOS arm64 `libagentxx` 19.8M。插件表已按 macOS arm64 /
  macOS x86_64 / iOS arm64 三列重写。
- 内存 (私有页口径): macOS arm64 启动 7.8M、100K 12.7M、200K 16.6M、20M~2G 五档
  59.1M 全程平稳 (不加载插件 6.3M); macOS x86_64 在 Rosetta 下 8.1M / 14.7M / 20.5M /
  79.9~103.9M (含翻译代码)。iOS 无运行环境, 不产出内存数据。
- 为跑通这三份构建额外修了: 基准程序的 macOS 内存/CPU 采样 (Mach)、macOS release 的
  strip 裁剪、iOS 的 `from_chars`/`to_chars`/钥匙串证书/FSEvents 四处平台差异。

## 关键决策

- **macOS 内存口径**: 基准程序原先只在 Linux/Windows 实现采样, macOS 落到 `/proc`
  分支拿不到数据。本次在 `agent/benchmark/bench_mem_probe.h` 增加 Mach 实现:
  `task_info(MACH_TASK_BASIC_INFO)` 取常驻/峰值常驻/虚拟大小, `TASK_VM_INFO` 的
  `internal` 取"不与其它进程共享的字节"(≈ `top` 的 RES-SHR, 与 `footprint` 工具的
  Physical footprint 一致, 实测 57.3M vs 采样 59.1M), `malloc_zone_statistics`
  代替 glibc 的 `mallinfo2`; `proc_pidinfo(PROC_PIDTASKINFO)` 用于采样子进程。
- **体积口径**: 与 linux/windows 一致地尽量裁掉符号, macOS 的 `strip -S` 只去调试信息
  (39.2M), 再加 `-x` 去本地符号后 24.9M; 因此把 `agent/script/macos_release_build.sh`
  的 strip 改为 `strip -S -x` (裁剪后必须重新 ad-hoc 签名)。
- **iOS 只出库与插件**: iOS 上没有 TUI/测试/基准, `AGENTXX_BUILD_CLIENT/TEST/BENCHMARK=OFF`,
  交叉工具链经 `CMAKE_TOOLCHAIN_FILE` 传入 (顶层会把该变量转给嵌套 ExternalProject)。

## 产物位置

- macOS arm64: `agent/build/macos-release/exec/`
- macOS x86_64: `agent/build/macos-release-x86_64/exec/`
- iOS arm64: `agent/build/ios-release/exec/`
- 基准报告: `{exec}/bench/bench_*.md|json` (`resource/benchmark/` 在 .gitignore 内, 不入库)
