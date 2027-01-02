# 实施记录

## 进度
- [x] 队列快照统一入口 (`applyQueueSnapshot`) 与增量同步应用队列，2027-01-02
- [x] 队列弹窗去掉本地删除/清空改写，2027-01-02
- [x] 去掉 `MessageQueueMirror::removeEntry`，2027-01-02
- [x] 授权策略切换改为等服务端推送，2027-01-02
- [x] 会话标题改名改为等服务端推送，2027-01-02
- [x] 测试与文档更新，构建与测试验证，2027-01-02

## 第一步：队列快照统一入口
- `tui_state.h`：`TUIRenderState` 新增 `applyQueueSnapshot(items, queueState)`，整份替换
  `MessageQueueMirror`，再由镜像重建 `pendingInputs` 并按条目 id/正文保留展开态。
- `agent_tui_endpoint.cpp`：
  - `onMessageQueueUpdate` 改为调用 `applyQueueSnapshot`，去掉"两边都空就提前返回"；
  - `onSync` 完整同步的两段重复构造改为 `applyQueueSnapshot`；
  - `onIncrementalSync` 同样应用 `payload.messageQueue` / `payload.queueState`；
  - 修正发送与连接状态相关注释（`sendPluginUserInput`、`sendUserInputLocked`、
    连接状态说明），发送消息不往本地队列插入内容。
- 验证：`agentxx_test tui_settings tui_input tui_model tui_surface` 全部通过。

## 第二步：队列弹窗与镜像接口
- `overlays_panels.cpp`：`PendingInputsOverlay::handleClick` 的删除/清空只调用回调发请求，
  不再本地 erase/clear；展开/折叠仍是本地界面状态。
- `queue_mirror.h/.cpp`：删除 `removeEntry`，注释改为只保存服务端快照。
- 测试：`test_tui_model` 去掉 `removeEntry` 断言；`test_tui_surface` 补弹窗删除/清空点击
  只回调、本地列表不变的用例；`test_tui_input` 改用 `applyQueueSnapshot` 并断言展开态保留。

## 第三步：其他客户端本地改写服务端状态
- `agent_tui_ui_actions.cpp::toggleAccessPolicy` 不再本地写 `st.accessPolicy`，只发
  `WireSetAccessPolicy`，状态等服务端 `permission_state` 广播。
- `agent_tui_endpoint.cpp::onSessionRenameResult` 不再本地写当前会话 `sessionTitle`；
  服务端已经推送 `WireSessionTitle`，列表项仍按应答就地更新。
- 核查过不需要改的：模型选择（待应用选择随下一条输入携带，服务端 `model_info` 广播同步）、
  取消（服务端 `TurnEnd` 推送）、会话列表分页（请求应答数据）。

## 第四步：文档与测试总计
- 文档：`docs/zh-cn/design/index.md`、`docs/en/design/index.md`、
  `docs/zh-cn/design/tui.md` 同步队列只由服务端推送、连接状态输入说明；
  `TODOS.md` 去掉已完成的条目。
- 测试：
  - `test_tui_settings` 授权策略用例改为等服务端推送；新增
    `test_tui_queue_pushed_by_server`（`queue_update` 快照、状态单独变化、增量同步带队列、
    发送消息不改本地队列）。
  - 构建：`AGENTXX_BUILD_PARALLEL=8 agent/script/linux_debug_build.sh` 通过。
  - 测试：`agentxx_test --log-level warn` 跑全部 client 模块 26207 条断言通过，
    `boundaries` 26 条通过。

## 遗留事项
- 授权策略点击的 toast 仍在点击时提示，服务端失败时不会撤回提示（原行为保持一致）。
