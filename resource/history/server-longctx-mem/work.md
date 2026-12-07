# 实施记录

## 进度

- [x] 现状调查 (见 plan.md §1)
- [x] 重建 release 基准程序 (源码在 12-05 之后有改动)
- [x] 第一轮 7 档实测 (带堆块探针与堆收缩探针): 244 轮 / 502.6 s
- [x] 对照实验: 采样改读上下文文本 (不构造 DOM), 只跑 token 两档
- [x] 分析报告、结论与文档

## 代码改动 (只改基准程序, 产品代码未动)

- `agent/benchmark/bench_mem_probe.h`
  - `trimReclaimableMB()` 补 Windows 分支: 逐堆 `HeapCompact`, 返回 RSS 下降量
    (原来 Windows 直接返回 -1, "可回收"一列在 Windows 上恒为 n/a)。
  - 新增 `HeapBlockBucket` / `HeapBlockStat` / `sampleHeapBlocks()` / `printHeapBlocks()`:
    `HeapWalk` 遍历本进程所有堆, 按块大小分 8 档 (≤64 B ... ≥1 MB) 统计忙碌块, 另给
    空闲块合计与最大的 8 个块; 只在设了环境变量时调用。
- `agent/benchmark/bench_resource_real.cpp` (`runLongCtxScenario`)
  - 新增可选开关 `..._HEAP_BLOCKS` (默认 0): 每个采样点打印堆块分布, 并打印
    "采样动作本身 (读快照 + 逻辑内存统计) 增加的堆活对象"(先量堆、再统计、再量堆)。
  - 新增可选开关 `..._HEAP_COMPACT` (默认 0): 全部采样点跑完后做一次堆收缩并打印归还量。
  - `fillSessionDetail` 取上下文大小改用 `messagesCount()` + `llmMessagesJsonText().size()`,
    不再为量数字构造整段 DOM (原来会在采样点留下与上下文等大的 DOM 并缓存)。
  - 函数注释的环境变量清单补这两个开关。
- `agent/benchmark/bench_mem_logical.h`
  - `agent.session.llm_messages` 行改用 `llmMessagesJsonText().size()` 与 `messagesCount()`,
    与 `llmMessagesJson().dump()` 逐字节一致, 但不构造 DOM。
- `agent/benchmark/benchmark_main.cpp`: `--help` 里"malloc_trim 可回收量"补 Windows 的等价做法。

## 验证

- 构建: `cmake --build agent/build/windows-release --config Release --target agentxx_benchmark_repo`
  → 成功 (含 lib/client 重建); `--list` 两个 longctx 模块描述正常。
- 快速验证 (缩小参数 `POINTS=tok1K,1M`、`REAL_BYTES=64K`、`MODEL_MAX=100000`):
  堆块分布、采样动作开销、收尾堆收缩三处都出数; `HeapWalk` 取到 4 个堆、1.2 万块。
- 正式运行: `resource_server_longctx` 7 档, 244 轮 / 502.6 s, 报告落
  `resource/benchmark/2026-12-08_587a5bb7_windows-server-longctx-7pt/`。
- 对照运行: `POINTS=tok100K,tok200K` + 文本测量, 同目录 `bench_tokfix_textmeas_*`。
- `agentxx_test boundaries`: passed=21 failed=1, 唯一失败是规则 11 (UI 组件名) 的 3 条,
  指向未修改的 `client/src/io/tui/ui_components.cpp` (改动前就有的红灯)。
- 收尾重编一次 (只改了注释与输出文本的括号风格) 并用缩小参数复跑: 堆块分布、
  "采样动作增加堆活对象: +0.00 MB"、收尾堆收缩三处都正常。

## 实测结论 (摘要)

- 7 档: 堆活对象 7.51 / 11.30 / 14.25 / 14.29 / 14.35 / 14.45 / 14.44 MB,
  RSS 31.41 / 38.70 / 47.40 / 48.18 / 47.04 / 48.88 / 52.24 MB, 峰值 70.29 MB。
  会话数据只有 0.88 / 1.78 / 2.71 MB —— 常驻主体不是会话数据。
- 代码页 19.7 MB (38%), 私有匿名 12.1 → 32.2 MB; 已提交堆减活对象 = 约 23 MB 的
  已释放未归还空闲页。
- 堆活对象最大一档是 4~16 KB 块 (998 块 / 6.10 MB): 展示窗口、协议端点副本、
  重放缓冲各留一份 8 KB 消息, 再加 SQLite 页缓存。
- 压缩轮 (20 MB 档) 把峰值抬到 70.29 MB 并留下 68.1 MB 预留; `HeapCompact` 归还 0.00 MB。
- 去掉测量期 DOM 后: ctx100k 堆活对象 −0.42 MB / RSS −1.09 MB,
  ctx200k −0.82 MB / RSS −2.49 MB; "采样动作开销"从 +0.41/+0.42 变成 +0.00/+0.00。

## 文档

- `docs/zh-cn/design/benchmark.md` 新增第 23 节 (构成拆解、块大小分布、峰值来源、
  测量偏差对照、可优化点表)。
- `resource/benchmark/2026-12-08_587a5bb7_windows-server-longctx-7pt/README.md`: 本批数据说明。
- `resource/benchmark/README.md`: 登记 12-05 与 12-08 两批。

## 遗留事项

- 可优化点 2 (压缩路径少两份上下文副本) 未实施: 要保证 JSON 逐字节一致才能命中
  上游前缀缓存, 建议单独一轮改完用同一场景复测峰值。
- 可优化点 1/3/5 是低风险改动, 本次只给测量与位置, 未改产品代码。
- 各采样点都只跑一次, RSS 在 ±1~3 MB 内波动; 要看单点差异需要多次重复。
