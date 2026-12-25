# 计划：TUI 会话标题在首轮结束前显示

## 1. 背景
- 在 TUI 里新建会话后发出第一条消息，信息侧边栏的会话标题仍显示"未命名"，
  要等第一轮 turn 结束才变成首条消息的预览标题
- 标题本来在首条用户消息写入时就已经生成，只是推送时机被拖到了轮次结束

## 2. 现状调查
- 显示：`tui_sidebar_content.cpp` 的 Info 侧边栏用 `TUIState.sessionTitle`，
  为空时显示 `info.sessionUntitled`（未命名）
- 客户端写入 `sessionTitle` 的三处：`TUIClientAgentIO::onSessionTitle`（`WireSessionTitle`
  推送）、`onReply` 的 `PendingReplyKind::Focus`（focus 应答的 `data.title`）、改名应答
- 标题生成：`session_store_hooks.cpp` 的 `onAppendViewMessage` 在追加首条 User / Event
  展示消息时用 `sessionTitlePreview` 生成自动标题，写入会话库 `meta.title`，同时写
  `session->contextStats->title`
- 触发时机：`BaseAgent::runTurnAsync` 先 `session->appendViewMessage(userViewMsg)`，接着
  `session->persistNow("user-input")`（刷出待写入操作，回调同步执行），随后
  `eventBridge->emitDelta(InsertMessage)`
- 服务端推送：`SessionRuntime::publishTitle` 推 `WireSessionTitle` 并更新
  `lastPublishedTitle_`；目前只有 `sendContextStats()` 检查
  `contextStats->title != lastPublishedTitle_` 后再推，而 `sendContextStats()` 只在
  turn 循环里 `runTurnAsync` 返回之后调用，所以自动标题要等整轮结束
- 关注应答：`HostEndpoint::handleSessionFocus` 先把 `runtime->currentTitle()` 放进
  `WireDataFocus.title` 回给发起连接，再调用 `sendFocusState`；此时没有同步
  `lastPublishedTitle_`
- `publishFromSession` 是会话产出（delta、轮次结果等）的统一发布出口：
  `EventBridge::emitDelta` → `SessionIOAdapter::sendToPeer` → `publishFromSession`

## 3. 方案
1. `SessionRuntime` 新增私有方法 `publishTitleIfChanged()`：`contextStats->title` 非空且
   与 `lastPublishedTitle_` 不同时调用 `publishTitle`
2. `publishFromSession` 开头调用 `publishTitleIfChanged()`：首条用户消息写入时生成的
   自动标题在这条插入消息增量之前推出，turn 尚未结束
3. `sendContextStats` 里内联的同一检查改用该 helper，保留轮末兜底
4. `sendFocusState` 用 `currentTitle()` 同步 `lastPublishedTitle_`：关注应答已把当前标题
   带给连接，后续增量不重复推同一标题
5. `test_session_sync` 新增用例：
   - 首轮对话中，收到轮次结果时标题已经到达（`Recorder` 记录首条轮次结果到达时是否已有标题）
   - 进程重启后从会话库恢复的标题，关注后的新一轮不再重复推 `session_title`
6. 文档：`docs/zh-cn/design/tui.md` §2.7 写明自动标题在首条消息写入时立即推；
   修正客户端注释里"标题随 WireContextStats 下发"的过期说法
7. 更新 `TODOS.md` 去掉这一条

## 4. 边界与兼容
- 线协议、消息结构不变，只是 `session_title` 提前到插入消息之前，同一标题仍只推一次
- 空标题不推；用户改名仍走 `publishTitle` 并更新 `lastPublishedTitle_`
- 关注应答已带标题，新增的同步只影响去重，不改变客户端拿到的内容

## 5. 验证
- 构建：`agent\script\windows_debug_build.bat --quick lib`、`--quick test`
- 测试：`agentxx_test --log-level warn session_sync session_admin wire_schema tui_widget tui_settings boundaries`

## 6. 风险
- `publishFromSession` 每次多一次会话查找与字符串比较，开销很小
- 若某条产出发生在 focus 应答之后、`sendFocusState` 之前（同一调用栈内不会发生），
  标题仍会被下一次检查推出
