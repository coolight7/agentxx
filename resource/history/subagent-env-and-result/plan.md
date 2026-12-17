# 计划：子代理环境与结果问题

## 1. 背景
`TODOS.md` 中有三条子代理相关待办：
1. 子代理创建的异步任务，结果会追加展示消息到主会话中。
2. 子代理默认继承主会话的权限、工作目录等环境。
3. 子代理把权限中断冒泡到主会话，主会话处理并恢复后，疑似子代理的结果变成中断前的消息内容。

## 2. 现状调查
### 2.1 展示消息发到主会话（问题 1）
- `AgentHost::spawnOneTask`（`agent/lib/src/agent/agent_host.cpp`，HIL 冒泡分支）给子代理会话写
  `subSession->io = parentSession->io; subSession->bus = parentSession->bus;`。
- 展示历史增量（`WireDelta`，`InsertMessage` 等）不携带会话 id，经 `session->io->sendToPeer`
  发给客户端当前会话。`agentxx::nodes::appendUserViewMessage`（`session_context.cpp` /
  `context.cpp`）在 `drainPendingSessionInputs` 把待注入输入落到展示历史时调用它。
- 子代理上下文里 `agentxx_async_run` 创建的异步任务，结果投递给子代理会话（
  `creatorSessionId` = 子代理会话 id）。`EventHub::deliver`（`event/hub.cpp`）找不到驱动端时
  落入待注入队列（`NextStep`）；子代理后续 modelcall 取用时走 `appendUserViewMessage`。
  因 `session->io` 是父会话端点，该展示消息会被客户端追加到当前显示的主会话。
- HIL 冒泡只依赖 `session->bus`（`PermissionMiddlewareHandle::requestPermission` 与
  `AgentRunner` 的 `ReqInterrupt` 都走 `session->bus->request`）；`session->io` 在
  `AgentRunner::run` 里只用于取 `SessionServerAgentIO::interruptTimeout`。

### 2.2 权限与工作目录继承（问题 2）
- `AgentHost::makeSubagentConfig` 仅复制 `AgentConfig` 静态配置；运行时权限状态在
  `PermissionMiddlewareHandle` 实例里：`fullAuthorized_`、`filesystemPermission`（含用户"记住
  选择"新增的规则）、`configDenyPermission_`、`noRuleOperator`、`sessionIsolations_`。
- `XXRouter` 没有遍历接口，当前 `setFilesystemPermission` / `addConfigDenyPath` 也没有记录
  已注册规则，无法把运行时规则复制给新中间件。
- 工作目录：`spawnOneTask` 只在父会话绑定 worktree 时写 `subCfg->workDir = wb.path`；并未使用
  `AgentContext::getSessionWorkDir(parentSessionId)`（worktree 绑定 > 会话覆写
  `sessionWorkDirs_` > `AgentConfig::resolvedWorkDir()`）。异步任务提交快照
  `AsyncWorkSpec::workDir` 已存在并被 `applyAsyncWorkOverrides` 使用，但 `Agentxx_async_run`
  与 `spawnBatch` 异步路径都没有填它。

### 2.3 权限中断恢复后的子代理结果（问题 3）
- 已用一个脚本化模拟模型的诊断测试覆盖了异步子代理 + 权限询问：批准后子代理继续执行，
  `RespSubagentBatchItem.content` 为中断前正文 + 最终正文拼接（`oss` 累积），尚未复现。
- 需要补一个"主会话真实发起 `agentxx_subagent`（图中断→委派→子代理权限冒泡主会话→主会话
  恢复）"的诊断测试，检查主会话消息、展示消息与子代理结果。

## 3. 方案
### 3.1 问题 1
- `spawnOneTask` 不再把父会话 `io` 写给子代理会话，只共享 `bus`。
- `AgentRunner::Hooks` 增加可选的 HIL 超时（由调用方传入），`spawnOneTask` 在冒泡时从父会话
  `io` 的 `SessionServerAgentIO::interruptTimeout` 取值传入，保持原有超时行为。
- 补回归测试：子代理里创建异步任务并完成，主会话端点不收到该任务的展示消息增量，主会话
  展示历史不含该任务结果。

### 3.2 问题 2
- `PermissionMiddlewareHandle` 记录注册过的规则（路径 + 操作 + 作用域）与配置拒绝路径，
  新增 `inheritRuntimeStateFrom(parent, parentSessionId, childSessionId)`：复制规则历史、配置
  拒绝路径、`noRuleOperator`、`fullAuthorized_`，并把父会话的 `SessionFsIsolation` 复制到
  子会话 id。
- `spawnOneTask` 里用父上下文 `getSessionWorkDir(parentSessionId)` 设置 `subCfg->workDir`
  （保留 worktree 的 `inheritedWorktreePath`）；在 `subagent->init()` 之后把父权限中间件的
  运行时状态复制到子代理权限中间件。
- `spawnBatch` 异步路径与 `AsyncRunTool` 提交快照时把当前会话生效工作目录写入
  `spec.workDir`，创建者销毁后异步子代理仍沿用同一工作目录。
- 补回归测试：主会话设置会话工作目录/完全授权/记住规则/worktree 隔离后派生子代理，
  子代理无需再次询问且写入主检出被拒。

### 3.3 问题 3
- 用真实主轮次 + 前景 `agentxx_subagent` + Mock IO 权限应答的诊断测试覆盖了权限中断与恢复，
  未复现“结果内容变成中断前内容”（结果均为中断前正文 + 恢复后正文）。
- 确认同一共享 IO 下的展示历史覆盖路径：子代理展示消息 id 从 `msg_000001` 重新计数，
  与主会话已有行同 id 时客户端 `ViewReplica::upsertRow` 整条替换会覆盖主会话行。
  问题 1 去掉共享 IO 后该路径消失；用“子代理权限中断 + 后台任务结果注入”场景 +
  ViewReplica 比对作为正式回归用例。

## 4. 边界与兼容
- 对外接口不变；`AgentRunner::Hooks` 只新增可选字段。
- 旧配置的权限行为不变；子代理继承只在能拿到父上下文时生效。

## 5. 验证
- `agent/script/windows_debug_build.bat --quick`
- `agentxx_test --log-level warn agent_host async_work async_tools event_subagent interrupt_bus`
- 新增用例模块与 `boundaries`（用词/分层规则）

## 6. 风险
- 去掉子代理会话 `io` 后，任何依赖子代理 `session->io` 的路径（展示增量、持久化失败提示）
  都不再输出；子代理本来就无对端，符合预期。
- 复制权限规则时若历史记录顺序与原注册不一致，可能覆盖顺序不同；按原注册顺序重放即可。

## 7. 实施结果与计划差异
- 问题 1、2 按方案实现；额外补了 `spawnBatch` 异步分支漏传的 `spec.inherit = task.inherit`
  （之前异步子代理拿不到继承开关）。
- `PermissionMiddlewareHandle::inheritRuntimeStateFrom` 重放规则时同时记进子代理自己的
  规则历史，嵌套委派的下一层可以继续继承。
- 问题 3 未单独复现“结果变成中断前内容”；按共享 IO 导致的展示历史覆盖路径随问题 1 修复，
  回归用例覆盖 ViewReplica 与主会话展示历史一致。
- 实际验证与提交见 `work.md`。
