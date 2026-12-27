# 实施记录

## 进度

- [x] 分支准备：`wip/lean` 从原 main（c5574634）复制，main 退回 `origin/main`（41290df2）
- [x] M4：事件结束后再发布改为重新打开（Lean 模型、C++、测试、文档）
- [x] M1 小口：`drop_claim` 接入；中断回显说明更正
- [x] M1 日志提交对齐：收件箱、用量、标题写入经受检模块，`writerEpoch` 与库的
  `writer_epoch` 对齐
- [x] M5 租约覆盖：图节点回调、命令执行、广播回调（含结束回调）
- [ ] EventBridge：展示增量改由已提交日志派生
- [ ] 收尾：任务记录与最终检查

## 分支准备

- `git checkout -b wip/lean`（基于原 main c5574634）；`git branch -f main origin/main`，
  main 现为 41290df2。
- 工作区原有脏文件（`TODOS.md`、`agent/third_party/{fmt,libiconv-native,liburing}`）不提交。

## M4：事件结束后再发布改为重新打开

- 提交：`5c8b1004`（验证：M4 模型与证明）、`3228644b`（文档）。
- `M4Event.lean`：`publish` 在 `ended` 状态下重新打开事件（`ev := .open`）；`removed`
  仍返回 `wrongPhase`，无发布权仍返回 `notAllowed`；删除 `publish_refused_after_end`，
  新增 `publish_reopens_ended`、`publish_refused_after_remove`、`end_after_reopen`。
- `verify/event_module.cpp` 与 `event_module.h` 同步；`test_state_machine.cpp` 的
  `testEventModule` 补用例（结束后再发布、无权限仍被拒、掩码订阅者可重开、移除后被拒）。
- 验证：`agent/script/lean_check.ps1 -Check` 通过；`state_machine event_hub event_hub_tools
  event_subagent event_delivery event_stream event_tools` 通过（passed=1876）。

## M1 小口：`drop_claim` 与中断回显说明

- 提交：`ecdcd69e`（代码）、`ad0ee3c0`（文档）。
- `session_endpoint.cpp` 的 `persistInputDropped`：写 Dropped 后，队列里正好只剩这一条时
  `claim_input()` + `drop_claim()`（模型一次认领整个队列）。
- 中断回显：runner 用请求自己的 `reqId` / `epoch` 调 `resolve_interrupt`，不检查
  `resp->reqId`，不回显（0）的应答者照常受理 → 只改文档（zh/en §2.2.3）。
- 验证：`interrupt_bus input_delivery session_admin session_sync` 通过（passed=485）。

## M1 日志提交对齐与 `writerEpoch`

- 提交：`45903def`（代码）、`a6856522`（文档）。
- `session_store_hooks`：`writeSessionJournalEvent` 外移导出（原匿名命名空间
  `writeJournalEvent`），新增 `syncSessionWriterEpoch`（调 `SessionStore::noteWriterEpoch`）。
- `SessionStore::loadSession` 读库 meta 的 `writer_epoch`（`LoadedSession::writerEpoch`），
  `SessionsManager::restoreSessionFrom` 用 `std::max` 对齐模块的代次；新增
  `SessionStore::noteWriterEpoch`（只增不减写 meta，不写日志事件）。
- 写入方改成带 `Session` 的调用：`input_ledger` 三处、`modelcall` 的 `addUsage`、
  `session_context` 的 `markSessionInputPromoted`、`host_endpoint` 的 `renameSession`、
  `plugin_manager_runtime` 的 `setSessionTitle`。
- 模块作废代次（`cancel()`）后把新代次写回库：`SessionTurnScope` 改为持有 `Session*` 与
  `SessionStore`，析构与 `finish` 调 `cancelAndSync`；`AgentRunner::run` 中断路径与
  `BaseAgent` 的 `turnResult.hasError` 处补 `syncSessionWriterEpoch`。
- 验证：`state_machine session_schema persist_semantics storage_consistency writer_lease
  view_replica usage_ledger session_persistence` 通过（passed=2671）；
  `session_sync input_delivery session_admin toolcall_parallel agent_host summarization`
  通过（passed=1040）；`boundaries` 26/26。

## M5 租约覆盖：图节点回调、命令、广播回调

- 新增 `agent/lib/include/agentxx/plugin/extension_lease.h`：`ExtensionLease` 守卫（构造取
  租约，析构归还；租约记不上保持空闲）。
- `PluginTool::execute_async` 改用同一个守卫（替换原来的局部结构体）。
- 图节点：`GraphTypeSlot::Snapshot` / `activate` / `invalidate` 带 `recordId`
  （`PluginMount::registerGraphNodeType` 传 `entryOf(inst).mount.extensionRecordId`）；
  `PluginGraphNode::run` 用快照里的编号取租约，覆盖 `run_start` 到完成（含取消、异常）。
- 命令：`buildPluginCommandSpec` 加 `extensionRecordId` 参数（`registerCommand` 从挂载条目
  取），命令处理协程开头持租约，返回 / 超时 / 取消时归还。
- 广播：`PluginManager::subscribeBroadcast` 在作用域落在挂载上时包装回调（handler 与
  onEnd），trampoline 每次调用取还租约；上下文 `BroadcastLeaseContext` 存进
  `PluginInstance::broadcastLeaseContexts`，与订阅句柄一样保活到实例销毁。
- 线程：广播回调在插件执行线程上运行，`PluginManager` 的六个扩展模块入口加
  `extensionMutex_` 串行访问；命令处理协程、图节点、工具调用都在 io 线程。
- 文档：zh/en `verification.md` §2.3.2 更新租约覆盖范围与已知差异。
- 验证：`windows_debug_build.bat --quick test` 通过；插件相关测试（在
  `agent/build/windows-debug/exec` 下运行）通过：`state_machine plugin_runtime plugin_sdk
  plugin_bridge plugins plugin_cleanup plugin_feature plugin_point plugin_net
  plugin_broadcast plugin_dispatch plugin_executor plugin_resources plugin_host_mount
  plugin_agent_runtime plugin_multi_mount plugin_multi_instance event_bridge`；
  `boundaries` 见收尾记录。
- 注意：测试里的插件目录按当前工作目录找（`plugins/<名字>`），在仓库根目录运行会找不到
  插件而整组失败，要在 `agent/build/windows-debug/exec` 下运行。

## 遗留事项

- EventBridge 展示增量尚未改成由已提交日志派生。
- 广播订阅包装上下文在实例存活期间不随退订释放（与订阅句柄同寿）。
- 功能埋点（能力实现行）与中间件链的插件代码路径没有记租约。
