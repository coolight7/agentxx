# 实施记录

## 进度
- [x] 现状调查：`benchResourceTuiLongCtx()` 的创建过程、注入、采样与 TUI 相关点（文件/函数级）
- [x] 把公共实现改成 `runLongCtxScenario(bool withTui)`，新增两个入口
- [x] 注册新模块 `resource_server_longctx`
- [x] 文档：场景矩阵、变量前缀、与 TUI 形态的对照方式
- [x] 构建 release 基准程序（Windows Release，`agentxx_benchmark_repo` 目标）
- [x] 快速验证：server 形态 / TUI 形态各跑一小档
- [x] `agentxx_test boundaries`

## 公共实现改造
- `agent/benchmark/bench_resource_real.cpp`
  - `collectLogicalForTuiLongCtx()` → `collectLogicalForLongCtx()`：`tui` 允许为空，
    为空时只采 agent 侧与会话库磁盘（server 形态没有界面状态）。
  - `benchResourceTuiLongCtx()` 的函数体改为 `static void runLongCtxScenario(bool withTui)`：
    新增 `scenario` / `envPrefix` / `tag` 三个局部量；环境变量名去掉前缀常量，由
    `envSize` / `envText` 拼 `AGENTXX_TUI_CTX_` 或 `AGENTXX_SRV_CTX_`。
  - 只在 `withTui` 为真时执行：`tui->start()`、首帧等待 `waitTuiFrames()`、
    客户端插件 `loadConfiguredClientPlugins()`、`requestAppendComponentInfo()`、
    帧统计读取与 `collectTuiLogicalMem()`。server 形态改为记一个 `client_endpoint_ready` 阶段。
  - 采样点：`res.mode` 用 `scenario`；`SampleExtra::intervalAvgMs` 记录区间平均每轮耗时；
    note 多报传输条数（client→server / server→client），客户端一栏在 server 形态叫"协议端点"。
  - 汇总表最后一列：TUI 形态 `帧ms`，server 形态 `每轮ms`（无数据打 `-`）。
  - `REAL_BYTES` 改走 `parseSizePoints`（支持 `256K` 这类后缀；此前 `512K` 会被
    `strtoull` 读成 512 字节）。采样点/真实轮次预算两处共用一套尺寸解析。
  - 末尾新增两个入口：`benchResourceTuiLongCtx()` / `benchResourceServerLongCtx()`。
  - 文件头注释补两行模块说明。
- `agent/benchmark/bench_resource.h`：新增 `benchResourceServerLongCtx()` 声明。
- `agent/benchmark/benchmark_main.cpp`：注册 `resource_server_longctx`（`isSubResource = true`，
  与 `resource_tui_longctx` 一样只在按名字指定时运行）。
- `docs/zh-cn/design/benchmark.md`
  - 场景矩阵新增一行 `resource_server_longctx`。
  - 聚合运行说明后补一段：两个长上下文模块不随 `resource` 聚合跑、变量前缀、最后一列含义。
  - 20.1 节补一条：同规格的仅 server 形态与变量前缀。

## 验证
- 构建（Windows Release + LTO）：
  `cmake --build agent/build/windows-release --config Release --target agentxx_benchmark_repo`
  → 成功；`--list` 里出现 `resource_server_longctx`。
- 快速验证（缩小参数，只为确认两条形态都能跑完并出表）：
  - server：`AGENTXX_SRV_CTX_POINTS=1M,2M`, `REAL_BYTES=256K`, `MSG_BYTES=4096`,
    `MODEL_MAX=100000`, `STREAM_CHUNKS=4`, `CHUNK_DELAY_MS=0`
    → `ctx1mb` / `ctx2mb` 两行，`plugins=5/0`，帧数为 0，最后一列 `每轮ms` 有值；
    JSON 里 `mode=server_longctx`、`frames=0`、`frameAvgMs=-1`。
  - TUI：`AGENTXX_TUI_CTX_POINTS=512K`, `REAL_BYTES=128K`，其余同
    → `ctx512kb` 一行，`plugins=5/4`，`帧ms` 有值（0.067 ms）。
  - 两次运行都包含"注入展示历史 + 重新尾窗同步 + 再跑一轮 + 采样"的完整路径。
- `agentxx_test --log-level warn boundaries`：passed=22 failed=0。

## 实测数值（缩小参数，仅作通道正确性参考，不代表五档结果）
- server `ctx1mb`：RSS 31.73 MB，会话库 5.8 MB，内存内容 1.9 MB，活上下文 70,962 token，
  协议端点 103 条/446 KB，传输 64/1291。
- server `ctx2mb`：RSS 33.42 MB，会话库 6.4 MB，内存内容 2.0 MB，活上下文 72,145 token，
  区间每轮 61 ms。
- 与 TUI 形态同参数对照（`ctx512kb`）：TUI 34.48 MB / 帧 0.067 ms，server 未跑该档。
  RSS 差主要来自界面线程与客户端插件（客户端插件数 4）。

## 遗留事项
- 真实 `agentxx server` 子进程无法做大累计内容：展示历史只能经 `Session` 写入，会话库有
  跨进程写租约，线上也没有"注入展示历史"的 wire 消息；用真实轮次到 2 GB 要几十小时。
  因此本模块用同进程创建 + 注入历史，与 `resource_tui_longctx` 保持同一规则。
  若要做真实 server 子进程版本，需要先解决"预置会话库后重启 server 冷加载"这条路
  （写租约要在 seeding 结束后释放，每个采样点重启一次 server）。
- `intervalAvgMs` 在第一个区间会包含首次尾窗同步/启动开销，读数时看后续采样点更准。
