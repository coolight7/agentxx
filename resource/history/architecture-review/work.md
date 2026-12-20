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
- [x] 按 plan.md 分批实施重构（见下方“实施记录”）
  - [x] S1 命名与死代码
  - [x] S2 拆协议与事件头
  - [x] S3 剥底层的反向依赖
  - [x] S4 拆 AgentHost
  - [x] S5 拆 Session
  - [x] S6 拆每会话运行时
  - [x] S7 会话运行时与 io_context 的存活关系
  - [x] S8 控制面分拆与去回环
  - [x] S9 插件模块整理
  - [x] S10 配置与数据模型拆分
  - [x] S11 中间件状态与节点
  - [x] S12 客户端（按职责拆源文件、插件界面适配独立成 TuiPluginUiAdapter、overlays 按弹窗类别
        拆文件、config_loader 底层辅助与各 yaml 段解析分文件、ui_components 按功能拆文件、
        客户端改 include 窄类型头）
  - [x] S13 lib 子模块依赖方向检查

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

- 按 plan.md 分批实施重构（S1–S13）：S1–S13 都已按 plan 实施完（见下方实施记录与进度表）；
  与 plan 有出入的地方（如插件界面适配是否拆成独立类、`config_loader` 的分文件粒度）记在
  各步骤末尾的“与 plan 的差异”。
- 全量 `agentxx_test --log-level warn` 结果记在 S12 一节的验证里。
- 报告未逐行通读巨型实现文件（TUI 渲染、各插件实现、`openai_provider.cpp` 等），后续改到这些区域时
  在对应步骤里阅读，必要时补进 analysis.md。

## 实施记录：按 plan.md 分批重构

### S1 命名与死代码（2026-12-20）

实际改动：

- 本地运行壳 `AgentSessionRuntime` 改名 `LocalHostRuntime`：
  - `agent/lib/include/agentxx/agent/session_runtime.h` → `local_host_runtime.h`
  - `agent/lib/src/agent/session_runtime.cpp` → `local_host_runtime.cpp`
  - 测试 `test_session_runtime.{h,cpp}` → `test_local_host_runtime.{h,cpp}`，模块名
    `session_runtime` → `local_host_runtime`（`test.cpp`、`docs/zh-cn/design/test-modules.md`）
  - 调用点：`plugin/runtime_state.h`、`ffi/ffi_runtime.*`、`plugin/plugin_manager_runtime.cpp`、
    `client/src/mode_runners.cpp`、`benchmark/bench_resource*.cpp` 与设计文档（`docs/zh-cn`、`docs/en`）
  - 每会话 `SessionRuntime` 保留原名（`agent/io/host_endpoint.h`）
- 清理 `SessionServerAgentIO` 旧名注释 33 处（20 个文件）：按上下文换成现在的类型名
  （`SessionRuntime` / `HostEndpoint` / `AgentEndpoint` / `SessionIOAdapter` / `EndpointConfig` /
  `HostEndpoint::handleHello` / `SessionRuntime::onViewMessagesReplaced` / `AgentEndpoint::subscribeAgentEvents`），
  含 `docs/zh-cn/design/roadmap.md` 的表述；代码里已无该名字。
- `ffi/ffi_runtime.h`：删除已删类的死前向声明 `class SessionServerAgentIO;`，注释同步改
  （`LocalHostRuntime` / `EndpointConfig::interruptTimeout`）。
- 中间件状态键：`middleware.h:436-444` 的“稳定附加段表（已退役）”注释改写成
  `graphDataKey_messageCheckInfo` 的实际用途（消息条数 / system 提示词哈希诊断，仍在使用，不能删）；
  真正退役的段落通道不再有常量残留。
- 清理“预留/未实现”项（逐项判断，只删无写入方/无读取方的）：
  - 删除 `StoreNamespace::Broadcast`（无写入方、无读取方）：`store/store_types.{h,cpp}`、
    `plugin/api/plugin_api.h` 与 `agent/session_store.h` 的 ns 取值说明同步去掉 `broadcast`。
  - 保留并注明：`plugin_api.h` 的 `flags` 字段（插件接口表 ABI 布局，改它要同步四件套）、
    `PointType::Notify`（`pointTypeKey` 仍映射对外字符串，归 S11 的 feature 整理一起处理）、
    `plugin_paths.h` 的 installed 目录（只是路径约定）、`interrupt_ui.h` 的 `multiline` 字段
    （界面描述层 JSON 字段，归 S11/S12）、`store_types` 之外的各类“占位提示 / 预留 id”注释
    （都是现役逻辑的说明，不是死代码）。

验证：

- `windows_debug_build.bat --quick lib test client` 构建通过（改文件名后需手动 `cmake <nested_lib_build>`
  让 GLOB_RECURSE 重新收集源文件；benchmark 单独编过 `agentxx_benchmark_repo`）。
- `agentxx_test --log-level warn boundaries local_host_runtime`：boundaries 22 通过、
  local_host_runtime 66 通过，合计 passed=88 failed=0。全量在批一结束（S3 后）一起跑。

### S2 拆协议与事件头（2026-12-20）

实际改动：

- `event/event_stream.{h,cpp}` 拆为：
  - `event/event_bus.{h,cpp}`：`EventStreamInterface` / `EventStream<T>` /
    `RequestResponseStream<Req,Resp>` / `TimerEventStream<T>` / `EventBus`（含
    `namespace event = events` 别名）。头文件不再 include `agent/context.h`、`agent/io/agent_io.h`、
    `middlewares/middleware.h`，只留通用依赖（`util/exception.h`、asio、`utilxx/async_offload.h`、
    `utilxx_base/{container_util,asio_error,log}.h`）。
  - `agent/stream/event_bridge.{h,cpp}`：`EventBridge`（GraphEvent -> WireDelta / 展示历史 /
    总线发布 / tps）。头只 include `conversation_types.h` + `event_bus.h` + neograph 类型，
    `AgentContext` / `AgentIOBase` / `Session` 用前向声明；实现文件带齐它真正用到的头。
- 43 个 include `event_stream.h` 的文件改成 `event_bus.h`；`base_agent.cpp` 与
  `test_event_bridge.cpp` 加 `agent/stream/event_bridge.h`。`test_event_bridge.cpp` 补
  `io/agent_io.h`、`io/wire_messages.h`；`nodes/agentcall.cpp` 补 `event/events.h`；
  `test_subagent_bus.cpp` 补 `middlewares/middleware.h`（之前靠 event_stream.h 的传递包含）。
- `event/hub.cpp`：删掉多余的三条 include（`agent/agent_host.h`、`agent/context.h`、
  `agent/session_input_sink.h`），只引公共投递词汇头。
- 投递词汇搬到公共头：新建 `include/agentxx/base/input_types.h`（`kInputSourceEventPrefix`、
  `eventNameOfInputSource`、`InputDelivery`，定义在 `agentxx::base`），`agentxx::agent` 里保留
  using 别名以兼容现有引用；`conversation_types.h` 改为 include 它并删除本地定义；`hub.cpp`
  改用 `agentxx::base::...`。`docs/zh-cn/design/events.md` 同步。
- `agent/io/agent_io_transport.h`（878 行）拆为：
  - `io/wire_messages.h`（910 行）：全部 `Wire*` 数据结构 + `WireMessage` variant +
    `WireConnectionStage` 及其文本转换；
  - `io/transport.h`（85 行）：`AgentIOTransportBase`。
  21 个包含者按用途换成 `wire_messages.h`（纯数据结构）或 `transport.h`（传输实现/端点）。
  `test_boundaries.cpp` 的说明注释同步为 `wire_messages.h`。
- `wire_protocol.h` 不再 include `agent/config.h`：`modelAddOfConfig` /
  `modelConfigOfModelAdd` 移到新头 `io/model_wire.h`（只包含需要的调用方：`host_endpoint.cpp`、
  `agent_tui.cpp`、`test_util_misc.cpp`）。
- 文档：`docs/{zh-cn,en}/design/index.md` 的代码结构树补 `stream/event_bridge.h`、
  `wire_messages.h` / `transport.h` / `model_wire.h`，`event_stream.h` 改 `event_bus.h`；
  `benchmark.md`、`tui.md` 的 `event_stream.cpp` 路径改 `agent/stream/event_bridge.cpp`；
  `roadmap.md` 的 `agent_io_transport.h` 改 `wire_messages.h`；`plugins.md` 的 `event_stream`
  改 `EventBridge`。

验证：

- `--quick lib test client` 构建通过，benchmark 单独编过。
- `agentxx_test --log-level warn boundaries wire_schema wire_roundtrip event_stream event_bridge
  event_hub input_delivery local_host_runtime`：boundaries 22、wire_roundtrip 368、
  wire_schema 1127、event_stream 34、event_hub 310、event_bridge 248、local_host_runtime 66、
  input_delivery 145 全部通过，合计 passed=2320 failed=0。

### S3 剥底层的反向依赖（2026-12-20）

实际改动（全部是搬家 + 改路径，不改行为）：

- `util/diagnostics.h` / `src/util/diagnostics.cpp` → `agent/diagnostics.h` /
  `src/agent/diagnostics.cpp`（它汇总 `AgentHost` / `AgentContext` / `SessionStore` /
  `AssemblySnapshot`，不再放在 util）。
- `util/share_store_offload.h` / `src/util/share_store_offload.cpp` → `agent/share_store_offload.h` /
  `src/agent/share_store_offload.cpp`（依赖 `AgentConfig` 与 `AgentContext`，归 core 层）。
- `agent/media_attachment.h` → `base/media_attachment.h`（公共数据类型；`conversation_types.h`、
  `tool_result.h`、`feature/points_media.h`、`media_attachment_loader.h` 等改为包含新路径）。
- `middlewares/interrupt_ui.{h,cpp}` / `middlewares/interrupt_presets.{h,cpp}` → 新模块
  `ui_desc/interrupt_ui.{h,cpp}` / `ui_desc/interrupt_presets.{h,cpp}`（只依赖 `pluginxx/ui.h`
  与 utilxx_base；客户端与测试改路径）。
- `agent/subagent_inherit.h` → `base/subagent_inherit.h`（纯数据；`agentxx::agent` 里保留
  using 别名）——顺带去掉 `event/events.h → agent` 的最后一条类型依赖。
- `util/settings_db.cpp` 与 `config_static.h`：新建 `base/data_paths.h`，把 `AgentConfigStatic`
  里的路径解析（`agentxxDataDirPath` / `kDefaultDataDirKey` / `systemDataDir` / `getUserHomeDir` /
  `defaultDataDir` / `getDataDir` / `getSqliteDir` / `getSessionsDir` / `getGlobalSettingsDbPath`）
  移到 `agentxx::base`，`AgentConfigStatic` 保留同签名转发；`settings_db.cpp` 只包含
  `base/data_paths.h` 并调用 `base::getGlobalSettingsDbPath`，`util` 不再依赖 `agent`。
- 文档：`docs/{zh-cn,en}/design/index.md` 代码结构树补 `base/`（input_types / data_paths /
  media_attachment / subagent_inherit）、`ui_desc/`（interrupt_ui / interrupt_presets）、
  `agent/` 下的 `diagnostics.h` / `share_store_offload.h` 并从 util 树移除；`ffi.md`、
  `plugins.md`、`ui-layer.md`、`events.md` 的路径同步（已由批量替换完成）。

依赖方向复查（只统计 `#include "agentxx/<模块>/..."`）：`util` 已无任何指向 agentxx 其它模块的
include；`event` 指向 `agent` 的 include 已清零（只剩 base/store/util 与 `base/input_types.h`）。

验证：

- 改文件名后手动 `cmake <nested_lib_build>` 重新收集源文件；`--quick lib test client` 构建通过，
  benchmark 单独编过。
- 全量 `agentxx_test --log-level warn`：**Total: passed=45448 failed=0**（与基线一致，含
  boundaries 22、settings_db 73、storage_consistency 203、interrupt_ui 338、media_prepare 48、
  share_store 77、wire_schema 1127 等）。

### S4 拆 AgentHost（2026-12-20）

实际改动：

- 新服务类（都是进程一份，挂在 `AgentHost` 上，经访问器取用）：
  - `agent/async_work_service.{h,cpp}`：`AsyncWorkService` 持有 `std::unique_ptr<AsyncWorkManager>`，
    给 `submit` / `cancel` / `startNow` / `setDelay` / `waitTerminal` / `cancelTokenFor` /
    `cancelByCreator` / `cancelBySession` / `cancelByOwner` / `entryJson` / `listJson` /
    `shutdown` / `runningCount` / `queuedCount`；`create(host)` 负责建管理器，
    `manager()` 是私有访问（`friend class AsyncWorkManager`），只给管理器内部的
    `pump` / `runner` / 定时器回调取用。
  - `agent/session_claims.{h,cpp}`：`SessionClaims` 收拢两张占用表（`claimStoreRoot` /
    `releaseStoreRoot` / `storeOwnersJson` 与 `claim` / `release` / `occupancyJson`）和会话表的锁，
    `normalizeStoreRoot` 从 `agent_host.cpp` 的匿名命名空间移入。
  - `agent/host_messaging.{h,cpp}`：`HostMessaging` 收拢 mailbox 表、远程 A2A 客户端表与
    `sendMessage` / `setMailbox` / `registerRemoteAgent` / `unregisterRemoteAgent` / `sendViaA2a`；
    `Mailbox` 类型定义随它走。
- `AgentHost` 头（约 -210 行）与实现删除 15 个转发方法及三组会话占用/跨 agent 消息方法，
  新增访问器 `asyncWork()` / `sessionClaims()` / `messaging()`（各带 const 重载）；
  `create()` 里 `host->asyncWork_ = AsyncWorkService::create(host)`，`agent.message` 的 RR 处理器
  改为 `ptr->messaging().sendMessage(req)`；`mountRoot` / `unmountRoot` / `spawnOneTask` /
  `destroyAgentAsync` / `spawnBatch` 改为调 `sessionClaims_` 与 `asyncWork_`。
  `runningSubagents()` 与其等价的 `runningAsyncWork()` 一起去掉（测试改断言
  `asyncWork().runningCount()`）。
- `AsyncWorkManager`（`src/agent/async_work.cpp`）内部调度改经
  `host->asyncWork().manager().pump/runner/onDeadlineTimerFired`，会话占用改经
  `host->sessionClaims().claim/release`；`armDeadlineTimer` 的回调只判 `!host`。
- 调用点（9 个 lib 文件 + 4 个测试文件）按 `->方法(` 机械替换为新访问器链：
  `assembly_snapshot.cpp`、`base_agent.cpp`、`io/context_stats_wire.cpp`、
  `io/session_endpoint.cpp`、`control/commands_app.cpp`、`plugin/plugin_manager_runtime.cpp`、
  `tools/async_tools.cpp`、`tools/tool.cpp`、`agent/diagnostics.cpp`，测试
  `test_agent_host.cpp`、`test_async_tools.cpp`、`test_async_work.cpp`、`test_event_subagent.cpp`；
  `async_work.h` 与 `context_stats_wire.cpp` 的相关注释同步改为新入口名。
- 文档：`docs/{zh-cn,en}/design/index.md` 代码结构树补 `async_work_service.h` /
  `session_claims.h` / `host_messaging.h` 并改写 `AgentHost` 说明与 `registerRemoteAgent`、
  `cancelAsyncWorks`、`claimSessionStoreRoot` 的归属；`docs/zh-cn/design/events.md` 的
  `submitAsyncWork` / `startAsyncWorkNow` / `cancelAsyncWorks` 改 `AsyncWorkService::*`；
  `docs/zh-cn/design/plugins.md` 的 `claimSessionStoreRoot` / `claimSession` 改 `SessionClaims::*`。

验证：

- 新增源文件后重新 `cmake <nested_lib_build>`；`--quick lib test`、`--quick client` 构建通过，
  benchmark 单独编过。
- `agentxx_test --log-level warn boundaries agent_host async_work remote_agent ffi_c_api`：
  boundaries 22、agent_host 271、async_work 136、remote_agent 368、ffi_c_api 625 全部通过，
  合计 passed=1422 failed=0。

### S5 拆 Session（2026-12-20）

实际改动：

- 把 `Session` 的状态拆成三个部件（都继承 `IoThreadBound`，只允许 io 线程读写）：
  - `agent/view_history.{h,cpp}`：`ViewHistory` 负责展示历史尾部窗口（`window` /
    `windowBase` / `windowCap` / `messageCount` / `messageAt` / `messageById` / `collectRange`）、
    窗口淘汰、持久化队列（`append` / `update` / `replaceAll` / `flushPendingWrites` /
    `flushThrottled`）、直播槽（`streamingView` 与 `beginStreaming` / `appendStreamingText` /
    `mergeStreamingThink` / `finalizeStreaming` / `clearStreaming`）、恢复
    （`restore` / `restoreWindow` / `lastViewSeq`）以及析构时的待写入队列处理。
  - `agent/llm_context.{h,cpp}`：`LlmContext` 负责 LLM 上下文消息与消息 id
    （`messages` / `messagesVersion` / `messageIdAt` / `append` / `replace` / `setSystem` /
    `replaceFromJson` / `truncate` / `appendWithIds` / `replaceWithIds` / `updateByIds`）、
    Json 与 Json 文本镜像缓存（`json` / `jsonText` / `jsonWithIds`）与节流写入
    （`save` / `requestSaveThrottled` / `appendSettledJson`）。
  - `agent/session_meta.h`：`SessionMeta` 收拢语言 / 模型名 / worktree 绑定 / 取消令牌 /
    `deltaSeq`（`nextDeltaSeq`）/ 稳定前缀指纹与变化次数；`WorktreeBinding` 也移到这个头。
- 公共小件：
  - `agent/io_thread_bound.h`：`IoThreadBound`（`bindIoThread` / `isIoThread` /
    `assertIoThread`），原来是 `Session` 的成员实现。
  - `agent/persist_throttle.h`：`kPersistThrottleMs`（3000）与 `persistClockMs()`。
  - `agent/session_store_hooks.{h,cpp}`：`SessionStoreHooks`、`normalizeToolViewArgsIn`、
    `makeSessionStoreHooks` 从 `context.h` / `context.cpp` 移入。
- `Session`（`agent/context.h`）保留全部旧公开方法作为薄转发门面，新增 `viewHistory()` /
  `llmContext()` / `meta()` 访问器；`Session::bindIoThread()` 把三个部件一并绑定；
  `setStoreHooks` 把 `onSaveLlmMessages` 交给 `LlmContext`、其余四个回调交给 `ViewHistory`；
  `persistNow` / `persistThrottled` 按部件是否有钩子分流。
- `SessionsManager` 新增私有 `restoreSessionFrom(...)`（接收拆开的恢复数据，不引入
  `session_store.h` 到头文件），`getOrCreate` / `getOrCreateAsync` 共用它。
- 外部直接访问旧字段的调用点改走访问器：`io/session_endpoint.cpp`（`meta().deltaSeq`、
  `viewHistory().streamingView`）、`stream/event_bridge.cpp`、`nodes/session_context.cpp`、
  `plugin/plugin_manager_vtable.cpp`。
- 文档：`docs/{zh-cn,en}/design/index.md` 代码结构树补 `view_history.h` / `llm_context.h` /
  `session_meta.h` / `session_store_hooks.h` / `io_thread_bound.h` / `persist_throttle.h`，
  Session 说明改为“聚合门面 + 三个部件”，`Session::streamingView` / `Session::deltaSeq` /
  `Session::WorktreeBinding` / `Session::kPersistThrottleMs` 等旧写法同步；
  `docs/zh-cn/design/{tui,plugins,ffi}.md` 与 `docs/en/design/ffi.md` 同步。

验证：

- `--quick lib test`、`--quick client` 构建通过，benchmark 单独编过。
- `agentxx_test --log-level warn boundaries persist_semantics session_persistence session_sync
  session_admin wire_schema`：boundaries 22、persist_semantics 35、wire_schema 1127、
  session_persistence 749、session_admin 55、session_sync 38 全部通过，合计 passed=2026 failed=0。
- 另跑相关模块：`assembly_snapshot`、`settings_db`、`session_schema`、`storage_consistency`、
  `toolcall_args`、`view_replica`、`event_bridge`、`interrupt_bus`、`agent_host`、
  `local_host_runtime`、`remote_agent`、`input_delivery`、`prompt_cache_prefix`、`summarization`、
  `agent`、`usage_ledger` 全部通过，合计 passed=2965 failed=0。
- 全量留到本批结束（S13 后）一并跑。

### S6 拆每会话运行时（2026-12-20）

实际改动：

- 从 `SessionRuntime`（`io/host_endpoint.h` / `src/agent/io/session_endpoint.cpp`）拆出五个部件，
  各自头文件在 `agent/lib/include/agentxx/agent/io/`、实现在 `src/agent/io/`：
  - `session_inbox.{h,cpp}`：`SessionInbox`（消息队列、条目 id `q-N`、队列状态 `SessionQueueState`、
    中断后待插入标记、collect 静默合并窗口与合并入队逻辑、待注入输入 id `i-N`）+
    `SessionInboxHost`（收件箱回调接口：唤醒驱动、推送队列快照、写输入记录、回应答）+
    `PendingInputQueue`（会话待注入输入队列，原 `Session::pendingInputs_` 的登记/取走/计数）。
  - `delta_replay_buffer.{h,cpp}`：`DeltaReplayBuffer`（按 seq 单调追加的环形缓冲、单条过大跳过、
    `since(seq)` 重放取值与序号倒退日志）。
  - `sync_builder.{h,cpp}`：`SyncQueueSnapshot` + `sync_builder::buildFullSync` /
    `buildTailSync` / `buildIncrementalSync`（完整 / 尾窗 / 增量同步载荷）。
  - `interrupt_broker.{h,cpp}`：`InterruptBroker`（中断询问的 pending 表、通道、超时/取消等待、
    `resolve` / `failAllPending` / `pendingRequests`；压缩应答 FIFO：`addCompactAck` /
    `popCompactAck` / `takeCompactAck` / `takeAllCompactAcks`）。
  - `grace_timer.{h,cpp}`：`GraceTimer`（断线宽限定时器 `start` / `cancel` / `armed`）。
  - `input_ledger.{h,cpp}`：`InputLedger`（写入已受理输入 `session_input` 记录、状态更新、
    重启恢复 `loadPending`、本地已受理集合）。
- `SessionRuntime`：改为继承 `SessionInboxHost`（私有），构造时组装五个部件；保留轮次驱动
  `run` / `stop`、发布 `publish` / `publishFromSession`、`sendFocusState`、`handle*` 请求、
  后台任务段推送与订阅；原来直接持有 queue / deltaBuffer / pending_ / pendingCompactAcks_ /
  graceTimer_ / locallyAdmittedInputs_ 的成员与函数全部改为调用部件。测试辅助
  `isQueuePausedForTest` / `queueState` / `queueSizeForTest` 转发到 `inbox_`。
- `Session`（`context.h` / `context.cpp`）：`pendingInputs_` 从 `std::vector<SessionPendingInput>`
  改为 `PendingInputQueue`，三个旧方法保持签名转发。
- 减少 friend：删 `SessionRuntime` 里 `friend class SessionIOAdapter`（`SessionIOAdapter` 只调用
  公开方法）与 `HostEndpoint` 的 `friend class SessionRuntime`（会话运行时只走端点公开接口）；
  `HostEndpoint` 仍保留 `friend class AgentEndpoint`（它直接访问连接表 `connections_`）。
- 注释同步：`conversation_types.h` 的 `WireSyncPayload` 字段注释改为 `SessionMeta::deltaSeq` /
  `Session::viewHistory().streamingView`。
- 文档：`docs/{zh-cn,en}/design/index.md` 的 io/ 代码结构树补 6 个新头文件，`SessionRuntime`
  的说明与结构图改为列出五个部件。

与 plan 文字的差异：
- plan 写“`SessionInbox`（消息队列 + collect 窗口 + 待注入输入）”。实际把待注入输入队列做成
  同文件里的 `PendingInputQueue`，由 `Session` 持有（`Session::enqueuePendingInput` /
  `takePendingInputs` / `pendingInputCount` 在没有会话运行时的场景也会被节点与测试调用）；
  `SessionInbox` 仍负责给待注入输入分配 id（`i-N`），与原 `nextInboxId_` 一致。

验证：

- 新增源文件后重新 `cmake <nested_lib_build>`；`--quick lib test`、`--quick client` 构建通过，
  benchmark 单独编过。
- `agentxx_test --log-level warn boundaries input_delivery session_sync session_admin remote_agent
  cancel event_delivery session_persistence wire_schema`：boundaries 22、wire_schema 1127、
  event_delivery 65、session_persistence 749、remote_agent 368、input_delivery 145、
  session_admin 55、session_sync 38、cancel 46，合计 passed=2615 failed=0。
- 纯注释改动后的复跑（`boundaries input_delivery session_sync session_admin remote_agent cancel
  event_delivery`）：合计 passed=739 failed=0。
- 全量留到本批结束（S13 后）一并跑。

### S7 会话运行时与 io_context 的存活关系（2026-12-20）

实际改动（L-1 采用 plan 的第二选：owner 同步收尾）：

- `HostEndpoint::~HostEndpoint()` 不再默认析构：先 `shutdownSessions()` 再
  `shutdownSessionsAndDrain(timeout=5s)`（新增公开方法，声明在 `io/host_endpoint.h`）。
  `shutdownSessionsAndDrain` 在 `ioCtx_` 已停时先 `restart()`，反复 `poll_one()`，直到
  `hasRunningSessions()` 为假且本轮没有就绪处理器（否则睡 1ms 再试），超时记警告退出。
  因为 `HostEndpoint::ioCtx_` 强引用保证 io_context 比端点活得久，会话运行时（驱动协程帧强持有）
  的最后一个引用一定在 io_context 存活时释放。
- `SessionRuntime::~SessionRuntime()` 不再调用 `stopImpl()`，只检查 `running_`：仍在跑时记
  `XX_LOGE` 并 `assert(!running_)`。注释写明收尾由 owner 负责（asio 对象必须先于 io_context 析构）。
- L-2：
  - `local_host_runtime.cpp` 的 `initNotifier` 改为弱引用捕获 `weak_ptr<AgentIOBase>`（lock 后
    `onServerProgress`），`finishMain()` 清空 `ctx->initNotifier`。
  - `ffi_runtime.cpp` 的 `initNotifier` 改为弱引用捕获 `weak_ptr<FfiAgentRuntime>`，
    `stopInternal()` 与析构的显式释放段清空 `initNotifier`（析构自动收尾走 `stopInternal`）。
- 文档：`docs/{zh-cn,en}/design/implementation-notes.md` §5 补“会话运行时 asio 对象先于
  io_context 析构”的做法与 initNotifier 弱引用/清空。

验证：

- `--quick lib test`、`--quick client` 构建通过，benchmark 单独编过。
- `agentxx_test --log-level warn boundaries local_host_runtime input_delivery jsonl_mode
  remote_agent shutdown_stages ffi_c_api session_persistence cancel event_delivery agent_host`：
  boundaries 22、ffi_c_api 625、event_delivery 65、agent_host 271、session_persistence 749、
  local_host_runtime 66、remote_agent 368、input_delivery 145、shutdown_stages 19、cancel 46、
  jsonl_mode 78，合计 passed=2454 failed=0。
- 循环 8 次 `input_delivery jsonl_mode`：每次 passed=223 failed=0（8 次均 exit=0）。
  本机 Windows debug 构建未开 ASan（Windows 构建脚本无 ASan 配置）；ASan 循环待 Linux/CI 环境补跑。
- 全量留到本批结束（S13 后）一并跑。

### S8 控制面分拆与去回环（2026-12-20）

实际改动：

- 宿主侧直接服务接口（命令不再编 `Wire*` 绕本进程）：
  - 新增 `agent/lib/include/agentxx/agent/io/service_result.h`（`ServiceResult{ok, reason, error, data}`，
    `reason` 取 `WireReplyReason::*`）；
  - `SessionRuntime` 新增直接服务方法 `submitUserInput` / `waitTurnResult` / `compactContext` /
    `contextMessages` / `contextStatsSnapshot` / `queueUpdateSnapshot` / `cancelTurn` /
    `interruptAndRunNext`（由私有转公开）/ `clearMessageQueue` / `removeQueueItem` /
    `lastAssistantText` / `pendingInterrupts` / `respondInterrupt` / `selectModel`；本机应答经
    `LocalReplyTicket`（`localReplies_`，编号带高位标记）与 `waitLocalReply` 等待，轮次结束经
    `turnWaiters_` 在 `publishFromSession` 收到 `WireTurnResult` 时唤醒（不再 100ms 轮询）；
    `stopImpl` 关闭并唤醒 `turnWaiters_`、`failAllLocalReplies`；`completeRequest` 统一回本机等待
    或连接 `WireReply`；
  - `AgentEndpoint` 新增 `listSessions` / `renameSession` / `addModel` / `removeModel` /
    `setFullAuthorized` / `modelListSnapshot` / `currentModelOf` / `hasPermissionMiddleware` /
    `permissionStateSnapshot` / `sessionCount`；原有 `handle*` 变薄成调用直接方法再回 Wire 应答；
  - `HostEndpoint` 新增 `sessionCount`、`addSessionEventObserver` / `removeSessionEventObserver`
    （`publishSession` 开头调用观察者，传 `(agentId, sessionId, msg)`）。
- 控制面拆分：
  - 新增 `control/control_stream.{h,cpp}`（`ControlEventStream`：订阅表 + `/cli/stream` SSE，
    订阅/退订加锁、发布先筛队列再锁外 `try_send`、`hasSubscriber` 走原子计数）；
  - 新增 `control/control_routes.h`，`control_routes.cpp` 改为自由函数 + `installControlRoutes`；
  - `ControlPlane` 只保留命令表 / `runCommand` / `runCommandEnvelope` / 审计 / 默认会话 / 生命周期；
    `ControlPlane::start()` 在 host 端点登记会话事件观察者（弱引用），`stop()` 摘除；
  - 新增 `control/command_handlers.h`（`ControlCommands` 声明）、`control/command_util.h`、
    `commands_common.cpp`（默认根与会话定位）、`builtin_commands.cpp`（内置命令表）、
    `commands_lan.cpp`；`commands_session.cpp` / `commands_app.cpp` 改为 `ControlCommands` 实现，
    直接调用上面列出的接口；
  - 删除 `control_client_io.{h,cpp}`（控制面不再建连接；`ClientRole::Control` 与
    `isControlConnection` 保留，判断逻辑不变）。
- 测试：新增 `agent/test/core/test_control_commands.cpp`（模块 `control_commands`，140 个断言）：
  `app.*` / `agent.list` / `tool.list` / `event.read`；`session.new/current/select/context/stats`
  （含无默认会话与无运行时）；`input.send`（`wait=true` 取回轮次结果与助手正文、空内容、非法投递）；
  队列 `list/remove/clear/run_next` 与 `input.cancel`；`permission.*` / `interrupt.*` / `async.*`；
  `model.list/select/add/remove`（写临时数据目录）；会话库开启后的 `session.list` / `rename`；
  事件流观察者收到 `turn_result`。重新生成 `docs/zh-cn/design/test-modules.md`（模块总数 152）。
- 文档：`docs/zh-cn/design/control-plane.md` §7（改为直接调用 + 等待登记 + 观察者）、§9、§10；
  `docs/zh-cn/design/index.md`（存活连接判定、client-io 清单、架构图）；
  `docs/en/design/index.md` 对应两条；`host_endpoint.h` / `local_host_runtime.cpp` 注释。

与 plan 的差异 / 保留项：

- `waitTurnResult` 用等待队列（`turnWaiters_`），不经过 `LocalReplyTicket`；`LocalReplyTicket`
  只用于输入受理与压缩应答；
- `input.queue.list` 的 `available` 恒为 `true`（原来靠连接快照判断可用性）；
- `session.stats` 直接读会话的 `contextStats`（`contextStatsSnapshot`），不再等 3 秒上下文统计；
- `session.list` 仍只传 `limit` / `beforeMs`（与改前一致，`keyword` / `beforeId` 未接）；
- `ClientRole::Control` / `isControlConnection` 与 `hasAliveUiConnection` 的排除逻辑保留（不再有
  控制面连接，行为等价）；
- 命令执行仍在 agent io 线程：HTTP/MCP/FFI 等处理器调用 `runCommand`，直接方法都在同一线程。

验证：

- `--quick lib`、`--quick test`、`--quick client` 构建通过。
- `agentxx_test --log-level warn boundaries test_modules control_identity control_info control_uri
  control_mcp control_commands`：boundaries 22、control_identity 59、control_info 98、control_uri 80、
  control_mcp 51、test_modules 5、control_commands 140，合计 passed=455 failed=0。
- `agentxx_test --log-level warn boundaries control_identity control_info control_uri control_mcp
  control_commands ffi_c_api jsonl_runner remote_agent`：22 + 59 + 98 + 80 + 51 + 140 + 625 + 18 + 368
  = passed=1461 failed=0（plan 里写的 `command_tools` 实际模块名是 `command`，另跑 80 passed）。
- 回归：`agent_host 271、local_host_runtime 66、command 80、input_delivery 145、session_admin 55、
  session_sync 38、cancel 46、agent 217`，合计 passed=918 failed=0。
- 全量留到本批结束（S13 后）一并跑。

### S9 插件模块整理（2026-12-20）

实际改动：

- client 侧插件与界面描述层运行时迁到 `plugin/client/`（仍在 libagentxx 内）：
  - 公共头 `agent/lib/include/agentxx/plugin/client/`：`client_plugin_manager.h`、
    `client_ui_content.h`、`ui_variables.h`、`builtin_tool_renderers.h`；
  - 源文件 `agent/lib/src/plugin/client/`：`client_plugin_manager.cpp`、
    `client_plugin_manager_domain_services.cpp`、`client_plugin_manager_net.cpp`、
    `client_plugin_kind.cpp`、`client_plugin_ui_binding.{h,cpp}`、`client_plugin_ui_content.cpp`、
    `client_ui_surface.{h,cpp}`、`ui_variables.cpp`、`builtin_tool_renderers.cpp`；
  - `net_service.*`、`plugin_sides.*`、`plugin_paths.*` 两端共用，留在 `plugin/`；
  - 所有引用 include 同步（client 头/源、lib、benchmark、test、ffi）；`test_boundaries.cpp`
    的两份禁用头清单改成新路径；`lib/CMakeLists.txt` 的插件框架探针 glob 改为
    `src/plugin/*.cpp` + `src/plugin/client/*.cpp`。
- `plugin_channel_agent_io.{h,cpp}` 从 `plugin/` 移到 `agent/io/`（头文件
  `agentxx/agent/io/plugin_channel_agent_io.h`），命名空间由 `agentxx::plugin` 改为
  `agentxx::agent`，类声明去掉 `agent::` 限定；`runtime_state.h` 字段改为
  `std::shared_ptr<agent::PluginChannelAgentIO>`，`plugin_manager_runtime.cpp` 同步。
- 去掉 `plugin → control` 的头文件依赖（插件模块内不再 include 任何 control 头）：
  - 新增 `agentxx/plugin/plugin_command_port.h`：`PluginCommandRequest`、
    `PluginCommandCallStart`（`Started` / `Failed` / `InvalidRequest`）、
    `PluginCommandPort`（`registerCommand` / `unregisterCommand` / `callCommand`）；
    `PluginManager` 新增 `setCommandPort` / `commandPort`（互斥量保护）；
  - 新增 `src/control/plugin_control_port.{h,cpp}`：`createPluginControlPort()` 把原
    `plugin_manager_vtable.cpp` 里 `agentxx.agent.control` 表的实现整段搬过来（命令规格构造、
    参数解析、命令表增删、`CommandCall` 构造与 `ControlPlane::runCommandEnvelope` 调用）；
    `ControlPlane::create` 把它装到插件管理器，`stop` / 析构时取下；
  - `plugin_vtable_control.cpp` 只做参数形状校验并转交 `commandPort()`，实际结果由端口返回的
    `run` 协程产出（沿用原来的 `pluginFailure` 与错误信封）。
- `plugin_manager_vtable.cpp`（4325 行）按接口表拆分：
  - `plugin_vtable_common.h`（259 行）：`enterHost` / `scopeOk` / `mountIn` / `noAgent` /
    `mountCall` / `asyncTableCall` / `ScopeRefKeep` / `asyncScopedTableCall` / `asyncQueryCall` /
    `takePluginString` / `mountOfOrThrow` 与 11 个 `vtableXxxIface()` 声明；
  - 11 个接口表文件 `plugin_vtable_{tools,permission,mount,session,graph,prompt,model,resources,runtime,net,control}.cpp`，各带上对应的 `vtableXxxIface()`；
  - 挂载表的一部分实现（资源、提示词、会话消息与共享存储）按领域拆成
    `plugin_mount_{resources,prompt,session}.cpp`；
  - 原文件只剩 `xx_query_interface` 分发、`xx_alloc` / `xx_free`、`hostVtable()` 与表查询的胶水。
- `PluginMount::Entry` 按注册类别拆子结构：`MountState mount`、`ToolRecords tools`、
  `PermissionRecords permissions`、`PromptRecords prompt`、`GraphRecords graph`（含
  `GraphRecords::NodeRegistration`）；访问点同步（`plugin_mount.cpp`、
  `plugin_manager_adapters.cpp`、`plugin_manager_lifecycle.cpp`）。
- 文档：`docs/{zh-cn,en}/design/index.md` 代码结构树（plugin 的 `client/` 子目录与 vtable 拆分、
  `plugin_command_port.h`、`io/plugin_channel_agent_io.h`）；`docs/{zh-cn,en}/design/plugins.md`
  的 agent_control 实现分工（表 → `PluginCommandPort` → `control/plugin_control_port.cpp`）与
  探针 glob 说明；`docs/zh-cn/design/ui-layer.md` 的 `client_plugin_ui_binding.h` 路径；
  `agent_plugin_kit.h` 注释里引用的 `plugin_manager_vtable.cpp` 改为分拆后的文件名。

kit 头审查结论（未拆，仅记录）：

- `agentxx/plugin/api/agent_plugin_kit.h` 约 3960 行 / 174 KB，`client_plugin_kit.h` 约 1600 行 /
  74 KB，都是 header-only 单入口 SDK（各自 include `plugin_kit.h`，client 另加
  `client_plugin_api.h` 与 `agentxx_ui_kit.g.h`），主体是模板与 inline 辅助；
- 可拆成伞头 + 分类子头（插件 include 路径不变），但风险在 include 顺序与单文件校验的假设；
  本批不动，后续若拆按接口表分文件并保持伞头内容不变。

与 plan 的差异：

- plan 写 `client_plugin_*` 与界面描述层运行时归到 `plugin/client/`；实际 `net_service.*`、
  `plugin_sides.*`、`plugin_paths.*` 两端共用，留在 `plugin/`。
- `PluginMount::Entry` 按注册类别拆了嵌套子结构，但仍是一个 `Entry` 类型（未抽成独立类型别名）。
- 去掉 `plugin → control` 依赖用“端口接口 + 注入”的方式：端口实现放 `src/control/`，
  插件管理器与 vtable 不再 include 控制面头文件。

验证：

- 增删源文件后重新 `cmake` 配置嵌套 lib / test 目录；`--quick lib`、`--quick test`、
  `--quick client` 构建通过。
- `agentxx_test --log-level warn boundaries plugins client_plugins plugin_runtime`：
  passed=3023 failed=0。
- `plugin_agent_runtime plugin_cleanup plugin_feature plugin_point plugin_net plugin_broadcast
  plugin_dispatch plugin_executor plugin_resources plugin_host_mount plugin_multi_mount
  plugin_multi_instance plugin_sdk plugin_bridge control_commands control_identity control_info
  control_uri control_mcp ffi_c_api jsonl_runner remote_agent config_keys test_modules`：
  passed=3630 failed=0。
- `tui_settings tui_input tui_form tui_tool_header ui_items ui_kit ui_capabilities ui_snapshot`：
  passed=1314 failed=0。
- 改动文件全部 UTF-8 无 BOM + LF，`git diff --check` 无输出。
- 全量留到本批结束（S13 后）一并跑。

### S10 配置与数据模型拆分（2026-12-20）

实际改动：

- `AgentConfig` 拆成可序列化设置与子代理瞬时覆写（`config.h` / `config.cpp` / `config_validation.*`）：
  - 新增 `struct SubagentOverrides`：`keepProvidedSystemMessage`、`requestToolsOverride`、
    `toolExecutionDisabled`、`inheritedWorktreePath`、`pluginMountExclude`（原来与 yaml
    配置同处一个类的瞬时字段）；
  - 原 `AgentConfig` 的可序列化字段与 `getSubagentModel` / `defaultModelName` /
    `resolvedWorkDir` / `validate` 移到 `class AgentSettings`；
  - `class AgentConfig : public AgentSettings` 只新增 `SubagentOverrides overrides;`
    （用继承保持 `config->model` / `config->workDir` 等既有写法不变）；
  - `validateAgentConfig` / `validateConfigPaths` / `validateAgentConfigWithPaths`
    参数改为 `const AgentSettings&`；
  - 删掉从不被读取的 `AgentConfig::currentSystemName` 及 `client/src/util/util.cpp`
    里的唯一赋值（顺带去掉那里的 `utilxx_base/system.h` include）。
  - 访问瞬时字段的调用点改走 `overrides.`：`agent_host.cpp`（`applyAsyncWorkOverrides` +
    `spawnOneTask`）、`nodes/modelcall.cpp`、`plugin_manager_lifecycle.cpp`、
    `tools/git_worktree.cpp`。
- `ModelConfig` 拆成三组（`config.h` / `config.cpp`）：
  - `ModelConnectionConfig`：name / type / baseUrl / apiKey / modelName /
    anthropicVersion / apiPath / extraHeaders / maxConcurrentConnections /
    connectTimeoutSeconds / readChunkTimeoutSeconds / sslVerify，带 `isValid` /
    `isOpenaiApi` / `isOpenaiResponseApi`；
  - `ModelRequestOptions`：extraConfig / outputIdleTimeoutSeconds / sendThinking /
    requestReasoningSummary / cacheControl；
  - `ModelCapabilities`：modelContextMaxToken / imageInput / audioInput / videoInput，
    带 `hasMultimodalInput`；
  - `class ModelConfig` 继承这三个数据分组并保留 `defaultModelConfig`，字段名不变。
- 子代理任务参数合并为一份（新增 `agentxx/base/subagent_task.h`）：
  - `struct base::SubagentTask`：`name`（原 `subagentName`）/ systemPrompt / message /
    messages(`optional<Json>`) / sessionId / tools / enableSummarization /
    keepProvidedSystemMessage / inheritRequestTools / toolExecutionDisabled / inherit /
    resultId / async / eventName；顺序沿用原 `SubagentBatchItem`，既有指定初始化写法不用改；
  - `events::SubagentBatchItem` 改为 `using SubagentBatchItem = agentxx::base::SubagentTask;`，
    `events.h` 改 include 新头；
  - `AsyncWorkSpec` 改为 `: SubagentTask`，只保留自己的字段（kind / asyncId / 归属 /
    model / 显式清单 / 会话存储 / 时限 / notifyDelivery / onEvent / toolName / toolArgs /
    maxConcurrent / baseConfig）；默认构造函数把 `name` 置 `"async"`；
    `sameContextSessionId` 删除（改用继承来的 `sessionId`）；
  - `taskOfSpec` 退化成 `static_cast<SubagentTask&>(task) = spec;`；`agent_host.cpp`
    提交快照改成 `static_cast<SubagentTask&>(spec) = task;` 再填身份/基准配置；
    `spawnOneTask` 形参改为 `const SubagentTask&`；
  - `messages` 由 `Json` 改为 `optional<Json>`，`submit` 与 `async_tools.cpp` 的空消息
    校验改成 `has_value() && ->is_array()`；
  - 工具与测试里的 `.subagentName` 改为 `.name`（`tools/subagent.cpp`、
    `middlewares/summarization.cpp`、6 个测试文件）。
- `AsyncWorkEntry` 拆展示视图与内部状态（`async_work.h` / `async_work.cpp`）：
  - `struct AsyncWorkView`：asyncId / kind / state / queueKey / creatorAgentId /
    creatorSessionId / owner / agentId / name / model / 时间戳 / delayMs /
    queueTimeoutMs / runTimeoutMs / error / hasError / canceled / delivered /
    resultText / resultPreview / resultBytes / seq；
  - `struct AsyncWorkInternal`：waiters / sessionDeliverySuppressed / spec / token /
    creatorCtx / metrics / maxConcurrent / delayUntilSteadyMs / queueDeadlineSteadyMs / wake；
  - `struct AsyncWorkEntry : AsyncWorkView { AsyncWorkInternal internal; };`，
    `async_work.cpp` 里内部字段统一 `entry.internal.xxx`；提交与改延时处的排队超时
    计算顺带拆成小分支（避开超长三目）。
- 文档：`docs/{zh-cn,en}/design/index.md`（base/ 树补 `subagent_task.h`、config.h 注释、
  AgentConfig 结构图、`inheritedWorktreePath` 标明在 `overrides`）；
  `docs/zh-cn/design/index.md` 压缩前缀那段的字段名改为 `overrides.*`；
  `docs/zh-cn/design/events.md` §8 补“任务参数只有一份定义 / 任务条目展示与内部拆开”要点。

与 plan 的差异 / 说明：

- 配置拆分用“`AgentConfig : public AgentSettings` + `SubagentOverrides overrides` 成员”
  与“`ModelConfig` 继承三个分组结构”实现：字段定义确实分成了独立类型，同时
  `config->model` / `mc.baseUrl` 等上千处访问与配置文件键都不用改；若要改成组合式访问
  （`config.settings.model`），再做一次机械迁移。
- `events::SubagentBatchItem` 直接是 `SubagentTask` 的别名（不再有自己的字段）；`async`
  标记放进 `SubagentTask`（后台任务侧不用它）。
- analysis.md 提到的“FFI buildConfigs 当第四处配置翻译点统一”不在 plan S10 的四项里，
  本步未合并（FFI 仍自行解析 JSON 填 `AgentConfig`，`config_loader` 在 client 侧）。

验证：

- `--quick lib` / `--quick test` / `--quick client` 构建通过；benchmark 嵌套工程
  `cmake --build agent/build/windows-debug/agentxx_benchmark_repo-prefix/src/agentxx_benchmark_repo-build
  --config Debug` 通过。
- `agentxx_test --log-level warn config_keys config_validation config_loader assembly_snapshot`：
  passed=759 failed=0。
- `agentxx_test --log-level warn agent_host async_tools async_work event_subagent events
  prompt_cache_prefix subagent_bus subagent_tool summarization`：passed=1370 failed=0。
- `agentxx_test --log-level warn config_keys config_validation config_loader assembly_snapshot
  agent_host async_tools async_work subagent_bus subagent_tool event_subagent events
  prompt_cache_prefix summarization ffi_c_api agent plugin_runtime plugin_agent_runtime`：
  passed=4033 failed=0。
- `boundaries`：passed=22 failed=0；改动文件 UTF-8 无 BOM + LF，`git diff --check` 无输出。
- 全量留到本批结束（S13 后）一并跑。

### S11 中间件状态与节点（2026-12-20）

实际改动：

- 图状态临时数据 (graphData) 改为类型化键：
  - `middlewares/middleware.h` 新增 `template<typename T> struct MiddlewareGraphDataKey {
    std::string_view name; }`；12 个 `graphDataKey_*` 从 `const std::string` 改为
    `constexpr MiddlewareGraphDataKey<T>`，T 即该键的值类型（`Json` / `std::string` /
    `size_t` / `std::vector<InterruptHandleArg>`）；
  - 四个访问器（`getGraphDataItemValue` / `setGraphDataItemValue` / `modifyGraphDataItemValue` /
    `removeGraphDataItem`）改为从键推导 T：调用方不再手写模板参数与字符串键，值类型与键不符
    直接编译失败；
  - `graphData` 成员改为私有，另留三个会话级方法 `hasSessionGraphData` /
    `clearSessionGraphData` / `graphDataSessionCount`；按名字删一条的入口收成私有的
    `removeGraphDataItemByName`；
  - 调用点同步：`agent_runner.cpp` 的中断参数直接读 `std::vector<InterruptHandleArg>`
    （原来先读 Json 再 `listFromJson`）；`summarization.cpp` / `modelcall.cpp` 的 token 用量、
    压缩失败计数、挂起提示 id 去掉 Json 判型；测试 `test_graph_data.cpp` /
    `test_subagent_bus.cpp` / `test_summarization.cpp` 与 benchmark 的 `bench_mem_logical.h`
    同步；
  - 删掉 `tools/tool_skill_search.h` 里既没有写方也没有读方的两个键
    （`graphDataKey_loadedTools` / `graphDataKey_loadedSkills`）。
- 中间件链与节点解耦：
  - 新头 `middlewares/middleware_handle.h`：`BaseMiddlewareHandleInterface` /
    `BaseMiddlewareHandle` / `MiddlewareWrapHandle` / `MiddlewareHooks` / `BaseMiddlewareState`
    与两个节点回调类型从 `middleware.h` 移入（`middleware.h` 仍 include 它，既有包含不用改）；
  - 新头 `middlewares/middleware_chain.h`：`snapshotMiddlewareHandles(weak_ptr<AgentContext>)`，
    `WrapHandleBaseNode` 只经它取 handle 快照；`nodes/wrap_handle.h` 的包含从
    middleware.h / neograph_json_bridge.h / string_util.h / sstream / variant / cstdlib 收到
    middleware_chain.h + exception.h + asio + fmt + log + neograph；
  - 新模块 `agent/tool_access.{h,cpp}`：`appendDynamicToolDefinitions` / `findDynamicTool`
    两个入口，`nodes/modelcall.cpp` 不再 include `plugin/tool_registry.h` 与
    `protocol/openai_provider.h`，`nodes/toolcall.cpp` 不再 include `plugin/tool_registry.h`；
  - 节点实现文件现在只 include agent / middlewares / tools/tool.h / protocol/provider_common.h /
    event / ui_desc。
- 文档：`docs/{zh-cn,en}/design/index.md` 的代码结构树补 `middleware_handle.h` /
  `middleware_chain.h` / `agent/tool_access.h`，`middleware.h` 的说明改成"中间件上下文 +
  图状态临时数据（类型化键）"。

与 plan 的差异：

- 没有拆"per-session 状态类"，采用 typed key：值仍存 `std::any`（图状态恢复要先读成 Json，
  按 T 转换的路径不变），类型正确性由键在编译期固定。
- 节点只剩 `protocol/provider_common.h` 一个协议头（`takeUsageDetail` 等模型用量 helper）。

验证：

- `--quick lib test` 构建通过；`agentxx_test --log-level warn boundaries summarization
  permission agent cancel graph_data message_supplement subagent_bus subagent_tool`：
  boundaries 22、graph_data 24、subagent_bus 19、subagent_tool 143、permission 45、cancel 46、
  message_supplement 95、summarization 485、agent 217，合计 passed=1096 failed=0。
- 注：测试可执行文件要从 `agent/build/windows-debug/exec` 目录跑（在仓库根目录跑会读到仓库根的
  `agentxx-config.yaml` 并卡在加载上）。

### S13 lib 子模块依赖方向检查（2026-12-20）

实际改动：

- `boundaries` 新增规则 18「lib 子模块依赖方向」：
  - `kLibModuleRules` 列出每个子模块允许引用的其它子模块；`base` / `ui_desc` / `store` 不引用
    任何其它子模块，`util` 只引用 `base`，`event` 引用 base/store/util，`feature` 引用
    base/event/util，`tools` / `nodes` / `protocol` / `middlewares` / `plugin` / `control` / `ffi`
    列各自允许集合，`agent` 可引用其余全部；
  - 模块名按文件所在目录取（`include/agentxx/<模块>/` 与 `src/<模块>/`，根下的单文件头不计）；
    只统计 `agentxx/<模块>/...` 形式的 include；
  - 两处报错：表里没登记的子模块（新增子模块要在清单里写明它能依赖谁），以及表里没允许的方向。
- 断掉两条反向依赖（去掉后 `store` 不再依赖 agent，`feature` 不再依赖 agent）：
  - 新增 `store/share_store_backend.h`：`ShareStoreBackend` 四个纯虚方法（`getShareStoreItem` /
    `updateShareStoreItem` / `addShareStoreItem` / `shareStoreLastId`）；`SessionStore` 继承它并给
    这四个方法加 `override`；`ValueStore` 的成员与构造参数改 `std::shared_ptr<ShareStoreBackend>`
    （调用点不用改：`shared_ptr<SessionStore>` 直接转换），`value_store.cpp` 不再包含会话库头；
  - 新增 `base/runtime_flags.h`：`devMode` 变量本体（`base::devMode`），`AgentConfigStatic::devMode`
    改成引用它的 `inline static bool&`（赋值与读取写法不变），`feature.cpp` / `registry.cpp` 改读
    `base::devMode`；
  - 删掉 `feature.cpp` / `registry.cpp` 对 `agent/config_static.h` 的 include。
- 文档：`docs/{zh-cn,en}/design/index.md` 代码结构树补 `base/runtime_flags.h`。

未做（plan 里"视需要一起做"的部分）：`agent/lib/CMakeLists.txt` 已是
`file(GLOB_RECURSE ... CONFIGURE_DEPENDS)`（新增源文件自动纳入），MSVC 侧也已由
`agentxx_split_object_sources` 按固定块数拆 OBJECT 目标，改显式源列表与按子目录拆目标收益不大，
本批不做。

验证：

- `--quick lib test client` 构建通过（拆分 client 源文件后 GLOB 自动重配重新收集源文件）。
- `agentxx_test --log-level warn boundaries storage_consistency share_store session_persistence
  feature_points config_keys settings_db`：boundaries 24（含规则 18 与扫描量下限）、
  storage_consistency 203、share_store 77、session_persistence 749、feature_points 129、
  config_keys 211、settings_db 73，合计 passed=1466 failed=0。

### S12 客户端（2026-12-20）

#### S12-1 按职责拆 TUI 客户端端点的源文件

`agent/client/src/io/tui/agent_tui.cpp`（3542 行、102 个成员函数）按职责拆成五个文件，
成员函数只在文件间移动（函数体一字未改）：

| 文件 | 行数 | 内容 |
|---|---|---|
| `agent_tui.cpp` | 约 700 | 线程与组件树生命周期：构造/析构、`start` / `stop`、帧统计、复制选中文本 |
| `agent_tui_endpoint.cpp` | 约 1700 | 客户端端点与请求应答：`onPeerMessage` / `onDelta` / `onSync` 与各类推送、`notePendingReply` / `takePendingReply` / `onReply`、分页拉取、输入发送与队列状态、连接状态与重试、`handleInterrupt` / `getInput` |
| `agent_tui_ui_actions.cpp` | 约 800 | 界面状态与动作分发：打开各类弹窗/菜单、侧边栏 tab、语言切换、toast、`postRedraw` |
| `agent_tui_plugin_ui.cpp` | 约 500 | 插件 UI 适配：内容渲染缓存、插件表单状态与提交、侧边栏区域点击与折叠态、面板增删与可见性上报、加载动画 |
| `agent_tui_update.cpp` | 约 250 | 更新检查的界面部分：结果展示与提示弹窗 |

- 原文件匿名命名空间里的小工具（`nextLocalRowId` / `foldLongUserMessage` /
  `foldLongUserMessages` 与 `kUpdateCheckDelay` / `kUiAnimationTick`）提到内部头
  `agent_tui_internal.h` 的 `tui_detail` 命名空间，供上面几个文件共用；
- 原文件里若干带理由的段注释（连接状态、本地消息条数上限、历史分页、会话列表分页、增量补拉、
  handleInterrupt、更新检查）随对应函数放回各新文件。

#### S12-2 插件界面适配的状态独立成 TuiPluginUiState

- 新增 `agent/client/include/agentxx-client/io/tui/tui_plugin_ui_state.h`：
  `struct TuiPluginUiState` 收拢插件界面适配用的状态（折叠展开态 `collapseStates`、内容渲染缓存
  `contentCache`、每帧值标记与帧序号、界面版本 `contentVersion`、插件表单 `forms` 与
  `formFocusedOwner`、面板挂载标志、通用 overlay 的来源/组件/版本）；
  `PluginFormData` 变成 `TuiPluginUiState::FormData`；
- `TUIClientAgentIO` 里原来的 11 个成员换成 `TuiPluginUiState pluginUi_;`，读写点改走
  `pluginUi_.xxx`（`agent_tui.h` 与 `agent_tui_plugin_ui.cpp` / `agent_tui_ui_actions.cpp` /
  `agent_tui.cpp`）；`touchUiContentVersion()` 改为 `++pluginUi_.contentVersion`。

与 plan 的差异 / 未做：

- plan 写“`TUIClientAgentIO` 拆为‘客户端端点 / 请求应答’与‘界面状态与动作分发’，插件 UI 适配独立”。
  目前做到：源文件按这三块 + 更新检查分开；插件界面适配的状态独立成 `TuiPluginUiState`（成员函数仍
  是 `TUIClientAgentIO` 的成员，在 `agent_tui_plugin_ui.cpp`）。**没做**的是把成员函数搬进独立类
  （需要一个宿主接口，跨线程投递与组件访问都要穿过去），以及 `overlays` / `ui_components` 按功能
  拆分与 `config_loader.cpp` 按 yaml 段拆分 —— 这几项改动面大、当次预算不够，留待下一批。
- 客户端 include 清理（只 include 库的公开类型头）未做：现在仍 include `agent/context.h`
  （`input_bar.h` / `tui_state.h` / `overlays.h`）与 `middlewares/middleware.h`（`agent_stdio.cpp`）。

验证：

- `tui_widget` 217、`tui_settings` 579、`tui_input` 125、`tui_scroll` 1061、`tui_form` 83、
  `tui_tool_header` 179、`ui_items` 117、`ui_snapshot` 22、`jsonl_runner` 18、`config_loader` 456，
  合计 passed=2857 failed=0（S12-1 之后）；S12-2 之后复跑同一组加 `boundaries`：
  passed=2881 failed=0。
- 批五结束全量 `agentxx_test --log-level warn`：**Total: passed=45590 failed=0**
  （本批开始前基线 45448；新增的是 boundaries 规则 18 带来的断言）。

#### S12-3 overlays.cpp 按弹窗类别拆文件

`agent/client/src/io/tui/components/overlays.cpp`（3285 行）拆成四个文件，成员函数只在文件间
移动（函数体未改）：

| 文件 | 行数 | 内容 |
|---|---|---|
| `overlays.cpp` | 约 750 | 通用 overlay（Text / Diff / Custom，插件 `open_overlay` 驱动）与 MermaidDiagramOverlay |
| `overlays_model.cpp` | 约 1120 | 模型与会话选择弹窗：ModelSelectorOverlay / ModelConfigOverlay / SessionSelectorOverlay |
| `overlays_settings.cpp` | 约 1020 | 设置与说明类弹窗：SettingsOverlay / LogMenuOverlay / UpdateNoticeOverlay / KeybindListOverlay / AboutOverlay / FailedComponentsOverlay |
| `overlays_panels.cpp` | 约 530 | PendingInputsOverlay / ContextOverlay |

- 各段自己的匿名命名空间助手跟着段落走；唯一被两段共用的是 `overlayScrollByKey`，提到
  `components/overlays_internal.h` 的 `overlay_detail` 命名空间（`inline`，形参写 `ftxui::Event`，
  因为头里没有 `using namespace ftxui`），四个文件各自 `using namespace ...::overlay_detail`。
- 文档：`docs/{zh-cn,en}/design/index.md` 的客户端组件树补这组文件的说明。

验证：

- `cmake --build <nested_client>` 通过；`agentxx_test --log-level warn boundaries tui_widget
  tui_settings tui_scroll tui_form tui_input tui_tool_header ui_items ui_snapshot`：
  boundaries 24、ui_items 117、tui_settings 579、tui_input 125、tui_scroll 1061、tui_form 83、
  tui_tool_header 179、tui_widget 217、ui_snapshot 22，合计 passed=2407 failed=0。

#### S12-4 config_loader 的 .env / yaml 底层辅助分文件

`agent/client/src/config_loader.cpp` 里 `static` 的底层辅助搬到新文件 `config_loader_yaml.cpp`，
声明放内部头 `config_loader_yaml.h`，都在 `agentxx::client::cfg_detail` 命名空间里
（`config_loader.cpp` 用 `using namespace` 引入，调用点未改）：

- 移走的函数：`openFileForRead`、`loadYamlFile`、`parseEnvLine`、`resolveBuiltinEnvVar`、
  `parseFullNumber`（模板函数，`inline` 定义放在头里）、`yamlToJsonResolveEnv`、`yamlToJson`、
  `isNodePresent`、`mapChild`、`nodeScalarText`、`nodeFingerprint`；
- 同一组里 `kSectionItemsKey` / `kSectionOverwriteKey` / `kSectionModeKey` / `kSectionRemoveKey` /
  `kSectionUseKey` 一起移进 `cfg_detail`（之前只有本文件用）；
- 公开接口（`loadDotEnv` / `loadOverrideEnv` / `setBuiltinEnvVar` / `resolveEnvVars`）、
  `parseYamlConfigNode`、列表段合并、分层加载与模型辅助函数留在 `config_loader.cpp`。

与 plan 的差异：plan 写“`config_loader.cpp` 按 yaml 段拆分”。这一步只把 .env 与 yaml 的底层
辅助（读文件、内置变量、YAML 转 JSON、只读节点访问）分出去；`parseYamlConfigNode`（约 870 行、
按 `model` / `mcp` / `skill` / `server` / `event` / `session` / `async_work` / `permission` /
`plugin` 等段顺序解析）仍是 `config_loader.cpp` 里的一个函数，下一条（S12-5）再按段拆成函数。

验证：

- `cmake --build <nested_client>` 与 `cmake --build <nested_test>` 通过（无警告、无链接错误）；
- `agentxx_test --log-level warn config_loader config_validation config_keys boundaries`：
  config_loader 456、config_validation 54、config_keys 211、boundaries 24，合计 passed=745 failed=0。
- 文档：`docs/{zh-cn,en}/design/index.md` 的客户端源文件树补 `config_loader_yaml.h/.cpp` 一行。

#### S12-5 parseYamlConfigNode 按 yaml 段拆成函数

`config_loader.cpp` 里约 870 行的 `parseYamlConfigNode` 把各段解析块提到新文件
`config_loader_sections.cpp`（声明在内部头 `config_loader_sections.h`，命名空间
`agentxx::client::cfg_sections`）；函数体仍是原代码（只换了个外层函数，缩进未改）：

| 函数 | 对应 yaml 段 |
|---|---|
| `parseModelSection` | `model.list` 条目与 `model.use` 用途模型名 |
| `parseMcpSection` | `mcp.list` 服务器条目 |
| `parsePathListSections` | `skill.list` / `memory.list` 路径列表 |
| `parseBasicOptions` | 顶层 `data_dir` / `work_dir` / `language` / `subagent` / `worktree` |
| `parseServerSection` | `server` 监听地址与 `/agent` 凭据 |
| `parseEventSection` | `event` 事件中心默认值 |
| `parseSessionSection` | `session` 展示历史常驻条数 |
| `parseAsyncWorkSection` | `async_work` 后台任务设置 |
| `parseDevModeOption` | 顶层 `dev_mode` |
| `parsePermissionSection` | `permission` 模式与白名单/黑名单 |
| `parsePluginSections` | `plugin.list` 条目、`thread_pool_workers` 与 `plugin.mount` |

- 签名统一为 `(YamlAppConfig& cfg, const YAML::Node& root, const EnvVarMap& dotEnvVars,
  const EnvVarMap& overrideEnvVars)`（`EnvVarMap` = `std::map<std::string, std::string>`）；
  `config_loader.cpp` 的 `parseYamlConfigNode` 现在只按固定顺序调用这 11 个函数；
- 新文件 `using namespace agentxx::client::cfg_detail;` 取 yaml 底层辅助（`mapChild` /
  `isNodePresent` / `parseFullNumber` / `yamlToJson*` 与 `kSection*` 常量）；
- 测试：`test_config_keys.cpp` 的源码扫描原来只读 `config_loader.cpp`，现在扫
  `config_loader.cpp` / `config_loader_sections.cpp` / `config_loader_yaml.h` 三个文件（否则只能扫到
  7 个键，下限断言 `>= 30` 失败）；`test_config_keys.h`、`test/CMakeLists.txt`、
  `test_framework.h` 与 `docs/{zh-cn,en}/{develop,design/implementation-notes}.md` 里“扫
  config_loader.cpp”的注释同步改为 `config_loader*.cpp`；
- 文档：`docs/{zh-cn,en}/design/index.md` 的客户端源文件树补
  `config_loader_sections.h/.cpp` 一行。

验证：

- `cmake --build <nested_client>` 与 `cmake --build <nested_test>` 通过（无警告、无链接错误）；
- `agentxx_test --log-level warn config_loader config_validation config_keys boundaries`：
  config_loader 456、config_validation 54、config_keys 211、boundaries 24，合计 passed=745 failed=0。

#### S12-6 客户端改 include 窄类型头

客户端原来直接 include 库的重量级模块头（`agent/context.h`、`middlewares/middleware.h`、
`middlewares/permission.h`、`plugin/plugin_manager.h`）；这一步把库里的类型拆成单独的窄头，
客户端只 include 它用到的那一份：

- 新增 `agent/lib/include/agentxx/middlewares/interrupt_handle_arg.h`：
  `InterruptHandleArg`（中断参数 + 中断 UI 描述）从 `middleware.h` 移到这里，`middleware.h`
  include 它；客户端读中断参数只带这份头 + `ui_desc/interrupt_ui.h`（`makeInterruptResult` /
  `interruptUiPlainText` 本来就在这个头里）；
- 新增 `agent/lib/include/agentxx/plugin/builtin_plugins.h`：`get_builtin_plugins` /
  `get_builtin_manifests` 的声明移到这里，`plugin_manager.h` include 它；`overlays_settings.cpp`
  操作内置插件清单只带这份头；
- 客户端 include 替换：
  - `tui_context.h`：`agent/context.h` → `agent/io/wire_messages.h`（只用到 `WireDirEntry`）；
  - `tui_state.h`：`agent/context.h` → `agent/conversation_types.h`（`ViewMessage` 等）；
  - `agent_tui.h`：去掉 `agent/context.h`（需要的类型经上面的头带入）；
  - `agent_stdio.cpp`、`agent_tui_endpoint.cpp`：`middlewares/middleware.h` → 上面两个窄头；
  - `agent_tui.cpp` / `agent_tui_plugin_ui.cpp` / `agent_tui_ui_actions.cpp` /
    `agent_tui_update.cpp`：去掉 `middlewares/middleware.h` 与 `middlewares/permission.h`（没用到）；
  - `overlays.cpp` / `overlays_model.cpp` / `overlays_panels.cpp`：去掉 `plugin/plugin_manager.h`
    与 `plugin/api/plugin_api.h`；`overlays_settings.cpp` 换成 `plugin/builtin_plugins.h`；
- 文档：`docs/{zh-cn,en}/design/index.md` 的 lib 目录树补两个新头。

仍 include 的库头是公开类型头：`agent/config_static.h`（`AgentConfigStatic` 取数据/工作目录）、
`agent/config.h` / `conversation_types.h`、`agent/io/wire_messages.h` / `agent_io.h`、`agent/model_registry.h`。

验证：

- `agent/script/windows_debug_build.bat --quick lib` 通过（新头安装到 install 前缀）；
- `cmake --build <nested_client>` 与 `<nested_test>` 通过；
- `agentxx_test --log-level warn boundaries config_keys config_loader tui_widget tui_settings tui_scroll
  tui_form tui_input tui_tool_header ui_items ui_snapshot jsonl_runner`：首跑 `tui_scroll` 的
  1 个案（`scrollOffset` 期望 307 得到 306，忽略时间窗内的滚轮判定，与 include 无关）失败，
  单独重跑 `tui_scroll` passed=1061 failed=0；其余模块合计 passed=3091 failed=0。

#### S12-7 ui_components.cpp 按功能拆文件

`agent/client/src/io/tui/ui_components.cpp`（3145 行）拆成四个文件 + 内部头，函数体只换位置
（只有移进 `ui_detail` 命名空间与去掉定义处的默认参数两件事，代码一字未改）：

| 文件 | 行数 | 内容 |
|---|---|---|
| `ui_components.cpp` | 约 1630 | 对外入口：能力段 `tuiUiCapabilities`、`adaptItems` / `adaptItem`、`renderItems` / `renderItem` / `renderItemJson`、`measureItem(s)`、`itemColor`、`resolveText`、`itemFromInterruptBlock`；主渲染分发 `renderItemRows` 与列表块（`renderListBlock` / `listButtonRows` / `resolveListLayout`）、文本加按钮合并 |
| `ui_components_base.cpp` | 约 240 | 基础换算：`spaces` / `contentWidth` / `numText` / `jsonText` / `jsonOf` / `optionIndex`、`colsOf` / `rowsOf` / `gapCols`、`tuiSpinnerFrame` / `SpinnerGlyphNode` / `spinnerGlyph`、`insetsOf` / `textOf`、`stackRows` / `textLines` |
| `ui_components_blocks.cpp` | 约 690 | 块渲染：`diffBlockLines`、`buildDiagram`、按钮（`buttonRoleOf` / `buttonCaption` / `buttonWidth` / `buttonElement`）、`actionIdOf`、`layoutColumnWidths` / `cellPadded`、`renderTable` / `renderKeyValue` / `renderTree`、`bucketize` / `renderSparkline` / `renderProgress` |
| `ui_components_form.cpp` | 约 580 | 交互控件与表单：控件渲染助手（`controlEditText` / `controlSelected` / `controlChecked` / `inputFieldWidth` / `maskedText` / `inputFieldRow` / `inputStepButton` / `addControlRegion`）、表单查找与数值助手（`findControl` / `defaultEditText` / `parseNumber` / `popCodePoint` / `validateNumber` / `stepOf`）、对外表单入口（`initFormState` / `collectControlIds` / `handleFormControlHit` / `handleFormSubmitHit` / `handleFormKeyInput` / `validateForm` / `formValues`） |

- 新内部头 `agent/client/src/io/tui/ui_components_internal.h`（`agentxx::client::ui_detail`）：
  `Insets` / `Row` / `Rows` 与上面 base/blocks/form 三组函数的声明（文档注释跟声明走），
  以及 `using` 类型别名（`Item` / `Edges` / `SizeValue` / `TextValue` / `Json` / `Element`）；
- 四个 cpp 都在 `namespace client` 里 `using namespace agentxx::client::ui_detail;`，
  所以调用点未改；对外入口仍留在 `namespace agentxx::client`（声明在 `ui_components.h`）；
- 原来在匿名命名空间里的 `Row` / `Insets` 移到 `ui_detail`（别的头里没有同名类型）。

验证：

- `cmake --build <nested_client>` 与 `<nested_test>` 通过；
- `agentxx_test --log-level warn boundaries ui_items ui_snapshot tui_form tui_input tui_widget
  tui_tool_header tui_context_overlay tui_sidebar tui_theme tui_ui_items tui_interrupt jsonl_runner`：
  boundaries 24、ui_items 117、ui_snapshot 22、tui_form 83、tui_input 125、tui_widget 217、
  tui_tool_header 179、tui_context_overlay 98、tui_sidebar 45、tui_theme 22、tui_ui_items 334、
  tui_interrupt 303、jsonl_runner 18，合计 passed=1587 failed=0。
- 本批（S12-4 ~ S12-7）之后全量 `agentxx_test --log-level warn`：**Total: passed=45590 failed=0**。

#### S12-8 插件界面适配独立成 TuiPluginUiAdapter

`agent_tui_plugin_ui.cpp` 里挂在 `TUIClientAgentIO` 上的 15 个插件界面适配成员函数搬进独立类
`TuiPluginUiAdapter`（状态 `TuiPluginUiState` 仍由 `TUIClientAgentIO` 持有，构造时按引用传入）：

| 内容 | 位置 |
|---|---|
| `TuiPluginUiAdapter` 声明 + `TuiPluginUiHost`（6 个函数对象：管理器 / 侧边栏 / 主题 / 重绘 / 执行器 / 运行标志） | `agent/client/include/agentxx-client/io/tui/tui_plugin_ui_adapter.h` |
| 实现（15 个函数从 `agent_tui_plugin_ui.cpp` 移过来，函数体只把 `pluginManager_` / `sidebar_` / `theme_` / `postRedraw()` / `pluginUi_` 换成 `host_.xxx()` 与 `state_`） | `agent/client/src/io/tui/tui_plugin_ui_adapter.cpp`（原 `agent_tui_plugin_ui.cpp` 删除） |
| `refreshRenderContext`（帧快照 + 插件注册表快照，属于帧循环） | 移到 `agent_tui.cpp` |
| `TUIClientAgentIO::pluginUi_` + `pluginUiAdapter_`（`std::shared_ptr<TuiPluginUiAdapter>`） | `agent_tui.h`；构造函数里用 lambda 填好 `TuiPluginUiHost` |

- 移走的函数：`reportSidebarRegionVisibility` / `syncPluginPanelSlotMount` / `reportOverlayVisible` /
  `addPluginPanelTab` / `removePluginPanelTab` / `pluginContentRender` / `renderPluginPanel` /
  `collapseExpanded` / `formFor` / `submitSidebarForm` / `cancelSidebarForm` /
  `handleSidebarFormKey` / `handleSidebarRegionClick` / `startUiAnimationTicker` / `hasUiAnimation`；
- `TUIClientAgentIO` 上只留 `addPluginPanelTab` / `removePluginPanelTab` / `renderPluginPanel` 三个
  转给适配器的内联方法（协议适配器 `tui_plugin_adapter.h` 与测试直接调用它们）；
- 其它调用点改走 `pluginUiAdapter_->xxx()`（`agent_tui.cpp` 的帧循环与事件、`tui_sidebar_content.cpp`
  的 Info 段落渲染、`agent_tui_ui_actions.cpp` 的 overlay 可见性上报）；
- `agent_tui_ui_actions.cpp` 的 `openOverlay` / `updateOverlay` / `closeOverlay` 仍是界面动作，
  继续读写 `pluginUi_.overlayComponent` / `overlayOwnerPlugin` / `overlayRev`；
- 侧边栏内置 tab 常量提到 `components/sidebar.h`（`kSidebarInfoTabId` / `kSidebarLogsTabId`），
  `TUIClientAgentIO::kInfoTabId` / `kLogTabId` 改成它的 `std::string_view` 别名（适配器不再包含
  `agent_tui.h`）；
- 文档与注释：`docs/{zh-cn,en}/design/index.md` 的 include / src 目录树换掉 `agent_tui_plugin_ui.cpp`
  并补 `tui_plugin_ui_adapter.h/.cpp`；`agent_tui_endpoint.cpp` / `agent_tui_ui_actions.cpp` /
  `agent_tui_internal.h` / `tui_plugin_ui_state.h` / `tui_sidebar_content.cpp` 里提到旧文件名的注释同步改。

验证：

- `cmake --build <nested_client>` 与 `<nested_test>` 通过；
- `agentxx_test --log-level warn boundaries tui_form tui_widget tui_input tui_interrupt tui_sidebar
  tui_context_overlay ui_items ui_snapshot tui_tool_header tui_theme tui_ui_items jsonl_runner`：
  boundaries 24、ui_items 117、ui_snapshot 22、tui_form 83、tui_input 125、tui_widget 217、
  tui_tool_header 179、tui_context_overlay 98、tui_sidebar 45、tui_theme 22、tui_ui_items 334、
  tui_interrupt 303、jsonl_runner 18，合计 passed=1587 failed=0；
- `agentxx_test --log-level warn tui_settings tui_scroll client_plugins config_loader`：
  tui_settings 579、tui_scroll 1061、client_plugins 1405、config_loader 456，合计 passed=3501 failed=0。
- S12-8 之后全量 `agentxx_test --log-level warn`：**Total: passed=45590 failed=0**。
