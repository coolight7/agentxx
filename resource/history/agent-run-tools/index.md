# 子代理工具拆分：agent_run / agent_cancel / agent_query 与中断处理改造

## 基准
- 日期：2026-12-29
- 提交：`a7f89d54`
- 难度：S
- 分类：新功能

## 目标
- 把 `agentxx_subagent` 拆成三个模型可见工具：`agentxx_agent_run`、`agentxx_agent_cancel`、`agentxx_agent_query`。
- `agentxx_agent_run` 只运行一个 agent：`message` (string) 必填，作为 user 消息加入会话；不再支持 `tasks` 数组与
  `messages` 结构化消息列表；要同时跑多个 agent 就多次调用。
- 按会话 id 寻址：不带会话 id 新建会话并运行；带会话 id 继续运行（内存里没有则尝试从会话库装载）。
  给目标会话发消息走主会话同一套 `next-step` 投递：运行中 / 中断中登记为待注入输入，下一次 modelcall
  就注入；空闲时进队列开轮。`agentxx_agent_run` 等包含这条消息的轮次跑完才返回。
- `agentxx_agent_cancel` 只取消指定会话的当前轮，不清空队列，队列置 `Paused` 不自动开轮（下次调用开轮时解除）。
- `agentxx_agent_query` 用 `opt` 选择查询内容，默认 `info` 返回会话标题与状态（不存在、空闲/已完成、正在运行、
  等待中断应答）；另有 `interrupt`（该会话的待处理中断列表）与 `result`（最近一轮结果与回复）。
- 运行完成的 agent 会话留在内存：空闲 5 分钟或超过 LRU 上限 5 个时从内存回收；父 agent 销毁时子 agent 立即销毁。
- 项目明确支持、允许从磁盘加载会话恢复运行（主 agent 与 agent 工具会话一样）；不保证原有会话的事件、
  后台任务等内存态还在，这是预期设计。
- 中断处理改为直接上报给用户：源 agent 会话的展示历史加一条不可点击的“等待中断处理” Tip（`Role::Tip`，
  Tip 里带中断专用结构体）；输入框上方显示服务端全部会话的 `· 待处理中断 (n个)   处理`，点击弹窗列出中断；
  中断无论已处理、取消、超时还是失效都更新 Tip 状态；中断超时按原截止时间计算。
- 会话上下文改造：标题、消息队列等数据从端点侧迁到 `Session` / `AgentContext`；待处理中断表放 `AgentHost`
  （见 `plan.md` §4、§5.3）。

## 状态
- 设计文档已按反馈核对、整理（2026-12-29），待开始实现

## 范围
- 会话上下文（新增字段与队列迁移）：`agent/lib/include/agentxx/agent/context.h`、`agent/lib/src/agent/context.cpp`；
  会话运行时与收件箱：`agent/lib/include/agentxx/agent/io/session_inbox.h`、`agent/lib/src/agent/io/session_inbox.cpp`、
  `agent/lib/src/agent/io/session_endpoint.cpp`、`agent/lib/include/agentxx/agent/io/host_endpoint.h`、
  `agent/lib/src/agent/io/host_endpoint.cpp`。
- 中断处理：`agent/lib/include/agentxx/agent/io/interrupt_broker.h`、`agent/lib/src/agent/io/interrupt_broker.cpp`、
  `session_endpoint.cpp`、`agent/lib/include/agentxx/agent/io/wire_messages.h`、`agent/lib/src/agent/wire_protocol.cpp`、
  `agent/lib/src/agent/io/agent_io.cpp`、`agent/lib/src/agent/agent_runner.cpp`、`agent/lib/src/agent/base_agent.cpp`。
- 客户端界面（TUI）：`agent/client/src/io/tui/agent_tui*.cpp`、`agent/client/include/agentxx-client/io/tui/agent_tui.h`、
  `agent/client/src/io/tui/components/input_bar.cpp`、`agent/client/include/agentxx-client/io/tui/components/input_bar.h`、
  `agent/client/src/io/tui/components/interrupt_view*.cpp`、`overlays*.cpp`、`tui_i18n.cpp`、`message_list.cpp`。
- 工具与提示词：`agent/lib/include/agentxx/tools/subagent.h`、`agent/lib/src/tools/subagent.cpp`、
  `agent/lib/include/agentxx/middlewares/subagent_manager.h`、`agent/lib/src/middlewares/subagent_manager.cpp`、
  `agent/lib/src/agent/prompt.cpp`、`agent/lib/src/tools/async_tools.cpp`、`agent/lib/src/agent/async_work.cpp`。
- 容器与运行：`agent/lib/include/agentxx/agent/agent_host.h`、`agent/lib/src/agent/agent_host.cpp`、
  `agent/lib/include/agentxx/base/subagent_task.h`、`agent/lib/include/agentxx/event/events.h`。
- 会话持久化与检查点（中断记录、图 checkpoint）：`agent/lib/include/agentxx/agent/session_store.h`、
  `agent/lib/src/agent/session_store.cpp`、`session_db.cpp`、`agent/lib/include/agentxx/agent/checkpoint_store.h`、
  `agent/lib/src/agent/checkpoint_store.cpp`。
- 测试：`agent/test/core/test_subagent_tool.cpp`、`test_agent_host.cpp`、`test_async_tools.cpp`、
  `test_subagent_bus.cpp`、`test_prompt_stability.cpp`，以及会话队列 / 中断 / 恢复相关测试
  （`input_delivery`、`session_admin`、`interrupt_bus`、`session_persistence` 等）。
- 文档：`docs/zh-cn/design/index.md`、`events.md`、`plugins.md` 与 `docs/en/design/index.md`；
  `wire-protocol-fields.md` 生成物；配置键有变化时同步 `config-keys` 生成物。
- 不改：内部压缩路径 (`service.subagent.execute` 与 `ReqSubagentBatch` 的 `messages` 用法)。

## 关键决策
- 目标会话参数名用 `agentSessionId`（三个工具统一）。不用 `sessionId`（`toolcall.cpp` 执行前注入调用方会话 id），
  也不用 `session_id`（工具参数自动修复按“忽略大小写与下划线”改名，会把 `session_id` 和保留键 `sessionId`
  看成同一个参数）。
- 参数 `subagent` 改为 `agent_type`（默认 `agent_task`），相关代码与注释名称同步改；旧工具 `agentxx_subagent` 直接删除。
- `agentxx_agent_run` 发给目标会话的消息按主会话的 `next-step` 投递（运行中 / 中断中进 `Session` 的待注入输入，
  下次 modelcall 就注入；空闲时进队列开轮）；等包含这条消息的轮次跑完才返回。
  后续改造 toolcall 支持流式响应、强制 `agentxx_agent_run` 异步后再处理长时间等待的问题。
  `agentxx_agent_query` 的 `opt` 为 `info`（默认）/ `interrupt` / `result`。
- `agentxx_agent_cancel` 与主会话 `cancelTurn()` 一致：只取消当前轮，不清空队列，队列置 `Paused`、
  不自动触发下一轮；下一次 `agentxx_agent_run` 开轮时解除暂停、积压消息按队列继续。
  取消后回到空闲，无活动后按 5 分钟 / LRU 规则等待销毁。
- 空闲回收：运行完成后留在内存，空闲 5 分钟没有新调用或超过 LRU 上限 5 个时销毁 agent；
  父 agent 销毁时子 agent 立即销毁；根卸载 / 宿主关闭时全部销毁。
- 从磁盘加载会话：支持、允许从会话库加载会话恢复运行（主 agent 与 agent 工具会话同一条路径）；
  只恢复会话库里有的内容（上下文、展示历史、标题等），不保证事件、后台任务、权限记忆、图内存状态等
  内存态还在，这是预期设计；加载后按当前配置运行。
- 会话状态只保留四种：不存在、空闲（已完成，含会话库里有但未装载的冷会话）、正在运行、等待中断应答。
  “上一轮取消/失败/中断未解决”作为上一轮结果单独记录，不占状态值；“排队中”用队列长度表示。
- 消息队列从端点侧迁到 `Session` 上下文：端点只做跨进程、跨线程或模块间数据交互；程序内直接调用代码不依赖端点。
  agent 会话与主会话共用同一套队列状态：取消、上一轮失败或中断时队列置 `Paused`，暂停的队列不自动开轮，
  下次新输入解除暂停。
- 会话标题移到 `Session` 上下文，便于直接读取；自动标题在首条 user 消息写入时生成、用户改名立即写；
  持久化仍走会话库 `meta.title`。
- agent-io 的字段按“会话/agent 的业务状态归 Session / AgentContext，连接、重放、等待者归端点”划分迁移，
  清单见 `plan.md` §4.3。
- 中断处理直接上报给用户（不再在消息列表里点击处理，也不做模型逐层应答）：
  - 源 agent 会话的 viewMessage 加一条不可点击的“等待中断处理”消息，用 `ViewMessage::Role::Tip`；
    `TipData` 加一个中断专用结构体 `TipInterrupt`（`interruptId`、`TipInterruptStatus`、节点、handle、结果摘要），
    客户端据此特化渲染；删除 `Role::Interrupt` / `InterruptData` / `InterruptStatus` 与 `AgentRunner` 的
    `Hooks::onInterruptTip`。
  - 待处理中断表（全量列表）放 `AgentHost`；输入框上方一行 `· 待处理中断 (n个)   处理`：计数与列表是服务端
    全部会话的中断，推送给所有已连接客户端；多个客户端同时看同一份列表，任一客户端提交给服务端，
    服务端处理后推新列表；多客户端同时提交先到先得。
  - 超时按中断建立时算出的绝对截止时间（重启后不重置）；超时或源 agent 会话终止 / 回收 → 从列表移除并更新 Tip 状态。
  - 中断无论已处理、取消、超时还是失效，都更新源会话 viewMessage 里那条 Tip。
  - 待处理中断记录与图 checkpoint 随会话写入会话库，装载会话后能重建待处理中断并继续处理。
- wire 协议可以按需要重构，不要求兼容旧版本与旧插件：删 `WireInterruptRequest` / `WireInterruptExpired`，
  新增 `WirePendingInterrupts`（全量待处理列表），调整 `WireInterruptResponse`。
- 新增测试用例：中断的 agent 会话收到 next-step 消息时不触发会话执行、恢复后下次 modelcall 注入；
  运行中的 agent 收到消息在下次 modelcall 注入；取消只取消当前轮且队列暂停；重启程序恢复会话后还能重新处理中断；
  空闲回收与 LRU；父销毁级联；从磁盘加载会话继续运行。

## 结论
- 待实现后补充。
