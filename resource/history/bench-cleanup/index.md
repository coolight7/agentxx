# 基准场景清理与 server 五档实测

## 基准
- 日期：2026-12-05
- 提交：`5f2802c4`
- 难度：B
- 分类：基准

## 目标
- 按评估结果删除过时/重复的基准模块: `code_agent_init_warm`、`code_agent_turn`、
  `code_agent_simple`、`code_agent_multi`、`code_agent_large_history`、`resource_split_cli`、
  `resource_split_tui`、`resource_tui`。
- `resource_cli` 更名为 `resource_stdio`（模块名、报告 mode、阶段表、聚合列表一起改）。
- 用清理后的构建跑一轮 `resource_server_longctx` 默认五档（20M/100M/200M/1G/2G）。

## 状态
- 已完成

## 范围
- `agent/benchmark/benchmark_main.cpp`：注册表与 `makeCodeAgentConfig`。
- `agent/benchmark/bench_resource.cpp` / `bench_resource.h`：删除 3 个场景，改名 stdio，
  聚合场景列表同步。
- `agent/benchmark/bench_code_agent.h`：只保留 `code_agent_init`，删掉其余函数与本地模拟 LLM。
- `docs/zh-cn/design/benchmark.md`：场景矩阵与相关说明；新增第 21 节记录本次五档数据；
  历史章节按记录保留。

## 关键决策
- 历史章节（第 5、8~16 节等）里的旧模块名与数据是当时记录，不改写；在场景矩阵后加一段
  "已移除的场景"说明，避免读者对着旧表找不到模块。
- `code_agent_init` 保留，但不再依赖 `CodeAgentBenchConfig`/本地模拟 LLM 服务：
  它本身不发请求，占位地址足够。

## 结论
- 删除 8 个模块后，`bench_resource.cpp` 从 2872 行降到 1865 行；`bench_code_agent.h` 从
  759 行降到约 130 行；构建通过。
- `resource_server_longctx` 默认五档（Windows Release + LTO，单轮一次，运行期间整机 CPU
  约 29%）: RSS 42.46~46.92 MB，峰值 50.79 MB 五档相同；会话库线性长到 2.14 GB，而内存里
  的内容恒定 3.6~3.7 MB。与同机 TUI 形态（§20.7）相比低 4~7 MB。
- 详细数据与结论写入 `docs/zh-cn/design/benchmark.md` 第 21 节。
- 后续把两组采样点合并成 7 档、压缩统一约定在 500K, 见
  `resource/history/longctx-7pt/` 与文档第 22 节。
