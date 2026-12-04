# 实施记录

## 进度

- [x] 调查 agentxx 的 `/cli`、`/help` 与 lumenxx 的 `/info`、`/mcp`
- [x] 写 `index.md` 与 `plan.md`
- [x] agentxx：`/cli` 与 `/cli/list` 共用一份自描述（`control/cli_description.*`）
- [x] agentxx：`/help` 拆成 6 个主题（`http` / `info` / `cli` / `mcp` / `deeplink` / `commands`），`http` 里带“HTTP /cli 接口”一节
- [x] agentxx：命令行用法文本与 `lan.help` 的参数说明同步主题名
- [x] agentxx：`control_info` 补断言
- [x] 构建与测试（见第六节）
- [x] lumenxx：`/cli`（`LumenxxCliRoute.dart`）与 `/help`（`LumenxxApiHelp.dart`）
- [x] lumenxx：`NetServerExt.onRequest` 分发与 `/info` 的 `endpoints`
- [x] 文档：`docs/zh-cn/design/control-plane.md` 的 §4.1、§4.4、§12、§13
- [x] musicxx：`/help` 增加 `?topic=` 分段（`MusicxxApiHelp.dart` + 分发 + 测试 + 架构文档）
- [ ] lumenxx 真机运行验证（需要 Flutter 构建环境与运行中的应用）

## 一、agentxx：`/cli` 自描述

新增 `agent/lib/include/agentxx/control/cli_description.h` + `agent/lib/src/control/cli_description.cpp`：

- `CliDescriptionInputs{app, appVersion, runtimeId, controlProtocol, ready, port}`，测试直接构造；
- `buildCliDescription(inputs, registry)` 输出：`ok` / `app` / `appVersion` / `runtimeId` /
  `controlProtocol` / `ready` / `port` / `commandCount` / `commands` / `help` / `endpoints` /
  `requests` / `errorCodes`；
- `endpoints` 写 `ping` / `list` / `stream` / `mcp` / `info` / `help` 六个路径；
- `requests` 给三种请求体各一个最小可用的形状，`errorCodes` 来自 `CommandError` 的常量。

`agent/lib/src/control/control_routes.cpp`：

| 位置 | 改动 |
|---|---|
| 匿名命名空间 | 新增 `makeCliDescriptionInputs(identity, port, ready)`，`ready` 取 `started_` |
| `/cli/list` 分支 | 改用 `buildCliDescription`，删掉手写的 4 个字段 |
| `/cli` 分支 | `GET` 不带 `uri` / `argv` 时回自描述（原来是 400 `empty_request`） |

两个路径现在是同一份实现，不会再出现“`/cli/list` 有、`GET /cli` 没有”的差别。

## 二、agentxx：`/help` 分段

`agent/lib/src/control/help_text.cpp` 的主题由 5 个变 7 个：

| 主题 | 内容 |
|---|---|
| `http` | 公开与要凭据的路径、凭据写法、限流、状态码、事件流，以及“HTTP /cli 接口”一节（三种请求体、答复信封与 `error.field`、11 个错误码、自描述的样子、curl 例子） |
| `info` | `/active` 的 `{code,data,tip}` 形状与 `/info` 的字段说明 |
| `cli` | `agentxx cli` 的子命令、选项、退出码与选目标顺序，末尾指向 `topic=http` 里那一节 |
| `mcp` / `deeplink` / `commands` | 与原来一致 |

- `helpOverview` 列出 6 个主题，并单独给 `info` 与 `cli` 两行说明（机器可读版在哪）；
- `http` 一节由 `appendCliHttp` 拼出 `/cli` 接口那一段，`cli` 一节不重复接口细节，只指向它；
- `/info` 字段从 `http` 移到 `info`，避免一节里挤三件事。

## 三、agentxx：命令行与命令表说明

| 文件 | 改动 |
|---|---|
| `agent/client/src/control/cli_runner.cpp` | 用法文本的 `help [topic]` 改成两行，列出 7 个主题 |
| `agent/lib/src/control/commands_app.cpp` | `lan.help` 的 `topic` 参数说明补 `info` |

## 四、agentxx：测试

`agent/test/core/test_control_info.cpp`（注册名 `control_info`）：

- 主题数 5 → 6，`overview` 含 `cli` 与指向 `topic=http` 的提示；
- `http` 段含 `/cli/ping`、“HTTP /cli 接口”、`unknown_cmd` 与指向 `cli` 的提示；
- `cli` 段含 `agentxx cli`、`退出码` 与指向 `http` 的提示；
- `info` 段含 `/active` 与 `endpoints`；
- 新增 `/cli` 自描述断言：固定字段、`commandCount` 与命令条数、`endpoints` 六个键、
  `requests` 三条、`errorCodes` 至少 10 个、空命令表时结构仍在。

断言数从 62 增到 98。

## 五、lumenxx：`/cli` 与 `/help`

新增 `lib/manager/LumenxxCliRoute.dart`：

- `isRoutePath` 认 `/cli`、`/cli/list`、`/cli/ping`（大小写与末尾斜杠容错）；
- `describe(registry)`：应用、版本、`protocol`、端口、设备、`commandCount`、`commands`
  （每条带 `name` / `title` / `description` / `danger` / `inputSchema` / `timeoutSec`）、
  `endpoints`、`requests`；
- `ping(registry)`：`ready` / `pid` / 端口 / 设备 / 工具条数；
- `handle(...)`：`GET /cli|/cli/list` 给自描述，`GET /cli/ping` 给存活，`POST /cli` 执行一个工具；
- `writeTo(request, registry)`：读 POST 体、解析 JSON、写回并关闭响应；
- 执行走 `registry.call(cmd, args, skipAuth: true)`：连接本身已过口令，不再叠界面确认（与 `/mcp` 相同）；
- 名字不存在时回 200 + `ok:false` + `code=unknown_cmd`；请求体或 `args` 不对回 400。

新增 `lib/manager/LumenxxApiHelp.dart`：

- 主题 `http` / `info` / `cli` / `mcp`，`?topic=` 给一节，`all` 给全部；
- 未知主题 404 并列出可用主题，非 GET 回 405 + `Allow: GET`；
- 目录页写清哪些接口要口令、主题列表，并指出“命令清单以 `GET /cli` 为准”。

`lib/manager/NetServerExt.dart`：`/info` 之后加两处分发——`/help` 免鉴权，
`/cli` 先过 `mcpCheckAuth`（与 `/mcp` 同一份口令规则），再交给 `LumenxxCliRoute_c.writeTo`。

`lib/manager/LumenxxApiInfo.dart`：`endpoints` 补 `/help`、`/cli`、`/cli/ping`、`/cli/list`。

## 五之二、musicxx：`/help` 分段

`lib/manager/cli/MusicxxApiHelp.dart` 从“单页四段”改成目录 + 分节：

| 主题 | 内容 |
|---|---|
| `http` | 地址、四种密令写法、`/auth/token`、路由总表、状态码 |
| `cli` | `GET /cli` 自描述、`/cli/ping`、三种请求体、答复形状与 curl 例子 |
| `mcp` | 四条方法、`mcp-session-id`、工具名与命令 id 的关系 |
| `endpoints` | 其它接口：`/active`、`/info`、`/control`、`/connectEvent`、`/getSrc`、`/share/<id>` 等 |

- `text({port})` 变成目录页（地址、公开接口、要密令的接口、主题列表）；
- 新增 `topicText(topic, {port})`、`allText({port})`、`topics`、`isTopic`；
- `respond({method, topic, port})`：不带 `topic` 给目录，`all` 给全部，不认识的 404（新增 `statusNotFound`），
  非 GET 仍是 405 + `Allow: GET`；
- `NetServerExt._onRequest_help` 把 `request.uri.queryParameters["topic"]` 传进去；
- 测试：`test/modules/cli_endpoint_test.dart` 的 `/help` 组按主题拆成 8 个用例，
  `test/modules/api_help_http_test.dart` 改成走真实 HTTP 的目录页、`?topic=cli`、未知主题 404、POST 405；
- 文档：`docs/architecture/10-network-lan.md` 的路由表与 `/help` 说明补上 `?topic=`。

## 六、验证

构建：`agent/script/windows_debug_build.bat` 通过（exit 0）。

| 模块 | 结果 |
|---|---|
| `control_info` | 98（原 62） |
| `control_mcp` | 51 |
| `boundaries` | 22（首次跑抓到一处用词：`承载`，已改写） |
| `remote_agent` / `ffi_c_api` / `wire_roundtrip` | 602 / 552 / 286，全过（共 1440） |

真实运行（`agentxx server --host 127.0.0.1 --port 7831/7834`）：

| 项 | 结果 |
|---|---|
| `GET /cli` | `app=agentxx`、`proto=1`、`ready=true`、`commandCount=45`、11 个错误码、`endpoints` 六项 |
| `GET /cli` 与 `/cli/list` | `ConvertTo-Json` 逐字段相同 |
| `GET /cli/ping` | `ready=true`，带 `runtimeId` |
| `GET /help` | 列出 6 个主题，带指向 `topic=http` 的提示 |
| `GET /help?topic=http` | 含“HTTP /cli 接口”、`/cli/ping`、`unknown_cmd`，并指向 `topic=cli` |
| `GET /help?topic=cli` | 含 `agentxx cli`、退出码，并指向 `topic=http` |
| `GET /help?topic=all` | 6 个小节 |
| `GET /help?topic=cmdline` | 404（该主题已并回 `cli`） |
| `GET /help?topic=info` | 含 `/active` 与 `endpoints` |
| `GET /help?topic=nope` | 404 |
| `POST /cli {"cmd":"app.ping"}` | `ok=true` |
| `GET /cli?argv=[…]` | `ok=true` |
| `GET /cli?uri=agentxx://call/?cmd=app.ping` | `ok=true` |
| `agentxx cli commands --target …` | 读到 45 条 |
| `agentxx cli help cli --target …` | 打出命令行那一节（标题 `agentxx cli`） |
| `agentxx cli ping --target 127.0.0.1:7842` | `agentxx 2026.1011.0 pid=… 端口=7842 协议=1 就绪=是` |
| `agentxx cli ping` 对没有 `/cli/ping` 的对端 | 退出码 7，提示对端没有 `/cli/ping`，未请求 `/active` |
| `agentxx cli call lan.info` 对没有 `/info` 的对端 | `code=unsupported`，退出码 7 |
| 返回体大小 | `GET /cli` 与 `/cli/list` 各 14959 字节（45 条命令）；`/cli/ping` 309 字节；`/help` 1029 字节；`/help?topic=all` 11547 字节 |

lumenxx：`dart analyze` 对 `LumenxxCliRoute.dart`、`LumenxxApiHelp.dart`、`NetServerExt.dart`、
`LumenxxApiInfo.dart` 报 `No issues found!`（第一次跑提示 `LumenxxApiHelp.dart` 有一个没用的
import，已删）。

musicxx：

| 项 | 结果 |
|---|---|
| `dart analyze`（`MusicxxApiHelp.dart`、`NetServerExt.dart`、两个测试文件） | 无 error / warning（只剩测试文件里 6 条早就有的 `unnecessary_string_interpolations` 提示） |
| `flutter test test/modules/api_help_http_test.dart` | 1 个用例通过（目录页、`?topic=cli`、未知主题 404、POST 405） |
| `flutter test test/modules/cli_endpoint_test.dart` | 50 个用例全过（其中 `/help` 组 8 个）；与 HTTP 测试一起跑时共 51 个 |

## 七、`/cli` 接口与说明文本的收尾

### 7.1 `/cli/ping` 只用通用接口

| 位置 | 改动 |
|---|---|
| `cli_runner.cpp` `commandPing` | 只取 `/cli/ping`；404 时退出码 7 并提示对端不支持，不再退到 `/active` |
| 同文件 `pingValue` / `pingText` | 字段在根上或 `data` 里都找（agentxx、lumenxx 在根上，musicxx 在 `data` 里），不为某一家写分支 |
| `cli_client.{h,cpp}` | 删 `peerActive` 与 `activeReply`：命令行不再需要请求 `/active` |
| `commands_app.cpp` `cmdLanInfo` | 去掉 `/info` 失败后退到 `/active`：404 直接回 `unsupported` |
| `control_routes.cpp` `/cli/ping` | 补 `app` 与 `port`，与另外两家同名同位置 |
| musicxx `MusicxxCliRoute.dart` | `/cli/ping` 与 `/cli` 自描述补 `app`，自描述补 `port` |

`/active` 只保留在它本来该在的地方：服务端的发现协议应答与 `discovery.cpp` 的设备信息刷新。

### 7.2 说明文本改写

三家的 `/help` 文本重写：去掉口语化括号补充、鼓励式句子与示例中的“复制出去就能用”一类说明，
改为列条目、写字段与规则；保留测试用到的锚点（`HTTP /cli 接口`、`topic=cli`、
`GET  /cli`、`mcp-session-id`、`503` 等）。涉及 `help_text.cpp`、`LumenxxApiHelp.dart`、
`MusicxxApiHelp.dart`。

## 八、六个出口的一致性检查

### 8.1 结论

六个出口的处理函数只有一份（`CommandSpec::handler`），都经 `ControlPlane::runCommand`：

| 出口 | 入口 | 归一与投递 |
|---|---|---|
| HTTP | `POST /cli`、`GET /cli?uri=` / `?argv=` | `normalizeCommandRequest` → `runCommandEnvelope` |
| 命令行 | `agentxx cli <子命令>` / `call` / `open` | 走 `POST /cli` |
| MCP | `POST /mcp` 的 `tools/call` | 工具名即命令名，参数直给 |
| FFI | `cli.exec` / `agentxx_ffi_cli_exec` | 命令名 + 参数 |
| 插件 | `agentxx.agent.control` 的 `call_command` | `normalizeCommandRequest` |
| 深链接 | `agentxx://` → `/cli {"uri"}` | `normalizeCommandRequest` + `deeplink` 标记 |

### 8.2 这一轮补的

| 改动 | 原因 |
|---|---|
| 新增 `control/request.{h,cpp}` | `cmd` / `argv` / `uri` 三种写法的解析原来在 HTTP 与插件接口各写一份 |
| HTTP `/cli` 与插件 `call_command` 改用它 | 参数规则（如 `args` 不是对象）只有一处定义 |
| 插件 `uri` 形态置 `call.deeplink = true` | 原来插件走链接形态可以调 `local` 命令，与“链接触发只放行 remote_safe”不一致 |
| HTTP `/cli/ping` 改跑 `app.ping` | 原来两处各写一份身份与就绪字段 |
| `identityJson` 补 `app` 与 `port` | `app.info`、`app.ping`、`/cli/ping` 共用一份字段 |
| FFI `cli.exec` 改调 `runCommandEnvelope` | 信封与耗时统计原来另写一份 |
| 删掉未使用的 `runPluginCommand`，嵌套深度检查移进 `runCommand` | 只有定义没有调用方；检查应该在唯一入口 |
| `control_plane.h` 把 `runCommandEnvelope` 移到公开区 | FFI 与插件接口要用同一个信封生成函数 |

### 8.3 没有改的地方

- `/active`、`/info`、`/help`、`/auth/token`、`/cli/stream`、`/agent` 不是命令：前三个是发现协议与说明
  文本，`/auth/token` 是凭据签发，`/cli/stream` 是 SSE，`/agent` 是另一套 wire 协议；
- `GET /cli` / `/cli/list` 的 `commands` 与 `app.commands` 都取 `CommandRegistry::describeAll()`，
  同一份数据，不再多包一层调用；
- 行为变化：插件 `call_command` 的 `uri` 形态现在按深链接处理（`remote_safe` 限制）；
  `cmd` 不是字符串、`args` 不是对象、`argv` 不是数组、`uri` 不是字符串都回 `invalid_args`，
  不再静默按空参数执行。

### 8.4 验证

构建 `windows_debug_build.bat` 通过；`boundaries` 22（首次抓到 2 处用词，已改写）、
`control_info` 98、`control_mcp` 51；`ffi_c_api` 552、`remote_agent` 602、`wire_roundtrip` 286
共 1440 项全过。

真机（端口 7850）：

| 项 | 结果 |
|---|---|
| `GET /cli/ping` | 键为 `app.ping` 的数据 + `ok`（`app`、`runtimeId`、`ready`、`port`、`lan` 等） |
| `POST /cli {"cmd":"app.ping"}` | 与 `GET /cli/ping` 除 `ok` 外逐字段相同 |
| `POST /cli {"argv":[…]}`、`GET /cli?uri=agentxx://call/?cmd=app.ping` | `ok=true`，`cmd=app.ping` |
| `POST /cli {"cmd":"app.ping","args":"oops"}` | 200 + `invalid_args`（“参数 args 需要是对象”） |
| `POST /cli {"cmd":123}` | 200 + `invalid_args`（“参数 cmd 需要是字符串”） |
| `agentxx cli ping` | 仍打出 `agentxx 2026.1011.0 pid=… 端口=7850 协议=1 就绪=是` |

## 九、与计划的差异

- 原计划把 `cli` 主题让给 HTTP 接口、命令行内容改名 `cmdline`；实现后按“`topic=cli` 仍讲命令行、
  HTTP `/cli` 的细节放在 `http` 里”重排，主题回到 6 个（`cmdline` 取消）；随之改了测试、
  用法文本与文档。
- 原计划不改 musicxx；后来要求把它的 `/help` 也做成 `?topic=` 分段，因此多改了
  `MusicxxApiHelp.dart`、`NetServerExt.dart`、两个测试文件与 `docs/architecture/10-network-lan.md`。
- `helpOverview` 里两行机器可读入口加上了 `GET ` 前缀，避免与主题名 `cli` 混淆。

## 十、遗留事项

- lumenxx 的 `/cli` 与 `/help` 只做了静态检查，没有真实跑起来对过 HTTP 响应；
- lumenxx 的工具名不带 `cli` 前缀，与 agentxx 的命令名不是同一套词汇，调用方要先读自描述；
- musicxx 的 `/mcp` 主题里没把 40 个工具逐个列出来（自描述在 `GET /cli`）；
- 跑 `flutter test` 会让 `flutter pub get` 把 `pubspec.lock` 里的 pub 源改成本机镜像地址，
  验证后已用 `git checkout -- pubspec.lock` 还原。
