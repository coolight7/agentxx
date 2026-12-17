# 实施记录

## 进度
- [x] 问题 3：真实主轮次诊断测试复现（未复现“结果内容变成中断前内容”；确认同一共享 IO 根因下的展示历史覆盖路径）
- [x] 问题 1：子代理会话不再共享父会话 io（只共享总线；HIL 超时经 `AgentRunner::Hooks::hilTimeout` 传入）
- [x] 问题 2：继承生效工作目录与运行时权限状态；异步任务快照工作目录
- [x] 问题 3：随问题 1 修复（展示消息不再发到父会话）
- [x] 回归测试整理与构建验证
- [x] 文档与提交

## 改动文件
- `agent/lib/include/agentxx/agent/agent_runner.h`：`Hooks::hilTimeout`（可选，`std::chrono::milliseconds`）及超时策略注释
- `agent/lib/src/agent/agent_runner.cpp`：有 `hooks.hilTimeout` 时用它，否则仍读会话 IO 端点 `interruptTimeout`
- `agent/lib/include/agentxx/middlewares/permission.h`：`inheritRuntimeStateFrom` 声明；`RuleRecord` /
  `ruleHistory_` / `configDenyPaths_` 记录成员
- `agent/lib/src/middlewares/permission.cpp`：`setFilesystemPermission` / `addConfigDenyPath` 记录注册历史；
  实现 `inheritRuntimeStateFrom`（规则重放、配置拒绝路径、`noRuleOperator`、`fullAuthorized_`、会话隔离复制）
- `agent/lib/src/agent/agent_host.cpp`：
  - 匿名命名空间加 `findPermissionMiddleware`
  - `spawnOneTask` 工作目录继承改用 `getSessionWorkDir(parentSessionId)`（保留 worktree 标记）
  - `spawnOneTask` init 后继承父权限中间件运行时状态
  - `spawnOneTask` HIL 冒泡去掉 `subSession->io = parentSession->io`，只共享总线；取父会话
    `SessionServerAgentIO::interruptTimeout` 传 `hilTimeout`
  - `spawnBatch` 异步分支：补 `spec.inherit = task.inherit`（之前漏传）；写 `spec.workDir` 快照
- `agent/lib/src/tools/async_tools.cpp`：`AsyncRunTool` 提交时写 `spec.workDir` 快照
- `agent/test/core/test_agent_host.cpp`：把诊断函数改成 5 个回归用例 + 本文件内共享辅助
  （`HostMockIO`、脚本响应构造、`ViewReplica` 比对等）
- `agent/test/core/test_agent.cpp`、`agent/test/include/agentxx-test/core/test_agent.h`：mock 模型响应脚本
  （按请求顺序弹出 `content` / `tool_calls`）
- `docs/zh-cn/design/index.md`：worktree 子代理继承条目、子代理执行流程（工作目录与权限继承、
  HIL 冒泡只共享总线、HIL 超时来源）
- `TODOS.md`：删掉三条已完成的 subagent 待办（只提交这三行删除，用户其他未提交改动保留在工作区）

## 新增回归用例（`agent_host` 模块）
- `test_host_subagent_async_permission_resume`：异步子代理权限询问冒泡获批；父端点收不到展示增量；
  结果含中断前与恢复后正文
- `test_host_subagent_foreground_permission_result`：前景子代理权限询问；主会话工具行结果
  `SUB_PRESUB_FINAL`、LLM 上下文工具结果一致、子代理正文不进主会话增量、客户端副本与主会话展示一致
- `test_host_subagent_inherit_permission_and_workdir`：主会话记住的权限规则 / 完全授权 / 会话工作目录覆写 /
  worktree 隔离边界四项继承；整体权限询问次数只有主会话自己的一次
- `test_host_subagent_async_task_view_not_leaked`：子代理里 `agentxx_async_run` 结果注入子代理上下文，
  主会话端点与客户端副本都没有该事件展示消息，权限中断仍冒泡并恢复，主会话工具行结果完整
- `test_host_subagent_hil_bubble`：子代理普通 HIL（重复调用确认）经会话总线冒泡，结果完整、无展示增量泄漏

## 验证
- `agent/script/windows_debug_build.bat --quick`：通过
- `agentxx_test --log-level warn agent_host permission boundaries async_tools`：全部通过
  （agent_host 248 / permission 45 / boundaries 22 / async_tools 194 断言）
- 同批再跑 `async_work subagent_bus subagent_tool interrupt_bus`：全部通过（共 1019 断言）

## 遗留事项
- 问题 3 的用户现象（结果内容本身变成中断前内容）未独立复现；若后续再现，需看具体会话记录
- `docs/zh-cn/design/events.md` “子代理上下文继承父事件中心”与实现不一致
  （`initEventHub` 无条件新建，子代理实际持有自己的事件中心）；本次未改
- 子代理事件中心与父事件中心的协作语义若要按文档实现，需要事件投递按会话所属上下文路由，
  牵涉 EventHub 投递查找，未在本次范围
