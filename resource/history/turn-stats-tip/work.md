# 实施记录

## 进度
- [x] 第一步：ViewMessage 增加轮次统计结构化字段与序列化
- [x] 第二步：本轮用量与压缩次数统计接入
- [x] 第三步：TUI 特化渲染
- [x] 第四步：测试与文档
- [x] 第五步：构建与测试验证

## 第一步：ViewMessage 增加轮次统计结构化字段与序列化
- `agent/lib/include/agentxx/agent/conversation_types.h`
  - `ViewMessage::TurnStats`：模型名、速度、输入/输出/总量/缓存 token 与压缩次数。
  - `TipData::turnStats`，JSON 为 `tip.turn_stats`（`model` / `tps` / `prompt_tokens` /
    `completion_tokens` / `total_tokens` / `cached_prompt_tokens` / `compaction_count`）。
  - `viewMessageTurnStatsSummary` 生成单行摘要，折叠预览与 `text` 回退文本共用。
  - `hasVisibleContent` 对带 `turnStats` 的 Tip 恒为可见。

## 第二步：本轮用量与压缩次数统计接入
- `agent/lib/include/agentxx/agent/context.h`：`ContextStats` 增加 `turnUsage` 与
  `turnCompactionCount`。
- `agent/lib/src/agent/base_agent.cpp`：轮开始清零本轮统计；轮末把统计写入提示消息。
- `agent/lib/src/nodes/modelcall.cpp`：用量记账同时累加 `turnUsage`（跟随记账会话）。
- `agent/lib/src/middlewares/summarization.cpp`：新建压缩提示时累加压缩次数，中断恢复复用提示时不重复计数。

## 第三步：TUI 特化渲染
- `agent/client/src/io/tui/components/message_list.cpp`
  - 带 `turnStats` 的 Tip 折叠预览用 `viewMessageTurnStatsSummary`。
  - 展开态用多行纯文本（每项一行），含模型、速度、耗时、时间、总量、缓存、输入、输出、
    缓存命中率、上下文压缩次数；`quickHeight` 与 `itemKey` 同步处理。
- `agent/client/src/io/tui/tui_i18n.cpp`：新增 `msg.turn*` 中英文文案。

## 第四步：测试与文档
- 测试：`test_agent`、`test_session_persistence`、`test_usage_ledger`、`test_summarization`、
  `test_tui_scroll` 增加或更新断言。
- 文档：`docs/zh-cn/design/index.md`、`docs/zh-cn/design/tui.md`、`docs/en/design/index.md`。

## 第五步：构建与测试验证
- `AGENTXX_BUILD_PARALLEL=8 bash agent/script/linux_debug_build.sh`：构建通过。
- `agentxx_test --log-level warn usage_ledger summarization session_persistence tui_scroll tui_stream`：
  passed=2651 failed=0。
- `agentxx_test --log-level warn agent wire_schema wire_roundtrip view_replica boundaries`：
  passed=1854 failed=0。
- `agentxx_test --log-level warn ui_snapshot`：passed=22 failed=0。
- 过程中发现并修复：`insertMessageTip` 调用里同时传入 `viewMessageTurnStatsSummary(turnStats, ...)`
  与 `std::move(turnStats)`，参数求值顺序不确定导致摘要读到已移走的模型名；改为先算摘要字符串再调用。

## 遗留事项
- 进程重启后恢复的中断轮次只统计恢复后的本轮用量与压缩次数（与现有 tps 统计一致）。
