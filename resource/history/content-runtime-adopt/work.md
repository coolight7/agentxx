# 内容运行时接入：工作记录

## 阶段 0（共享库）

### 2026-12-14：`minIntervalMs` 在运行时里生效

改了：

- `include/pluginxx/ui/runtime.h`：
  - `Options::now`（单调毫秒时钟，默认 `steady_clock`）；
  - `nextDueInMs()`、`pump()`；
  - 注册里 `minIntervalMs` 的说明改成“两次请求的开始时刻至少隔这么久，到点由宿主 `pump`”；
  - 类注释补“最短间隔”一段。
- `src/runtime.cpp`：
  - `InFlight` 加 `slot` / `lastSentAt` / `dueAt`；
  - `requestOne`：间隔未到时只记待发并记到期时刻（`force` 也不跳过间隔）；
  - `send`：记 `lastSentAt`、清 `dueAt`；
  - `finishRequest`：有待发时重新走 `requestOne`，由它决定立即发还是等 `pump`；
  - 新增 `pump()` / `nextDueInMs()`。
- Dart `dart/lib/src/content_hub.dart`：
  - `ContentHub` 加 `now` 与 `autoPump`（默认 true，用 `Timer` 到点 `pump`）；
  - `_InFlight` 加 `lastSentAt` / `dueAt`；
  - `_requestOne` 加间隔判断；`_send` 去掉“结束后无条件 `Future.delayed(minIntervalMs)`”，
    改成结束后交给 `_requestOne` 判断；
  - 新增 `pump()` / `nextDueInMs` / `_scheduleDue()`；`dispose` 取消定时器。
- `tests/test_runtime.cpp`：
  - `Fixture` 加假时钟（`now`）；
  - 新增用例 `最短刷新间隔到点前只留最新一份`；
  - 夹具运行器支持 `minIntervalMs` 与 `advance`（推进假时钟后 `pump`）。
- `fixtures/content-runtime-basic.json`：新增“最短刷新间隔：到点前只留最新一份”。
- Dart 夹具运行器：假时钟 + `autoPump: false` + `advance` 步骤。
- 文档：`docs/integration.md` 补“最短刷新间隔在运行时里生效”，`CHANGELOG.md` 记一条。

验证：

- `cxx_pluginxx_ui_tests`：130 个用例 0 失败（新增 1 个用例）；
- `dart test`：175 个用例全过（夹具新增 1 个用例）；`dart analyze` 干净；
- 提交：共享库 `1ca073f`（`内容运行时: minIntervalMs 在库内生效`）、
  musicxx 包 `a103d1f`（子模块指针）、musicxx 应用 `9f2f9e63`（子模块指针）；
- agentxx：`--quick all` 通过，`boundaries` 22 条全过（把新增注释里的“宿主”改成“调用方”），
  `client_plugins` 1142 条全过；
- musicxx 应用：内容相关的 6 个测试文件 274 条通过，另 1 条是本来就失败的
  `ExternPluginPlatform_c`。

### 待做

- `watched`（订阅但不进生成 `context`）：agentxx 的文档 `broadcasts` 要用，随阶段 1 一起做；
- 阶段 1：agentxx `ClientPluginManager` 接入（见 `plan.md`）。
