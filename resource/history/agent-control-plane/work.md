# 实施记录

## 进度

- [x] 现状调查：agentxx 的运行形态、会话端点、已有协议服务端、FFI op 层、网络工具、配置约束
- [x] 现状调查：musicxx / lumenxx 的局域网协议、`/cli` 命令面、深链接与命令行约定
- [x] 写出方案（[plan.md](plan.md)），按模块分节写完并通读一遍
- [x] 第二轮评审（FFI 入口、`server` 配置段）已并入方案
- [x] 第三轮评审（`/agent` 本机免密、插件接口）已并入方案
- [x] 通读整理（第七步）
- [ ] 评审通过后按 3.15 的阶段开工

## 第一步：现状调查（agentxx）

读的文件与得到的结论：

| 位置 | 结论 |
|---|---|
| `agent/client/main.cpp` | 六个运行形态；`server` 模式用 `AgentServer`（默认 `127.0.0.1:7007`），本地 `tui`/`cli` 走 `mode_runners.cpp`；没有本机命令入口 |
| `agent/client/src/mode_runners.cpp` | `setupLocalUnifiedDirect()` 经 `AgentSessionRuntime` 把客户端端点与 `SessionServerAgentIO` 直连；会话 id 每次启动新生成 |
| `agent/lib/include/agentxx/agent/session_runtime.h` | `serverIO()` 能拿到会话控制器，控制面可从这里接入 |
| `agent/lib/include/agentxx/agent/io/session_server_agent_io.h` | 1:N 多客户端、`attachClient`/`hasAliveClient`、delta 缓冲；宽限期只在"没有存活客户端且轮次进行中"启动 |
| `agent/lib/src/agent/io/session_server_agent_io.cpp` | `hasAliveClient()` 还决定中断过期通知（约 482 行）与后台任务统计推送（约 3263 行）是否发出 |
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
| FFI 需要增加执行 CLI 命令的导出函数，让 app 自己的服务收到命令后转进来执行并取结果 | 新增 3.3.1（四个入口、两套实现）与 3.3.2（`agentxx_ffi_cli_exec` 同步导出 + op `cli.exec`、三种请求体、线程约定、支持范围、ABI 5→6）；2.4 补正 FFI 现状（版本 5、24 个符号）；代码结构与阶段（P2）加上 `ffi_cli.cpp` |
| 配置增加 `server` 段：`server.host`、`server.agentServer.public`、`server.agentServer.password` | 3.12 改成"新增 `server` 段三个键"并写明默认值与归属；2.7 / 4.1 / 4.2 同步；3.2 的监听策略改用 `server.host`，并新增 `/agent` 的 `public` 判定；3.11 的凭据改成"本机令牌 + 密码 + 远程令牌"三种，鉴权顺序补上密码；`--token` 改名 `--password`（旧名保留为别名） |

顺带修正：`ffi_api.h` 现在是版本 5、24 个导出符号（不是早期文档里的 15 个），本轮新增后为
版本 6、25 个。

## 第六步：第三轮评审意见

| 意见 | 改动 |
|---|---|
| `AgentServer` 本机连接时不验证密码 | 1.3 表格加一行；2.2 补上现有鉴权写法（`authOk = token.empty() \|\| hello->token == token`）与 `handleWs()` 拿得到对端地址的事实；3.11 新增"`/agent` 的连接规则"表（本机免密 / 非本机看 `public` 再看密码）、实现方式（对端地址传给 `serveTransport()`、新增 `net_peer`）、`Config::token` 改名 `password` |
| 控制面增加插件接口，把各种控制方式统一到一份实现再导出到各面 | 新增 3.14（3.14.1 与已有工具/能力/广播的分工、3.14.2 表结构与注册规则、3.14.3 插件调用命令、3.14.4 一处实现五个出口、3.14.5 生命周期与多实例、3.14.6 MCP 工具面取舍、3.14.7 表清单与校验）；1.3 / 2.9 / 3.3.1 同步指向它；原"分阶段实施"改为 3.15 并加 P6；3.13 补 `plugin_control_bridge` / `net_peer` 与要改的插件头文件；4.1 接口表 18 → 19；5.1 加 `control_plugin`，5.2 加第 12 条手工验证，5.3 必跑加 `plugins`；6 加四条风险（`/agent` 本机免密、插件命令越权与撞名、插件命令递归、新表抬高 boundaries 校验） |

顺带调整：内置的插件信息命令从 `plugin.list` 改名 `app.plugins`，把 `plugin.` 整个前缀留给插件
（与事件、能力的命名空间一致）；`session.select` 保留自己的名字并注明与 FFI `session.switch`
的区别（后者等于 `ui.switch_session`）；插件命令的远程调用按 `full` 范围处理（插件没声明
`read` / `chat` 粒度）；全文清掉两个停用词（对照 `writing-style.md` 的对照表），并把 `/agent` 鉴权的两处旧说法
（3.2 路由表、4.1 对外接口）改成与本机免密一致。

## 第七步：通读整理

把整份 `plan.md` 从头到尾读一遍，发现并改掉的不一致：

| 发现 | 处理 |
|---|---|
| 插件命令默认带 `ffi` 位，但 3.3.2 说 `cli.exec` 只支持"有对应 op 的命令"，两边矛盾 | 统一成一处实现：`cli.exec` 查命令表、调同一套处理函数（控制器来自 FFI 运行时），支持范围改为"`faces` 含 `ffi` 的命令"；3.3.1 / 3.3.2 / 3.13 / 3.14.4 同步，3.3.1 标题从"两套实现"改成"一处实现" |
| `peers.json` 写了两个路径（注册目录 / `data_dir`） | 统一到 `{data_dir}/control/peers.json`（`manual` 段放手工设备，`peers` 段放别人签给我们的令牌）；3.3 / 3.6 / 3.9 / 3.10 / 3.12 同步；注册目录在临时目录，不适合存用户设置 |
| 深链接可以带 `local` 命令（例如 `tool.call`），等于网页能给本机下命令 | 链接只承载 `remote_safe` 命令；3.8.1 / 3.8.3 / 3.8.4 / 3.8.5 / 3.8.6 / 5.2 / 6 同步；删掉"无界面时由接收进程在终端里问一次"的旧流程（本机来源本来就不弹确认） |
| `remote_confirm` 对本机来源也要确认，命令行自己发一条就要点一次 | 明确只对非本机来源弹询问（3.3 安全级别表、3.11 命令级检查） |
| MCP 工具名与"`.` 换 `_`、加 `agentxx_` 前缀"的规则不一致 | 改为 `agentxx_tool_list` / `agentxx_lan_devices`，并写明短名（`agentxx_chat`、`agentxx_cancel`）的别名表在 `mcp_bridge.cpp` |
| 退出码 2 只写"没有运行中的目标"，但 3.8.3 也用它表示本机有多个候选；4 写了"HTTP 非 2xx" | 2 改成"找不到唯一目标"；4 改成"命令执行失败（`ok:false`），或 5xx / 未就绪" |
| 注册目录的覆盖方式写成给命令行用的 `--registry`，但 agent 侧没有这个参数 | 改为环境变量 `AGENTXX_RUNTIME_DIR`（agent 与命令行都读），`--registry` 只作命令行侧覆盖 |
| `app.plugins` 的结果里没有命令条数，3.14.5 却说要靠它查"为什么调不到" | 结果加 `commands` 字段；命令表里挪到 `app.*` 一组 |
| 全角引号与直引号混用，个别口语化的词不符合用词约定 | 统一成直引号（plan.md 8 对、work.md 3 对），口语化的词改成具体说法 |

另外补了几处：`/control` 改为带令牌头（不用 `sign`），链接说明补上"要让界面也切会话用
`cli ui switch-session`"，3.14.2 的"三个成员"改为"三个函数成员"，退出码说明不再声称与
musicxx 一致（只说脚本可据此判断）。

## 第八步：第四轮确认

| 确认项 | 结果 | 改动 |
|---|---|---|
| `server.agentServer.password` 为空 | 保持启动随机生成并写日志 | 3.12 去掉待确认，改成定案，并补一句"默认启动即可用，要固定凭据就写配置或用 `--password`" |
| 示例插件位置 | `agent/plugins/example_feature` | 3.13 既有文件表加一行；3.14.7 加"示例"一条；3.15 P6 写明注册两条命令（`remote_safe` 与 `local`）并演示 `call_command`；5.2 第 12 条改成用它手工验证 |

## 遗留事项

- 询问卡片（TUI）与设备页面在方案里只到"接口与交互要求"，具体界面另立任务；
- `McpServer` 的"按 MCP 会话自动隔离 agent 会话"需要给它加调用上下文参数，列为 P5 可选；
- 多网卡广播、macOS 链接接受都不在 v1 范围，方案里写明了降级方式。
