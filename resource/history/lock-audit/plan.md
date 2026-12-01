# 锁审计：agentxx 与 cxx_* 里的互斥量是否必要

## 1. 背景与目标

用户要求：把 agentxx 与三个自研库（`cxx_utilxx_base` / `cxx_utilxx` / `cxx_pluginxx`）
里用到的锁逐一找出来，判断是否必要、能否删除，并把结论连同线程架构分析写进
`resource/history/`。

本次只做**只读审计**，不改代码。目标是给出一份可以直接据以动手的清单：

- 哪些锁**必须保留**（删掉就是数据竞争或悬垂访问）；
- 哪些锁**可以删**（当前所有访问都在同一条线程上，属防御性冗余）；
- 哪些锁**可以换**（原子、COW 快照、`once_flag`、`thread_local`，语义不变但更省）；
- 哪些锁**用法有问题**（临界区里做阻塞 IO / 跨等待，属于长期风险）。

## 2. 审计范围

| 范围 | 目录 | 说明 |
| --- | --- | --- |
| 基础库 | `agent/third_party/cxx_utilxx_base` | 日志、取消令牌、环境变量、系统探测、限流/防抖 |
| 工具库 | `agent/third_party/cxx_utilxx` | HTTP 客户端/服务端、连接池、NetHub、TCP |
| 插件框架 | `agent/third_party/cxx_pluginxx` | 运行时、操作驱动、实例基类、kit、广播、FFI 桥 |
| agent 核心 | `agent/lib` | AgentHost、AsyncWork、Session/SessionStore、插件管理器、协议服务端、FFI |
| 客户端 | `agent/client` | TUI 状态、屏幕、目录列举、UI 动作队列 |
| 内置插件 | `agent/plugins` | 26 个插件目标（17 个 `agentxx_*` + 9 个示例）的实例内状态 |

不含：`agent/test`、`agent/benchmark`、`agent/third_party` 里的第三方库（boost/asio、
sqlite、quickjs 等自有锁，不属于本项目代码）。测试代码里的锁只在"验证方式"一节提到。

## 3. 线程清单（一次本进程内联 client 的最全形态）

| # | 线程 | 创建处 | 谁在上面跑 |
| --- | --- | --- | --- |
| 1 | client io 线程（主线程） | `agent/client/src/mode_runners.cpp:228` `clientCtx.run()` | 客户端端点、client 插件管理器、TUI 数据面 |
| 2 | TUI UI 线程 | `agent/client/src/io/tui/agent_tui.cpp:457` | FTXUI 组件树、渲染、命中、表单交互 |
| 3 | agent io 线程 | `agent/client/src/mode_runners.cpp:222` `agentThread` | `BaseAgent`/`CodeAgent`、图引擎、会话、工具调用、会话库 |
| 4 | agent 插件执行线程 | `cxx_pluginxx/runtime/plugin_thread.h:98`（名 `agentxx-plugin`） | 所有"主程序 → 插件"的代码（create/start/stop/工具体/回调） |
| 5 | client 插件执行线程 | 同上（名 `agentxx-client-plugin`） | 所有 client 侧插件代码 |
| 6 | 工作池 | `AgentHost::threadPool()`、`PluginManager::workerPool_`、`ClientPluginManager::workerPool_` | `offloadAsync`/`onWorkerAsync` 阻塞工作、dlopen/dlclose |
| 7 | 网络线程 | `cxx_utilxx/src/net_hub.cpp:4249`（每个 `NetHub` 一条） | 全部 HTTP/WS/TCP/UDP 连接与 HTTP 服务端 |
| 8 | HTTP 服务 worker | `cxx_utilxx/src/http_server.cpp:210`（每 worker 一个私有 io_context） | A2A / ACP / MCP 服务端请求处理 |
| 9 | 协议服务端自有线程 | `a2a_server.cpp:496`（每请求一条）、`acp_server.cpp:375`（每 prompt 一条）、`mcp_client.cpp:429/505`（reader） | 各协议 handler |
| 10 | FFI 两条 io + 收尾线程 | `ffi_runtime.cpp:445` / `:448` / `:637` | 嵌入方调用的 server/client 两端 |
| 11 | 输入/输出读线程 | `jsonl_io_transport.cpp:174`、`client/src/io/stdio/stdin_reader.cpp:16` | 阻塞读 stdin；只把行推进 channel |
| 12 | 插件自有线程 | chatbot `agentxx_chatbot.cpp:295`、javascript JS 线程 + stopper `1011/2047`、codegraph `2074`、audio_stream `82`、screen_capture `156`、text_selection_monitor `140/1185/1202` | 插件内部状态机 |
| 13 | 后台任务 | 不新建线程：跑在容器 io 线程上，提交来自任意线程 | `AsyncWorkManager` 的任务 agent |

关键约束（后面所有"必要/可删"判断都依赖它）：**一个 `io_context` 只由一条线程 `run()`**，
所以"io 线程独占"成立；项目代码里没有任何 `asio::make_strand`（465 个源文件 grep 为 0，
不含 `third_party` 上游库），串行化靠 "只用一条线程跑 io" 这条约定，不靠 strand。

## 4. 线程间交互的五种方式

1. **post 到目标 executor**：绝大多数可变状态只在所属线程读写，跨线程只用投递，不需要锁。
   例：`AgentHost` 的 `roots_`、`Session` 的消息、图状态。
2. **表调用异步操作契约**：插件线程 ↔ io 线程。受理在调用线程、收尾在 io 线程，
   于是产生框架里那批小临界区（`recordsMutex` / `submitMutex_` / 活指针表）。
3. **跨线程注册表 + mutex**：会话占用、取消快照、驱动句柄、网络在飞请求、写入租约。
4. **阻塞握手（mutex + condition_variable）**：NetHub 的 `runSync`/`shutdownOwner`、
   `filesystem` 的 `lockPathBlocking`、插件里的 `netCallWait` / `runOnIoBlocking`、
   `system_monitor` 的 `querySync`。这是唯一"持锁/等人"的一类，风险最高。
5. **原子量 / COW 快照**：日志 sink 表、UI 渲染快照、工具渲染缓存、指标。

## 5. 判定口径

| 结论 | 含义 |
| --- | --- |
| **必要** | 至少两条线程会碰到同一份可变状态；删掉即数据竞争 / 悬垂 |
| **必要(握手)** | 语义就是"等另一条线程做完"，删掉等于删功能（应改异步，而不是删锁） |
| **可换** | 保留语义但可换更轻的原语（原子 / COW / `once_flag` / `thread_local`） |
| **可删** | 当前所有访问都在同一条线程，纯防御；删前需确认约定不被破坏 |
| **可优化** | 锁必须留，但临界区应缩小或换结构（持锁做 IO、持锁跨网络等待） |

## 6. 逐项清单

统计口径：**约 130 处互斥量 + 14 个条件变量**（同一处的 mutex/cv 成对只算一行；这是审计时的快照。
之后随"产品名/版本号改编译期宏"与两处 RNG 改 `thread_local`，共删除 4 处，见 §7.1 与 §7.3）。

### 6.1 cxx_utilxx_base（14）

| 位置 | 保护对象 | 触碰线程 | 结论 |
| --- | --- | --- | --- |
| `include/utilxx/cancel.h:219` `mu_` | `ex_` 执行器与"取消/绑定"竞争 | 任意线程 `cancel()` vs 绑定方 | 必要（跨库契约，`asio::any_io_executor` 不能原子化） |
| `include/utilxx/cancel.h:224` `childrenMu_` | 子令牌弱引用表 | 父令牌 `cancel()` 级联 vs `fork()` | 必要 |
| `include/utilxx_base/env.h:94` | 预设环境变量表 | 启动期写，任意线程读 | 可换（一次写定 + COW 快照即可删锁） |
| `include/utilxx_base/log.h:86/87` | sink 入队队列 + cv | 任意线程入队，pump 线程取 | 必要（多生产者/单消费者） |
| `include/utilxx_base/log.h:174` | `AtomicSharedPtr` 的 libc++ 回退实现 | 任意线程 | 必要（仅 libc++/Android 编译进来；标准库有 `atomic<shared_ptr>` 时该锁不存在） |
| `include/utilxx_base/log.h:242` | sink 注册表增删 | 任意线程注册 vs dispatch | 可换（若注册只发生在启动期，可删；当前允许运行期增删） |
| `include/utilxx_base/stream.h:96` | 限流器"上次放行时刻" | 任意线程 | 可换（原子 duration + CAS，收益很小） |
| `include/utilxx_base/stream.h:167` | 防抖器"最近触发时刻" | 任意线程 | 可换（同上） |
| `src/log.cpp:811` `g_symMutex` | dbghelp 符号查询 | 崩溃/诊断路径多线程 | 必要（dbghelp 非线程安全） |
| `src/system.cpp:72/73/74`（Linux） | 系统名 / WSL 判定 | offload 线程并发首次调用 | **已换**（2026-12：两者改 `std::call_once`，锁已删） |
| `src/system.cpp:305/339`（Windows） | 系统名 | offload 线程并发首次调用 | **已换**（`std::call_once`，锁已删） |
| `src/system.cpp`（两平台） | PowerShell 探测缓存 | 同上 | 保留（支持 `forceRefresh` 重新探测，不是一次性初始化，`call_once` 表达不了） |
| `src/version.cpp:18` | 产品名 | 启动期 `setProductName` + 每个 HTTP 请求 `productName()` | **已删除**（2026-12 改动：产品名改为编译期宏 `XX_PRODUCT_NAME`，无运行期状态） |

### 6.2 cxx_utilxx（8）

| 位置 | 保护对象 | 触碰线程 | 结论 |
| --- | --- | --- | --- |
| `include/utilxx/http_server.h:1029` `connMutex_` | 活跃连接 weak 表 | 多 worker 线程 + `stop()` 调用线程 | 必要（可按 worker 分区去掉，属结构改动） |
| `src/http_client.cpp:346` `g_dnsCacheMtx` | 进程级 DNS 缓存 | 多个 io_context 线程 | 必要 |
| `src/http_client.cpp:799` `mtx_` | 连接池桶/等待者/统计 | 多个 io_context 线程 | 必要（可分段降低争用） |
| `src/http_client.cpp:1270` | 默认请求头缓存（`static`） | 多线程首次调用 | **已删除**（产品名不可变后，默认头改为一次性构造的 magic static） |
|---|---|---|
| `src/net_hub.cpp:282` `rngMutex` | `mt19937_64` 全局引擎 | 多个 hub 的网络线程 | **已删除**（2026-12 改为 `thread_local` 引擎） |
| `src/net_hub.cpp:698` `SyncSlot` | 调用线程等网络线程跑完 | 调用线程（含主 io 线程）等网络线程 | 必要(握手)；`shutdownOwner` 默认最多等 5 s，长期应改成纯异步 |
| `src/net_hub_tls.cpp:154` | TLS 上下文缓存（`static`，跨 hub 共享） | 多个 hub 的网络线程 | 必要（注释写"网络线程单线程"，但 static 是跨 hub 的） |
| `src/tcp.cpp:267` `connMutex` | `TcpServer` 连接表 | accept 协程 + `stop()`/`forget()` | 必要 |

### 6.3 cxx_pluginxx（21）

| 位置 | 保护对象 | 触碰线程 | 结论 |
| --- | --- | --- | --- |
| `include/pluginxx/api/async_reply.h:131` | 结果值 + 等待标志 | `set` 任意线程 / `wait` 等待方执行器 | 必要 |
| `include/pluginxx/host/broadcast_registry.h:286` | 频道表/订阅/待补发 | 插件线程发布 + io 订阅撤销 + 调度器 | 必要 |
| `include/pluginxx/host/ffi_bridge.h:180` | 事件队列 | 任意线程 push + 宿主泵 | 必要 |
| `include/pluginxx/host/ffi_bridge.h:375` | 请求记账（恰好一条结果） | 任意线程 settle | 必要 |
| `include/pluginxx/kit/kit.h:1383` | 状态机（`wake` 可任意线程） | 插件线程 `wake` + 本地步骤 | 必要 |
| `include/pluginxx/kit/kit.h:1421` `rootsMutex_` | 受控轮询根表 | 任意线程登记/摘除 | 必要（锁序 `rootsMutex_` → `mutex_`） |
| `include/pluginxx/kit/kit.h:1511` | `CallbackEntry` 递归锁 | `cancel` vs `unregisterCallback` | 必要（保证回调不在析构中途执行） |
| `include/pluginxx/kit/kit.h:1766` `mu_` | `CancelRegistry` 表 | 任意线程注册/取消/注销 | 必要 |
| `include/pluginxx/runtime/driver.h:192` | 驱动句柄地址注册表 | `request_driver`/`cancel_driver` 任意线程 | 必要（伪造句柄安全忽略靠它） |
| `include/pluginxx/runtime/instance_base.h:159` | 未终结操作表 | 受理=插件线程，收尾=io 线程 | 必要 |
| `include/pluginxx/runtime/instance_base.h:195` | 驱动请求表 | 任意线程 | 必要 |
| `include/pluginxx/runtime/instance_base.h:646` | 宿主控制块注册表 | 任意线程 | 必要（`host` 指针必须地址稳定） |
| `include/pluginxx/runtime/instance_base.h:793` | `DestroyOnce` 两个条件 | destroy 入口返回 / 插件 done 两条线程 | 必要 |
| `include/pluginxx/runtime/op_driver.h:57` | 完成端点取操作 | 任意线程 | 必要（可换原子 `shared_ptr`） |
| `include/pluginxx/runtime/op_driver.h:153` | 活指针登记表 | 任意线程 cancel/迟到 done | 必要（注释记录了实测 UAF） |
| `include/pluginxx/runtime/op_driver.h:947` | 取消/完成提交互斥 | 插件线程 cancel vs io 完成 | 必要 |
| `include/pluginxx/runtime/runtime.h:427` | 超预算告警记录 | 多条插件执行线程 | 必要（仅诊断路径） |
| `include/pluginxx/runtime/runtime.h:467` | 在飞操作表 | 正常仅 io；executor 停止后完成线程 | 必要（故障路径） |
| `include/pluginxx/runtime/runtime.h:471` | io 待执行动作队列 | 任意线程投递 | 必要 |
| `include/pluginxx/runtime/runtime.h:474` | 插件执行器待执行队列 | 同上 | 必要 |
| `include/pluginxx/runtime/runtime.h:489` | 无主操作句柄保活表 | 多线程建无主操作 | 必要（注释记录"清表时另一线程遍历"的实测 UAF） |

### 6.4 agent/lib（48）

Agent 核心与会话：

| 位置 | 保护对象 | 触碰线程 | 结论 |
| --- | --- | --- | --- |
| `agent_host.h:518` `sessionOccupancyMutex_` | 会话占用（存储根+sessionId） | 各根 io 线程 + 后台任务收尾 | 必要 |
| `async_wake.h:72` | `signaled_/consumed_` 计数 | 任意线程 `signal` + 等待方 | 必要（可换两个原子，收益很小） |
| `async_work.h:420` | 任务表/队列/额度 | 任意线程提交 + 任务线程收尾 | 必要（唯一的进程级任务表） |
| `checkpoint_store.h:115` | checkpoint 表 | io（NeoGraph 引擎） | 可删（待确认：引擎是否只在 io 上调用 `save`/`evict`） |
| `context.h:1097` | 启动进度回调 | client 线程注册，agent 线程上报 | 必要 |
| `context.h:1298` `sessionWorkDirMu_` | 会话工作目录覆盖 | 端点线程写，会话 io 读 | 必要 |
| `io/jsonl_io_transport.h:152` `writeMu_` | 输出行串行 | 目前只有 io 线程写（reader 只入队） | 可删（保留作防御；若将来从工具线程直接写就必须留） |
| `session_store.h:429` | 连接表 + sqlite 句柄 | 会话 io 线程 + 插件执行线程（`agentxx.agent.session` 表的查询/写入，见 `plugin_manager_vtable.cpp:3634`） | 必要（更彻底的做法：DB 访问收进一条线程） |

插件管理与界面：

| 位置 | 保护对象 | 触碰线程 | 结论 |
| --- | --- | --- | --- |
| `plugin/api/client_plugin_kit.h:747` | 内容快照字符串 | 插件线程写/读（生成回调同线程） | 可删（若约定 `publish`/`generate` 同线程；当前留作防御） |
| `client_plugin_manager.h:393` | 工具渲染缓存 | client io 写 / UI 读 | 必要 |
| `client_plugin_manager.h:1276` `uiMutex_` | UI 注册表 COW | io 写 / 任意线程快照读 | 必要 |
| `client_plugin_manager.h:1320` `regionMutex_` | 区域尺寸 | UI 写 / 插件线程读 | 必要 |
| `client_plugin_manager.h:1327` `uiContentMutex_` | 界面快照 | io 写 / UI 读 | 必要 |
| `client_plugin_manager.h:1432` `netMutex_` | 网络服务懒创建 | 插件线程（表调用）+ io（关闭） | 必要 |
| `plugin/plugin_graph_node.h:138` | 节点类型登记 | io | 可删（待确认：只在 io 登记/失效） |
| `plugin/plugin_manager.h:979` `busBridgeMutex_` | 总线镜像订阅表 | io（attach/detach/镜像） | 可删（待确认 `mirrorBusValue` 不会从插件线程进来） |
| `plugin/plugin_manager.h:1005` `netMutex_` | 网络服务懒创建 | 插件线程 + io | 必要 |
| `plugin/plugin_manager.h:1028` `cancelSnapshotsMutex_` | 取消快照表 | io 写 / 插件线程读 | 必要 |
| `plugin/session_cancel_snapshot.h:79` | 取消令牌表 | io 写 / 插件线程读 | 必要 |

协议服务端：

| 位置 | 保护对象 | 触碰线程 | 结论 |
| --- | --- | --- | --- |
| `protocol/a2a_server.h:275` | 任务表 | HTTP worker 线程 | 必要 |
| `protocol/a2a_server.h:283` | SSE 客户端表 | worker + 广播 | 必要 |
| `protocol/a2a_server.h:292` | worker 线程句柄表 | 启动/回收 | 必要 |
| `protocol/a2a_server.h:297` `agentRunMutex_` | 共享 `BaseAgent` 访问 | 多 worker 线程 | 必要（设计使然：engine 不是线程安全的；更好的做法是任务全部投回一条 io） |
| `protocol/acp_server.h:134/137/142/261` | 会话 / 进行中 / 出站 / HTTP handler 状态 | worker 线程 | 必要 |
| `protocol/acp_server.h:139/149` | worker 队列 + cv | 提交线程 vs worker | 必要(握手) |
| `protocol/mcp_client.h:336` | pending 请求 | io + reader 线程 | 必要 |
| `protocol/mcp_client.h:341` | 工具定义缓存 | 调用 + 刷新 | 必要 |
| `protocol/mcp_client.h:345` | 通知回调替换 | 任意线程 | 必要 |
| `protocol/mcp_server.h:416/420/424` | 工具/资源/提示词表（`shared_mutex`） | 注册方 vs HTTP worker | 必要（读多写少，选 `shared_mutex` 合理） |
| `protocol/mcp_server.h:428/431/435` | 订阅 / SSE / 订阅生命周期 | worker + 通知 | 必要 |

工具与基础设施：

| 位置 | 保护对象 | 触碰线程 | 结论 |
| --- | --- | --- | --- |
| `util/observability.h:351` | 最近模型错误分类 | io 写 / 诊断线程读 | 必要（可换 COW 字符串） |
| `util/settings_db.h:102` | 全局设置库（sqlite） | 任意线程 | 必要 |
| `src/agent/writer_lease.cpp:50` `g_leaseMutex` | 进程内写入租约表 | 多 agent io 线程 | 必要（跨进程锁的进程内记账） |
| `src/ffi/ffi_call.h:130` `stopMutex_` | "受理 / 收尾"互斥 | 嵌入方线程 vs io | 必要 |
| `src/ffi/ffi_runtime.h:286/306/311` | 会话 id / 日志环 / 语言 | 嵌入方线程 vs io | 必要 |
| `src/plugin/net_service.cpp:53` | 在飞网络请求集合 | 调用线程 + 网络线程 | 必要 |
| `src/protocol/a2a_server.cpp:808` | RNG（`static`） | 多 worker | **已删除**（2026-12 改为 `thread_local` 引擎） |
| `src/util/diagnostics.cpp:107` | 日志捕获环形缓冲 | 任意线程写 / UI 读 | 必要 |
| `src/util/diagnostics.cpp:113` | 捕获 sink 安装 | 任意线程 | 必要 |

### 6.5 agent/client（5）

| 位置 | 保护对象 | 触碰线程 | 结论 |
| --- | --- | --- | --- |
| `io/tui/agent_tui.h:754` `sessionIdMutex_` | 当前会话 id | UI 写 / client io 读 | 必要 |
| `io/tui/agent_tui.h:757` `screenMutex_` | `ScreenInteractive` 句柄 | io 投事件 / UI 创建销毁 | 必要 |
| `io/tui/agent_tui.h:772` `listDirMutex_` | 目录列举回调表 | UI 发起 / io 回调 | 必要 |
| `io/tui/agent_tui.h:859` `uiActionsMutex_` | UI 动作队列 | client io → UI | 必要 |
| `io/tui/framework/tui_state.h:372` | 渲染快照 COW | client io 写 / UI 读 | 必要 |

### 6.6 agent/plugins（36）

| 位置 | 保护对象 | 触碰线程 | 结论 |
| --- | --- | --- | --- |
| `agentxx_audio_stream/audio_stream.cpp:491` | 监听器表 | 采集线程 → 插件线程 | 必要 |
| `agentxx_chatbot/agentxx_chatbot.cpp:154` | `IoCoroutineRunState` | 插件执行线程等插件 io | 必要(握手)，可改成纯协程等待 |
| `agentxx_chatbot/agentxx_chatbot.cpp:210` | 账号表 | 插件 io 写 / 工具线程读 | 必要（可换 COW） |
| `agentxx_chatbot/agentxx_chatbot.cpp:214` | 人设 root 表 | start 写 / 工具读 | 可换（只读快照） |
| `agentxx_chatbot/agentxx_chatbot.cpp:251` | 面板外发箱 | 插件 io ↔ 主 io | 必要 |
| `agentxx_chatbot/agentxx_chatbot.cpp:400` | `runOnIoBlocking` 状态 | 插件执行线程等插件 io | 必要(握手)，同上 |
| `agentxx_chatbot/chatbot_net.cpp:43` | `netCallWait` 状态 | 工作线程等网络回调 | 必要(握手) |
| `agentxx_chatbot/chatbot_outbound.h:112` | 发送队列 | 插件 io + 工作线程 | 必要 |
| `agentxx_chatbot/platform/fake/fake_platform.h:110` | 平台对象状态 | 插件 io | 可删（待确认单线程） |
| `agentxx_chatbot/platform/qq/qq_platform.h:88` | 同上 | 同上 | 可删（待确认） |
| `agentxx_codegraph/codegraph_manager.cpp:2349` | 索引/查询（`shared_mutex`） | 工作池多线程 | 必要（读多写少，选择合理） |
| `agentxx_codegraph/codegraph_manager.cpp:2366` | 索引信息缓存 | 工作池 | 必要 |
| `agentxx_codegraph/codegraph_manager.cpp:2380` | 索引线程 cv | 索引线程 vs 查询 | 必要(握手) |
| `agentxx_filesystem/filesystem_impl.h:136` | 单路径门闩条目 | 工作池多线程 | 必要 |
| `agentxx_filesystem/filesystem_impl.h:226` | 门闩表 | 同上 | 必要（`lockPathBlocking` 1 ms 轮询，应改用已有的 `lockPathAsync`） |
| `agentxx_javascript_engine/agentxx_javascript_engine.cpp:1999` | 一次性同步等待 | 插件线程等 JS 线程 | 必要(握手) |
| `...:3814` | 内容注册索引 | JS 线程写 / 插件线程生成 | 必要 |
| `...:3822` | client 回调登记 | 同上 | 必要 |
| `...:3828` | 任务队列 + cv | io 投递 / JS 线程取 | 必要 |
| `...:3842` | 引擎生命周期 | stop 调用方 / JS 线程 | 必要 |
| `...:3855` | 能力 op 令牌 | io / 插件 | 必要 |
| `...:3864` | 工具 op 表 | 同上 | 必要 |
| `...:3929` | 跨线程实例镜像 | io / JS 线程 | 必要 |
| `...:3932` | 回调钩子表 | 主 io 回调 + JS | 必要 |
| `agentxx_rag_search/agentxx_rag_search.cpp:36` | 索引构建 | 工作池 | 必要，但**持锁跨网络等待**（见 §8） |
| `agentxx_rag_search/rag_search_impl.h:664` | `netCallWait` 状态 | 工作线程 | 必要(握手) |
| `agentxx_system_monitor/agentxx_system_monitor.cpp:211` | 采样基线/GPU 缓存 | 工作池多线程 | 必要，但**持锁内跑 `io.run()`**（见 §8） |
| `agentxx_text_selection_monitor/text_selection_monitor.cpp:716/719` | CDP 端口/函数缓存 | 处理线程 | 必要 |
| `agentxx_text_selection_monitor/text_selection_monitor.cpp:1275` | 防抖时刻 | hook 线程 + worker | 必要 |
| `agentxx_text_selection_monitor/text_selection_monitor.cpp:1276` | 监听器表 | 同上 | 必要 |
| `agentxx_text_selection_monitor/agentxx_text_selection_monitor.cpp:74/131/182` | 同步等待状态 | 插件线程等 hook/worker | 必要(握手) |
| `agentxx_websearch/agentxx_websearch.cpp:76` | `netCallWait` 状态 | 工作线程 | 必要(握手) |
| `example_runtime/example_runtime.cpp:51` | 通道状态 | io 回调 / 工具线程读 | 必要 |

## 7. 结论汇总

### 7.1 确定可删（2，已删除）

1. `cxx_utilxx/src/net_hub.cpp:282` `rngMutex` → `thread_local std::mt19937_64`（2026-12 完成）。
2. `agent/lib/src/protocol/a2a_server.cpp:808` `rngMutex` → `thread_local`（2026-12 完成）。

### 7.2 疑似可删（5）——复查后全部保留（2026-12）

| 位置 | 复查结果 |
| --- | --- |
| `checkpoint_store.h:115` | **保留**：neograph 的 `CheckpointStore` 契约按可并发使用设计（上游 `InMemoryCheckpointStore` 同样加锁, 官方 bench 就多线程压它）, 不能按"当前只在 io 线程调"删 |
| `io/jsonl_io_transport.h:152` | **保留**：写只发生在 io 线程, 但 `send()` 是端点对外接口（属主可能在别的线程调）; 每条 wire 消息一把无竞争锁, 删了收益为零 |
| `plugin/plugin_graph_node.h:138` | **必要**：`register_node_type` 是插件表调用, 在**插件执行线程**写; 建节点在 io 线程读 |
| `plugin/plugin_manager.h:979` | **保留**：`busBridges_` 是多挂载共享表（每个 agent 一条总线）, attach/detach 与镜像回调分属生命周期与总线执行器; 删掉等于把"所有 agent 同线程"当永久契约 |
| `client_plugin_kit.h:747` | **保留**：`publish()` 由插件回调/协程调用, 与 `generate` 的线程归属随注册方式变化; 保护的是短字符串拷贝, 删了没有收益 |

确认方式：在 `lock_guard` 处加一条 `XX_ASSERT(isOwnerThread())`（或临时打印
`std::this_thread::get_id()`），跑一遍 `agentxx_test` + TUI 冒烟，观察是否只在一条线程出现。

### 7.3 可换（审计时 8 处；已处理 3 处，剩余 5 处 + 1 处保留）

已处理（2026-12）：

- `version.cpp:18`（产品名）：改为编译期宏 `XX_PRODUCT_NAME`，锁已删；
- `http_client.cpp:1270`（默认请求头）：改为函数内 `static` 一次性构造，锁已删；
- `system.cpp` 的系统名 / WSL 判定：改为 `std::call_once`，锁已删。

剩余 5 处，都是无竞争短临界区，收益接近 0，需要时再改：
`env.h:94`、`log.h:242`、`stream.h:96`、`stream.h:167`、`observability.h:351`。

另：`system.cpp` 的 PowerShell 探测缓存**故意保留互斥** —— 它支持
`forceRefresh` 重新探测，不是一次性初始化；要删得先去掉该参数或改成原子快照。

### 7.4 必须保留（其余全部）

其余全部归此类。理由只有两类，记住这两条就不必逐条记：

1. **跨线程注册表**：某条线程创建、另一条线程查/删（取消快照、驱动句柄、活指针表、
   会话占用、网络在飞请求、写入租约）。删掉就是 UAF 或状态错乱。
2. **异步操作契约的提交点**：受理在调用线程、收尾在 io 线程，两者的先后顺序必须由
   互斥量决定（`recordsMutex`、`submitMutex_`、`DestroyOnce`、
   `stopMutex_`）。这类锁**不能**换成"post 一下就完事"，因为"恰好一条结果"的判定
   本身需要临界区。

另外，`agent/client` 的 5 把锁全部在 **client io ↔ UI** 这条边界上，
`cxx_pluginxx` 的 21 把全部在 **插件执行线程 ↔ io** 这条边界上，`agent/lib` 的大半在
**各根 io ↔ 插件执行线程 / 协议 worker** 上 —— 也就是说锁的分布正好等于线程边界，
没有"为了并发而并发"的锁。

## 8. 设计评估与风险

### 8.1 架构评价

- **优点**：串行化主要靠"一条线程跑一个 io_context + post"，锁只出现在边界上；
  插件代码全部收进一条执行线程，业务代码（图、会话、工具）基本无锁；
  协议服务端各自把并发挡在边界外（A2A/ACP 的 `agentRunMutex_` 就是这个角色）。
- **代价**：边界一旦被跨过去（有人在错误线程直接读状态），没有编译期检查，
  只能靠约定 + 注释。目前有几处纯防御锁正是这个风险的痕迹。
- **缺口**：没有 strand。若以后把某个 io_context 用多条线程 `run()`，
  "io 线程独占"的全套假设（含无锁的 `Session`、`roots_`、图状态）会同时失效。

### 8.2 需要处理的具体问题（按严重度）

1. **持锁做阻塞 IO**：`system_monitor::querySync`（`agentxx_system_monitor.cpp:211`）
   在锁内 `io.run()` 跑文件/系统采样，期间所有查询排队；`SessionStore::mutex_`
   覆盖整段 sqlite 调用。建议：锁内只取快照，IO 在锁外。
2. **持锁跨网络等待**：`rag_search` 的 `buildMutex`（首次建索引要等 embedding 回调，
   可能数十秒），期间其它检索全部阻塞在锁上。建议：改成"future + 完成回调"，
   锁只保护状态位。
3. **自旋等待**：`filesystem_impl.h:231` `lockPathBlocking` 用 1 ms 睡眠轮询，
   占着一条工作线程空转；异步版本 `lockPathAsync` 已存在，应让写类工具统一用它。
4. **阻塞握手**：NetHub `runSync`/`shutdownOwner`（默认 5 s）、chatbot
   `runOnIoBlocking`（25 s）、`netCallWait` 系列。这些都是"插件线程/io 线程等另一条线程"，
   与设计文档里"插件执行线程上不得同步等"的规定相冲突，只是因为有超时才没死锁。
   长期方向：全部改成协程 + 异步完成通知。
5. **锁序没有集中记录**：目前只在两处注释里写了局部锁序 ——
   `kit.h:1421` 的 `rootsMutex_` → `mutex_`、`agentxx_javascript_engine.cpp:3842` 的
   `lifecycleMtx_` → `mtx_`。建议把全仓锁序写进 `docs/zh-cn/design/index.md` 的线程一节。
6. **`PluginHostControlRegistry` 只增不减**（`instance_base.h:646`）：不是锁问题，
   但和锁表放一起，长期运行的进程里每加载过一个插件实例就留一个控制块。

## 9. 验证方式（若后续真删/换锁）

1. Debug + ASan/UBSan 跑 `agentxx_test`（重点模块：`async_work`、`async_tools`、
   `plugin_executor`、`plugin_agent_runtime`、`plugin_host_mount`、`tui_*`、`http`）。
2. `agentxx_benchmark` 的 `resource_*` 场景跑一遍（多线程边界最全）。
3. 本地 TUI + server 模式各跑一次真实会话（含插件工具、后台任务、界面内容推送）。
4. 想验证"某锁是否还需要"，可用 `-fsanitize=thread` 的单次实验构建，
   不过项目已移除 TSan 支持，需临时在独立 build 目录打开，不能进主流程
   （与 mimalloc/ASan 互斥）。

## 10. 附录：复现审计的检索命令

```bash
# 声明（而非使用）逐条列出；按目录分组
grep -rnE '(std::)?(recursive_|shared_)?mutex[[:space:]]+[A-Za-z_]+[[:space:]]*[;{=]' \
  agent/lib agent/client agent/plugins \
  agent/third_party/cxx_utilxx_base agent/third_party/cxx_utilxx agent/third_party/cxx_pluginxx \
  --include=*.h --include=*.cpp

# 条件变量（多数与上表某把锁成对）
grep -rn 'condition_variable' agent/lib agent/client agent/plugins agent/third_party/cxx_*

# 线程创建点（线程清单的来源）
grep -rnE 'std::thread[[:space:]]+[A-Za-z_]+|= std::thread\(' agent/lib agent/client agent/plugins agent/third_party/cxx_*
```

`agent/third_party` 下除三个自研库之外的第三方库不在范围内（它们自带的锁属于上游代码）。
