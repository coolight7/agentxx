# 计划：轮次统计提示改为结构化数据

## 1. 背景
每轮结束时 `BaseAgent::runSessionTurnAsync` 会插入一条 `Role::Tip` 展示消息，当前只把
`模型名 · 速度 · 耗时 · 时间` 拼成一行纯文本放进 `ViewMessage::text`。TUI 只能把整行当作
普通提示正文展示，无法在展开态补上本轮 token 用量和上下文压缩次数，也不方便其它界面按字段
本地化或调整排版。

## 2. 现状调查
- `agent/lib/include/agentxx/agent/conversation_types.h`
  - `ViewMessage::TipData` 只有 `tipLevel`、`running`、`interrupt`；`toJson` / `fromJson`
    在 `tip` 对象里输出 `tip_level` / `running` / `interrupt`。
  - `makeText(Role::Tip, ...)` 默认 `collapsed = true`。
  - `hasVisibleContent()` 对 Tip 只看 `text` 是否可见（带 interrupt 时恒可见）。
- `agent/lib/src/agent/base_agent.cpp`
  - `insertMessageTip` 在轮次结束处调用，拼出 `模型 · t/s · 时长 · 时间` 文本。
  - `runSessionTurnAsync` 取得本轮 `startTimeMs`、`durationMs`、`turnTps`。
- `agent/lib/include/agentxx/agent/context.h`
  - `ContextStats` 存累计用量 `usage`（`SessionUsageTotals`），由 modelcall 记账处累加。
  - `session->contextStats` 每会话一份，在 io 线程读写。
- `agent/lib/src/nodes/modelcall.cpp`
  - `recordUsage` 负责写用量表与累加 `contextStats->usage`；子代理记账目标是父会话。
- `agent/lib/src/middlewares/summarization.cpp`
  - `runCompaction` 在压缩开始时插入/复用提示消息，结束时更新文本。
  - 自动压缩中断恢复后会重跑本函数并复用同一提示消息。
- `agent/client/src/io/tui/components/message_list.cpp`
  - Tip 折叠行画 `+ [Tip] · <单行预览>`，展开行按 markdown 渲染 `text`；
    `quickHeight` 按 `1 + estimateMarkdownLines(text, width)` 估算展开高度。
- `agent/client/src/io/tui/tui_i18n.cpp` 存中英文界面文案。

## 3. 方案
1. `conversation_types.h`
   - `ViewMessage` 增加 `TurnStats` 结构：`modelName`、`tps`、`promptTokens`、
     `completionTokens`、`totalTokens`、`cachedPromptTokens`、`compactionCount`。
   - `TipData` 增加 `std::optional<TurnStats> turnStats`，JSON 里序列化为
     `tip.turn_stats`（字段 `model` / `tps` / `prompt_tokens` / `completion_tokens` /
     `total_tokens` / `cached_prompt_tokens` / `compaction_count`）。
   - 增加单行摘要函数 `viewMessageTurnStatsSummary(stats, startTimeMs, durationMs)`，
     折叠预览与 `text` 回退文本共用，格式保持 `模型 · 154.1t/s · 1m23s · 03:41:44`。
   - `hasVisibleContent()` 对带 `turnStats` 的 Tip 恒为可见。
2. 本轮统计
   - `ContextStats` 增加 `turnUsage` 与 `turnCompactionCount`。
   - `runSessionTurnAsync` 开头清零。
   - `modelcall.cpp` 的 `recordUsage` 同时累加 `turnUsage`（跟随记账会话）。
   - `summarization.cpp` 在新建压缩提示消息时（自动压缩新建分支与手动的追加分支）
     `turnCompactionCount++`；中断恢复复用提示消息时不计。
   - `base_agent.cpp` 轮末把模型名、速度、用量与压缩次数写入 `TurnStats`，
     `text` 写单行摘要。
3. TUI 渲染
   - Tip 带 `turnStats` 时：折叠预览用 `viewMessageTurnStatsSummary` 生成；
     展开体用多行纯文本，每项一行：模型、速度、耗时、时间、总量、缓存、输入、输出、
     缓存命中率、上下文压缩（含中英文文案）。
   - `quickHeight` 展开态按多行文本估算高度；`itemKey` 把结构化统计特征计入防 ABA。
4. 测试与文档
   - 核心测试校验 `turnStats` 字段、持久化往返、本轮用量累计与压缩次数。
   - TUI 测试校验折叠态显示四个数值、展开态多行且包含 token 与压缩次数。
   - 更新 `docs/zh-cn/design/index.md`、`docs/zh-cn/design/tui.md` 及英文对应段落。

## 4. 边界与兼容
- 旧会话里已存的 Tip 消息没有 `turn_stats`，仍按原 `text` 渲染。
- 不认识 `turn_stats` 的老客户端继续读 `text` 单行摘要，显示不受影响。
- `TurnStats` 字段都可缺省，解析失败/缺字段取默认值。

## 5. 验证
- 构建 `agent/script/linux_debug_build.sh`。
- 运行 `agentxx_test agent usage_ledger summarization session_persistence tui_scroll tui_stream wire_schema boundaries`。
- `git diff` 复查注释用词与行尾（LF）。

## 6. 风险
- 本轮用量依赖 `ContextStats` 的会话归属：子代理记账到父会话时计入父会话本轮；
  如果轮次在进程重启后恢复，重启前那部分用量不会带过来（与现有 tps 统计一致）。
- TUI 高度估算与实际渲染如有偏差，只在未进入视口时影响滚动条；进入视口后会实测修正。
