# 控制面

> 控制面 = 每个 agent 进程对外提供的"被人和程序调用"的入口：
> `agentxx cli` 命令行、HTTP `/cli`、MCP `/mcp`、事件流 `/cli/stream`、局域网广播与设备信息。
> 它与 TUI 界面平行，不经过 TUI，也不依赖终端。

相关：[index.md](index.md) 讲主程序结构，[configuration.md](configuration.md) 讲配置归属，
[events.md](events.md) 讲事件中心，[plugins.md](plugins.md) 讲插件接口。

## 1. 范围和取舍

做：

- 一个进程一个 runtime ID，可以在同机多开时被逐个找到；
- 一张命令表，HTTP、MCP、FFI、插件、深链接五个出口共用同一份实现；
- 命令经 host 端点落到会话运行时上，不复制会话逻辑；
- 本机来源免密，远程来源要密码或令牌；
- 局域网里能被 musicxx / lumenxx 的设备列表看到，这里只声明身份，不提供控制入口。

不做：

- 不做远程桌面式的界面转发：控制面只回答"命令结果"，不推界面组件；
- 不新增独立的守护进程：控制面随 agent 端启动，进程退出即消失；
- 不把工具调用直接开放给远程：`tool.call` 这类命令只对本机开放。

## 2. 进程身份与注册文件

### 2.1 身份字段

`RuntimeIdentity` 定义在 `agent/lib/include/agentxx/control/identity.h`，一个进程一份，
创建后在存活期内不变：

| 字段 | 说明 |
|---|---|
| `runtimeId` | `ax-` + 8 位十六进制，随机生成；同目录重名时重试 |
| `deviceId` | 机器标识，同机多个进程相同 |
| `displayName` | 主机名；取不到时用 runtime ID |
| `workDir` | 会话工作目录；命令行据此猜"这个项目的那个进程" |
| `mode` | `tui` / `stdio` / `server` |
| `token` | 本机令牌，只写注册文件，不出现在任何 HTTP 应答里 |
| `httpPort` / `httpAddress` | 控制面监听地址；监听成功后才回写 |
| `pid` / `startedAtMs` | 存活判断用 |
| `hasUi` / `uiActiveMs` | 这个进程有没有可交互界面、最后一次收到输入的时间 |

### 2.2 注册文件

位置：`{系统临时目录}/agentxx/runtime/<runtimeId>.json`，可用环境变量
`AGENTXX_RUNTIME_DIR` 覆盖。

- 不放 `data_dir`：同机不同进程可以有不同的 `data_dir`，临时目录是它们共同且按用户隔离的位置；
- 写盘由 `RuntimeRegistry` 的一条小写线程完成：身份变化只改内存并唤醒写线程，5 秒内的多次变化合并；
- 写入用"临时文件 + 改名"，POSIX 下文件 0600、目录 0700；
- 进程正常退出时删除文件；异常退出留下的文件按"pid 不存在"或"启动超过 7 天"判过期，
  命令行在读取时同时删掉。

### 2.3 为什么不用端口文件

端口由系统分配，`tui` / `stdio` 两种形态都是这样；写端口列表会出现"哪个是我的"的二义。注册文件一份一个
进程，天然按进程区分，并且能带上工作目录与模式，命令行据此选默认目标。

## 3. 命令表

### 3.1 一条命令的定义

`CommandSpec` 定义在 `agent/lib/include/agentxx/control/command.h`：

| 字段 | 说明 |
|---|---|
| `name` | `域名.动作`，只允许小写字母、数字、下划线、点，首字符必须是字母 |
| `summary` | 一句话说明，命令行 `commands` 与 MCP 的 `tools/list` 都显示它 |
| `safety` | `local` / `remote_safe` |
| `faces` | 允许哪些出口：`http` / `mcp` / `ffi` / `plugin` |
| `params` | 参数声明；缺必填项、类型不符、取值不在 `enum` 或数值超出 `minimum` / `maximum` 时统一回 `invalid_args` 并指出字段名；`default` / `enum` / `minimum` / `maximum` 同时写进 `/cli/list` 与 MCP 的 `inputSchema`，插件的 `params_json` 里这四项也读进来 |
| `defaultTimeoutMs` | 默认超时；插件命令还用作等待插件执行体回答的上限 |
| `source` | `builtin` 或 `plugin.<插件 id>` |
| `allowPluginLocal` | 安全级别为 `local` 时是否也接受插件调用（默认否） |
| `handler` | 处理函数，写成协程 |

### 3.2 安全级别

- `local`：只接受本机来源，即本机用户。例：`app.stop`、`app.log`、`permission.set_access_policy`、
  `lan.token.issue`、`interrupt.respond`、`lan.send`；
  插件来源不算本机用户，默认同样拒绝；确实需要开放给插件的命令在声明里显式打开
  `allowPluginLocal`；
- `remote_safe`：本机令牌或范围够的远程令牌可以执行。例：`input.send`、`session.*`、`model.select`；
- 没有 `remote_confirm` 档：界面上的确认卡片还没做，原先挂在这一档的 `interrupt.respond`、
  `lan.send` 改成了 `local`。

令牌范围分 `read` / `chat` / `full` 三档，在安全级别之外再收一层：

| 范围 | 能做什么 |
|---|---|
| `read` | 只读命令，如 `session.list`、`app.info`、`event.read` |
| `chat` | 加上输入与模型切换等 `remote_safe` 命令，如 `input.send`、`model.select` |
| `full` | 与 `chat` 相同，目前没有单独的确认档 |

### 3.3 应答信封

HTTP、FFI、插件接口三处返回同一个结构，便于调用方共用解析。MCP 把信封放在
`content[0].text` 里，命令行 `--json` 原样输出：

```json
{"ok": true, "cmd": "session.list", "runtimeId": "ax-7f3c9a12", "elapsedMs": 9, "data": {}}
{"ok": false, "cmd": "input.send", "runtimeId": "ax-7f3c9a12", "elapsedMs": 3,
 "error": {"code": "session_not_found", "message": "会话不存在", "field": "sessionId"}}
```

错误码取自 `CommandError`：`unknown_cmd`、`invalid_args`、`not_ready`、`session_not_found`、
`turn_busy`、`permission_denied`、`timeout`、`canceled`、`rate_limited`、`internal`、`unsupported`。
调用方按码判断，不要解析说明文字。对外清单只维护一份，就是 `kCommandErrorCodes`，`/cli/list`
的 `errorCodes`、命令行描述与 `/help?topic=http` 的错误码段都按它生成。

FFI 侧用 op `cli.exec`，参数是 `{cmd, args, sessionId}`，执行同一条命令，结果也是这个信封；
它只在本进程执行，不进 wire。同一能力另有具名导出函数 `agentxx_ffi_cli_exec`，
入参是 `AgentxxFFICliRequest`，见 [ffi.md](ffi.md) §4.4，两者走同一份实现。

### 3.4 六个出口，一份实现

命令的处理函数只有一份，就是 `CommandSpec::handler`。各出口只做两件事：把请求统一成
`CommandCall`，再把结果包成自己的协议：

| 出口 | 入口 | 统一与投递 |
|---|---|---|
| HTTP | `POST /cli`、`GET /cli?uri=` / `?argv=` | `normalizeCommandRequest` → `runCommandEnvelope` |
| 命令行 | `agentxx cli <子命令>`、`cli call`、`cli open` | 走 `POST /cli`，与 HTTP 同一份 |
| MCP | `POST /mcp` 的 `tools/call` | 工具名即命令名，参数直给 → `runCommand` |
| FFI | `cli.exec` / `agentxx_ffi_cli_exec` | 命令名 + 参数 → `runCommandEnvelope` |
| 插件 | `agentxx.agent.control` 的 `call_command` | `normalizeCommandRequest`，同样认 cmd / argv / uri → `runCommandEnvelope` |
| 深链接 | `agentxx://` → `POST /cli {"uri":…}` | `normalizeCommandRequest`，置 `deeplink` 标记，只放行 `remote_safe` |

- 参数检查、安全级别、令牌范围、嵌套深度、审计都在 `ControlPlane::runCommand` 一处；
- 插件来源，也就是 `call.pluginName` 非空的情况，`fromLocal` 为 false，因此同样进入审计日志；
  嵌套深度按该插件当前正在处理的命令层数加一，插件命令再调命令不会回到 1；
- 插件调用的 `timeout_ms` 为 0 时用目标命令的 `defaultTimeoutMs`，负值表示不限；等待插件执行体
  回答、等待能力取值也按命令的 `defaultTimeoutMs` 超时，声明为 0 的插件命令用主程序默认上限；
  超时、外部取消与异常分别回 `timeout` / `canceled` / `internal`；
- 插件停用、卸载或拆挂载时，`PluginMount::revokeEntry` 会注销该插件在该 agent 上注册的全部命令；
  命令处理函数只弱引用插件实例，实例已销毁时回 `internal`；
- 信封 `{ok, cmd, runtimeId, elapsedMs, data|error}` 由 `runCommandEnvelope` 一处生成；
- 请求体的三种写法 `cmd` / `argv` / `uri` 由 `agentxx/control/request.h` 一处解析：
  HTTP 与插件 `call_command` 共用，不各自实现 `--cmd` / `--args` 的解析规则；
- 只读视图不经过命令表：`GET /cli`、`/cli/list` 用 `CommandRegistry::describeAll()`，
  `GET /cli/ping` 就是 `app.ping` 命令，`GET /info`、`GET /help`、`GET /active` 是身份与
  发现接口；`/agent` 是另一套 wire 协议（见 §9）。
- 命令表内部用读写锁保护，HTTP 工作线程与 agent io 线程可以并发读写；`find()` 返回共享的
  不可变定义，命令被注销后正在执行的调用仍能安全跑完。

## 4. HTTP 命令面

### 4.1 路由

| 方法 | 路径 | 用途 | 鉴权 |
|---|---|---|---|
| GET | `/active` | 身份与存活，按局域网发现协议格式 | 不要 |
| GET | `/info` | 本进程身份，扁平 JSON；公开部分不含 `process`，本机来源或带有效凭据时含可执行文件与 pid | 公开部分不要，`process` 要本机或凭据 |
| GET | `/help` | 使用说明；`?topic=<名字>` 看详情 | 不要 |
| GET | `/cli` | 命令表自描述，不带 `uri`/`argv` 时给出，与 `/cli/list` 同一份 JSON | 不要 |
| GET | `/cli/list` | 同上，是旧名 | 不要 |
| GET | `/cli/ping` | 存活与就绪 | 本机免密，远程要凭据 |
| POST | `/cli` | 执行一条命令 | 同上 |
| GET | `/cli?uri=…` / `?argv=…` | 浏览器/脚本直接触发 | 同上 |
| POST | `/mcp` | MCP JSON-RPC：`initialize` / `ping` / `tools/list` / `tools/call` | 同上 |
| GET | `/cli/stream` | SSE 事件流 | **必须带凭据** |
| GET | `/auth/token` | 取本机令牌，只对回环放行 | 本机 |

`/cli` 的请求体有三种写法，按顺序认：`{"cmd": "...", "args": {...}, "sessionId": "..."}`、
`{"argv": ["--cmd", "...", "--args", "{...}"]}`、`{"uri": "agentxx://..."}`。

不带参数的 `GET /cli` 返回自描述：应用与版本、`runtimeId`、`controlProtocol`、`ready`、端口、
命令清单、可用的请求体形状 `requests`、错误码 `errorCodes`，还有各路径的 `endpoints`。
它由 `control/cli_description.*` 生成，`/cli/list` 用同一份实现，两个路径不会各写一套。

### 4.2 为什么用兜底处理器

处理一条命令要拿到**对端地址**，用来判断本机免密与记录审计日志，而普通路由处理函数的签名里只有
请求与响应。因此所有控制面路径都由 `setFallbackHandler` 统一分发，路由不命中时按路径与方法
自己判断；只有事件流例外，它需要 `SseWriter`。

### 4.3 鉴权顺序

1. 对端地址是本机，也就是回环或本机网卡地址 → 放行，记 `local`；
2. 请求带的凭据等于本机令牌 → 放行，记 `localToken`；
3. 等于配置的密码，取自 `server.agentServer.password` 或 `--password`，都没配时启动随机生成并写日志 → 放行；
4. 等于某枚远程令牌且范围够 → 放行，记 `token`；
5. 否则回 `401`，错误码 `need_token`；或回 `403`，错误码 `badToken`。

凭据位置：`Authorization: Bearer <凭据>`、`X-Agentxx-Password`、`X-Agentxx-Token`、`Token`，
以及查询串 `?password=` / `?token=`，给浏览器直接点链接时用。

频率限制按来源地址计数，`/cli` 每分钟 60 次，`/mcp` 每分钟 240 次，工具调用更密。
超限时回 `429` 与 `{"error":"rate_limited"}`，`Retry-After` 头给还需等待的秒数，按当前窗口
剩余时间向上取整，至少 1 秒。

### 4.4 身份与说明：`/info` 与 `/help`

`/info` 与 `/help` 都不鉴权、只看 GET，回答“这个进程是谁、怎么调它”；`/cli/list` 与不带
参数的 `GET /cli` 也一样公开，与 `/help` 是同一层信息。

| 接口 | 内容 |
|---|---|
| `GET /info` | 扁平 JSON：`app` / `appType` / `version` / `commit` / `repo` / `protocol` / `process{name,path,pid}` / `device{id,name,displayName,platform}` / `runtime{id,mode,startedAtMs}` / `port` / `endpoints` / `help` / `docs`；公开请求得到同一份 JSON 但去掉 `process`，可执行文件路径与进程号要本机来源或有效凭据 |
| `GET /help` | 一页目录，分应用、进程、主题 |
| `GET /help?topic=<名字>` | 一节详情：`http` / `info` / `cli` / `mcp` / `deeplink` / `commands`；`all` 给全部 |

一节讲一件事：

| 主题 | 内容 |
|---|---|
| `http` | 公开与要凭据的路径、凭据写法、限流、状态码、事件流，以及“HTTP /cli 接口”一段，讲三种请求体、答复信封、错误码、自描述的样子与例子 |
| `info` | `/active` 与 `/info` 的字段与含义 |
| `cli` | `agentxx cli` 的子命令、选项、退出码与选目标顺序；末尾指向 `topic=http` 里那一段 |
| `mcp` | `POST /mcp` 的方法、工具命名与暴露规则、当前工具清单 |
| `deeplink` | `agentxx://` 的链接形式与选目标规则 |
| `commands` | 命令表逐条，含名字、安全级别、说明 |

- 字段名固定，缺项照样输出，值为空串或 0，对方不用判断“有没有这个键”；`process` 段只在凭据有效或
  本机来源时出现；
- `/active` 的外部发现协议字段，如 `code:2000`、`uid:-1`、`lanServerType:2`、`acceptRemoteCtrl:2` 等，
  集中在 `info.cpp` 的 `buildActiveJson` 生成，路由只调用它；
- `process.path` 取运行中可执行文件的绝对路径，`process.name` 是它最后一段；版本与 commit 在构建时
  写入，没有 git 时 `commit` 为空串）；
- `/help` 首几行是 `key: value`，程序可以先读这几行再决定读哪一节；
- 路由表与命令清单都从当前代码生成，命令改了 `commands` 一节跟着变；
- `/help` 是给人看的，同一份信息的机器可读版是 `GET /info` 与 `GET /cli`（见 §4.1）；
- 想看别的设备的身份用 `agentxx cli info --target <目标>`，看它的说明用
  `agentxx cli help <topic> --target <目标>`；运行时里也有同名命令 `lan.info` / `lan.help`。

### 4.5 事件流

`GET /cli/stream` 推送 SSE：`ready`，带 runtimeId 与会话，还有 `delta`、`turn_result`、`interrupt`、
`interrupt_expired`、`context_stats`、`heartbeat`；`heartbeat` 在 15 秒无事件时发一条，防止中间设备断链。

- 参数：`session=` 只看某个会话、`types=delta,turn_result` 只看这几类、`until=turn_end`
  在本轮结束时关闭、`timeoutMs=` 是总时长上限；
- 必须带凭据：凭据位置与 `/cli` 相同，即 `Authorization: Bearer` / `X-Agentxx-Password` /
  `X-Agentxx-Token` / `Token` 头，或查询串里的 `password` / `token`，见 `control_http_util.h`）；
  SSE 路由拿不到对端地址，无法做"本机免密"；本机命令行会从注册文件里带本机令牌。

## 5. MCP 桥

`POST /mcp` 实现 MCP 的四个方法：`initialize`、`ping`、`tools/list`、`tools/call`。
工具来自命令表，分两层：

- 通用入口 `agentxx_command` 固定存在，参数 `{command, args}`，新命令不必新增工具；
- 每条命令自己的工具：名字是 `agentxx_` + 命令名，点换成下划线，例如 `session.list` →
  `agentxx_session_list`；说明取 `summary`，参数结构取 `params` 转成的 JSON Schema。

哪些命令有自己的工具：

| 条件 | 说明 |
|---|---|
| `faces` 带 `mcp` | 不带的不出工具，也不能经通用入口调 |
| 安全级别是 `remote_safe` | `local` 不暴露：只接受本机来源，不能经 MCP 调用 |
| 插件命令要有 `mcp_tool` | 没声明的插件命令只经 `agentxx_command` 调用 |

`tools/call` 的 `arguments` 直接当命令参数，通用入口取 `arguments.args`；结果放在
`content[0].text`，就是同一份信封 JSON；`isError` 表示命令失败。未知工具、通用入口指向不
能经 MCP 调用的命令，都回 JSON-RPC `-32602`。

只支持 POST：本桥不主动推送通知，因此没有 GET 的 SSE 通道。MCP 客户端只能用 stdio 时，
用插件工具或直接调 HTTP `/cli`（见 §4）。

## 6. 命令行

### 6.1 `agentxx cli`

子命令：`list`、`doctor`、`version`、`ping`、`info`、`commands`、`status`、`send`、`watch`、
`cancel`、`sessions`、`context`、`models`、`tools`、`queue`、`interrupt`、`ui`、`devices`、
`token`、`call`、`open`、`scheme`、`help`。

两个子命令直接读对方的公开接口：

- `info` 取对方 `/info`，得到身份、可执行文件、版本与路由；对方没有 `/info` 时报 404；
- `help [topic]` 带 `--target` 时取对方 `/help`，可带 topic；不带 `--target` 时打印本机用法；
- `ping` 取对方 `/cli/ping`，三家都有这个接口；对端没有时报“目标不支持”，退出码 7，
  不再退到 `/active` 之类的其它路径：拿另一种格式的数据冒充回答更容易误导调用方。

`call` 只对 agentxx 目标有效：对方不是 agentxx 时用 `info` / `help` 看它能提供什么，
再按它自己的文档调用，agentxx 不翻译别人的指令号。

目标解析顺序：

1. `--target` 显式指定：runtime ID / 显示名 / `ip:port`；
2. 注册文件里 `workDir` 等于当前工作目录的那一个；
3. 本机只有一个 runtime 时直接用它；
4. 还有多个就报错并列出候选，不随机挑一个。

选项：`--json` 原样打印应答，`--quiet`，`--timeout <秒>`，`--password <凭据>`，`--token` 为旧别名，
`--registry <目录>`。`--选项=值` 与 `--选项 值` 两种写法等价，
开关也可以写 `--json=true` / `--json=false`；不认识的选项报参数错误，退出码 1；`--`
之后的参数都按位置参数收，用来传以 `-` 开头的文本。stdout 只放结果，诊断信息走 stderr。

退出码：0 成功、1 参数错误、2 找不到唯一目标、3 等待超时、4 命令执行失败、
5 协议版本不匹配、6 鉴权失败、7 目标不支持该命令。退出码 5 的来源：`ping` 与 `commands`
的应答里的 `controlProtocol`，`commands` 就是 `/cli/list`；`info` 在 `app=agentxx` 时的
`protocol` 与本进程的 `kControlProtocolVersion` 不同，或 HTTP 426；别的应用的 `protocol`
字段含义不同，不据此判断。

### 6.2 深链接：`agentxx://`

系统打开链接时会新起一个进程，参数里带链接；这个进程叫**接收进程**，只做三件事：解析链接、
选目标、转发一次。它不加载配置、不建模型、不起监听，命令由目标 runtime 的控制面执行：
分支在 `control_routes.cpp`，解析在 `agentxx/control/deeplink.h`。

| 链接 | 等价命令 |
|---|---|
| `agentxx://send/?text=…&session=…&model=…` | `input.send` |
| `agentxx://call/?cmd=…&args=<JSON>` | 任意 `remote_safe` 命令 |
| `agentxx://open/?path=<文件>` | `input.send`，文件作为附件 |
| `agentxx://session/?id=…` | `session.select` |
| `agentxx://devices/` | `lan.devices` |
| `agentxx://target/ax-7f3c9a12/send/?text=…` | 带目标的简写 |

解析规则：`scheme` 与 `host` 按小写比较；参数值做百分号解码，其中 `+` 不当空格；整条链接上限
8 KB；不认识的 host 报错并列出支持的几种。

选目标，按顺序找，命中就停：

1. 链接带 `target=` 或用 `--target` 指定 → 只认它，找不到就报错，不改选别的；
2. 本机 `hasUi` 且 `uiActiveMs` 在 5 分钟内的 runtime → 取最近收到输入的那个；
   `uiActiveMs` 由界面端点收到输入时刷新，控制面端点不算；
3. 本机只有一个 runtime → 用它，它可能是没有界面的 server；
4. 其余情况列出候选并退出码 2，不猜两次。

安全约束：链接只放行 `remote_safe` 命令，`local` 一律 `permission_denied`。网页也能触发
自定义链接，不能让一条链接改本机配置。链接默认不等执行结果，`--wait` 才等。

系统注册：启动时只检测并把状态写日志，未注册时提示用 `agentxx cli scheme install` 注册；
不在启动时改系统关联；`agentxx cli scheme status|install|uninstall` 用来查看、注册、移除。
Windows 写 `HKCU\Software\Classes\agentxx`，只占当前用户；Linux 写
`~/.local/share/applications/agentxx-handler.desktop`，`Exec=` 里的可执行文件路径加引号并转义；
注册状态按文件里的 `Exec=` 行与本可执行文件比对，注册用有等待上限的子进程跑 `xdg-mime`，卸载同时
清掉 `mimeapps.list` 里的 `x-scheme-handler/agentxx` 关联；macOS 的终端程序没有 `.app` 包，
系统不会把链接投给它，所以只报告不支持。

## 7. 命令怎么落到会话

控制面不自己驱动会话：一个会话同一时刻只能有一个驱动循环（见 [events.md](events.md)），
控制面重复驱动会和界面端点互相覆盖。

命令实现直接调用 host 端点与会话运行时的服务方法，不再把命令编成 Wire 请求绕本进程一圈：

```
命令 ──▶ ControlCommands (commands_*.cpp) ──▶ HostEndpoint / AgentEndpoint / SessionRuntime
                                                        └─ 会话事件经观察回调转给事件流订阅者
```

- 命令实现集中在 `ControlCommands`，声明在 `control/command_handlers.h`：`commands_common.cpp`
  定位默认根与会话，`commands_session.cpp` 是会话 / 输入 / 权限 / 中断，`commands_app.cpp` 是
  `app.*` / `model.*` / `tool.*` / `async.*` / `event.*`，`commands_lan.cpp` 是局域网相关。
  这些实现只做参数转换与结果整理，业务判断仍在端点与会话运行时里；内置命令表在 `builtin_commands.cpp`，
  按 `app` / `session` / `input` / `model` / `permission` / `tool` / `lan` / `agent` 八个域注册；
- 命令表与执行在 `CommandRouter`，代码在 `command_router.*`：参数检查、安全级别、令牌范围、嵌套深度
  与审计；HTTP 服务器、路由与事件流在 `ControlHttp`，代码在 `control_http.*`，路由在
  `control_routes.*`，订阅表在 `control_stream.*`；鉴权、发现、设备存储、深链接、链接注册与
  MCP 桥各有自己的文件；
- `ControlPlane` 只留配置、生命周期与上面这些成员对象，`commands()` / `runCommand` /
  `runCommandEnvelope` / `eventStream()` 等对外入口转发给对应成员；创建时把控制面登记到 host、
  上下文与插件命令端口，停止与析构时一并撤销，登记用 `attach`，撤销用 `detach`；
- 局域网发现的设备在 `DeviceTable`，代码在 `device_table.*`：更新设备、刷新可见时间、改手工设备与
  清理都只把表置脏，读 `devices()` 时才合并手工设备、按最近可见时间降序排序并缓存结果；
  `discovery.*` 只管广播、探测与定时调度，mDNS 报文的编解码在 `mdns.*`，不依赖网络；
- `SessionRuntime` 提供直接服务方法：`submitUserInput` / `waitTurnResult` / `compactContext` /
  `contextMessages` / `contextStatsSnapshot` / `queueUpdateSnapshot` / `cancelTurn` /
  `interruptAndRunNext` / `clearMessageQueue` / `removeQueueItem` / `lastAssistantText` /
  `pendingInterrupts` / `respondInterrupt` / `selectModel`，失败结果用 `ServiceResult` 返回，
  定义在 `agent/io/service_result.h`，`reason` 取 `WireReplyReason::*`；
- 直接调用不等连接应答：输入受理与压缩结束经会话运行时上的本地等待项 `LocalReplyTicket`，
  本轮结束经轮次等待队列 `turnWaiters_`，在本轮结果发布时唤醒，不再每 100 毫秒轮询；
- `AgentEndpoint` 提供 agent 级直接服务：`listSessions` / `renameSession` / `addModel` /
  `removeModel` / `setAccessPolicy` / `sessionAccessPolicy` / `effectiveAccessPolicy` /
  `modelListSnapshot` / `currentModelOf` / `hasPermissionMiddleware` / `permissionStateSnapshot`；
  `HostEndpoint` 提供 `agentInfos` /
  `sessionCount` 与会话事件观察者 `addSessionEventObserver` / `removeSessionEventObserver`；
- 命令按 `(agentId, sessionId)` 寻址：缺省 `agentId` 取 host 端点里 `primary=true` 的根，
  也就是内置根 `root`；缺省 `sessionId` 取控制面的默认会话；会话运行时由 host 端点按需创建，
  `session.new` 之后的第一次输入或第一次查询走这条路；
- 会话只由 `CommandCall::sessionId` 给出：HTTP / FFI / 插件请求体里的 `sessionId`，深链接的
  `session` 参数，空时取控制面默认会话；命令参数表里没有 `sessionId` 或用来选会话的 `id`。
  `ControlCommands` 取目标会话分三个入口：`resolveSession` 必须已有会话，用在 `session.*` /
  `input.cancel` / `input.queue.*` / `async.list` / `interrupt.*`；`resolveSessionIfAny`
  有就用、没选会话也能执行，用在 `model.list` / `model.add` / `model.remove` /
  `permission.set_access_policy`；`permission.get_state` 只取根端点 (`resolveAgentEndpoint`)；
  `resolveOrCreateSession` 只在 `input.send` 还没有会话时新建 `sess-<hex>` 并记为默认会话；
- 会话事件，包括增量、轮次结果、中断询问与过期、上下文统计，由 host 端点在每次会话推送时调用观察者
  回调，控制面据此转给 `/cli/stream` 的订阅者，不经任何连接；
- 控制面不建连接，因此不参与"还有没有存活的界面连接"的判断：打开
  `stopWhenAllClientsDisconnected` 时的宽限期、中断过期通知与后台任务统计推送都不受影响。

控制面实例挂在 host 上：`ControlPlane::create(host, cfg)` 经 `AgentHost::setControlPlane` 登记，
`AgentHost::controlPlane()` 取回；各形态不再各自传控制器解析函数。

### 7.1 权限与授权策略命令

`permission.*` 直接调 `AgentEndpoint` 的权限方法，不编线协议消息：

| 命令 | 参数 | `data` |
|---|---|---|
| `permission.get_state` | `sessionId?` | 根默认 `accessPolicy`、`available`；带 `sessionId` 时另有 `sessionId`、`sessionAccessPolicy` (`ask` / `allow` / `deny` / `inherit`，无覆盖为 `inherit`) 与 `effectiveAccessPolicy` |
| `permission.set_access_policy` | `accessPolicy` (必填)、`sessionId?` | `accessPolicy` (根默认)；带 `sessionId` 时改或清 (`inherit`) 该会话覆盖，根默认不变 |

没有权限中间件的根上 `permission.get_state` 回 `available=false` (按 `ask`), `permission.set_access_policy` 按失败交回 (错误文本说明权限中间件未加载)。

## 8. 三种形态

| 形态 | HTTP 监听 | 身份 | 控制面来源 |
|---|---|---|---|
| `tui` | 控制面 HTTP 服务，端口 0 = 随机 | 有 | 建 host 后 `ControlPlane::create(host, cfg)`；主运行壳启动它 |
| `stdio` | 同上 | 有 | 同上 |
| `server` | 同一个控制面 HTTP 服务（默认 7007） | 有 | 同一个 host 的 `controlPlane()`；启动时调用 `start()` |
| `jsonl` / `acp` / `train` | 不开 | 无 | 不开：这些形态本身就是别人驱动的协议端 |
| `cli` | 不开 | 无 | 客户端，连别人的控制面 |

开了 HTTP 的形态（`tui` / `stdio` / `server`）都由控制面的 HTTP 服务对外提供命令路由与
`/agent` 的 WebSocket 路由；`/agent` 与本地连接落在同一个 host 端点。`ffi` 与测试里的无 HTTP
控制面不监听（`enableHttp=false`）。

监听地址取配置 `server.host`（默认 `0.0.0.0`）或 `--host`；绑定回环地址时不广播 mDNS
，广播出去也没人连得上。

## 9. 与 `/agent` 的关系

`/agent` 是远程客户端入口，走 WebSocket；控制面是对外的命令入口。两者共用：

- 同一个控制面 HTTP 服务与端口（所有开 HTTP 的形态一致）；
- 同一套本机地址判定，代码在 `control/net_peer.h`；
- 同一个 host 端点与会话运行时：`/agent` 的连接在 `HostEndpoint` 上，控制面直接调用同一个
  `HostEndpoint` / `AgentEndpoint` / `SessionRuntime`，不建连接，两边按 `(agentId, sessionId)`
  落到同一个会话运行时。

`/agent` 的 WS 路由装在控制面的 HTTP 服务上（`control/agent_ws.*`，由 `installControlRoutes`
一起安装）：读首帧 `WireHello`，做来源与密码检查，之后交给 `HostEndpoint::serveTransport`，
握手与协议版本由端点处理。一条连接只是端点上的连接，可以和本地 TUI 进程内连接同时关注
同一个会话。

区别：

- `/agent` 走 Wire 协议、给界面用，连接期间是一个客户端端点；
- 控制面走命令，一次请求一个结果，不持有长连接，事件流除外。

所有开 HTTP 的形态的 `/info` 与 `/active` 都在 `endpoints` 里列出 `/agent`。
`/agent` 的凭据规则：本机来源不校验；非本机来源先看 `server.agentServer.public`，再比控制面
密码（密码为空时非本机连接同样被拒）。控制面命令不受 `agentServer.public` 影响：远程调用
控制命令只看凭据。

## 10. 线程与生命周期

- 控制面在 host 的 io 线程上运行：HTTP 处理器、命令执行、事件分发都在那条线程，因此可以直接
  读写会话状态，不加锁；处理器里不能有阻塞调用，文件、DNS、外部 HTTP 一律异步。
- 启动顺序：建 host 或复用传入的 → 加载插件 → `agent->init()` → 挂根，`attachRoot` 之后端点
  收到根清单 → `ControlPlane::start()`，做监听 / 写端口 / 广播 / 订阅会话事件 → 通知界面就绪。
  启动早于 `init()` 会因为组件还没加载而拿不到模型与会话。
- 关闭顺序：控制面 `stop()`，停广播、停监听、退订会话事件 → 会话运行时停止 → 注销注册文件。
- 直接调用与 host 端点、会话运行时在同一条线程上执行，不加锁；等待中的直接调用在会话运行时停止
  时收到失败结果，走 `failAllLocalReplies` 与关闭 `turnWaiters_`，不会一直挂着。

## 11. 配置

| 键 | 默认 | 说明 |
|---|---|---|
| `server.host` | `0.0.0.0` | 监听地址；绑定回环时自动关闭 mDNS 广播 |
| `server.agentServer.public` | `false` | `/agent` 是否允许非本机连接（所有开 HTTP 的形态都读它），控制面命令不受它影响 |
| `server.agentServer.password` | 空 | 控制面命令与 `/agent` 的长期凭据，两者共用；空时启动随机生成一枚并写日志 |

固定参数写在 `agentxx/control/constants.h`，包括协议版本、mDNS 服务类型、路由、限流、超时。
它们不做成配置：可调空间很小，配错时表现像"功能坏了"。

## 12. 当前限制

- MCP 只有 POST `/mcp`，没有 SSE 通知通道；
- 深链接只认 `remote_safe` 命令，且要求本机已有 runtime，不会为了链接自己启动一个；
- 跨设备命令行只支持“本机已有 runtime 帮查设备”的方式；agentxx 不实现 musicxx / lumenxx 的
  `/control` 指令号，对方的玩法由它的 `/info` 与 `/help` 回答；
- musicxx / lumenxx 都已按同一份字段约定提供 `/info` 与 `/help`，lumenxx 还提供 `/cli`；
  老版本或没实现的应用上 `cli info` 报 404，退出码 7。
- 插件命令走 `agentxx.agent.control` 注册；没开 `mcp_tool` 的插件命令不单独出 MCP 工具，
  只能经通用入口 `agentxx_command` 调用，仍受安全级别限制。

## 13. 局域网互通约定：agentxx / musicxx / lumenxx

三方共享同一套发现与服务约定：三个免鉴权的说明接口，加一份要凭据的 `/cli` 命令入口。

| 接口 | 作用 | 内容 |
|---|---|---|
| `GET /active` | 发现协议的存活与设备信息 | `{code:2000,data:<设备信息>,tip:""}`；服务未开时 `data` 为空串 |
| `GET /info` | 本进程身份 | 扁平 JSON，键见下 |
| `GET /help` | 使用说明 | 纯文本；`?topic=<名字>` 给一节详情 |
| `GET/POST /cli` | 命令与工具 | 要凭据；JSON，见下 |

`/info` 的公共键，缺项也输出，值为空串或 0：

| 键 | 说明 |
|---|---|
| `app` | 应用名，与 mDNS TXT 的 `app` 一致 |
| `appType` | 0 未知 / 1 musicxx / 2 lumenxx / 3 agentxx |
| `version` | 应用版本 |
| `commit` | 构建提交号，拿不到时为空串 |
| `repo` / `docs` | 仓库与文档地址 |
| `protocol` | 该应用对外协议版本 |
| `process` | `{name, path, pid}`；`path` 是运行中可执行文件的绝对路径 |
| `device` | `{id, name, displayName, platform}` |
| `runtime` | `{id, mode, startedAtMs}`，没有这个概念的应用可省略 |
| `port` | 本机 HTTP 端口 |
| `endpoints` | 本进程实际提供的路径 |
| `help` | `/help` |

`/cli` 的公共约定，由有命令概念的应用提供：

| 方法 | 路径 | 内容 |
|---|---|---|
| GET | `/cli`、`/cli/list` | 自描述：应用、版本、协议版本、命令清单、可用请求体、错误码 |
| GET | `/cli/ping` | 存活与就绪 |
| POST | `/cli` | `{"cmd":"<名字>","args":{…}}` → `{ok,cmd,data}` 或 `{ok,cmd,error{code,message}}` |

`/cli/ping` 的公共键：`app` / `appVersion` / `pid` / `port` / `protocol` / `ready`，其中 agentxx
另写一个 `controlProtocol`。agentxx 与 lumenxx 把它们放在根上，musicxx 放在 `data` 里；
读的一侧两处都找，写的一侧不必因此改形状。

- 命令名由各自的自描述给出：agentxx 是命令表的名字，如 `session.list`；lumenxx 是工具名，
  如 `lumenxx_plugin_list`；参数看每条命令的 `inputSchema`；
- 自描述的键不完全相同：agentxx 写 `controlProtocol`，它是控制面协议版本；lumenxx 写 `protocol`，
  它是局域网服务版本；调用方按名字取自己认识的键，不认识的直接忽略；
- 本机回环来源免凭据，其它地址要密码或口令；与 `/mcp` 同一份凭据；
- 命令本身的失败在 HTTP 200 里用 `ok:false` 表达，4xx 只表示请求本身不对；
- agentxx 的 `/help?topic=http` 里有“HTTP /cli 接口”一段，包括自描述与错误码，
  `/help?topic=cli` 讲命令行程序；

约定：

- `/active` 属于发现协议，保持原有形状；agentxx 声明 `appType=3`、`app=agentxx`；
- `/info` 与 `/help` 不鉴权、只看 GET：先取身份与说明，再决定用什么凭据调哪个接口；
- 各家不翻译、不代理对方的指令：要控制对方就按对方 `/help` 与文档里的接口调；
- `endpoints` 写本进程真实有的路径，对方据此判断能不能调 `/cli`、`/mcp` 等。

设备表来自 mDNS 广播，30 秒查一次，7 分钟没有联系标为离线。存活探测是后台行为：
已判离线的设备不再探测；探测失败，例如对端关机、没开 HTTP 服务，只写调试日志，不进告警，
否则一张设备表会让日志每隔 30 秒响一次。30 分钟没有任何联系的设备从表里删掉，对端
重新广播时会再次出现。
