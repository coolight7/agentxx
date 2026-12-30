# 工作记录：子代理工具拆分与中断处理改造

## 步骤 1：会话上下文（标题、消息队列、轮次状态）

### 改动
- `agent/lib/include/agentxx/agent/session_queue.h`（新增）
  - `SessionQueue`：消息队列本体、队列状态、条目编号（`q-N`）与待注入输入编号（`i-N`），
    以及"先跑队列再跑新输入"标记。结构与逻辑从 `SessionInbox` 搬出。
- `agent/lib/include/agentxx/agent/conversation_types.h`
  - `SessionQueueState` 与 `sessionQueueStateText` / `sessionQueueStateFromText` 从
    `wire_messages.h` 移到这里（会话概念，wire 继续经包含关系使用）。
- `agent/lib/include/agentxx/agent/io/session_inbox.h` / `session_inbox.cpp`
  - 收件箱不再自己保存队列成员，改为通过 `SessionInboxHost::inboxQueue()` 操作
    `SessionQueue`；collect 合并窗口与受理流程不变。
- `agent/lib/include/agentxx/agent/context.h` / `context.cpp`
  - `Session::title()` / `setTitle()`（与 `ContextStats::title` 同一份存储）。
  - `Session::queue()` / `queuePtr()` / `adoptQueue()` / `queueSize()`。
  - 轮次状态与上一轮结果：`turnActive()` / `setTurnActive()`、
    `SessionTurnOutcome`、`lastOutcome()` / `lastError()` / `noteTurnOutcome()`。
- `agent/lib/include/agentxx/agent/io/host_endpoint.h` / `src/agent/io/session_endpoint.cpp`
  - `SessionRuntime::inboxQueue()`：会话加载后直接用会话的队列，加载前先收在运行时自己的
    队列里，会话加载完成后并入会话。
  - 驱动循环同步 `Session::setTurnActive` 与 `noteTurnOutcome`；标题读写改走
    `Session::title()` / `setTitle()`。
- `agent/lib/src/agent/session_store_hooks.cpp`
  - 自动标题改用 `Session::title()` / `setTitle()`。
- `agent/test/core/test_input_delivery.cpp`
  - `FakeHost` 补 `inboxQueue()`。

### 验证
- `agent/script/windows_debug_build.bat --quick` 通过。
- `agentxx_test input_delivery` 152 通过；`cancel` 46 通过；`session_admin` 55 通过。

## 步骤 2：中断处理改造（待处理中断表、提示消息、全量列表）

### 改动
**展示消息 (`conversation_types.h`)**
- 删 `ViewMessage::Role::Interrupt`、`InterruptData`、`InterruptStatus`、`ViewMessage::interrupt`。
- `TipData` 加 `std::optional<TipInterrupt> interrupt`；`TipInterrupt` 字段 `interruptId`、
  `node`、`handle`、`status`（`TipInterruptStatus`: Pending/Handled/Canceled/Timeout/Invalid）、
  `resultText`；角色字符串去掉 `interrupt`；`toJson` / `fromJson` 的 tip 段带中断信息。

**待处理中断表 (`agent/lib/include/agentxx/agent/pending_interrupt.h` / `src/agent/pending_interrupt.cpp`，新增)**
- `PendingInterruptCenter`：`ask()`（写源会话等待提示 → 入表 → 推全量列表 → 等应答/超时/
  轮次取消）、`resolve()`（先到先得）、`cancelSession()`（轮次取消按"已取消"结束）、
  `invalidateSession()`（会话终止/回收按"失效"结束）、`pendingList()`、`listMessage()`、
  `publishList()`（修订号加一后广播）。
- 源会话展示历史写 `Role::Tip` + `TipInterrupt`（`Waiting for interrupt handling ...`），
  终态改同一条提示的状态与结果文本。
- `AgentHost` 持有它（`interrupts()`），`broadcastToClients()` 经 `HostEndpoint::publishHost`
  发给全部连接；`detachNodeForClose` / `destroyAgentAsync` 对会话调 `invalidateSession`。
- `InterruptBroker` 只保留压缩应答（删未决中断表、`resolve` / `failAllPending` / `pendingRequests`）。

**wire 协议 (`wire_messages.h` / `wire_protocol.h/.cpp`)**
- 删 `WireInterruptRequest` / `WireInterruptExpired`；加 `WirePendingInterrupt`、
  `WirePendingInterrupts`（`revision` + 全量 `items`）；`WireInterruptResponse` 改为
  `agentId + sessionId + interruptId + result + canceled + reqId`，路由改到 Host 级。
- `HostEndpoint::handleInterruptResponse`：结果对象（兼容 `{"values": ...}` 展开）→
  `interrupts().resolve(...)`；失败回 `WireReplyReason::InterruptNotFound` 并带当前状态与最新列表。
- `handleHello` 握手应答后推一次全量列表。
- `SessionRuntime::handleInterrupt` 经 `host->interrupts().ask(...)`，传 `Session` 与取消令牌。
- `SessionRuntime::onCancel` 调 `cancelSession`（没有取消令牌时也要结束等待方）；
  `stopImpl` 先对会话 `invalidateSession`。
- `HostEndpoint::submitLocalMessage`：不在容器 io 线程时先投递过去再路由（避免与容器 io 线程
  同时访问会话队列）。
- 控制面 `interrupt.list` / `interrupt.respond` 走 `host->interrupts()`；HTTP SSE 删旧两类消息。
- 会话库读回时 `Pending` 状态的中断提示先标为 `Invalid`（等重建中断时再置回）。

**客户端端点适配**
- `EmbeddedClientAgentIO`：`currentPendingInterruptId_` 换成受互斥锁保护的待处理 id 集合；
  提交时先到先得。
- `PluginChannelAgentIO`：处理 `WirePendingInterrupts`，新出现的发 `beginInterrupt` + 事件 +
  等待协程，消失的发 `expireInterrupt` + 事件。
- `FfiClientAgentIO`：处理 `WirePendingInterrupts`，新出现的发 `AGENTXX_FFI_EVT_INTERRUPT_REQ`
  （payload 带中断 id/地址/agentType/会话标题/节点/handle/argJson/时间），
  消失的发 `AGENTXX_FFI_EVT_INTERRUPT_EXPIRED`。

**客户端 TUI**
- 删 `interrupt_view.*`（4 个文件）与消息列表里的中断表单（`Role::Interrupt`、命中区、
  `InterruptUIState`、结果通道等）；`MessageListComponent` 对 `TipInterrupt` 提示渲染一行
  不可点击状态（`interrupt.header` + 各状态文案），不折叠、不进折叠命中区。
- `TUIRenderState` 加 `pendingInterrupts` 与 `pendingInterruptsRevision`；
  `TUIClientAgentIO::onPeerMessage` 处理 `WirePendingInterrupts` 整份替换。
- `InputComponent`：有中断时输入框上方画 `· 待处理中断 (n个) [ 处理 ]` 行，点击触发
  `onOpenInterrupts`；`pendingInterruptCount` 取本帧快照条数。
- 新增 `InterruptOverlay`（`components/overlays/interrupt_overlay.h` +
  `components/overlays_interrupt.cpp`）：列表（会话标题或 id / agent 类型 / 节点与 handle /
  描述概要，上下键选择、Enter 或点击进表单、Esc 关闭）与表单（描述头行分段 + 声明式控件层，
  提交 / 取消回传，条目从列表消失时退回列表，Esc 退回列表）。
- `TUIClientAgentIO::submitInterruptResponse` 发 `WireInterruptResponse`（按
  agentId + sessionId + interruptId 定位）；`openInterruptListOverlay` 打开弹窗。
- `tui_i18n` 加中断相关文案（输入栏行、弹窗标题/提示/空态、提示各状态、
  `interrupt.noDescriptor`）。

**生成物**
- `agent/schema/wire-schema.json` 与 `docs/zh-cn/design/wire-protocol-fields.md` 重新生成
  （消息类型数 44 → 43）。

**测试**
- `test_tui_interrupt` 重写：提示各状态渲染（不可折叠、更新的状态）、输入栏中断行（显示/
  点击/位于队列行之上）、中断弹窗（空列表、列表项内容、上下键与 Enter、点击列表项、文本/选择/
  勾选/数值控件、校验拦截、确认与取消按钮、点击即提交、权限卡片头行分段、缺失描述、
  条目消失退回列表、列表变短选中位置、表单头部与结果值）、`WirePendingInterrupts` 更新共享状态。
- `test_remote_agent`：中断用例改按全量列表断言（超时、行生命周期、多连接、断线不停止、
  过期取消）；`test_session_persistence` / `test_tui_stream` / `test_view_replica` /
  `test_wire_roundtrip` / `test_wire_schema` 改 Tip + TipInterrupt 与新的 wire 消息。

### 验证
- `agent/script/windows_debug_build.bat --quick test` 通过；`--quick client` 通过。
- 模块通过：`tui_interrupt` 155、`tui_stream` 186、`view_replica` 111、`wire_roundtrip` 374、
  `wire_schema` 1080、`interrupt_ui` 339、`tui_input` 126、`tui_form` 102；
  `boundaries` 26、`remote_agent` 425、`session_persistence` 751、`interrupt_bus` 217、
  `cancel` 46、`input_delivery` 152、`session_admin` 55、`control_commands` 446、
  `ffi_c_api` 630（工作目录在 `agent/build/windows-debug/exec` 才找得到插件）、
  `agent_host` 341、`subagent_bus` 19、`subagent_tool` 186、`async_tools` 198、
  `event_delivery` 65、`session_sync` 61、`local_host_runtime` 66、`race_guards` 68、
  `message_supplement` 95、`permission` 41、`checkpoint_store` 52、`summarization` 485、
  `prompt_stability` 19、`prompt_stability_io` 53、`prompt_sources` 47、
  `prompt_cache_prefix` 34、`plugin_sdk` 166、`control_mcp` 51、`jsonl_mode` 78；
  客户端同步模块合跑 15454 全过。
- 修两个本次改动引出的问题：轮次取消要结束本会话等待中的中断（`cancelSession`）、
  `submitLocalMessage` 跨线程访问会话队列（改为投递到容器 io 线程）。

### 剩余（后续步骤）
- 待处理中断记录与图 checkpoint 写入会话库、重启/加载后的恢复入口（§5.4）→ 步骤 5。
- 文档更新：`index.md`、`events.md`、`plugins.md`、`ffi.md` 与英文对应页、FFI dart 示例
  （不再有 `value` 字段）→ 步骤 6。
- `resolve()` 的地址不匹配只记日志（不拒绝）；需要严格校验时再收紧。

## 步骤 4 + 5：agent 会话三工具与主程序会话登记表

### 改动
**工具层**
- `agent/lib/include/agentxx/event/events.h`：`Topic::AgentRun/AgentCancel/AgentQuery`
  (`agentxx.agent.service.agent.run/cancel/query`) 与请求/响应结构
  `ReqAgentRun/RespAgentRun`、`ReqAgentCancel/RespAgentCancel`、
  `ReqAgentQuery/RespAgentQuery`。
- `agent/lib/include/agentxx/tools/subagent.h` / `src/tools/subagent.cpp`：
  - `AgentSessionToolBase` 与三个工具 `AgentRunTool` (`agentxx_agent_run`)、
    `AgentCancelTool` (`agentxx_agent_cancel`)、`AgentQueryTool` (`agentxx_agent_query`)；
    参数 `agentSessionId` / `agent_type` (默认 `agent_task`) / `message`，查询 `opt` =
    info / interrupt / result。
  - `renderAgentSessionFooter`：`[agent session: <id>]`；错误文案
    `Arg \`message\` is empty`、`Arg \`agent_type\` is not one of [...]`。
- `agent/lib/src/middlewares/subagent_manager.cpp`：不再注入 `agentxx_subagent`，
  改为注入三个 agent 会话工具；默认模板名 `subagent_task` → `agent_task`；
  `SubAgentManagerTool` 与 `service.subagent.execute` 留给内部路径。

**主程序 (`agent_host.h` / `agent_host.cpp`)**
- `AgentSessionRecord` 登记表：`runAgentSession` / `cancelAgentSession` / `queryAgentSession` /
  `agentSessionCount` / `sweepAgentSessions` / `agentSessionTurnActive` /
  `submitAgentSessionInput`。
- 驱动循环 `driveAgentSession`：从 `Session` 队列取消息跑 `runSessionTurnAsync`；干净结束且
  队列空置 `Idle`，否则继续；错误 / 取消 / 未处理中断把队列置 `Paused`；`Session::inputSink`
  接到主程序入口 (与主会话同一条 next-step 投递路径)；流式片段累加成本轮回复文本。
- 创建：`createAgentSession` 注册 agent 节点与会话，继承创建者插件 / 工具 / MCP / Skill /
  Memory、权限运行时状态 (`inheritRuntimeStateFrom`)、工作目录与 worktree、会话存储
  (`{创建者存储根}/{创建者会话 id}/agent`)；模型按 `model.use.subagent` 固定。
- 新会话 id `agent_<agent_type>_<agentId>_<seq>`；`loadAgentSession` 从会话库加载续跑。
- 取消：只取消当前轮令牌并把队列置 `Paused`，不清空；下一次 `run` 解除暂停。
- 查询：`info` (状态 / 队列长度 / 最近结果) / `interrupt` (待处理中断) / `result`
  (最近助手回复；冷会话只读会话库)。
- 回收：空闲 5 分钟 (`agentSessionIdleTimeout`) 或超过 5 个 (`maxAgentSessions`) 回收最久未用
  的空闲会话，运行中不回收；`destroyAgentAsync` 级联销毁子会话。
- 中断与权限：`registerAgentSessionInterruptResponders` 把 agent 会话的询问接到
  `AgentHost::interrupts()` 待处理中断表 (与主会话同一张表)。

**持久化 (§5.4)**
- `session_store.*` / `session_store_hooks.*` / `context.h`：`metaText` / `setMetaText` 与
  `Session::metaText` / `setMetaText`。
- `pending_interrupt.*`：`PendingInterruptCenter::persistSession` / `restoreSession`；
  中断记录写 meta `pending_interrupts`；恢复后按原 `deadlineMs` 等剩余时间，回答走
  `storedAnswers_`，重新询问时直接取用。
- `checkpoint_store.*`：`SessionCheckpointStore` (meta `graph_checkpoint` /
  `graph_pending_writes`)；`BaseAgent` 在会话存储开启时用它做图 checkpoint 持久化。

**客户端工具行与文案**
- `builtin_tool_renderers.*`：内置工具行 7 → 9 个 (新增 `Agent/Run` `Agent/Cancel`
  `Agent/Query` 与后台任务族)，折叠内容分别为 `<agent_type> · <message 首行>` /
  `cancel <agentSessionId>` / `<opt> <agentSessionId>` 等。
- `prompt.cpp` / `summarization.cpp` / `chatbot` / `async_work.cpp` 等提示词与注释改名。

### 验证
- `--quick test` 编译通过；模块通过：`subagent_tool` 186、`agent_host` 350、`async_tools` 198、
  `async_work` 158、`event_subagent` 69、`client_plugins` 1435、`prompt_stability` 19、
  `prompt_cache_prefix` 34、`prompt_sources` 47、`prompt_stability_io` 53、`summarization` 485、
  `boundaries` 26、`tui_tool_header` 180。
- 适配测试：`test_subagent_tool` (footer `[agent session: ...]`)、`test_event_subagent`
  (结果带会话标识行)、`test_async_tools` (改 `agentxx_agent_run`)、`test_async_work`、
  `test_agent_host` (新增 `HostPendingResponder` 应答待处理中断表；脚本调用改
  `agentxx_agent_run`；权限/中断用例改断言 responder 计数)、`test_client_plugins`
  (内置工具行 9)、`test_tui_tool_header`。

## 步骤 6：测试模块 `agent_session` 与文档

### 改动
**新测试模块**
- `agent/test/include/agentxx-test/core/test_agent_session.h`、
  `agent/test/core/test_agent_session.cpp` (156 断言)：中断后的 next-step、运行中投递
  next-step、取消暂停队列、空闲回收、LRU 上限与运行中不回收、父销毁级联、从会话库重载、
  模拟重启后恢复待处理中断并从 checkpoint 续跑。
- `agent/test/test.cpp` 与 `test_module_list.h` 注册 `agent_session`；
  `docs/zh-cn/design/test-modules.md` 重新生成。

**文档**
- `docs/zh-cn/design/index.md` + `docs/en/design/index.md`：工具表、`SubagentManagerMiddleware`、
  async_run 段、agent 会话与内部委派两段流程、中断 UI 说明 (待处理中断表 + Tip +
  `InterruptOverlay`)、wire 消息目录 (`pending_interrupts`、`interrupt_response`)、配置注释、
  文件树、附录 ViewMessage (TipInterrupt)、架构图 (wire 与 handleInterrupt)。
- `docs/zh-cn/design/events.md`：async_run/async 示例与说明改 `agentxx_agent_run`，续跑参数
  `agentSessionId`，`[agent session: <id>]`。
- `docs/zh-cn/design/plugins.md` + `docs/en/design/plugins.md`：内置工具行覆盖清单与
  §19.4 通道事件 `INTERRUPT` payload (`id` / `node` / `handle` / `argJson`)。
- `docs/zh-cn/design/tui.md`：组件表 (`InterruptOverlay`、输入框待处理中断行)、中断应答
  说明 (全量列表 + 弹窗 + `WireInterruptResponse`)、Tip 中断状态提示。
- `docs/zh-cn/design/ffi.md` + `docs/en/design/ffi.md`：`EVT_INTERRUPT_REQ` payload 新字段，
  取消应答写法，`InterruptOverlay` 引用。
- `README.md` / `docs/en/README.md`：Sub-Agent 段改为 agent 会话三工具。
- `agent/lib/include/agentxx/ffi_api.h` 注释、`agent/ffi/dart/lib/agentxx_ffi_bindings.dart`
  对应注释、`agent/example/ffi/dart/lib/src/events.dart` (`InterruptReqEvent` 新字段，去掉
  `value`)、`agent/ffi/dart_wire/lib/src/messages.dart` + `wire_client.dart`
  (`WirePendingInterrupt(s)`、`WireInterruptResponse` 改 `interruptId` / `canceled`)。

### 验证
- `agent/script/windows_debug_build.bat --quick test` 通过。
- 模块通过：`boundaries` 26、`test_modules` 3、`agent_session` 156、`agent_host` 350、
  `subagent_tool` 186、`async_tools` 198、`async_work` 158、`event_subagent` 69、
  `prompt_stability` 19、`client_plugins` 1435、`tui_interrupt` 155。
- `git diff --check` 无输出；改动与新增文件均为 LF 无 BOM。

### 剩余
- 英文文档只有 `docs/en/design/{index,plugins,ffi}.md` 与 `docs/en/README.md` 对应页
  (`events.md` / `tui.md` 只有中文版)。
- 未跑完整顶层 release 构建 (需要时再跑)。
