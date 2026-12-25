# 实施记录

## 进度
- [x] 第一步：服务端 Tip 行 + ViewHistory 重入安全
- [x] 第二步：服务端 Interrupt 行 + WireInterruptResponse.canceled
- [x] 第三步：客户端移除本地行与本地状态改写
- [x] 第四步：测试更新与新增
- [x] 第五步：编译、测试、生成物
- [x] 第六步：文档同步

## 第一步：服务端 Tip 行 + ViewHistory 重入安全
- `agent/lib/src/agent/stream/event_bridge.cpp`：`handleChannelWrite` 的 `message_tip` 改为追加
  `Role::Tip` 展示行（`tipType` → `TipLevel`，`collapsed = true`）并发 `InsertMessage` delta；
  headless（无 io）与 `isVisuallyBlank` 文本跳过。
- `agent/lib/src/agent/session_store_hooks.cpp`：`reportPersistFailure` 追加 Warning Tip 行并
  发 `InsertMessage` delta。
- `agent/lib/include/agentxx/agent/view_history.h`、`agent/lib/src/agent/view_history.cpp`：
  `flushPendingViewOps` 加 `flushing_` / `flushAgain_` 标志，回调里新入队的操作在本轮结束后再刷，
  最多 8 轮（持久化失败场景会重入）。
- `agent/lib/include/agentxx/agent/conversation_types.h`：删除 `WireDelta::MessageUITip`、
  `Type::MessageUITip`、`tipType` 字段。
- `agent/lib/src/agent/io/plugin_channel_agent_io.cpp`：删除 `MessageUITip` 分支；`EVT_TIP`
  改由 `Role::Tip` 行的 Insert/Update delta 派生。
- `agent/client/src/io/stdio/agent_stdio.cpp`：删除 `MessageUITip` 分支。

## 第二步：服务端 Interrupt 行 + WireInterruptResponse.canceled
- `agent/lib/include/agentxx/agent/io/wire_messages.h`、`agent/lib/src/agent/wire_protocol.cpp`、
  `agent/lib/include/agentxx/agent/io/wire_protocol.h`：`WireInterruptResponse` 增加
  `bool canceled = false`（序列化与解析）。
- `agent/lib/include/agentxx/ui_desc/interrupt_ui.h`、`agent/lib/src/ui_desc/interrupt_ui.cpp`：
  新增 `interruptResultText(const InterruptUi&, const Json&)` 生成 "标签: 值, ..." 结果文案。
- `agent/lib/include/agentxx/agent/io/interrupt_broker.h`、
  `agent/lib/src/agent/io/interrupt_broker.cpp`：`Port` 新增 `onAsked` / `onSettled`；
  新增 `Outcome{Confirmed, Canceled, Expired}`；`ask` / `resolve(canceled)` / `failAllPending`
  统一调 `settle()`。
- `agent/lib/include/agentxx/agent/io/host_endpoint.h`、
  `agent/lib/src/agent/io/session_endpoint.cpp`：`respondInterrupt(id, values, canceled)`；
  `SessionRuntime::onInterruptAsked` 写 Waiting 中断行并发 `InsertMessage`（记录
  `interruptRows_`）；`onInterruptSettled` 用 `UpdateMessage` 改写同一行（Confirmed 带结果文案、
  Canceled、Expired，`collapsed = true`）。`onAsked` 在发布 `WireInterruptRequest` 之前调用，
  客户端先收到行再收到请求。
- `agent/lib/src/agent/session_tables.cpp`：`normalizeLoadedViewMessage` 清 `tip.running`，
  加载历史时仍为 Waiting 的中断行改写为 Expired + `collapsed`。
- `agent/lib/src/control/commands_session.cpp`、`agent/lib/src/ffi/ffi_ops.cpp`：中断应答支持
  `canceled`。
- `agent/lib/src/nodes/modelcall.cpp`：注释更新（不再提 `MessageUITip`）。

## 第三步：客户端移除本地行与本地状态改写
- `agent/lib/include/agentxx/agent/io/view_replica.h`、`agent/lib/src/agent/io/view_replica.cpp`：
  删除本地行机制（`kLocalRowIdPrefix` / `isLocalRowId` / `upsertLocalRow` /
  `countServerRowsInHead`）；`reset` 整体替换副本。
- `agent/client/include/agentxx-client/io/tui/model/history_window.h`、
  `agent/client/src/io/tui/model/history_window.cpp`：新增 `noteTrimmedHead(trimmedCount)`，
  窗口起点右移量等于被删条数。
- `agent/client/include/agentxx-client/io/tui/framework/tui_state.h`：删除 `localRowSeq`。
- `agent/client/src/io/tui/agent_tui_internal.h`：删除 `nextLocalRowId`；`foldLongUserMessage`
  不再跳过本地行。
- `agent/client/include/agentxx-client/io/tui/agent_tui.h`：删除 `pushLocalRowLocked`；新增
  `struct InterruptFormOutcome{answered, canceled, values}` 与 `awaitInterruptForm(int64_t)`。
- `agent/client/src/io/tui/agent_tui.cpp`：`onSend` 删除中断等待时的本地回显行分支。
- `agent/client/src/io/tui/agent_tui_endpoint.cpp`：删除 `MessageUITip` 分支与中断本地行；
  `onPeerMessage(WireInterruptRequest)` 协程 `co_await awaitInterruptForm(id)` 后回
  `WireInterruptResponse`（带 `canceled`）；`WireInterruptExpired` 只关通道；`onDelta` 去掉
  `MessageUITip`；`applyLocalTrimCheck` 直接按 `trimHead` 记账。
- `agent/client/src/io/tui/components/interrupt_view.h`、
  `agent/client/src/io/tui/components/interrupt_view_state.cpp`、
  `agent/client/src/io/tui/components/interrupt_view.cpp`、
  `agent/client/src/io/tui/components/interrupt_view_internal.h`：`confirm` / `cancel` 只校验并
  回传，不再改消息；`submitted_` 防重复提交（失败回滚）；`releaseChannel` 在行仍 Waiting 时
  保留表单状态；`build()` 对已处理行回收 `states_` / `submitted_`；删除 `valueText`。

## 第四步：测试更新与新增
- `agent/test/core/test_event_bridge.cpp`：`message_tip` 断言改为 `InsertMessage` +
  `Role::Tip` + `TipLevel` + `collapsed` + viewWindow 增长；中断流程按新增 Tip 行调整行号。
- `agent/test/core/test_persist_semantics.cpp`：tip 统计改为统计 `Role::Tip` 的 `InsertMessage`。
- `agent/test/core/test_remote_agent.cpp`：新增
  `test_session_controller_interrupt_row_lifecycle`（InsertMessage Waiting → 确认/取消 →
  UpdateMessage 同行改写）；超时用例断言 Expired 行。
- `agent/test/core/test_view_replica.cpp`：删本地行用例，新增"服务端 Tip/Interrupt 行照常进副本
  且可被 `update_message` 改写"；`reset` 整体替换断言。
- `agent/test/client/test_tui_interrupt.cpp`：夹具加 `serverSettle` / `serverConfirm`（服务端
  用 `UpdateMessage` 改写状态），各用例改为"提交后仍 Waiting，收到 update_message 才变状态"；
  新增重复提交不回传、`releaseChannel` 保留输入等断言。
- `agent/test/client/test_tui_stream.cpp`：提示/中断行由服务端 insert/update 下发的场景。
- `agent/test/client/test_tui_scroll.cpp`、`agent/test/client/test_tui_model.cpp`：删除本地行
  记账用例与说明。
- `agent/test/core/test_wire_roundtrip.cpp`、`agent/test/core/test_wire_schema.cpp`：
  `interrupt_response.canceled` 往返与样例、说明文字更新。

## 第五步：编译、测试、生成物
- 编译：`cmd /c agent\script\windows_debug_build.bat --quick test` 成功。
- 生成物：`AGENTXX_UPDATE_WIRE_SCHEMA=1 agentxx_test --log-level warn wire_schema` 重新生成
  `agent/schema/wire-schema.json` 与 `docs/zh-cn/design/wire-protocol-fields.md`。
- 测试（`agentxx_test --log-level warn <模块>`，全部 0 失败）：
  - `view_replica tui_model tui_scroll tui_interrupt tui_stream tui_lazy_view tui_widget event_bridge persist_semantics remote_agent wire_roundtrip wire_schema session_persistence`
  - `boundaries wire_schema tui_interrupt tui_model view_replica tui_stream event_bridge persist_semantics`
  - `control_commands interrupt_bus interrupt_ui session_sync session_schema jsonl_mode jsonl_runner summarization tui_form tui_widget`
- 换行与编码：`git ls-files --eol` 检查所有改动文件为 `i/lf w/lf`；新增的 `resource/history`
  文件也是 UTF-8 无 BOM + LF。

## 第六步：文档同步
- `docs/zh-cn/design/index.md`、`docs/en/design/index.md`：流式 ops 去掉 `message_tip`，
  中断行/提示行由服务端写入的说明，`handleInterrupt` 说明，附录 Delta 类型与字段。
- `docs/zh-cn/design/tui.md`：§2.6 中断表单行由服务端写入，§2.18 / §2.19 / §3.5 去掉本地行
  与瞬态提示。
- `docs/zh-cn/design/plugins.md`：`respond_interrupt` 与 `TIP` 事件说明。
- `docs/zh-cn/design/ffi.md`、`docs/en/design/ffi.md`：`interrupt.respond` 增加 `canceled?`。
- `docs/zh-cn/design/wire-protocol-fields.md`：生成物（见第五步）。

## 遗留事项
- 折叠点击（`message_list.cpp`、`interrupt_view.cpp` 的 `mutableMessage` 切 `collapsed`）与
  `foldLongUserMessage`（新行初始折叠）仍是客户端本地修改展示行字段，属既有约定，本轮未改。
- 旧客户端不认 `canceled` 字段，取消会被服务端当作无值确认；协议未加版本协商。
- 旧客户端收不到 `MessageUITip` 瞬态提示，提示行改为进入历史后可见。
