# 实施记录

## 进度
- [x] 采样点解析支持 `tok` 前缀与两种单位混用, 默认 7 档
- [x] 主循环拆成 token 档 (逐轮推活上下文) 与内容档 (真实轮次 + 注入展示历史)
- [x] `COMPACT_AT` (500K) 推算模型上限; `MODEL_MAX` 显式覆盖
- [x] 采样说明 (`res.note`) 补 token 档的采样条件
- [x] 模块描述、头文件注释、场景矩阵改成 7 档
- [x] 构建 (Windows Release + LTO) 与缩小参数验证
- [x] server 7 档实测、TUI 7 档实测
- [x] 对照实验: 只跑 token 两档、会话库关、插件关 (100K 档与 20 MB 档)
- [x] 文档第 22 节与报告目录

## 代码改动
- `agent/benchmark/bench_resource_real.cpp`
  - 新增 `CtxPoint{value, tokens}`、`ctxPointName()`、`parseCtxPoints()`:
    `tok` 前缀 (大小写不敏感) 表示活上下文 token, 其余按累计内容字节解析 (K/M/G)。
  - `runLongCtxScenario`: 新增 `COMPACT_AT` (默认 500K)、`MODEL_MAX` (0 = 由 `COMPACT_AT`
    按 4/3 推算)、`MAX_POINT_ROUNDS` (默认 2000); `mc.modelContextMaxToken` 用推算值。
  - 主循环按 `point.tokens` 分两支: token 档用 `readLiveTokens()` 判断是否到点, 内容档沿用
    "真实轮次累积到 `REAL_BYTES` → 注入差额 → 再跑一轮"; 采样点名字统一走 `ctxPointName()`。
  - `res.note` 在 token 档前加 "采样点 活上下文 N token"; 汇总表、阶段表同步用新名字。
- `agent/benchmark/bench_resource.h`: 场景 5 的说明改成 7 档并写明 500K 约定; 场景 6 同步。
- `agent/benchmark/bench_resource_real.cpp` 文件头: 7 档说明。
- `agent/benchmark/benchmark_main.cpp`: 两个 longctx 模块的描述改成 7 个采样点。
- `docs/zh-cn/design/benchmark.md`: 场景矩阵两行、默认值段落; 第 21 节末尾加"旧约定"提示;
  新增第 22 节 (规则变更、两个形态的结果、server 内存分布、对照实验、结论)。

## 验证
- 构建: `cmake --build agent/build/windows-release/agentxx_benchmark_repo-prefix/src/agentxx_benchmark_repo-build --config Release`
  通过 (LTO 链接约 4 分钟), 复制到 `agent/build/windows-release/exec/agentxx_benchmark.exe`。
- `--list` 两个模块描述显示 7 个采样点。
- 缩小参数验证 (`POINTS=tok1K,tok2K,2M`, `REAL_BYTES=64K`): 7 档流程走通,
  模型上限显示 682,666, note 里出现 "采样点 活上下文 1024 token"。
- 一致性: 只跑 `tok100K,tok200K` 与 7 档一起跑相比, 活上下文 102,846 / 206,575 完全相同,
  堆活对象相同。
- 改完读一遍代码: `envSize("MODEL_MAX", 0)` 重复调用改成先取一次再判 0; 重新构建后
  用 `POINTS=tok1K` 快速跑一遍确认 (模型上限显示 682,666, 采样点 ctx1k 正常出数)。
- `agentxx_test boundaries`: passed=22 failed=0。

## 实测 (Windows Release + LTO, 系统分配器, 各跑一次)
- 运行前系统状态: CPU 27.3% (12 核), 内存 22.3G/51.9G, C: 剩 71.1 GB。
- server: 531.3 s, 244 轮, 注入展示历史 341.6 s。
- TUI: 541.3 s, 244 轮, 注入展示历史 350.1 s, 帧耗时 0.18~0.21 ms。

| 采样点 | 活上下文 | server RSS | server 峰值 | TUI RSS | TUI 峰值 |
|---|---|---|---|---|---|
| ctx100k | 102.8 K | 31.15 | 31.97 | 37.54 | 38.35 |
| ctx200k | 206.6 K | 37.54 | 39.73 | 45.46 | 46.27 |
| ctx20mb | 23.5 K | 48.72 | 70.74 | 51.90 | 79.44 |
| ctx100mb | 26.7 K | 51.25 | 70.74 | 52.93 | 79.44 |
| ctx200mb | 27.9 K | 45.54 | 70.74 | 50.21 | 79.44 |
| ctx1gb | 30.1 K | 51.38 | 70.74 | 51.47 | 79.44 |
| ctx2gb | 32.3 K | 49.39 | 70.74 | 52.27 | 79.44 |

- server 2 GB 档内存分布: 代码页 19.62 MB (exe 7.86 / 系统 DLL 8.98 / 插件 2.27 / 项目库 0.51),
  私有匿名 29.46 MB (堆活对象 14.39 / 已提交 37.39 / 预留 68.06), 共享内存 0.25、数据文件 0.03。
- 堆活对象里会话数据 2.8 MB (展示窗口 2.59 / 303 条、LLM 上下文 0.13 / 31 条、索引 0.02),
  其余约 11.6 MB 是运行时对象。
- 压缩只在 20 MB 档那一段发生一次, 区间峰值活上下文 511,140 token; 峰值 70.74 / 79.44 都来自这一轮。

## 对照实验 (仅 server, 同参数只改一项)
| 变体 | 采样点 | RSS | 峰值 | 活对象 | 已提交 | 预留 |
|---|---|---|---|---|---|---|
| 7 档基线 | ctx100k | 31.15 | 31.97 | 7.49 | 14.64 | 17.95 |
| 只跑 token 两档 | ctx100k | 29.70 | 31.54 | 7.49 | 14.23 | 17.95 |
| 会话库关 | ctx100k | 27.75 | 28.56 | 5.56 | 13.14 | 17.95 |
| 插件关 | ctx100k | 27.05 | 27.86 | 7.06 | 12.77 | 17.95 |
| 7 档基线 | ctx20mb | 48.72 | 70.74 | 14.20 | 38.16 | 68.06 |
| 插件关 | ctx20mb | 41.74 | 65.68 | 13.38 | 35.88 | 51.99 |
| 会话库关 | ctx20mb | 57.82 | 70.57 | 28.16 | 45.48 | 66.82 |

## 遗留事项
- 内容档每次采样前只跑 1 轮, 会话库开关的对照在 20 MB 档会混进"展示窗口不淘汰"的因素;
  要单独量会话库随写入量的代价, 需要再加"只注入不对话"或"小内容 + 大写入"的变体。
- 堆活对象里约 11.6 MB 的运行时对象没有逐项拆开 (目前只按类别与逻辑内存统计给出上界),
  需要时可用 `PLUGINS=0` + `SESSION_STORE=0` 同时关掉的组合再测一次。
