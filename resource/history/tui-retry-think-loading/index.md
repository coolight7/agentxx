# 重试后思考行失去加载状态

## 基准

- 日期：2027-01-01
- 提交：`9e409727`
- 难度：C
- 分类：bug 修复

## 目标

- LLM API 请求中途网络失败、自动重试后, TUI 里继续接收文本的思考行仍显示加载状态
  (头部加载动画), 不再因为流式段被定稿而变成静止的已定稿行。
- 回退消息里自动加上的异常提示 (`[Exception aborted]` / `[Canceled]`) 在 markdown
  渲染后单独成行; 正文为空时不多出换行; 提示之后再追加的内容也不与提示同行。
- 这类行的正文复用流式区的增量 markdown 渲染器, 不再每条 token 对整行重解析。

## 状态

- 已完成 (2027-01-01)

## 范围

- `agent/lib/src/nodes/modelcall.cpp`: 正文与提示之间用空行分隔, 正文为空时不加换行。
- `agent/lib/include/agentxx/agent/stream/event_bridge_rows.h` /
  `agent/lib/src/agent/stream/event_bridge.cpp`: 定稿消息落到行上后再追加的文本另起一段
  (`StepRow::messageBoundary`)。
- `agent/client/include/agentxx-client/io/tui/framework/tui_state.h`:
  `TUIRenderState::liveRowId`。
- `agent/client/src/io/tui/agent_tui_endpoint.cpp`: `onDelta` / `onTurnResult` 维护
  `liveRowId`。
- `agent/client/src/io/tui/components/message_list.{h,cpp}`: live 行的头部加载动画、
  耗时隐藏、动画帧循环判定、渲染缓存键、折叠预览; 正文的增量 markdown 渲染
  (`liveRowStream` / `renderRowMarkdown`)。
- 测试与文档: `tui_stream` 场景 21、`tui_scroll` 场景 19e/19f、`markdown_block`、
  `event_bridge` 流程 5、`agent` 的重试耗尽断言; `docs/zh-cn/design/{tui,index}.md`
  与 `docs/en/design/index.md`。
- 不做: 不改 wire 协议与写入磁盘的结构; 不改 `handleChannelWrite` 的定稿时机
  (提示行仍在思考行之后); 不把 live 行拆成多个列表项 (它仍是一条消息)。

## 关键决策

- 根因在 `handleChannelWrite` 开头无条件 `flushOpenStream()`: 重试提示行也会把正在
  输出的思考段定稿成行, 之后的 token 按 id 追加到这条已定稿行, 而 TUI 的加载状态只
  绑在直播槽上。失败发生在首个 token 之前时本步骤还没有行, 重试输出会开新直播槽,
  所以"大部分时候"看起来正常, 只有已产出内容后中断的那部分错误能看到。
- 修复放在 TUI 侧 (记录"正在接收文本的已定稿行"), 而不是改流式段的定稿时机或让别人
  不写提示行: 定稿时机与行顺序都已有测试保护, 追加到已定稿行是既定语义
  (`ViewReplica::appendToken`)。
- 提示行前用空行 (`\n\n`) 而不是行尾两个空格的硬换行: 与 `summarization.cpp` 里
  "空行分隔 `[Result]`" 的写法一致, 渲染层块间本来就留一行空白; 正文为空时直接不加。

## 结论

- 已验证: 见 [work.md](work.md) 的验证一节 (tui_stream / tui_scroll / markdown_block /
  agent / event_bridge / view_replica / tui_tool_header / tui_lazy_view 全部通过)。
- 第二轮 (2027-01-01): live 行正文走增量 markdown 渲染器; 定稿消息之后再追加的文本
  另起一段, `[Exception aborted]` 不会与前后内容同行。
- `boundaries` 只剩 `agent/plugins/agentxx_ggml/engines/paddle_ocr/` 的用词问题
  (工作区里另一个未提交任务带来的), 本次改动没有命中。
- 遗留: live 行仍是一个列表项, 展开时每帧要布整条内容 (流式区是拆成多个子项的)。
