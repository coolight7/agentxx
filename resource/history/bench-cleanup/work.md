# 实施记录

## 进度
- [x] 删除 8 个模块的注册与实现（`bench_resource.cpp` 从 2872 行降到 1865 行）
- [x] `resource_cli` → `resource_stdio`（函数名、`mode`、阶段表标题、聚合列表、环境变量说明）
- [x] `bench_code_agent.h` 只保留 `code_agent_init`（删掉本地模拟 LLM、配置结构与 5 个函数）
- [x] 文档场景矩阵与"已移除的场景"说明
- [x] 构建
- [x] `resource_server_longctx` 默认五档运行

## 代码改动
- `agent/benchmark/bench_resource.cpp`
  - 删除 `benchResourceTui()`、`benchResourceSplitCli()`、`benchResourceSplitTui()` 及其注释块。
  - `benchResourceCli()` → `benchResourceStdio()`；`res*.mode` 由 `cli` 改为 `stdio`；
    临时目录改 `bench_m1_stdio`；阶段表标题改 `stdio 分阶段内存`。
  - `resourceSceneModules()` 去掉 `resource_tui` / `resource_split_cli` / `resource_split_tui`，
    `resource_cli` 改 `resource_stdio`；`runResourceSceneInProcess()` 同步。
  - 去掉只有已删场景用到的客户端头：`agent_tui.h`、`tui_state.h`、`tui_plugin_adapter.h`、
    `tui_theme.h`、`ws_io_transport.h`。
- `agent/benchmark/bench_resource.h`：删 3 个声明，改名 `benchResourceStdio()`。
- `agent/benchmark/benchmark_main.cpp`：删 5 个 `code_agent_*` 模块与 `makeCodeAgentConfig`；
  删 `resource_tui` / `resource_split_cli` / `resource_split_tui`；
  `resource_cli` → `resource_stdio`；`resource` 描述改为 "all resource scenes"。
- `agent/benchmark/bench_code_agent.h`：只保留 `benchCodeAgentInit()`（环境变量直接读，
  占位地址代替本地模拟 LLM），其余函数、`CodeAgentBenchConfig`、`LlmSimServer` 全部删除。
- `docs/zh-cn/design/benchmark.md`
  - 场景矩阵：`resource_cli` → `resource_stdio`，删 3 行，新增"已移除的场景"说明。
  - 聚合说明补当前 6 个场景名。
  - `resource_stdio` 的逐轮往返说明与变量表保留（只改名）。
  - 历史章节里的旧模块名保留为当时记录。

## 验证
- 构建（Windows Release + LTO）：`agentxx_benchmark_repo` 目标编译通过；`--list` 里只剩
  `string_util` / `aho_corasick` / `regex` / `render` / `router` / `code_agent_init` /
  `resource` / `resource_stdio` / `resource_ffi` / `resource_real_tui` / `resource_server_only` /
  `resource_real_tui_child` / `resource_plugin_attrib` / `resource_tui_longctx` /
  `resource_server_longctx`。
- `agentxx_test --log-level warn boundaries`：passed=22 failed=0。

## 五档实测（`resource_server_longctx`，默认参数，单轮一次）
- 运行前系统状态：CPU 28.7%（12 核）、内存 22.3G/51.9G（可用 29.6G）、C: 剩 71.1 GB；
  后台有 WindowsTerminal / cpptools / Edge 进程。
- 总耗时 498.8 s：注入展示历史 318.1 s，真实轮次 244 轮约 181 s（均 740 ms/轮）。
- 报告：`bench_20261205_052601.json` / `.md`，已归档到
  `resource/benchmark/2026-12-05_12d23a9f_windows-server-longctx/`（这个目录被 .gitignore 排除，
  与以往报告一致）。

| 累计内容 | 会话库(磁盘) | 内存内容 | 活上下文 | RSS | 私有 | 峰值RSS | 线程 | 每轮ms |
|---|---|---|---|---|---|---|---|---|
| 20 MB | 27.9 MB | 3.6 MB | 87,464 | 43.78 | 32.10 | 50.79 | 28 | 731 |
| 100 MB | 113.1 MB | 3.6 MB | 89,671 | 42.46 | 27.35 | 50.79 | 28 | 801 |
| 200 MB | 220.1 MB | 3.7 MB | 91,878 | 42.57 | 28.35 | 50.79 | 28 | 758 |
| 1 GB | 1.07 GB | 3.7 MB | 94,085 | 46.92 | 34.27 | 50.79 | 30 | 833 |
| 2 GB | 2.14 GB | 3.7 MB | 96,292 | 46.06 | 30.88 | 50.79 | 28 | 906 |

- 堆：活对象 13.25 → 13.43 MB，已提交 32.5 → 33.2 MB，预留 50.8 MB 不变；
  私有匿名 23.9 → 26.1 MB。
- 展示窗口始终 303 条/2.53 MB，协议端点 100 条尾窗 + 3 条流式/0.85 MB；
  首次真实轮次阶段触发 2 次自动压缩（区间峰值 224,298 token），之后活上下文 87K~96K。
- 传输：client→server 247→259 条，server→client 15,929→16,221 条。
- 已写入文档 `docs/zh-cn/design/benchmark.md` 第 21 节。

## 遗留事项
- `resource_server_only` 的 `ctxScaled1/2` 采样点仍是硬编码估算（`llmCount = 轮数*3`、
  `llmBytes = 轮数*3800`），按评估建议后续只留 idle/断开回收两个点。
