# 实施记录

## 进度

- [x] 第一步：回退消息里正文与提示之间改用空行 (2027-01-01)
- [x] 第二步：客户端 `liveRowId` 的维护 (2027-01-01)
- [x] 第三步：消息列表按 live 行显示加载动画 (2027-01-01)
- [x] 第四步：测试 (2027-01-01)
- [x] 第五步：文档 (2027-01-01)

## 第一步：提示行与正文的换行

- `agent/lib/src/nodes/modelcall.cpp`: 新增 `appendTipLine(content, tip)`:
  正文非空时 `content + "\n\n" + tip`, 正文为空或只有空白时只留 `tip`
  (引入 `agentxx/util/invisible_text.h` 判断空白)。两处拼提示的地方都改走它。
- 原来是单个 `\n`: markdown 里是软换行, 渲染时并回上一行, `[Exception aborted]`
  和正文挤在同一行。
- 验证: `agentxx_test markdown_block` (新加的软换行/空行对照用例)、
  `agentxx_test agent` (`test_agent_llm_retry_exhaust` 新增断言: 正文为空时
  回退消息正文恰好是 `[Exception aborted]`, 不多带前导换行) 全部通过。

## 第二步：客户端 liveRowId

- `agent/client/include/agentxx-client/io/tui/framework/tui_state.h`:
  `TUIRenderState` 加 `liveRowId`。
- `agent/client/src/io/tui/agent_tui_endpoint.cpp` `onDelta`:
  `text_token` / `thinking_token` 在 `applyDelta` 后判断 —— 目标不是直播槽、
  且副本里按 id 查得到这一行, 就把 `liveRowId` 记成它, 否则清空;
  `stream_begin` / `gen_status` / `node_end` / `turn_start` / `turn_end` 与
  `onTurnResult` 清空。

## 第三步：消息列表渲染

- `agent/client/src/io/tui/components/message_list.cpp`:
  - 新增文件内判定 `isLiveRow(st, msg)`。
  - Think 行: live 时头部用 `runningHeaderMark` (动画等级 >= High 是点阵),
    不显示耗时; 折叠预览取末行 (`tailLinePreview`)。
  - `hasRunningMessage`: live 的 Think 行算运行中 (点阵帧循环才推进)。
  - `itemKey`: Think 行计入 live 标志; `buildMessageItem`: live 且开动画时不缓存。
- `agent/client/include/agentxx-client/io/tui/components/message_list.h`: 同步注释。

## 第四步：测试

- `agent/test/client/test_tui_stream.cpp`: 场景 21 —— 思考流式 → 定稿 + 重试提示行 →
  重试 token 追加到已定稿行时 `liveRowId` 指向它; 新流/节点结束/轮次结束清空;
  正文行追加同样记为 live。
- `agent/test/client/test_tui_scroll.cpp`: 场景 19e —— live 的 Think 行头部是点阵、
  不显示 `+`/`-` 与耗时、预览取末行; 清掉 `liveRowId` 后回到静态标记 + 耗时 + 首行预览。
- `agent/test/client/test_markdown_block.cpp`: 软换行并回一行、空行才是新的一段 (中间留空行)。
- `agent/test/core/test_agent.cpp`: 正文为空时回退消息正文不带前导换行。

## 第五步：文档

- `docs/zh-cn/design/index.md`: 展示历史一节补"定稿后继续追加"与 `liveRowId`。
- `docs/zh-cn/design/tui.md`: §2.19 补 live 行的行为与原因; §2.14 的
  `hasRunningMessage` 说明加上它; 相关测试清单同步。
- `docs/en/design/index.md`: 对应两条英文说明 (该页本身已有翻译基准声明)。

## 验证

- `agent/script/windows_debug_build.bat --quick` 通过 (先补装了一次 cxx_pluginxx
  头文件到安装前缀: 那批头文件在子模块更新后没重新安装, 与本次改动无关)。
- `agentxx_test tui_stream event_bridge` 通过 (470);
  `tui_scroll` 通过 (1070); `markdown_block` (69); `agent` (247);
  `view_replica tui_tool_header tui_lazy_view` 通过。
- `agentxx_test boundaries`: 25 项通过, 1 项失败 —— 失败的全部在
  `agent/plugins/agentxx_ggml/engines/paddle_ocr/` (工作区里另一个未提交的任务带来的
  `宿主`/`归一` 用词), 本次改动的文件没有命中。

## 遗留事项

- ~~展开态的 live 行仍逐 token 重建整条 markdown~~ → 第二轮已改 (见下)
- `boundaries` 的用词失败要由 paddle_ocr 那边清理。

## 第二轮 (2027-01-01): md 渲染复用与提示后另起一段

- [x] 第一步：live 行的正文走增量 markdown 渲染
- [x] 第二步：定稿消息之后再追加的文本另起一段
- [x] 第三步：测试与文档

### 第一步：live 行增量渲染

- `agent/client/include/agentxx-client/io/tui/components/message_list.h` /
  `message_list.cpp`: 新增 `liveRowStream` (按行 id 复用 `IncrementalRenderer`,
  只喂新增字节; 文本变短时重置重喂) 与 `renderRowMarkdown` (live 行走增量:
  稳定块 + 末尾块, 块间空行; 其余行走 `renderMarkdown`), Assistant / Think(展开)
  两处改走它。`OnRender` 在 `liveRowId` 清空时重置渲染器, `invalidateCache`
  一并失效, live 行一律 `cacheable = false`。
- 遇到一个编译错误: `renderRowMarkdown` 的参数名 `color` 遮住了 ftxui 的
  `color()` 函数 (`color(color)` 编译不过), 已改为 `rowColor`。

### 第二步：定稿后追加另起一段

- `agent/lib/include/agentxx/agent/stream/event_bridge_rows.h`: `StepRow::messageBoundary`
  + `StepRowTable::markMessageBoundary` / `takeMessageBoundary`。
- `agent/lib/src/agent/stream/event_bridge.cpp`: `reconcileSegment` 在非空定稿文本
  落到该角色的行上时置位; `appendToStepRow` 置位且行文本不以换行结尾时, 在追加
  文本前加 `"\n\n"` (下发的 token 增量同样带上这段空行)。

### 第三步：测试与文档

- `agent/test/core/test_event_bridge.cpp`: 流程 5 —— 回退消息正文
  `part-1\n\n[Exception aborted]` 落定后, 重试 token 得到
  `part-1\n\n[Exception aborted]\n\npart-2`, 后续 token 不重复加空行, 且有一个
  `text_token` 增量的文本恰好是 `"\n\npart-2"`。
- `agent/test/client/test_tui_scroll.cpp`: 场景 19f —— 展开的 live 行多块 markdown
  都画出来, 追加后旧内容只出现一次, 结束后回到整条解析。
- 文档: `docs/zh-cn/design/tui.md` (§2.19 增量渲染与测试清单)、
  `docs/zh-cn/design/index.md` 与 `docs/en/design/index.md` (定稿后追加另起一段)。

### 验证 (第二轮)

- `windows_debug_build.bat --quick` 通过。
- `agentxx_test --log-level warn event_bridge tui_stream markdown_block`:
  267 / 207 / 69 全通过。
- `tui_scroll`: 1080 全通过。
- `view_replica` (111) / `tui_lazy_view` (3851) / `tui_tool_header` (180) /
  `agent` (247) 全通过。
- `boundaries`: 25 项通过, 1 项失败 —— 仍然全在 `agent/plugins/agentxx_ggml/engines/paddle_ocr/`
  (工作区里另一个未提交任务的用词), 本次改动未命中。

