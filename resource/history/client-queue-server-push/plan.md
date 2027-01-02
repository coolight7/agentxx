# 计划：客户端消息队列改由服务端推送

## 1. 背景

待发送消息队列由服务端按会话维护，多个客户端关注同一会话时应看到同一份队列。
客户端不能自己往队列里插入或在本地删掉条目，否则别的客户端看不到这些改动，
本端也会和服务端不一致。

服务端侧已经具备：`user_input` 进队列后经 `WireMessageQueueUpdate` 推给所有关注该会话的连接
(`SessionInbox::pushMessageQueueItem` / `removeItem` / `clearAll` 调用
`SessionRuntime::notifyQueueChanged` → `sendMessageQueueUpdate` → `publishToConnections`)，
`sync` 快照 (`sync_builder.cpp` 的 `fillCommon`) 也带 `messageQueue` / `queueState`。

## 2. 现状调查

### 2.1 队列展示数据

- `tui_state.h` 的 `TUIRenderState` 同时保存两份队列数据：
  - `pendingInputs` (`std::deque<TUIPendingInput>`)：界面渲染与弹窗读这一份
  - `queue` (`MessageQueueMirror`)：服务端快照镜像（条目 + 队列状态），目前只有写入没有读取
- `agent_tui_endpoint.cpp`：
  - `onMessageQueueUpdate()` 先更新 `st.queue`，再从 `st.queue.entries()` 重建 `st.pendingInputs`。
    开头的 `if (st.pendingInputs.empty() && update.items.empty()) return;` 在只有队列状态变化时
    直接返回，`st.queue.state()` 不更新。
  - `onSync()` 完整同步分别构造 `st->pendingInputs` 与 `st->queue` 两份数据（重复代码）。
  - `onIncrementalSync()` 只追加展示消息，未应用 `payload.messageQueue` / `payload.queueState`。
    TUI 声明了 `kCapQueueSnapshot`，服务端在 `session_focus` 后还会补一条 `queue_update`，
    但增量同步里的队列快照应当照样应用。
- `overlays_panels.cpp` 的 `PendingInputsOverlay::handleClick()`：
  - 点"清空"后调用 `onClear_()` 发送 `WireClearMessageQueue`，同时本地 `st.pendingInputs.clear()`；
  - 点删除后调用 `onDeleteItem_()` 发送 `WireRemoveQueueItem`，同时本地 `st.pendingInputs.erase(it)`。
  本地改动没有同步到 `st.queue`，也没有等 `queue_update`；多客户端下本端显示与服务端可能不一致。
- `queue_mirror.h/.cpp` 的 `MessageQueueMirror::removeEntry()` 是本地乐观删除接口，当前没有生产调用。
- 发送消息路径 `TUIClientAgentIO::sendUserInputLocked()` 只发 `WireUserInput`，不改本地队列；
  `sendPluginUserInput()` 同样走这里。相关注释仍写着"流式中: 进待发送队列 / 进 pendingInputs"，
  与实现（队列由服务端维护、客户端只收 `queue_update`）不一致。

### 2.2 其他客户端本地改写服务端状态的地方

- `agent_tui_ui_actions.cpp::toggleAccessPolicy()`：先乐观改 `st.accessPolicy`，再发
  `WireSetAccessPolicy`。服务端 `AgentModelPermissions::setAccessPolicy` 触发权限事件，由
  `AgentEndpoint` 订阅后 `publishPermissionState` 广播 `WirePermissionState` 给全部连接。
- `agent_tui_endpoint.cpp::onSessionRenameResult()`：改名应答回来时本地写
  `st.sessionTitle = title` 与列表项标题。服务端 `AgentEndpoint::renameSession` 已经经
  `publishTitle` 推送 `WireSessionTitle` 给关注该会话的连接（会话运行时不存在时也走
  `publishAgent` 广播）。
- `agent_tui_endpoint.cpp::setPendingModel()` / `overlays_model.cpp::confirmItem()`：
  本地写 `cachedModelName` 与 `pendingModel` 属于"模型选择待应用"设计（随下一条输入携带），
  同时 `WireSelectModel` 请求会让服务端广播 `WireModelInfo`；不改。
- `agent_tui_endpoint.cpp::cancelCurrentRunLocked()` 本地置 `isStreaming = false`：只是取消请求
  发出去后的界面反馈，轮次终态仍由服务端 `TurnEnd` 推送；不改。

## 3. 方案

1. **队列快照统一入口**
   - `tui_state.h` 给 `TUIRenderState` 增加 `applyQueueSnapshot(items, queueState)`：
     整份替换 `queue` 镜像，再由镜像重建 `pendingInputs`，按条目 id（空则按正文）保留界面展开态。
     方法内写清"服务端是唯一权威，客户端本地不改队列数据"。
   - `agent_tui_endpoint.cpp`：
     - `onMessageQueueUpdate()` 改为只调 `applyQueueSnapshot`，去掉提前返回。
     - `onSync()` 的完整同步用 `applyQueueSnapshot(payload.messageQueue, payload.queueState)` 替换两段
       重复构造。
     - `onIncrementalSync()` 同样应用 `payload.messageQueue` / `payload.queueState`。
     - 顺手修正发送/队列相关过时注释（`sendPluginUserInput`、`sendUserInputLocked`、
       `agent_tui.h` 的声明注释、`mode_runners.cpp` 与 `index.md` 里"启动中输入进待发送队列"的说法）。
2. **队列弹窗不再本地改队列**
   - `overlays_panels.cpp` 的 `PendingInputsOverlay::handleClick()`：
     - 清空：只调 `onClear_()` 并关闭弹窗；
     - 删除：只调 `onDeleteItem_()`；
     - 展开/折叠仍是本地界面状态。
3. **去掉本地乐观删除接口**
   - 删除 `MessageQueueMirror::removeEntry()` 与对应测试断言；更新 `queue_mirror.h` 注释。
4. **授权策略切换**
   - `toggleAccessPolicy()` 不再写 `st.accessPolicy`，只发 `WireSetAccessPolicy` 与提示；
     状态由服务端广播的 `WirePermissionState` 更新。
5. **会话标题改名**
   - `onSessionRenameResult()` 不再本地写当前会话的 `sessionTitle`，由服务端 `WireSessionTitle`
     推送更新；会话列表项（`list_sessions` 的请求数据）仍按应答就地更新。
6. **测试**
   - `test_tui_model`：去掉 `removeEntry` 断言。
   - `test_tui_input`：`test_tui_state_message_queue_sync` 改为走 `applyQueueSnapshot`，并补展开态保留。
   - `test_tui_settings`：
     - 授权策略用例改为"点击后本地状态不变，收到 `permission_state` 推送后更新"；
     - 补增量同步带队列快照的用例；
     - 补 `queue_update` 只改状态（空条目）时镜像状态更新的用例；
     - 补队列弹窗删除/清空只发请求、本地列表等推送更新（可放 `test_tui_input` 或同文件）。
7. **文档**
   - `docs/zh-cn/design/index.md` 相关句子与英文对应章节同步说明队列只由服务端推送。

## 4. 边界与兼容

- 协议字段与消息类型不变，只改客户端内部状态更新路径。
- 队列快照仍按 `WireMessageQueueUpdate.items` 的完整内容替换；附件元数据随条目带到客户端。
- 删除/清空点击后界面要等服务端广播到达才变化（通常一个来回），与多客户端一致。

## 5. 验证

- `agent/script/linux_debug_build.sh` 增量构建
- `agent/build/linux-debug/exec/agentxx_test --log-level warn tui_input tui_model tui_settings tui_surface boundaries`
- 检查 `git ls-files --eol` 改过的文件为 LF

## 6. 风险

- 队列弹窗删除/清空的交互从"立即消失"变为"推送到达后消失"；服务端失败时条目保留，
  符合服务端队列状态。
- `onIncrementalSync` 应用队列快照后，重连时若服务端快照与本地一致无可见变化；若不一致
  以服务端为准。
- 授权策略点击后按钮要等广播刷新，测试与交互等待时间仍在毫秒级。
