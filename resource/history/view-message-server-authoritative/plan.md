# 计划：展示消息统一由服务端构造与更新

## 1. 背景
客户端 (TUI) 过去自己构造两行展示消息: 瞬态提示 (MessageUITip → `local_tip_<n>`) 与中断表单
(`local_interrupt_<wireId>`), 并在确认/取消/过期时本地改写中断行状态。这些本地行不在服务端
展示历史里, 会让本地副本与服务端历史对不上 (长会话清理后历史分页窗口起点算错, 触发
"drop non-contiguous history page"), 也违反"服务端是展示历史唯一写者"的约定。

## 2. 现状调查
- `event_bridge.cpp` `handleChannelWrite`: `message_tip` 分支只发 `WireDelta::MessageUITip`
- `session_store_hooks.cpp` `reportPersistFailure`: 直接发 `MessageUITip` (避免与持久化回调递归)
- `interrupt_broker.cpp` `ask/resolve/failAllPending`: 只发 `WireInterruptRequest` / `WireInterruptExpired`
- `session_endpoint.cpp` `SessionRuntime::handleInterrupt` 转给 broker; `respondInterrupt` 调 resolve
- TUI `agent_tui_endpoint.cpp`: `onDelta` 的 `MessageUITip` 分支造本地行; `handleInterrupt` 造
  `local_interrupt_<id>` 行并挂结果通道; `onPeerMessage(WireInterruptExpired)` 改本地行状态
- `agent_tui.cpp` `onSend` 与 `agent_tui_endpoint.cpp` `sendPluginUserInput` 在中断等待时造
  `local_input_<n>` 行并把文本写进本地 inputChannel (服务端没人读)
- `interrupt_view_state.cpp` `confirm`/`cancel` 本地改 interruptStatus / interruptResult / collapsed
- `view_replica.{h,cpp}` 支持 `local_` 前缀行 (upsertLocalRow / reset 保留本地行 /
  countServerRowsInHead), 本轮不再需要
- `session_tables.cpp` 读库时只清 tip.running; 中断行状态没有归一化

## 3. 方案
1. 服务端 Tip 行
   - `EventBridge::handleChannelWrite` 的 `message_tip`: 追加 `Role::Tip` 行 (tipLevel/collapsed),
     `emitDelta(InsertMessage)`, flush; headless (无 io) 跳过
   - `reportPersistFailure`: 追加 Tip 行并通过 `session->io` 发 `InsertMessage` (seq 由
     `nextDeltaSeq` 分配)
   - `ViewHistory::flushPendingViewOps`: 先把待写队列移到局部再遍历, 加 `flushing_` 标志,
     回调期间新入队的操作在本轮结束后再刷 (报告失败时追加 Tip 行会重入)
2. 服务端 Interrupt 行
   - `InterruptBroker::Port` 增加 `onAsked(id, argJson)` 与
     `onSettled(id, Outcome{Confirmed,Canceled,Expired}, result)`
   - `SessionRuntime` 记录 `interruptId → {msgId, ui}`, onAsked 写入 Waiting 行并发 InsertMessage;
     onSettled 更新状态/结果文本/折叠并发 UpdateMessage; resolve 区分 canceled
   - `interrupt_ui.{h,cpp}` 增加 `interruptResultText(ui, result)` 生成 "标签: 值, ..." 文案
   - `WireInterruptResponse` 增加 `canceled` (wire_protocol 序列化, schema 重新生成)
   - FFI 应答与 CLI 控制面可选传 canceled
   - `session_tables.cpp` 读库归一化: Waiting 中断行 → Expired
   - 删除 `WireDelta::MessageUITip`/`TipType`; 插件通道 EVT_TIP 改由 Role::Tip 行派生
3. 客户端清理
   - ViewReplica 移除本地行支持; HistoryWindow 记账注释按全部为服务端行更新
   - TUI 移除本地行构造 (提示/中断表单/中断输入回显); 中断等待时输入走普通输入路径
   - `InterruptView`: confirm/cancel 只发通道提交并记录 submitted_; releaseChannel 在行仍等待时
     保留表单状态, 行离开 Waiting 后回收; 渲染/状态完全按服务端下发的字段
   - TUI onPeerMessage: 中断应答协程返回 {answered, canceled, values}; 未应答(过期/退出)不发
     WireInterruptResponse; 发送时带 canceled
4. 测试与文档
   - 更新受影响测试, 新增服务端中断行创建/结算用例; 文档同步, wire schema 重新生成

## 4. 边界与兼容
- 老客户端收到 Role::Tip 的 insert_message 也能显示 (tip 行早就在协议里)
- 老客户端仍发不带 canceled 的应答: 服务端按 confirmed 处理 (与旧行为一致)
- 删掉 MessageUITip 后旧客户端收不到瞬态提示, 但提示行现在进历史, 重启可见

## 5. 验证
- `cmd /c agent\script\windows_debug_build.bat --quick all`
- `agentxx_test --log-level warn view_replica tui_model tui_scroll tui_interrupt tui_stream tui_lazy_view tui_widget event_bridge persist_semantics remote_agent wire_roundtrip wire_schema session_persistence boundaries`
- `AGENTXX_UPDATE_WIRE_SCHEMA=1 agentxx_test wire_schema` 重生成生成物后复查 diff

## 6. 风险
- 持久化失败场景重入 ViewHistory 队列: 用 flushing_ 标志和局部队列避免迭代器失效
- 服务端时间线与客户端一致: 中断行 InsertMessage 必须在 WireInterruptRequest 之前发出
- 测试里模拟客户端中断应改用 UpdateMessage 驱动状态
- 若测试环境 (bare agent) 没有 Session 对象: onInterruptAsked/onSettled 空安全跳过
