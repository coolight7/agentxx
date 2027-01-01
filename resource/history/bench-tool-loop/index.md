# 长上下文基准改为 assistant-tool 循环

## 基准
- 日期：2027-01-02
- 提交：`e38ecc57`
- 难度：B
- 分类：基准

## 目标
- 长上下文资源基准的"一轮"从 user → 1 次 LLM 请求 → 纯文本回复，改成真实的 assistant-tool 循环：
  一条 user 消息最多触发 500 次 assistant 工具调用，到 500 次（或测试完成）由 LLM 返回最终回复，
  下一条 user 消息开始下一段 500 次循环。
- 流式速度保持约 3,000 tps 不变。
- assistant 每步输出从 600 B 提高到 4 KB（含工具调用 + 思考 + 正文），扣掉工具调用后按
  思考 : 正文 = 9 : 1 生成。

## 状态
- 已完成

## 范围
- 改：`agent/benchmark/bench_resource_util.h`（mock LLM）、`bench_resource_ctx.h/.cpp`（选项、观测、驱动）、
  `bench_resource_ctx_local.cpp`、`bench_resource_ctx_ws.cpp`（六个形态）。
- 改：`docs/zh-cn/design/benchmark.md` §1（标准、环境变量表、mock 说明）。
- 不改：lib / client 产品代码（只使用现有接口）。

## 关键决策
- "一步" = 一次 assistant 响应（一次 LLM 请求）；"user 轮" = 一条 user 消息 + 其后的 tool 循环。
- 步的判据用 `WireContextStats.totalTokens` 变化（LLM 节点完成时发布）；轮次结束用 `WireTurnResult`。
- 工具调用两两轮换：`agentxx_get_current_datetime`（`{}`）与 `agentxx_filesystem_list`
  （`{"path":"."}`）。同一工具 + 相同参数连续 5 次会触发主程序的重复调用询问（`NodeInterrupt`），
  基准里没人应答，工具循环会停在那里。
- 基准模型配置打开 `send_thinking`（进程内 `sendThinking`、ws yaml `send_thinking`、
  FFI `modelJson["sendThinking"]`），思考文本才会随历史消息回到上下文。
- 流式保持 48 帧，帧间隔改 7 ms（4 KB = 1,024 token / 336 ms ≈ 3,048 tps）。
- 压缩后上下文末条是 assistant（summarization 写回的摘要消息），mock 只对新的探针 user 消息重置步计数。

## 结论
- 六个形态的驱动都按"步"采样（`usageSteps` 在 `totalTokens` 变化时加 1）；一条 user 消息启动
  最多 500 次工具调用，之后一步返回最终文本回复，下一条 user 消息重新开始。
- 每步 4 KB（工具调用 + 思考 90% + 正文 10%），48 帧 × 7 ms ≈ 3,000 tps。
- smoke 覆盖六个形态与压缩路径（`COMPACT_AT=24K` 下压缩 2 次后循环照常继续），
  详细记录见 [work.md](work.md)。
- `agentxx_test boundaries` 规则 15 / 19 通过；规则 18 的失败来自别人未提交的 permission 头文件改动。
- 遗留：8 档完整数据未重跑，旧数据与新标准不可比。
