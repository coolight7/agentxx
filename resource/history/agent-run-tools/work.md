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
