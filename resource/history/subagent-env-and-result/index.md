# 子代理环境与结果问题

## 基准
- 日期：2026-12-17
- 提交：`6567e3a7`
- 难度：C
- 分类：bug 修复

## 目标
- 子代理创建的异步任务结果不再以展示消息形式追加到主会话
- 子代理默认继承主会话的运行时权限状态与生效工作目录
- 定位并修复：子代理把权限中断冒泡到主会话，处理并恢复后结果疑似变成中断前的消息内容

## 状态
- 已完成（问题 3 未单独复现：确认为问题 1 同一条共享 IO 路径造成的展示历史覆盖，随问题 1 修复）
- 提交：见 `git log`（提交信息 `子代理: 继承运行时权限与工作目录, 展示消息不再发到父会话`）

## 范围
- `agent/lib/src/agent/agent_host.cpp`：子代理派生（`spawnOneTask` / `spawnBatch`）
- `agent/lib/src/agent/agent_runner.cpp`、`agent/lib/include/agentxx/agent/agent_runner.h`：HIL 超时传递
- `agent/lib/include/agentxx/middlewares/permission.h`、`agent/lib/src/middlewares/permission.cpp`：运行时权限状态复制
- `agent/lib/src/tools/async_tools.cpp`：异步任务快照工作目录
- `agent/test/core/test_agent_host.cpp` 等测试与设计文档
- 不做的部分：不改 `SubagentInherit` 的重型资源开关语义（插件/MCP/Skill/Memory/RAG）

## 关键决策
- 子代理会话只共享父会话总线（HIL 询问经它冒泡），不共享父会话 IO 端点；
  `AgentRunner::Hooks` 增加可选 `hilTimeout`，派生方冒泡时从父会话 IO 端点
  （`SessionServerAgentIO::interruptTimeout`）取值传入，保持超时行为
- 运行时权限状态继承由 `PermissionMiddlewareHandle::inheritRuntimeStateFrom` 完成：
  - 记录经 `setFilesystemPermission` 注册的规则历史（含配置规则与“记住本次选择”）
    与 `addConfigDenyPath` 的配置拒绝路径，按原顺序重放给子代理（也记进子代理自己
    的历史，嵌套委派可继续继承）
  - 复制 `noRuleOperator` 与 `fullAuthorized_`（直接赋值，不广播授权状态事件）
  - 把父会话 id 的 `SessionFsIsolation` 复制给子代理会话 id
  - 不复制 `approvedTargets_`（按 toolCallId 记录，只属于原会话的执行）与工具权限
    声明（子代理按自己挂载的插件重新声明）
- 工作目录继承：`spawnOneTask` 取父上下文 `AgentContext::getSessionWorkDir(parentSessionId)`
  （worktree 绑定 > 会话工作目录覆写 > agent 配置）写入 `subCfg->workDir`；worktree
  绑定时另置 `inheritedWorktreePath`
- 异步任务快照：`spawnBatch` 的异步分支与 `AsyncRunTool` 把创建时生效的工作目录写进
  `AsyncWorkSpec::workDir`，创建者销毁后异步子代理仍沿用同一工作目录
- 父上下文不存在时（异步任务创建者已销毁）只继承配置快照与 `spec.workDir`，不继承
  运行时权限状态

## 结论
- 问题 1 根因：`spawnOneTask` 给子代理会话写 `subSession->io = parentSession->io`。
  展示历史增量（`WireDelta`）不带会话 id，子代理把待注入输入（如后台任务结果）
  落展示历史时经父会话端点发出，客户端把它追加到当前显示的主会话。
  修复后子代理会话 `io` 为空，所有“有 io 才发布展示增量”的路径对子代理安静。
- 问题 2：`makeSubagentConfig` 只复制 `AgentConfig` 静态配置；权限运行时状态在
  `PermissionMiddlewareHandle` 实例里、工作目录在会话状态/`getSessionWorkDir` 里，
  子代理都拿不到。按上面的关键决策补齐。
- 问题 3：用户描述的“结果内容变成中断前内容”未能独立复现（权限中断 + 恢复后的
  结果包含中断前正文与恢复后正文）。确认同一共享 IO 根因下的展示破坏路径：子代理
  展示消息的 id 从 `msg_000001` 重新计数，与主会话已有行同 id 时客户端
  `ViewReplica::upsertRow` 会按 id 整条替换，覆盖主会话行（工具行/消息行）。
  问题 1 修复后该路径消失；回归测试覆盖“子代理权限中断 + 后台任务结果注入”时
  主会话副本与主会话展示历史逐条一致、工具行写回完整结果。
- 额外发现（未修）：`docs/zh-cn/design/events.md` 写“子代理上下文继承父事件中心”，
  实际 `BaseAgent::initEventHub` 在 init 时无条件新建事件中心，`spawnOneTask` 里
  的 `subCtx->eventHub = parentAgentCtx->eventHub` 会被覆盖（子代理持有自己的事件
  中心，子代理内后台任务结果才能投递到子代理会话）。文档与实现不一致，留待单独处理。
