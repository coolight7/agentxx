# 实施记录：整体架构梳理

## 进度

- [x] 建立任务文件（2026-12-19）
- [x] 全局模块地图、代码规模与依赖统计（analysis.md §1）
- [x] 核心对象与生命周期（analysis.md §2）
- [x] 会话 IO 与协议层（analysis.md §3）
- [x] 图节点、中间件、功能埋点与提示词源（analysis.md §4）
- [x] 事件中心与后台任务（analysis.md §5）
- [x] 插件系统（lib 侧）（analysis.md §6）
- [x] 控制面与 FFI（analysis.md §7）
- [x] 协议（Provider / MCP / A2A / ACP）（analysis.md §8）
- [x] 工具、util 与存储（analysis.md §9）
- [x] 客户端（TUI / CLI / stdio / jsonl / 训练）（analysis.md §10）
- [x] 插件实现、测试与构建（analysis.md §11）
- [x] 问题汇总、目标模块划分与 13 步重构建议（analysis.md §12、§13）
- [x] 按模块读实现细节、整理重构计划（analysis.md §14、§15，plan.md）
- [x] 确认实施口径并更新规划文档（plan.md §6、index.md）
- [ ] 按 plan.md 分批实施重构（另行开始；本次不改产品代码）

## 阅读与整理记录

### 全局地图与依赖统计

- 统计代码规模（不含 build、third_party）：`agent/lib` 123,169 行（`agent` 34,160、`plugin` 34,119、
  `protocol` 11,347、`control` 9,408、`middlewares` 6,701、`ffi` 5,927、`event` 4,917、`nodes` 4,680、
  `tools` 4,023、`util` 3,581、`feature` 2,978、其它约 1.3k），`agent/client` 33,224 行（`io/tui`
  24,939），`agent/test` 143,577 行，`agent/benchmark` 10,636 行；插件 26 个 `agentxx_*` + 8 个示例。
- 用 `#include "agentxx/..."` 统计子目录之间的依赖，发现 `event` / `util` / `plugin` / `control`
  都有反向依赖 `agent` 的边（analysis.md §1.2 表 D-1..D-7），记下具体文件与包含行。
- 读 `docs/zh-cn/design/index.md` 架构与数据流部分，确认当前设计自述与目录一致。

### 核心对象与生命周期

- 读 `agent_host.h`、`base_agent.h`、`context.h`、`session_runtime.h`、`config.h`、`async_work.h`、
  `agent_runner.h`、`host_endpoint.h`、`control_plane.h`、`middleware.h`、`event_stream.h`、
  `plugin_manager.h` / `plugin_mount.h` 的关键声明，扫 `base_agent.cpp` / `agent_host.cpp` /
  `session_runtime.cpp` / `host_endpoint.cpp` / `hub.cpp` / `ffi_ops.cpp` 的函数表。
- 读 `base_agent.cpp` 的 `InitStep` 清单与 `runTurnAsync` 全流程、`agent_host.cpp` 的 `create` /
  `injectShared` / `spawnOneTask` 分段、`context.cpp` 的 `Session` 实现与
  `SessionsManager::getOrCreate(Async)`。
- 回答“`~SessionRuntime` 的问题是否需要修”：写入 analysis.md §2.3（编号 L-1），结论是结构上需要修，
  但应放在重构里连同会话运行时 owner 与 io_context 存活规则一起改（plan S7），不单加守卫。

### IO 与事件

- 读 `host_endpoint.cpp` 的 `dispatchMessage` / `handleHello` 与 `session_endpoint.cpp` 的函数表，
  记下 `SessionRuntime` 的大函数与 `SessionIOAdapter` 的接口。
- 核实 `hub.cpp` 不再用 `AgentHost` / `AgentContext`（只用到 `conversation_types.h` 的两个定义，
  三条 include 多余）；统计 `EventBridge` 的实现分布。

### 插件、控制面、FFI 与协议

- 列 `src/plugin` 全部文件行数（没有 `plugin_manager.cpp`）、`plugin_manager_vtable.cpp` 的模板与
  表分组；读 `plugin_manager_runtime.cpp:623-690` 的通道创建。
- 列 `commands_app.cpp` / `commands_session.cpp` / `control_routes.cpp` 的函数表；列 `ffi_runtime.cpp`
  的 `buildConfigs` 与 `ffi_ops.cpp` 的 37 个 op；读 `provider_common.h` 的声明。

### 客户端、插件样例与测试

- 读 `main.cpp` 静态函数表、`mode_runners.cpp` 函数表、`config_loader.cpp` 函数表、`jsonl_mode.cpp`
  开头、`stdio` 头；列客户端 include 明细（发现 `overlays.cpp` 包含 `plugin/plugin_manager.h`、
  `message_list.cpp` 包含 `share_store_offload.h`）。
- 读 `agentxx_planning` 插件样例与 `plugins/CMakeLists.txt`；读 `test_boundaries.cpp` 规则 1–3 的实现
  （共 17 条规则）。

### 报告与规划整理

- 逐节写入 analysis.md §1–§11：问题带编号（C/I/E/P/F/T/U/K/N/D/L/B 各组）和文件、函数、行号定位；
  §12 汇总问题清单；§13 给出目标目录草案与 13 步重构步骤；§14 按模块记录实现细节；§15 记目录与
  文档的对应关系。
- 按模块读实现时确认的现状：`boundaries` 有 17 条规则（含 client / 插件 / lib 外边界）；
  `AgentSessionRuntime` 已被 FFI / 插件通道 / 本地模式 / benchmark 共用（只有 jsonl 自建）；
  `BaseAgent::init` 已有 `InitStep` 清单；`event/hub.cpp` 的 agent include 是多余的；插件实现没有
  `plugin_manager.cpp`；另有 L-2（`initNotifier` 强捕获/裸捕获）。
- 2026-12-19 与用户确认实施口径（改名与目录整理、`AgentHost` 拆分、lib 子目录检查、client 插件管理器
  保留在 `libagentxx` 内），同步到 index.md 关键决策与 plan.md 各步骤、§6。

## 遗留事项

- 按 plan.md 分批实施重构（S1–S13）：从批一（改名、删死代码、拆头文件）开始，每步单独提交并运行
  对应测试与 `boundaries`；实施时同步更新对应设计文档与生成物。
- 报告未逐行通读巨型实现文件（TUI 渲染、各插件实现、`openai_provider.cpp` 等），后续改到这些区域时
  在对应步骤里阅读，必要时补进 analysis.md。
