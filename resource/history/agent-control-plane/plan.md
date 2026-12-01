# 计划：agentxx 控制面（CLI / HTTP / MCP / 深链接 / 局域网发现）

> 相关：任务卡片见 [index.md](index.md)，实施记录见 [work.md](work.md)。
> 参考实现：`mymusic/docs/shareAndControl.md`（局域网协议）、`mymusic/cli/README.md`（命令行）、
> `mymusic/lib/manager/cli/`（`/cli` 路由与命令表）。

## 1. 背景

### 1.1 现在缺什么

agentxx 只有两种对外通道：

- **WebSocket 通话协议**（`/agent`，`agent/lib/src/agent/io/agent_server.cpp`）——给自带的 TUI/CLI
  客户端用，握手、会话、增量、中断都在一套 `Wire*` 消息里；
- **FFI**（`agent/lib/include/agentxx/ffi_api.h`）——给别的语言把 libagentxx 嵌进自己进程用。

除此之外没有任何"外部程序驱动一个正在运行的 agentxx"的入口：

| 想做的事 | 现在怎么做 | 问题 |
|---|---|---|
| 脚本发一条指令看结果 | 自己起 `agentxx jsonl` 接管 stdin/stdout | 不能连已经在跑的进程；每跑一次新建一个 agent |
| 让 AI 客户端（Claude Desktop、IDE）用 agentxx | 没有 MCP 服务端入口 | `McpServer` 已实现且有测试，但没有对外端口 |
| 从浏览器/桌面快捷方式触发一次对话 | 没有链接入口 | 无 |
| 同机多开时找到"那个跑着项目的 agentxx" | 无 | 只能靠端口记忆或 `ps` |
| 从手机/另一台机器发一条指令 | 无 | 无 |
| 把 musicxx 正在放的歌作为上下文 | 无 | 两个生态完全隔离 |

### 1.2 要实现什么

1. 仿照 musicxx 做 **CLI + HTTP + MCP + 深链接** 四条控制入口；
2. 加入 musicxx / lumenxx 的「共享与控制」局域网发现（同一种 mDNS 服务）；
3. 命令行经局域网发现别的设备上的 agentxx / musicxx / lumenxx 进程，并向它们发命令；
4. agentxx 支持单机多进程共存，所以 **每个进程的 agent 端一个 app runtime ID**；
5. 命令行能列出这些 ID，并按 ID 连接、发送命令；
6. 新增 `server` 配置段（`host` / `agentServer.public` / `agentServer.password`），`/agent` 对本机来源免密；
7. FFI 增加一个执行 CLI 命令的入口（同步导出 + 异步 op）；
8. 插件接口表 `agentxx.agent.control`：注册、注销、调用命令，与内置命令同一张表。

### 1.3 本轮确定的调整

| 调整 | 决定 |
|---|---|
| 命令行的名字 | 就用 `agentxx cli`，**不新增** `agentxx-cli` 可执行文件；原来 `agentxx cli` 的 stdio 交互模式改名为 `agentxx stdio` |
| 局域网里的应用名 | `appType = 3`，对外名字 `agentxx`（`/active` 的 `app` 字段与命令行显示统一用它） |
| 谁来启动控制面 | 全部由 **agent 端**在启动时一并建好（HTTP / MCP / 深链接接收 / 局域网发现），client 端不参与；控制面本身不做开关，默认全开 |
| 深链接由谁响应 | 由本机 agent 端的"接收进程"选目标后转给目标 runtime 执行，规则见 3.8（多进程下必须确定，不能猜两次） |
| FFI 执行命令 | 新增"在嵌入方程序里执行一条 CLI 命令并拿回结果"的入口：一个同步导出函数（给 app 自己的服务线程用）+ 一个异步 op（3.3.2） |
| 服务段配置 | 新增 `server` 配置段：`server.host`（等同 `--host`，整个服务的监听地址）、`server.agentServer.public`（`/agent` 是否允许非本机连接）、`server.agentServer.password`（等同 `--password`，取代 `--token`） |
| `/agent` 的本机免密 | 来源是本机（回环或本机网卡地址）时直接通过，不校验密码；非本机才看 `public` 与密码 |
| 插件接口 | 新增一张 agent 业务表 `agentxx.agent.control`（注册 / 注销 / 调用命令），把插件提供的命令与内置命令放进同一张命令表；插件也能调用任何命令（3.14） |

### 1.4 不做的代价

- 自动化、脚本、CI 只能"每次新起一个进程"，会话不连续、模型与插件重复初始化；
- 无法作为 MCP 服务端被 AI 客户端使用，等于放弃了当前最直接的接入方式；
- 单机多进程（本项目明确支持的用法）没有可辨识的身份，用户和工具都分不清谁是谁；
- 与 musicxx / lumenxx 同处一个局域网却互相看不见，跨应用联动没有起点。

## 2. 现状调查

### 2.1 运行形态与入口

`agent/client/main.cpp` 解析出六个运行形态（`tui` / `cli` / `server` / `jsonl` / `acp` / `train`），
参数有 `--config` `--env` `--agent` `--token`（本轮改名 `--password`）`--model` `--host` `--port` `--session-id`
`--dump-config` `--dump-diagnostics`。与本任务相关的三处：

- **`server` 模式**（`main.cpp` 的 `if (mode == "server")` 段）：建 `CodeAgent`，建
  `agentxx::agent::io::AgentServer::Config`（`http.address = srvHost`、`http.port = srvPort`、
  `token = agentToken`），在 agent 的 `ioCtx` 上 `server->start(executor)`。默认 `127.0.0.1:7007`。
- **本地 `tui` / `cli`**（`mode_runners.cpp`）：`setupLocalUnifiedDirect()` 经
  `AgentSessionRuntime::create()` 把客户端端点（`TUIClientAgentIO` / `StdIOClientAgentIO`）与
  `SessionServerAgentIO` 用 `ChannelAgentIOTransport::makePair()` 直连；会话 id 由
  `generateUniqueSessionId()` 每次启动新生成。
- **远程客户端**（`--agent ws://…`）：`runRemoteTui()` / `runRemoteCli()`，客户端用
  `WsAgentIOTransport` 连到 `server` 模式的 `/agent`。

现在 `cli` 这个名字被 stdio 交互模式占着，与"控制命令行"冲突，所以本轮改名（见 3.6）。
改完后受影响的既有文档：`README.md`、`docs/zh-cn/design/index.md`、`configuration.md`、
`benchmark.md`、`tui.md` 里的 `agentxx cli` 字样要一起改成 `agentxx stdio`。

结论：没有任何"本机命令入口"；`server` 模式的端口是给完整界面协议用的，不是给脚本用的。

### 2.2 会话端点与消息类型

- `SessionServerAgentIO`（`agent/lib/include/agentxx/agent/io/session_server_agent_io.h`）：
  一个 `sessionId` 一个控制器，1:N 多客户端；`attachClient()` / `detachClient()` /
  `hasAliveClient()` / `broadcastToClients()`；持有 delta 环形缓冲，重连时增量重放；
  `stop()` 通过 `dispatch` 回到自己的 executor 执行。
- 会话驱动关系：`BaseAgent::runTurnAsync(sessionId, userInput, io, …)` 必须有一个
  `AgentIOBase` 端点接收增量；控制器就是那个端点（`run()` 循环从 `getInput()` 取输入）。
  **一个会话同一时刻只能有一个驱动循环**（`events.md` 的 `SessionInputSink` 一节）。
- `wire_protocol.h` 的 `MsgType` 已经覆盖了控制面需要的大部分动作：
  `user_input`、`cancel`、`select_model`、`get_model`、`list_sessions`、`switch_session`、
  `compact_context`、`get_context`、`get_view_messages`、`get_permission_state`、
  `set_full_auth`、`clear_message_queue`、`remove_queue_item`、`interrupt_and_run_next`、
  `interrupt_response`、`rename_session`、`add_model`、`remove_model`、`list_dir`。
- `AgentServer::getOrCreateController()` 是 **私有** 的；控制面若按会话发起命令，需要一个访问入口。
- `/agent` 的鉴权在 `serveTransport()` 里、收到 `WireHello` 之后：
  `authOk = config_.token.empty() || hello->token == config_.token`；失败回 `WireHelloAck{ok=false}` 后关闭。
  `handleWs()` 能拿到 `ws.next_layer().socket().remote_endpoint()`，但当前没有把对端地址往下传——
  本机免密需要这一步。
- 宽限期规则（`session_server_agent_io.cpp` 的 `onDisconnect`）：只有在
  `!hasAliveClient() && turnActive` 时才启动 grace 定时器。`hasAliveClient()` 还决定
  "中断过期通知"与"后台任务统计推送"是否发送。

### 2.3 已经存在、可以直接用的协议服务端

| 类型 | 位置 | 现状 |
|---|---|---|
| `agentxx::protocol::McpServer` | `agent/lib/include/agentxx/protocol/mcp_server.h` | JSON-RPC + HTTP/SSE + `runStdio()`；`addTool/addResource/addPrompt`；`test_mcp` 已覆盖 stdio 与 HTTP 两种传输 |
| `agentxx::protocol::StdioAcpServer` | `acp_server.h` | 已在 `acp` 模式使用 |
| `agentxx::protocol::A2aServer` | `a2a_server.h` | 有实现与测试，未接到客户端 |

结论：MCP 面不需要新写协议实现，只需要把命令表映射成工具，并把 `McpServer` 挂到控制面端口上。

### 2.4 FFI 的 op 层（命名参考）

`agent/lib/src/ffi/ffi_ops.cpp` 已有一张 op 表，名字是"域名.动作"：

```
input.send  input.cancel  input.queue.clear  input.queue.remove  input.queue.run_next
model.list  model.select  model.add  model.remove
session.list  session.switch  session.rename  session.compact
context.get  context.view_page  components.get  permission.get_state
permission.set_full_auth  fs.list_dir  interrupt.respond  hosttool.*  plugin.data_up
delta.set_batch  language.get  language.set
```

每条 op 带完成方式（`FfiCompletion::Ack` / `TypedResponse` / `Local`）、默认超时与错误码。
这些 op 操作的是 FFI 自己的 `FfiClientAgentIO` 与 `FfiAgentRuntime`（它自建一个
`CodeAgent` + `SessionServerAgentIO`，见 `ffi_runtime.h` 的线程说明），不能直接套到
`AgentServer` 的控制器上。

FFI 导出面现状（以 `ffi_api.h` 与 `agent/lib/ffi_symbols.map` 为准）：`AGENTXX_FFI_API_VERSION`
为 **5**，共 **24** 个导出符号（基础 15 个 + `agentxx_ffi_client_ui_*` 9 个）。规则是
"新增能力只加 op，不再加符号"，例外只有"嵌入方专用、入参结构固定"的组；本轮的执行入口走的
正是这个例外（3.3.2）。

结论：**命名与字段沿用**（外部看到的名字与 FFI 一致），实现另写一层控制面客户端端点，
不复用 FFI 内部的 pending 表与调用队列。

### 2.5 事件中心与总线

- `EventHub::publishValue()` 写入记录；`attachBroadcasts()` 之后同一个名字会广播到总线
  （`plugin.*` / `agentxx.agent.*`）。
- `EventBus::listenPrefix(prefix, handler)` / `unlistenPrefix(id)`（`event_stream.h`）
  可以按前缀收广播，正好用来把事件中心的值转成事件流。

结论：事件流用总线前缀订阅实现，不改 `EventHub` 的存储与等待逻辑。

### 2.6 网络与系统工具

| 用途 | 现成能力 | 缺口 |
|---|---|---|
| HTTP 服务 | `utilxx::HttpServer`：`router().add(path, httpMethodIndex(verb), handler)`、`addSseRoute`、`addSsePostRoute`、`enableWebSocket`、`startAsync(executor)` | 无 |
| HTTP 客户端 | `utilxx::HttpClient::requestAsync` / `requestSseAsync`（逐块回调） | 无 |
| UDP / 组播 | `utilxx::UdpSocket`：`open` / `openSync` / `recv` / `sendTo` / `joinMulticast`，`reuseAddress` 默认开 | 缺组播 TTL（mDNS 要求 255）与 `SO_REUSEPORT`（macOS 多进程绑定 5353） |
| 机器标识 | `utilxx::getDeviceId()`（Linux machine-id / Windows MachineGuid / 主机名 的 MD5，32 hex） | 无 |
| 临时目录 | `std::filesystem::temp_directory_path()`；`AgentConfigStatic::defaultDataDir()` 在无主目录时就回退到它 | 无 |

`addSsePostRoute` 对同一路径**优先于**普通 router 处理器，因此流式命令不能和 `/cli` 共用
同一个 POST 路径，事件流要单独一条 `GET /cli/stream`。

### 2.7 配置与文档约束

- 键读取在 `agent/client/src/config_loader.cpp`；每个键必须在 `docs/zh-cn/design/config-keys.md`
  登记归属（生成物，测试模块 `config_keys` 校验），没登记会让测试失败。
- 分层加载（overlay + base）、`${VAR}` 展开、列表段 `{overwrite, list}` 规则已在
  `docs/zh-cn/design/configuration.md` 写明。
- `boundaries` 模块扫描注释与文档用词、分层规则、接口表清单；新增的库代码不能包含
  `agent/lib/src/**` 里的私有头，客户端也不能包含库的私有头。

本轮只新增 3 个键（`server.host` / `server.agentServer.public` / `server.agentServer.password`，
见 3.12），每个都要改加载器、生成键目录、登记归属。除此之外不加开关类键：开关在早期只会
带来"配错了看起来像坏了"的排障成本，行为固定下来，以后确实需要再加。

### 2.8 musicxx / lumenxx 的协议（对照）

来源：`mymusic/docs/shareAndControl.md`、`mymusic/cli/README.md`、`mymusic/lib/manager/cli/`。

**发现**

- 服务类型 `_boolxx-service._udp`；实例名形如 `boolxx musicxx service-<安装 ID 前 8 位>`。
- TXT：`cid`（必需）、`httpPort`（必需）、`appType`（0 未知 / 1 musicxx / 2 lumenxx，见
  `mymusic/lib/share/manager/NetServer.dart:75`）、`ver`、`uid`、`name`、`viewName`、`plat`、
  `lanType`、`ctrlType`。
- TXT 不可改：设备信息变化要"停服务 → 重新注册"，参考周期 30 秒。
- 存活：每 30 秒 `GET /active`（3 秒超时）；7 分钟无任何通信判离线；`lost` 后 90 秒才清理；
  清理定时器 60 秒。
- 端口默认 0（随机），客户端必须用发现到的端口。

**接口**

| 路由 | 用途 |
|---|---|
| `GET /active` | 设备信息 + 存活探测（统一响应 `{code,data,tip}`） |
| `GET /help` | 纯文本用法说明，不过鉴权 |
| `POST /control` | 远程控制指令（`{"id":N,...}`，id 表见其文档 §9） |
| `WS /connectEvent` | 播放状态事件 |
| `GET /parseSrc`、`GET /getSrc` | 媒体共享取流 |
| `POST /listenTogether`、`WS /ws/listenTogether` | 同步播放 |
| `GET/POST /cli`、`GET /cli/ping`、`GET /cli/list` | 命令面（自描述） |
| `POST/GET/DELETE /mcp` | MCP（Streamable HTTP） |
| `GET /auth/token` | 申请授权密令 |

**鉴权**（其文档 §5.2）：本机来源直通；同账号靠 `sign = MD5(固定 key + uid)`；否则要授权密令
（`Authorization: Bearer` / `X-Musicxx-Token` / `Token` / `?token=`）；`ctrlType=2` 时对本机
弹窗询问（30 秒），同一来源合并、不同来源排队、上限 8；`ctrlType=3` 公开。

**命令面约定**

- `POST /cli` 三种请求体归一成同一次调用：`{"cmd","args"}`、`{"uri":"musicxx://…"}`、
  `{"argv":[…]}`；
- 响应只有一种格式 `{ok, cmd?, data? | error?}`；命令本身失败仍是 HTTP 200 + `ok:false`；
- `/cli/list` 由主进程自描述，命令行不硬编码命令表；
- 命令行连别的设备用 `--host` / `--port` / `--token`，`auth token` 只打印不写盘。

**结论**：agentxx 走"同一种发现、同一套 `/active` 结构、同一套 `/cli` 响应形态"，
声明 `appType=3`、名字 `agentxx`；不使用 `sign`（agentxx 没有账号体系），跨设备只认令牌。

### 2.9 插件接口与能力表（本轮要扩展的对象）

- **接口表约定**（`plugin_api.h` / `plugin_iface_meta.h`）：每张表四件套 `IID` / `struct_size` /
  `VERSION` + `MIN_VERSION` / `BASELINE_SIZE`；只能表尾追加成员，重排/改签名/删成员要换 IID；
  读取用 `ifaceHas`。agent 侧共 **18 张**（9 通用 + 9 业务：`agent_tools` / `agent_permission` /
  `agent_session` / `agent_model` / `agent_prompt` / `agent_resources` / `agent_graph` /
  `agent_mount` / `agent_runtime`），`plugin_manager.h` 的 `kInterfaceTableCount = 9 + 9`。
- **异步操作约定**（`plugin_api.h` 文件头）：带结果的成员返回 `PluginxxOperatorHandle*`：
  NULL = 未受理（原因写 `error_out`，回调不会被调）；非 NULL = 已受理，结果经回调**恰好一次**
  交回，回调在**插件自己的执行线程**上发出；`cb = NULL` 表示只受理不回程；同一实例按受理顺序
  执行（FIFO）；可用 `pluginxx.cancel.op_cancel` 取消。`register_tool` / `call_tool` 已经走这套。
- **能力（capability）**：框架已有一等支持（`pluginxx/host/capability_registry.h`）。主程序在
  `agentxx_capability_ids.h` 里声明应用能力，插件只能给它们登记实现行；插件也可以声明自己的
  `plugin.<插件 id>.<短名>`。能力有实现行数、合并方式、阶段（`CapabilityDecl` / `CapabilityImpls_e` /
  `CapabilityMerge_e` / `CapabilityPhase_e`）。调用在 C++ 侧是 `capabilityAsync` / `capability` 一组
  （`agent_plugin_kit.h`）。
- **广播与事件**：`agentxx_broadcast_ids.h` 列主程序声明的频道；插件自建频道用短名，主程序补成
  `plugin.<插件 id>.<短名>`；事件中心会自动把 `plugin.*` 广播收进记录（见 `events.md`）。
- **注册时机**：agent 级的注册（工具、权限、提示词、图、资源、MCP 服务器、节点）只能在插件
  `mount` 回调里做；在 `start` 里做会返回 `AGENTXX_RESULT_ERR_NO_AGENT`。
- **多实例**：同一动态库可以被多个 agent 各建一份实例；禁止可变全局，实例状态只放实例堆块，
  回调经 `spec.user_data` 恢复。

结论：插件已经能"提供一个值、一条工具、一个频道"，但**没有"声明一条带参数的命令"**这一层，
也没有把插件能力直接暴露给 HTTP / MCP / 命令行 / FFI 的入口。控制面这一轮补的就是这两件事，
不另造执行引擎（3.14）；为此新增一张业务表 `agent_control`，agent 侧从 18 张变 19 张（3.14.7）。

## 3. 方案

### 3.0 总览

```text
                   agentxx 控制面（一个 agentxx 进程内，agent 端启动）

   agentxx cli ──┐
   curl / 脚本 ──┼──HTTP──▶ /cli ─┐
   AI 客户端 ────┼──MCP───▶ /mcp ─┼──▶ 命令表 ──▶ CommandContext
   深链接 ───────┤                │                     │
   嵌入方程序 ──┴──FFI───▶ cli.exec                    ▼
                                  │            ControlClientAgentIO
                                  │                     │（Wire 消息）
                                  │                     ▼
                                  │      BaseAgent ◀── SessionServerAgentIO（已有驱动）
                                  │
   事件流 ◀──────SSE──────────────┴── EventBus（前缀订阅）与控制器广播

   别的设备 ◀────mDNS────▶ Identity / Discovery（注册文件 + mDNS + /active）
```

插件不另走一条路：它经接口表 `agentxx.agent.control`（3.14）直接接在同一张命令表上，既能注册
自己的命令进去，也能调用表里的任何命令。

名词（后面统一用这几个词）：

| 词 | 含义 |
|---|---|
| runtime | 一个 agentxx 进程的 agent 端。一个进程一个 runtime，一个 runtime 一个 ID |
| runtime ID | `ax-` + 8 位十六进制，进程启动时生成，进程存活期内不变 |
| 控制面 | 进程内由 agent 端一并启动的一组对外入口：HTTP 路由（命令面 / 事件面 / MCP / 设备信息）、局域网发现、链接注册 |
| 命令 | 控制面执行的一个动作（如 `session.list`），有名字、参数、结果、安全级别 |
| 设备 | 发现到的一个可控制端点（agentxx / musicxx / lumenxx 进程都算一个设备） |
| 本机令牌 | 每个 runtime 一枚随机令牌，写在注册文件里，代表"本机可信" |
| 密码 | 配置里的长期凭据（`server.agentServer.password`），等同本机用户，可连 `/agent`、也可作控制面凭据 |
| 远程令牌 | 由本机用户同意后签发给某台远端设备的令牌，有范围、可撤销 |
| 接收进程 | 深链接被系统打开时那个执行 `agentxx cli open` 的进程：只选目标并转发，不跑 agent |

### 3.1 runtime 标识与注册文件

**标识**

```cpp
struct RuntimeIdentity {
    std::string runtimeId;   // "ax-7f3c9a12"（4 字节随机 + 冲突重试）
    std::string deviceId;    // utilxx::getDeviceId()，同一台机器相同
    std::string displayName; // 主机名（本轮不提供改名）
    std::string workDir;     // 会话工作目录（命令行据此猜默认目标）
    std::string mode;        // tui / stdio / server
    std::string platform;    // windows / linux / macos / android
    std::string appVersion;  // agentxx::kVersion
    int         appTypeId = 3;       // 局域网声明用；1=musicxx, 2=lumenxx, 3=agentxx
    int         controlProtocol = 1; // 控制面协议版本
    int32_t     pid = 0;
    int64_t     startedAtMs = 0;
    std::string httpAddress; // 实际监听地址
    uint16_t    httpPort = 0;
    std::string token;       // 本机令牌（只写注册文件，不出现在 /active 与 TXT）
    bool        hasUi = false;      // 这个进程有没有可交互界面（tui / stdio 且连着终端）
    int64_t     uiActiveMs = 0;     // 界面最后一次收到用户输入的时间（节流 5 秒更新）
    std::vector<std::string> capabilities; // {"agent","sessions","models","mcp","events"}
};
```

- 生成时机：进程起来、配置加载完之后，由 agent 侧创建，整个进程只有一份。
- 生成方式：读 4 字节系统随机数转十六进制；若注册目录里已有同名文件（极小概率）就重试。
- 进程内谁都能读：`RuntimeIdentity` 的只读字段挂在 `AgentContext` 上，界面（TUI 状态栏）、
  `/cli/ping`、`/active`、MCP 的 `serverInfo` 都取同一份。
- `hasUi` / `uiActiveMs` 由客户端端点在收到键盘输入时通知身份模块（只更新内存，写入注册文件时
  节流到 5 秒一次）。`uiActiveMs` 在界面就绪时先写一次，之后每收到一次输入刷新。深链接靠它
  判断"用户现在在哪个终端"。

**注册文件**

| 项 | 值 |
|---|---|
| 目录 | `{系统临时目录}/agentxx/runtime`（调试用环境变量 `AGENTXX_RUNTIME_DIR` 覆盖，agent 与命令行都读它） |
| 文件名 | `<runtimeId>.json` |
| 内容 | 上面的字段（含本机令牌） |
| 写入时机 | 启动、端口确定后；信息变化时（界面活跃时间按 5 秒节流写） |
| 删除时机 | 正常退出；异常退出留下的由读取方判断过期 |
| 权限 | POSIX 目录 0700、文件 0600；Windows 依赖 `%TEMP%` 的用户隔离 |

不放在 `data_dir` 的原因：同一台机器上不同进程可以用不同 `data_dir`（不同项目的配置各一份），
临时目录是它们共同的、按用户隔离的位置；musicxx 的接入点文件也放在临时目录
（`musicxx.cli.json`），做法一致。

写入不占 agent io 线程：身份模块持有一个小的写线程（最后一次内容覆盖前一次），
`io` 线程只更新内存里的结构，避免在协程里做磁盘操作。

**过期判断**（命令行侧，三步都做）

1. `GET /cli/ping` 能连上且返回的 `runtimeId` 与文件名一致 → 有效；
2. 连不上时看 `pid`：POSIX `kill(pid,0)`，Windows `OpenProcess` + `GetExitCodeProcess`；
   进程已不存在 → 删文件；
3. `startedAtMs` 超过 7 天仍连不上 → 删文件（最后一道判断，处理 pid 被复用的情况）。

### 3.2 控制面 HTTP 服务

**启动与监听**

控制面由 **agent 端**在 `init()` 完成之后、对外"就绪"之前启动：`server` 模式在 `AgentServer`
里启动；本地 `tui` / `stdio` 在 `AgentSessionRuntime` 的主协程（agent io 线程、`init()` 之后）
启动。`mode_runners.cpp` 只负责把对象连起来，不接触控制面的端口、路由与生命周期；客户端端点
（`TUIClientAgentIO` / `StdIOClientAgentIO`）不读端口、不建服务、不感知路由。启动控制面的形态：

| 运行形态 | 启动控制面 | 地址 | 端口 |
|---|---|---|---|
| `tui` | 是 | `server.host`（`--host` 覆盖），默认 `0.0.0.0` | `--port`，默认 `0`（随机，写进注册文件与 mDNS） |
| `stdio`（原 `cli`） | 是 | 同上 | 同上 |
| `server` | 是 | 同上 | `--port`，默认 `7007` |
| `cli` | 不适用 | — | —（它只是客户端，自己不起 agent） |
| `jsonl` / `acp` / `mcp` / `train` | 否 | — | —（这几种形态自己就是 stdio 协议的一端，不再开监听） |

- 绑定 `0.0.0.0` 是为了局域网内其它设备连得上；`server.host: 127.0.0.1`（或 `--host 127.0.0.1`）
  可以只开本机，此时**不广播 mDNS**（广播了也没人连得上），命令行会显示"局域网未广播"。
- `/agent` 另有开关：`server.agentServer.public`（默认 `false`）。为 `false` 时 `/agent` 只接受
  本机来源（回环或本机网卡地址，判定同 3.11），非本机连接直接 `403`，与密码对不对无关；
  控制面（`/cli`、`/mcp`、`/active`）不受它影响。这样默认就是"控制面可局域网访问、完整通话协议只在本机"。
- `server.host` 是 `--host` 的配置写法，命令行优先；`server.port` 本轮不加，仍用 `--port`。

HTTP 服务用 `utilxx::HttpServer::startAsync(agent->ioCtx)` 启动，处理器全部在 agent io 线程上跑，
因此可以直接读写会话状态、不加锁。代价是处理器里不能有阻塞调用：文件、DNS、外部 HTTP
一律用异步接口或投递到别的线程。

**路由表**

| 路径 | 方法 | 作用 | 鉴权 |
|---|---|---|---|
| `/active` | GET | 设备信息 + 存活探测（musicxx 兼容结构） | 无 |
| `/help` | GET | 纯文本用法说明（路由、令牌、示例） | 无 |
| `/cli/ping` | GET | 存活 + 就绪 + runtime 摘要 | 本机 / 令牌 |
| `/cli/list` | GET | 命令表（自描述） | 本机 / 令牌 |
| `/cli` | POST | 执行一条命令（三种请求体，见下） | 本机 / 令牌 |
| `/cli/stream` | GET（SSE） | 事件流 | 本机 / 令牌 |
| `/auth/token` | GET | 申请远程令牌 | 鉴权检查内 |
| `/mcp` | POST / GET / DELETE / OPTIONS | MCP（Streamable HTTP） | 本机 / 令牌 |
| `/agent` | WS | 已有的完整客户端协议 | 本机免密；非本机看 `public` + 密码（3.11） |
| `/control` | POST | musicxx 兼容层（私有指令号，见 3.10） | 本机 / 令牌 |

`/active` 与 `/help` 不检查令牌：前者只是身份与存活，后者只是怎么调用的说明；两者都不返回
会话内容。其余路由先过鉴权检查（3.11），再过命令表的参数检查。

**请求与响应**

`POST /cli` 接受三种请求体，归一成同一次命令调用（与 musicxx 一致，深链接与命令行共用一套）：

```json
{"cmd": "input.send", "args": {"text": "看一下这个报错"}, "timeoutMs": 60000, "sessionId": "…"}
{"uri": "agentxx://send/?text=hello"}
{"argv": ["--cmd", "input.send", "--args", "{\"text\":\"hi\"}"]}
```

响应统一为：

```json
{"ok": true,  "cmd": "session.list", "runtimeId": "ax-7f3c9a12", "elapsedMs": 9, "data": {…}}
{"ok": false, "cmd": "input.send",   "runtimeId": "ax-7f3c9a12", "elapsedMs": 3,
 "error": {"code": "session_not_found", "message": "会话不存在", "field": "sessionId"}}
```

- HTTP 状态码只表达传输层结果：命令本身的失败一律 `200 + ok:false`（调用方只看 `ok`，
  与 musicxx 一致，脚本不用区分两种错误来源）；
- `401` 没有令牌、`403` 令牌无效/权限不足、`404` 路径不存在、`405` 方法不对、
  `429` 超过频率、`503` 还没就绪（启动中）、`400` 请求体不是合法 JSON 对象；
- 错误码是固定枚举：`unknown_cmd` / `invalid_args` / `not_ready` / `session_not_found` /
  `turn_busy` / `permission_denied` / `timeout` / `canceled` / `rate_limited` / `internal` /
  `unsupported`。

**`GET /cli/ping`**

```json
{"ok": true, "runtimeId": "ax-7f3c9a12", "pid": 21420, "ready": true, "mode": "tui",
 "appVersion": "0.9.1", "controlProtocol": 1, "startedAtMs": 1767225600000,
 "displayName": "macbook", "hasUi": true, "defaultSession": "session-9f2c…",
 "sessionCount": 3, "lan": {"advertising": true, "httpPort": 51234}}
```

**`GET /cli/list`**

```json
{"ok": true, "runtimeId": "ax-7f3c9a12", "controlProtocol": 1,
 "commands": [
   {"name": "input.send", "summary": "发一条输入并等待本轮结束",
    "safety": "remote_safe", "stream": true, "params": { …JSON Schema 片段… }}
 ]}
```

命令表由服务端自描述，命令行不硬编码；命令行的"方便命令"（`send`、`watch` 等）只是给
常见命令起别名并排版结果。

**`GET /help`**（纯文本）

给出：端口、四条入口的地址、令牌的四种写法、`/cli` 的三种请求体与答复格式、错误码含义、
命令清单的获取方式、以及"本机请求不需要令牌"的说明。目的与 musicxx 相同：一个只知道端口的
外部程序（或模型）能自己学会怎么调。

**`GET /auth/token`**

| 来源 | 行为 |
|---|---|
| 本机 | 直接返回本机令牌（`{"ok":true,"data":{"token":"…","peer":"local"}}`） |
| 远程 | 弹本机询问（30 秒）；同意后签发令牌并在响应头回写 `X-Agentxx-Token`；没有界面可问时 `403 askUnavailable` |

**频率限制**：每个令牌/来源地址，`/cli` 60 次/分钟、`/auth/token` 10 次/分钟，超出 `429`，
响应头带 `Retry-After`。计数放在控制面内存里，不做持久化。

### 3.3 命令表

命令是控制面的唯一动作来源：HTTP `/cli`、MCP 工具、深链接、FFI 都映射到这里的名字。名字沿用
FFI 的 op 命名（`域名.动作`），让各处对外词汇一致。

#### 3.3.1 五个出口与一处实现

| 出口 | 传输 | 实现 |
|---|---|---|
| `agentxx cli` / curl / 脚本 | HTTP `/cli` | 控制面 → `ControlClientAgentIO` → 会话控制器 |
| AI 客户端 | MCP `/mcp` | 命令表 → 工具表 → 同上 |
| 深链接 | `agentxx cli open` → 转发到目标的 `/cli` | 同上 |
| 嵌入方程序 | FFI：`agentxx_ffi_cli_exec` / op `cli.exec` | 同一张命令表；控制器来自 FFI 自己的运行时（3.3.2） |
| 插件 | 接口表 `agentxx.agent.control`（3.14） | 同一张命令表：内置命令与插件命令并列，插件也可调任何命令 |

命令的**定义**与**处理**只有一份（`command_registry` 与 `commands_*.cpp`）：出口只负责取参数、
找控制器、整理结果。控制器有两个来源：控制面自己建的、FFI 运行时建的，两者都是
`ControlClientAgentIO`，接的都是已有的 `SessionServerAgentIO`。所有出口返回同一个 CLI 信封，
调用方不用区分。
命令表里每个命令带 `faces` 字段：`http` / `mcp` / `ffi` / `plugin`。内置命令默认带 `http` 与
`mcp`；FFI 与插件支持哪些，以 `app.commands` 返回的 `faces` 为准，不支持的返回 `unsupported`。
`local` 级别只约束来源，与出口无关（3.11）。

安全级别：

| 级别 | 含义 |
|---|---|
| `local` | 只接受本机来源（回环或本机网卡地址），远程一律 `permission_denied` |
| `remote_safe` | 本机令牌或远程令牌（范围够）即可调用 |
| `remote_confirm` | 非本机来源每次调用都要本机确认（询问卡片；无界面时按拒绝处理）；本机来源直接执行——人就在终端前 |

命令表（阶段列见 3.15）：

| 命令 | 参数 | 结果 | 级别 | 阶段 |
|---|---|---|---|---|
| `app.ping` | — | 与 `/cli/ping` 相同 | remote_safe | P1 |
| `app.info` | — | runtime 完整信息（不含令牌） | remote_safe | P1 |
| `app.commands` | — | 命令表 | remote_safe | P1 |
| `app.stop` | `force?` | `{stopping:true}` | local | P2 |
| `app.log` | `limit?`、`level?`、`keyword?` | 日志尾部 | local | P3 |
| `app.plugins` | — | `[{name,version,state,commands}]` | local | P3 |
| `session.list` | `limit?`、`offset?` | `[{id,title,lastActiveMs,current}]` | remote_safe | P1 |
| `session.current` | — | `{id}` | remote_safe | P1 |
| `session.new` | `title?` | `{id}` | remote_safe | P1 |
| `session.select` | `id` | `{id}` | remote_safe | P1 |
| `session.rename` | `id`、`title` | — | remote_safe | P2 |
| `session.compact` | `id?` | — | remote_safe | P2 |
| `session.context` | `id?`、`limit?`、`from?` | `{messages:[…]}` | remote_safe | P1 |
| `session.stats` | `id?` | 上下文统计（token、用量、后台任务） | remote_safe | P1 |
| `input.send` | `text`、`sessionId?`、`model?`、`attachments?`、`delivery?`、`wait?`、`lastMessage?` | `{ack,turn,message}` | remote_safe | P1 |
| `input.cancel` | `sessionId?` | — | remote_safe | P1 |
| `input.queue.list` | `sessionId?` | `[{id,text,state}]` | remote_safe | P2 |
| `input.queue.clear` | `sessionId?` | — | remote_safe | P2 |
| `input.queue.remove` | `sessionId?`、`itemId` | — | remote_safe | P2 |
| `input.queue.run_next` | `sessionId?` | — | remote_safe | P2 |
| `model.list` | — | `[{name,current}]` | remote_safe | P1 |
| `model.select` | `name`、`sessionId?` | `{name}` | remote_safe | P1 |
| `model.add` | 与 yaml 模型条目同字段 | `{name}` | local | P3 |
| `model.remove` | `name` | — | local | P3 |
| `permission.get_state` | — | `{fullAuth}` | remote_safe | P2 |
| `permission.set_full_auth` | `enable` | — | local | P2 |
| `interrupt.list` | — | 等待中的询问 | remote_safe | P2 |
| `interrupt.respond` | `id`、`result` | — | remote_confirm | P2 |
| `tool.list` | — | `[{name,description}]` | remote_safe | P2 |
| `tool.call` | `name`、`args` | 工具结果 | local | P3 |
| `async.list` | — | 后台任务列表 | remote_safe | P2 |
| `async.cancel` | `id` | — | remote_safe | P2 |
| `event.read` | `name?`、`limit?` | 事件记录与历史值 | remote_safe | P3 |
| `event.publish` | `name`、`value` | — | local | P3 |
| `lan.devices` | `refresh?` | 设备列表 | remote_safe | P4 |
| `lan.status` | — | `{advertising,port,peers}` | remote_safe | P4 |
| `lan.send` | `target`、`cmd`、`args` | 目标答复 | remote_confirm | P4 |
| `lan.token.list` | — | 已签发的远程令牌 | local | P5 |
| `lan.token.issue` | `name`、`scope` | `{token}` | local | P5 |
| `lan.token.revoke` | `id` | — | local | P5 |
| `lan.peers.add` | `address` | 设备表 | local | P4 |
| `lan.peers.remove` | `address` | 设备表 | local | P4 |
| `ui.switch_session` | `id` | — | local | P4 |

说明：

- `session.select` 只改"控制面的默认会话"（下一条不带 `--session` 的命令去哪），不动界面；
  要界面跟着切是 `ui.switch_session`（把 `WireSwitchSession` 发给界面所在的控制器）。
  两种语义分开写，避免"命令行切了会话，用户界面莫名跳走"；名字也不与 FFI 的
  `session.switch` 混用（那个是给界面换会话，等于这里的 `ui.switch_session`）。
- `tool.call`、`event.publish`、`model.add/remove` 会绕过或改变本机状态，定为 `local`。
- `lan.peers.add/remove` 代替配置文件里的手动设备清单：手工加的设备写进
  `{data_dir}/control/peers.json` 的 `manual` 段（注册目录在临时目录，不能存用户设置），
  与发现结果合并，不需要配置键。
- 插件注册的命令以 `plugin.<插件 id>.<短名>` 出现在表里（如 `plugin.agentxx_chatbot.messages.list`），
  级别与出口由插件声明，且不能声明 `remote_confirm`；`plugin.` 前缀留给插件，主程序自己的
  插件相关命令放 `app.*`（如 `app.plugins`），两边不会撞名（3.14.2）。
- 每个命令都声明参数结构（JSON Schema 片段），`/cli/list` 与 MCP 的 `inputSchema` 用同一份。

参数检查在命令表入口统一做（缺字段、类型不符、超出范围），不通过时回 `invalid_args` 并指出字段名；
处理函数里只处理业务条件。

#### 3.3.2 FFI 执行 CLI 命令

嵌入方程序（例如一个自带 HTTP 服务的 app）需要一个更小的接入面：它自己起服务、自己收
`{"cmd","args"}`，只想让 agentxx 执行并拿回结果，不再另开一个端口。为此给 FFI 加两个入口：

| 入口 | 形态 | 给谁用 |
|---|---|---|
| `agentxx_ffi_cli_exec(...)` | 同步导出函数，结果是 CLI 信封 JSON | 嵌入方自己的服务线程（HTTP 处理线程） |
| op `cli.exec` | 异步，结果经 `EVT_RESULT` | 已经在用 `agentxx_ffi_call` 的嵌入方；需要外部取消时用它 |

签名（与该头文件其它出参风格一致：结构体出参 + 返回码）：

```c
int32_t AGENTXX_FFI_CALL agentxx_ffi_cli_exec(
    AgentxxFFIAgent*         agent,
    const AgentxxStringView* request_json,  // {"cmd","args"} | {"uri"} | {"argv"}
    int32_t                  timeout_ms,    // 0 = 不限
    AgentxxString*           out_result,    // CLI 信封 JSON，调用方用 agentxx_ffi_string_free 释放
    AgentxxString*           out_log        // 失败时的可读原因，同上释放
);
```

- 返回码沿用 `AGENTXX_FFI_ERR_*`：参数非法 `ERR_INVALID`、未就绪/线程不对 `ERR_STATE`、
  超时 `ERR_TIMEOUT`、被取消 `ERR_CANCELED`；**命令本身失败不体现在返回码里**
  （返回 `AGENTXX_FFI_OK`，看 `out_result.ok`），与 HTTP 侧"失败也是 200"一致。
- 请求体三种形式与 HTTP `/cli` 完全一致（`{"cmd","args"}` / `{"uri"}` / `{"argv"}`），
  所以 app 收到的 CLI 请求与深链接都能原样转进来。
- 结果就是 `/cli` 的那个信封：`{ok, cmd, data|error, runtimeId, elapsedMs}`，app 可以原样回给调用方。
- **线程约定**：它会阻塞调用线程直到命令结束（现有的同步导出里，`get_capabilities` / `drain_logs`
  也是这种用法）；不得在事件回调线程或 agent io 线程里调用（返回 `ERR_STATE`），
  嵌入方的 HTTP 处理线程可以直接用。
- 内部实现：`cli.exec` 在 FFI 运行时的 agent io 线程上查命令表、调同一套处理函数（控制器是 FFI
  运行时自己的 `ControlClientAgentIO`）；同步导出只是提交一次 `cli.exec` 再等应答，超时与取消
  走同一套 `call_cancel`。命令处理代码不重复写一份。
- **支持范围**：命令表里 `faces` 含 `ffi` 的命令，也就是除 `lan.*`（要发现与 HTTP 服务）、
  `ui.*`（要界面客户端）、`app.stop`（进程归嵌入方管）之外的全部命令，插件注册的命令也在内。
  其余命令回 `unsupported`，`app.commands` 的 `faces` 里也标得出来；app 照着这份表决定自己的
  支持面。
- **ABI**：`AGENTXX_FFI_API_VERSION` 5 → 6；`ffi_symbols.map` 增加一个符号（24 → 25）；
  同步改 `docs/zh-cn/design/ffi.md`、`agent/ffi/dart/ffigen.yaml` 与示例。

### 3.4 命令怎么落到会话

约束（2.2 已查明）：一个会话同一时刻只能有一个驱动循环。控制面不能自己 `co_spawn` 一轮
`runTurnAsync`，否则会和界面端点同时改同一个 `Session`。

做法：**控制面当成一个客户端端点接进已有的控制器**。

**`ControlClientAgentIO`**（新类型，继承 `EmbeddedClientAgentIO`）

- 继承后直接得到：中断应答登记（`beginInterrupt` / `awaitInterruptResponse`）、线程判断、
  关闭时清理挂起项、文本增量合批（控制面关掉合批，逐条转发）。
- 只覆写事件出口：`emitDeltaText()` / `emitDeltaEvent()` 把增量转给事件订阅者，
  `onTurnResult()` / `onContextStats()` / `onSync()` 同样转给订阅者。
- 新增请求等待表：`asio::awaitable<std::optional<WireMessage>> request(WireMessage msg,
  uint64_t reqId, std::chrono::milliseconds timeout)`。`onPeerMessage()` 先按 `reqId` 完成等待，
  再交给基类分发。
- 一个会话控制器一枚控制面端点，按需创建；创建时 `attachClient(transport, {role=Control})`。

**被动客户端标记**（`SessionServerAgentIO` 的改动）

- `attachClient(transport, ClientOptions)` 增加 `role`（`Ui` / `Control`），默认 `Ui`；
- `hasAliveClient()` 只统计 `Ui`，因此宽限期、断线取消轮次、后台任务统计推送、中断过期通知
  的现有行为都不变；
- 广播（增量、轮次结果）仍发给所有端点，控制面因此能收到增量。

**发起一轮**

1. 命令层拿到控制器（见下面的解析入口），确保控制面端点已接入；
2. `WireUserInput{ sessionId, text, model, attachments, delivery, requestId }` → 等 `WireInputAck`：
   `accepted` / `queued` / `rejected`（被拒时把 `reason` 原样返回给调用方）；
3. `wait = true`：等这一轮的 `WireTurnResult`；结束后用 `WireGetViewMessages` 取尾部几条，
   返回最后一条 `assistant` 消息的文本（不在控制面重新拼增量文本，避免与界面拼法不一致）；
4. `wait = false`：立刻返回 `ack`，但控制面端点保持接入直到 `turn_result` 到达——
   这样"界面不在、命令发起人走了"的情况下轮次也不会被宽限期取消（见 6 的风险项）。

**控制器解析入口**（各运行形态注入，控制面不关心从哪来）

```cpp
using ControllerResolver =
    std::function<std::shared_ptr<SessionServerAgentIO>(std::string_view sessionId)>;
```

| 形态 | 实现 |
|---|---|
| `server` | `AgentServer` 增加 `controllerFor(sessionId)`，内部调已有的私有 `getOrCreateController()` |
| `tui` / `stdio` | 返回 `AgentSessionRuntime::serverIO()`，仅当 id 等于该 runtime 的会话 id |
| 找不到 | 回 `session_not_found`；`session.new` 只生成会话 id 并返回，第一次 `input.send` 才会写入会话库 |

**数据从哪来**

| 命令组 | 来源 |
|---|---|
| `app.*`、`lan.*` | 进程内存（runtime 标识、发现表、令牌表） |
| `session.list` | 控制器 `WireListSessions`（与界面打开会话弹窗同一条路径，内部读会话库分页） |
| `session.context` / `session.stats` | 控制器 `WireGetContext`；统计取最近一次 `WireContextStats`，没有就请求一次 |
| `model.*` | 控制器 `WireGetModel` / `WireSelectModel` / `WireAddModel` / `WireRemoveModel` |
| `input.*`、`interrupt.*`、`permission.*` | 控制器对应消息 |
| `tool.list`、`app.plugins`、`async.*` | `AgentContext` / `AgentHost`（进程级，不经控制器） |
| `event.*` | `EventHub` 的记录（发布值走 `publishValue`，读走记录查询） |

凡是经控制器的命令，都走已有的 Wire 消息与已有的处理逻辑，控制面只做"封装参数、等结果、
整理结构"，不复制业务判断。

**中断（权限询问）**

- 控制面端点收到 `WireInterruptRequest` 时：有事件订阅者就作为 `interrupt` 事件推出去，
  等 `interrupt.respond`；
- 没有订阅者时按 30 秒等，超时按"拒绝"回送，避免一次远程命令把会话永久卡在询问上；
- `interrupt.respond` 是 `remote_confirm`：等于替本机用户回答，必须本机确认。

### 3.5 事件流（`GET /cli/stream`，SSE）

一个连接一条流，用 `HttpServer::addSseRoute` 实现。

查询参数：`session`（只看某个会话）、`types`（逗号分隔的类型过滤）、`until`（`turn_end` 表示
收到该会话的轮次结果后关闭）、`timeoutMs`（最长保持时间）。

| 事件名 | 数据 | 触发 |
|---|---|---|
| `ready` | `{runtimeId, session, seq}` | 连接建立 |
| `delta` | 原样的增量 JSON（`WireDelta`） | 会话增量 |
| `input_ack` | `{requestId, status, reason}` | 输入受理 |
| `turn_start` | `{session, startTimeMs}` | 轮次开始（由首个增量或 `turn_result` 推断） |
| `turn_result` | `{session, hasError, interrupted, durationMs, errorMessage}` | 轮次结束 |
| `interrupt` | `{id, node, value, argJson}` | 权限/中断询问 |
| `interrupt_expired` | `{id}` | 询问过期 |
| `event` | `{name, seq, value, summary}` | 事件中心的值（`EventBus::listenPrefix("agentxx.agent.")`） |
| `async` | `{id, state, kind, name, elapsedMs}` | 后台任务状态变化（P4） |
| `heartbeat` | `{}` | 每 15 秒，防止中间设备断开空闲连接 |

命令行的 `--stream` 顺序固定为：**先连流，等到 `ready`，再发命令**。反过来会有"轮次跑完流才连上、
看不到增量"的竞态。

事件流只读，不改变会话状态；连接断开就退订，不留后台任务。

### 3.6 命令行：`agentxx cli`

**模式改名**

`cli` 这个名字改给控制命令行，原来的 stdio 交互模式改叫 `stdio`：

| 现在 | 改后 | 说明 |
|---|---|---|
| `agentxx cli` | `agentxx stdio` | 原来的 stdin/stdout 交互模式（本地或 `--agent` 远程） |
| — | `agentxx cli <子命令>` | 控制命令行：连到一个运行中的 runtime，执行命令后退出 |

兼容处理：`agentxx cli` 后面没有子命令或子命令不认识时，打印控制命令行的用法并提示
"原来的 stdio 交互模式已改名为 `agentxx stdio`"，退出码 1。不做静默回退——否则
`agentxx cli --agent ws://…` 会变成一次连本机的尝试，错误信息离用户意图太远。

**不加载配置**

控制命令行在解析完参数后直接执行，**不加载 yaml、不建模型、不加载插件**。这样配置文件写坏了、
模型没配也能用来看进程、发命令。需要配置的只有 `agentxx cli start`（它要去启动另一个进程）。

**目标解析**（所有子命令共用）

1. `--target <值>` 显式指定：runtime ID（`ax-7f3c9a12`）、显示名、`ip:port`、音乐系设备的 `cid`；
2. 没指定时：注册文件里 `workDir` 等于当前工作目录的 runtime 若只有一个，就用它（多开时
   通常是"这个项目的那个进程"）；
3. 再退一步：本机只有一个 runtime，就用它；
4. 还有多个：报错并列出候选（含 ID、工作目录、最近活跃时间），要求显式指定。

同一台机器上同时发现注册文件与 mDNS 记录时按 ID 合并，地址优先用注册文件里的回环地址。

`list` 与目标解析里的跨设备部分由命令行**自己**做一次短时浏览（打开 UDP 5353，发一轮 PTR 查询，
默认最多等 1.5 秒，`--local` 跳过），因为它不依赖某个进程已经在跑；`cli devices` 则是问指定
runtime 的设备表（`lan.devices`），两者的数据来源不同，`list` 会在表头注明哪些是本机注册文件、
哪些是局域网发现。浏览不可用（5353 被独占）时打印一行提示，本机部分照常。

**子命令**

```
本机命令（不需要连进程）
  list [--local] [--lan] [--all]      列出 runtime 与局域网设备（默认两者都列）
  doctor                                诊断注册目录、连接、版本、发现状态
  start [--port N]                     在后台启动一个 `server` 形态的进程并等它就绪（P3）
  scheme <status|install|uninstall>     查看/注册/移除 agentxx:// 处理器
  version                               版本（本进程 + 协议版本）

控制命令（连到指定 runtime）
  ping                                  存活与就绪
  info                                  设备信息（app.info）
  commands                              命令表（/cli/list）
  status                                会话与上下文摘要（session.current + session.stats）
  send <文本> [--session ID] [--model 名] [--stream] [--no-wait] [--attach 路径]
                                        发一条输入；默认等本轮结束并打印最后一条回复
  watch [--session ID] [--types a,b] [--for 秒] [--count N]
                                        跟随事件流（默认过滤掉 heartbeat 与逐字增量）
  cancel [--session ID]                 取消当前轮次
  sessions <list|new|select|rename|compact> [...]
  context [--session ID] [--limit N]    上下文消息（会话的 LLM 上下文）
  models [list|use <名>]
  tools [list] / tool <名> --args JSON  工具清单与直接调用（本机才允许）
  queue <list|clear|remove|run-next> [...]
  interrupt <list|respond> [...]        等待中的权限询问；respond 需要本机确认
  ui switch-session <id>                让本机界面切到这个会话（不动默认会话）
  token <list|issue|revoke|fetch> [...] 本机令牌管理；`fetch` 向目标设备要一枚令牌
  devices [--refresh]                   局域网设备（lan.devices）
  devices add <ip:port> / remove <ip:port>
                                        手工添加/移除设备（写 {data_dir}/control/peers.json）
  call <命令> [--args JSON] [--session ID]
                                        通用转发：任何命令名都能调，含音乐系目标的自有命令
  open <agentxx://…> [--wait]           按链接执行（与系统打开的链接同一条解析路径）
  help [子命令]
```

**选项**

| 选项 | 说明 |
|---|---|
| `--target <值>` | 目标 runtime / 设备 |
| `--password <凭据>` | 远程密码或令牌（`--token` 为旧别名）；本机目标不需要 |
| `--json` | 原样打印响应 JSON（脚本用；诊断信息走 stderr） |
| `--timeout <秒>` | 单次请求超时，默认 30；`send` 默认不限（由服务端控制） |
| `--registry <目录>` | 覆盖注册目录（等同 `AGENTXX_RUNTIME_DIR`，只影响这一次调用，排障用） |
| `--quiet` | 只输出结果，不输出提示 |

**输出**

- 文本模式：给人看的表格或正文（`send` 打印回复正文；`list` 打印表格，当前工作目录匹配的
  runtime 前加 `*`）；
- `--json`：原样输出服务端响应（含 `ok`/`data`/`error`），不加工；
- 进度、诊断、连接日志一律走 stderr，stdout 只有结果——这样 `agentxx cli send … > out.txt` 干净。

**退出码**（脚本可据此判断，不用解析文本）

| 码 | 含义 |
|---|---|
| 0 | 成功 |
| 1 | 参数错误（命令行自己发现的，含模式改名提示） |
| 2 | 找不到唯一目标（没有运行中的，或本机有多个且没指定 `--target`） |
| 3 | 等待超时 |
| 4 | 命令执行失败（`ok:false`：`invalid_args`、`permission_denied`、`not_ready` 等），或服务端 5xx |
| 5 | 协议版本不匹配（`controlProtocol` 差太多） |
| 6 | 鉴权失败（缺令牌、令牌无效、被拒绝） |
| 7 | 目标不支持该命令 |

### 3.7 MCP

**HTTP 传输**：控制面启动时一并挂 `/mcp`（agent 端负责），复用 `agentxx::protocol::McpServer`
（`addTool` / `listTools` / 已支持 Streamable HTTP 与 stdio，`test_mcp` 已覆盖）。
客户端要的端口从 `agentxx cli info`、`/active` 或注册文件里取。

**工具表**（命令名里的 `.` 换成 `_`，加 `agentxx_` 前缀）

| 工具 | 对应命令 | 说明 |
|---|---|---|
| `agentxx_chat` | `input.send`（`wait=true`） | 主工具：发一条消息，返回本轮最后一条回复 |
| `agentxx_cancel` | `input.cancel` | 取消当前轮次 |
| `agentxx_session_list` | `session.list` | 会话列表 |
| `agentxx_session_new` | `session.new` | 新建会话并返回 id |
| `agentxx_session_context` | `session.context` | 读上下文消息 |
| `agentxx_session_compact` | `session.compact` | 压缩上下文 |
| `agentxx_model_list` / `agentxx_model_select` | `model.*` | 模型清单与切换 |
| `agentxx_tool_list` | `tool.list` | 本进程加载的工具清单 |
| `agentxx_async_list` / `agentxx_async_cancel` | `async.*` | 后台任务 |
| `agentxx_lan_devices` | `lan.devices` | 局域网设备 |
| `agentxx_command` | 任意 `remote_safe` 命令 | 通用入口：`{command, args}`，新命令不必新增工具 |

- 只暴露 `remote_safe` 的命令：MCP 客户端可能在别的机器上，`local` 命令（`tool.call`、
  `model.add` 等）也不暴露；`remote_confirm` 的命令也不暴露（MCP 里没有确认交互）。
- 少数工具用短名字（`agentxx_chat`、`agentxx_cancel`），其余按上面的规则生成；别名表写在
  `mcp_bridge.cpp` 一处，`/cli/list` 与 MCP 的 `tools/list` 不会出现两个名字。
- 工具描述与参数 schema 直接取自命令表，不再手写一份，避免两边漂移。
- **会话策略**：`agentxx_chat` 的参数带可选 `session_id`；不带时用控制面的默认会话；
  `agentxx_session_new` 返回新 id，客户端自己保存后每次带上。当前 `McpServer` 的
  `ToolHandler` 拿不到 MCP 会话上下文，所以只能由客户端显式传 id；要按 MCP 会话自动隔离，
  需要给 `McpServer` 的处理器加一个"调用上下文"参数（P5 可选，见 3.15）。

**stdio 形态**：`agentxx mcp`（默认 stdio）：

1. 按普通流程加载配置、建 `CodeAgent`、`init()`；
2. 注册工具表，调 `McpServer::runStdio()`；
3. 日志全部走 stderr（默认 `StderrLogSink` 已经是这样），stdout 只留给 JSON-RPC；
   `XX_OUT` 一类的标准输出在此模式下禁用。

这一形态的定位：给 Claude Desktop / IDE 这类只支持 stdio 的客户端用，一条命令接进来，
不需要先起 server。

### 3.8 深链接

#### 3.8.1 谁来响应：先分清两个角色

| 角色 | 是谁 | 做什么 | 不做什么 |
|---|---|---|---|
| 接收进程 | 系统打开链接时启动的那个 `agentxx` 进程（`agentxx cli open "<uri>"`） | 解析链接、选目标 runtime、转发一次 | 不加载配置、不建模型、不起监听、不执行命令 |
| 执行者 | 被选中的那个 runtime 的 agent 端控制面 | 按命令表执行（只接受 `remote_safe`，见 3.8.4） | — |

这样"控制全部由 agent 端执行"这条规则不会因为链接而破例：接收进程只做转交。

#### 3.8.2 多进程下为什么不能靠猜

事实：

- 系统打开链接时**新起一个进程**，参数里带链接；它没有当前工作目录（Windows 从资源管理器
  启动时是 `C:\Windows\System32`），也不一定连着终端。
- "当前窗口"这个概念不可用：终端窗口属于终端程序（Windows Terminal、iTerm 等），
  不是 agentxx 进程；拿不到"用户正在看的那个 agentxx"。
- 同一台机器上可能有 N 个 runtime（多开、不同项目），每个都能执行同一条命令。

按这些事实逐个看候选规则：

| 规则 | 会不会重复执行 | 命中用户意图 | 能用吗 |
|---|---|---|---|
| 广播给所有 runtime | 会（N 次确认、N 次执行） | 差 | 不行 |
| 最先启动者当"主"（锁文件选主） | 不会 | 差（可能选到后台 server，没有界面可确认） | 不行 |
| 写队列由 runtime 抢先领取 | 不会 | 差（谁抢到看调度） | 不行 |
| 无终端时交互选择 | 不会 | 好 | 无终端时不可用 |
| 只认链接里的 `target` | 不会 | 精确 | 可作为第一优先 |
| 最近活跃的带界面 runtime | 不会 | 好（用户刚在哪个终端里打字就是哪个） | 作为主规则 |

#### 3.8.3 选择规则（按顺序，命中就停）

```text
1. 链接里带 target=ax-xxxx                    → 用它（不存在或连不上则报错，不换目标）
2. 本机 hasUi=true 且 uiActiveMs 在 5 分钟内的 runtime
   → 取 uiActiveMs 最大的那个（"你正在用的终端"）
3. 本机只有一个 runtime                        → 用它（可能是没有界面的 server）
4. 以上都不成立                               → 不猜：退出码 2，列出候选与建议
```

第 3 条保留的原因：只跑一个后台 server 的用户点链接时，目标没有歧义，交过去就能执行
（链接上的命令不需要确认，见 3.8.4）。

第 4 条的提示信息形如：

```text
无法确定目标进程（本机有 3 个 agentxx）：
  ax-7f3c9a12  tui    ~/work/a   最近活跃 2 分钟前
  ax-19c40b77  tui    ~/work/b   最近活跃 40 分钟前
  ax-55d1e0aa  server ~/work/c   无界面
在链接里带上 target=ax-…，或用 `agentxx cli open --target ax-… "…"`。
```

`uiActiveMs` 由界面在收到键盘输入时刷新（节流 5 秒），界面就绪时先写一次，所以刚开的终端
也会被算进去。它用系统墙上时钟，跨进程比较才对得上；时钟被调整时最多影响一次选择，可以接受。

#### 3.8.4 执行与确认

1. 接收进程把链接原样转发给目标：`POST /cli {"uri": "agentxx://…"}`，并带上
   `X-Agentxx-Client: deeplink` 标记（只用于日志）；
2. 目标按命令表执行。来源是本机（接收进程连的是回环地址），`remote_safe` 命令直接执行，
   不弹确认卡片——点链接这个动作就是用户自己的决定；
3. 链接**只承载 `remote_safe` 命令**：`call` 里写 `local` 或 `remote_confirm` 的命令一律
   `permission_denied`（接收进程能提前判断时就地报错，不转发）。一个网页就能触发自定义链接，
   不能让一条链接执行 `tool.call`、`model.add` 这类改本机状态的命令；这些命令在终端里用
   `agentxx cli call` 发；
4. 需要界面客户端的命令（`ui.*`）在没有界面的 runtime 上回 `unsupported`，并写一条日志；
5. 目标写一条 `source=deeplink` 的 Info 日志（命令名、目标 runtime），`cli watch` 能看到；
6. 链接默认**不等待**执行结果（`wait=false`）：系统打开链接时启动的进程没有窗口，不该为一次长回答
   挂几分钟；要等结果用 `agentxx cli open --wait` 或在 `cli send` 里显式发。

#### 3.8.5 没有运行中的 runtime

不自动启动：起一个 agent 既慢，又没有会话上下文（链接里的 `session=` 无从匹配），用户多半只是
想打开已经开着的那个窗口。此时退出码 2，提示先启动 `agentxx tui` / `agentxx server`
（或 `agentxx cli start`）。

#### 3.8.6 链接形式

scheme 固定 `agentxx`：

| 链接 | 等价命令 |
|---|---|
| `agentxx://send/?text=…&session=…&model=…` | `input.send` |
| `agentxx://call/?cmd=…&args=<JSON>` | 任意 `remote_safe` 命令 |
| `agentxx://open/?path=<文件>` | `input.send` + 该文件作为附件 |
| `agentxx://session/?id=…` | `session.select` |
| `agentxx://devices/` | `lan.devices` |
| `agentxx://target/ax-7f3c9a12/send/?text=…` | 带目标的简写（等价于 `target=` 参数） |

解析规则：

- `scheme` 与 `host` 都按小写比较；参数值做百分号解码（`%20` 是空格，`+` **不**当空格）；
- `text` / `args` 缺省或解析失败 → 退出码 1，stderr 给出正确写法；
- 整条链接长度上限 8 KB；
- 不认识的 host → 退出码 1，并列出支持的几种。

`agentxx://session/` 只改控制面的默认会话；要让本机界面也切过去，在终端里用
`agentxx cli ui switch-session <id>`（链接不承载 `local` 命令，见 3.8.4）。

#### 3.8.7 系统注册

agent 端启动控制面时自动注册（幂等；已指向同一个可执行文件就跳过），
`agentxx cli scheme status|install|uninstall` 用来查看、修复、移除。

| 平台 | 做法 |
|---|---|
| Windows | 写 `HKCU\Software\Classes\agentxx`：`(Default)`、`URL Protocol`、`DefaultIcon`、`shell\open\command = "<exe>" cli open "%1"`；广播 `WM_SETTINGCHANGE`。只占当前用户 |
| Linux | 写 `~/.local/share/applications/agentxx-handler.desktop`（`MimeType=x-scheme-handler/agentxx;`，`Exec=<exe> cli open %u`）+ `xdg-mime default` |
| macOS | 终端程序没有 `.app` 包，系统不会把链接投给它；不注册，`scheme status` 里说明原因 |
| Android | 由外层应用在清单里声明 intent-filter，本仓库不涉及 |

调试构建与正式构建会互相覆盖这条注册（"运行哪个就注册哪个"），与 musicxx 的做法一致。

### 3.9 局域网发现（与 musicxx / lumenxx 同一个服务）

控制面启动时一并开始广播与浏览，没有开关。绑定回环地址（`--host 127.0.0.1`）时不广播，
因为广播出去的端口没人连得上；`/cli/ping` 与 `cli list` 会显示"未广播"。

**广播**

| 项 | 值 |
|---|---|
| 服务类型 | `_boolxx-service._udp`（与 musicxx / lumenxx 相同，才在一个列表里） |
| 实例名 | `boolxx agentxx service-<runtimeId 后 8 位>` |
| SRV 端口 | 控制面 HTTP 端口 |
| 记录 | `PTR`（类型 → 实例）、`SRV`（实例 → 主机 + 端口）、`TXT`（设备信息）、`A`（主机 → IPv4） |
| TTL | 120 秒；启动时连发两次（间隔 1 秒），每 60 秒重发一次，退出时发 TTL=0 的 goodbye |

TXT 字段（单条 key=value 不超过 255 字节，按字段拆开）：

| key | 值 | 说明 |
|---|---|---|
| `cid` | runtime ID | 必需。musicxx 用它做设备身份，这里用每进程 ID（见下面的说明） |
| `httpPort` | 控制面端口 | 必需 |
| `appType` | `3` | 0 未知 / 1 musicxx / 2 lumenxx / 3 agentxx |
| `app` | `agentxx` | 给人看的应用名（命令行与日志显示用；对方不读这个字段也不影响） |
| `ver` | 控制面协议版本 | 与 `/active` 的 `version` 一致 |
| `name` | 显示名 | 主机名 |
| `viewName` | 同上 | 兼容字段（musicxx 用这个名字显示） |
| `plat` | windows / linux / macos / android | |
| `dev` | `getDeviceId()` | 同机分组用；`cid` 每进程不同，靠它认出"同一台机器" |
| `mode` | tui / stdio / server | agentxx 扩展，命令行显示用 |
| `cap` | 逗号分隔 | `agent,sessions,mcp,events` |
| `lanType` | `2` | 兼容字段：2 = 开通 |
| `ctrlType` | `2` | 兼容字段：固定"询问"（3.11 的规则） |
| `uid` | `-1` | 兼容字段，agentxx 没有账号 |

为什么 `cid` 用每进程 ID：musicxx 用 `cid` 做"是不是自己"的去重与设备身份，同一安装只有一个
`cid`。agentxx 明确支持单机多进程，如果几个进程共用一个 `cid`，对方（和我们的命令行）会把它们
当成同一台设备合并掉。所以 `cid = runtimeId`，机器身份另放 `dev` 字段。

**浏览**

1. 启动后连发三次 PTR 查询（0 秒、1 秒、3 秒），之后每 30 秒一次（与 musicxx 的扫描周期一致）；
2. 收到的应答里通常同时带 PTR/SRV/TXT/A，一次就能建出设备记录；只带 PTR 的实现，再针对实例名
   查询 SRV/TXT、针对 SRV 目标查询 A（`.local` 名字不能交给系统解析器）；
3. 忽略 `cid` 等于自己的记录；
4. 设备记录按 `cid` 去重，`lastSeenMs` 每次收到记录或 HTTP 成功时刷新。

**报文编解码**（新写，`agentxx/control/mdns.{h,cpp}`）

- 解析：DNS 头、问题段、资源记录段；名字支持压缩指针；类型只处理 PTR(12) / SRV(33) / TXT(16) /
  A(1)，其余跳过（按 RDLENGTH 跳过，不报错）；
- 生成：只写不压缩的名字（合法但略长），足够本项目使用；
- 边界：单个报文最大 9000 字节（mDNS 上限）；TXT 超长时截断并记警告，不发畸形包。

**依赖补充**（`cxx_utilxx` 的 `UdpConfig` 加两个字段）

| 字段 | 默认 | 用途 |
|---|---|---|
| `multicastTtl` | 1 | mDNS 要求 255；组播接收方会丢弃 TTL 不对的报文 |
| `reusePort` | false | macOS 需要 `SO_REUSEPORT` 才能多进程绑定 5353 |

两处都在 `UdpConfig` 里加字段并在打开 socket 时设置，不动现有调用方（默认值保持当前行为）。

**存活**

- 每 30 秒对每个设备 `GET /active`（3 秒超时，失败不记错误日志）；
- 7 分钟无任何通信判离线；离线不移除记录，标记 `offline`，命令行默认不显示；
- 清理定时器 60 秒跑一次；
- 这些取值与 musicxx 一致，两个应用在同一个列表里显示的状态才一致。

**手工设备**：`agentxx cli devices add 192.168.1.20:7007` 写进 `{data_dir}/control/peers.json`
的 `manual` 段，与发现结果合并；`remove` 删除。用途是多网卡或 5353 被占用时仍能连上（不引入配置键）。

**多网卡**：v1 只加入默认网卡的组播组、只从默认路由发包。机器同时接有线和无线时，另一网段
可能收不到广播，用上面的手工设备补上。多网卡广播列为 P5 可选项。

**端口被占用**：5353 被别的程序独占（没开地址复用）时，启动记录一条警告，发现能力降级为
"注册文件 + 手工设备"，其余功能不受影响。

### 3.10 与 musicxx / lumenxx 互通

**身份声明**

- agentxx 声明 `appType=3`、`app=agentxx`。musicxx 的规则是"同类型 = 本机 appType 或 0"，
  所以它会列出 agentxx 但标成"不是同一个 APP"，不显示控制入口；lumenxx 同理。这正是我们要的：
  不误导用户去点一个做不到的控制按钮。
- 新增 `appType=3` 不需要两个应用改代码：它们本来就不按 appType 过滤列表。

**agentxx 命令行 → musicxx / lumenxx**

| 步骤 | 调用 | 说明 |
|---|---|---|
| 1 | `GET /active` | 取 `clientId`、`version`、`httpPort`，确认可达与版本 |
| 2 | `GET /auth/token` | 需要时申请令牌（对方本机弹窗确认） |
| 3 | `POST /cli` | `{"cmd":…,"args":…}` 原样转发；先 `GET /cli/list` 取它的命令表，命令行不猜 |
| 4 | `POST /control`（带令牌头） | 需要发它的播放指令时用（`cli call` 转成 `{"id":N,…}`） |

- 我们没有账号，`sign` 算不出"同账号"，所以跨设备一律用令牌；
- 令牌由 `agentxx cli token fetch --target <cid>` 向对方申请（走它的 `GET /auth/token`）；
- 令牌与手工设备在同一个文件（`{data_dir}/control/peers.json`）的不同段：`peers.<cid> →
  {token, address, lastPort, savedAtMs}`，文件权限 0600；`cli token list` 展示，
  `cli token revoke` 删除（这里存的是别人签给我们的；我们签给别人的令牌在 3.11 的 `global.db`）；
- 端口会变（对方默认随机端口），所以每次发现后按 `httpPort` 更新，不缓存端口；
- 命令行把这类目标标成 `app=musicxx` / `app=lumenxx`，`--target` 接受它们的 `cid`。

**musicxx / lumenxx → agentxx**

| 它们的调用 | 我们的处理 |
|---|---|
| `GET /active` | 返回兼容结构（见下），它们据此显示设备 |
| `GET /help` | 纯文本说明，告诉对方怎么申请令牌、怎么调 `/cli` |
| `GET /auth/token` | 弹本机询问；同意后签发令牌 |
| `POST /cli` | 走我们的命令表（响应格式与它们一致：`{ok,cmd?,data?\|error?}`） |
| `POST /control` | 兼容层：私有指令号映射到命令表（见下），它们的指令号回 `4004` |
| `WS /connectEvent` | 不实现，回 `4024`（用它们的错误码表示这个服务不支持） |

`/active` 响应：

```json
{"code": 2000, "tip": "",
 "data": {"clientId": "ax-7f3c9a12", "appType": 3, "version": 1, "httpPort": 7007,
          "uid": -1, "name": "macbook", "viewName": "macbook",
          "platform": "windows", "lanServerType": 2, "acceptRemoteCtrl": 2,
          "runtimeId": "ax-7f3c9a12", "deviceId": "9f2c…", "mode": "server",
          "app": "agentxx", "appVersion": "0.9.1", "startedAtMs": 1767225600000,
          "capabilities": ["agent", "sessions", "mcp", "events"]}}
```

`/control` 私有指令号（对方指令号一律 `4004`）：

| id | 命令 |
|---|---|
| 100001 | `input.send` |
| 100002 | `input.cancel` |
| 100003 | `session.list` |
| 100004 | `session.select` |
| 100010 | `app.info` |

响应沿用它们的结构 `{code, data, tip}`：成功 `2000`、参数问题 `4010`、鉴权 `4001`、
未知指令 `4004`。

**不做的事**：媒体共享（`/parseSrc` / `/getSrc`）、同步播放、授权弹窗的"同账号"判定、
`sign` 计算。这些在 agentxx 里没有对应物，写进非目标。

### 3.11 安全

这一节的结论先说：**远程 `input.send` 等于让远端驱动一个带全部工具的 agent**，
和用户自己在本机敲一样。权限中间件管的是"模型发起的工具调用"，不是进程隔离
（见 [security.md](../../../docs/zh-cn/design/security.md)）。所以远程访问固定为"密码或令牌"，
没有"公开"档；`/agent` 另由 `server.agentServer.public` 决定能不能从非本机连。

**三种凭据**

| 凭据 | 来源 | 存放 | 权限 |
|---|---|---|---|
| 本机令牌 | 每个 runtime 启动时生成（32 字节随机） | 注册文件（POSIX 0600） | 全权限，等同本机用户 |
| 密码 | 配置 `server.agentServer.password`（`--password` 覆盖） | 配置文件（明文） | 全权限；同时是 `/agent` 的握手密码 |
| 远程令牌 | 本机用户同意后签发 | `{data_dir}/sqlite/global.db` 的设置表（`control.peer.tokens`） | 按范围：`read` / `chat` / `full` |

三者在请求里用同一个位置携带，值可以是密码，也可以是令牌：

- `Authorization: Bearer <凭据>`（推荐）
- `X-Agentxx-Password: <凭据>`
- `?password=<凭据>`（WebSocket 与不便设头的客户端）
- 旧写法 `X-Agentxx-Token` / `Token` / `?token=` 仍接受，文档标为旧写法（`--token` 也保留为
  `--password` 的别名，启动时告警一次）

密码与"本机同意后签发令牌"是两件事：密码是配置文件里的长期钥匙（给固定设备/自己的脚本用），
令牌是临时给某台设备的本机同意记录（可限范围、可撤销）。

**鉴权检查顺序**

```text
1. 来源是回环或本机网卡地址            → 通过（local）
2. 命中本机令牌                        → 通过（localToken）
3. 命中密码（server.agentServer.password） → 通过（password，全权限）
4. 命中远程令牌、且范围够本次命令      → 通过（token）
5. 有界面可问                          → 弹询问（30 秒），同意后签发令牌并回写响应头
6. 其它                                → 拒绝（needToken / askDenied / askTimeout / askUnavailable）
```

- 本机判定与 musicxx 一致：回环地址，或本机自己的网卡地址；自动分配的 169.254.x.x 地址与
  组播地址**不算**本机；
- 没有界面（`jsonl`、后台进程、启动未完成）时不做询问，直接回 `askUnavailable`；
- 同一来源 30 秒内只弹一次，等待中的请求共用同一个结果；不同来源排队，上限 8。

**`/agent` 的连接规则**（完整通话协议，与上面控制面的鉴权分开）

| 来源 | `server.agentServer.public` | 密码 | 结果 |
|---|---|---|---|
| 本机（回环或本机网卡地址） | 任意 | **不校验** | 通过 |
| 非本机 | `false`（默认） | 任意 | 拒：`hello_ack{ok:false, reason:"not_public"}` |
| 非本机 | `true` | 正确 | 通过 |
| 非本机 | `true` | 缺失/错误 | 拒：`hello_ack{ok:false, reason:"not_authorized"}` |

实现：`handleWs()` 从 `ws.next_layer().socket().remote_endpoint()` 取对端地址，作为参数传给
`serveTransport()`；本机判定与控制面共用一个函数（新增 `agentxx/control/net_peer.{h,cpp}`）。
现在 `serveTransport()` 的鉴权是 `token.empty() || hello->token == token`，改成
"本机跳过 → 非本机看 `public` → 再比密码"。`AgentServer::Config` 的 `token` 改名为 `password`
（仓内自有接口，没有外部使用者）。

**命令级检查**：过了鉴权再看命令的 `safety`。`local` 命令在远程来源直接拒绝；
`remote_confirm` 只在非本机来源时弹询问（每次都要点），本机来源直接执行。

令牌范围与命令的对应：

| 范围 | 能执行命令 |
|---|---|
| `read` | `app.ping`、`app.info`、`session.list/current/context/stats`、`model.list`、`tool.list`、`async.list`、`lan.devices`、`lan.status` |
| `chat` | `read` 全部 + `input.*`、`interrupt.*`、`session.new/select/rename/compact`、`model.select`、`async.cancel` |
| `full` | 以上全部 + `remote_confirm` 类命令（仍需本机逐次确认） |

插件注册的命令不细分范围：`remote_safe` 的需要 `full` 令牌（插件只声明"能不能远程调"，
没声明"会不会改东西"，按最严处理）；`local` 的不出现在任何范围里，只接受本机来源（3.14.2）。

**审计**：每条来自非回环地址的命令写一条 Info 日志（来源地址、令牌 id、命令名、耗时、结果码）
和一条事件 `agentxx.agent.control.remote`（值里带同样字段），`app.log` 与 `cli watch` 都能看到。
深链接转来的命令虽然是回环地址，也另记一条（`source=deeplink`，见 3.8.4）。
日志不记录令牌原文与命令正文（正文可能含用户隐私），需要正文时开 `dev_mode`。

**其它**

- 频率限制见 3.2；
- 注册文件里的令牌只对本机同用户可读，不做跨用户隔离的承诺；
- 密码写在配置文件里（明文），与所有 yaml 密钥同等对待：不要提交到公共仓库，不要把真实密码
  写进示例；
- HTTP 明文，不做 TLS：局域网内的密码与令牌可被抓包。文档与 `/help` 里写明"不要在不可信网络使用"；
- 控制面默认绑定 `0.0.0.0`，这意味着同一局域网的设备能看到端口并尝试访问——它们必须过上面
  的鉴权，或者由你本机点一次"允许"；`/agent` 默认只接受本机（`server.agentServer.public=false`）。

### 3.12 配置：新增 `server` 段

只加一个配置段、三个键（其余仍是固定参数）。三个键都归"服务端"（只有跑 agent 的进程读）。

| 键 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `server.host` | string | `0.0.0.0` | 整个服务的监听地址（控制面与 `/agent` 共用）；等同 `--host`，命令行优先 |
| `server.agentServer.public` | bool | `false` | `/agent` 是否允许非本机连接；为 `false` 时非本机一律 `403`，与密码无关 |
| `server.agentServer.password` | string | 空 | `/agent` 的握手密码，也是控制面的长期凭据；等同 `--password`；空 = 启动时随机生成并写日志 |

说明：

- `--token` 改名为 `--password`，`--token` 保留为别名并在启动时告警一次；环境变量/URL 写法同步
  （`?password=`，`?token=` 仍接受）。
- 密码为空时启动生成一枚随机密码（只在日志里出现一次），行为与现在 `AgentServer` 自动生成令牌一致；
  这样默认启动即可用，不必先配一个密码。要固定凭据就写配置或用 `--password`。
- `server.agentServer.public=false` 不会影响控制面（`/cli`、`/mcp`、`/active`）；它只保护完整通话
  协议。需要远程 TUI（`agentxx tui --agent ws://…`）时必须显式打开它并给密码。
- 本轮不加 `server.port`（端口仍用 `--port`）、不加任何 `enable` 类开关。

固定参数（写在 `agentxx/control/constants.h`，测试可引用）：

| 项 | 值 |
|---|---|
| `tui` / `stdio` 端口 | `0`（随机） |
| `server` 端口 | `--port`，默认 `7007` |
| 注册目录 | `{系统临时目录}/agentxx/runtime` |
| 手工设备与音乐系令牌 | `{data_dir}/control/peers.json` |
| mDNS 服务类型 | `_boolxx-service._udp` |
| mDNS 记录 TTL | 120 秒（60 秒重发） |
| mDNS 查询周期 | 30 秒（启动 0/1/3 秒三次） |
| 设备离线判定 | 7 分钟无通信 |
| 设备清理周期 | 60 秒 |
| 询问等待 | 30 秒 |
| 无订阅者时中断等待 | 30 秒 |
| 事件流心跳 | 15 秒 |
| 频率限制 | `/cli` 60 次/分钟、`/auth/token` 10 次/分钟 |
| 控制面协议版本 | `1` |

### 3.13 代码结构

**库（`agent/lib`）**

```
include/agentxx/control/
  identity.h            RuntimeIdentity、注册文件读写、过期判断、界面活跃时间
  command.h             命令描述（名字、参数结构、安全级别、处理函数签名）、CommandContext
  command_registry.h    注册、查找、参数检查、生成自描述表
  control_client_io.h   ControlClientAgentIO（接入会话控制器的客户端端点）
  control_plane.h       控制面组装：HTTP 路由、鉴权、事件流、MCP 挂载、生命周期
  control_auth.h        本机令牌、密码、远程令牌、鉴权检查、频率限制
  net_peer.h            对端地址与本机地址判定（控制面与 /agent 共用）
  event_stream.h        SSE 事件流（订阅控制面端点与总线前缀）
  mcp_bridge.h          命令表 → MCP 工具表
  plugin_control_bridge.h  命令表的插件接口：注册、注销、调用（插件命令与内置命令同表）
  deeplink.h            agentxx:// 解析、目标选择、转发
  uri_scheme.h          各平台的链接处理器注册
  mdns.h                mDNS 报文编解码（PTR/SRV/TXT/A）
  discovery.h           广播、浏览、设备表、存活与清理
  peer_client.h         访问 musicxx / lumenxx 的客户端（/active、/auth/token、/cli、/control）
  constants.h           3.12 的固定参数
src/control/
  identity.cpp  command_registry.cpp  control_client_io.cpp  control_plane.cpp
  control_auth.cpp  event_stream.cpp  mcp_bridge.cpp  deeplink.cpp  uri_scheme.cpp
  mdns.cpp  discovery.cpp  peer_client.cpp  net_peer.cpp  plugin_control_bridge.cpp
  commands_app.cpp  commands_session.cpp  commands_model.cpp  commands_lan.cpp
src/ffi/
  ffi_cli.cpp           op `cli.exec` 与 `agentxx_ffi_cli_exec` 的共用实现（查命令表 → 同一套处理函数）
```

**客户端（`agent/client`）**

```
src/control/cli_runner.cpp       `agentxx cli` 子命令解析、目标解析、输出与退出码
src/control/cli_client.cpp       HTTP 客户端（/cli、/cli/stream、/auth/token）
src/control/cli_music.cpp        musicxx / lumenxx 适配（/cli、/control）
src/control/deeplink_front.cpp   接收进程：解析链接、选目标、转发
src/control/mcp_runner.cpp       `agentxx mcp` stdio 形态
```

**要改的既有文件**

| 文件 | 改动 |
|---|---|
| `agent/client/main.cpp` | 模式改名（`cli` → `stdio`）；新增 `cli`（控制命令行，配置加载前处理）与 `mcp` 两个形态；帮助文案更新；三个启动控制面的位置（`server`、本地 `tui`、`stdio`） |
| `agent/client/src/mode_runners.cpp` | `runLocalCliUnified` / `runRemoteCli` 改名与文案；本地 `tui` / `stdio` 启动控制面 |
| `agent/lib/include/agentxx/agent/io/session_server_agent_io.h` + `.cpp` | `attachClient()` 增加角色参数（`Ui` / `Control`）；`hasAliveClient()` 只统计 `Ui` |
| `agent/lib/include/agentxx/agent/session_runtime.h` + `src/agent/session_runtime.cpp` | `Config` 加内部字段 `controlPlane`（FFI 传 false：不开 HTTP，但命令表与 `ControlClientAgentIO` 照建，给 `cli.exec` 用）；本地 `tui` / `stdio` 在 `runMain()` 里 `init()` 之后启动控制面 |
| `agent/lib/include/agentxx/agent/io/agent_server.h` + `.cpp` | 新增 `controllerFor(sessionId)`；`server` 模式启动控制面 |
| `agent/lib/include/agentxx/agent/context.h` + `.cpp` | 挂 `RuntimeIdentity`（只读，全进程一份）与每个 agent 自己的命令表（插件注册按 agent 隔离） |
| `agent/lib/include/agentxx/plugin/api/plugin_api.h` | 新表 `agentxx.agent.control` 的结构体、常量与四件套宏（3.14.2） |
| `agent/lib/include/agentxx/plugin/plugin_interfaces.h` + `agent/lib/src/plugin/plugin_manager_vtable.cpp` | 新表的 IID、版本与实现入口 |
| `agent/lib/include/agentxx/plugin/plugin_manager.h` | `kInterfaceTableCount` `9 + 9` → `10 + 9` |
| `agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h` | `AgentIfaces` 增加 `control` 句柄与两个便捷封装 |
| `agent/plugins/example_feature/example_feature.cpp` + `plugin.yaml` | 示例：在 `mount` 里注册两条命令（`remote_safe` 与 `local` 各一条），再用 `call_command` 调一次内置命令；`plugin.yaml` 的 `interfaces.optional` 加上 `agentxx.agent.control` |
| `agent/test/core/test_boundaries.cpp` + `docs/zh-cn/design/plugins.md` + 根 `AGENTS.md` | 新表的成员顺序、基线与版本校验；文档的表清单与"插件能做什么"补一条；接口表数量三处同步 |
| `agent/lib/include/agentxx/ffi_api.h` + `src/ffi/ffi_cli.cpp` + `ffi_symbols.map` | 新增 `agentxx_ffi_cli_exec` 与 op `cli.exec`；`AGENTXX_FFI_API_VERSION` 5 → 6；导出符号 24 → 25 |
| `agent/lib/include/agentxx/agent/config.h` + `agent/client/src/config_loader.cpp` | 新增 `server.host` / `server.agentServer.public` / `server.agentServer.password` 三个键的读取与默认值 |
| `agent/lib/include/agentxx/agent/io/agent_io_transport.h` + `wire_protocol.*` | `hello_ack` 增加可选 `runtimeId`（老客户端忽略） |
| `agent/third_party/cxx_utilxx/include/utilxx/udp.h` + `src/udp.cpp` | `UdpConfig` 增加 `multicastTtl` / `reusePort` |
| `agent/test/test.cpp` + `agent/test/core/test_control_*.cpp` | 新测试模块；`test_config_keys` 补三个新键 |
| `README.md`、`docs/zh-cn/design/*.md` | `agentxx cli` → `agentxx stdio`；`--token` → `--password`；新增 `control-plane.md`；更新 `index.md` 的代码结构与运行形态表、`ffi.md` 的新导出与 op |

**测试模块**（名字与现有风格一致）

`control_identity`、`control_commands`、`control_http`、`control_stream`、`control_mdns`、
`control_uri`、`control_cli`、`control_peer`（音乐系适配，用本地假服务器）、
`control_plugin`（示例插件注册命令与调用）。

### 3.14 插件接口（统一扩展点）

#### 3.14.1 为什么加这一层

插件现在能扩展的地方有三类：工具（`agentxx.agent.tools`，给模型调）、能力实现（capability，
给主程序取值）、广播（给事件用）。控制面带来的是**命令**：有名字、有参数结构、有安全级别、有统一答复。
它和上面三类都不重合：

| 已有机制 | 解决什么 | 和命令的差别 |
|---|---|---|
| `agentxx.agent.tools` | 模型调用的工具 | 参数由模型生成，成败写在工具结果里；没有安全级别，不对 HTTP / MCP 暴露，脚本调不到 |
| capability | 主程序声明、插件实现或读取的值 | 是取值点：没有参数结构、没有错误码、没有安全级别 |
| broadcast | 主程序声明频道、插件订阅或发布 | 单向通知，没有结果 |
| `agentxx.agent.runtime` | 插件读运行信息 | 只读 |

缺的是两头：

- **出口**：插件里的东西想触发一次动作（chatbot 收到新消息、定时器到点、监控超过阈值），
  现在只能直接调用 C++ 接口，或者插件自己再开一个 HTTP 服务；
- **入口**：插件的功能想被脚本、MCP 客户端、深链接、命令行调到，现在只能注册成工具给模型。

所以加一张业务表 `agentxx.agent.control`。它是命令表的插件接口，不新建执行引擎：注册进去的
命令与内置命令同表、同参数检查、同安全级别、同答复信封；插件也经这张表调用任何命令
（含别的插件注册的）。

#### 3.14.2 表结构（`agentxx.agent.control`，VERSION 1）

三个函数成员，全部按 `plugin_api.h` 文件头的异步操作约定：返回 `PluginxxOperatorHandle*`，
NULL = 未受理并写 `error_out`（回调不会被调）；受理后回调恰好一次，在插件自己的执行线程发出；
可用 `pluginxx.cancel` 的 `op_cancel` 取消。

```c
#define AGENTXX_PLUGIN_IFACE_AGENT_CONTROL             AGENTXX_TABLE_ID("agent_control")
#define AGENTXX_PLUGIN_IFACE_AGENT_CONTROL_VERSION     1
#define AGENTXX_PLUGIN_IFACE_AGENT_CONTROL_MIN_VERSION 1
#define AGENTXX_PLUGIN_IFACE_AGENT_CONTROL_BASELINE_SIZE sizeof(AgentxxPluginControlIface)

typedef struct AgentxxPluginControlIface {
    int32_t  version;     ///< 主程序填 AGENTXX_PLUGIN_IFACE_AGENT_CONTROL_VERSION
    uint32_t struct_size; ///< 主程序填 sizeof(AgentxxPluginControlIface)

    /// 注册一条命令（**异步**）
    PluginxxOperatorHandle*(PLUGINXX_CALL* register_command)(
        const PluginxxHost*             host,
        const PluginxxScopeRef*         agent,
        const AgentxxPluginCommandSpec* spec,
        PluginxxOperatorCallback        cb,
        void*                           ud,
        PluginxxString*                 error_out);

    /// 注销本挂载注册的命令（**异步**；按全名或短名）
    PluginxxOperatorHandle*(PLUGINXX_CALL* unregister_command)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* name,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out);

    /// 调用一条命令（**异步**；内置命令与插件命令同一个入口）
    PluginxxOperatorHandle*(PLUGINXX_CALL* call_command)(
        const PluginxxHost*                host,
        const PluginxxScopeRef*            agent,
        const AgentxxPluginCommandRequest* request,
        AgentxxPluginCommandCallback       cb,
        void*                              ud,
        PluginxxString*                    error_out);
} AgentxxPluginControlIface;
```

完成回调分两段表达：`status` 说这条命令有没有得到答复，`payload` 是 CLI 信封
（`{"ok":true,"cmd":"…","runtimeId":"…","data":{…}}` 或 `{"ok":false,"error":{…}}`）：

```c
typedef void (PLUGINXX_CALL* AgentxxPluginCommandCallback)(
    void* ud, int32_t status, const PluginxxStringView* result_json);
```

- `PLUGINXX_OPERATOR_OK`：命令执行完毕，业务结果看信封里的 `ok`；
- `PLUGINXX_OPERATOR_FAILED`：命令没执行（名字不存在、参数不合法、来源不允许），原因在
  `error_out`（受理前）或信封的 `error` 里；
- `PLUGINXX_OPERATOR_CANCELED`：被取消，或命令所在的 agent 正在收尾。

注册内容（`AgentxxPluginCommandSpec`；字符串视图只在本次调用期间有效，主程序先拷贝）：

```c
/* 头文件里的顺序：先 AgentxxPluginCommandCallback 与 AgentxxPluginCommandExecute 两个 typedef，
   再是下面的注册结构；这里按阅读顺序先给结构，两个 typedef 在本节后半部分 */
#define AGENTXX_PLUGIN_COMMAND_SAFETY_REMOTE_SAFE 0 ///< 默认：本机与远程（令牌范围够）都能调
#define AGENTXX_PLUGIN_COMMAND_SAFETY_LOCAL       1 ///< 只接受本机来源

#define AGENTXX_PLUGIN_COMMAND_FACE_HTTP   (1u << 0)
#define AGENTXX_PLUGIN_COMMAND_FACE_MCP    (1u << 1)
#define AGENTXX_PLUGIN_COMMAND_FACE_FFI    (1u << 2)
#define AGENTXX_PLUGIN_COMMAND_FACE_PLUGIN (1u << 3)

typedef struct AgentxxPluginCommandSpec {
    uint32_t struct_size; ///< sizeof(AgentxxPluginCommandSpec); 0 = 基线布局
    uint32_t _reserved;

    const PluginxxStringView* name;         ///< 短名, 如 "messages.list"
    const PluginxxStringView* summary;      ///< 一行说明
    const PluginxxStringView* params_json;  ///< 参数结构 (JSON Schema 片段; 空视图 = 不带参数)
    int32_t                   safety;       ///< AGENTXX_PLUGIN_COMMAND_SAFETY_*
    uint32_t                  faces;        ///< AGENTXX_PLUGIN_COMMAND_FACE_* 的按位或
    int32_t                   mcp_tool;     ///< 非 0: 在 MCP 里单独成一个工具 (3.14.6)

    /// 谁执行: 把已有的能力或广播直接暴露成命令 (二选一)
    /// - `{"kind":"capability","id":"agentxx.xxx"}`
    /// - `{"kind":"broadcast","id":"plugin.<插件 id>.<频道>"}`
    /// 空视图 = 用下面的 `execute`
    const PluginxxStringView* target_json;

    /// 执行函数 (target_json 为空时必填; 完成回调恰好一次)
    AgentxxPluginCommandExecute execute;
    void*                      execute_ud;
} AgentxxPluginCommandSpec;
```

`target_json` 的作用是让已经存在的能力或频道直接成为一条命令，插件不必再写执行代码：能力按
`capabilityAsync` 调，广播按 `publish_broadcast` 发，结果分别包成信封的 `data` 与
`{"published":true}`。没有 `target_json` 就必须给 `execute`：

```c
typedef PluginxxOperatorHandle*(PLUGINXX_CALL* AgentxxPluginCommandExecute)(
    void*                      user_data,
    const PluginxxStringView*  args_json,
    const PluginxxStringView*  context_json,
    AgentxxPluginCommandCallback cb,
    void*                      cb_ud);
```

`context_json` 给调用上下文（`{"cmd","source","sessionId","runtimeId"}`），插件用它区分"谁在调我"；
不需要时忽略。`execute` 返回 NULL 表示没受理：命令按 `internal` 失败，`error_out` 的内容原样
带进信封的 `error.message`。

注册规则：

- 只允许根 agent 在 `mount` 回调里注册（与工具、权限、提示词一致）；在 `start` 里注册返回
  `AGENTXX_RESULT_ERR_NO_AGENT`，且不产生任何副作用；
- 对外全名是 `plugin.<插件 id>.<短名>`，短名只允许小写字母、数字、`_` 与 `.`；短名里带
  `plugin.` 前缀直接 `AGENTXX_RESULT_ERR_ARG`；
- 不能覆盖内置命令；同一 agent 里短名重复回 `AGENTXX_RESULT_ERR_CONFLICT`；
- 只能注销自己注册的命令，注销别家的回 `AGENTXX_RESULT_ERR_NOT_OWNER`；
- 插件卸载、`stop`、agent 销毁时自动撤销，插件不必自己清理。

#### 3.14.3 插件调用命令

`call_command` 的 `request` 与 HTTP `/cli` 的三种请求体一致（`cmd + args` / `uri` / `argv`），
插件看的是同一份写法与同一份文档：

```c
typedef struct AgentxxPluginCommandRequest {
    uint32_t struct_size;
    uint32_t _reserved;

    const PluginxxStringView* cmd;        ///< 与下面三者选一
    const PluginxxStringView* args_json;
    const PluginxxStringView* uri;
    const PluginxxStringView* argv_json;
    const PluginxxStringView* session_id; ///< 可选; 空视图 = 控制面的默认会话
    int64_t                   timeout_ms; ///< 0 = 用命令自己的默认超时
} AgentxxPluginCommandRequest;
```

来源与检查：

- 插件调用记为来源 `plugin`，等同本机来源：`local` 命令允许；`remote_confirm` 不再弹询问
  （进程内调用，弹了只会卡住自己），审计里记 `source=plugin.<插件 id>`；
- 记录不代表可以替用户做决定：命令的效果与用户自己调用一样，`app.log`、事件流与审计里都能
  追到是哪个插件发的；
- 嵌套深度上限 8；插件命令重入自身直接回 `permission_denied`，避免递归把进程卡住；
- 取消走 `pluginxx.cancel` 的 `op_cancel`，落到命令执行方原来的取消路径（与 HTTP 断开等价）；
- 远程来源调用插件命令时，来源是**真实对端地址**，不是插件：插件命令的 `safety` 按对端检查，
  声明 `local` 的命令对远程一律 `permission_denied`。"我是插件"不能给别人开口子；
- 远程调插件命令需要 `full` 范围的令牌：插件没有声明 `read` / `chat` 这一层粒度，按最严处理。

#### 3.14.4 一处实现，五个出口

命令的定义与执行只有一份，出口只是包装：

| 出口 | 包装 |
|---|---|
| HTTP `/cli`（`agentxx cli` 也走它） | `ControlPlane::handleCli()` → `CommandRegistry::run()` |
| MCP `/mcp` | `McpBridge` 把命令表映射成工具表，处理函数调 `run()` |
| FFI `cli.exec` / `agentxx_ffi_cli_exec` | `FfiCli::run()` → 同一张表，控制器来自 FFI 运行时（不走 HTTP） |
| 插件 `call_command` | `PluginControlBridge::run()` → 同一张表 |
| 深链接 | `agentxx cli open` 转发到目标 runtime 的 `/cli` |

`faces` 与自描述保持一致：`app.commands` 返回的条目带 `faces` 与 `source`（`builtin` 或
`plugin.<id>`），某出口看到 `faces` 里没有自己的位就回 `unsupported`，而不是执行完再说"不支持"。
插件注册的命令默认四个位都有；`plugin` 位不能去掉，否则插件之间没法互相配合。

插件命令的异步等待放在 `PluginControlBridge`：控制面在 agent io 线程上发起调用，拿到
`PluginxxOperatorHandle*` 后登记一个一次性的等待点；插件执行线程回调时投递回 io 线程恢复，
不阻塞任何线程。调用方超时（`timeoutMs` 到期；不传时按命令自己的默认，`input.send` 这类没有上限）
时取消该句柄并按 `timeout` 回信封。

#### 3.14.5 生命周期与多实例

- `register_command` 完成时命令已生效，插件随后 `call_command` 能查到它；
- 卸载、`stop`、agent 销毁：命令随注册一起撤销；进行中的调用回 `PLUGINXX_OPERATOR_CANCELED`；
- 同一动态库的多个实例（多个 agent 各一份）：命令注册在各 agent 自己的命令表里，短名相同也不
  冲突；实例状态只放各自的堆块，回调经 `spec.execute_ud` 恢复，禁止可变全局与函数级 static；
- 主程序重启或插件重载后不保留命令，由 `mount` 重新注册（与工具一致）；
- `app.plugins` 里能看到每个插件的命令条数与加载状态，排查"为什么调不到"时先看它。

#### 3.14.6 MCP 工具面的取舍

MCP 客户端看到的工具越多，模型越容易选错。规则：

- 内置命令：`remote_safe` 的按固定清单出一个 `agentxx_<命令下划线>` 工具（3.7 的表）；
  `local` 与 `remote_confirm` 的命令不单独出工具；
- 通用入口 `agentxx_command`（参数 `{command, args}`）覆盖全部 `remote_safe` 命令，
  新命令不必新增工具；
- 插件命令：默认只经 `agentxx_command` 调用；`mcp_tool` 非 0 **且** `safety` 为 `remote_safe`
  时，才单独出一个工具，名字固定 `agentxx_cmd_<插件 id>_<短名下划线>`，描述里写明
  "由插件 X 提供"。

这条规则让插件加命令不会无限扩大 MCP 工具面，也让"插件能不能被 AI 客户端直接看到"由插件自己
声明、由 `safety` 保证。

#### 3.14.7 接口表清单与校验

- agent 侧从 **18 张**变 **19 张**：9 张通用表 + 10 张业务表（新增 `agent_control`）；
  `plugin_manager.h` 的 `kInterfaceTableCount` 改成 `10 + 9`；
- 新表四件套（IID / `struct_size` / `VERSION` + `MIN_VERSION` / `BASELINE_SIZE`）进
  `plugin_api.h`，实现进 `plugin_manager_vtable.cpp`；`boundaries` 校验成员顺序、基线与版本号，
  并核对常量、`plugins.md` 与根 `AGENTS.md` 三处一致；
- `agent_plugin_kit.h` 的 `AgentIfaces` 增加 `control` 句柄与两个便捷封装
  （`registerControlCommand()` / `callControlCommand()`），插件按 `ifaceHas` 判空后使用；
- 示例放在 `agent/plugins/example_feature`：在 `mount` 里注册两条命令（`remote_safe` 与 `local`
  各一条），再用 `call_command` 调一次内置命令；`plugin.yaml` 的 `interfaces.optional` 声明
  新表（主程序没这张表时插件照常加载，只是命令不注册）（P6 一起做）；
- client 侧仍是 16 张，不变：命令由 agent 端执行，客户端不新增表。

### 3.15 分阶段实施

每一步都能单独编译、单独验证，做完就能用。

**P0 模式改名与身份**

- 改：`main.cpp` 的模式表与帮助文案、`mode_runners.cpp` 的函数名与文案、`identity.h/.cpp`、
  `context.h` 挂标识、`cli list` / `doctor` / `version`（只读注册文件，不连端口）；
- 验证：`agentxx stdio` 与原 `agentxx cli` 行为一致；`agentxx cli` 打印用法并提示改名；
  同机开三个 `agentxx tui`（不同工作目录）+ 一个 `agentxx server`，`agentxx cli list`
  列出四个 ID，工作目录匹配项带 `*`；杀掉一个进程后 5 秒内不再显示。

**P1 控制面与命令行**

- 改：`control_plane`（HTTP + 鉴权 + 本机令牌）、`command_registry`、`commands_session`（会话与输入）、
  `commands_model`、`control_client_io`、`SessionServerAgentIO` 的角色参数、`AgentServer::controllerFor`、
  `event_stream`（`delta` / `turn_result` / `interrupt`）、`cli ping` / `info` / `send` / `watch` /
  `sessions` / `models` / `status` / `context` / `cancel` / `commands` / `call`；
- 验证：`cli send "1+1=?" --target ax-…` 拿到回复；`--stream` 逐字打印；两个 `cli` 同时发命令时
  按顺序排队（`input_ack.status=queued`）；非本机地址访问 `/cli` 被拒（此时还没做询问，返回
  `askUnavailable`）。

**P2 MCP、FFI 入口与会话命令补全**

- 改：`mcp_bridge`、`/mcp` 挂载、`agentxx mcp` stdio 形态、`ffi_cli.cpp`（op `cli.exec` +
  `agentxx_ffi_cli_exec`）、`permission.*`、`interrupt.*`、`input.queue.*`、`async.*`、`tool.list`、
  `session.rename/compact`、`app.stop`、询问卡片（TUI）；
- 验证：MCP 客户端（Inspector 或 `test_mcp` 风格测试）列出工具、调 `agentxx_chat` 得到回复、
  调 `agentxx_session_new` 后带 id 继续对话；stdio 形态下 stdout 只有 JSON-RPC；
  FFI：在 `ffi_c_api` 里用 `agentxx_ffi_cli_exec` 调 `app.ping` 与 `input.send` 拿到同一个信封，
  在事件回调线程里调它返回 `ERR_STATE`，不支持的命令（例如 `lan.devices`）回 `unsupported`。

**P3 深链接**

- 改：`deeplink.h` + `deeplink_front.cpp`、`uri_scheme.h`、`cli open`、`cli scheme`、
  `uiActiveMs` 更新、`model.add/remove`、`tool.call`、`app.plugins`、`event.read/publish`、
  `app.log`、`cli start`；
- 验证：`agentxx cli open "agentxx://send/?text=hi"` 在已有 runtime 上执行；
  开两个 `tui` 后点链接，落在最近活跃的那个（看日志里的目标 ID）；
  带 `target=` 时精确命中；`scheme uninstall` 后注册表项消失。

**P4 局域网发现与跨设备**

- 改：`mdns`、`discovery`、`/active`、`lan.*` 命令、`cli list --lan` / `cli devices`、
  `cli devices add/remove`、`cli --target <远程 runtime>`（agentxx ↔ agentxx）；
- 验证：两台机器在同一网段，互相 `cli list` 能看到对方（`app=agentxx`）；
  第一次调用弹确认、同意后拿到令牌并可直接再调；`--host 127.0.0.1` 启动时列表显示"未广播"。

**P5 与 musicxx / lumenxx 互通**

- 改：`peer_client`、`/control` 兼容层、`cli call` 对音乐系目标的适配、`cli token` 管理、
  审计与限流；可选：多网卡广播、MCP 调用上下文、`test_control_peer`；
- 验证：同一网段里 musicxx 的设置页能看到 agentxx（标为别的 APP）；agentxx 的 `cli list` 能看到
  musicxx 与 lumenxx；`cli token fetch --target <musicxx cid>` 在对方弹窗同意后拿到令牌，
  `cli call --target <cid> next` 让对方切歌。

**P6 插件接口（可与 P4 / P5 并行）**

- 改：`plugin_api.h` 的新表（3.14.2）、`plugin_manager_vtable.cpp` 的实现、`agent_plugin_kit.h` 的
  句柄与封装、`plugin_control_bridge`（注册进表、调用、卸载撤销、超时与取消）、`app.plugins`
  命令、MCP 里插件命令的导出规则（3.14.6）、`plugins.md` 与 `boundaries`；示例放进
  `agent/plugins/example_feature`（注册两条命令 + 调一次内置命令）；
- 验证：`example_feature` 启用后，`/cli/list` 能看到 `plugin.example_feature.<短名>`、
  `agentxx cli call` 能调、MCP 的 `agentxx_command` 能调、另一个插件经 `call_command` 能调；
  插件卸载后命令消失；声明 `local` 的命令从远程调回 `permission_denied`；插件命令重入自身被拒。

## 4. 边界与兼容

### 4.1 对外接口

| 接口 | 变化 |
|---|---|
| FFI | **版本 5 → 6**：新增 `agentxx_ffi_cli_exec`（导出符号 24 → 25）与 op `cli.exec`；其余符号与 op 不变 |
| Wire 协议 | 只加字段：`hello_ack.runtimeId`（可选，旧客户端忽略）；消息类型与语义不变 |
| 插件接口表（agent **18 → 19 张** / client 16 张） | agent 侧新增一张业务表 `agentxx.agent.control`（VERSION 1，3.14）；`kInterfaceTableCount` 改 `10 + 9`；旧插件不受影响（新表按需查询） |
| `/agent` WebSocket | 握手格式不变；鉴权改为"本机免密 → 非本机看 `server.agentServer.public` → 再比密码"（3.11）；默认绑定地址变为 `server.host`（默认 `0.0.0.0`） |
| 配置键 | 新增 `server.host` / `server.agentServer.public` / `server.agentServer.password` 三个（3.12） |
| 命令行参数 | `--token` → `--password`（旧名保留为别名，启动时告警）；`?token=` 仍接受 |
| 运行形态 | `cli` 改为控制命令行，原 stdio 交互模式改名为 `stdio`（**破坏性**：脚本里的 `agentxx cli` 要改成 `agentxx stdio`） |
| `server` 的默认监听地址 | `127.0.0.1` → `0.0.0.0`（**破坏性**：原本只在本机可达的 `/agent` 会绑定到局域网，但默认 `public=false` 仍拒非本机） |
| 新增 | `/cli`、`/cli/ping`、`/cli/list`、`/cli/stream`、`/active`、`/help`、`/auth/token`、`/mcp`、`/control`；`agentxx cli`、`agentxx mcp` 两种形态 |

三处破坏性改动（模式改名、`--token` 改名、默认监听地址）都在变更说明里单列，并在 `agentxx cli`
的用法提示、`README.md` 的升级说明里写明。

### 4.2 配置与数据

- 新增 3 个键（`server.*`），其余旧配置原样可用（加载阶段只读，不改写）；不配时行为与默认值一致。
- 密码存在 yaml 里，与其他密钥同样对待（不入公共仓库）。
- 注册文件在系统临时目录，随进程生命周期出现与消失；被异常退出留下的，读取方能识别并删除，
  用户也可以整个目录删掉，不影响任何持久数据。
- `peers.json`（手工设备与音乐系目标令牌）与 `global.db` 里的远程令牌是新增数据，
  删掉只是要重新授权或重新添加。

### 4.3 与 musicxx / lumenxx 的兼容边界

| 项 | 处理 |
|---|---|
| `cid` 语义 | 我们用每进程 ID，它们用每安装 ID。对方把我们当一台设备（每次进程启动换一个），我们把对方按它的 `cid` 去重。机器身份另放 `dev` 字段，命令行据此把同一台机器的多个 runtime 归组显示 |
| `appType=3` / `app=agentxx` | 它们会显示"不是同一个 APP"，不给控制入口；不误导用户 |
| `sign` 同账号 | 不实现（没有账号）。跨设备只用令牌 |
| `/control` 对方指令号 | 一律回 `4004`（未知指令），符合其协议约定 |
| `/connectEvent` | 不实现，回 `4024` |
| 端口 | 默认随机（与它们一致）；`server` 模式仍可固定 `--port` |

### 4.4 平台

| 平台 | 说明 |
|---|---|
| Windows | 链接处理器写 `HKCU`（不需要管理员）；首次绑定 `0.0.0.0` 会弹防火墙授权，回环监听不会 |
| Linux | 链接处理器写 `~/.local/share/applications` + `xdg-mime`；mDNS 需要 `SO_REUSEPORT` 的场景由新字段覆盖 |
| macOS | 不做链接注册（没有 `.app`）；mDNS 需要 `SO_REUSEPORT` |
| Android | 控制面可用；链接由外层应用声明 intent-filter；mDNS 受系统省电策略影响，只作尽力而为 |

### 4.5 明确不做

- 媒体共享与同步播放（`/parseSrc`、`/getSrc`、`/listenTogether`）；
- 账号体系与 `sign`；
- HTTPS / TLS / 证书；
- 控制面本身的 `enable` 类开关（只有 `server.agentServer.public` 控制 `/agent` 是否对外）；
- 把权限系统当隔离边界（见 `security.md`）；
- TUI 的设备管理页面（P4 只做询问卡片与命令行输出，页面另立任务）。

## 5. 验证

### 5.1 单元测试

| 模块 | 覆盖点 |
|---|---|
| `control_identity` | ID 生成与格式；注册文件写入/读取；pid 不存在、`startedAtMs` 过期、ping 不一致三种过期判断；`uiActiveMs` 节流写；并发写同一目录 |
| `control_commands` | 每个命令的参数检查（缺字段、类型错、越界）；安全级别过滤（`local` 在远程来源被拒）；结果结构；`faces` 字段与实际能力一致 |
| `control_http` | 路由命中与 404/405；三种请求体归一；`ok:false` 仍是 200；鉴权四种令牌写法；频率限制；`/active` 字段与 musicxx 结构一致 |
| `control_stream` | `ready` 先于增量；`until=turn_end` 在该轮结束后关闭；断线退订；心跳 |
| `control_mdns` | 报文编解码往返（含名字压缩指针）；TXT 超长截断；PTR/SRV/TXT/A 组合解析；goodbye（TTL=0） |
| `control_uri` | 各种链接形式；百分号解码；未知 host；超长；`args` 非法 JSON；四条目标选择规则（构造假注册文件，覆盖"唯一 / 最近活跃 / 带 target / 有歧义"） |
| `control_cli` | 模式改名（`cli` 打印用法、`stdio` 走交互）；目标解析优先级；多目标时报错列候选；退出码 0/1/2/3/4/5/6/7 |
| `control_peer` | 用本地假服务器模拟 musicxx：`/active` 解析、`/auth/token` 流程、`/cli` 原样转发、`/control` 的 `4004` 与 `2000` |
| `control_plugin` | 示例插件注册与注销命令；`faces` 过滤（没有对应位的出口回 `unsupported`）；插件调内置命令与另一个插件的命令；`local` 命令的来源检查；重入自身与嵌套深度上限；卸载后命令撤销；进行中的调用被取消；`mcp_tool` 两种导出方式 |
| `ffi_c_api`（扩展） | `agentxx_ffi_cli_exec` 的正常/未知命令/超时/未就绪/回调线程调用；三种请求体归一；结果信封字段；`cli.exec` 的异步结果与 `call_cancel` |

### 5.2 手工验证清单

1. `agentxx stdio` 与原 `agentxx cli` 行为一致；直接敲 `agentxx cli` 打印用法并提示改名；
2. 同机四开（三个 `tui` 不同工作目录 + 一个 `server`），`cli list` 四个 ID，`*` 标在 cwd 对应项；
3. `cli send` 到 `tui` 那个 runtime：界面与命令行同时看到这一轮（多客户端）；
4. `cli send --stream` 逐字输出，Ctrl-C 中断后该轮继续跑完，`cli context` 能看到结果；
5. 两个 `cli` 各发一条：第二条 `input_ack.status=queued`，轮次结束按序执行；
6. 权限询问：模型要写工作目录外文件时，`cli watch` 看到 `interrupt`，`cli interrupt respond` 允许后继续；
7. MCP：Inspector 连 `http://127.0.0.1:<port>/mcp`，`tools/list` 有工具，`agentxx_chat` 返回回复；
   `agentxx mcp` 用管道喂 JSON-RPC，stdout 只有 JSON；
8. 深链接：两个 `tui` 并行时点同一链接，只执行一次，落在最近活跃的那个（日志里的目标 ID 与之一致）；
   带 `target=` 时精确命中；`--target` 指向不存在的 ID 时报错而不是换目标；
   没有 runtime 时退出码 2 并提示先启动；`agentxx://call/?cmd=tool.call…` 被拒（退出码 4）并写日志；
9. Windows 注册后在"运行"对话框里输入 `agentxx://send/?text=hi`；`cli scheme status` 显示当前项，
   `cli scheme uninstall` 后消失；
10. 跨设备：两台机器同网段，互相看到对方，首次调用弹确认、同意后可连续调用；
    `--host 127.0.0.1` 启动时 `cli list` 显示"未广播"；
11. musicxx：其设置页出现 agentxx（标为别的 APP）；`cli list` 看到它；拿到令牌后
    `cli call --target <cid> next` 生效；
12. 启用 `agent/plugins/example_feature`（它注册了 `remote_safe` 与 `local` 两条命令）：
    `cli commands` 能看到 `plugin.example_feature.<短名>`，`cli call` 能调，MCP 的
    `agentxx_command` 也能调；禁用插件后这两条命令从表里消失。

### 5.3 回归与资源

- 必跑：`boundaries`、`config_keys`、`plugins`、`ffi_c_api`、`mcp`、`remote_agent`、`session_runtime`、
  `session_admin`、`concurrent`（多客户端与队列）、`http`。
- 资源：mDNS 常驻（30 秒一次扫描 + 60 秒一次广播）CPU 应低于 0.1%，内存增量为常数级；
  事件流空闲时只有 15 秒心跳；`/cli` 单次往返在本机应低于 5 ms（不含模型时间）。
- 压测：一个 runtime 同时开 10 条事件流、1 秒内 200 次 `/cli/ping`，无错误、无连接泄漏。
- 启动开销：控制面（HTTP + MCP 注册 + mDNS 广播 + 链接注册）在 `tui` 启动阶段增加应低于 100 ms，
  不阻塞首屏。

## 6. 风险

| 风险 | 影响 | 应对 | 回滚 |
|---|---|---|---|
| 控制面默认绑 `0.0.0.0` | 高：局域网内可访问端口 | 远程一律要密码/令牌或本机同意；没有"公开"档；审计日志；文档写明 | `server.host: 127.0.0.1` |
| 远程 `input.send` 等于远程执行一个有全部工具的 agent | 高 | 密码与令牌分范围；`remote_confirm` 逐次确认；`local` 命令远程一律拒绝 | `server.host: 127.0.0.1` |
| `server.host` 默认值使 `/agent` 也绑到局域网 | 中：原本只在本机可达的端口对外监听（但 `public=false` 拒非本机） | 变更说明单列；`public` 默认 `false` | 改成 `127.0.0.1` |
| 运行形态改名（`cli` → `stdio`） | 中：旧脚本失效 | 用法提示里写明；`README.md` 升级说明；退出码 1 而不是静默回退 | 保留 `stdio` 作为新名字，旧名字不恢复 |
| `--token` 改名 `--password` | 中：旧脚本传参数失败（已保留别名则不会） | `--token` 保留为别名并告警；文档同步 | 不需要回滚 |
| `server.agentServer.public=false` 后远程 TUI 连不上 | 中：升级后跨设备客户端被拒 | 变更说明写明"远程 TUI 需 `public: true` + 密码"；错误信息直接给出原因 | 改回 `true` |
| 同步 FFI 函数阻塞调用线程 | 中：在事件回调线程里调用会死锁 | 文档硬约束：回调线程/agent io 线程调用返回 `ERR_STATE`；提供异步 op `cli.exec` 作为替代；超时可配 | 只用异步 op |
| 密码明文存在 yaml | 中：配置文件泄露等于凭据泄露 | 与其它密钥同等对待；`/help` 与文档写明；建议只给固定设备用 | 删配置改令牌 |
| 自动注册 `agentxx://` 处理器 | 中：改动用户系统设置；调试构建会覆盖正式构建 | 幂等写入；`scheme status` 可查；`scheme uninstall` 可删；只写当前用户 | 执行 `scheme uninstall` |
| 深链接落到"错误"的目标（最近活跃是启发式） | 中：命令跑到了另一个项目的会话 | 提示里列出候选；`target=` 精确指定；每次选择写审计日志 | 带 `target=` 重发 |
| 自定义链接被用来执行命令 | 中：网页可以触发 `agentxx://` 链接 | 链接只承载 `remote_safe` 命令；`local` / `remote_confirm` 一律拒绝；目标写 `source=deeplink` 的审计日志 | — |
| `hasAliveClient()` 语义改动 | 中：宽限期、后台任务统计推送、中断过期通知的行为可能变 | 只让 `Control` 角色不计入；`Ui` 客户端路径完全不变；回归 `session_runtime` 与 `concurrent` | 去掉角色参数，控制面端点按 `Ui` 接入 |
| `/agent` 本机免密 | 中：本机判定出错会把免密范围扩到局域网 | 只看回环与本机网卡地址（169.254.x.x 与组播不算本机）；`net_peer` 单独测试；非本机仍要 `public` + 密码 | 去掉免密分支，改回"密码为空则拒非本机" |
| 插件命令越权或与内置命令撞名 | 中：脚本或模型调到不该调的命令 | 全名带插件 id；短名重复回 `ERR_CONFLICT`；`local` 按真实来源检查；不能声明 `remote_confirm`；审计记 `source=plugin.<id>`；`app.plugins` 可查 | 注销该命令 |
| 插件命令递归调用 | 低：一次调用把进程卡住 | 嵌套深度上限 8；重入自身直接拒绝；取消落到 `pluginxx.cancel`；调用方有超时 | 注销该命令 |
| 新接口表抬高 `boundaries` 校验 | 低：忘了同步常量或文档，测试失败 | 表四件套、`kInterfaceTableCount`、`plugins.md`、根 `AGENTS.md` 四处一起改 | — |
| mDNS 5353 被占用 / 多网卡收不到 | 低：发现降级 | 记警告；`cli devices add` 手工加设备；按 ID 直连仍可用 | 不依赖发现 |
| 事件流每次 token 都推一条 | 低：慢客户端拖慢 agent io 线程 | SSE 写入有超时；订阅者队列满时丢弃并推一条 `dropped` 事件；不阻塞会话 | 关流 |
| 命令名与 FFI op 名漂移 | 低：同一个动作两套名字 | 命令名沿用 FFI op 名，新命令先定 op 名再定命令名；MCP 工具名由命令名生成 | — |
| Windows 注册表误写 | 低：残留协议处理器 | 只写 `HKCU\Software\Classes\agentxx`；`uninstall` 只删自己写的项；`status` 可查 | 手工删该键 |
| `server` 模式端口被控制面占用冲突 | 低 | 控制面与 `/agent` 共用一个 `HttpServer`，不额外监听 | — |
| 先发命令后连流导致看不到增量 | 低：体验问题 | 命令行固定"先连流再发命令"；`send` 不带 `--stream` 时不需要流 | — |
| 同一台机器多个进程的 mDNS 实例名冲突 | 低 | 实例名带 runtime ID 后 8 位 | — |
| `jsonl` / `acp` / `mcp` 不启动控制面 | 低：这几种形态没有被控制面覆盖 | 文档写明；需要远程控制时用 `tui` / `server` | — |
