# 计划

## 一、现状调查

### 1.1 agentxx 的 `/cli`

| 位置 | 现状 |
|---|---|
| `agent/lib/src/control/control_routes.cpp` `ControlPlane::handleFallback` | `/info`、`/help` 在鉴权之前处理；`/cli`、`/cli/ping`、`/cli/list`、`/auth/token`、`/mcp` 先过 `auth_.authorize` 与 `allowRateLimited`，再按路径分派 |
| 同文件 `/cli/list` 分支（约 357 行） | 只有 GET；回 `{ok, runtimeId, controlProtocol, commands}`，`commands` 取 `CommandRegistry::describeAll()` |
| 同文件 `/cli` 分支（约 445 行） | GET 只认 `?uri=` 与 `?argv=`，两者都没有时回 400 `empty_request`；POST 认 `{"cmd","args"}` / `{"argv":[…]}` / `{"uri":…}`，最后走 `runCommandEnvelope` |
| `agent/lib/include/agentxx/control/command.h` `CommandSpec` | `describe()` 给单条命令的自描述；`CommandError` 列了 11 个错误码 |
| `agent/lib/include/agentxx/control/command_registry.h` | `describeAll()`、`names()`、`size()`、`find()` |
| `agent/client/src/control/cli_runner.cpp` `printUsage` | 用法文本里写着 `topic: http/cli/mcp/deeplink/commands/all` |
| `agent/client/src/control/cli_client.cpp` | `callCliCommand` 打 `POST /cli`；`/cli/list` 由 `cli commands` 与 `mcp_stdio` 读 |

### 1.2 agentxx 的 `/help`

| 位置 | 现状 |
|---|---|
| `agent/lib/include/agentxx/control/help_text.h` | `HelpInputs{InfoInputs info, const CommandRegistry* commands}`；`helpTopics()` / `isHelpTopic` / `helpOverview` / `helpTopic` |
| `agent/lib/src/control/help_text.cpp` `helpTopics` | 5 个主题：`http` / `cli` / `mcp` / `deeplink` / `commands` |
| 同文件 `helpTopic` 的 `http` 段 | 讲路由、凭据写法、三种请求体、答复信封、错误码、事件流参数、`/info` 字段（内容偏多） |
| 同文件 `helpTopic` 的 `cli` 段 | 讲 `agentxx cli` 子命令、选项、退出码 |
| `agent/test/core/test_control_info.cpp` | 断言主题数为 5；逐主题非空；`all` 含全部主题名 |

### 1.3 lumenxx

| 位置 | 现状 |
|---|---|
| `lib/manager/NetServerExt.dart` `onRequest` | 先认 `/mcp`（含 OPTIONS 与 `mcpCheckAuth`），再认 `/info`（`LumenxxApiInfo_c`），最后 `switch` 只有 `/active` |
| 同文件 `mcpCheckAuth` | 回环免口令；远程按 `LumenxxMcpEndpoint_c` 的口令校验，失败自己写 401 并关响应 |
| 同文件 `createMCPServer` | 注册 `funasr` 工具与 `registerLumenxxToolsToMcp(server, sharedLumenxxToolRegistry(...))` |
| `lib/agentxx/tools/LumenxxToolRegistry.dart` | `LumenxxToolRegistry_c`：`availableTools` / `find` / `call(name, args, skipAuth:)`，结果 `LumenxxToolResult_c{ok,data,code,message,hint}` |
| `lib/agentxx/tools/LumenxxMcpBridge.dart` | `registerLumenxxToolsToMcp` 用 `skipAuth: true`：连接本身已有口令鉴权 |
| `lib/manager/LumenxxApiInfo.dart` | `/info` 的字段与 `endpoints` 清单（现在只有 `/active` `/info` `/mcp`） |

## 二、实施步骤

### 2.1 agentxx：`/cli` 自描述

1. 新增 `agent/lib/include/agentxx/control/cli_description.h` + `agent/lib/src/control/cli_description.cpp`：
   `CliDescriptionInputs{app, appVersion, runtimeId, controlProtocol, ready, port}`；
   `buildCliDescription(inputs, registry)` 输出 `ok` / `app` / `appVersion` / `runtimeId` /
   `controlProtocol` / `ready` / `port` / `commandCount` / `commands` / `endpoints` /
   `help` / `requests` / `errorCodes`。错误码从 `CommandError` 的常量列表生成。
2. `control_routes.cpp`：新增私有函数 `makeCliDescription(identity, port, ready, commands)`；
   `/cli/list` 与裸 `GET /cli` 都调它。`/cli` 分支里 GET 无参数时先回自描述（不再 400）。

### 2.2 agentxx：`/help` 分段

1. `help_text.cpp` 的 `helpTopics()` 改成 `http` / `info` / `cli` / `cmdline` / `mcp` /
   `deeplink` / `commands`。
2. `http` 段只留路由表、凭据写法、限流、状态码、事件流参数；请求体与答复移到 `cli` 段，
   `/active` 与 `/info` 的字段移到 `info` 段。
3. `cli` 段讲 HTTP `/cli`：五个路径、三种请求体、答复信封、错误码、自描述的样子、curl 例子。
4. 原 `cli` 段内容改名 `cmdline`，末尾加一句“HTTP 侧见 topic=cli”。
5. `helpOverview` 列出 7 个主题与一句话说明，并指出 `/info`、`/cli` 是机器可读版。
6. `help_text.h` 的主题列表注释同步。

### 2.3 agentxx：命令行与测试

1. `cli_runner.cpp` 的 `printUsage` 与实际用法文本里 topic 清单改为 7 个主题。
2. `test_control_info.cpp`：主题数改 7；`overview` 含 `cmdline`；`cli` 段含 `/cli/ping` 与
   `unknown_cmd`；`cmdline` 段含 `agentxx cli` 与 `退出码`；新增 `buildCliDescription` 断言
   （字段、命令条数、`endpoints` 键、`requests` 3 条、`errorCodes` 非空）。

### 2.4 lumenxx：`/cli` 与 `/help`

1. 新增 `lib/manager/LumenxxCliRoute.dart`：
   - `isRoutePath` 认 `/cli`、`/cli/list`、`/cli/ping`；
   - `describe(registry)`、`ping()`、`handle(...)`、`writeTo(request, registry)`；
   - POST 体 `{"cmd","args"}`，`args` 不是对象回 400；命令失败回 200 + `ok:false`；
   - 执行走 `registry.call(cmd, args, skipAuth: true)`（与 `/mcp` 一致）。
2. 新增 `lib/manager/LumenxxApiHelp.dart`：纯文本说明，主题 `http` / `info` / `cli` / `mcp`，
   `?topic=` 给一节，未知主题 404，非 GET 405。
3. `NetServerExt.onRequest`：在 `/info` 之后加 `/help`（免鉴权）与 `/cli`（`mcpCheckAuth`）两处分发。
4. `LumenxxApiInfo.dart` 的 `endpoints` 补 `/help`、`/cli`、`/cli/ping`、`/cli/list`。

### 2.5 文档与记录

1. `docs/zh-cn/design/control-plane.md`：§4.1 路由表补 `GET /cli`；§4.4 主题列表改成 7 个并说明
   各自内容；§13 增加 `/cli` 的互通约定与 lumenxx 的现状。
2. `resource/history/lan-cli-help/work.md`：边做边记。

## 三、验证计划

- 构建：`agent/script/windows_debug_build.bat`。
- 测试：`agentxx_test --log-level warn control_info control_mcp boundaries`。
- 真机：起一个 `agentxx server`，检查 `GET /cli`、`GET /cli/list`、`GET /cli/ping`、
  `GET /help`、`GET /help?topic=cli|cmdline|info`、未知主题 404、`POST /cli` 仍能执行命令、
  `agentxx cli commands` 与 `agentxx mcp` 仍能读到命令表。
- lumenxx：`dart analyze` 四个文件。
