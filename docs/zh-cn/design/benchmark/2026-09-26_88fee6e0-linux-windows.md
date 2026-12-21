# 2026-09-26 / 88fee6e0 实测: Linux 资源基准与 Windows 长上下文

> 原 [benchmark.md](../benchmark.md) 第 5、9~11 节; 节号沿用原文档编号, 场景、采集指标与数据标注规范见主文档。

## 5. 实测结果示例 (本机 12 核 / release / 聚合运行, 2026-09-26 / 88fee6e0 重测)

> 本节数据为 **2026-09-26 重新实测**: 主仓 commit `88fee6e0`, neograph `1522761`
> (依赖重写后); 环境: WSL Ubuntu 22.04, 12 核 / GCC 16.1.0 / Release, 聚合运行。
> 当次完整报告 (glibc 构建) 存于
> `resource/benchmark/2026-09-26_88fee6e0_linux-resource/bench_20260926_023051.*`;
> 与依赖更新前数值的差异见第 11 节。

内存归属 (RSS, MB):

| 场景 | 采样点 | RSS | PSS | 匿名 | 堆在用 | 堆空闲(碎片) | 可回收 |
|---|---|---|---|---|---|---|---|
| cli (同进程) | startup | 26.68 | 22.12 | 5.70 | 1.30 | 3.93 (75%) | - |
| cli (同进程) | ctx200k | 31.30 | 26.76 | 10.32 | 3.55 | 6.88 (66%) | 3.10 |
| tui (同进程, headless) | ctx200k | 31.70 | 26.99 | 10.42 | 4.16 | 6.17 (60%) | 2.05 |
| split_cli (真实 server) | startup | 24.12 | 14.84 | 2.29 | n/a | n/a | - |
| split_cli (真实 server) | ctx200k | 36.90 | 28.13 | 12.20 | n/a | n/a | - |
| split_cli (真实 client) | ctx200k | 18.12 | 8.96 | 1.88 | n/a | n/a | - |
| real_tui (真实 TUI) | ctx200k | 34.72 | 30.16 | 11.27 | 4.81 | 6.43 (57%) | 1.98 |
| server_only (真实 server) | 空载 | 20.50 | 17.42 | 2.00 | n/a | n/a | - |
| server_only (真实 server) | 235 轮 / 200K token | 41.26 | 38.33 | 15.91 | n/a | n/a | - |
| real_tui_child (真实 TUI 客户端) | 235 轮 | 26.74 | 15.49 | 4.31 | n/a | n/a | - |

模块级归属 (真实 TUI 场景 200K 上下文, 前 10 项):

| 类别 | 模块 | RSS | PSS | 私脏 |
|---|---|---|---|---|
| exe | agentxx_benchmark (静态链接 libagentxx/client/ftxui) | 14.78 | 12.49 | 0.23 |
| anon | `[anon]` (mmap 区/线程栈/缓冲) | 7.48 | 7.48 | 7.48 |
| plugin-lib | agentxx_filesystem | 2.74 | 2.74 | 0.46 |
| heap | `[heap]` | 2.40 | 2.40 | 2.40 |
| plugin-lib | agentxx_websearch | 2.12 | 2.12 | 0.49 |
| system-lib | libstdc++.so.6 | 2.06 | 0.88 | 0.07 |
| system-lib | libc.so.6 | 1.68 | 0.08 | 0.02 |
| plugin-lib | agentxx_execute_command | 0.94 | 0.94 | 0.04 |
| plugin-lib | agentxx_system | 0.49 | 0.48 | 0.01 |
| plugin-lib | agentxx_planning | 0.42 | 0.42 | 0.01 |

插件边际成本 (`resource_plugin_attrib`, 逐个加载):

| 插件 | 边际 ΔRSS | ΔPSS | Δ堆 |
|---|---|---|---|
| agentxx_filesystem | +4.12 | +4.02 | +0.13 |
| agentxx_websearch | +2.12 | +2.16 | +0.02 |
| agentxx_execute_command | +1.00 | +1.00 | +0.05 |
| agentxx_system | +0.62 | +0.53 | +0.02 |
| agentxx_planning | +0.50 | +0.46 | +0.04 |
| 全部卸载后回收 | -6.44 | - | - |

可直接用于优化的结论:

1. **可执行文件段是最大单项, 但几乎不含私有脏页**: exe RSS 14.78MB (未加载任何插件
   的基线进程仅 11.12MB), 私脏只有 0.23MB —— 这一项主要是代码/只读页的映射,
   压缩它的收益在"减少映射与文件页" (减小体积、延迟初始化、避免启动即触碰),
   而不是"减少独占内存"; 真正独占的是 `[anon]` 7.48MB (私脏 7.48) +
   `[heap]` 2.40MB + 各插件库私脏。
2. **glibc 堆碎片仍然高**: 场景内堆空闲 6.43MB (占该进程堆 57%), `malloc_trim`
   可回收 1.98MB —— 优化方向仍是按大小类缓存/对象池复用长生命周期缓冲、
   避免反复"增长-释放"造成的 arena 空洞 (第 11 节给出了当前每轮分配次数的来源分析)。
3. **插件成本可量化**: 5 个常用插件合计 +8.36MB (其中 filesystem 4.12MB /
   websearch 2.12MB 是主要来源), 卸载后可回收 6.44MB; 插件内静态依赖 (curl/正则等)
   与工具 schema 是主要构成, 可按需加载 (lazy load) 降低常驻。
4. **客户端内存与服务端上下文解耦**: 真实两进程下服务端 200K 上下文时 RSS 36.90MB,
   客户端只有 18.12MB; headless TUI 客户端在 100K 上下文时
   `client.tui.messages` = 231,881 字节 / 468 条 —— 长会话场景建议按客户端类型
   启用尾窗同步 (Hello 的 `historyTail`), 与本地模式的策略保持一致; 服务端自己的展示历史
   内存窗口由 `session.view_window_messages` (默认 400, 0 = 全部常驻) 控制 —— 两者是独立的量,
   前者决定客户端拿到多少条, 后者决定 agent 进程自身留多少条。

## 9. 内存分配器 mimalloc 实测 (2026-09-26 / 88fee6e0 重测)

构建开关与接入范围见 `docs/zh-cn/design/index.md` "内存占用与分配器调整"
(`AGENTXX_ENABLE_MIMALLOC` —— **默认关闭**, 依据是第 10 节 Windows 侧的
长上下文实测, 2026-09-28 重测见[第 12 节](2026-09-28_c957b504-windows.md); `AGENTXX_MIMALLOC_LINK`, 默认 STATIC)。
对比对象是**调优后的 glibc** (即[第 8 节](2026-09_memory-volume.md)的产物: `M_ARENA_MAX=1` + 轮末
`malloc_trim(0)`), 因此本节的差值是两个都已针对常驻内存优化过的分配器之间的差值,
不是 mimalloc 与"未调优 glibc"的差值。

> 本节数据为 **2026-09-26 重新实测**: 主仓 commit `88fee6e0`, neograph `1522761`;
> 两侧在**同一构建目录**内只切换 `AGENTXX_ENABLE_MIMALLOC` (mimalloc 为 STATIC 链接,
> 版本 3.5.3); 环境: WSL Ubuntu 22.04 / 12 核 / GCC 16.1.0 / Release, 聚合运行。
> 两次完整报告存于 `resource/benchmark/2026-09-26_88fee6e0_linux-resource/`:
> `bench_20260926_023051.*` (glibc) 与 `bench_20260926_024639.*` (mimalloc)。

RSS (Release, 同机同场景, 单位 MB):

| 场景 | 采样点 | glibc (基线) | mimalloc (STATIC) | ΔRSS |
|---|---|---|---|---|
| cli (同进程) | startup | 26.68 | 30.62 | +3.94 |
| cli (同进程) | ctx100k | 28.80 | 33.00 | +4.20 |
| cli (同进程) | ctx200k | 31.30 | 36.62 | +5.32 |
| split_cli (真实 server) | startup | 24.12 | 25.62 | +1.50 |
| split_cli (真实 server) | ctx100k | 34.11 | 46.65 | +12.54 |
| split_cli (真实 server) | ctx200k | 36.90 | 72.25 | +35.35 |
| split_cli (真实 client) | ctx200k | 18.12 | 19.38 | +1.26 |
| server_only (真实 server) | 235 轮 / 200K token | 41.26 | 71.91 | +30.65 |

CPU 与耗时 (真实 server 进程, `split_cli` 场景 235 轮 WebSocket 会话, 200K 上下文):

| 指标 | glibc (基线) | mimalloc (STATIC) | 变化 |
|---|---|---|---|
| user | 4360 ms | 3270 ms | -25% |
| sys | 1580 ms | 510 ms | -68% |
| wall | 5794 ms | 3852 ms | -34% |

同批 `server_only` 235 轮场景方向一致 (user 4600 → 4270 ms, sys 1410 → 580 ms,
wall 6288 → 4737 ms)。

统计方式说明与结论:

- mimalloc 侧的 `堆在用` / `堆空闲` / `可回收` 恒为 0 (这些指标读的是
  glibc `mallinfo2`), 内存都在 mimalloc 自己的页管理中; 模块分解里表现为
  `[heap]` 归零、`[anon]` 上升 (mimalloc 的段都是匿名映射)
- mimalloc 的常驻内存更高, 且**随上下文/轮次放大**: 同进程 cli 场景 +4~5 MB,
  真实 server 场景 200K 上下文时 +35.35 MB (上一轮实测 +6.57 MB) —— 空闲页保留在
  各线程堆的页队列里 (清空延迟默认 1s), 而 glibc 侧在轮末被 `malloc_trim(0)` 主动归还;
  每轮分配次数越多, 被"上一轮峰值"钉住的量越大 (第 11 节)
- 系统态时间的下降主要来自不再有 glibc arena 的 mmap/munmap 与轮末 trim 抖动
- **THP 必须关闭**: 上游 Linux 默认 `MI_ALLOW_THP=FULL`, 该模式下 mimalloc 以
  2 MB 大页为单位保留内存、释放小对象后不拆页, 同一场景 RSS 从 ~19.6 MB 涨到
  ~37.4 MB (匿名页); 本项目构建时固定 `-DMI_ALLOW_THP=OFF`
- 清空延迟调参 (Windows 侧实测, 见 10.4): `PURGE_DELAY=0` +
  `PAGE_COMMIT_ON_DEMAND=1` 把 100K 组的提交量从 224.4 降到 43.8 MB; Linux 侧本轮
  未重测该组合 (上一轮实测回落 ~1 MB, 同时 CPU 略升)
- 结论: 用 `AGENTXX_ENABLE_MIMALLOC` 切换两类分配器, 需要常驻内存取 glibc 组合
  (OFF), 需要 CPU/延迟与长跑抗碎片取 mimalloc (ON)。CPU 收益在 Linux 真实
  server 场景为 user −25% / sys −68% (wall −34%), Windows 长上下文场景为
  user −12% / sys −26% (总 CPU −19%), 而常驻内存代价在两平台都随会话长度放大
  (Linux +35 MB / Windows +200 MB 量级, 见第 10 节), 故默认值保持关闭

## 10. 长上下文内存: mimalloc 开关对照 (Windows release, 2026-09-26 / 88fee6e0 重测)

第 9 节量级在几 MB, 只覆盖 Linux 侧的短/中上下文场景。本节针对更贴近日常使用的
"长上下文 + 每轮大量临时缓冲"形态 (每轮都要把整段上下文序列化给 LLM、渲染一遍、
写入会话库): **同一份源码、同一个构建目录, 只切换 `AGENTXX_ENABLE_MIMALLOC`**,
配置 (无插件 + 单个 mock 模型) 与驱动脚本完全相同, 因此差值是分配器本身的差异。

> 本节数据为 **2026-09-26 重新实测**: 主仓 commit `88fee6e0`, neograph `1522761`;
> 环境: Windows release / VS18 (MSVC) / AMD Ryzen 5 5600G (6C12T) / 52 GB;
> 负载与采样说明见 §10.5; 原始采样 (每配置的 `*.summary.json` 与
> `MIMALLOC_SHOW_STATS` 统计) 存于 `resource/benchmark/2026-09-26_88fee6e0_windows-longctx/`。
> 与 2026-09-25 上一轮实测 (commit 未记录, neograph 为 `11764c5`, 即依赖重写前) 的差异见第 11 节。
> **2026-09-28 重测见[第 12 节](2026-09-28_c957b504-windows.md)**: 同样条件下 mimalloc 提交量 224.4 → 112.6 MB、
> 系统分配器 24.1 → 17.9 MB (100K 组), 本节的方向性结论不变。

四组对照:

| 组 | 说明 |
|---|---|
| 旧版 9/17 | `agent/build/output/agentxx-0.3.0-windows-x64.zip` 内的 `agentxx_cli.exe` (当时的产物名, 系统分配器 + 旧代码), 作为"上一个版本"基准 |
| mimalloc 默认 | 当前代码 + `AGENTXX_ENABLE_MIMALLOC=ON` (当时 Windows release 脚本默认 `MIMALLOC_LINK=SHARED`) |
| mimalloc 调参 | 当前代码 + mimalloc + 运行期 `MIMALLOC_PURGE_DELAY=0` + `MIMALLOC_PAGE_COMMIT_ON_DEMAND=1` |
| no-mimalloc | 当前代码 + `-DAGENTXX_ENABLE_MIMALLOC=OFF` (系统分配器; 与"mimalloc 默认"只差这一个开关) |

统计方式与负载:

- 专用工作集 = 任务管理器"内存"列 (`Working Set - Private`); WS = 工作集;
  提交 = 私有字节; 单位 MB
- 负载: `agentxx stdio` + 本地 mock LLM (SSE 立即返回, 无 toolcall); 50 条 8KB
  用户消息 ≈ 100K token 上下文, 100 条 ≈ 200K token; 另加"5 条 × 80KB"作为
  "同样上下文、更少轮次"的对照
- 每轮都要把整段上下文 (含历史) 重新序列化并发给 LLM, 是该负载 CPU 与临时缓冲的主要
  来源之一 (分配次数的分档来源分析与 2026-09-26 的更正见第 11 节)

### 10.1 启动与空闲 (无插件, 2026-09-26 / 88fee6e0 重测)

| 场景 | 旧版 9/17 (0.3.0) | mimalloc 默认 | no-mimalloc (同代码) |
|---|---|---|---|
| server 启动峰值: 峰值提交 / 峰值虚拟内存 | 2.86 / 4.12 GB | 13.77 / 5.12 GB | **3.34 / 4.12 GB** |
| server 空闲: WS / 专用 / 提交 | 10.96 / 1.59 / 2.86 | 12.22~12.23 / 2.70~2.71 / 13.77 | **10.89 / 1.61 / 2.94** |
| TUI 空闲: WS / 专用 / 提交 | 14.52 / 2.71 / 4.22 | 16.94 / 5.07 / 41.85 | **14.41 / 2.82 / 5.05** |

> `--version` 峰值提交/峰值虚拟内存本次未重测: 该命令启动后立即退出 (进程存活
> 时间短于一次采样), 采不到可靠峰值; 表中改用 server 启动峰值 (含同样的进程
> 初始化与库加载)。TUI 空闲一行为 2026-09-25 的数据 (commit 未记录; 需要真实终端,
> 未重测)。

关掉 mimalloc 后空闲数据与旧版一致 (server 专用工作集 1.61 MB): 第 9 节
记录的"启动 +5.6 MB"在 Windows 上同样存在, 且全部来自分配器 —— 1.0 GiB 的 arena 预留
只占虚拟内存 (不影响任务管理器"内存"列), 提交量来自它按 64 KiB 片整块提交页、释放后
至少 1 s 才归还 (且归还只在下一次分配时被触发)。

### 10.2 长上下文 (专用工作集 / WS / 提交, 2026-09-26 / 88fee6e0 重测, 50 × 8KB 组为 3 次运行取范围, 其余单次)

| 场景 | 旧版 9/17 | mimalloc 默认 | mimalloc 调参 | no-mimalloc (同代码) |
|---|---|---|---|---|
| ≈100K token (50 × 8KB) | 6.1~10.5 / 24.6~24.9 / 12.7~13.5 | 31.8~47.6 / 62.0~64.6 / 224.4~238.9 | 14.5 / 43.7 / 43.8 | **8.2~8.5 / 25.5~25.9 / 21.0~24.1** |
| ≈100K token (5 × 80KB) | 6.2 / 20.4 / 8.0 | 31.2 / 45.6 / 176.1 | – | **9.2 / 21.3 / 16.9** |
| ≈200K token (100 × 8KB) | 15.8 / 32.6 / 20.3 | 83.9 / 117.5 / 288.6 | – | **19.9 / 34.0 / 30.8** |

50 × 8KB 组的 `MIMALLOC_SHOW_STATS=1` 退出统计: `malloc req~ 3.1 GiB` (累计分配)、
`binned current 631.8 KiB` (真正存活)、`binned 累计 2.0 GiB + huge (≥512 KiB) 累计 1.1 GiB`、
`arenas reserved 1.0 GiB / committed peak 220.3 MiB / current 8.9 MiB`、`purged 211.3 MiB`、
线程峰值 26、用时 5.376 s (user 0.343 s / sys 0.562 s)、进程峰值 RSS 63.1 MiB /
峰值提交 224.9 MiB —— "分配-释放-保留"的量级远大于存活数据, 而系统分配器对大块释放
会直接交还系统。分配次数按 bin 的来源分析与根因见第 11 节。

> 表内同一格是"专用工作集 / WS / 提交"。同一配置重复运行之间, 提交量稳定 (±3%),
> 专用工作集/WS 随分配器归还时机有 ±20~30% 波动, 表中范围包含全部重复运行
> (其中首轮与后台构建并行, 数值偏高; 括号内单独标注的即为该次)。

### 10.3 CPU (100 轮 × 8KB, 进程 CPU 时间, 2026-09-26 / 88fee6e0 重测)

| | 总 CPU | user | kernel |
|---|---|---|---|
| mimalloc | 2.515 s | 1.359 s | 1.156 s |
| no-mimalloc | 3.109 s | 1.547 s | 1.562 s |

用户态 −12%、内核态 −26%、总 CPU 低约 19% (50 轮组同向: mimalloc 0.88 s vs
no-mimalloc 1.06~1.09 s)。第 9 节 Linux 真实 server 场景的同向结果是
user −25% / sys −68% (235 轮 WebSocket 长跑), 且 glibc arena 的 mmap/munmap
抖动比 Windows CRT 明显。

### 10.4 结论

1. **长上下文内存差距全部来自 mimalloc**: 同一份代码关掉它时 100K 上下文专用工作集
   8.2~8.5 MB (与旧版 9/17 的 6.1~10.5 MB 同量级), 打开它变成 31.8~47.6 MB;
   200K 上下文 19.9 → 83.9 MB (4.2 倍)
2. **额外占用由"每轮峰值"决定, 随每轮缓冲变大而增长**: 50 条消息时比 no-mimalloc
   多约 200 MB 提交, 100 条时多约 258 MB (轮次翻倍, 额外只增 29% —— 因为决定它的是
   单轮峰值而不是轮数; 而单轮分配量随上下文增长: 62 MB/轮 → 99 MB/轮, 见第 11 节)。
   机制是 mimalloc 把释放的页留在自己的队列里: 进程空闲时没有分配动作, 惰性 purge
   不会触发, 常驻就被"上一轮峰值"钉住
3. **调参只能缓解**: `PURGE_DELAY=0` + `PAGE_COMMIT_ON_DEMAND=1` 把 100K 组的提交
   从 224.4 降到 43.8 MB (专用工作集 32.0~47.6 → 14.5), 仍高于系统分配器
   (21.0~24.1)。想保留 mimalloc 又要压住提交量, 可在构建 mimalloc 时固化
   `-DMI_EXTRA_CPPDEFS="page_commit_on_demand=1;purge_delay=0"`, 并在轮末 (或上下文
   超过阈值时) 调用 `mi_collect(true)`, 等价于系统分配器路径的 `malloc_trim(0)`
4. **收益与代价不匹配**: 总 CPU 只省约 19%, 换来 4~6 倍的专用工作集 (100K 组)
   与约 9 倍的提交量
5. 因此 2026-09 起**默认关闭**: 顶层 cmake option 默认 `OFF`, 各构建脚本
   (`windows_{debug,release}_build.bat`、`linux_{debug,release}_build.sh`、
   `macos_{debug,release}_build.sh` 以及 Android/交叉编译脚本) 默认也不打开;
   需要时用 `AGENTXX_ENABLE_MIMALLOC=ON` 显式打开 (Windows 上要真正接管分配器还需
   `AGENTXX_MIMALLOC_LINK=SHARED`)
6. 与 2026-09-25 的上一轮实测 (commit 未记录, neograph 为 `11764c5`) 相比,
   同一负载的数值整体升高 (mimalloc 提交
   69.9 → 224.4 MB, 系统分配器提交 10.36 → 21.0~24.1 MB): 依赖库重写后每轮的
   分配次数增加了约 1.4 倍, 来源分析与优化方向见第 11 节

### 10.5 复现方式

- 两个变体都在**同一个构建目录**里产出 (只差一个开关, 其余参数/依赖完全一致):

```bash
# no-mimalloc
cmake -B agent/build/windows-release -S agent -DAGENTXX_ENABLE_MIMALLOC=OFF
cmake --build agent/build/windows-release --config Release --parallel 6

# mimalloc (对照)
cmake -B agent/build/windows-release -S agent -DAGENTXX_ENABLE_MIMALLOC=ON
cmake --build agent/build/windows-release --config Release --parallel 6
```

- 负载侧: 起一个本地 OpenAI 兼容 mock 服务 (只回 SSE), 配置里写
  `base_url: http://127.0.0.1:<port>/v1` 且 `plugin.list: []`, 然后用
  `agentxx stdio --config <cfg>` 逐条送入固定大小的用户消息 (每条一轮),
  其间按固定间隔采样专用工作集/工作集/提交
- Windows 专用工作集定义: `Win32_PerfFormattedData_PerfProc_Process.WorkingSetPrivate`
  (任务管理器"内存"列); WS / 提交取 `WorkingSet64` / `PrivateMemorySize64`
- 本次 (2026-09-26 / 88fee6e0) 使用的驱动: mock 为最小 Python SSE 服务 (立即返回),
  驱动逐条写被测进程的 stdin (每行一条消息 = 一轮), 轮次全部被 mock 服务收到后
  空转 4 秒再读稳态值; 采样项 (WS/专用工作集/提交/峰值提交/CPU 用户态与内核态)
  与复现步骤见 `resource/history/memory-1/plan.md` 第 4 节; 脚本与用法见
  `resource/benchmark/harness/README.md`
- 若要把该场景纳入常驻基准: `resource_cli` 已加入**真实逐轮往返**段
  (采样点 `rounds<N>x<bytes>`, 见 [benchmark.md](../benchmark.md) 第 1 节的环境变量; 每轮走完整流程而不是注入历史),
  另外 mock LLM 支持 `AGENTXX_BENCH_STREAM_CHUNKS` 把回复切成 N 个 SSE 事件,
  用于测量逐事件解析开销

## 11. 依赖重写后的重新实测与分配次数来源分析 (2026-09-26 / 88fee6e0)

2026-09-25 把 neograph 子模块更新为上游重写后的 master + 重写后的 fork 补丁
(`1522761`, 主仓提交 `88fee6e0`) 之后, 同一负载的每轮分配次数与常驻内存都上升了。
本节记录重新实测的数据与来源分析; 针对性的优化设计 (零拷贝读取、就地 append、
减少整段状态序列化) 与验收指标见
[resource/history/memory-1/plan.md](../../../../resource/history/memory-1/plan.md)。
**2026-09-28 重测 ([第 12 节](2026-09-28_c957b504-windows.md))**: 同一负载的 `malloc req~` 已降到 1.5 GiB (50 × 8KB) /
3.7 GiB (100 × 8KB), 16~257 KiB 的整段缓冲档几乎清零; 但本节定位的 `huge`
(asio 协程帧) 档当时逐项未变 (1.1 GiB / 570 块) —— 该问题随后在同批工作中定位到
机制并处置 ([第 13 节](2026-09-28_c957b504-windows.md): 外层帧把内层协程帧又算了一遍)。

标注: 重测数据 = 2026-09-26, 主仓 `88fee6e0`, neograph `1522761`;
"上一轮" = 2026-09-25 的实测, **commit 未记录** (当时 neograph 为 `11764c5`,
即依赖重写前), 只作量级对照。原始数据存于 `resource/benchmark/` 下两个目录
(`2026-09-26_88fee6e0_windows-longctx/`、`2026-09-26_88fee6e0_linux-resource/`)。

负载与方法 (与 §10 同一套记录项): Windows release, `agentxx stdio` + 本地 mock LLM
(只回 SSE 且立即返回), 无插件, data_dir 指向临时目录, 经 stdin 逐条送入固定大小消息
(每条一轮), 全部轮次被 mock 服务收到后空转 4 秒取稳态。分配次数取自
`MIMALLOC_SHOW_STATS=1` 的退出统计 (只有 mimalloc 变体能取到)。

每轮分配次数 (退出时的 `malloc req~`, 累计):

| 组 | 重测 (2026-09-26 / 88fee6e0) | 上一轮 (2026-09-25, commit 未记录) | 变化 |
|---|---|---|---|
| 50 轮 × 8KB (≈100K token, 请求体 ≈410 KB) | 3.1 GiB (62 MB/轮) | 1.3 GiB (26 MB/轮) | 2.4 倍 |
| 50 轮 × 100B (小上下文, 请求体 ≈15 KB) | 1.3 GiB (26 MB/轮) | 290 MiB (5.8 MB/轮) | 4.5 倍 |
| 100 轮 × 8KB (≈200K token) | 9.9 GiB (99 MB/轮) | – | – |
| 5 轮 × 80KB (≈100K token, 更少轮次) | 364.8 MiB (73 MB/轮) | – | – |

50 轮 × 8KB 组的按 bin 来源分析 (累计量 / 每轮块数):

| 块大小 (bin) | 累计量 | 块数 | 每轮块数 | 备注 |
|---|---|---|---|---|
| ≥512 KiB (`huge`) | 1.1 GiB | 570 | ≈11 | 平均 ≈2 MB/块 |
| 257.0 KiB | 486.5 MiB | 1.9K | ≈38 | |
| 128.5 KiB | 393.8 MiB | 3.1K | ≈62 | |
| 10 KiB | 419.1 MiB | 42.9K | ≈858 | |
| 64.2 KiB | 243.3 MiB | 3.8K | ≈76 | |
| 32.1 KiB | 132.5 MiB | 4.2K | ≈84 | |
| 16.0 KiB | 67.5 MiB | 4.3K | ≈86 | |
| 384 B | 59.4 MiB | 162.3K | ≈3.2K | |
| 6.0 KiB | 47.7 MiB | 8.1K | ≈162 | |
| 128 B / 32 B | 19.8 / 7.2 MiB | 162.8K / 237.7K | ≈3.3K / ≈4.8K | |

来源分析 (代码位置, 2026-09-26 复核后更正): 图状态确实每步都在整段序列化, 但**位置与占比与初版分析不同**
agentxx 路径上真正每步执行的是 `neograph/src/core/graph_engine.cpp:1503-1505`
(VALUES 事件 `state.serialize()`, 而 agentxx 侧 `EventBridge::handleChannelWrite`
不处理 `__state__`, 载荷作废) 与 coordinator 的 checkpoint
(`graph_coordinator.cpp:258 / 290`, 由 `graph_engine.cpp:1615` 每 super-step 调用);
`graph_executor.cpp:222` (`hash_state_for_cache`) 与 `graph_executor.cpp:772`
(`state_snapshot`) 在 agentxx 上**不会执行** (节点缓存未启用, 图里没有 Send)。

关键更正: **`huge` 与上下文大小无关** —— 50 × 100 B (5 KB 上下文) 与 50 × 8 KB
(400 KB 上下文) 的 `huge` 都是 1.1 GiB / 553~570 块 (每轮固定 ≈11 块 × ≈2 MB),
所以它不是"整段状态序列化"的产物: 去掉会话持久化 (`data_dir`)、把
`model_context_max_token` 从 1M 改成 10K、把 mock 改成每响应 100 个 SSE chunk,
三者都不改变它。**2026-09-26 已定位** (见
[memory-1/work.md §3.1](../../../../resource/history/memory-1/work.md)): 这 11 块是
**asio awaitable 协程帧** (`awaitable_frame_base<Executor>::operator new`, 每轮
每个协程调用一次, 帧尺寸是编译期常量), Windows/MSVC 构建给这些帧预留的空间
远超实际用量 (2.5 MB 的帧里只有几百字节被写到, 帧类型本身仅 ~0.5 KB),
Linux/GCC 构建上同样的协程帧很小 (同负载下 ≥512 KiB 分配为 0);
asio 的帧回收缓存只缓存 ≤1020 字节的块, 所以这些大帧每轮重新 malloc/free。

> **这一项只在链接 mimalloc 时变成内存账** (2026-09-26 补充): 帧尺寸与分配器无关
> (两种分配器收到的都是同一个 `operator new(size)` 请求), 差别是大块请求的路子 ——
> 系统分配器对大块走 `VirtualAlloc` 路线、未触碰的页不驻留、`free` 即归还, 所以
> 默认配置 (mimalloc 关闭, 见第 10.4 节) 的 Windows 曲线与 Linux 同量级
> (100K 组专用工作集 8.2~8.5 MB / 提交 21~24 MB); mimalloc 则把大块整块提交、
> 释放后留在自己的页队列里, 于是每轮 ≈22 MB 的帧峰值被跨轮保留 (默认 224.4~238.9 MB,
> 加 `PURGE_DELAY=0`+`PAGE_COMMIT_ON_DEMAND=1` 后 43.8 MB ≈ 基线 + 1 轮残留)。
> 也就是说: 只要帧尺寸仍是"预留 2.5 MB、实际用几百字节", 并且分配器会保留大块,
> 这份增长就会出现; 两者任一处消掉, 现象即消失。

> **帧尺寸为什么会算这么大** (2026-09-27 定位, 见
> [memory-2/work.md §1](../../../../resource/history/memory-2/work.md)): 只与
> "链接期有多少代码被内联进这个协程"有关。同一份 release 参数下: 去掉 `/GL` 单 TU
> 编译的帧 ≤ 11.7 KiB; 该 TU 用 `/GL` 单独 `/LTCG` 链接也只有 ≤12.6 KiB 的帧
> (单 TU 可内联面小); 全程序 `/GL` 的
> `agentxx.exe` 里 ≥384 KiB 的帧有 **94 个 / 合计 164.6 MiB (最大 6.45 MiB)**,
> 同一份代码的 debug 构建 (无 LTO) 里没有任何 ≥64 KiB 的帧。只把
> `base_agent.cpp` 改成不加 `/GL`、其余完全不变再重链, 上一轮记录的四个 2.5 MB 帧
> (`0x263EC0/0x2646C0/0x2649C0/0x264AC0`) 与 6.7 MB 组全部消失, ≥384 KiB 的帧
> 94 → 51 个、最大 6.45 → 4.76 MiB —— 即**帧尺寸由 LTO 内联面决定**,
> 生成代码只写到帧的头部几百字节 (帧类型/源码里都没有 MB 级对象)。
> **2026-09-27 更新 VS (cl 19.51.36260) 后复测**: 真实产物数字与更新前逐位相同
> (94 个 / 164.6 MiB / 最大 6.45 MiB), 上述缓解手段仍然有效; 小工程探针
> (`resource/benchmark/harness/min_coro_frame/`) 在 LTO / 非 LTO 下都只有 ~2 KiB 的帧,
> 复现不出来 —— 巨帧需要"全程序 LTO 的大内联面"。
> 静态统计可用 [`resource/benchmark/harness/scan_coro_frames.py`](../../../../resource/benchmark/harness/scan_coro_frames.py)
> 复核 (当前 release 基线: 94 个 ≥384 KiB / 最大 6.45 MiB)。

真正随上下文增长的是:

- `10 KiB` 档 = **逐条消息正文拷贝** (8 KB 正文 + 1 字节结尾落到该档): 50 × 8 KB 组
  858 块/轮 ≈ 8.6 次/条消息; 把消息改成 1 KB 后该档降到 332 块, 而 1.2 KiB 档升到
  716 块/轮 (≈7.2 次/条) ⇒ 旧基线"每条消息文本被拷贝约 13 次/轮"的现象**依然存在**,
  只是换了档位 (旧基线的 8 KiB 档现在只剩 2.8 MiB / 365 块);
- `384 B` / `128 B` / `32 B` 三档与消息**条数**成正比 (50 × 100 B 与 50 × 8 KB 三档
  块数逐位相同, 5 × 80 KB 只有约 1/3) ⇒ typed 层逐条 `from_json` / `to_json` 的小对象。

> 统计方式说明 (2026-09-26 复核补充): 上表"每轮块数" = 累计 ÷ 轮数, 含**启动成本**
> (单进程启动自身就有 `malloc req~` 35.9 MiB / `huge` 14 块), 也把"每轮固定量"与
> "随轮次累积量"混在一起; 改用 N 轮与 N+1 轮相减的差分方式后, 每轮增量为
> ≈11 块 `huge` (≈22 MB), 详见
> [memory-1/plan.md §0.4](../../../../resource/history/memory-1/plan.md)。

常驻内存对照 (按系统分配器统计, 专用工作集 / WS / 提交, MB):

| 组 | 重测 | 上一轮 |
|---|---|---|
| 50 轮 × 8KB | 8.2~8.5 (首次运行 11.8) / 25.5~25.9 / 21.0~24.1 | 7.95 / 21.95 / 10.36 |
| 100 轮 × 8KB | 19.9 / 34.0 / 30.8 | 13.75 / 28.29 / 17.79 |
| 50 轮 × 100B | 4.6 / 19.3 / 14.9 | – |

Linux 侧同批重测 (完整表见第 5 节; 与上一轮对照 RSS, MB):

| 场景 | 采样点 | 重测 | 上一轮 |
|---|---|---|---|
| cli (同进程) | startup | 26.68 | 28.05 |
| cli (同进程) | ctx200k | 31.30 | 32.70 |
| real_tui (真实 TUI) | ctx200k | 34.72 | 33.29 |
| server_only (真实 server) | 空载 | 20.50 | 19.88 |
| server_only (真实 server) | 235 轮 / 200K token | 41.26 | 36.27 |
| real_tui_child (真实 TUI 客户端) | 235 轮 | 26.74 | 23.87 |

> Linux 列的两侧来自不同构建 (依赖重写前/后各一次完整构建), 除代码差异外还包含
> 少量构建差异, 只作量级对照; Windows 列两侧为同一构建目录内切换开关, 可直接比较。

结论:

1. **每轮分配次数上升约 2~4 倍**: 小上下文组的固定开销从 5.8 MB/轮 涨到 26 MB/轮;
   按差分计算, 这 26 MB/轮 里 ≈22 MB 是 **asio 协程帧** (Windows/MSVC 构建特有:
   ≈11 块/轮, 帧尺寸远超实际用量, 见本节前文与
   [memory-1/work.md §3.1](../../../../resource/history/memory-1/work.md)),
   其余 ≈4 MB 才是协议/持久化/序列化等每轮固定项 (见 plan.md §0.4);
2. **长会话与真实 server 侧常驻增长最明显**: `server_only` 235 轮 +5.0 MB,
   `real_tui_child` 客户端 +2.9 MB, 而同进程短场景基本持平 (cli startup 反而略降);
3. **方向上先动"每步整段序列化"与"逐条消息正文拷贝"**: ①去掉 `StreamMode::VALUES`
   (`base_agent.cpp:986`, agentxx 侧不处理 `__state__`, 属零风险项) 与 checkpoint
   序列化指纹化; ②减少逐条消息正文拷贝 (10 KiB 档 ≈8.6 次/条) 与 32/128/384 B 小对象档;
   `huge` 已定位为 Windows/MSVC 的 asio 协程帧开销 (与上下文无关, Linux 上不存在),
   见本节前文
