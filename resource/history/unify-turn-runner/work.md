# 实施记录

## 进度
- [x] 写任务记录
- [x] BaseAgent 统一轮次核心与两个入口改造
- [x] spawnOneTask 改为调用统一核心
- [x] 补测试
- [x] 构建与测试验证
- [x] 更新设计文档与总结

## BaseAgent 统一轮次核心与入口改造
- `agent/lib/include/agentxx/agent/base_agent.h`：新增 `TurnRequest`（输入模式 / 用户输入字段 / 消息列表字段 / 共用运行选项）、`TurnOutcome`（结果、未处理中断、节点、可选最终结果、实际取消令牌）与 `runSessionTurnAsync` 声明。
- `agent/lib/src/agent/base_agent.cpp`：
  - `runTurnAsync` 改为组装 `UserText` 请求后调用 `runSessionTurnAsync`，返回 `outcome.result`；`io == nullptr` 的 headless 主轮次保持原行为不写提示行（`writeDisplayTips = io != nullptr`）。
  - `runSessionTurnAsync` 承接原主轮次流程：会话获取与线程绑定、插件轮次边界、会话总线复用/新建与 IO 注册、指标、`turn.start`、`EventBridge`（请求的额外回调作为 `origCb`）、提示行写入、`selectModel`、残留 `savedGraphData` 恢复、`UserText` / `Messages` 两种输入处理、`TurnStart`、取消令牌（复用或新建）与快照登记、`AgentRunner` 统一运行、错误/取消映射、轮末清理与统计提示、`turn.end`（`publishTurnEvents` 控制）、轮末补入、持久化、指标与写入代次作废。
  - `runInternalAsync` 去掉自建 `SessionTurnScope` 与直接 `engine->run_stream_async`，改为组装 `Messages` 请求调用 `runSessionTurnAsync`；保留 `LLM_TOKEN` 正文收集与 callback 转发、`cleanupAfter` 清理；核心返回后按原语义抛 `CancelledException` / `std::runtime_error`（含未处理中断）。
- `agent/lib/src/agent/stream/event_bridge.cpp`：`message_tip` 通道在无 io 时也写入展示历史（只不发实时增量）。
- `agent/lib/include/agentxx/agent/agent_runner.h`：注释改为统一核心与 hook 的说法。

## spawnOneTask 改为统一核心
- `agent/lib/src/agent/agent_host.cpp`：
  - 去掉重复的取消令牌/快照登记、自建 `RunConfig` 与 `AgentRunner` 调用，以及不再需要的 `agent_runner.h` include。
  - 保留 `progressCb`（正文累计与进度发布）、HIL 策略、模型固定与子代理总线 `service.subagent` 注册。
  - 构造 `TurnRequest`（`Messages` 模式）调用 `subagent->runSessionTurnAsync`；`appendUserViewMessages` 与 `publishTurnEvents` 在同上下文模式关闭。
  - 响应映射：取消（令牌取消或核心取消）→ `Canceled=true`；未处理中断 → 中断未处理错误；核心报错 → `Sub-agent failed: ...`；成功返回累计正文。

## 设计文档
- `docs/zh-cn/design/index.md` 与 `docs/en/design/index.md`：新增“统一轮次流程”小节，更新子代理流程、EventBridge 说明（headless 写展示历史不发增量）、无 IO 端点的影响与持久化说明。

## 测试与构建
- 新增 `agent/test/core/test_agent.cpp` 的 `test_agent_internal_turn_unified_components`：内部路径会话总线、取消令牌与快照登记、展示历史（用户行 / 助手行 / 轮次提示）。
- 扩展 `agent/test/core/test_agent_host.cpp` 的 `test_host_subagent_runtime_wiring`：子代理 `session->io == nullptr`，展示历史含用户行 / 助手行 / 轮次提示。
- `agent\script\windows_debug_build.bat --quick lib test`：两次均 ExitCode 0。
- 测试结果（全部 failed=0）：
  - `agent agent_host`：556 passed（agent_host 310、agent 246）
  - `session_persistence`：749 passed（首次运行 2 个失败，改为 headless 主轮次不写提示行后通过）
  - `boundaries`：26 passed
  - `state_machine`：7765 passed
  - `event_bridge`：263 passed、`event_hub` 318 passed、`event_stream` 34 passed、`event_subagent` 68 passed
  - `async_work`：146 passed、`subagent_tool` 170 passed
  - `acp`：79 passed、`a2a`：215 passed、`training`：97 passed
  - `summarization`：485 passed、`prompt_stability`：19 passed、`prompt_stability_io`：53 passed、`prompt_cache_prefix`：34 passed
  - `plugin_agent_runtime`：219 passed、`memgrowth`：15 passed
  - `persist_semantics` 35、`view_replica` 111、`interrupt_bus` 217、`local_host_runtime` 66、`permission` 41、`input_delivery` 152、`session_admin` 55、`session_sync` 61、`shutdown_stages` 26、`cancel` 46
- 行尾检查：改动的已有文件 `git ls-files --eol` 均为 `w/lf`；新增任务记录无 CR（LF）。

## 遗留事项
- 子代理默认没有会话存储，展示历史只留在内存；后续要做持久化查看可打开任务的会话存储（async work 的 `sessionStore`）或增加导出。
- 实时可视化（多端同步、实时流式行）仍需给子代理 / 内部路径接 IO 端点，本任务未做。
