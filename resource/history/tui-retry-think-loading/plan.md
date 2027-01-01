# 计划：LLM 网络错误重试后思考行失去加载状态

## 1. 背景

LLM API 请求中途网络失败时会自动重试。重试前 agent 会往展示历史写一条提示行
(`message_tip` 通道, `LLM API 请求失败 ..., N 秒后自动重试 (i/max)`) 或一条带
`[Exception aborted]` 的 assistant 回退消息。

用户报告 (2027-01-01): 这类错误发生后, 思考消息的加载状态 (头部的旋转点阵) 消失,
状态栏 token/s 仍在跳、文本仍在往上加。另一种 (无输出就失败的) 网络错误表现正常:
提示行插在消息中间, 加载状态还在。

同一次报告里还提到: 回退消息里自动加上的 `\n[Exception aborted]` 经 markdown 渲染后
没有换行, 提示与正文挤在同一行。

## 2. 现状调查

- `agent/lib/src/nodes/modelcall.cpp` `ModelCallWrapNode::baseRun` (重试循环)
  - 失败后若已产出文本 ≥512 字符, 调 `appendAbortMessage(fmt::format("{}\n{}",
    lastMsgContent, defaultExceptionTip), lastMsgThinking)`; 正文与提示之间只有一个
    换行符 (CommonMark 里是软换行, 渲染时并成空格, 所以挤在同一行)。
  - 无论是否写回退消息, 都经 `in.stream_cb` 发 `channel = "message_tip"` 的
    `CHANNEL_WRITE` 事件 (重试提示行)。
- `agent/lib/src/agent/stream/event_bridge.cpp` `EventBridge::handleChannelWrite`
  - 函数开头无条件 `flushOpenStream()`: 当前打开的流式段 (直播槽) 被定稿成正式行
    (Think 行 `collapsed = true`, 带耗时), 发 `insert_message`, 记进 `stepRows_`。
    流式项被丢弃, 客户端 `st.stream()` 清空。
  - `message_tip` 分支随后写一条 `Role::Tip` 行, 再发 `insert_message`。
  - 重试成功后 token 回来: `routeStreamText` 发现该角色在本步骤已有行
    (`findStepRow`) → `appendToStepRow`: 更新行文本 (不发 `update_message`) 并发一条
    指向该行 id 的 `think_token`。
- `agent/lib/src/agent/io/view_replica.cpp` `ViewReplica::appendToken`
  - token 的 id 不是直播槽时按 id 找到已定稿行, 换新对象追加文本 (语义正确)。
- `agent/client/src/io/tui/agent_tui_endpoint.cpp` `TUIClientAgentIO::onDelta`
  - `ThinkToken` / `TextToken`: 只清占位提示 + `replica.applyDelta`, 不区分文本落在
    直播槽还是已定稿行。
- `agent/client/src/io/tui/components/message_list.cpp`
  - 加载动画只认四种运行中条目 (`hasRunningMessage`): 生成占位提示、流式区 Think、
    未完成的 Tool 行、`tip->running` 的提示行。已定稿的 Think 行头部恒为静态 `+`/`-`
    (`buildMessageBlock` 的 Think 分支)。
- 为什么"大部分时候"没事: 失败发生在首个 token 之前时, 本步骤还没有行, 重试的
  token 走 `routeStreamText` 的 `beginStream` 分支, 新建直播槽, 加载状态照常显示;
  只有失败前已经产出思考文本 (流式段被 `flushOpenStream` 定稿) 才会丢。

## 3. 方案

1. `agent/lib/src/nodes/modelcall.cpp`
   - 加一个拼提示行的辅助函数: 正文非空时用空行分隔 (`"{}\n\n{}"`), 正文为空 (或只有
     空白) 时只留提示本身, 不多出换行。两处 `fmt::format("{}\n{}", ...)` 都改走它。
2. `agent/client/include/agentxx-client/io/tui/framework/tui_state.h`
   - `TUIRenderState` 加 `liveRowId`: 正在接收文本增量的已定稿行 id (UI 瞬态状态)。
3. `agent/client/src/io/tui/agent_tui_endpoint.cpp` `onDelta`
   - `ThinkToken` / `TextToken` 在 `applyDelta` 后: 文本落进已定稿行 (不是直播槽的
     id, 且按 id 能查到行) 就记下 `liveRowId`, 否则清空。
   - `StreamBegin` / `GenStatus` / `NodeEnd` / `TurnEnd` / `TurnStart` 与
     `onTurnResult` 清空 (新流接管、进入等待、节点/轮次结束都不再是"正在输出")。
4. `agent/client/src/io/tui/components/message_list.cpp`
   - Think 行: `live` (行 id == `liveRowId`) 时头部改用 `runningHeaderMark` (动画
     等级 >= High 是点阵, 否则仍是静态标记), 且不显示耗时 (耗时还没定)。
   - `hasRunningMessage` 把 live 的 Think 行算作运行中 (动画帧循环才会推进)。
   - `itemKey` 计入 live 标志; `buildMessageItem` 对 live 且开动画的 Think 行不缓存
     (缓存的旧元素是静止帧)。
   - live 且折叠的 Think 行预览改用末行 (`tailLinePreview`), 与流式思考一致, 能看出
     文本还在增长 (行被提示行挤开了, 原判定认不出它是末尾)。

## 4. 边界与兼容

- 不改 wire 协议、不改数据结构、不改落盘内容; 只加客户端渲染用的瞬态字段。
- 回退消息正文进 LLM 上下文, 分隔符由 `\n` 改成 `\n\n`; 正文为空时不再带前导换行。
- 位置: 提示行仍在思考行之后 (不改 `handleChannelWrite` 的定稿时机), 与已有测试
  `test_eventbridge_reconcile_keep_streamed_text` 期望的行顺序一致。

## 5. 验证

- `agentxx_test event_bridge` (定稿核对与重试追加语义不变)。
- 新增 `tui_stream` 场景: 流式思考 → 重试提示行 → token 追加到已定稿思考行时
  `liveRowId` 指向该行, 节点结束/轮次结束/新流开始后清空。
- 新增 `tui_scroll` 场景 19e: live 的 Think 行头部显示点阵, 不显示 `+`/`-` 与耗时;
  清掉 `liveRowId` 后回到静态标记与耗时。
- 构建: `agent/script/windows_debug_build.bat --quick`; 批次测试后补
  `agentxx_test boundaries`。

## 6. 风险

- 客户端多了一个"瞬态归属"字段, 若漏清会一直显示点阵: 已在所有流式状态切换点清空,
  并由场景测试覆盖。
- live 行展开时每个 token 重建整条 markdown (第二轮改掉)。

## 7. 第二轮：md 渲染复用与提示后另起一段

### 7.1 现状

- `MessageListComponent::buildMessageBlock` 的 Assistant / Think(展开) 分支都调
  `renderMarkdown`: 整条 cmark 解析 + DomBuilder 重建。流式区有 `streamRenderer_`
  (`markdown::IncrementalRenderer`: 已闭合的块缓存 Element, 每帧只重建末尾一块),
  live 行却没有 —— 长思考重试后每条 token 一次全量解析。
- `EventBridge::appendToStepRow` 直接 `updated.text.append(text)`: 回退消息带
  `[Exception aborted]` 落到行尾后, 重试的文本紧接在提示后面 (同一行)。

### 7.2 方案

1. `agent/client/src/io/tui/components/message_list.cpp`
   - 新增 `liveRowStream(st, msg)`: 按行 id 复用 `IncrementalRenderer`, 只喂新增字节
     (文本变短 = 行被整条覆盖, 重置后重新喂)。
   - 新增 `renderRowMarkdown(msg, rowColor, maxWidth, mdBuilders)`: live 行用增量
     渲染器 (稳定块 + 末尾块, 块间空行), 其余行仍然是 `renderMarkdown`; Assistant /
     Think(展开) 两处改走它。
   - `OnRender` 在 `liveRowId` 清空时重置 live 渲染器; `invalidateCache` 一并失效;
     live 行一律不缓存 (`buildMessageItem` 的 `cacheable`)。
2. `agent/lib/include/agentxx/agent/stream/event_bridge_rows.h`
   - `StepRow::messageBoundary`: 该行的正文已经落成定稿消息的文本。
3. `agent/lib/src/agent/stream/event_bridge.cpp`
   - `reconcileSegment` 在非空定稿文本落到该角色的行上时置位;
   - `appendToStepRow` 置位且行文本不以换行结尾时, 在追加文本前加 `"\n\n"`
     (增量也跟着带这段空行)。

### 7.3 验证

- `event_bridge` 新增流程 5: 回退消息正文 `part-1\n\n[Exception aborted]` 落定后,
  重试 token 变成 `...\n\npart-2`, 后续 token 不再重复加空行; `TextToken` 增量
  等于 `"\n\npart-2"`。
- `tui_scroll` 新增 19f: 展开的 live 行多块 markdown 都画出来, 追加后旧内容不重复,
  结束后回到整条解析。
- `tui_stream` / `markdown_block` / `view_replica` / `tui_lazy_view` /
  `tui_tool_header` / `agent` 跟跑。
