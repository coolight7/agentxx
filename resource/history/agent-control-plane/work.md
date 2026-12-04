# 实施记录

## 进度

> 下表按代码实况维护；逐项核对结果与复跑数据见第二十步（2026-12-03）。

- [x] 现状调查：agentxx 的运行形态、会话端点、已有协议服务端、FFI op 层、网络工具、配置约束
- [x] 现状调查：musicxx / lumenxx 的局域网协议、`/cli` 命令面、深链接与命令行约定
- [x] 写出方案（[plan.md](plan.md)），按模块分节写完并通读一遍
- [x] 第二轮评审（FFI 入口、`server` 配置段）已并入方案
- [x] 第三轮评审（`/agent` 本机免密、插件接口）已并入方案
- [x] 通读整理（第七步）
- [x] 评审通过后按 3.15 的阶段开工
- [x] P0 模式改名与身份
- [x] P1 控制面与命令行
  - [x] 代码完成, Windows debug 全量构建通过
  - [x] `control_identity` 59 项通过; `config_keys` 229 项通过 (生成物已重生成)
  - [x] `remote_agent` 602 项、`wire_roundtrip`/`wire_schema`/`session_schema`/`view_replica`/
    `events`/`task_scope`/`settings_db`/`storage_consistency` 共 2264 项通过
  - [x] 真实进程的端到端验证（第十八步：`server` + `cli send` / `cli open` / `cli watch`）
- [x] P2 MCP、FFI 入口与会话命令补全（界面确认卡片除外）
  - [x] MCP 命令桥 `POST /mcp` 与 `agentxx mcp`; `control_mcp` 23 项通过
  - [x] FFI `cli.exec` op (与命令行同一信封); 在 `test_ffi_c_api` 的本 op 用例里验证
  - [x] FFI 导出函数 `agentxx_ffi_cli_exec` 已补上：规则改成“每个能力 = 具名导出函数 + 同名 op”，
    API 5 → 6、导出面 24 → 27，由 `ffi-typed-symbols` 任务完成
  - [x] `model.add` / `model.remove` 已接真实实现（复用界面添加/删除模型那条 wire 消息）
  - [x] `app.plugins` 已接插件管理器现成的清单 JSON
  - [x] `tool.call` / `input.queue.list` 已实现（第十九步：工具按名找执行体、队列读 `lastQueueUpdate()` 快照）
  - [ ] 界面上的确认卡片 (TUI) 未做
- [x] P3 深链接
  - [x] 链接解析与选目标 (`deeplink.h`)、系统注册 (`uri_scheme.h`)
  - [x] `cli open` / `cli scheme`、`/cli {"uri":…}` 转命令、`input.send` 附件
  - [x] `control_uri` 80 项通过; `scheme install/status/uninstall` 在 Windows 注册表实测通过
  - [x] 真实 runtime 上的端到端链接（第十八步：`cli open "agentxx://send/?text=8+8=?" --wait` 回 16）
- [x] P4 局域网发现与跨设备（命令行部分）
  - [x] `cli list --lan`、`cli token fetch`、`--target <设备 id>` 经发现表换地址
  - [ ] 未做: 第一次远程调用的确认卡片 (P2 同一项), 没有它时 `/auth/token` 对远程回 `askUnavailable`
- [x] P5 与 musicxx / lumenxx 互通（兼容层 + 对端客户端）
  - [x] `/control` 私有指令号映射 (5 条) 与 `/connectEvent` 回 4024; `control_peer` 30 项通过
  - [x] 出站: `cli ping --target <设备 id>` 走 `/active`; `cli call <命令> --target <设备 id>` 走 `/control`
  - [x] 与真实 musicxx 对接: `/active` 结构一致, 入站 `/control` 实测 2000 / 4004 / 4024
  - [ ] 未做: 跨 APP 令牌流程（要对方界面同意）、媒体相关接口（计划内不做）
- [x] P6 插件接口（第十九步）

复核后仍未完成的：界面确认卡片（`remote_confirm` 与 `/auth/token` 都等它）、两台真机之间的
局域网调用、与真实 musicxx / lumenxx 设备的互通。

## 第一步：现状调查（agentxx）

读的文件与得到的结论：

| 位置 | 结论 |
|---|---|
| `agent/client/main.cpp` | 六个运行形态；`server` 模式用 `AgentServer`（默认 `127.0.0.1:7007`），本地 `tui`/`cli` 走 `mode_runners.cpp`；没有本机命令入口 |
| `agent/client/src/mode_runners.cpp` | `setupLocalUnifiedDirect()` 经 `AgentSessionRuntime` 把客户端端点与 `SessionServerAgentIO` 直连；会话 id 每次启动新生成 |
| `agent/lib/include/agentxx/agent/session_runtime.h` | `serverIO()` 能拿到会话控制器，控制面可从这里接入 |
| `agent/lib/include/agentxx/agent/io/session_server_agent_io.h` | 1:N 多客户端、`attachClient`/`hasAliveClient`、delta 缓冲；宽限期只在"没有存活客户端且轮次进行中"启动 |
| `agent/lib/src/agent/io/session_server_agent_io.cpp` | `hasAliveClient()` 还决定中断过期通知与后台任务统计推送是否发出 |
| `agent/lib/include/agentxx/agent/io/agent_server.h` | `getOrCreateController()` 私有，需要加一个只给控制面用的入口 |
| `agent/lib/include/agentxx/protocol/mcp_server.h` + `agent/test/core/test_mcp.cpp` | MCP 服务端（HTTP + SSE + stdio）已实现且有测试，可直接复用 |
| `agent/lib/src/ffi/ffi_ops.cpp` | 已有一张 `域名.动作` 的 op 表，命名可以沿用；实现绑在 FFI 自己的运行时上，不能直接复用 |
| `agent/lib/include/agentxx/event/hub.h`、`event_stream.h` | 事件中心的值会广播到总线，`listenPrefix` 可按前缀收，事件流用它实现 |
| `agent/third_party/cxx_utilxx/include/utilxx/http_server.h`、`http_client.h`、`udp.h` | HTTP/SSE/WS 与流式客户端都有；UDP 缺组播 TTL 与 `reusePort` |
| `agent/lib/include/agentxx/agent/config_static.h`、`docs/zh-cn/design/configuration.md` | 数据目录与配置归属规则；新增键要登记进 `config-keys.md` 才能过 `config_keys` |

结论：控制面所需的会话操作在 Wire 协议里都有对应消息；缺口只有"控制器解析入口""被动客户端标记"
两处小改动，以及 mDNS 的报文编解码。

## 第二步：现状调查（musicxx / lumenxx）

| 位置 | 结论 |
|---|---|
| `mymusic/docs/shareAndControl.md` | 局域网协议全文：`_boolxx-service._udp`、TXT 字段、`/active`、鉴权检查、`/cli`、`/mcp`、`/control`、存活与超时取值 |
| `mymusic/cli/README.md` | 命令行怎么找主进程：接入口文件 + `--host/--port/--token`；三条命令面入口（`cmd`/`uri`/`argv`） |
| `mymusic/lib/manager/cli/MusicxxCliRoute.dart` | `/cli` 的三种请求体归一、`{ok,cmd?,data?\|error?}` 响应、`/cli/ping` 与 `/cli/list` 的用途 |
| `mymusic/lib/share/manager/NetServer.dart` | `appType` 取值：0 未知 / 1 musicxx / 2 lumenxx |
| `lumenxx/lib/manager/NetServerExt.dart` | lumenxx 用同一套服务类型，`appType=lumenxx` |

结论：agentxx 用同一个服务类型与同一套 `/active` 结构，声明 `appType=3`；不使用 `sign`（没有账号），
跨设备只认令牌。

## 第三步：写方案

- 按"背景 → 现状调查 → 方案 → 边界 → 验证 → 风险"的顺序写 `plan.md`；
- 方案分 3.0～3.14，逐个模块写完后通读，统一了名词（runtime / 控制面 / 命令 / 设备 / 两种令牌），
  并把"命令怎么落到会话""数据从哪来"单独成节，避免实现时再猜；
- 阶段拆成 P0～P5，每阶段都能单独编译与验证。

## 第四步：按评审意见调整方案

收到的四条意见与对应改动：

| 意见 | 改动 |
|---|---|
| 用 `agentxx cli` 控制即可，不加 `agentxx-cli` | 3.6 重写：`cli` 改为控制命令行；原 stdio 交互模式改名 `stdio`；加兼容提示与文档清单；4.1 单列破坏性改动 |
| `appType` 取 `agentxx` 可行 | 3.9 / 3.10 明确 `appType=3` + TXT `app=agentxx`；`/active` 与命令行显示统一 |
| 所有控制由 agent server 端启动，client 不管；不做开关，全部开启 | 3.2 改成"由 agent 端启动 + 绑定策略 + 形态表"；3.9 去掉 `lan.enable`；3.11 去掉"公开"档；3.12 改成"不新增配置键 + 固定参数表"（第五步已改为新增 `server` 段三个键）；手动设备改用 `cli devices add/remove` |
| 深链接在多进程下由谁响应 | 新增 3.8.1~3.8.7：接收进程 / 执行者两个角色，比对五种候选规则，定下"target → 最近活跃带界面 → 唯一 runtime → 报错"，并写明确认、无进程、系统注册与安全边界 |

同时把 `ctl` 字样全部改成 `cli`，删掉 `ctl start` 之外的配置依赖说明，阶段划分按新形态重排
（P0 含模式改名，P3 专做深链接）。

## 第五步：第二轮评审意见

| 意见 | 改动 |
|---|---|
| FFI 需要增加执行 CLI 命令的导出函数 | 新增 3.3.1 与 3.3.2（`agentxx_ffi_cli_exec` 同步导出 + op `cli.exec`、三种请求体、线程约定、支持范围、ABI 5→6）；2.4 补正 FFI 现状；代码结构与阶段（P2）加上 `ffi_cli.cpp` |
| 配置增加 `server` 段 | 3.12 改成"新增 `server` 段三个键"并写明默认值与归属；2.7 / 4.1 / 4.2 同步；3.2 的监听策略改用 `server.host`，并新增 `/agent` 的 `public` 判定；3.11 的凭据改成三种，鉴权顺序补上密码；`--token` 改名 `--password` |

顺带修正：`ffi_api.h` 现在是版本 5、24 个导出符号（不是早期文档里的 15 个），本轮新增后为
版本 6、25 个。

## 第六步：第三轮评审意见

| 意见 | 改动 |
|---|---|
| `AgentServer` 本机连接时不验证密码 | 1.3 表格加一行；2.2 补上现有鉴权写法与 `handleWs()` 拿得到对端地址的事实；3.11 新增"`/agent` 的连接规则"表、实现方式（新增 `net_peer`）、`Config::token` 改名 `password` |
| 控制面增加插件接口 | 新增 3.14（分工、表结构与注册规则、插件调用命令、一处实现五个出口、生命周期、MCP 工具面取舍、表清单与校验）；1.3 / 2.9 / 3.3.1 同步；原"分阶段实施"改为 3.15 并加 P6 |

顺带调整：内置的插件信息命令从 `plugin.list` 改名 `app.plugins`；`session.select` 保留自己的名字
并注明与 FFI `session.switch` 的区别；插件命令的远程调用按 `full` 范围处理。

## 第七步：通读整理

把整份 `plan.md` 从头到尾读一遍，发现并改掉的不一致：

| 发现 | 处理 |
|---|---|
| 插件命令默认带 `ffi` 位，但 3.3.2 说 `cli.exec` 只支持"有对应 op 的命令" | 统一成一处实现 |
| `peers.json` 写了两个路径 | 统一到 `{data_dir}/control/peers.json` |
| 深链接可以带 `local` 命令 | 链接只承载 `remote_safe` 命令 |
| `remote_confirm` 对本机来源也要确认 | 明确只对非本机来源弹询问 |
| MCP 工具名规则不一致 | 改成 `agentxx_tool_list` / `agentxx_lan_devices`，短名别名表写在 `mcp_bridge.cpp` |
| 退出码 2 / 4 的含义 | 2 = 找不到唯一目标；4 = 命令执行失败或 5xx |
| 注册目录覆盖方式 | 改为环境变量 `AGENTXX_RUNTIME_DIR`，`--registry` 只作命令行侧覆盖 |
| `app.plugins` 结果缺命令条数 | 结果加 `commands` 字段 |
| 全角引号与直引号混用 | 统一成直引号 |

## 第八步：第四轮确认

| 确认项 | 结果 |
|---|---|
| `server.agentServer.password` 为空 | 保持启动随机生成并写日志 |
| 示例插件位置 | `agent/plugins/example_feature` |

## 第九步：P0 模式改名与身份

改动的文件：

| 文件 | 改动 |
|---|---|
| `agent/lib/include/agentxx/control/constants.h`（新） | 控制面固定参数（协议版本、应用名、注册目录、mDNS 取值、路由名、超时与限流） |
| `agent/lib/include/agentxx/control/identity.h` + `src/control/identity.cpp`（新） | `RuntimeIdentity`、注册文件读写、过期判断、`RuntimeRegistry`（写盘线程按 5 秒节流） |
| `agent/lib/include/agentxx/control/net_peer.h` + `src/control/net_peer.cpp`（新） | 对端地址与本机地址判定（回环、本机网卡；`169.254.x.x` 与组播不算本机） |
| `agent/lib/include/agentxx/agent/context.h` | 挂 `runtimeRegistry` 与 `controlPlane` 两个进程级引用 |
| `agent/client/main.cpp` | 形态改名（`cli` → `stdio`）、新增 `cli` 子命令入口（配置加载前处理）、`--password`（`--token` 保留为别名）、`--host/--port` 默认值改为按形态取、建立 identity 与控制面对象 |
| `agent/client/src/mode_runners.cpp` / `mode_runners.h` | `runLocalCliUnified` → `runLocalStdioUnified`，`runRemoteCli` → `runRemoteStdio` |
| `agent/client/src/config_loader.cpp` / `config_loader.h` | 新增 `server.host` / `server.agentServer.public` / `server.agentServer.password` 三个键 |
| `agent/lib/include/agentxx/agent/io/agent_server.h` + `agent_server.cpp` | `Config::token` 改名 `password`、新增 `agentServerPublic`；新增 `controllerFor` / `ensure` 入口与 `httpServer()`；`/agent` 鉴权改为"本机免密 → 非本机看 public → 再比密码" |
| `agent/client/include/agentxx-client/control/cli_runner.h` + `src/control/cli_runner.cpp`（新） | `agentxx cli` 的子命令与退出码 |
| `agent/test/core/test_control_identity.cpp`（新） | 身份与注册文件测试模块 |
| `README.md` / `docs/**` | `agentxx cli` → `agentxx stdio` |

验证：见本文件末尾"验证命令"。

## 第十步：P1 控制面与命令行

新增的库文件：

| 文件 | 内容 |
|---|---|
| `control/command.h` + `command.cpp` | 命令描述、安全级别、参数声明与检查、CLI 信封 |
| `control/command_registry.h` + `command_registry.cpp` | 注册/查找/自描述表；命令名与插件短名校验 |
| `control/control_client_io.h` + `control_client_io.cpp` | 控制面接入会话的客户端端点（按 reqId 等应答、转发事件、中断应答与超时拒绝） |
| `control/control_auth.h` + `control_auth.cpp` | 三种凭据、令牌范围、频率限制、远程令牌表 |
| `control/control_plane.h` + `control_plane.cpp` | 控制面组装：命令表、控制器解析、订阅分发、审计 |
| `control/control_routes.cpp` | HTTP 路由（兜底分发 + 事件流）、鉴权、`/active`、`/help` |
| `control/commands_session.cpp` | `session.*`、`input.*`、`permission.*`、`interrupt.*`、`ui.*` |
| `control/commands_app.cpp` | 命令注册 + `app.*`、`model.*`、`tool.*`、`async.*`、`event.*`、`lan.*` |
| `control/json_util.h` | 宽松 JSON 解析（`Json::parse` 失败会抛异常，读配置/注册文件不应抛） |
| `control/peer_store.h` + `peer_store.cpp` | 手工设备与"别人签给我们的令牌" |
| `control/mdns.h` + `mdns.cpp` | mDNS 报文编解码（PTR/SRV/TXT/A，名字压缩指针） |
| `control/discovery.h` + `discovery.cpp` | mDNS 广播/浏览、设备表、存活探测与离线标记 |
| `client/control/cli_client.h` + `src/control/cli_client.cpp` | 命令行到控制面的 HTTP 客户端、目标解析、事件流 |
| `third_party/cxx_utilxx`（`udp.h` / `udp.cpp`） | `UdpConfig` 新增 `multicastTtl` / `reusePort` |

改动的既有文件：

| 文件 | 改动 |
|---|---|
| `session_server_agent_io.h` + `.cpp` | `attachClient()` 增加角色（`Ui` / `Control`）；`hasAliveClient()` 只统计 `Ui` |
| `session_runtime.cpp` | `init()` 之后启动控制面（本运行壳的会话控制器作为解析目标） |
| `main.cpp` | `server` 形态把控制面挂到同一个 HTTP 服务上 |

## 第十一步：构建修正（Windows debug）

第一轮全量编译暴露的问题与处理（都是新代码自身的错误，不改设计）：

| 报错位置 | 原因 | 处理 |
|---|---|---|
| `identity.cpp` 里 `Json::parse` 三参数调用 | `utilxx_base::Json::parse` 只有单参数重载且失败抛异常 | 新增 `control/json_util.h` 的 `parseJsonSafe` / `parseJsonObject`，四处调用改用它们 |
| `agent_server.cpp` 不认识 `RuntimeRegistry` | 只前向声明了类型，没包含 `identity.h` | 补 include |
| `session_runtime.cpp` 不认识 `ControlPlane` 成员 | 只前向声明 | 补 `#include "agentxx/control/control_plane.h"` |
| `control_auth.h` 报 `CommandSafety` 未定义、后续所有类型落进 `agentxx::agentxx` | 头文件里多写了一层 `namespace agentxx {`，`util` 命名空间后面又开了一次 `agentxx` | 删掉重复的那层 |
| `control_plane.cpp` 不认识 `BaseAgent` 成员 | 只有前向声明 | 补 `#include "agentxx/agent/base_agent.h"` |
| `control_plane.cpp` 调 `onRuntimeStopping()` 被拒 | 该虚函数在 `EmbeddedClientAgentIO` 里是 protected | 端点新增公开的 `shutdown()` 转发 |
| `command.h` 里 `asio::awaitable` 报“不是命名空间” | 本仓库的 asio 是 Boost.Asio + 全局别名 `namespace asio = ::boost::asio`，别名由 `utilxx_base/asio_error.h` 提供；头文件先包含 `asio/awaitable.hpp` 时别名还没来 | 在 `command.h` / `control_plane.h` / `control_client_io.h` / `discovery.h` 里先包含 `utilxx_base/asio_error.h` |
| `commands_session.cpp` 读 `ViewMessage::content` | 展示消息正文的字段名是 `text` | 改为 `text` |
| `timer.cancel(ec)` 编译失败（三处） | Boost.Asio 的定时器 `cancel()` 不接受 error_code 参数 | 改成 `cancel()` |
| 内置命令全部回“控制面已关闭” | `registerBuiltinCommands()` 在构造函数里调，`weak_from_this()` 还是空的 | 改到 `create()` 建好 `shared_ptr` 之后注册 |
| `discovery.cpp` 析构时发 goodbye | 析构里已经没有 `shared_ptr`，`shared_from_this()` 会抛 `bad_weak_ptr` | 析构只关 socket；`stop()` 把 socket 交给一个协程，发完 goodbye 再关 |
| 局域网命令的请求头拼不出来 | `utilxx::HeaderMap` 不能从 `vector<pair>` 构造 | 改用 `headers.set(...)` |

## 第十二步：P2 MCP 与 FFI

| 文件 | 改动 |
|---|---|
| `control/mcp_bridge.h` + `.cpp` | `POST /mcp` 的四个方法; 工具名 = `agentxx_` + 命令名, 反查按命令表比对 |
| `control/control_routes.cpp` | `/mcp` 进允许路径; 鉴权与限流与 `/cli` 同一套 (MCP 每分钟 240 次); 支持批量数组 |
| `client/control/mcp_stdio.*`、`main.cpp` | `agentxx mcp`: 逐行 JSON-RPC, `tools/call` 转 `POST /cli`, 目标解析规则与 `cli` 相同 |
| `control/control_plane.*` | 兜底 runtime ID (没有注册文件的形态); `stop()` 断开"上下文 ↔ 控制面"互持 |
| `ffi/ffi_runtime.*`、`ffi/ffi_ops.cpp` | 建一个不开监听的 `ControlPlane`; 新增本地 op `cli.exec` |
| `test_control_mcp*`、`test_ffi_c_api.cpp` | MCP 映射/过滤/反查用例; `cli.exec` 的 `app.ping`、未知命令、缺 `cmd` 三个用例 |

两处需要说明的决定：

1. **没有加导出函数 `agentxx_ffi_cli_exec`**。`lib/ffi_symbols.map` 文件头写明“新增能力只加
   op 名，不再加符号”，加符号要同步改白名单、API 版本、dart 绑定与文档。本轮只加 op
   `cli.exec`（能力清单里能看到），导出函数留给用户确认后再加。
   > 后续变更（2026-12-02）：用户确认改为“每个能力 = 具名导出函数 + 同名 op”，
   > `agentxx_ffi_cli_exec` 已随 API v6 补上，见 [ffi-typed-symbols](../ffi-typed-symbols/work.md)。
2. **`ControlPlane::stop()` 现在会清掉 `ctx->controlPlane`**。上下文与控制面互持
   `shared_ptr` 会成环，FFI 反复创建/销毁句柄时 agent 与整个会话都不会释放；先用
   `weak_from_this()` 保活再断开反向引用，两边都能正常销毁。

顺带修掉：`test_ffi_c_api.cpp` 里把 FFI 版本号写死成 `4` 的断言（实际是 5），改为
`AGENTXX_FFI_API_VERSION`，否则该模块在 HEAD 上本来就是红的。

结果 (Windows debug, 2026-12-02):

| 项 | 结果 |
|---|---|
| `agent/script/windows_debug_build.bat` | 通过 (exit 0) |
| `agentxx_test control_identity` | passed=59 failed=0 |
| `agentxx_test config_keys` | passed=229 failed=0 (新键已写进 `agent/schema/config-keys.json` 与 `docs/zh-cn/design/config-keys.md`) |
| `agentxx_test remote_agent` | passed=602 failed=0 |
| 其余回退检查 | `wire_roundtrip` / `wire_schema` / `session_schema` / `view_replica` / `events` / `task_scope` / `settings_db` / `storage_consistency` 共 2264 项全通过 |
| `agentxx_test boundaries` | 失败: 5 处 `宿主` 命中来自 `ffi_api.h`、`client_plugin_manager.h`、`ffi_client_plugin.cpp`。这些文件本次未改, 是仓库原有内容；本任务新增文件已无停用词 |

## 第十三步：P2 剩余命令（model.add / model.remove）

| 文件 | 改动 |
|---|---|
| `control/commands_app.cpp` | `cmdModelAdd` / `cmdModelRemove` 从回 `unsupported` 改为真实实现: 转成 `WireAddModel` / `WireRemoveModel` 发给会话控制器, 读回 `WireAddModelResult` / `WireRemoveModelResult` |
| 同上 | 补上 `argBool` 参数辅助 (命令参数里的布尔值); `sslVerify` 按三态处理 (没给就不写, 留给服务端按模型类型取默认值) |
| 同上 | `registerBuiltinCommands()` 给 `model.add` 补上 19 项参数声明 (`model.remove` 只要求 `name`) |

两处需要说明的决定:

1. **复用界面那条 wire 消息**。服务端已有 `handleAddModel` / `handleRemoveModel` (TUI 添加、
   删除模型弹窗用的同一条消息): 校验规则、写盘时机 (先写盘再注册, 失败不注册)、
   当前模型不可删除这些规则都在服务端。控制面只做参数搬运, 不另写一套。
2. **两条命令的安全级别是 `Local`**。它们改本机配置文件, 因此远程来源与深链接一律
   `permission_denied`; 需要时在终端里用 `agentxx cli call model.add ...` 发。

结果 (Windows debug, 2026-12-02):

| 项 | 结果 |
|---|---|
| `agent/script/windows_debug_build.bat` | 通过 (exit 0) |
| `agentxx_test control_identity control_mcp config_keys wire_roundtrip` | passed=597 failed=0 |
| `agentxx_test ffi_c_api remote_agent` | passed=1099 failed=0 |

## 第十四步：P3 深链接

| 文件 | 改动 |
|---|---|
| `control/deeplink.h` + `.cpp` | 链接解析 (五种 host 与 `target/…` 简写)、百分号解码、目标选择四条规则 |
| `control/uri_scheme.h` + `.cpp` | 注册状态、安装、卸载: Windows 写 HKCU 并广播 `WM_SETTINGCHANGE`, Linux 写 desktop 文件与 `xdg-mime`, macOS / Android 报不支持 |
| `control/control_routes.cpp` | `/cli` 的 `{"uri": …}` 分支由占位改为真正的解析与命令转换, 标记 `call.deeplink`, `wait` 默认 false |
| `control/commands_session.cpp` | `input.send` 支持 `attachments` (路径字符串或对象), 只有附件没有正文也能发 (`agentxx://open/`) |
| `agent/io/session_server_agent_io.cpp` | 界面端点收到输入时刷新 `uiActiveMs` (控制面端点不算) |
| `client/control/cli_client.*` | 新增 `forwardDeepLink` (`POST /cli {"uri":…}`, 带 `X-Agentxx-Client: deeplink`) |
| `client/control/cli_runner.cpp` | 新增 `open`、`scheme` 子命令与用法提示 |
| `client/main.cpp` | `tui` / `stdio` / `server` 建身份时顺手注册链接处理器 (幂等, 失败只记日志) |
| `lib/CMakeLists.txt` | Windows 链接 `advapi32` (注册表接口) |
| `test/core/test_control_uri.cpp` | 80 项: 链接形式、百分号解码、报错分支、四条选目标规则 |
| `docs/zh-cn/design/control-plane.md` | 新增 6.3 深链接一节, 更新“当前限制” |

三处需要说明的决定:

1. **接收进程不加载配置、不查命令表**。它只解析、选目标、转发一次; 命令的安全级别由
   目标 runtime 判定 (`remote_safe` 之外一律 `permission_denied`)。这样“控制全部由 agent
   端执行”不被链接破例, 接收进程也不需要模型。
2. **链接默认不等结果** (`wait=false`)。系统打开链接时启动的进程没有窗口, 不该为一次长
   回答挂几分钟; 要等结果用 `cli open --wait`。
3. **`uiActiveMs` 的刷新点放在会话端点收到 `WireUserInput` 时**, 不是 TUI 键盘处理处:
   `stdio` 形态同样有输入, 而控制面端点又必须排除, 在端点侧用一个 `isControlClient`
   判断就够了。

结果 (Windows debug, 2026-12-02):

| 项 | 结果 |
|---|---|
| `agent/script/windows_debug_build.bat` | 通过 (exit 0) |
| `agentxx_test control_uri` | passed=80 failed=0 |
| `agentxx_test control_identity control_mcp config_keys` | passed=311 failed=0 |
| `agentxx_test remote_agent ffi_c_api` 与九个回退模块 | passed=3363 failed=0 |
| `agentxx cli scheme status` | 平台支持=是、已注册=否 |
| `agentxx cli scheme install` → `status` → `uninstall` | 注册表四项写入后 status 变“已注册”; `uninstall` 后项消失 |
| `agentxx cli open "agentxx://send/?text=hi"` (无 runtime) | 退出码 2, stderr 提示先启动 runtime |
| `agentxx cli open "https://x/send"` | 退出码 1, stderr 提示必须以 `agentxx://` 开头 |

未做: 真实 runtime 上的端到端点链接 (本机没有可用模型的配置, 跑不起 `agentxx tui`)。

## 第十五步：P4 跨设备命令行

| 文件 | 改动 |
|---|---|
| `client/control/cli_client.*` | 新增 `queryLanDevices` (用一个本机 runtime 查 `lan.devices`) 与 `resolveLanTarget` (设备 id / 显示名 → `ip:port`) |
| `client/control/cli_runner.cpp` | `cli list --lan` 列出局域网设备; `cli token fetch` 向目标要一枚远程令牌; `--target <设备 id>` 走发现表换地址; 用法提示同步 |

说明:

1. **发现表在 agent 端**, 所以命令行先找一个本机 runtime (优先工作目录匹配, 否则第一个)
   代查一次。没有本机 runtime 时直接说明“先启动一个”。
2. **远程鉴权仍靠令牌**。`/auth/token` 对非本机来源需要界面确认, 而确认卡片还没做,
   所以对方回 `askUnavailable`; 命令行把可用的替代路径打在 stderr: 在对方终端里
   `agentxx cli token issue --name 本机名`, 再用这枚令牌作 `--password`。

结果 (Windows debug, 2026-12-02):

| 项 | 结果 |
|---|---|
| `agent/script/windows_debug_build.bat` | 通过 (exit 0) |
| `agentxx_test control_uri control_mcp wire_roundtrip` | passed=389 failed=0 |
| `agentxx cli list --lan` (无 runtime) | 退出码 2 与注册目录提示 |
| `agentxx cli token fetch` (无 runtime) | 退出码 2 与“先启动”提示 |
| `agentxx cli ping --target abc123` (无 runtime) | 退出码 2, 提示无法查局域网设备 |

未做: 两台机器的真实对接 (需要另一台跑着 agentxx 的机器); 确认卡片未做, 所以“第一次调用
弹窗同意”这条路在当前代码里走不通, 只能手工签发令牌。

## 第十六步：app.plugins 接入插件清单

| 文件 | 改动 |
|---|---|
| `control/commands_app.cpp` | `cmdAppPlugins` 从回 `unsupported` 改为取 `PluginManager::listPluginsJson()` (与界面插件页同一份字段), 返回 `{count, plugins}` |

说明: 命令条数暂时不会出现插件贡献— 插件命令接口表 (`agentxx.agent.control`) 还没实现,
所以这里只报“加载了哪些插件、各自贡献了多少工具与能力”。

结果: `agent/script/windows_debug_build.bat` 通过; `control_uri control_mcp control_identity
config_keys` 共 391 项通过。

## 第十七步：P5 音乐系 `/control` 兼容层

| 文件 | 改动 |
|---|---|
| `control/peer_compat.h` + `.cpp` | 指令号 → 命令映射 (100001 / 100002 / 100003 / 100004 / 100010)、参数转换、`{code, tip, data}` 应答 |
| `control/constants.h` | 新增 `kRouteConnectEvent` |
| `control/control_routes.cpp` | `/control` 加入允许路径并接进命令分发; `/connectEvent` 回 `4024` |
| `test/core/test_control_peer.cpp` | 30 项: 映射、参数转换 (含 `wait=false`)、会话 id 两种写法、应答结构 |
| `docs/zh-cn/design/control-plane.md` | 路由表补两行; 新增 4.4 兼容层一节; 当前限制同步 |

说明: 对方指令号表只映射对得上的五条, 其余回 `4004` 让对面直接显示“不支持”; 音频共享、
同步播放、`sign` 同账号判定不做 (计划内非目标)。

结果 (Windows debug, 2026-12-02):

| 项 | 结果 |
|---|---|
| `agent/script/windows_debug_build.bat` | 通过 (exit 0) |
| `agentxx_test control_peer` | passed=30 failed=0 |
| `control_uri control_mcp control_peer config_keys wire_roundtrip` | passed=648 failed=0 |

未做: 与真实 musicxx / lumenxx 的对接 (需要同网段的对方 APP)。

## 第十八步：真实运行验证与端到端修复

用户本机已有可用的 `agentxx-config.yaml`, 因此本轮从“编译通过”推进到“真的跑起来调一遍”。

| 项 | 做法 | 结果 |
|---|---|---|
| 控制面与命令行 | `agentxx server --host 0.0.0.0 --port 7807` + `cli list/ping/info/commands` | 端口 7807、就绪、44 条命令 |
| 对话 | `cli send "6+6=? 只回复数字"` | 输出 `12`, 退出码 0; 之后 `13+14=?` 输出 `27` |
| 深链接 | `cli open "agentxx://send/?text=8+8=?" --wait` | 输出 `16` |
| 事件流 | `cli watch --for 40` 同时 `cli send --no-wait` | `ready` → `delta`(turn_start/node/gen_status/stream_begin/text_token/insert_message/turn_end) → `turn_result`(带 `startTimeMs`/`durationMs`) → `context_stats` |
| 入站兼容层 | 直接 POST `/control` 指令 100010 / 未知指令 / `/connectEvent` | `{code:2000,...}` / `4004` / `4024` |
| 音乐系出站 | `cli ping --target 127.0.0.1:7807 --app musicxx`、`cli call app.info ... --app musicxx` | `/active` 与 `/control` 均按对方格式解析; 未映射命令回 `unsupported` |
| 链接注册 | `cli scheme status/install/uninstall` | 注册表四项写入→状态“已注册”→卸载后消失 |

真实运行里暴露并修好的缺陷 (只靠单元测试看不出来):

| 现象 | 原因 | 修法 |
|---|---|---|
| `cli watch` 只收到 `ready` | 事件流回调返回 `true` 被库当作“流已结束”, 首帧之后就不再读; 订阅随之退掉, 之后的事件全部落空 | 改成按行缓冲拼帧, 返回 `true` 只在调用方要求停时 |
| 每条事件到两次 | `ControlClientAgentIO::onPeerMessage` 自己发一次、基类的 `onDelta`/`onTurnResult`/`onContextStats` 里又发一次 | 只在基类回调里发; 中断询问与过期通知没有基类回调, 仍在这里发 |
| `cli ping` 显示端口 0 | `port()` 只看自己建的 `HttpServer`, `server` 形态挂在外部服务上没有它 | 外部服务存在时向它取端口 |
| `cli send` 等长回答被断 | 不设上限的超时被当成 30 秒 | 不设上限按 1 小时计 |
| `turn_result.durationMs` 一直是 0 | 服务端发结果时只填了开始时间 | 三条结束路径统一经一个组装函数, 开始时间与耗时都填 |
| `cli send "中文"` 回 `invalid_json` | Windows `argv` 是控制台代码页 (GBK) | 入口先 `autoTryConvertToUtf8` |
| 订阅表并发访问 | HTTP 工作线程订阅/退订, agent 线程发布, `std::map` 无锁 | 加互斥量, 发送放到锁外 |
| 注册文件测试偶发失败 | 测试等的是“目录里出现任意文件”, 本机别的 agentxx 进程让它立即通过 | 改成等自己那个 runtime 文件 |

结果 (Windows debug): `boundaries` 22 项、`control_identity` 59 项、`control_uri` 80 项、
`control_peer` 30 项、`control_mcp` 23 项均通过; `boundaries` 的用词检查全仓库清零
(`ffi_api.h` / `ffi_client_plugin.cpp` / `client_plugin_manager.h` 里遗留的 30 处一并改掉)。

## 第十九步：P6 插件命令表、MCP 通用入口与剩余命令

### 19.1 插件接口表 `agentxx.agent.control` (v1)

三张表之外的一张业务表, 让插件把自己的命令放进同一张命令表 (与内置命令同参数检查、同安全
级别、同答复信封):

| 成员 | 入 | 出 | 说明 |
|---|---|---|---|
| `register_command` | `AgentxxPluginCommandSpec` | 空 | 名字带 `plugin.<插件名>.` 前缀; 执行体可选 `execute` (插件线程) 或 `target_json` (能力/广播) |
| `unregister_command` | 全名或短名 | 空 | 只能注销自己注册的 |
| `call_command` | `AgentxxPluginCommandRequest` | 信封 JSON | 调任何命令; 来源 `plugin.<插件名>`, 嵌套上限 8, 重入自身回 `permission_denied` |

- 表定义在 `agent/lib/include/agentxx/plugin/api/plugin_api.h`, 四件套 (IID / `struct_size` /
  `VERSION`+`MIN_VERSION` / `BASELINE_SIZE`) 按既有约定; `IfaceMeta` 特化在 `plugin_iface_meta.h`;
- 实现在 `agent/lib/src/plugin/plugin_manager_vtable.cpp`: 注册走 `asyncScopedTableCall` +
  `mountOfOrThrow`, 执行体经 `OpCore::createDetached` 建立应答, 插件线程的回调结果经
  `concurrent_channel` 回到 io 线程;
- kit 侧 `AgentIfaces::control` 与 `registerControlCommand()` / `callControlCommand()`;
- 接口表从 18 张变 19 张 (通用 9 + agent 10), `boundaries` 的规则 8/9、`plugins.md`、`index.md`、
  `AGENTS.md` 同步改掉;
- `example_feature` 在 `mount` 时注册两条命令: `echo` (`remote_safe`, `mcp_tool=1`) 与
  `secret` (`local`), 并顺手调一次 `app.ping` 验证“插件 → 命令”这条路。

### 19.2 MCP 通用入口

`tools/list` 第一项固定是 `agentxx_command` (`{command, args}`), 新命令不必新增工具。
单独出工具的条件收紧了 (与 `plugins.md` §8.1.2、`control-plane.md` §5 一致):

| 条件 | 结果 |
|---|---|
| `faces` 没有 `mcp` | 不出工具, 通用入口也拒绝 |
| 安全级别不是 `remote_safe` | 不出工具 (`local` / `remote_confirm` 在 MCP 里没地方点确认) |
| 插件命令没声明 `mcp_tool` | 只经通用入口调用 |

### 19.3 两条原先回 `unsupported` 的命令

| 命令 | 现在 | 实测 |
|---|---|---|
| `tool.call` | 按 `builtinToolIndex` / `toolRegistry` 找工具, 补 `sessionId` / `tool_call_id`, 再走 `XXToolBase::execute_async` | `cli call tool.call --args '{"name":"agentxx_get_current_datetime","args":{}}'` 回时间文本 |
| `input.queue.list` | 取 `ControlClientAgentIO::lastQueueUpdate()` 快照 (hello 之后服务端补发一次) | `{"session":"sess-…","state":"idle","items":[],"available":true}` |

### 19.4 `app.plugins` 带上命令清单

每条插件加 `command_count` 与 `commands`, 按命令表里的 `source == plugin.<插件名>` 归组;
这样“插件命令有没有注册成功”可以直接从 `app.plugins` 看到, 不必再对着 `app.commands` 逐条看。

### 19.5 真实运行验证 (Windows debug, 带 `example_feature` 的 overlay 配置)

| 项 | 命令 | 结果 |
|---|---|---|
| 注册 | `cli commands` | `plugin.example_feature.echo remote_safe`、`plugin.example_feature.secret local` |
| 本机调用 | `cli call plugin.example_feature.echo --args '{"text":"hi"}'` | `{"ok":true,"data":{"echo":"hi","beats":1}}` |
| 同机网卡地址 | `cli --target 10.142.97.71:7807 --password <本机令牌> call … secret` | 允许: 本机网卡地址算本机来源 (按设计; 真正的远程设备无法在本机模拟) |
| 插件清单 | `cli call app.plugins` | `example_feature` 挂载 1 个 agent, 带 `command_count=2` |
| 日志 | `cli call app.log --args '{"limit":8}'` | 有 `POST /cli -> 200` 等行 |
| 参数检查 | `cli call … echo --args '{"nope":1}'` | `invalid_args` + `field: text` (信封与 HTTP 200 同形状) |
| MCP 工具清单 | `POST /mcp` `tools/list` | 29 个工具, 第一条是 `agentxx_command`; 有 `agentxx_plugin_example_feature_echo`, 没有 `…_secret`、`agentxx_app_log`、`agentxx_interrupt_respond` |
| MCP 通用入口 | `tools/call` `agentxx_command` + `{"command":"session.list"}` | `ok:true`, 带会话列表 |
| MCP 插件命令 | `agentxx_command` + `plugin.example_feature.echo` | `{"echo":"mcp"}`; 直接调自己的工具回 `{"echo":"direct"}` |
| MCP 拒绝 | `agentxx_command` + `app.log`; 直接调 `…_secret` | `-32602` “只接受本机来源” / “只接受本机来源或未声明 mcp_tool” |

### 19.6 一个回归与它的修法

第一版把“握手后补发一份队列快照”写成无条件发送, `remote_agent` 立即挂了 32 项: 测试里的
假对端是“握手后按序读消息”的, 多出来的一帧把之后每条期望都错开一位。修法是把这一帧改成
**按能力声明下发**:

- 新增客户端能力 `queue.snapshot`;
- 控制面发 hello 时声明该能力 (它要这份快照给 `input.queue.list` 用);
- 服务端只在对方声明了能力时发, 界面侧与测试里的假对端都不声明, 因此不受影响。

改完 `remote_agent` 回到 602 项全过, `input.queue.list` 仍能立即回答
(`{"state":"idle","items":[],"available":true}`)。

### 19.7 与计划的差异

- `agentxx_ffi_cli_exec` 导出符号当时**没有加**: `agent/lib/ffi_symbols.map` 文件头约定“新增能力
  只加 op 名, 不加符号”, 而 `cli.exec` op 已经能覆盖同等能力。
  > 后续变更 (2026-12-02): 该约定作废, 改成“每个能力 = 具名导出函数 + 同名 op”; 三个具名入口
  > (含 `agentxx_ffi_cli_exec`) 已补齐, API 5 → 6、导出面 24 → 27, 见 [ffi-typed-symbols](../ffi-typed-symbols/work.md)。
- 界面上的确认卡片仍未做: `remote_confirm` 从非本机来源调用时一律按“没人确认”拒绝
  (`askLocalUser` 写 Warn 日志后回 false)。做它需要客户端渲染一张卡片并把结果送回来, 单独列任务。

### 19.8 结果

- 构建: `windows_debug_build.bat` 通过; `build_plugins.ps1 example_feature` 产出 `libexample_feature.dll`;
- `boundaries` 22 项全过 (19 张表、成员顺序、四件套、用词清零);
- `control_mcp` 增了通用入口与暴露规则的用例 (23 → 51 项);
- 其余: `control_identity` 59、`control_uri` 80、`control_peer` 30、`config_keys` 229、
  `wire_roundtrip` 286、`ffi_c_api` 500 (含 `cli.exec` + `input.send` 建会话用例), 均通过。

## 第二十步：按代码实况复核（2026-12-03）

用户要求核对代码现状后更新本文件。逐项查过代码、测试与一次真实运行，结论如下。

### 20.1 与早期记录不一致的地方

| 旧记录 | 代码实况 | 处理 |
|---|---|---|
| 进度：P6 未开始 | 插件命令表 `agentxx.agent.control` 已实现（`register_command` / `unregister_command` / `call_command`），`plugin_manager.h` 的 `kInterfaceTableCount = 9 + 10` | 进度改为完成（内容见第十九步） |
| 进度：`tool.call` / `input.queue.list` 仍回 `unsupported` | 两条都已实现（`ControlPlane::cmdToolCall` / `cmdInputQueueList`） | 同上 |
| 第十二步与 19.7：没有 `agentxx_ffi_cli_exec` | 已导出；`AGENTXX_FFI_API_VERSION` = 6，`ffi_symbols.map` 27 个符号 | 旧决定加“后续变更”标注，指向 `resource/history/ffi-typed-symbols/` |
| 进度：P1 / P3 的“真实进程端到端未做” | 第十八步已做（`server` + `cli send` / `cli open` / `cli watch`） | 进度改为完成 |
| 19.5：MCP 工具清单 29 个 | 默认配置下 28 个：通用入口 + 27 条 `remote_safe` 且带 `mcp` 出口的命令；29 是多挂了 `example_feature` 那次的数字 | 本步写明这个差异 |
| 第十八步：`cli commands` 报 44 条 | 现在实测 43 条（`/cli/list` 与 `app.commands` 都是 43）；翻过的历史提交里内置命令也一直是 43 条 | 以实测 43 为准，当时多出的那一条查不到出处 |
| 旧记录未提 | 19.3 之后 `tool.call` 又补了工具名忽略大小写与参数类型修正（`util::findByNameIgnoreCase` / `util::autoFixToolArgsTypes`），与前台 `ToolcallWrapNode` 同一套 | 见 20.2 |

### 20.2 当前代码实况

| 位置 | 现状 |
|---|---|
| 命令表 | 内置 45 条（含 `lan.info` / `lan.help`），插件命令按注册追加 |
| 路由 | `/active` `/info` `/help`（`?topic=`） `/cli` `/cli/ping` `/cli/list` `/cli/stream` `/auth/token` `/mcp`（`/agent` 仍归会话服务端，见 `constants.h`） |
| 会话命令 | `session.*` 8 条、`input.*` 6 条（含排队 4 条）、`interrupt.*` 2 条、`permission.*` 2 条、`ui.switch_session` |
| 进程命令 | `app.*` 6 条、`model.*` 4 条、`tool.*` 2 条、`async.*` 2 条、`event.*` 2 条、`lan.*` 8 条 |
| MCP | 通用入口 `agentxx_command` + 29 个单命令工具（合计 30）；不单独出工具的仍是 `local` 与 `remote_confirm` 两类（含 `tool.call`、`model.add`、`interrupt.respond`、`lan.send`），其中 `app.stop` / `ui.switch_session` 连 `mcp` 出口都不声明 |
| FFI | op `cli.exec` + 具名 `agentxx_ffi_cli_exec`（入参 `AgentxxFFICliRequest`），API v6、27 个符号 |
| 插件 | `agentxx.agent.control` 三成员；`example_feature` 挂载时注册 `echo`（`remote_safe`，`mcp_tool=1`）与 `secret`（`local`） |
| 工具调用 | 先按名字精确匹配，未命中时忽略大小写；参数类型按工具 schema 修正；`input.queue.list` 读 `lastQueueUpdate()` 快照（服务端按 `queue.snapshot` 能力补发一次） |
| 接口表数量 | agent 19 张（9 通用 + 10 业务）、client 16 张（9 通用 + `agentxx.net` + 6 自有） |
| `/agent` 鉴权 | 本机来源免密 → 非本机看 `agentServerPublic` → 再比密码（`agent_server.cpp`） |

### 20.3 测试（Windows debug，2026-12-03 复跑）

| 模块 | 结果 |
|---|---|
| `boundaries` | 22 |
| `control_identity` | 59 |
| `control_uri` | 80 |
| `control_mcp` | 51 |
| `control_peer` | 30 |
| `config_keys` | 229 |
| `ffi_c_api` | 552 |
| `wire_roundtrip` | 286 |
| `remote_agent` | 602 |
| `session_schema` / `view_replica` / `events` / `task_scope` / `settings_db` / `storage_consistency` | 合计 601 |

`toolcall_args` 306 项属于 `tool-name-args-compat` 任务，本轮一并跑过（与 `tool.call` 共用参数修正函数）。

### 20.4 真实运行复核

`agentxx server --host 127.0.0.1 --port 7811` 起来后，同一次运行里查到：

| 项 | 结果 |
|---|---|
| `/cli/ping` | 200，`ready=true`，`mode=server`，`controlProtocol=1` |
| `/cli/ping` 的 `lan.advertising` | `false`（绑回环不广播，与 design/control-plane.md §8 一致） |
| `/cli/list` | `commands` 45 条 |
| `POST /cli` 的 `app.commands` | `ok=true`，45 条 |
| `POST /mcp` 的 `tools/list` | 30 个工具，首条 `agentxx_command` |

强制结束进程后留下的注册文件，由下一次 `agentxx cli list` 按“pid 不存在”清掉（实测清干净）。

### 20.5 文档修正

| 位置 | 改法 |
|---|---|
| `docs/zh-cn/design/control-plane.md` §3.3 | “也不新增导出符号”改成“另有具名导出函数 `agentxx_ffi_cli_exec`，两者走同一份实现” |
| 同上 §12 | 删掉“插件命令注册入口尚未实现”，换成实际限制：没开 `mcp_tool` 的插件命令不单独出 MCP 工具 |

### 20.6 后续变更（`lan-info-help` 任务）

第二十步复核完之后，控制面又改了两处，与本节上面的数字不同：

| 项 | 变更 |
|---|---|
| musicxx / lumenxx 控制协议 | 删掉入站 `/control` 与 `/connectEvent`、出站 `--app` 翻译与 `peer_compat`；`test_control_peer` 一并删除 |
| 新增接口 | `GET /info`（身份：可执行文件、版本、commit、路由）与 `GET /help?topic=`（http / cli / mcp / deeplink / commands / all） |
| 新增命令 | `lan.info` / `lan.help`（`remote_safe`），命令表 43 → 45，MCP 工具 28 → 30 |
| 命令行 | `cli info` 改为读对方 `/info`；`cli help [topic] --target` 读对方 `/help`；`--app` 删除 |
| 文档 | `control-plane.md` §4.4 改写、§6.1 / §12 同步，新增 §13“局域网互通约定” |

详细记录见 [lan-info-help](../lan-info-help/work.md)。`config_keys` 的数字也从 229 降到 223：那是另一个任务删了配置键，与本任务无关。

## 验证命令

```bash
# 构建
agent/script/windows_debug_build.bat

# 测试（2026-12-03 复跑的数字见第二十步）
agent/build/windows-debug/exec/agentxx_test --log-level warn boundaries control_identity control_uri \
    control_mcp control_peer config_keys
agent/build/windows-debug/exec/agentxx_test --log-level warn ffi_c_api wire_roundtrip remote_agent

# 手工: 同机多开
agentxx tui                     # 窗口 1
agentxx cli list                # 列出运行中的 runtime, 当前工作目录匹配项带 *
agentxx cli ping
agentxx cli commands
agentxx cli send "1+1=?"        # 等本轮结束并打印回复
agentxx cli watch --for 60      # 跟随事件流
agentxx cli call tool.call --args '{"name":"agentxx_get_current_datetime","args":{}}'
agentxx cli call app.plugins    # 插件清单, 带 command_count
```

## 遗留事项

未完成（都不在控制面主路径上）：

- 界面确认卡片：`remote_confirm` 现在从非本机来源调用一律 `permission_denied`
  （`ControlPlane::askLocalUser` 只写一条 Warn 日志后回 false），`/auth/token` 对远程来源回
  `askUnavailable`。做它要客户端渲染卡片并把结果送回，单独列任务。
- 跨设备调用没有实测：没有第二台跑着 agentxx 的机器；与 musicxx / lumenxx 也只在本机用
  `--app musicxx --target 127.0.0.1:7807` 对过协议形状，没和另一台设备上的对方 APP 联调。
- 跨 APP 令牌流程（要对方界面同意）与媒体相关接口：计划内不做。

已知限制：

- 事件流（`/cli/stream`）必须带凭据：SSE 路由的处理函数拿不到对端地址，无法做"本机免密"。
  本机命令行会从注册文件里带本机令牌。
- `remote_confirm` 级别的命令从非本机来源调用时一律按"没人确认"拒绝（界面上的询问卡片未做）。
- MCP 侧 `local` / `remote_confirm` 命令与没有 `mcp_tool` 的插件命令都不单独出工具;
  通用入口 `agentxx_command` 也拒绝前两类 (`local` 在远程本来就不允许)。
- `session.new` 只生成 id；在 `tui` / `stdio` 形态下，新建的会话要到第一次 `input.send` 才会
  由控制面自己建控制器（同一进程内可以并存多个会话控制器）。
- `input.queue.list` 依赖服务端推的队列快照：没收到过 `WireMessageQueueUpdate` 时回
  `{"state":"","items":[],"available":false}`；服务端只在客户端声明 `queue.snapshot` 能力时
  才在 hello 后补发一次（控制面声明了，界面与测试里的假对端没有）。
- 用词检查：本任务新增与改动过的文件已无停用词；`boundaries` 的规则 15 现在全仓库通过。
