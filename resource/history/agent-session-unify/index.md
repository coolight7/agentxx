# 所有 agent 会话一视同仁，外部可查看

## 目标

- 根会话、agent 会话（`agentxx_agent_run`）、一次性子代理、后台 agent 任务走同一条寻址与运行时路径：
  都能按会话地址关注、看展示历史与实时输出、看上下文统计与队列、回答中断。
- client 能列出并查看这些会话（含后台任务的对话），不再只看 `lastReplyText` 或后台任务清单。
- 插件接口能枚举并管理这些会话（列表、关注、输入、取消、查询）。
- 根会话现有的行为保持不变，不引入第二套驱动循环；线协议只加字段（另有一处字段含义调整，见 plan.md §4）。

## 状态

- 规划中（2026-12-31）：现状调查与方案已写入 [plan.md](plan.md)，未改代码；
  plan.md §7 的决策项等用户确认后开工。

## 范围

- 涉及：
  - `agent/lib/src/agent/agent_host.cpp`（agent 会话的创建、驱动、回收，`spawnOneTask`）
  - `agent/lib/include/agentxx/agent/io/host_endpoint.h`、`agent/lib/src/agent/io/session_endpoint.cpp`
    （`SessionRuntime`、`AgentEndpoint`）
  - `agent/lib/src/agent/io/session_event_fanout.cpp`（发布）
  - `agent/lib/src/agent/session_catalog.cpp`、`agent/lib/include/agentxx/agent/session_list_db.h`（列表）
  - `agent/lib/src/agent/pending_interrupt.cpp`（中断地址）
  - `agent/lib/include/agentxx/agent/io/wire_messages.h`、`wire_protocol.h`（列表与中断字段）
  - `agent/lib/src/agent/async_work.cpp`（后台任务会话）
  - client 端会话列表与任务展示（TUI）
  - 插件接口表（`plugin_api.h` 与对应 vtable）
- 不做：给一次性子代理注入新输入（只读查看）；跨进程查看别的进程的会话；子代理会话的独立权限模型；
  会话分叉与复制。

## 关键决策

（以下为倾向，尚未确认，见 plan.md §7）

- 地址沿用 `(agentId, sessionId)`，`agentId` 定为「会话所属的根 id」；会话种类与 `agentType` 作为属性，
  不加第三段地址、不新增会话寻址消息族。
- 驱动统一到 `SessionRuntime`：给 `SessionRuntime` 加「本会话使用的 agent」与种类属性，
  删掉 `AgentHost::driveAgentSession` 与 `AgentSessionInputSink` 这条并行驱动路径。
- 一次性子代理与后台 agent 任务在运行期间也有会话运行时（可被关注看实时），跑完停止运行时，
  历史仍可从会话库按只读方式查看。
- 回收：有连接关注时延长空闲超时，LRU 上限内优先淘汰无人关注的会话。

## 结论

（规划阶段，暂无）
