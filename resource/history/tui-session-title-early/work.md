# 实施记录

## 进度
- [x] 定位问题（标题在首条用户消息写入时生成，只在轮次结束后的统计推送里检查）（2026-12-25）
- [x] 修改服务端标题推送时机与去重（2026-12-25）
- [x] 补充测试（2026-12-25）
- [x] 构建与测试验证（2026-12-25）
- [x] 更新文档与 TODOS.md（2026-12-25）

## 定位
- 自动标题：`session_store_hooks.cpp` 的 `onAppendViewMessage` 写
  `contextStats->title` 与会话库 `meta.title`
- 推送：`session_endpoint.cpp` 的 `sendContextStats()` 在 `runTurnAsync` 返回后调用，
  自动标题因此要等整轮结束

## 服务端标题推送时机与去重
- `agent/lib/include/agentxx/agent/io/host_endpoint.h`：`SessionRuntime` 增加私有
  `publishTitleIfChanged()`；`lastPublishedTitle_` 注释补充关注应答也会更新
- `agent/lib/src/agent/io/session_endpoint.cpp`：
  - `publishFromSession` 开头调用 `publishTitleIfChanged()`：首条用户消息写入后的
    插入消息增量之前把自动标题推出，不等轮次结束
  - 新增 `publishTitleIfChanged()`：`contextStats->title` 非空且与
    `lastPublishedTitle_` 不同时调用 `publishTitle`
  - `sendContextStats` 里内联的同样检查改用该 helper（轮末兜底）
  - `sendFocusState` 把 `currentTitle()` 记入 `lastPublishedTitle_`：关注应答已把当前
    标题带给连接，后续增量不再重复推同一标题

## 补充测试
- `agent/test/core/test_session_sync.cpp`：
  - `Recorder` 记录首条轮次结果到达时是否已收到标题
  - 新增 `test_auto_title_before_turn_end`：首轮收到轮次结果前标题已到，且只推一次
  - 新增 `test_restored_title_not_repushed`：重启后从会话库恢复的标题，关注后再跑一轮
    不再重复推 `session_title`

## 更新文档与 TODOS.md
- `docs/zh-cn/design/tui.md` §2.7：写明自动标题在首条用户消息写入时立即推、先于该消息的
  插入增量，关注应答已带的标题不会重复推
- 修正过期注释：`tui_state.h`、`tui_sidebar_content.cpp`、`test_tui_widget.cpp` 里
  "标题随 WireContextStats 下发" 的说法
- `TODOS.md`：去掉"tui 的会话名称要等第一轮turn完成才显示"

## 验证
- `agent\script\windows_debug_build.bat --quick`：成功（lib + client + test）
- `agentxx_test --log-level warn session_sync session_admin wire_schema tui_widget tui_settings boundaries`：
  3441 passed / 0 failed
- `agentxx_test --log-level warn input_delivery event_bridge session_persistence control_commands jsonl_mode`：
  1673 passed / 0 failed
- `git ls-files --eol` 检查改过的文件均为 `w/lf`

## 遗留事项
- 未在真实 TUI 界面里手工验证首条消息后标题立即显示（服务端顺序由 `session_sync` 用例覆盖）
