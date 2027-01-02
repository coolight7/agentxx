# 轮次统计提示改为结构化数据

## 目标
- 轮次结束时自动插入的提示消息不再只存一行纯文本，改为保存结构化统计字段。
- TUI 按结构化字段特化渲染：折叠态仍显示模型名、速度、耗时、时间四个数值，展开态改为多行显示。
- 展开态增加本轮 token 用量（总量、缓存、输入、输出、缓存命中率）与本轮上下文压缩次数。

## 状态
- 已完成

## 范围
- `agent/lib`：ViewMessage 的 Tip 数据结构与序列化、轮次用量与压缩次数统计、轮次提示写入
- `agent/client`：TUI 提示消息渲染与多语言文案
- 测试与设计文档

## 关键决策
- 结构化字段放在 `TipData::turnStats`（JSON `tip.turn_stats`），`text` 保留旧单行摘要作为不认识该字段的对端的回退文本。
- 本轮 token 用量按会话在 `ContextStats` 里单独累计（轮开始清零），子代理记账到父会话时同样计入。
- 上下文压缩次数在压缩事务新建提示消息时加一；中断恢复复用同一条提示时不重复计数。
- 单行摘要由 `viewMessageTurnStatsSummary` 生成，TUI 折叠预览与 `text` 共用同一份格式。

## 结论
- 结构化数据落库与 wire 传输均验证通过（`session_persistence` 覆盖 JSON 往返）。
- TUI 折叠单行显示四个基础数值，展开为多行显示，并包含本轮 token 用量与压缩次数；旧提示消息继续按原文本渲染。
- 构建：`agent/script/linux_debug_build.sh` 通过。
- 测试：`usage_ledger`、`summarization`、`session_persistence`、`tui_scroll`、`tui_stream`、`agent`、`wire_schema`、`wire_roundtrip`、`view_replica`、`ui_snapshot`、`boundaries` 全部通过。
- 遗留：进程重启后恢复的中断轮次只统计恢复后的本轮用量（与现有 tps 统计一致）。
