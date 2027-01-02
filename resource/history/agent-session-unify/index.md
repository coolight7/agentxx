# 所有 agent 会话一视同仁，外部可查看

## 基准

- 日期：2026-12-31
- 提交：`9d5bb7c7`
- 难度：S
- 分类：重构

## 目标

- 根会话（主会话、插件根会话、代码建的根会话）与 `agentxx_agent_run` 建的会话走同一条寻址与运行时
  路径，都能按会话地址关注、看展示历史与实时输出、看上下文统计与队列、回答中断。
- client 能列出并查看这些会话（含后台任务里跑的 `agentxx_agent_run` 会话）。
- 插件接口能枚举并管理这些会话（列表、关注、输入、取消、查询、创建 / 运行）。
- 会话创建与运行请求统一为扩展后的 `events::ReqAgentRun`；模型工具 `agentxx_agent_run` 只用现有
  参数、继承父会话；代码与插件可用同一份请求指定 kind、是否写会话库、模型 / 工具 / 挂载等。
- 会话种类只有 `agent`（根会话）与 `subagent`（派生会话）两个取值，不再置空；一次性子代理是同一
  创建入口的一次性预设（不写会话库、不接受外部输入、跑一轮后释放）。
- 后台任务只有「把一次工具调用放到后台跑」一种；`agentxx_agent_run` 只能经 `agentxx_async_run`
  启动；工具带启动方式属性（同步 / 异步 / 只能同步 / 只能异步）；任务运行超时改为取消并通知订阅者。
- 未发布，破坏性改动允许，不保留旧程序、旧插件、旧数据的兼容（旧会话数据加载报不兼容错误）。

## 状态

- 已完成（2027-01-01）：按 [plan.md](plan.md) 的 9 步全部实施，每步单独提交，详见 [work.md](work.md)。

## 范围

- 涉及：
  - `agent/lib/src/agent/agent_host.cpp`（统一会话创建入口、agent 会话驱动、`spawnOneTask`、
    `spawnBatch`、`registerAgentService`）
  - `agent/lib/include/agentxx/event/events.h`（扩展 `ReqAgentRun`，删只属于异步委派的响应字段）
  - `agent/lib/include/agentxx/base/subagent_task.h`、`agent/lib/src/tools/subagent.cpp`
  - `agent/lib/include/agentxx/agent/io/host_endpoint.h`、`agent/lib/src/agent/io/session_endpoint.cpp`
    （`SessionRuntime`、`AgentEndpoint`）
  - `agent/lib/src/agent/io/session_event_fanout.cpp`（发布）
  - `agent/lib/src/agent/session_catalog.cpp`、`agent/lib/include/agentxx/agent/session_list_db.h`、
    `agent/lib/src/agent/session_list_db.cpp`、`agent/lib/src/agent/session_db.cpp`、
    `agent/lib/src/agent/session_store.cpp`（列表、kind、格式版本）
  - `agent/lib/src/agent/pending_interrupt.cpp`（中断地址）
  - `agent/lib/include/agentxx/agent/io/wire_messages.h`、`wire_protocol.h`（列表、中断与后台任务字段）
  - `agent/lib/src/agent/async_work.cpp`、`agent/lib/include/agentxx/agent/async_work.h`
    （后台任务只留工具任务、运行超时改取消）
  - `agent/lib/src/tools/async_tools.cpp`、`agent/lib/include/agentxx/tools/tool.h`、
    `agent/lib/src/tools/tool.cpp`、`agent/lib/src/nodes/toolcall.cpp`（工具启动方式）
  - `agent/lib/src/agent/prompt.cpp`（工具说明）
  - `agent/lib/include/agentxx/plugin/api/plugin_api.h`、`agent/lib/src/plugin/plugin_manager_adapters.cpp`、
    `agent/lib/src/plugin/plugin_manager_runtime.cpp`、`agent/lib/src/plugin/plugin_vtable_runtime.cpp`
    （插件接口表）
  - client 端会话列表与任务展示（TUI）
- 不做：跨进程查看别的进程的会话；子代理会话的独立权限模型；会话分叉与复制；给一次性子代理
  注入外部输入。

## 关键决策

（均已在 2026-12-31 与用户确认，详见 plan.md §7）

- 地址沿用 `(所属根 id, 会话 id)`；种类（`agent` / `subagent`）与 `agentType` 是会话属性。
- 所有可寻址会话由 `SessionRuntime` 驱动（`SessionRuntime` 带「本会话用的 agent」与种类属性），
  删掉 `AgentHost::driveAgentSession` 与 `AgentSessionInputSink`；`agent.progress` / `agent.done`
  删除，进度与完成走会话事件。
- 一个创建入口：扩展 `events::ReqAgentRun` 作为统一请求，`AgentHost` 只有一份创建实现；模型工具
  只用现有参数，代码与插件可填完整字段。
- 一次性子代理 = 同一入口的一次性预设（`enableSessionStore = false`、`acceptExternalInput = false`），
  不写会话库、不列表、不可关注，跑一轮后释放；去掉 `session_id` 续跑。
- 后台任务只留工具任务，删 `AsyncWorkKind` 与 `WireAsyncWorkItem.kind`；运行超时改为取消任务并
  通知订阅者；`agentxx_async_await` 的等待超时只结束等待。
- 工具启动方式：`XXToolBase` 构造参数 + `extra["launchMode"]`（`both` / `synchronousOnly` /
  `asynchronousOnly`），插件用 `AgentxxPluginToolSpec::flags` 两个新位，默认 `both`；
  `agentxx_agent_run` = `asynchronousOnly`，`agentxx_async_run` = `synchronousOnly`。
- `list.db` 的 kind：根会话写 `agent`，派生会话写 `subagent`；默认列表只列 `agent`；旧数据不兼容
  （加载报错，不迁移）。
- 回收：有连接关注时不做空闲回收，LRU 优先淘汰无人关注的会话（5 分钟 / 5 个）。
- 新加的标识符与字段用完整单词，不用缩写。

## 结论

- 9 步完成：会话种类 `agent` / `subagent` 与统一创建入口（`ReqAgentRun`）；可寻址会话由
  `SessionRuntime` 驱动（关注 / 同步 / 增量 / 取消 / 中断 / 查询 / 列表 / 回收）；一次性子代理
  只在内存跑一轮；后台任务只剩工具任务、运行超时按取消收尾；工具带启动方式，
  `agentxx_agent_run` 只能经 `agentxx_async_run` 启动；旧会话数据与旧索引报不兼容；
  插件会话表追加 7 个会话控制成员（表尾追加，`VERSION` 2→3）；文档同步。
- 验证：各步 `windows_debug_build.bat --quick` 通过，测试模块见 [work.md](work.md) 各步；
  第 9 步 `boundaries` / `config_keys` 通过。
- 遗留：`async_work.interrupt_policy` 配置键已无使用方（仍能加载），待决定是否删除。
