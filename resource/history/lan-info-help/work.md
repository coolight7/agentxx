# 实施记录

## 进度

- [x] 调查三处代码（agentxx 的 `/control` 兼容层与命令行、musicxx 的 `/help` 与 `/active`、
      lumenxx 的路由）
- [x] 写 `plan.md`
- [x] agentxx：删掉 musicxx 控制协议（入站 `/control`、`/connectEvent`；出站 `--app` 翻译；
      `peer_compat` 与对应测试）
- [x] agentxx：`/info`（`control/info.*`、构建期 commit、可执行文件路径）
- [x] agentxx：`/help` 改成分主题 + `?topic=`（`control/help_text.*`）
- [x] agentxx：`cli info` / `cli help`、`lan.info` / `lan.help`
- [x] agentxx：新测试模块 `control_info`；删 `control_peer`
- [x] 文档：`docs/zh-cn/design/control-plane.md` 的路由表、§4.4、§6.1、§12 与新增 §13
- [x] 构建与测试（`windows_debug_build.bat` 通过；`control_info` 62 项等，见第七节）
- [x] musicxx 加 `/info`（`lib/manager/cli/MusicxxApiInfo.dart` + 分发 + `/help` 一行）
- [x] lumenxx 加 `/info`（`lib/manager/LumenxxApiInfo.dart` + 分发）
- [ ] musicxx / lumenxx 真机运行验证（需要 Flutter 构建环境）

## 一、删除 musicxx 控制协议

| 文件 | 改动 |
|---|---|
| `agent/lib/include/agentxx/control/peer_compat.h`、`src/control/peer_compat.cpp` | 删除（5 条指令号映射与 `{code,tip,data}` 应答） |
| `agent/lib/src/control/control_routes.cpp` | 删 `/control` 与 `/connectEvent` 分支；允许路径表去掉两项 |
| `agent/lib/include/agentxx/control/constants.h` | 删 `kRouteControl`、`kRouteConnectEvent`，新增 `kRouteInfo` |
| `agent/client/src/control/cli_client.cpp` | 删 `isMusicApp` / `musicReply` / `callMusicControl`；`callCliCommand` 只走 `/cli` |
| `agent/client/src/control/cli_runner.cpp` | 删 `--app` 与音乐系 `ping` 分支；`ping` 改为 `/cli/ping` 404 后看 `/active` |
| `agent/test/core/test_control_peer.cpp`、`include/agentxx-test/core/test_control_peer.h` | 删除；`test.cpp` 去掉注册 |

`/active` 保留：它是发现协议里的设备信息与存活检查，不属于"控制"。

## 二、`/info`

新增 `control/info.h` + `control/info.cpp`：

- `InfoInputs` 是纯数据，测试直接构造；
- `buildInfoJson` 输出扁平 JSON：`app` / `appType` / `version` / `commit` / `repo` / `protocol` /
  `process{name,path,pid}` / `device{id,name,displayName,platform}` /
  `runtime{id,mode,startedAtMs}` / `port` / `endpoints` / `help` / `docs`；
- `makeInfoInputs(identity, port, exePath, mode)`：版本、设备、runtime 来自身份，`server` 形态的
  `endpoints` 多一个 `/agent`；
- `executableName()` 取路径最后一段（同时认 `/` 与 `\`）。

可执行文件路径复用 `control::currentExecutablePath()`。构建期 commit：

- `agent/CMakeLists.txt` 在版本号之后用 `git rev-parse --short HEAD` 写
  `AGENTXX_GIT_COMMIT`（没有 git / 没有 `.git` 时为空串）；
- `agent/lib/include/agentxx/version.h` 新增 `AGENTXX_GIT_COMMIT` 兜底与 `kGitCommit`。

## 三、`/help`

新增 `control/help_text.h` + `control/help_text.cpp`：

| 入口 | 内容 |
|---|---|
| `helpOverview` | 应用/版本/commit、runtime 与端口、可执行文件、文档地址、主题目录 |
| `helpTopic(..., "http")` | 公开与要凭据的路径、四种凭据写法、三种请求体、答复信封、错误码、事件流参数、`/info` 字段 |
| `helpTopic(..., "cli")` | 子命令、选项、退出码、目标解析顺序 |
| `helpTopic(..., "mcp")` | 四个方法、通用入口、工具命名与暴露规则、当前工具清单（按命令表生成） |
| `helpTopic(..., "deeplink")` | 六种链接形式与选目标规则 |
| `helpTopic(..., "commands")` | 命令表逐条（名字、安全级别、说明），条数与注册表一致 |
| `helpTopic(..., "all")` | 以上全部 |

HTTP 行为：`GET /help` 给目录，`?topic=` 给详情，未知主题回 404 并列出可用主题，非 GET 回 405。

## 四、命令与命令行

| 位置 | 改动 |
|---|---|
| `commands_app.cpp` | 新增 `lan.info`（`target`、`password?`）与 `lan.help`（`target`、`topic?`、`password?`），都叫 `remote_safe`；`/info` 404 时 `lan.info` 回退 `/active` 并标记 `fallback` |
| `cli_client.*` | 新增 `peerInfo` / `peerHelp`；`CliReply` 加 `rawBody`（纯文本端点用）；`peerActive` 不再依赖 music 映射 |
| `cli_runner.cpp` | `info` 改为取对方 `/info`；新增 `help [topic]`（带 `--target` 问对端，不带打印本机用法）；`prepareTarget` 增加"是否必须带凭据"，`info`/`help` 不要求 |

## 五、测试

新增 `agent/test/core/test_control_info.cpp`（注册为 `control_info`）：

- `executableName` 四种路径形态；
- `/info` 固定字段、`process.name` 与路径的关系、空 commit 仍在、`repo`/`docs` 是绝对地址；
- `makeInfoInputs` 的形态差异（`server` 有 `/agent`，`tui` 没有）；
- `/help` 目录、每个主题非空、未知主题为空、`all` 含全部小节；
- `commands` 主题含命令表里的每条；`mcp` 主题只列能经 MCP 调用的命令；没有命令表时不崩。

## 六、musicxx / lumenxx 的 `/info`

两边各新增一个只读文件与一处分发，字段与 agentxx 相同：

| 仓库 | 新增 | 分发位置 |
|---|---|---|
| musicxx | `lib/manager/cli/MusicxxApiInfo.dart`（`appType=1`，版本取 `SettingStore.versionStr`，设备信息取 `LanSelfInfo_c.current()`） | `lib/manager/NetServerExt.dart`，紧跟 `/help` 之后（免鉴权、不看局域网开关） |
| lumenxx | `lib/manager/LumenxxApiInfo.dart`（`appType=2`，同上取版本与设备信息） | `lib/manager/NetServerExt.dart`，`switch (reqPath)` 之前 |

- 两边的 `endpoints` 各写自己真实有的路径（musicxx 列到 `/getSrc` / `/parseSrc`，lumenxx 目前只有
  `/active` / `/info` / `/mcp`）；
- 只有 GET，非 GET 回 405 + `Allow: GET`；响应带 `no-store`；
- `dart analyze` 对四个文件均报 `No issues found`。

## 七、验证

构建：`agent/script/windows_debug_build.bat` 通过；构建日志里打印 `[agentxx] Git Commit: 'c638257d'`，
`/info` 的 `commit` 字段就是这个值。

| 模块 | 结果 |
|---|---|
| `boundaries` | 22 |
| `control_info`（新） | 62 |
| `control_mcp` | 51 |
| `control_identity` | 59 |
| `control_uri` | 80 |
| `config_keys` | 223（比上次少 6：另一个任务删了配置键） |
| `remote_agent` | 602 |
| `ffi_c_api` / `wire_roundtrip` / 六个回退模块 | 552 / 286 / 601 |

真实运行（`agentxx server --host 127.0.0.1 --port 7814` 等）：

| 项 | 结果 |
|---|---|
| `GET /info` | `commit=c638257d`、`process.path` 是当前 exe、`endpoints` 含 `/agent`（server 形态） |
| `GET /help` | 目录列出 5 个主题，命令表 45 条 |
| `GET /help?topic=cli` | 子命令与退出码 |
| `GET /help?topic=nope` | 404 + `可用主题: http, cli, mcp, deeplink, commands, all` |
| `POST /control` | 404（已删除） |
| `GET /active` | 仍是 `{code:2000,data:{...},tip:""}` |
| `cli info --target 127.0.0.1:7816` | exe / device / runtime / port / repo / docs / routes |
| `cli help cli --target 127.0.0.1:7816` | 打出对端的 `/help?topic=cli` |
| `cli ping --target 127.0.0.1:7816` | 不需密码（回环与本机网卡地址算本机） |
| `cli call lan.info --args '{"target":"127.0.0.1:7817"}'` | `{target, source:"info", info:{...}}` |
| `POST /mcp tools/list` | 30 个工具，含 `agentxx_lan_info` / `agentxx_lan_help` |
| `cli info` 对一个没有 `/info` 的对端（`python -m http.server`） | 退出码 7，提示“对端没有 /info；可能是不带这个接口的旧版本” |
| `lan.info` 指向同一个假对端 | 退出码 4，`目标返回 HTTP 404`（`/info` 与 `/active` 都没有） |

musicxx / lumenxx：四个 Dart 文件 `dart analyze` 均 `No issues found`；没跑真机（需要 Flutter
构建环境与两个 app 的运行时）。

## 八、遗留事项

- musicxx / lumenxx 的 `/info` 只做了静态检查，没有真实跑起来对过 HTTP 响应；
- 两边的 `/help` 没有改成 agentxx 那种分主题形式（用户只要求 `/info`）；
- musicxx 的协议文档 `docs/shareAndControl.md` 还没补 `/info` 一节（如需与代码同仓文档同步，
  在那边另改）。
