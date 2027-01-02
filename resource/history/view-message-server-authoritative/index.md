# 展示消息统一由服务端构造与更新

## 基准
- 日期：2026-12-26
- 提交：`a1c901ed`
- 难度：A
- 分类：重构

## 目标
- 客户端不再自己构造或改写展示历史里的消息行 (ViewMessage), 展示历史完全来自服务端
- 瞬态提示 (message_tip / 持久化降级) 改由服务端追加 Role::Tip 行, 通过 insert_message 下发
- 中断表单 (Role::Interrupt) 由服务端创建并在结算时更新状态与结果文案, 通过 insert/update 下发
- 客户端需要新增信息时只把动作 (提交表单 / 取消) 发给服务端, 由服务端写入并通知

## 状态
- 已完成

## 范围
- 服务端: `event_bridge.cpp`、`session_store_hooks.cpp`、`view_history.{h,cpp}`、
  `interrupt_broker.{h,cpp}`、`session_endpoint.cpp`、`host_endpoint.h`、
  `wire_messages.h`、`wire_protocol.{h,cpp}`、`conversation_types.h`、`session_tables.cpp`、
  `plugin_channel_agent_io.cpp`、`ui_desc/interrupt_ui.{h,cpp}`、`ffi_ops.cpp`、`commands_session.cpp`
- 客户端: `view_replica.{h,cpp}`、`history_window.h`、`agent_tui{,_endpoint,}.cpp`、`agent_tui_internal.h`、
  `tui_state.h`、`interrupt_view{,_state,_layout}.h/cpp`、`agent_stdio.cpp`
- 测试与文档: 相关模块测试、`docs/zh-cn/design/{index,tui,wire-protocol-fields}.md` 及英文对应章节
- 不做: 不改变折叠/展开由客户端自行切换的现有规则; 不改中断表描述格式

## 关键决策
- 删除 `WireDelta::MessageUITip` / `TipType`: 提示统一是 Role::Tip 的展示行
- `WireInterruptResponse` 增加 `canceled` 标志, 区分"用户取消"和"无控件的确认提交"
- 中断行由 `InterruptBroker::Port` 的 `onAsked` / `onSettled` 回调交给 `SessionRuntime` 写入
- 加载历史时把仍为 Waiting 的中断行按 Expired 处理 (进程重启后没有对应的等待)
- 客户端表单提交后不改消息, 等 update_message 到达才变状态; 提交期间忽略重复提交

## 结论
- 客户端不再构造或改写展示消息：瞬态提示改成服务端 `Role::Tip` 行（`insert_message`），
  中断表单行由服务端在提问时写入、结算时用 `update_message` 改写状态与结果文案
- `WireInterruptResponse` 增加 `canceled`，`interrupt.respond` 同步支持；删除
  `WireDelta::MessageUITip` / `TipType`，`EVT_TIP` 改由 `Role::Tip` 行派生
- 客户端删除本地行机制（`local_` 前缀、`pushLocalRowLocked`、`countServerRowsInHead`），
  中断表单只回传动作、不改消息
- 验证：`windows_debug_build.bat --quick test` 通过；相关测试模块与 `boundaries` 全 0 失败；
  wire schema 生成物已重生成；详见 `work.md`
- 遗留：折叠点击与 `foldLongUserMessage` 仍是客户端本地改字段；旧客户端不认 `canceled`
