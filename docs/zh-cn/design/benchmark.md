# 性能测试 (agentxx_benchmark)

性能基准程序 `agentxx_benchmark` 除微基准 (字符串/正则/路由/CodeAgent 初始化等) 外,
还包含一组**性能测试** (`resource_*` 模块), 目标是在尽量贴近真实运行的形态下
采集内存/CPU/渲染数据, 并把内存归属拆到模块级别, 供优化前后对比。

- 编译: 顶层 `-DAGENTXX_BUILD_BENCHMARK=ON` (release 脚本默认开启), 产物 `{build}/exec/agentxx_benchmark`
- 报告目录: `{build}/exec/bench/` (可用 `AGENTXX_BENCH_OUTPUT_DIR` 覆盖)
- 每次运行输出两份报告: `bench_<时间戳>.json` (机器对比) 与 `bench_<时间戳>.md` (人工阅读)
- 数据标注: 文档内的实测数据一律标注**日期 + 主仓 commit** (规范见第 0 节);
  主文档只保留最新一批实测 (`2026-12-08 / 587a5bb7`, 第 23 节), 此前各批拆到 `benchmark/`
  目录下的独立文件 (见下表); 原始文件在
  [`resource/benchmark/`](../../../resource/benchmark/README.md)

```bash
# 全部场景 (每个场景由独立子进程执行), 并与上一次报告对比
./agentxx_benchmark resource --baseline exec/bench/bench_20260101_120000.123456.json

# 单个场景 (在当前进程内直接运行)
./agentxx_benchmark resource_real_tui
./agentxx_benchmark --list
```

## 历史实测数据 (benchmark/ 目录)

第 5、8~22 节的实测按批次拆到 `benchmark/` 下的 10 个文件 (见下表)。节号沿用原文档编号:
"第 N 节" 指收录该节的文件。主文档保留采集指标 (第 0~4 节)、相关实现 (第 6 节)、
与测试的分工 (第 7 节) 与最新一批实测 (第 23 节); 每份文件开头写明该批的日期、
主仓 commit 与依赖版本。新一批实测写进主文档, 上一批移到 `benchmark/` 目录并在下表登记一行。

| 文件 | 原节号 | 日期 / 主仓 commit | 内容 |
|---|---|---|---|
| [benchmark/2026-09_memory-volume.md](benchmark/2026-09_memory-volume.md) | 第 8 节 | 2026-09 (commit 未记录) | 一轮内存/体积优化实测: 链接期 ICF、符号裁剪、分配器调整、产物体积与场景 RSS |
| [benchmark/2026-09-26_88fee6e0-linux-windows.md](benchmark/2026-09-26_88fee6e0-linux-windows.md) | 第 5、9、10、11 节 | 2026-09-26 / `88fee6e0` | Linux `resource` 全场景、mimalloc 与 glibc 对照 (Linux + Windows 长上下文)、依赖重写后的每轮分配次数来源分析 |
| [benchmark/2026-09-28_c957b504-windows.md](benchmark/2026-09-28_c957b504-windows.md) | 第 12、13 节 | 2026-09-28 / `c957b504` | 重构后重测 (每轮分配量减半)、巨帧根因与处置 |
| [benchmark/2026-10-07_d6e21470-windows.md](benchmark/2026-10-07_d6e21470-windows.md) | 第 14 节 | 2026-10-07 / `d6e21470` | 界面层与监控改动后的重测 |
| [benchmark/2026-10-11_5062151e-windows.md](benchmark/2026-10-11_5062151e-windows.md) | 第 15 节 | 2026-10-11 / `5062151e` | 功能埋点/通知/接口表改动后的重测 |
| [benchmark/2026-10-12_fc66f870-windows.md](benchmark/2026-10-12_fc66f870-windows.md) | 第 16、17 节 | 2026-10-12 / `fc66f870` | 协程捕获生命周期修复批后重测、逐轮临时内存的成因与优化 |
| [benchmark/2026-10-17_prefix-cache.md](benchmark/2026-10-17_prefix-cache.md) | 第 18 节 | 2026-10-17 (Debug + ASan) | 压缩请求的前缀复用: 模拟前缀缓存与真实 provider 实测 |
| [benchmark/2026-11-26_576f36ce-tui-longctx.md](benchmark/2026-11-26_576f36ce-tui-longctx.md) | 第 19 节 | 2026-11-26 / `576f36ce` | 真实 TUI 长上下文: 100K/200K/1M/2M 累计输入下的常驻内存 |
| [benchmark/2026-11-28_tui-longctx-gb.md](benchmark/2026-11-28_tui-longctx-gb.md) | 第 20 节 | 2026-11-28 ~ 11-30 | 真实 TUI 长上下文 5 档 20M~2G, 含两次复测与 mimalloc 开/关对照 |
| [benchmark/2026-12-05_longctx-7pt.md](benchmark/2026-12-05_longctx-7pt.md) | 第 21、22 节 | 2026-12-05 | 仅 server 形态 5 档; 7 档合并 (100K/200K token 与 20M~2G 内容), 压缩统一在 500K |

## 0. 数据标注规范

本文档里的实测数据要能被复查、也能和以后的数据对比, 因此遵守以下约定
(新增数据一律照此标注):

1. **日期与 commit 成对出现**: 每处数据标注采集日期与产生它的主仓 git commit
   (短哈希 7 位), 写法如 `2026-09-26 / 88fee6e0`; 只写日期不写 commit 的数据
   不作为对比基线;
2. **依赖变了要一起标**: 关键依赖是子模块 (neograph / cxx_utilxx / cxx_utilxx_base /
   cxx_pluginxx), 若与上一次数据之间依赖 commit 变了, 在标注后追加其 commit
   (写法如 `neograph 1522761`), 否则两组数据不可直接比较;
3. **同时标出构建与运行配置**: 平台/编译器/构建类型 (Release/Debug) 以及影响结果的
   开关 (`AGENTXX_ENABLE_MIMALLOC`、`AGENTXX_MIMALLOC_LINK` 等); 开关不同的数据
   分开列, 不要混在同一张表里比较;
4. **原始数据入库**: 值得后续对比的原始文件 (bench 报告 `bench_*.json` / `.md`、
   Windows 侧采样 `*.summary.json` 与 `MIMALLOC_SHOW_STATS` 退出统计、驱动脚本)
   复制到 `resource/benchmark/<日期>_<commit>_<平台或场景>/`, 该目录的 `README.md`
   写同样的标注; 文档引用报告时给出该目录内的路径 (例如
   `resource/benchmark/2026-09-26_88fee6e0_linux-resource/`);
5. **历史数据**: 已有的、未标注 commit 的旧数据保留原样, 但在标注处写明
   "commit 未记录", 并且只作量级参考。

> 每份 bench 报告 (`{exec}/bench/bench_<时间戳>.json`) 自带的 `timestamp` / `build` /
> `host` 只有时间与构建信息, 不含 git commit —— 入库时按第 1、2 条在 `README.md`
> 里补上, 报告文件本身保持原样。

## 1. 场景清单

`resource` 聚合下的六个场景都跑**真实轮次**: 每条用户消息从真实客户端入口送入, agent 走完整
处理与 LLM 请求 (mock LLM, 流式回复) 与 assistant 工具调用循环, 增量经真实传输回客户端,
客户端按各形态真实处理 (TUI 界面线程渲染 / stdio 逐字输出 / FFI 事件回调), 每一步与轮次终态的
上下文统计再回到驱动侧。
驱动与采样全部共用 `bench_resource_ctx.h/.cpp`。

| 模块名 | 形态 | 说明 |
|---|---|---|
| `resource_tui_channel_server` | 同进程 + 真实 TUI | 基准进程内 `TUIClientAgentIO` (FTXUI 界面线程运行) + `LocalHostRuntime` (进程内 Channel) + `CodeAgent`, 与本地 tui 模式一致 |
| `resource_tui_ws_server` | 真实 TUI + server 子进程 | 基准进程内 TUI 客户端 + 真实 `agentxx server` 子进程 (WebSocket), 与远程 tui 模式同一套握手、会话关注与接收循环 |
| `resource_only_server` | 仅 server 子进程 | 只有 `agentxx server` 子进程被测; 基准进程内只作 WS 协议端点 (不启动界面、不加载客户端插件) |
| `resource_stdio_channel_server` | 同进程 stdio 客户端 | 基准进程内 `StdIOClientAgentIO` + 进程内 Channel + `CodeAgent`, 与本地 stdio 模式一致 |
| `resource_stdio_ws_server` | stdio 客户端 + server 子进程 | 基准进程内 stdio 客户端 + 真实 `agentxx server` 子进程 (WebSocket), 与远程 stdio 模式一致 |
| `resource_ffi` | 动态库调用 | 基准进程内 `dlopen(libagentxx_shared)` + C ABI (`input.send` 提交, 事件回调收 `DELTA` / `TURN_END` / `CONTEXT_STATISTICS`) |

WS 形态的 server 子进程是真实程序: 基准进程在临时目录生成 yaml 配置 (`data_dir` / `work_dir` /
permission `pass` / 模型指向本进程的 mock LLM / 插件列表) 后用 `agentxx server --config <yaml>
--host 127.0.0.1 --port <空闲端口> --password <随机凭据>` 启动, 等端口可连后用生成的客户端凭据
握手; 服务端已加载插件数取握手应答 (`WireHelloAck.plugins`) 的条数。基准进程的 stdout 会在
TUI / stdio 形态期间重定向到丢弃设备, 所以 server 子进程在建立客户端之前启动, 输出写到临时
目录的日志文件。基于真实 `agentxx server` 的形态里会话持久化始终开启 (主程序默认配置打开它),
不受 `AGENTXX_CTX_SESSION_STORE` 影响。

已移除的场景: `resource_stdio` / `resource_ffi` (旧版, 含注入历史与调用吞吐等子场景)、
`resource_real_tui`、`resource_server_only`、`resource_real_tui_child` (伪终端驱动)、
`resource_plugin_attrib`、`resource_tui_longctx`、`resource_server_longctx` (旧版, 展示历史注入),
以及更早的 `resource_tui`、`resource_split_cli` / `resource_split_tui`、`code_agent_*` 系列。
后面历史章节里出现的这些名字是当时的记录, 不再对应现有模块。

### 采样点与统一标准

六个场景共用同一套档位与标准 (默认值就是既有约定):

- **活上下文 3 档**: 100K / 200K / 400K token (`Session::contextStats->contextTokens`)
- **累计 token 消耗 5 档**: 20M / 100M / 200M / 1G / 2G token (`contextStats->usage.totalTokens`,
  每次 modelcall 累加, 含压缩与子代理用量)
- **压缩统一在活上下文 500K token 触发** (压缩中间件在模型上限 75% 处触发), 所以默认模型上限 =
  500K × 4/3 = 682,666 token
- **工具循环**: 一条 user 消息启动一段 assistant 工具调用循环, 最多 500 次工具调用; 第 501 步
  返回最终文本回复 (不带工具调用, `finish_reason = stop`), 之后由下一条 user 消息开始下一段循环
- **流式与包大小**: 每条 user 消息 8 KB; 每一步 assistant 输出 4 KB (工具调用 JSON + 思考 90% +
  正文 10%), 切成 12 帧 SSE (帧间隔 18 ms), 约 5,000 tps (每步 1,024 token: 工具调用步 11 个文本帧
  × 18 ms ≈ 5,170 tps, 最终回复步 12 帧 ≈ 4,740 tps)

各档位按目标值升序推进: 活上下文到达即采, 累计消耗到达即采 (同一步可以采多个); 采样点名字
固定为 `ctx100k` / `ctx200k` / `ctx400k` 与 `cum20m` / `cum100m` / `cum200m` / `cum1g` / `cum2g`。
未达标 (步数上限或超时提前结束) 的点会在输出里写明停在哪里。同一条 user 消息内的工具循环里,
活上下文从第 2 步起取 API 返回的 `total_tokens` (含 system 提示词与工具声明), 数值比旧单步轮次
的本地估算高约 9~10K token; 第 1 步仍是会话侧的本地估算。

环境变量统一前缀 `AGENTXX_CTX_`:

| 变量 | 默认 | 说明 |
|---|---|---|
| `POINTS` | `ctx100K,ctx200K,ctx400K,cum20M,cum100M,cum200M,cum1G,cum2G` | 采样点; `ctx` 前缀 = 活上下文 token, `cum` 前缀 = 累计消耗 token; 支持 K / M / G (1024 进制) |
| `MSG_BYTES` | 8192 | 单条用户输入字节数 (前缀 `CTX-PROBE-<序号>: ` + 填充) |
| `COMPACT_AT` | 512000 (500K) | 压缩触发的活上下文 token 数 |
| `MODEL_MAX` | `COMPACT_AT × 4/3` | 模型上下文上限 token |
| `STREAM_CHUNKS` | 12 | 每一步 assistant 输出的 SSE 帧数 |
| `CHUNK_DELAY_MS` | 18 | SSE 帧间隔 (毫秒) |
| `REPLY_BYTES` | 4096 | 每一步 assistant 输出总字节数 (工具调用 + 思考 + 正文) |
| `LOOP_STEPS` | 500 | 一条 user 消息内最多几次工具调用; 0 = 不调用工具, 每一步直接返回文本回复 |
| `PLUGINS` | 1 | 1 = 加载 5 个常用插件 (agent 侧; TUI / stdio 形态同时加载 client 侧), 0 = 不加载 |
| `SESSION_STORE` | 1 | 1 = 开启会话持久化; 只影响进程内形态 (WS 形态的 server 子进程始终开启) |
| `HEAP_BLOCKS` | 0 | 1 = 每个采样点打印本进程堆块按大小分布 (仅 `self` / `client` 侧) |
| `HEAP_COMPACT` | 0 | 1 = 全部采样点跑完后做一次堆收缩并打印归还量 |
| `MAX_STEPS` | 30000 | 步数上限 |
| `STEP_TIMEOUT_MS` | 180000 | 单步超时 (毫秒) |

例如只跑两个小档位做快速验证: `AGENTXX_CTX_POINTS=ctx12K,cum250000` 配
`AGENTXX_CTX_COMPACT_AT=16K` (模型上限 21,845, 压缩阈值 16,384) 与 `AGENTXX_CTX_LOOP_STEPS=3`
(每条 user 消息 3 次工具调用加 1 步最终回复)。

### 采样规则与输出

- 进程内形态 (`*_channel_server` / `ffi`) 只有一条 side: `self`。
- WS 形态两条 side: `client` (基准进程内, 同时含 mock LLM 服务) 与 `server` (server 子进程,
  `pid` 为子进程号); `only_server` 只有 `server`。
- 每个采样点每条 side 记一条结果: RSS / 私有 / 峰值 / 线程 (`sampleProcMemDetailMedian`)、
  CPU 利用率与用户态/内核态 (`cpuEndDetailByWindow`)、模块级内存分解、逻辑内存行、会话库磁盘
  (`__store.session_db`, 由 server 数据目录或进程内 data_dir 扫描)、并列进报告。
- TUI 侧汇总表最后一列是"区间平均帧耗时", 其它侧是"区间平均每步耗时"。
- 跨进程形态下服务端会话对象在子进程里, 无法直接读它的内存统计: `viewCount` / `viewBytes` /
  `llmCount` / `llmBytes` 保持 0 (note 里注明), 内容规模看活上下文 token 与"会话库"列;
  TUI 客户端展示副本 (尾窗条数 / 字节) 记在 note 里。
- `resource` 聚合运行默认把每个场景放到独立子进程执行 (父进程合并报告), 与旧场景相同;
  `AGENTXX_BENCH_NO_ISOLATE=1` 可退回同进程顺序运行。单场景超时优先取
  `AGENTXX_BENCH_CHILD_TIMEOUT_MS` (毫秒), 未设时用场景自带超时 (六个长上下文场景都是 8 小时),
  再没有则 30 分钟; 超时 / 非零退出码 / 未产出报告都计入失败数。子进程报告写到固定文件名
  `report_<场景名>.json`。
- 六档累计消耗跑满 2G 要数小时 (每一步约 1~2 s, 约 8 千步, 十几条 user 消息), 单次会写 GB
  级会话库; 日常验证用 `AGENTXX_CTX_POINTS` 只选小档位。

插件目录按 `AGENTXX_BENCH_PLUGINS_DIR`、可执行文件同目录 `plugins/`、工作目录 `plugins/`
与构建时注入的 exec 目录依次查找; libagentxx 共享库与 agentxx 可执行文件按可执行同目录、
工作目录与同一个注入目录查找 (`AGENTXX_BENCH_EXEC_DIR` 可覆盖注入目录)。找不到时直接
报错, 不再静默改用写死的构建目录。mock LLM (`startMockLlmServer`, `LongReply` 模式) 由
基准进程提供, 按请求 JSON 的 `stream` 与最后一条消息的 `role` / `content` 判定回复内容:
压缩请求返回短摘要; 内容为 `hello` 的预热输入返回短问候; 带 `CTX-PROBE-` 前缀的 user 消息把
本段步序号重置为 1, 步 1..`LOOP_STEPS` 各返回一次工具调用 (在 `agentxx_get_current_datetime`
与 `agentxx_filesystem_list` 之间轮流, 主程序对同一工具 + 相同参数连续调用达到阈值会发起
询问, 基准里没人应答), 之后一步返回最终文本回复; 每一步的 4 KB 输出里扣掉工具调用后按
思考 : 正文 = 9 : 1 填充, 思考放 `reasoning_content`、正文放 `content`, 按 `STREAM_CHUNKS` 切帧。
模型配置打开 `send_thinking`, 思考才会随历史消息回到上下文。

## 2. 采集指标

### 2.1 进程级 (`bench_mem_probe.h`)

| 指标 | 来源 | 说明 |
|---|---|---|
| RSS / 私有 / 匿名 / 文件 / shmem / swap | `/proc/<pid>/status` | 常驻构成 |
| PSS / 私有脏页 / Anonymous | `/proc/<pid>/smaps_rollup` | 私有脏页最接近"真实独占内存" |
| 峰值 RSS / 峰值虚拟内存 | `VmHWM` / `VmPeak` | 优化前后峰值对比 |
| 线程数 / 文件描述符 | `/proc/<pid>/status` + `/proc/<pid>/fd` | 资源泄漏辅助信号 |
| glibc 堆在用/空闲/arena/mmap | `mallinfo2` (**仅自身进程**) | 子进程采样显示 n/a |
| 堆碎片率 | `空闲 / (在用 + 空闲)` | 高碎片 = 可优化点 |
| `malloc_trim(0)` 可回收 | RSS 前后差值 (仅自身进程) | 已 free 但未归还系统的量 |
| CPU 利用率 / 用户态 / 内核态时间 | `/proc/<pid>/stat` | 优化 CPU 用 |

Windows 平台取可获取的部分: 工作集 (RSS) / 私有 (commit) / 峰值 / 句柄数 / 线程数,
以及 2026-11-28 起补齐的**逐区域常驻分解**与**堆分配统计** (见 2.2); PSS 是 Linux 专有
定义 (Windows 没有"按进程分摊共享页"的公开接口), 列为 0。

### 2.2 模块级内存分解 (Linux `smaps` / Windows 逐区域扫描)

按映射归属类别合并, 输出每个模块的 RSS/PSS/私有脏页/映射大小/段数:

| 类别 | 含义 |
|---|---|
| `exe` | 可执行文件自身 (静态链接进主程序的库代码/数据也在其中) |
| `project-lib` | libagentxx / libcxx_utilxx / libcxx_pluginxx |
| `plugin-lib` | 每个插件动态库单独一行 (插件名) |
| `system-lib` | libc/libstdc++/libgcc/ld 等 |
| `heap` | `[heap]` (glibc 主堆) |
| `anon` | 无路径匿名映射 (mmap 区/线程栈/缓冲) |
| `data-file` / `stack` / `vdso` / `shm` | 其他文件映射/栈/虚拟 syscall/共享内存 |

这一层回答"内存被哪些动态库/堆/匿名区占用"; 子进程同样可采集 (权限允许时)。

两个平台的取法不同, 输出结构一致:

- **Linux**: 解析 `/proc/<pid>/smaps`, 直接得到每段的 Rss/Pss/Private_Dirty。
- **Windows** (2026-11-28): `VirtualQueryEx` 枚举已提交区域 (`MEM_IMAGE`/`MEM_MAPPED`/
  `MEM_PRIVATE`), 每个区域再按页调 `QueryWorkingSetEx` 取驻留位 (`Valid`) 与
  "可共享"位 (`Shared`), 聚合成 `rssMB` / `privateDirtyMB`; 区域归属按
  `GetMappedFileNameW` 拿到的映射路径判定 (exe / `/plugins/<目录>/` / `/Windows/` →
  系统库 / 其他文件映射 → 数据文件), 私有区域统一归 `anon`; 线程栈用"后一区域是
  `PAGE_GUARD` 保护页"启发式单独成 `stack` 行 (只是尽力而为: 栈页多数换出时只能
  看到保护页, RSS ≈ 0, 真正的栈内存在 `anon` 里 —— 不影响总额对账)。
  Windows 侧 `privateDirtyMB` 即**专用工作集** (私有且驻留的页), 与任务管理器
  "内存"列同一规则; 各行相加就是整个进程的专用工作集 (README 的内存数据用它)。
- **堆分配统计 (仅 Windows, 只能查自身进程)**: `GetProcessHeaps` + 动态解析的
  `HeapSummary` 汇总出 `HeapStat` (堆个数 / 活对象 `cbAllocated` / 已提交 `cbCommitted` /
  预留 `cbReserved`); 与区域扫描配合可以区分"活对象 / 已释放但未归还的空闲块"。
  注意 Windows 的 CRT 堆**不向系统归还**空闲页 (实测分配 12.8 MB 再释放 90%,
  `cbCommitted` 与私有已提交一字节不变), 所以 RSS 停在历史峰值。

也可以直接调 `sampleModuleBreakdown(pid, topN)` 与 `printKindSummary` / `printModuleBreakdown`
打印; `fillResourceMemDetail` 传 `topN=0` 保留全部行 (显示侧再截断)。

### 2.3 逻辑内存 (`bench_mem_logical.h`)

直接统计各模块**数据结构自身**的字节数 (与 OS 级互为补充):

- `agent.session.view_messages` / `agent.session.llm_messages` / `agent.session.msg_index`
- `agent.middleware.share_store` / `agent.plugins.registry` / `agent.plugins.tool_schema`
- `agent.graph.definition` / `agent.tool_names` / `agent.components.info` / `agent.config`
- `client.tui.messages` / `client.tui.stream_token` / `client.tui.context_snapshot` /
  `client.tui.session_list` / `client.tui.append_components` / `client.tui.pending_inputs`
- `__store.*` (会话库/索引库/全局库的**磁盘**占用, 不计入逻辑合计)

统计方式: 消息按字段长度求和 + 对象开销 (不调用 `toJson().dump()`, 避免统计本身产生
大量临时分配而干扰 RSS 采样)。

### 2.4 分阶段增量 (`MemPhaseTracker`)

每个场景在关键节点采样并记录相对上一步的 RSS/PSS/堆/匿名增量与耗时, 用于回答
"哪一步占用多少内存"。例如真实 TUI 场景:

```
process_base → agent_constructed → tui_started → agent_init_done
  → warmup_turn_done → ctx100k → ctx200k → ...
```

WS 形态两侧各自记: `client` 侧从 `process_base` 到 `tui_started` / `client_ready`,
`server` 侧从 `listening` 起, 采样点标记同名 (如 `ctx100k`, 附累计消耗与压缩次数)。

### 2.5 渲染性能 (真实 TUI)

- 帧数 / 平均帧耗时 / 最大帧耗时 (组件树构建耗时, 见 `TUIClientAgentIO::frameStats()`)
- 渲染输出字节: 同进程场景经 stdout 捕获文件统计; 子进程场景统计 PTY 读走字节
- 传输消息条数: 计数传输代理统计 client→server / server→client 条数, 用于确认
  "客户端确实参与了同步/流式接收"

帧统计由 libagentxx 的全局标记 `AgentConfigStatic::enableBenchmark` 控制, 默认关闭:

- 关闭时 (正常使用): 渲染每帧只做一次无等待原子读判断, 不读时钟、不累加计数,
  `frameStats()` 恒为 0
- 打开时: 每帧记录组件树构建耗时 (帧数/累计/最大)
- 基准程序在 `main()` 启动时打开该标记, 子进程场景 (每个场景独立进程) 同样生效;
  `agentxx` / `agentxx_test` 不打开, 保持正常运行时的开销

## 3. 报告与对比

- JSON: `results` 为微基准结果, `resource` 为资源采样结果, 每项含 `mem` / `cpu` / `modules` / `logical` / `phases`, 由 `utilxx_base::Json` 生成, 非有限浮点写成 `null`
- Markdown: 运行环境 → 总览 → 分阶段 → 模块分解 → 逻辑内存 → 与基线对比 (`--baseline`)
- 控制台: 每个采样点一行 + 分阶段表 + 结束时"资源对比总览"与基线差值/模块级差异

对比用法:

```bash
# 优化前
./agentxx_benchmark resource
# 优化后再跑, 并以上一次报告为基线 → 报告与控制台给出 ΔRSS/ΔPSS/Δ堆 与模块级差异
./agentxx_benchmark resource --baseline exec/bench/bench_<优化前>.json

# 基线也可以取仓库里留存的历史报告 (不依赖构建目录)
./agentxx_benchmark resource --baseline \
    resource/benchmark/2026-09-26_88fee6e0_linux-resource/bench_20260926_023051.685359718.json
```

留存的历史报告目录见 [resource/benchmark/README.md](../../../resource/benchmark/README.md)。

实测重复运行的稳定性: 进程内生场景 ΔRSS 在 ±0.3MB 内; 真实两进程 (WS 轮次驱动
200K token 上下文) 的波动几乎全部落在 `[heap]` 列 (±1MB), 这也是后续优化的重点。
(2026-09-26 / 88fee6e0 复查: Linux 侧本轮每个变体只跑一次聚合; Windows 长上下文场景
重复 3 次时提交量稳定在 ±3%, 而专用工作集/工作集随分配器归还时机有 ±20~30% 波动,
对照数值时应以提交量为主, 见 [10.2 与 11 节](benchmark/2026-09-26_88fee6e0-linux-windows.md)。)

跨批对比还要多一层: 同一台机器、同一套脚本下, 进程内生场景 (cli/tui/plugin_attrib)
批间差 ≤0.4 MB, 是可靠的判据; 而真实轮次与真实 server 场景的批间波动可达 ±3~5 MB
(RSS) 与 ±20% (每轮耗时) —— 因此**不要只看相邻两批**, 至少取三批 (看是否回到更早
那一批的水平), 判读方法见[第 15.4 节](benchmark/2026-10-11_5062151e-windows.md)。

## 4. 已知限制与统计方式

- `mallinfo2` / `malloc_trim` 只能作用于**自身进程**: server 子进程的堆列显示 `n/a`。
- server 子进程只能取 OS 级指标 (模块分解可用); 逻辑内存只对进程内对象可统计, 跨进程形态
  的 agent 会话行不采 (只扫会话库磁盘占用), 客户端侧可扫 TUI 状态行。
- 帧耗时只统计组件树构建 (`Renderer` lambda) 耗时, 不含 FTXUI 布局绘制与终端写出;
  终端写出量用"渲染输出字节"近似。
- 帧统计仅在 `AgentConfigStatic::enableBenchmark` 打开时采集 (基准程序启动时打开);
  正常运行时 TUI 无统计代码执行。
- 场景耗时基准 (本机 12 核 release, 聚合运行): 全部场景约 1~3 分钟
  (2026-09-26 / 88fee6e0 复查: 系统分配器构建约 2.7 分钟, mimalloc 构建约 5 分钟)

## 6. 相关实现

| 文件 | 内容 |
|---|---|
| `bench_resource.cpp` | 场景清单与聚合运行 (子进程隔离/合并) |
| `bench_resource_ctx.h` / `bench_resource_ctx.cpp` | 长上下文基准公共部分: 档位与选项 (`AGENTXX_CTX_*`)、客户端观测代理 (`WireTurnResult` / `WireContextStats` / `WireDelta`)、形态接口 `CtxShape`、驱动 `CtxDriver` (逐步驱动/采样/汇总)、stdout 捕获 |
| `bench_resource_ctx_local.cpp` | 进程内三个形态 (`tui_channel_server` / `stdio_channel_server` / `ffi`) |
| `bench_resource_ctx_ws.cpp` | 跨进程三个形态 (`tui_ws_server` / `stdio_ws_server` / `only_server`): server 子进程、WS 客户端 |
| `bench_resource_util.h` | 内存/CPU 采集入口、子进程与 PTY、mock LLM 服务、插件/可执行文件探测、token 计算 |
| `bench_mem_probe.h` | 进程内存细项、模块分解 (Linux smaps / Windows 区域扫描 + 堆分配统计)、阶段追踪、CPU 细项 |
| `bench_mem_logical.h` | 逻辑内存统计 (agent/TUI/持久化文件) |
| `bench_util.h` | 结果结构与控制台打印、微基准计时循环 |
| `bench_report.h` / `bench_report.cpp` | `BenchReporter`：JSON / Markdown 报告、基线对比、子进程报告合并 |

## 7. 与测试的分工

- `agentxx_test memgrowth` (`agent/test/core/test_memgrowth.cpp`): 内存增长/泄漏回归
  (多轮对话逐轮采样), 用于 CI 式快速验证;
- `agentxx_benchmark resource_*`: 性能与内存归属分析, 用于优化前后对比与容量评估。

## 23. 仅 server 形态 7 档的内存构成拆分 (Windows release, 2026-12-08 / 587a5bb7)

[第 22 节](benchmark/2026-12-05_longctx-7pt.md) 给出了 7 档的 RSS 与峰值, 但"堆活对象 11.6 MB 里到底是什么"只按类别给了上界。本节把
堆活对象按**块大小**拆开 (Windows `HeapWalk` 逐堆遍历), 并对"测量动作本身的内存"和
"堆能不能还给系统"做了实测。原始报告见
[resource/benchmark/2026-12-08_587a5bb7_windows-server-longctx-7pt](/resource/benchmark/2026-12-08_587a5bb7_windows-server-longctx-7pt/README.md)。

运行条件: Windows Release + LTO (`AGENTXX_ENABLE_MIMALLOC=OFF`), 默认参数 (7 个采样点、单条 8 KB、
真实轮次先累积 2 MB、压缩触发点 500K token、会话库开、5 个 agent 插件), 244 轮 / 502.6 s,
运行前整机 CPU 10.6%、内存已用 25.2 GB。单轮一次, 未在空闲机器上复测。

### 23.1 新增的两个可选探针

(本节里的开关名是改造前的写法, 现在对应 `AGENTXX_CTX_HEAP_BLOCKS` 与 `AGENTXX_CTX_HEAP_COMPACT`。)

基准程序新增两项开关 (默认关, 不影响其它基准的读数):

- `AGENTXX_SRV_CONTEXT_HEAP_BLOCKS=1` (`AGENTXX_TUI_CONTEXT_HEAP_BLOCKS` 同义): 每个采样点用
  `HeapWalk` 遍历本进程所有堆, 按块大小分 8 档统计忙碌块, 并给出最大的 8 个块;
  同时打印"采样动作本身 (读快照 + 逻辑内存统计) 增加的堆活对象"。
- `AGENTXX_SRV_CONTEXT_HEAP_COMPACT=1`: 全部采样点跑完后做一次堆收缩
  (Windows `HeapCompact`, Linux `malloc_trim`), 打印归还量与收缩后的堆数据。
  只放在最后, 避免改变前面各点的读数。

另外修正了一处**测量偏差**: 采样取上下文大小时原来调 `Session::llmMessagesJson()` (整段数组 DOM)
再 `dump().size()`, 而上下文文本形态与它逐字节一致。改成文本形态后, 测量不再在采样点留下
一份与上下文等大的 DOM。

### 23.2 结果 (7 档)

| 采样点 | 活上下文 | 会话数据 | 堆活对象 | 堆已提交 | 堆预留 | RSS | 峰值 RSS |
|---|---|---|---|---|---|---|---|
| ctx100k | 102,910 | 0.88 | 7.51 | 14.77 | 17.95 | 31.41 | 32.20 |
| ctx200k | 206,639 | 1.78 | 11.30 | 22.50 | 33.77 | 38.70 | 39.47 |
| ctx20mb | 23,525 | 2.71 | 14.25 | 37.45 | 68.13 | 47.40 | 70.29 |
| ctx100mb | 25,732 | 2.71 | 14.29 | 37.45 | 68.13 | 48.18 | 70.29 |
| ctx200mb | 27,939 | 2.71 | 14.35 | 37.45 | 68.13 | 47.04 | 70.29 |
| ctx1gb | 30,146 | 2.71 | 14.45 | 37.99 | 68.13 | 48.88 | 70.29 |
| ctx2gb | 32,353 | 2.71 | 14.44 | 39.35 | 68.13 | 52.24 | 70.29 |

(单位 MB; 会话数据 = 展示窗口 + LLM 上下文 + 消息索引, 即逻辑内存里与内容相关的三项)

常驻构成 (逐区域扫描, MB):

| 采样点 | exe | 项目库 | 插件 | 系统 DLL | 私有匿名 | shm | 合计 RSS |
|---|---|---|---|---|---|---|---|
| ctx100k | 7.33 | 0.51 | 2.29 | 8.90 | 12.07 | 0.25 | 31.41 |
| ctx200k | 7.34 | 0.51 | 2.29 | 8.90 | 19.38 | 0.25 | 38.70 |
| ctx20mb | 7.92 | 0.51 | 2.32 | 8.90 | 27.43 | 0.25 | 47.40 |
| ctx2gb | 7.92 | 0.51 | 2.32 | 8.98 | 32.20 | 0.25 | 52.24 |

- **代码页 19.7 MB 与内容无关**, 占 2 GB 档 RSS 的 38%; exe 从 7.33 涨到 7.92 是压缩与子代理
  首次走到那里 (代码页按需驻留), 与数据量无关。
- **私有匿名的增量才是数据相关的部分**: 100K → 200K 涨 7.31 MB (会话数据只涨 0.90 MB),
  200K → 20 MB 档 (压缩轮) 再涨 8.05 MB, 之后 5 档在 −1.2~+4.8 MB 之间波动。
- **读数里有一部分是基准程序自己**: 完整请求体缓冲 (2.68 MB; 请求在本进程的 mock 服务端接收,
  接收端缓冲也在本进程内) 与协议端点 (客户端侧实现, 消息副本 0.85 MB) 合计约 3.5 MB。
  真实 server 的接收端在服务商侧, 也没有客户端副本; 看线上常驻时这两项要扣掉。

### 23.3 堆活对象按块大小拆分

2 GB 档 (堆活对象 14.26 MB / 27,611 块):

| 块大小 | 块数 | 字节 (MB) | 主要内容 |
|---|---|---|---|
| ≤ 63 B | 10,570 | 0.31 | 小对象、短字符串 |
| 64 ~ 255 B | 14,583 | 2.26 | 每条消息的 `ViewMessage` 结构体、id、map 节点、`WireDelta` |
| 256 B ~ 1 KB | 1,218 | 0.51 | 短文本、索引项 |
| 1 ~ 4 KB | 191 | 0.37 | SQLite 页 (4 KB 页) |
| **4 ~ 16 KB** | **998** | **6.10** | 8 KB 消息文本的副本、SQLite 页缓存 |
| 16 ~ 64 KB | 44 | 0.99 | 网络缓冲、批量写入 |
| 64 ~ 256 KB | 5 | 0.43 | 请求/响应缓冲 |
| 256 KB ~ 1 MB | 1 | 0.61 | 请求体缓冲 (压缩轮的副产物) |
| ≥ 1 MB | 1 | 2.68 | 完整请求体缓冲 (512K token 的请求) |

- **4~16 KB 档是最大的一块 (6.10 MB)**: 同一批 8 KB 消息在进程里存在多份 —— 展示窗口
  303 条 2.59 MB、协议端点 (客户端副本) 103 条 0.85 MB、`SessionRuntime` 的重放缓冲
  收下全部 244 轮的增量 (用户消息每条 8 KB, 据此推算约 2 MB; 单条 op ≤ 64 KB 才入缓冲),
  再加 SQLite 页缓存。后两项是按代码与条数推算, 没有单独的统计行。
- **大块只在压缩之后出现**: 最大块随请求体大小变化 —— 100K 档 0.53 MB、200K 档 0.79 MB、
  压缩轮之后 2.68 MB 并一直保留。请求体 = 完整上下文 (512K token 约 2 MB 正文), 缓冲涨上去
  之后不缩。
- 最小两档 (≤ 255 B 共 25,153 块 / 2.57 MB) 与消息条数一一对应, 是每条消息的结构体与索引开销,
  不是可以随手去掉的碎片。

### 23.4 随上下文增长的部分 (token 两档)

| 采样点 | LLM 上下文文本 | 展示窗口 | 会话数据 | 堆活对象 | 减会话数据 |
|---|---|---|---|---|---|
| ctx100k | 0.41 MB / 93 条 | 0.45 MB / 138 条 | 0.88 | 7.51 | 6.63 |
| ctx200k | 0.83 MB / 187 条 | 0.93 MB / 279 条 | 1.78 | 11.30 | 9.52 |

活上下文多 100K token (正文约 0.4 MB), 堆活对象多 3.79 MB, 约是正文的 9 倍。这部分不在
`messages_` 里, 而在"同一份上下文的其它副本"上: 上下文文本镜像 (`llmMessagesJsonTextCache_`,
每轮写入磁盘用)、DOM 镜像 (测量或插件查询后建立)、每轮完整请求体与其缓冲、mock 服务端解析
请求时的副本。已提交堆与预留同步上涨 (14.8 → 22.5 / 17.9 → 33.8 MB), 其中约 11 MB 是已释放
但没还给系统的空闲页。

### 23.5 压缩轮与堆收缩

- 压缩在 20 MB 档那一段发生一次 (区间峰值活上下文 511,140 token = 512,000 触发点):
  已提交 22.5 → 37.5 MB、预留 33.8 → 68.1 MB、RSS 38.7 → 47.4 MB, 峰值 70.29 MB。
  此后 100 MB~2 GB 各档都没有超过这个高度, 也没有回落。
- 压缩完成时, 同一条调用路径上同时存在: `messages_` (约 2 MB)、`reqMsgs` 副本 (约 2 MB)、
  `neograph` DOM、深拷贝出的 `utilxx_base::Json`、子代理自己的消息副本与请求体。
  峰值就来自这里 (见 [summarization.cpp](../../../agent/lib/src/middlewares/summarization.cpp)
  的 `auto reqMsgs = messages;` 与随后的两次 JSON 转换)。
- **`HeapCompact` 实测归还 0.00 MB** (RSS 52.24 → 52.22, 空闲块 47.64 → 47.63 MB):
  Windows 堆把已释放的页留在工作集里, 由系统在内存压力下回收, 应用主动压缩没有收益。
  Linux 上 `malloc_trim` 仍有效, 基准保留该采样。

### 23.6 测量本身的影响 (对照)

同样只跑 token 两档, 采样改为读上下文文本字节 (不构造 DOM):

| 采样点 | 指标 | 原测量 | 改文本 | 差 |
|---|---|---|---|---|
| ctx100k | 堆活对象 | 7.51 | 7.09 | −0.42 |
| ctx100k | RSS | 31.41 | 30.32 | −1.09 |
| ctx200k | 堆活对象 | 11.30 | 10.48 | −0.82 |
| ctx200k | RSS | 38.70 | 36.21 | −2.49 |

"采样动作增加的堆活对象"从 +0.41 / +0.42 MB 变成 +0.00 / +0.00 MB, 与上表的差一致: 这份 DOM
镜像在 100K token 时约 0.4 MB、200K 时约 0.8 MB, 按比例 512K 时约 2 MB。它在真实服务里只在
插件查上下文或界面打开上下文面板时才会建立, 并缓存到下次消息变更。

### 23.7 可以降低的地方 (按收益与风险排序)

| # | 位置 | 现状 | 改法 | 预估收益 | 风险 |
|---|---|---|---|---|---|
| 1 | `Session::llmMessagesJsonCache_` (`agent/lib/src/agent/context.cpp:754`)、`plugin_manager_runtime.cpp:947`、`WireGetContext` (`session_endpoint.cpp` 的 `handleGetContext`) | 插件查上下文、界面打开上下文面板后, 整段 DOM 一直缓存到下次消息变更 | 插件接口改用 `llmMessagesJsonText()` (逐字节一致); 上下文面板只按请求的 tail 构造并且不长期缓存 | 100K/200K/512K token 时少 0.4 / 0.8 / ~2 MB | 低 |
| 2 | `middlewares/summarization.cpp:541` | 压缩时先把整份消息复制成 `reqMsgs`, 再转 neograph DOM, 再深拷贝成 `utilxx_base::Json` | 从 `messages_` 逐条 append 到目标数组, 末尾追加压缩指令; 去掉副本与中间 DOM | 压缩轮峰值少 4~5 MB, 预留同步下降 | 中 (要保证 JSON 逐字节一致, 否则上游前缀缓存失效) |
| 3 | `SessionRuntime::deltaBuffer_` (`host_endpoint.h`) | 只按条数 (4096) 限, 单条 op ≤ 64 KB; 本场景保留约 2 MB | 不改 (字节上限已记入 roadmap PRO-13, 本次实测作为何时要做的参考) | — | — |
| 4 | `Session::viewWindow_` (`session_store.h` 的 `view_window_messages`, 默认 400 条) | 按条数限: 8 KB/条时 2.6 MB, 工具输出 100 KB/条时可到几十 MB | 增加字节上限, 与条数取先到者 | 大消息会话的常驻可控 | 低 |
| 5 | SQLite 页缓存 (`agent/lib/src/util/sqlite.cpp:59`) + `kMaxOpenSessionDbs = 32` | 默认 2 MB/连接, 32 个会话同时打开最多约 64 MB | 服务器形态把 `PRAGMA cache_size` 设小 (如 −512) 或降低并发连接数 | 多会话服务器每会话省约 1.5 MB | 低 (只影响回读速度) |
| 6 | 请求体缓冲 | 完整请求体 (512K token 约 2 MB) 一次拼成字符串, 缓冲涨上去不缩 | 发送完成后对超阈值 (如 256 KB) 的缓冲做 shrink | 稳态少 0.6~3 MB (其中一部分是基准里的 mock 服务端) | 低 |

代码页 19.7 MB (exe 7.92 + 系统 DLL 8.98 + 插件 2.32 + 项目库 0.51) 与内容无关, 想再压只能减小
静态链接体积 (例如改用动态库形态), 优先级最低。

### 23.8 结论

1. **常驻不由会话数据决定**: 2 GB 内容、2.14 GB 会话库时, 会话数据只有 2.71 MB (展示窗口 2.59 MB / 303 条),
   而堆活对象 14.44 MB、RSS 52.24 MB。内容相关的增量 < 20%。
2. **常驻的三块固定成分**: 代码页 19.7 MB、运行期对象约 6.6~9.5 MB (随活上下文变大, 主要是同一份
   上下文的文本镜像/请求体/服务端解析副本)、堆里已释放未归还的空闲页约 23 MB (已提交减活对象)。
3. **同一份消息在内存里有多份**: 展示窗口、协议端点副本、重放缓冲各一份 8 KB 文本 (前两项实测
   2.59 / 0.85 MB, 重放缓冲按条数推算约 2 MB), 2 GB 档合计约 5.4 MB, 占堆活对象的三分之一以上。
4. **峰值只由压缩轮决定**: 70.29 MB, 之后不回落; `HeapCompact` 归还 0.00 MB, Windows 上做堆收缩没有收益。
5. **可降低的部分**: 先做 1/5 (低风险, 合计约 2~4 MB 常驻与多会话额度), 峰值靠 2 (4~5 MB),
   4/6 用来给大消息会话设上限; 不要指望动会话数据结构能降常驻。
