# 客户端消息队列改由服务端推送

## 基准
- 日期：2027-01-02
- 提交：`a81c55873`
- 难度：B
- 分类：bug 修复

## 目标
- 待发送消息队列的展示数据只来自服务端推送 (`queue_update` / `sync`)，客户端不再直接改本地队列
- 发送用户消息时不向本地队列插入内容，多客户端看到同一份服务端队列
- 排查其他客户端本地改写服务端状态的入口，能由服务端推送同步的一并修正

## 状态
- 已完成

## 范围
- `agent/client` TUI：队列镜像与展示列表、队列弹窗的删除/清空操作、增量同步应用队列、授权策略切换、会话标题改名
- 测试：`test_tui_model` / `test_tui_input` / `test_tui_settings`
- 文档：`docs/zh-cn/design/index.md` 与 `docs/en/design/index.md` 的 TUI 队列与连接状态说明

## 关键决策
- 队列只保留服务端推送的快照：`MessageQueueMirror` 存条目与状态，`pendingInputs` 展示列表由 `TUIRenderState::applyQueueSnapshot` 从镜像重建（保留界面展开态），`queue_update` / 完整同步 / 增量补拉都走这一个入口
- 队列弹窗删除/清空只发请求，等服务端推送后更新；删除本地乐观接口 `removeEntry`
- 授权策略切换与会话标题改名不再本地先写，统一等服务端广播（`permission_state` / `session_title`）
- 模型选择（`pendingModel`）与取消请求的本地界面反馈保持原样：前者是随下一条输入携带的本地选择，后者服务端会推送轮次终态

## 结论
- 客户端队列数据由服务端推送，发送消息不往本地队列插入内容，多客户端看到同一份队列
- 验证：Linux debug 构建通过；`agentxx_test --log-level warn` 全部 client 模块 26207 条断言通过，`boundaries` 26 条通过
- 遗留：授权策略点击的 toast 仍在点击时提示，服务端失败时不会撤回提示
