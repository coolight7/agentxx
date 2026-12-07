# 计划: 仅 server 形态 7 档长上下文内存构成分析

## 1. 现状调查

### 1.1 场景与驱动

- 入口: `agent/benchmark/benchmark_main.cpp` 的模块表 → `resource_server_longctx`
  → `agentxx::bench::benchResourceServerLongCtx()`
  (`agent/benchmark/bench_resource_real.cpp:3187`)
  → `runLongCtxScenario(false)` (同文件, 约 2160 行起)。
- 两种形态共用一套驱动: `withTui=false` 时只建服务端 (CodeAgent + AgentHost + 5 个 agent 插件
  + 会话库 + `SessionServerAgentIO`), 客户端仅作协议端点 (`TUIClientAgentIO` 不 `start()`,
  不加载客户端插件)。
- 采样点默认 `tok100K,tok200K,20M,100M,200M,1G,2G`, 解析在 `parseCtxPoints()`;
  `tok` 前缀按活上下文 token, 其余按累计内容字节。压缩触发点 `COMPACT_AT` = 500K
  (模型上限 = ×4/3 = 682,666), 中间件的 75% 判定见 `middlewares/summarization.cpp`。
- 每个采样点做四件事: 读会话快照 (`readSession`/`fillSessionDetail`) → 采内存
  (`fillResourceMemDetail` → `sampleProcMemDetailMedian` + `sampleModuleBreakdown`) →
  逻辑内存 (`collectLogicalForLongCtx`) → `phaseTracker.mark`。

### 1.2 采集项来源 (报告里每一项是谁量的)

| 报告项 | 实现 | 说明 |
|---|---|---|
| RSS / 私有 / 峰值 / 线程 / fd | `sampleProcMemDetailMedian` (`bench_mem_probe.h:425`) | Windows 走 `GetProcessMemoryInfo` + `GetProcessHandleCount` |
| 代码页 / 私有匿名 / 系统 DLL / 插件 | `sampleModuleBreakdown` (`bench_mem_probe.h:639`) | `VirtualQueryEx` 逐区域 + `QueryWorkingSetEx` 逐页驻留 |
| 堆活对象 / 已提交 / 预留 | `queryHeapStat` (`bench_mem_probe.h:580`) | `GetProcessHeaps` + 动态取 `HeapSummary` |
| 会话数据 / 工具 schema / 配置 | `collectAgentLogicalMem` (`bench_mem_logical.h:110`) | 逐条估算字段长度, **不含分配器开销** |
| 会话库磁盘 | `collectStoreLogicalMem` (`bench_mem_logical.h`) | 目录文件字节 |
| 分阶段增量 | `MemPhaseTracker` (`bench_mem_probe.h:1186`) | 每个 mark 采样一次 RSS/PSS/堆/匿名 |

### 1.3 进程内内存持有者 (按代码位置)

服务端侧 (真实 server 也有):

1. `Session` (`agent/lib/include/agentxx/agent/context.h:690-810`)
   - `messages_` + `messageIds_`: LLM 上下文权威存储 (每条 `neograph::ChatMessage`)
   - `llmMessagesJsonCache_`: 整段数组 DOM (惰性; 由 `llmMessagesJson()` 生成)
   - `llmMessagesJsonTextCache_`: 整段数组文本 (惰性; `llmMessagesJsonText()` 生成)
   - `viewWindow_` + `msgIndex_` + `pendingViewOps_`: 展示历史尾窗 (默认 400 条,
     `session.view_window_messages`; 淘汰见 `maybeEvictViewWindow`, 超限时一次丢 1/4)
2. `SessionServerAgentIO` (`agent/lib/src/agent/io/session_server_agent_io.cpp`)
   - `deltaBuffer_` (`std::deque<WireDelta>`, 上限 `deltaBufferCap` = 4096 条)
   - 每次 hello 的 `WireSyncPayload` (尾窗 100 条, 含完整消息文本) 是临时对象
3. 会话库 `SessionStore` (`agent/lib/src/agent/session_store.cpp`)
   - 每会话一个 sqlite 连接 (`agent/lib/src/util/sqlite.cpp` 只设 WAL/NORMAL/busy_timeout,
     `cache_size` 用默认 2 MB); WAL 索引 `-shm` 由系统内存映射托管
4. `AgentHost` + `PluginManager` + 5 个插件 (`agent/lib/src/plugin/*`), 插件代码页 2.27 MB
5. `AgentContext`: 工具注册表 (schema 24 KB)、配置 (`agent.config` 39 KB)、指标、事件中心
6. 中间件图数据 `graphData` (每会话, 压缩用的摘要状态) — 只按会话数统计, 未拆字节
7. 线程栈: 28~30 个线程 (io 线程、插件执行线程、mock LLM 服务线程)

基准程序自带 (真实 server 没有, 读数时要扣掉):

8. `TUIClientAgentIO` 作为协议端点: 保留最近 100 条展示历史 (100×8 KB ≈ 0.8 MB)
9. mock 流式 LLM 服务 (`startStreamingLlmSim`, `bench_resource_util.h:1170`):
   in-process HTTP 服务 + 每请求缓冲 (压缩轮要收 2 MB 请求体)
10. `CountingTransport` / channel 缓冲

### 1.4 已知历史数据 (docs/zh-cn/design/benchmark.md §21、§22)

- §22 (7 档, release + LTO, 单轮一次): server RSS 31.15 / 37.54 / 48.72 / 51.25 / 45.54 /
  51.38 / 49.39 MB, 峰值 70.74 MB (全部来自压缩轮)。
- 2 GB 档构成: 代码页 19.62 MB (exe 7.86 / 系统 DLL 8.98 / 插件 2.27 / 项目库 0.51) +
  私有匿名 29.46 MB; 堆活对象 14.39、已提交 37.39、预留 68.06;
  会话数据只占 2.8 MB, 其余约 11.6 MB 未逐项拆开 (**本次要拆的就是这一块**)。
- 五档 RSS 波动 (45.5~51.4) 来自已释放页的回收/重新驻留, 不是数据增长。

### 1.5 待验证的疑点 (代码阅读得出)

1. **测量本身会造 DOM**: `fillSessionDetail` 调 `sess->llmMessagesJson()` (整段数组 DOM),
   逻辑行 `agent.session.llm_messages` 再用 `.dump().size()`。这会在采样时把 200K~512K
   token 的上下文复制成一份 DOM 常驻到下一次消息变更。真实运行里只有"客户端要上下文快照"
   (`session_server_agent_io.cpp:1513`) 与插件接口 (`plugin_manager_runtime.cpp:947`) 才需要它。
2. **同一份上下文可能同时存在三份**: `messages_` (结构体) + `llmMessagesJsonTextCache_`
   (文本) + `llmMessagesJsonCache_` (DOM)。文本与 DOM 互不共享。
3. **堆在压缩轮之后不回退**: 预留 35 → 68 MB 后一直不降 (系统堆只在特定阈值下归还);
   Windows 侧可以试 `HeapCompact`, 基准目前 `trimReclaimableMB()` 在 Windows 直接返回 -1。
4. **展示窗口按条数限, 不按字节**: 8 KB/条时 2.6 MB/会话; 真实会话里工具输出更大。
5. **`deltaBuffer_` 4096 条**在长回复场景下会留 1 MB 量级 (每条 `WireDelta` 含文本)。

## 2. 步骤

1. 重建 release 基准程序 (`cmake --build agent/build/windows-release --config Release
   --target agentxx_benchmark_repo`), 源码在 12-05 之后有改动, 现有 exe 已过期。
2. 第一轮: 默认参数跑 7 档, 报告写到 `resource/benchmark/<日期>_<commit>_windows-server-longctx-7pt/`。
3. 加两个可选探针 (只在设了环境变量时启用, 默认不影响现有读数):
   - 堆块直方图: `HeapWalk` 遍历本进程所有堆, 按块大小分档统计忙碌块字节与块数
     (回答"11.6 MB 运行时对象是什么尺寸的块")
   - 堆收缩回收量: Windows 分支的 `trimReclaimableMB()` 用 `HeapCompact` 逐堆压缩,
     量"HeapCompact 之后 RSS 能降多少"
4. 第二轮: 带探针复测 (同样 7 档或裁剪到 token 两档 + 20M + 2G), 归属堆活对象,
   并把测量自身造 DOM 的影响测出来。
5. 针对头号持有者做对照实验 (插件关 / 会话库关 / 不走 DOM 路径), 给出可验证的收益数字。
6. 写结论: 内存构成表 + 可优化点清单 (每条: 位置、现状、改法、预估收益、风险),
   更新 `docs/zh-cn/design/benchmark.md`, 记录写进本目录 `work.md`。

## 3. 风险与注意

- 全量 7 档单次约 9~10 分钟 (上一轮 531 s), 其中 2 GB 档注入展示历史约 170 s;
  跑基准期间不并行编译 (会让每轮耗时与 CPU 读数失真, 也不便替换 exe)。
- `HeapWalk` 会短暂持有堆锁, 其他线程的分配会等它; 只在采样点、且轮次已静默时调用。
- `HeapCompact` 会改变进程内存状态 (归还后不可逆), 只作为可选对照开关。
- Windows 上堆活对象与逻辑估算的差 = 分配器开销 + 未统计到的对象, 两者只能给区间。
