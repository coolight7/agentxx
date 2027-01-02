# 测试源码通读修复与遗留问题处理

## 基准
- 日期：2026-12-25
- 提交：`0d273b1e`
- 难度：B
- 分类：bug 修复

## 目标
- 按 `resource/history/architecture-review-2/x1-test-source-review.md` §8 的 P0/P1/P2 清单修复测试代码。
- 修复此前记录的遗留问题：`ffi_c_api` 的 `testHilInterrupt` 3 条失败、`plugins` 在 Linux 上 1 条平台相关失败、`gate.ps1 -Build` 走顶层构建重编第三方依赖。

## 状态
- 已完成（Windows debug 与 WSL/Linux debug 全量实跑验证；macOS/iOS/Android 未实跑，见 work.md 遗留事项）

## 范围
- `agent/test/**`（用例、夹具、辅助）
- `agent/lib/src/ffi/ffi_runtime.cpp`（FFI 插件清单没有交给容器加载导致插件不生效）
- `agent/script/gate.ps1`（`-Build` 改用嵌套工程构建，跳过顶层依赖工程）
- 不做：macOS / iOS / Android 本机实跑、WSL 安装 Linux 版 Dart（环境限制）

## 关键决策
- 等待辅助统一加 30 秒上限并打印用例名；分离协程包 try/catch 置完成标志，超时记为断言失败。
- `pumpIoUntil` 多个副本合并到 `fixtures/bounded_wait.h/.cpp`；插件目录查找合并到 `fixtures/plugin_fixture.h/.cpp`。
- FFI 插件加载改为与设计文档一致：插件清单交给 `AgentHost`，由容器 `loadPluginsAsync()` 加载，agent 只挂载。
- `plugins` 超时用例改为两端都用真实睡眠命令并断言超时失败状态与正文。

## 结论
- 报告 §8 的 P0-1…P0-4、P1-1…P1-4、P2-1…P2-3 已按清单实施；P2-2 只统一了 `findPluginDir` 与 `pumpIoUntil`，`makeFixture` / 临时目录工厂未合并。
- 遗留问题已修：FFI 插件加载（`ffi_runtime.cpp`）、`plugins` 超时用例、`gate.ps1 -Build`。
- WSL/Linux 全量实跑补修了停止态 io 重启、异步事件槽生命周期、Json 按键读取包一层数组、ASan 下堆统计判断等问题；Windows 与 Linux 全量测试均通过，`gate.sh` 已按环境补充跳过名单。
- 详细改动与验证数据见 `work.md`。
