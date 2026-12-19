# 分析报告：agentxx 整体架构梳理

> 状态：**第二版（2026-12-19 第二轮分模块细读后）**。第一版按头文件、函数表与依赖统计写成；
> 第二轮逐模块读了关键实现与 include 明细，修订了若干结论并补了 §15。冲突时以正文与 §15 为准。
> 阅读范围：`agent/lib`、`agent/client`、`agent/plugins`、`agent/ffi`、`agent/test`、构建脚本与
> `docs/zh-cn/design/`。阅读方式：先读头文件接口与文档，再读关键实现、函数表与 `#include` 依赖统计；
> 受代码量限制，巨型实现文件（TUI 渲染、各插件实现等）只读了接口、函数表与关键片段，未逐行通读，
> 本报告侧重职责与模块边界，并非逐行代码审查。
> 另外此报告受限于静态阅读，运行时行为结论以现有测试与文档为准。

## 1. 全局地图

### 1.1 代码规模（不含 build、third_party）

| 部分 | 行数 | 说明 |
|---|---:|---|
| `agent/lib` | 123,169 | 库 `libagentxx`：agent 核心、会话 IO、插件、控制面、事件、中间件、节点、协议、FFI |
| `agent/client` | 33,224 | 可执行程序 `agentxx`：TUI / CLI / stdio / jsonl / 训练 / 配置加载 |
| `agent/test` | 143,577 | 测试 143k 行（约 lib + client 之和）|
| `agent/benchmark` | 10,636 | 资源与性能基准 |
| `agent/plugins` | 见下 | 26 个 `agentxx_*` 插件 + 8 个 `example_*` 示例 |

`agent/lib` 各子目录：

| 子目录 | 行数 | 文件 | 内容 |
|---|---:|---:|---|
| `agent` | 34,160 | 75 | `BaseAgent` / `CodeAgent`、`AgentContext` / `Session`、`AgentHost`、`AgentSessionRuntime`、会话存储、提示词、配置、资源应用器、`io/`（端点与线协议） |
| `plugin` | 34,119 | 65 | 插件管理器与挂载、工具注册表、插件接口表实现、client 插件管理器、界面描述层运行时 |
| `protocol` | 11,347 | 16 | OpenAI / Anthropic Provider、`provider_common`、MCP client/server、A2A、ACP |
| `control` | 9,408 | 39 | 控制面（命令表、HTTP 路由、发现、身份、设备、MCP 桥、深链接、`cli_runner` 相关的 lib 部分） |
| `middlewares` | 6,701 | 18 | 中间件框架 + SubagentManager / Summarization / Permission / Skill / MemoryFile / InterruptUi |
| `ffi` | 5,927 | 11 | FFI 运行时、导出实现、FFI client io、client 插件桥 |
| `event` | 4,917 | 9 | `EventBus` / `EventStream` / `EventBridge`、`EventHub`、事件类型与命名 |
| `nodes` | 4,680 | 15 | ReAct 图节点（ModelCall / Toolcall / AgentStart / AgentEnd 包装等）|
| `tools` | 4,023 | 16 | 内置工具基类、share store、subagent、async 工具、worktree |
| `util` | 3,581 | 20 | 异常、诊断、指标、sqlite、工具结果、文本处理等 |
| `feature` | 2,978 | 9 | 功能埋点（点 / 实现 / 调用）|
| 其它 | ~1,300 | 11 | `store`、`deps`、根头文件、`version.h` |

`agent/client` 各子目录：`io/tui` 24,939 行（占 75%），`main.cpp` + `mode_runners.cpp` + `config_loader.cpp`

- 4,551 行，`control`（CLI 客户端与运行器）2,076 行，`io/stdio` 785 行，`io/jsonl` 226 行，`train` 222 行。

插件最大的是 `agentxx_chatbot`（约 15k 行）、`agentxx_javascript_engine`（10.9k，含生成物）、
`agentxx_paddle_ocr`（5.7k）、`agentxx_ggml`（4.2k + 引擎）、`agentxx_filesystem`（3.9k +
`agentxx_codegraph` 3.8k）、`agentxx_mediaxx`（3.3k）。

### 1.2 头文件之间的依赖现状（`#include "agentxx/..."` 统计）

按“源码子目录 → 被包含模块”统计后，能看到几条**逆着分层方向**的依赖：

| 方向 | 编号 | 证据（文件）| 说明 |
|---|---|---|---|
| `event` → `agent` / `middlewares` / `plugin` / `protocol` | D-1 | `event/event_stream.h` include `agent/context.h`、`agent/io/agent_io.h`、`middlewares/middleware.h`；`event/event_stream.cpp` include `plugin/tool_registry.h`、`protocol/provider_common.h`、`middlewares/summarization.h`；`event/hub.cpp` include `agent/agent_host.h`、`agent/context.h`、`agent/session_input_sink.h` | `event` 目录混放了三样东西：通用 `EventBus`（`EventStream<T>` / `RequestResponseStream`）、agent 专用的 `EventBridge`（把 `GraphEvent` 翻成 `WireDelta` 并写会话展示历史）、事件中心 `EventHub`（依赖 `AgentHost` 起 headless 轮次）。只要任何模块想用 `EventBus` 就会拖进 `AgentContext`、`AgentIO`、中间件与 neograph |
| `util` → `agent` | D-2 | `util/diagnostics.cpp` include `agent/agent_host.h`、`context.h`、`session_store.h`、`assembly_snapshot.h`；`util/share_store_offload.cpp` include `agent/config.h`、`context.h`；`util/tool_result.h` include `agent/media_attachment.h`；`util/settings_db.cpp` include `agent/config_static.h` | `util` 本应是最底层，现在诊断导出、share store 卸载、工具结果都反向依赖 agent 核心 |
| `plugin` → `control` | D-3 | `plugin/plugin_manager_vtable.cpp` include `control/command.h`、`control/control_plane.h`、`control/request.h` | 插件接口表的实现直接在管理器里访问控制面（注册插件命令）|
| `control` → `agent`（且深入内部）| D-4 | `control/control_plane.cpp` include `agent/base_agent.h`、`agent/context.h`、`io/channel_io_transport.h`、`io/host_endpoint.h`、`io/wire_protocol.h`；`commands_session.cpp` / `commands_app.cpp` include `context.h` 与 `wire_protocol.h` | 控制面不走 host 的窄接口，而是直接拿 `AgentContext` / `BaseAgent` / 线协议消息，且经“控制面连接”把请求序列化后再发给同一个进程的 host 端点 |
| `agent` 头文件 → 几乎所有模块 | D-5 | `agent/agent_host.h` include `async_work.h`、`base_agent.h`、`config.h`、`event/event_host.h`、`plugin/plugin_manager.h`、`store/value_store.h`；`agent/context.h` include `feature/points_media.h`、`plugin/session_cancel_snapshot.h`；`agent/base_agent.h` include `event/event_stream.h`、`event/events.h`、`middlewares/middleware.h`、三个节点头 | `agent` 头文件是全库的汇合点：`AgentContext` 的 30 多个字段把事件、插件、节点、中间件、协议、控制面、功能埋点都写进了同一个类型 |
| `client` → `lib` 内部 | D-6 | `client/io` 79 次 include `agentxx/agent/io/*`，20 次 include `agentxx/agent/*`，3 次 include `middlewares/*` | 客户端除了 `agent_io`（客户端端点基类）还直接用 `agent/config.h`、`media_attachment.h`、`middlewares/interrupt_ui.h` 等；client 与 lib 的接口边界没有单独收口 |
| 节点/中间件/工具互指 | D-7 | `libsrc/nodes` → `api/plugin`(2)、`api/protocol`(2)、`api/middlewares`(3)、`api/event`(4)；`libsrc/middlewares` → `api/nodes`(1)；`libsrc/tools` → `api/event`(9)、`api/agent`(6)、`api/plugin`(1) | 节点直接依赖插件、协议；工具依赖事件中心与 agent 上下文；中间件依赖节点 |

另外，`agent/lib/include/agentxx/agent/io/wire_protocol.h` include `agent/config.h`（线协议依赖 `ModelConfig`
等配置类型）；`agent_io_transport.h`（878 行）同时放全部 `Wire*` 结构体与 `AgentIOTransportBase` 抽象。

### 1.3 初步结论

- 代码按目录分了“层”，但依赖没有形成单向：`event`、`util`、`plugin`、`control` 都反向指向
  `agent` 或彼此交叉。头文件又把这些依赖放大到所有包含者（例如 `event_stream.h` 一被包含就带入
  `context.h`、中间件与 neograph）。
- `agent` 目录内部把“agent 执行（BaseAgent / 会话 / 节点 / 中间件）”“宿主进程（AgentHost /
  会话存储根占用 / 异步任务）”“对外 IO（HostEndpoint / AgentEndpoint / SessionRuntime）”放在一起，
  这些正是需要重新分块的地方。
- 具体问题与建议见后续各节与第 12、13 节。

## 2. 核心对象与生命周期

### 2.1 现状概要

- `AgentHost`（`agent/agent_host.h`，480 行头文件）：进程级容器。持有/管理：
  - `AgentRegistry`（`AgentNode` 表）、`roots_` / `MountedRoot`（根、归属、子代理服务句柄）、
    `agentFactory`、`maxRoots`；
  - 共享基础设施：`ioCtx_`、`hostBus_`、`threadPool()`（来自插件管理器）、`modelRegistry_`；
  - `PluginManager pluginHost_`（构造即建）；
  - `AsyncWorkManager asyncWork_` 与一组转发方法（`submitAsyncWork` / `cancelAsyncWork*` /
    `waitAsyncWorkResult` / `asyncWorkJson` / `shutdownAsyncWorks` …）；
  - 子代理委派：`spawnBatch`、`spawnOneTask`（600+ 行）、`makeSubagentConfig`、`registerSubagentService`；
  - 会话存储根独占登记 `storeRoots_`、会话占用表 `sessionOccupancy_`（唯一带 mutex 的表）；
  - 跨 agent 消息 `sendMessage` / `setMailbox` / `registerRemoteAgent` / `sendViaA2a`（A2A 桥）；
  - 对外连接：`endpoint()`（按需建 `HostEndpoint`）、`setEndpointConfig`、`controlPlane()`。
- `AgentContext`（`agent/context.h`，1125 行头文件）：30+ 个 public 字段的“服务定位器”。包含
  `agentConfig`、`middlewareHandleContext`、`bus`、`eventHub`（+ `eventHubOwned`）、`store`、
  `modelRegistry`、`sessions`（`SessionsManager`）、`usageAccountSessions`、`appendComponentInfo`、
  `toolRegistry`、`toolNames`、`builtinToolIndex`、`engine`、`toolAssembly`、`toolSourceHints`、
  `pluginManager`（+ `pluginManagerOwned`）、`sessionCancelSnapshot`、`pluginMount`、`agentId`、
  `taskScope`、`metrics`、`features`、`mediaPoints`、`promptSources`、`lastRequestTools`、
  `graphRegistry`、`graphDefinitionJson`、`resourceApplier`、`host`、`runtimeRegistry`、`controlPlane`、
  `initNotifier`、`threadPool`，以及会话工作目录覆写表、关闭标记。
- `Session`（`agent/context.h` 中约 600 行）：同时是：展示历史尾部窗口（+ 淘汰）、持久化节流队列
  （`SessionStoreHooks` 回调 + `pendingViewOps_`）、LLM 上下文唯一权威（+ JSON 文本缓存 + 消息 id）、
  直播槽（streamingView）、待注入输入（next-step / inject）、worktree 绑定、语言、取消令牌、模型名、
  用量统计（`ContextStats`）、delta 序号。
- `AgentSessionRuntime`（`agent/session_runtime.h`，373 行 cpp）：本地运行壳。把 host、端点、
  进程内 channel、客户端端点、插件加载、init、根挂载、控制面、关闭流程串起来。
  （注意与 `agent/io/host_endpoint.h` 里的 `SessionRuntime`（每会话运行时）**同名不同物**。）
- `AgentRunner`（`agent/agent_runner.h`）：统一的“引擎运行 + 中断处理 + 恢复”循环，主 agent 与
  子代理共用，用 `Hooks` 传入差异。
- `BaseAgent`（`base_agent.h` 208 行 + `base_agent.cpp` 2338 行）：构造函数创建 ioCtx / engine /
  AgentContext / event bus；`init()`（约 620 行）按步骤建模型表、事件总线、事件中心、注册节点、
  构建图、中间件、工具、插件挂载、校验；`runTurnAsync()`（约 600 行）负责一轮会话的输入、取消令牌、
  事件桥、`AgentRunner::run`、消息写回、持久化；另有 `shutdownAsync`、若干 headless 运行入口。

### 2.2 问题清单（核心对象）

| 编号 | 问题 | 位置 | 说明 |
|---|---|---|---|
| C-1 | `AgentHost` 职责过多（容器 + 共享设施 + 插件管理器 + 异步任务门面 + 子代理派生 + 会话占用 + 跨 agent 消息 + 端点 + 控制面） | `agent/agent_host.h` / `agent_host.cpp` | 头文件 480 行、cpp 2032 行；很多方法只是转发给 `AsyncWorkManager` 或 `HostEndpoint`。拆开后可让容器只做“根与节点”，其余各自独立 |
| C-2 | `AgentContext` 是公开字段的服务定位器，且带 `eventHubOwned` / `pluginManagerOwned` 等归属布尔 | `agent/context.h` | 30+ public 字段被节点、中间件、工具、插件接口表、端点、控制面直接读写；“谁拥有什么、何时置空”靠约定而不是接口 |
| C-3 | `Session` 混合 7 类状态（展示历史窗口、持久化节流、LLM 上下文、直播槽、待注入输入、worktree、语言/模型/取消令牌） | `agent/context.h` `class Session` | 单类约 600 行声明；`SessionsManager` 与 `Session` 同头文件。窗口淘汰与持久化队列耦合（“待写队列非空时不能淘汰”）使逻辑难拆 |
| C-4 | 名字冲突：每会话运行时 `SessionRuntime` 与本地运行壳 `AgentSessionRuntime` | `agent/io/host_endpoint.h`、`agent/session_runtime.h` | 两个同名近似的类型分属两层，读代码与文档时容易混淆 |
| C-5 | `BaseAgent::init` / `runTurnAsync`、`AgentHost::spawnOneTask` 体量大 | `base_agent.cpp:363`、`:1625`；`agent_host.cpp:1129` | `init` 已用 `InitStep` 清单（`after` 依赖 + 逆序回滚，`base_agent.cpp:275-360`），但步骤 lambda 全部内联在 620 行函数体里；`runTurnAsync` 约 600 行无阶段划分；`spawnOneTask` 约 630 行（详见 §15.1） |
| C-6 | `AgentConfig` 混合“可序列化配置”“运行期状态”“子代理一次性瞬时字段” | `config.h` | `currentSystemName`、`inheritedWorktreePath`、`keepProvidedSystemMessage`、`requestToolsOverride`、`toolExecutionDisabled` 等与 yaml 配置同在一个类型里；`ModelConfig` 也把连接参数、请求开关、能力位揉在一起 |
| C-7 | 中间件状态用 `graphData` 字符串键 + `std::any` 存 | `middlewares/middleware.h` `MiddlewareContext` | `graphDataKey_*` 常量十余个；含已标“已退役”的 `graphDataKey_messageCheckInfo` 未删；`ensureAnyType` 在 json/any 间反复转换 |
| C-8 | 生命周期靠弱引用约定 + io_context 归属补丁 | `agent_host.h`、`host_endpoint.h`、`agent_host.cpp` | 见 2.3。引用环已用弱引用打断，但“谁保证谁比 io_context 活得久”仍靠注释与局部补丁（`HostEndpoint::ioCtx_`）|

### 2.3 生命周期（L-1）：`SessionRuntime` 析构时触碰 asio 对象的问题（回答提问）

- **L-1**：目前 `SessionRuntime::~SessionRuntime()` 直接调用 `stopImpl()`（`session_endpoint.cpp:149`），
  `stopImpl()` 里操作 `wakeChannel_->close()`、`collectTimer_->cancel()`、
  `asyncWorksStatsTimer_->cancel()`，并调用 `onCancel("runtime_stop")`。
- 驱动循环 `SessionRuntime::run()` 由 `AgentEndpoint::getOrCreateSession` 用
  `asio::co_spawn(ex, [runtime]{ co_await runtime->run(); }, ...)` 启动，协程帧持有
  `shared_ptr<SessionRuntime>` 强引用；挂起时这个协程帧挂在 `wakeChannel_` / 定时器的等待队列里，
  而 `wakeChannel_` / 定时器又归 `SessionRuntime` 自己所有 —— 形成“自己持有的等待 → 协程帧 →
  强引用自己”的环。
- 该环只在 `stopImpl()` 关闭 channel 后、协程被调度跑完才解开。如果宿主没有把 io_context 跑到
  协程退出就销毁 io_context，协程帧会随 io_context 的处理器销毁而释放最后一个 `SessionRuntime`
  引用，此时 `~SessionRuntime()` 在 io_context 析构过程中再次调用 `stopImpl()`，触碰已销毁的
  asio 服务（channel / timer）。这违反 `AGENTS.md` §3.2 “asio 对象必须在所属 io_context 之前析构”。
- **是否有必要修**：结构上有必要，但不建议只加守卫。它是“对象所有权依赖 io_context 处理器队列”
  的根问题的表现：`AgentEndpoint` 有会话表、析构时会 `stop()` 每个运行时，但无法保证协程真的在
  io_context 销毁前跑完。重构时可以从三处任一解决：
  1. 驱动循环不再在挂起时保活 `SessionRuntime`：协程帧只持弱引用，运行期间在局部保持强引用，等待
     前释放；`wakeChannel_` / 定时器另用一个由 `AgentEndpoint` 持有的“驱动器对象”拥有。
  2. 或明确“会话运行时归 `SessionRuntimeOwner` 管理”，`HostEndpoint` / `AgentEndpoint` 析构前
     有一个**同步收尾**步骤：`stop()` 全部会话后 `ioCtx_->restart(); ioCtx_->poll();` 直到没
     有残留处理器（测试夹具里已经是类似做法），再把 `ioCtx_` 放开。
  3. 至少：`~SessionRuntime()` 不调用 `stopImpl()`（只断言已停），并在所有释放路径显式 `stop()`
     —— 但这只是把问题盖住，不推荐单做。
- 结论：**列为重构里的生命周期子任务**（第 13 节），与 `HostEndpoint::ioCtx_`、
  `AgentHost::endpoint_` 弱引用等一起整理。当前测试 8 次复跑 + 全量 45448 项未复现，不是阻塞
  发布的独立缺陷。

## 3. 会话 IO 与协议层

### 3.1 现状

- 线协议结构体集中定义在 `agent/lib/include/agentxx/agent/io/agent_io_transport.h`（878 行，60+
  个 `Wire*` 结构体 + `AgentIOTransportBase`），序列化在 `wire_protocol.h`（1078 行）/ `wire_protocol.cpp`；
  `config.h` 被 `wire_protocol.h` 包含（`ModelConfig` 参与线协议转换）。
- 服务端端点（`agent/io/host_endpoint.h` 752 行 + `host_endpoint.cpp` 1972 行 +
  `session_endpoint.cpp` 2143 行）：
  - `HostEndpoint`：连接表、关注集合、广播订阅、host tool 注册、演练路由、`publishSession` 等；
    另有 `friend class AgentEndpoint / SessionRuntime` 让两者访问内部状态。
  - `AgentEndpoint`：每根一份，会话表 `sessions_`（`SessionRuntime`）、agent 级命令处理（列/改名
    会话、模型、权限、host tool、组件清单）、订阅根总线转发 `plugin_data`。
  - `SessionRuntime`：每会话运行时，负责输入队列（含 `collect` 收集窗口）、轮次驱动、delta 重放缓冲、
    展示历史同步（完整 / 尾窗 / 增量 / 重放）、中断等待、输入记录持久化、压缩应答、后台任务段刷新、
    断线宽限。声明约 330 行、实现约 2143 行中占多数。
  - `SessionIOAdapter`：交给 `BaseAgent::runTurnAsync` 的 io 口，桥接 `SessionRuntime`。
- 客户端端点：`agent/io/agent_io.h` 的 `AgentIOBase`（请求方法返回 reqId、`pendingReplies` 由
  客户端自己维护）；`embedded_client_agent_io.h` 给 FFI / 插件通道用。
- 传输：`channel_io_transport`（进程内）、`ws_io_transport`、`jsonl_io_transport`、`AgentServer`
  （WS 服务，鉴权后交 `HostEndpoint::serveTransport`）。
- `ControlPlane` 为了复用线协议，在本进程里也建一条角色为 `Control` 的连接：命令把业务请求
  编成 `Wire*` 发给同一进程的 `HostEndpoint`，再等应答（`commands_session.cpp` 里还每 100ms
  轮询 `WireTurnResult`）。

### 3.2 问题

| 编号 | 问题 | 位置 |
|---|---|---|
| I-1 | `SessionRuntime` 一个类承担输入队列 / 会话同步 / delta 重放 / 中断 / 宽限 / 输入持久化 / 后台任务刷新，声明 330 行、实现 2143 行；`friend` 让 HostEndpoint、AgentEndpoint 直接访问彼此私有成员 | `io/host_endpoint.h`、`io/session_endpoint.cpp` |
| I-2 | 协议消息的“数据结构 + 传输抽象”混在一个命名不贴切的头里（`agent_io_transport.h` 放 60+ Wire 结构，`wire_protocol.h` 放序列化且依赖 `config.h`）；`WireDelta` 定义在 `conversation_types.h` 而不是协议头 | `io/agent_io_transport.h`、`io/wire_protocol.h`、`agent/conversation_types.h` |
| I-3 | 控制面经“控制面连接”做进程内回环：命令处理把业务参数编码成 `Wire*` → 本进程 `HostEndpoint` → `SessionRuntime` → 解码应答；等轮次结束时每 100ms 轮询 `WireTurnResult` | `control/commands_session.cpp`、`control/control_plane.cpp` |
| I-4 | `SessionRuntime::handle*` 十余个方法逐个手写参数检查 / 应答 / 回调，和 `AgentEndpoint::handle*`、`HostEndpoint::handle*` 形成三层相似的“收请求 → 判空 → 回错”模板 | `host_endpoint.cpp`、`session_endpoint.cpp` |
| I-5 | 端点 `HostEndpoint::create` 接受 `shared_ptr<AgentHost>` 并用 `host_.lock()` 访问容器；端点、根分组、容器三者析构顺序与 `io_context` 的存活关系靠 `ioCtx_` 成员与弱引用维持（见 2.3） | `io/host_endpoint.h` |

## 4. 图节点、中间件、功能埋点与提示词源

### 4.1 现状

- 节点（`agent/lib/include/agentxx/nodes/`、`src/nodes/`，约 4.7k 行）：`WrapHandleBaseNode`（`wrap_handle.h`）
  把中间件栈嵌入图节点；四个核心节点 `AgentStart` / `AgentEnd` / `ModelCall`（`modelcall.cpp`
  1360 行）/ `Toolcall`（`toolcall.cpp` 1600 行）；辅助件 `session_context.h`（会话上下文的读写
  入口 `sessionMessages` / `appendSessionMessages` / `drainPendingSessionInputs`，以及
  `updateMessagesMeta` 写图状态的影子通道）、`graph_conditions.h`、`llm_error.h`（401 行，错误分类与
  退避）、`provider_call_scope.h`。`ToolcallWrapNode` 把一次调用拆成 prepare / run / finalize，
  并支持并行安全工具批量执行（`runToolBatch`）。
- 中间件（`middlewares/`，约 6.7k 行）：框架 `middleware.h`（583 行）。`MiddlewareContext` 里
  - `handles`（`shared_ptr<BaseMiddlewareHandleInterface>` 列表）
  - `graphData`：`map<sessionId, map<key, std::any>>`，配十余个 `graphDataKey_*` 字符串常量
    （`graphDataKey_LLMTokenUsage`、`graphDataKey_summarizationFailCount`、`graphDataKey_interrupt*` 等）
    和 `jsonToValue<T>` / `ensureAnyType<T>` 的 any↔json 互转；其中 `graphDataKey_messageCheckInfo`
    的注释已写“已退役”。
  具体中间件：`summarization`（1355 行 cpp，上下文压缩）、`permission`（792 行）、
  `interrupt_ui`（825 行）+ `interrupt_presets`（555 行，中断表单的描述层词汇）、`skill`（439 行）、
  `memory_file`（303 行）、`subagent_manager`（100 行，注册 `service.subagent.execute` 总线服务）。
- 功能埋点 `feature/`（约 3k 行）：点（`ProvidePoint` / `JsonProvidePoint`）、实现（`plugin` /
  `core` 两层，按 priority）、调用（`ask` / `call`），`AgentContext::features` 一份；
  `feature/points_media.h` 被 `agent/context.h` 头文件包含。
- 提示词与资源：`agent/prompt.h` + `prompt.cpp`（646 行）静态段与模板变量；
  `agent/prompt_sources.h`（534 行 cpp）运行时段落注册表（记忆文件 / 技能清单 / 插件来源，
  由 model call 的 start 回调刷新）；`agent/resource_applier.h`（575 行 cpp）把插件声明的
  Skill / Memory / MCP 应用到中间件句柄。

### 4.2 问题

| 编号 | 问题 | 位置 |
|---|---|---|
| N-1 | `MiddlewareContext::graphData` 用字符串键 + `std::any` 保存节点/中间件跨步骤状态，靠 `jsonToValue` 模板在运行时做 any↔json 转换；键常量散在头文件，含已标退役的键 | `middlewares/middleware.h` |
| N-2 | `WrapHandleBaseNode` 模板把“中间件栈”和“节点包装”编在一起；节点还直接依赖插件（`api/plugin`）、协议（`api/protocol`）、中间件（`api/middlewares`），使节点层不能独立复用 | `nodes/wrap_handle.h`、`libsrc/nodes` 的 include |
| N-3 | `interrupt_ui.h` / `interrupt_presets.h` 是 HIL 表单的描述层定义，却放在 `middlewares/`；客户端与插件都要用它，`client` 直接 include `agentxx/middlewares/*` | `middlewares/interrupt_ui.h` |
| N-4 | `AgentContext::features`（功能埋点）、`promptSources`、`resourceApplier`、`toolRegistry` 等都是 `AgentContext` 的公开字段，经它带到节点/中间件/插件 | `agent/context.h` |

## 5. 事件中心与后台任务

### 5.1 现状

- `event/event_stream.h`（717 行）里有：`EventStreamInterface`、`EventStream<T>`（单向发布订阅）、
  `RequestResponseStream<Req,Resp>`（HIL / subagent 委派用的请求-响应 + 超时）、`TimerEventStream`、
  `EventBus`（topic → 类型擦除流、前缀订阅、同步服务 `registerService`）以及 `EventBridge`
  （`GraphEvent` → `WireDelta` + 写会话展示历史 + 发布总线事件 + tps 统计，约 300 行声明）。
- `event/hub.h` + `hub.cpp`（1548 行）：`EventHub` 是事件中心（值 / 状态 / 等待 / 投递），挂在
  `AgentContext::eventHub`，订阅 `plugin.` 前缀；其 cpp include `agent/agent_host.h`、
  `agent/context.h`、`agent/session_input_sink.h`，用它们起 headless 轮次与投递到会话。
- `agent/async_work.h`（386 行）+ `async_work.cpp`（1734 行）：`AsyncWorkManager` 挂在
  `AgentHost` 上（`unique_ptr`），管理 `AsyncWorkEntry` 任务表、每队列 FIFO 与额度、延时/超时
  定时器、等待票据 `AsyncResultTicket`、`kind = Agent|Tool` 两种任务；`AsyncWorkSpec` 是提交时
  自包含参数（继承 `SubagentInherit`、插件/MCP/Skill/Memory 清单、工作目录、权限路径、会话存储
  选项、延时/超时、通知投递方式、回调…）。`AgentHost` 上有十余个一行的转发方法。

### 5.2 问题

| 编号 | 问题 | 位置 |
|---|---|---|
| E-1 | `EventBus`（通用）与 `EventBridge`（agent 专用 UI 投影）挤在同一头文件，前者一被包含就带入 `agent/context.h`、`agent/io/agent_io.h`、`middlewares/middleware.h`、neograph | `event/event_stream.h` |
| E-2 | `event/hub.cpp:3-5` 留着 `agent/agent_host.h`、`agent/context.h`、`agent/session_input_sink.h` 三条已用不到的 include（通读证实只用到 `kInputSourceEventPrefix` 与 `InputDelivery::known`）；这两个定义在 `agent/conversation_types.h:24,397`，事件投递词汇仍依赖 agent 的共享类型头 | `event/hub.cpp`、`agent/conversation_types.h` |
| E-3 | `AsyncWorkSpec` 与 `events::SubagentBatchItem`、`AgentConfig` 的子代理字段（`tools` / `messages` / `inherit` / `model` / 权限路径 / 会话存储…）三处字段重叠，新字段要同步改三处；`AsyncWorkEntry` 把对外展示字段与内部字段（`spec`、`token`、`creatorCtx`、`wake`、`metrics`）混在一个结构里 | `agent/async_work.h` |
| E-4 | `AgentHost` 对 `AsyncWorkManager` 的十余个转发方法只是转一层，容器里同时挂插件管理器、模型注册表、事件总线、异步任务管理器、端点、控制面，像“进程服务合集” | `agent/agent_host.h` |

## 6. 插件系统（lib 侧）

### 6.1 现状

- 目录 `agent/lib/{include/agentxx/plugin,src/plugin}` 约 34k 行，其中至少三分之一是 **client 侧**
  （`client_plugin_manager.cpp` 4764、`client_plugin_ui_content.cpp` 2055、`client_plugin_manager_*`、
  `client_plugin_ui_binding`、`client_ui_surface`、`builtin_tool_renderers`、`ui_variables`，
  合计约 8.5k 行）。这些源文件由 `agent/lib/CMakeLists.txt` 的 `file(GLOB_RECURSE ...)` 编进
  `libagentxx`（`agentxx_shared` / `agentxx_static`），也就是说“客户端插件管理器 + 界面描述层”
  也在库里，只是放在 `plugin/` 目录下，和 agent 插件管理器混在一起。
- agent 侧管理器：`plugin_manager.h`（858 行）声明 `PluginManager`（继承
  `pluginxx::PluginHostLifecycle<PluginInstance>`、`enable_shared_from_this`、
  `pluginxx::DomainServices`）、`PluginInstance`、`PluginTool`、`BusBridge` 等；agent 侧实现分在
  `plugin_manager_vtable.cpp` 4113、`plugin_manager_lifecycle.cpp` 1335、`plugin_manager_runtime.cpp` 1190、
  `plugin_manager_adapters.cpp` 736、`plugin_mount.cpp` 554、`plugin_manager_domain_services.cpp` 501、
  `plugin_manager_runtime_trigger.cpp` 487、`plugin_manager_runtime_config.cpp` 425、`plugin_manager_kind.cpp`
  380 等 30 个文件（没有单独的 `plugin_manager.cpp`）；client 侧在 `client_plugin_manager.cpp` 4764
  （110 个函数）与 `client_plugin_ui_content.cpp` 2055 等。
- 挂载：`plugin_mount.h`（503 行）+ `plugin_mount.cpp`（554 行）。一个根一个 `PluginMount`，
  `Entry` 同时记：实例、`mountUserData`、挂起/冻结标志、`tools` + `toolObjects`、
  `permissionTools`、`promptKeys`、`graphNodes`、`ownsGraphDefinition` 等注册/撤销记录。
- C ABI 与 SDK：`plugin/api/plugin_api.h`（1519 行，agent 侧 10 张业务表 + 通用表）、
  `client_plugin_api.h`（611 行）、`plugin_kit.h`（633 行）、`agent_plugin_kit.h`（3960 行）、
  `client_plugin_kit.h`（1600 行）。接口表数量常量 `PluginManager::kInterfaceTableCount = 19`；
  文档与 `boundaries` 测试校验一致。
- `plugin/plugin_channel_agent_io.cpp`（319 行）：插件通道的 client 端点
  （`PluginChannelAgentIO : EmbeddedClientAgentIO`），放在 `plugin/` 而它其实是 IO 端点适配器。
- `plugin_manager_vtable.cpp` 直接 include `control/command.h`、`control/control_plane.h`、
  `control/request.h`（插件命令注册到控制面），是 `plugin → control` 的唯一入口。

### 6.2 问题

| 编号 | 问题 | 位置 |
|---|---|---|
| P-1 | agent 插件管理器与 client 插件管理器 + 界面描述层运行时同处一个目录、同一个库目标，目录看不出“端”；client 侧相关源文件约 8.5k 行 | `src/plugin/client_plugin_*`、`include/agentxx/plugin/client_plugin_*` |
| P-2 | `plugin_manager_vtable.cpp` 一个文件 4113 行实现大量接口表，类与实现强耦合（多处 `friend`），加一张表/改一个成员都要动这个巨大文件 | `src/plugin/plugin_manager_vtable.cpp` |
| P-3 | `PluginMount::Entry` 是“什么都往里塞”的聚合体（工具、权限、提示词、图节点、图定义、挂载数据、冻结与挂起标志），撤销顺序写在注释里靠人工遵守 | `plugin/plugin_mount.h` |
| P-4 | 插件管理器直接依赖控制面（注册插件命令）；插件接口表里也有 `agentxx.agent.control`。若把控制面移到更高层，插件管理器就应在更低层，经回调/注册端口接出 | `plugin_manager_vtable.cpp`、`plugin → control` include |
| P-5 | 插件侧 SDK 头很大（`agent_plugin_kit.h` 3960 行、`client_plugin_kit.h` 1600 行），且多数为 header-only 模板；每个插件都包含它 | `plugin/api/*kit.h` |

## 7. 控制面与 FFI

### 7.1 现状

- `control/`（约 9.4k 行）：`ControlPlane` 声明 313 行，类里直接列出约 50 个 `cmdXxx` 成员函数；
  实现分 `control_plane.cpp` 677、`commands_app.cpp` 1286、`commands_session.cpp` 606、
  `control_routes.cpp` 656、`control_client_io.cpp` 425、`discovery.cpp` 721、`mdns.cpp` 342、
  `identity.cpp` 543、`peer_store.cpp` 205、`control_auth.cpp` 271、`deeplink.cpp` 308、
  `uri_scheme.cpp` 384、`mcp_bridge.cpp` 272、`net_peer.cpp` 202 等。
- 控制面的做法（`control_client_io.h` 注释与 `commands_session.cpp`）：自己建一条角色为 `Control`
  的进程内连接到 host 端点，把命令参数编成 `Wire*` 消息发给同一进程的 `HostEndpoint`，
  再等 `WireReply`；`waitTurnResult` 每 100ms 轮询一次轮次结果；`lastAssistantText` 又发
  `WireGetViewMessages` 从展示历史取。`commands_*.cpp` 还直接 include `agent/context.h`、
  `agent/media_attachment.h`、`agent/io/wire_protocol.h`。
- `control/mcp_bridge.h` 的注释解释了它为什么不复用 `protocol::McpServer`（工具来源、生命周期
  不同），只实现 4 个 JSON-RPC 方法；也就是说进程内有两个 MCP 服务端实现（协议服务端与命令桥）。
- FFI（`src/ffi/` 约 5.9k 行，`include/agentxx/ffi_api.h` 694 行）：`FfiRuntime` 线程结构为
  Server-IO 线程（跑 `AgentHost` / `CodeAgent` / 端点）+ Client-IO 线程（`FfiClientAgentIO`，
  两端经 `ChannelAgentIOTransport::makePair` 直连）+ 收尾线程；调用模型为 `agentxx_ffi_call({op,args})`
  与同名具名导出函数共用一份实现；`ffi_ops.cpp` 1261 行分发各 op，`ffi_client_plugin.cpp` 882 行
  做客户端插件界面门面。`ffi_runtime.h` 里还留有已删类的 `class SessionServerAgentIO;` 前向声明。

### 7.2 问题

| 编号 | 问题 | 位置 |
|---|---|---|
| F-1 | `ControlPlane` 同时管：命令表与 50 个命令实现、HTTP 服务与路由、SSE 订阅表（加锁）、鉴权、令牌存储、局域网发现 / mDNS、设备存储、深链接、URI scheme、MCP 桥、控制面自身连接。任一项改动都碰这个大对象 | `control/control_plane.h`、`control_plane.cpp` |
| F-2 | 控制面命令在进程内绕一圈线协议（参数 → `Wire*` → `HostEndpoint` → `SessionRuntime` → `WireReply` → `CommandOutcome`），等轮次结束用 100ms 轮询。多一层转换、多一份要同步修改的字段，且轮询浪费唤醒 | `control/commands_session.cpp`、`control_routes.cpp` |
| F-3 | 控制命令实现直接访问 `AgentContext` / `BaseAgent` / `wire_protocol.h`，没有“host 对外服务接口”这层边界 | `control/commands_*.cpp`、`control_plane.cpp` |
| F-4 | 三套并行的“对外操作面”：线协议请求（`Wire*`）、控制面命令（`CommandCall`）、FFI op（`agentxx_ffi_call`），外加插件 `call_command`；各自维护参数校验与错误码映射 | `control/`、`ffi/ffi_ops.cpp`、`plugin_manager_vtable.cpp` |
| F-5 | 本地启动壳 `AgentSessionRuntime` 已被 FFI（`ffi_runtime.cpp:553`）、插件通道（`plugin_manager_runtime.cpp:623`）、本地 `mode_runners`、benchmark 共用；**例外**是 `jsonl_mode.cpp`（186 行）自建 host + `serveTransport`、自带 50ms 轮询等待，是一套重复的启动流程；远程 stdio/TUI 在 `mode_runners.cpp` 里也直接 connect | `ffi/ffi_runtime.cpp`、`agent/session_runtime.cpp`、`plugin/plugin_manager_runtime.cpp`、`client/src/io/jsonl/jsonl_mode.cpp`、`client/src/mode_runners.cpp` |

## 8. 协议（Provider / MCP / A2A / ACP）

- `protocol/` 约 11.3k 行：`openai_provider.cpp` 2554 行（Chat Completions + Responses）、
  `anthropic_provider.cpp` 748、`provider_common.h` 596（已把原先在各 provider 与 `modelcall` 里各存
  一份的通用函数集中）、`mcp_client.cpp` 2236（客户端 + 传输 + 工具封装）、`mcp_server.cpp` 1571、
  `a2a_client.cpp` 164 + `a2a_server.cpp` 780、`acp_server.cpp` 820。
- 问题：
  - **T-1** 协议层直接依赖 `AgentConfig` / `ModelConfig`（`wire_protocol.h` include `config.h`，
    `libsrc/protocol` include `api/agent` 4 处），模型连接的 DTO 与配置模型没有分开。
  - **T-2** MCP 有两份服务端实现（`protocol::McpServer` 暴露 agent 工具；`control::McpBridge`
    暴露控制命令），代码与协议细节各自维护。
  - **T-3** `openai_provider.cpp` 2554 行 / 35 个函数含两种 API 变体与 SSE 解析、错误提取；`provider_common.h`
    的文件头写“只放与具体协议无关的通用逻辑”，但其中还定义了 `chatMessagesToOpenAIJson` /
    `appendOpenAIMessagesJson` / `chatToolsToOpenAIJson` / `appendOpenAIToolsJson`（OpenAI 专用编码）以及
    `UsageDetail` / `StreamProgress` / `StreamOutputWatchdog` / `llmSendTimeout` / `streamFailureSuffix`（详见 §15.6）。
  - **T-4** A2A 桥接在 `AgentHost`（`sendMessage` / `registerRemoteAgent` / `sendViaA2a`），
    协议客户端由容器直接持有，容器又依赖 `protocol`。

## 9. 工具、util 与存储

- `tools/`（4.0k 行）：`tool.h`（`XXToolBase` 基类、行为开关）、`host_tool.h`、`share_store`、
  `subagent`、`async_tools` / `async_emit`、`git_worktree` / `worktree.h`（665 行 git worktree 封装，
  声明在头文件里）。`tools` 依赖 `api/event`(9)、`api/agent`(6)、`api/plugin`(1)。
- `util/`（3.6k 行）：`exception.h`、`observability`、`diagnostics.cpp` 472（include `agent_host.h`、
  `context.h`、`session_store.h`、`assembly_snapshot.h`）、`settings_db.cpp`（include `config_static.h`）、
  `share_store_offload.cpp`（include `config.h`、`context.h`）、`tool_result.h`（include
  `agent/media_attachment.h`）、`sqlite`、`task_scope`、`tool_args_fix`、`invisible_text` 等。
- `store/`（390 行）：`ValueStore` + `store_types`，很薄；调用方是 `AgentContext::store`。
- 问题：
  - **U-1** `util` 混入依赖 `agent` 的成员（诊断导出、share store 卸载、工具结果/附件、设置库），
    底层不“底”。
  - **U-2** `agent/media_attachment.h`（287 行）被 `conversation_types.h`、`tool_result.h`、
    `client`、控制面多处引用，是公共数据类型却放在 `agent/`。
  - **U-3** `util/diagnostics.cpp` 是跨模块汇总，却放在 `util`；它读 `AgentHost`、`Context`、
    `SessionStore`、`AssemblySnapshot` 等各层内部。

## 10. 客户端（`agent/client`，33k 行）

- 入口与形态：`main.cpp` 1398 行（三种形态都先建 `AgentHost`、`setupControlPlane`）；
  `mode_runners.cpp` 591（本地直连 / 远程 stdio / TUI，关注会话、hello / focus）；
  `config_loader.cpp` 1950（分层配置加载、YAML 解析、配置扁平）；`io/jsonl`（226 行）、
  `io/stdio`（785 行）、`io/tui`（24.9k 行）、`control`（`cli_runner.cpp` 1363、`cli_client.cpp` 552）、
  `train`（222）、`util`（425）。
- TUI：`agent_tui.h` 938 行 / `agent_tui.cpp` 3541 行，`TUIClientAgentIO` 继承 `AgentIOBase`
  同时又是整个 UI 状态的宿主：连接与请求应答表、流式项、会话列表、权限/中断表单、插件 UI、
  弹窗、侧边栏、更新检查、动画 ticker、主题与键位……`ui_components.cpp` 2967 行；`components/`
  （`message_list` 2624、`overlays` 3050、`interrupt_view` 1077 等）；`framework/`（命中检测
  `ui_hit`、动作表 `ui_action_list`、模态 `modal_container`、`tui_context` / `tui_state` / `tui_settings`）；
  `model/`（`history_window`、`message_window`、`queue_mirror`）。
- 客户端对库的包含：`agentxx/agent/io/*` 79 处、`agentxx/agent/*` 20 处、`agentxx/middlewares/*` 3 处
  （如 `interrupt_ui.h`）、`agentxx/control/*` 12 处、`agentxx/plugin/*` 6 处。
- 问题：
  - **K-1** `TUIClientAgentIO` 把“客户端协议端点 + 请求应答 + 界面状态 + 插件界面/弹窗/主题 + 更新检查”
    挤在一个类里（3541 行 cpp + 938 行头）；界面部分与连接部分无法单独测试/替换。
  - **K-2** 客户端直接 include 库的中间件与 agent 配置/类型头，库对客户端的公开边界不清；
    `agentxx-client` 目录与 `agentxx` 目录的依赖关系没有在构建上区分。
  - **K-3** `config_loader.cpp` 1950 行：配置键名、yaml 结构、默认值、校验、模型列表转换、
    插件列表合并、sides 过滤、环境变量与分层 overlay 都在这一个大文件里。
  - **K-4** `TUI` 的弹窗/覆盖层集合（`overlays.h` 896 行声明 15+ 个 overlay 类）与
    `ui_components.cpp` 2967 行渲染代码均为巨型文件，新增界面/改一处布局容易牵动全局。

## 11. 插件实现、测试与构建

- 插件目录：26 个 `agentxx_*` 插件 + 8 个 `example_*` 示例，每个插件有 `CMakeLists.txt`
  + `plugin.yaml` + 源文件；插件单独构建（`agent/script/build_plugins.*`，不随顶层 ALL）。
  小插件通常 2~4 个文件（如 `agentxx_string`：3 个源文件 + 头 + 清单）；大插件自带
  平台实现与第三方子目录（`agentxx_ggml/third_party/*`、`agentxx_paddle_ocr` 31 个文件）。
  `plugin.yaml` 里声明资源（skill/memory/mcp）与依赖；插件通过 `agent_plugin_kit.h` 的导出宏和
  接口表接入。
- 测试：`agent/test` 143k 行，单可执行 `agentxx_test` + 模块注册表；几十个测试模块（如
  `boundaries` 22、`wire_schema` 1127、`ffi_c_api` 625、`agent_host` 271、`remote_agent` 368、
  `input_delivery` 145、`rust` 模块…），几个超大测试文件：`test_client_plugins.cpp` 7808、
  `test_openai_provider.cpp` 5156、`test_filesystem_tools.cpp` 4646、`test_plugins.cpp` 4133、
  `test_mcp.cpp` 3698、`test_remote_agent.cpp` 3635、`test_tui_scroll.cpp` 3597。
- 构建：`agent/lib/CMakeLists.txt` 用 `file(GLOB_RECURSE agentxx_SOURCES ...)` 一次性收集库源，
  桌面共享库/静态库由多个 OBJECT 目标组成（MSVC 并发编译），外加内置插件可选合并。
  `client`、`benchmark`、`plugins` 各自 CMakeLists。`boundaries` 测试有 **17 条规则**
  （`test_boundaries.cpp:1886` 校验规则表数量）：规则 1 client 依赖边界（不得引用 lib/src 私有头，
  `agentxx/*` 须落在公开 include 根）、规则 2 插件只引 `agentxx/plugin/api/*` 与 `util/exception.h`、
  规则 3 lib 不依赖 client、规则 6 渲染层依赖边界、规则 13 客户端模型层边界、规则 15 用词、规则 17
  平台宏等。**缺少的是 lib 子目录之间（`event`/`util`/`plugin`/`control` → `agent`）的方向检查**，
  以及按子目录的编译目标。
- 遗留与冗余（规模可查；编号 B-1）：全仓库含 `SessionServerAgentIO` 已删类名 29 处 / 18 文件；
  `TODO|FIXME|HACK|XXX` 77 处 / 26 文件；“预留/占位/未实现”类 227 处 / 81 文件；“兼容/旧版本/遗留”
  措辞 105 处 / 40 文件；`friend` 11 处；`std::any` 61 处 / 19 文件。在允许破坏性改动的窗口里，
  这些值得清理或明确保留。

## 12. 问题汇总

按类型归并（编号对应各节）：

| 类型 | 编号 | 一句话 |
|---|---|---|
| 职责过载 | C-1, C-2, C-3, I-1, F-1, K-1 | `AgentHost`、`AgentContext`、`Session`、`SessionRuntime`、`ControlPlane`、`TUIClientAgentIO` 都是一个类包太多角色 |
| 模块/分层 | D-1..D-7（§1.2）、N-2, N-3, E-1, E-2, P-1, P-4, F-3, T-1, U-1, U-2, U-3, K-2 | `event`、`util`、`plugin`、`control` 反向依赖 `agent`；`AgentContext` 头文件把各层都带进来；客户端与库边界不清 |
| 重复与冗余 | E-3, F-2, F-4, T-2, N-1, P-2, P-3, P-5 | `AsyncWorkSpec`/子代理字段三处重叠；控制面进程内回环线协议 + 轮询；MCP 两份服务端；Retired key / 死代码 / 旧名注释 |
| 命名与文档 | C-4, N-3, §11 | `SessionRuntime` vs `AgentSessionRuntime` 同名；旧类名注释 29 处；两套“Session”前缀 |
| 生命周期 | L-1（§2.3）、L-2（§15.1）、I-5 | 会话运行时自持有 + io_context 归属；端点/根分组/容器的弱引用链与析构顺序靠约定；`initNotifier` 强捕获/裸捕获端点 |
| 构建与测试 | B-1（§11） | 库内部一个 GLOB 大目标；`boundaries` 17 条规则覆盖 client / 插件 / lib 整体边界与渲染层，但缺 lib 子目录之间的依赖方向检查；测试文件巨型 |

## 13. 重构建议与目标模块划分草案

> 原则：允许不保留旧版本 / 旧插件兼容。先做机械且低风险的（改名、移动文件、拆头文件、删死代码），
> 再做职责拆分；每一步都以测试通过为准，单独提交。

### 13.1 目标目录与依赖方向（草案）

```
base/            纯基础：文本/UTF-8、异常与取消、工具结果模型、媒体类型、sqlite 封装、通用 JSON 桥
                  (不 include 任何 agent/plugin/协议头)
model/           ModelConfig（连接/请求选项/能力拆开）、ModelProviderRegistry、
                 providers（openai / anthropic / provider_common）、token 估算
storage/         SessionStore、ValueStore、settings_db、writer_lease
core/            BaseAgent / CodeAgent、AgentRunner、AgentContext、Session、config、prompt、
                 prompt_sources、resource_applier、feature、middlewares、nodes、tools
host/            AgentHost（仅容器与根）、SharedInfra（ioCtx/线程池/模型表）、
                 AsyncWorkService、SessionClaim（存储根/会话占用）、HostMessaging、
                 AgentHost 启动壳（原 AgentSessionRuntime）与 FFI runtime 共用
io/              wire_messages.h（纯数据结构）+ wire_codec、transport 抽象与实现、
                 HostEndpoint / AgentEndpoint / SessionRuntime（改名）+ SessionIOAdapter、AgentServer
plugin/          C ABI 接口表与 kit、PluginManager / PluginMount / vtable（按表拆分文件）、
                 PluginChannelAgentIO（移到 io/）
plugin_client/   ClientPluginManager 与界面描述层运行时（现 plugin/client_plugin_* 与 ui 相关）
control/         ControlCommands（纯业务：直接调 host 服务）、ControlHttp（路由）、Discovery、
                 Identity、McpBridge、DeepLink（互相独立）
ffi/             FfiRuntime、ffi_ops、FfiClientAgentIO、导出面
client/          TUI（界面状态从连接端点拆出）、stdio、jsonl、cli_runner、config_loader
```

依赖方向：`base ← model/storage ← core ← host ← io ← control/ffi`；`client` 只经 `io`（客户端端点）
与公开数据类型依赖库；`plugin` 经 C ABI，lib 内的插件宿主实现只向下依赖 `core`/`io` 暴露的服务。

### 13.2 分步 refactor 计划（详细任务另立 history 任务）

| 步骤 | 内容 | 主要收益 | 验证 |
|---|---|---|---|
| S1 | 命名统一：`SessionRuntime`（每会话）改名（如 `SessionHost` / `SessionWorker`）、`AgentSessionRuntime` 改名（如 `LocalHostRuntime`）；清理所有 `SessionServerAgentIO` 旧名注释与 `ffi_runtime.h` 前向声明；删除已退役的 `graphDataKey_messageCheckInfo` 等 | 读代码不再两层同名；去死代码 | 构建 + `boundaries` + 全量 |
| S2 | 拆头文件：`event/event_stream.h` → `event_bus.h`（纯 EventBus/EventStream/RR/Timer）+ `agent/stream/event_bridge.*`；`event/hub.*` 与 `agent` 解耦（回调注入代替 include `agent_host.h`）；`agent_io_transport.h` → `wire_messages.h` + `transport.h`；`wire_codec` 不再 include `config.h`（模型配置转换独立） | 依赖方向清楚；编译面缩小 | 构建 + 全量 |
| S3 | 把 `util` 拆成纯 `base/` 与上层的 `diagnostics`（移到 `agent/diagnostics` 或 `host/`）、`share_store_offload`（移到 `core/`）；`media_attachment` 移到 `base/`；`interrupt_ui` 移到公共 `ui_desc/`（只依赖 base） | `base` 无反向依赖；客户端/插件可直接用 | 构建 + 全量 |
| S4 | `AgentHost` 拆分：`AsyncWorkService`（独立对象、提供自己的接口，删去 10 余转发）、`SessionClaims`（两个占用表）、`HostMessaging`（mailbox + A2A），容器保留根/节点/挂载/子代理派生与对它们的组装 | 容器变小；可单测 | `agent_host`、`async_work`、`remote_agent` 等 |
| S5 | 拆 `Session`：`ViewHistory`（窗口 + 淘汰 + 持久化队列 / hooks）、`LlmContext`（messages + ids + JSON 缓存）、`SessionMeta`（语言/模型名/worktree/取消令牌），`Session` 只做聚合门面或直接由 `SessionsManager` 组合 | `Session` 变薄；可独立测分页/节流 | `session_*`、`wire_schema` |
| S6 | 拆 `SessionRuntime`：输入队列（含 collect / pending）、同步与重放（`DeltaBuffer` + `SyncBuilder`）、`InterruptBroker`（pending / timeout / 压缩应答）、`InputLedger`（持久化输入记录）；`HostEndpoint`、`SessionRuntime` 之间以接口/回调交互，减少 `friend` | 单类 2k 行降到数个百行类 | `input_delivery`、`session_sync`、`remote_agent` |
| S7 | 生命周期收尾（§2.3）：会话运行时由显式 owner 持有，驱动协程挂起时不强持有运行时（或在析构前 `poll()` 到无残留处理器），`~SessionRuntime` 不再调 `stopImpl()`；把“asio 对象先于 io_context 析构”写进接口/断言 | 消除潜在 UAF；规则可检查 | ASan 测试循环 + 全量 |
| S8 | 控制面：把命令实现与 HTTP/发现/鉴权/深链接分离；命令实现改为直接调用 `Host` 服务接口（本进程不再编 `Wire*` 回环），`waitTurnResult` 改事件/等待票据；远程客户端仍走 `Wire` 协议 | 少一层转换；结束轮询；`control → agent` 依赖收窄 | `command_tools` 等控制面/远程测试 |
| S9 | 插件：`client_plugin_*` 与界面描述层移到独立目录/目标；`plugin_channel_agent_io` 移到 `io/`；`plugin_manager_vtable.cpp` 按接口表拆成多个文件；插件命令注册改经注册到宿主端口的回调，去掉 `plugin → control` 头文件依赖；`PluginMount::Entry` 按注册类别拆子结构 | 目录能看出端；大文件可维护 | `plugins`、`client_plugins`、`boundaries` |
| S10 | 配置与数据模型：`AgentConfig` 拆 `AgentSettings`（可序列化）与 `SubagentOverrides`（瞬时）；`ModelConfig` 拆连接 / 请求选项 / 能力；`AsyncWorkSpec` 与 `SubagentBatchItem` 合并为一份“子代理任务参数”；`AsyncWorkEntry` 拆展示视图与内部条目 | 配置不再混运行状态；字段单一定义 | `config_loader`/`ffi`/`agent_host` 等 |
| S11 | 中间件状态：`graphData` 字符串 any-map 改为类型化槽（每会话状态的类/结构或 typed key）；`nodes/wrap_handle` 的中间件依赖抽到独立 `middleware_chain` 接口，减少节点→插件/协议依赖；整理 `diagnostics` 与 `feature` 的归属 | 少魔法字符串与 any 转换 | `summarization`、`permission`、`agent` 等 |
| S12 | 客户端：`TUIClientAgentIO` 拆成“客户端端点/请求应答”+“界面状态控制器（TUIRenderState/动作分发）”+ 插件 UI 适配；“`overlays` / `ui_components` 按功能拆分；`config_loader` 按段拆分；客户端只 include 公开类型头 | 可单独测试端点与界面 | `tui_*`、`jsonl_runner`、`config_loader` |
| S13 | 构建：在现有规则 1–3（只覆盖 client / 插件 / lib 整体边界）之上，给 `boundaries` 加 lib 子目录依赖方向检查（禁用 include 方向列表），必要时按子目录拆 OBJECT 目标；把 GLOB_RECURSE 改为显式源列表（或至少加注释约束） | 防止依赖反弹 | `boundaries` |

### 13.3 风险与顺序

- 先 S1 → S2 → S3（纯搬家/改名/拆头，不改行为），再 S4 → S5 → S6（职责拆分，需逐步迁移调用点），
  最后 S7 → S8 → S9 → S10 → S11 → S12 → S13。
- 每一步单独提交并跑对应模块 + `boundaries`，整体阶段结束跑全量测试。
- 对外可见改动（FFI 符号、插件接口表、配置键、线协议）在 S2/S8/S9/S10 会同步更新文档与生成物；
  旧版本/旧插件二进制不保留兼容。

## 14. 目录与文档的对应

- `docs/zh-cn/design/index.md` §架构设计 / §代码结构目前与代码目录基本对应，但其中的图与文字仍按旧类名
  （`SessionServerAgentIO` 等）描述，重构后需同步更新；`tui.md`、`plugins.md`、`ffi.md`、
  `control-plane.md`、`ui-layer.md` 在对应模块重构时要跟着改。

## 15. 分模块细读（第二版补充与修订）

> 第二轮按模块读了实现代码（函数表、关键函数实现、include 明细、边界测试规则），把新增的
> 细节与对第一版的修正记在本节；前文相应条目已直接修订。

### 15.1 核心：BaseAgent / AgentRunner / AgentHost / Session（补 §2）

- `BaseAgent::init` 用 `InitStep{name, after, run, rollback}` 清单执行（`runInitSteps`，
  `base_agent.cpp:275-360`）：前置步骤检查、失败逆序回滚、每步耗时日志。步骤有 `config_precheck` /
  `model_registry` / `event_bus` / `feature_registry` / … / `graph_definition` / `plugin_mount` /
  `engine_build` / `bind_tools`。**清单结构本身清楚**；问题是这些步骤的 lambda 全部内联在 620 行的
  `init()` 函数体里，跨步骤共享 `tools`、`agentContext`、`config` 局部变量，难以单测与复用。
  建议把每个步骤移到文件内具名函数（或单独 `base_agent_init.cpp`），`init()` 只组装清单。
- `runTurnAsync`（`base_agent.cpp:1625-2219`，约 600 行）按顺序做：插件轮次边界
  （`flushPendingCleanup` / `onTurnBegin`）、会话与 io 绑定、`turn.start` 事件、建 `EventBridge`、
  定义 `insertMessageTip` 局部 lambda、`selectModel`、中断恢复（从图状态读 `channel_savedGraphData`）、
  UTF-8 转换与队列输入超长卸载（share store）、附件能力位检查与 `prepareMediaAttachment`、
  写用户展示消息与 `appendMessages`、`persistNow("user-input")`、发 TurnStart、建取消令牌并绑定快照、
  `AgentRunner{}.run(...)`、错误/取消提示、清图状态通道、轮次统计提示、`turn.end` 事件与
  `rolloverLeftoverNextStepInputs`、`persistNow("turn-end")`、TurnEnd 增量、`pluginMount->onTurnEnd()`、
  指标。建议拆四段：准备输入（文本/附件/卸载）、写会话与发事件、跑轮次（runner 封装）、
  轮次收尾（提示/事件/持久化/指标）。
- `AgentHost`（`agent_host.cpp` 1935 行，66 个函数）：`create` 先把 `host`、`threadPool`、
  `modelRegistry`、`pluginHost` 提前写进 `primaryAgent` 上下文（因为插件 `start` 里就可能
  `mount_root`，那时 `attachRoot` 还没发生），`attachRoot -> injectShared` 再写一遍同样的值。这是
  “容器构造 → 插件加载 → 根挂载”三阶段交错的直接表现；拆出 `SharedInfra` 后可只在一处注入。
  另：`create` 还在 `hostBus_` 上注册 `agent.spawn`、`agent.message` 两个请求-响应服务；会话占用表带
  `mutable std::mutex`（唯一跨线程表）；`unmountRoot` 用 `PendingClose` + `scheduleShutdownAsync`
  把销毁投递到容器 io 线程，任务捕获容器强引用。
- `Session`（`context.cpp:234` 起）：`~Session()` 在 io 线程上 `flushPendingViewOps()`，非 io 线程
  直接丢弃并记警告；`appendViewMessage` 同时改窗口、`msgIndex_`、`pendingViewOps_` 与
  `maybeEvictViewWindow`；`updateViewMessage` 不在窗口时只写库；直播槽另占 `msgIdCounter_`。
  `SessionsManager::getOrCreate` 与 `getOrCreateAsync`（`context.cpp:981-1073`）各有约 50 行
  相同的恢复代码（`normalizeToolViewArgs`、`setViewWindowCap`、`restoreWindow`、
  `replaceMessagesFromJson`、`setStoreHooks`、用量/标题恢复）——拆 `Session` 时先把这段提成
  `restoreSessionFrom(loaded)`；`makeSessionStoreHooks`（匿名命名空间）把 `SessionStore` 与
  `Session` 绑在一起，拆分时应归到持久化适配层。
- **L-2（新问题）**：`AgentContext::initNotifier` 的注释（`context.h:1188-1195`）明确要求
  “捕获的只能是 client 端点的弱引用”，但 `session_runtime.cpp:97` 用 `[clientIO]` 强捕获
  `shared_ptr<AgentIOBase>`，`ffi_runtime.cpp:468` 用 `[this]` 裸捕获 `FfiAgentRuntime`；两处都在
  初始化后没清空。若 agent 上下文比 client io_context 活得久，回调持有的端点会在 io_context
  销毁后才析构（正是注释里描述的 channel 访问已销毁 asio 服务的场景）。归入 S7 一起改：写成
  弱引用，或在 `finishMain` / FFI 的 stop 里清空 `initNotifier`。

### 15.2 IO 与协议（补 §3）

- `HostEndpoint::dispatchMessage`（`host_endpoint.cpp:1569-1684`）：`std::visit` 里用两组
  `is_same_v` 列表 + `if constexpr` 链（9 种 agent 级消息、11 种会话级消息）逐类转发；每加一种消息
  要改两处列表并保持同步。建议用静态分发表（消息类型 → 作用域 + 处理入口），或至少一个
  `constexpr` 谓词集合。
- `SessionRuntime` 里的大函数：`handleUserInput`（1040-1272，232 行）、`sendFocusState`（290-451，
  161 行）、`handleListDir`（1536-1675，139 行）、`run`（2010-2182，172 行）；`handle*` 系列共 11 个
  方法重复“判空 / 取 sender / 回错”的骨架。这些就是 S6 拆分时的边界。
- `SessionIOAdapter`（`session_endpoint.cpp:86-127`）很薄，只做 `sendToPeer` / `handleInterrupt` /
  `interruptTimeout`，确认它是 BaseAgent 与 `SessionRuntime` 之间唯一接口，S6 拆分时保留它。
- wire 编解码：`wire_protocol.cpp` 1073 行按消息类型成对写 `toJson/fromJson` 与
  `serialize/deserialize`；`wire_schema` 测试由生成物校验字段，改动时按现有生成流程。
- `handleHello` 先回 `WireHelloAck` 再发主程序事件与日志；`loadedPluginInfos()` 在握手时从
  `host->pluginHost()` 取插件表；ack 能力表里再按客户端能力追加 `kCapHostTools`。

### 15.3 事件中心（补 §5）

- 通读 `hub.cpp`：47 个成员函数里没有出现 `AgentHost` / `AgentContext` / `SessionInputSink`；实际只用
  `agent::kInputSourceEventPrefix` 与 `InputDelivery::known`（`conversation_types.h:24,397`）。所以
  E-2 改为：**三条 include 是多余的**（`agent_host.h`、`context.h`、`session_input_sink.h`），但事件
  投递词汇（`InputDelivery`、来源前缀）定义在 agent 头里，`event → agent` 的类型依赖仍在。修法：把
  这两个定义挪到公共类型头（`base/` 或 `event/`），并删除多余 include。
- `EventBridge` 实现占 `event_stream.cpp` 主要部分（`handleChannelWrite` 442-794 约 350 行、tps 统计、
  token 估算与总线发布），负责 UI 增量与展示历史写入、tps 指标、总线事件三类工作；归到
  `agent/stream/` 后建议再按“流式段 / 展示写入 / 速度统计 / 总线发布”拆开。
- `EventHub` 通过 `EventTarget.deliver` 回调投递，适配点在建 `watch` 的调用方（host / 端点）；这一
  方向是清楚的，保留。

### 15.4 插件（补 §6）

- `plugin_manager_vtable.cpp` 113 个函数、4113 行；开头是通用模板 `asyncTableCall` /
  `asyncScopedTableCall` / `guardVtableCall`，后面各表按“入口校验（spec / 参数）→ 投递到 IO 或插件
  线程 → `TableOpError` 转 FAILED / OK”套模板实现，模式统一；按表拆文件（每表一个 cpp，共享内部头）
  是低风险改动。
- `plugin_manager` 实现文件分布（第二轮核对）：vtable 4113、lifecycle 1335、runtime 1190、
  adapters 736、domain_services 501、runtime_trigger 487、runtime_config 425、kind 380、dispatch 207、
  points 187、capability 160、net 153、broadcast_bridge 134、plugin_mount 554；client 侧
  `client_plugin_manager.cpp` 4764（110 个函数）、`client_plugin_ui_content.cpp` 2055。§6.1 已修正。
- 插件通道：`plugin_manager_runtime.cpp:623-690` 每个通道用 `AgentSessionRuntime::create`，带
  `skipInit=true`、`host=host`、`loadPluginsInHost=false`、`autoRequestComponents=false`，
  `onServerReady` / `onStopped` 回调驱动通道事件；确认 `AgentSessionRuntime` 是共享的运行壳。
- 客户端插件：`overlays.cpp` 用 `ctx_.pluginManager->uiRegistrySnapshot()`，但 include 的是
  `agentxx/plugin/plugin_manager.h`（agent 侧管理器头，疑似应换成 client 侧头）——这是
  “client → lib 内部头”依赖的一个实例（D-6）。

### 15.5 控制面与 FFI（补 §7）

- `commands_app.cpp` 1300 行、33 个函数（26 个 `cmd*` 与若干参数辅助函数）：除 `cmdApp*` / `cmdModel*` / `cmdTool*` / `cmdAsync*` / `cmdEvent*`
  外，`cmdLanDevices` / `cmdLanStatus` / `cmdLanSend` / `cmdLanInfo` / `cmdLanHelp` / `cmdLanTokenList` /
  `cmdLanTokenIssue` / `cmdLanTokenRevoke` / `cmdLanPeersAdd` / `cmdLanPeersRemove` 共 10 个局域网命令也
  写在同一文件（`commands_app.cpp:594` 起）；`commands_session.cpp` 606 行、24 个顶层函数。S8 可按
  app / model / tool / async / event / lan / session 分文件，LAN 命令归 discovery 子模块。
- `control_routes.cpp` 656 行 7 个函数：`installRoutes`、`handleFallback`（195-558，约 360 行，含
  `/active`、`/help`、`/cli` 等分支）、`handleStream`（SSE，558 起）；鉴权 `parsePeerAuth` 与
  `writeJsonResponse` 也在此。S8 的路由再分（HTTP 路由与 SSE 拆开）。
- FFI：`FfiAgentRuntime::buildConfigs`（`ffi_runtime.cpp:159` 起）手写把 JSON 配置转成 `AgentConfig`
  （workDir / language / 权限路径 / skills / memoryFiles / MCP / plugins / models / interruptTimeout），
  与 `config_loader.cpp`（YAML → `AgentConfig`）、`config_writer`（`AgentConfig` → yaml）、
  `AgentConfig::validate` 并存 —— 第四处配置翻译点，放 S10 统一。
- `ffi_runtime.cpp:468` 的 `initNotifier = [this]` 见 §15.1 L-2。
- `ffi_ops.cpp` 37 个 op（`input.*`、`model.*`、`session.*`、`context.*`、`permission.*`、`interrupt.*`、
  `host_tool_*`、`plugin_data_up`、`delta.batch`、`language.*`、`cli.exec`、`client.ui.*`），与 `Wire*`
  请求种类、控制面命令几乎一一对应，证实 F-4 的三套操作面重叠。

### 15.6 协议（补 §8）

- `provider_common.h` 文件头写“只放与具体协议无关的通用逻辑”，实际还定义了
  `chatMessagesToOpenAIJson` / `appendOpenAIMessagesJson` / `chatToolsToOpenAIJson` /
  `appendOpenAIToolsJson`（OpenAI 专用编码）以及 `UsageDetail`、`StreamProgress`、
  `StreamOutputWatchdog`、`llmSendTimeout`、`streamFailureSuffix`。建议把 OpenAI 编码移回
  `openai_provider.cpp`（或 `openai_wire.h`），`provider_common.h` 只留通用统计与看门狗。
- `openai_provider.cpp` 2554 行 / 35 个函数、`anthropic_provider.cpp` 748 行 / 14 个函数；
  `mcp_client.h` 同时有 `McpClient`、`McpClientTool`（`XXToolBase` 子类）与 `StdioTransport`；
  `mcp_server.h` 定义 Tool / Resource / Prompt 三类实体与 `SSEClient` / `SubscriptionEntry`；
  `a2a_server.cpp` 780 行 / 32 函数、`acp_server.cpp` 820 行 / 44 函数。
- 注释说明了 `control::McpBridge` 为什么不复用 `protocol::McpServer`（工具来源与 HTTP 挂载点不同），
  两份实现是有意的；保留时可在 S8 把两者共用的 JSON-RPC 小工具提取出来。

### 15.7 工具、util、store（补 §9）

- `tools/subagent.cpp` 586 行 4 个函数；`worktree.h` 665 行声明；工具基类 `XXToolBase` 行为开关在
  `tools/tool.h`。
- 客户端 `client/io/tui/components/message_list.cpp` include `agentxx/util/share_store_offload.h`，
  说明 `util` 里的 `share_store_offload` 其实是 agent 侧卸载逻辑，客户端引用它就把 `agent` 依赖拖进
  TUI。S3 把它们移出 `util` 后，客户端只依赖纯基础头。

### 15.8 客户端（补 §10）

- `main.cpp` 1398 行：静态辅助 `startRuntimeIdentity`、`resolveServerPassword`、`setupControlPlane`、
  `ensureModelConfigured`、`applyPluginListConfig`、`applyServerRuntimeConfig`、
  `dumpDiagnosticsAndExit`、`dumpConfigAndExit`、`validateStartupConfig`，`main()` 在 702 行；include
  了 `agentxx/protocol/acp_server.h`、`agentxx/agent/agent_host.h`、`assembly_snapshot.h`、
  `control/control_plane.h`、`plugin/client_ui_content.h`、`util/diagnostics.h`、`util/settings_db.h`。
  它实际上是所有运行形态的组合根，建议 S12 把每种形态的装配拆成 `bootstrap/*.cpp`。
- `mode_runners.cpp` 591 行：本地直连走 `setupLocalUnifiedDirect`（用 `AgentSessionRuntime`）；
  远程 stdio/TUI 直接 `connect` + 关注会话；本地与远程启动逻辑分开但都堆在一个文件。
- `config_loader.cpp` 1950 行：20 个文件内函数（YAML 读/合并、env 解析、`warnLegacySectionKeys`、
  `loadLayeredConfig` 等）。`warnLegacySectionKeys` 是旧配置键告警——允许破坏性改动时可以删。
- `TUIClientAgentIO`（`agent_tui.h:219` 起）约 184 行成员声明、`agent_tui.cpp` 3541 行 / 103 个函数；
  `overlays.cpp` 3050 行、`message_list.cpp` 2624 行 / 65 函数、`ui_components.cpp` 2967 行 / 42 函数。
  TUI 内部已抽 `framework/`（命中、动作、模态、状态、设置）与 `model/`（历史窗口、消息窗口、队列镜像），
  可以继续把 `TUIClientAgentIO` 中的插件 UI / 弹窗 / 侧边栏 / 更新检查移入对应组件，只留连接与请求应答。
- `jsonl_mode.cpp` 186 行：自建 host + `host->endpoint()->serveTransport`，等待用 `waitFor` 每 50ms
  轮询、`kDrainTimeout` 300 秒；没有用 `AgentSessionRuntime`，是本地运行壳之外的一条重复启动路径。
- `stdio`：`StdIOClientAgentIO` 包含 logSink、控制台状态自检、流式打印状态、`helloAckSeen_` 重连逻辑；
  785 行可接受。

### 15.9 插件实现、测试与构建（补 §11）

- 插件样例 `agentxx_planning`：4 个文件（`agentxx_planning.cpp` 1262 行、头 22 行、`plugin.yaml` 21 行、
  `CMakeLists.txt` 101 行），`plugin.yaml` 声明 `name/version/description/entry/depends/sides/interfaces`
  （`require`/`optional`）；双端插件同时导出 agent 与 client 入口。`plugins/CMakeLists.txt` 逐插件有
  `AGENTXX_ENABLE_PLUGIN_<NAME>` 选项、平台 gate 脚本 `agentxx_plugin_platform_gate`，插件只依赖纯
  C ABI 头；编译较慢的插件默认关闭（如 ggml）。
- `boundaries` 实际有 17 条规则，其中规则 1 client 依赖边界（不得引用 lib/src 私有头；`agentxx/*` 必须
  存在于 lib/include 或 client/include 根）、规则 2 插件只许引用 `agentxx/plugin/api/*` 与
  `util/exception.h`、规则 3 lib 不得依赖 client、规则 6 渲染层依赖边界、规则 13 客户端模型层边界、
  规则 15 用词、规则 17 平台宏。**整体外边界已有自动检查；缺的是 lib 子目录之间的方向检查**，
  以及按子目录拆分编译目标（见 §11 修正）。
- 测试模块按 `agent/test/test.cpp` 注册表集中登记（`run("agent_host", ...)` 形式）；夹具由
  `agent/test/include/agentxx-test/{core,plugin,client}` 组织；大文件见 §11。

