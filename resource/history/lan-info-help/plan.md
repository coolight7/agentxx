# 计划

## 1. 现状（代码位置）

| 位置 | 现状 |
|---|---|
| `agent/lib/src/control/peer_compat.cpp` | musicxx / lumenxx 的 5 条指令号映射，`/control` 应答用 `{code,tip,data}` |
| `agent/lib/src/control/control_routes.cpp` | `POST /control` 执行映射后的命令；`/connectEvent` 回 4024；`GET /help` 是固定长文本 |
| `agent/lib/src/control/constants.h` | `kRouteControl` / `kRouteConnectEvent`；没有 `/info` |
| `agent/client/src/control/cli_client.cpp` | `isMusicApp` / `musicReply` / `callMusicControl`，把 `cli call` 转成对方 `/control` |
| `agent/client/src/control/cli_runner.cpp` | `--app` 设置 `appType`，影响 `ping` 与"远程要凭据"的判断 |
| `agent/test/core/test_control_peer.cpp` | 30 项覆盖映射与应答 |
| `agent/lib/include/agentxx/control/uri_scheme.h` | 已有 `currentExecutablePath()`，`/info` 直接复用 |
| `agent/CMakeLists.txt` | 已从 `agent/VERSION` 取版本；没有 git commit |
| musicxx `lib/manager/NetServerExt.dart` + `lib/manager/cli/MusicxxApiHelp.dart` | 有 `/help`、`/active`，没有 `/info` |
| lumenxx `lib/manager/NetServerExt.dart` + `lib/share/manager/NetServer.dart` | 有 `/active`，没有 `/help`、`/info` |

## 2. agentxx 改动

### 2.1 删除 musicxx 控制协议

- 删 `control/peer_compat.h`、`control/peer_compat.cpp`。
- `control_routes.cpp`：删 `/control` 与 `/connectEvent` 两个分支与 `peer_compat` 引入。
- `constants.h`：删 `kRouteControl`、`kRouteConnectEvent`。
- `cli_client.*`：删 `isMusicApp` / `musicReply` / `callMusicControl`，`callCliCommand` 只走 `/cli`。
- `cli_runner.cpp`：删 `--app` 与音乐系 `ping` 分支（`ping` 先 `/cli/ping`，404 再看 `/active`）；
  非本机目标的凭据要求改成"命令类子命令要凭据，`info` / `help` / `ping` 不要"。
- 删 `test/core/test_control_peer.cpp` 与 `test.cpp` 的注册。

### 2.2 `/info`

新增 `agent/lib/include/agentxx/control/info.h` + `src/control/info.cpp`：

```cpp
struct ProcessInfo {
    std::string app;          // agentxx
    int         appType = 3;
    std::string version;      // AGENTXX_VERSION_STRING
    std::string commit;       // AGENTXX_GIT_COMMIT (没有 .git 时为空)
    std::string repo;         // https://github.com/coolight7/agentxx
    int         protocol = 1;
    std::string exePath;      // currentExecutablePath()
    std::string exeName;      // 文件名部分
    int32_t     pid = 0;
    std::string deviceId;
    std::string deviceName;   // 主机名
    std::string displayName;  // identity.displayName
    std::string platform;
    std::string runtimeId;
    std::string mode;
    int64_t     startedAtMs = 0;
    uint16_t    port = 0;
};
utilxx_base::Json buildInfoJson(const ProcessInfo& info);
```

返回形状（扁平，三家通用）：

```json
{
  "app": "agentxx", "appType": 3, "version": "2026.1011.0", "commit": "2fd514a5",
  "repo": "https://github.com/coolight7/agentxx", "protocol": 1,
  "process": {"name": "agentxx.exe", "path": "D:/…/agentxx.exe", "pid": 1234},
  "device": {"id": "…", "name": "HOST", "displayName": "HOST", "platform": "windows"},
  "runtime": {"id": "ax-…", "mode": "server", "startedAtMs": 1796308339595},
  "port": 7811,
  "endpoints": ["/active", "/info", "/help", "/cli", "/cli/ping", "/cli/list", "/cli/stream", "/mcp"],
  "docs": "https://github.com/coolight7/agentxx/blob/main/docs/zh-cn/design/control-plane.md"
}
```

`constants.h` 增加 `kRepoUrl`、`kDocsUrl`；`control_routes.cpp` 增加 `GET /info`（免鉴权、只认 GET）。

### 2.3 `/help`

新增 `control/help_text.h` + `.cpp`：

- `helpOverview(HelpInputs)`：应用与进程摘要 + 主题目录。
- `helpTopic(HelpInputs, topic)`：`http` / `cli` / `mcp` / `deeplink` / `commands` / `all`。
- `HelpInputs` 带 `ProcessInfo` 与 `const CommandRegistry*`；`commands` 从命令表生成，`mcp` 用
  `McpBridge::toolNameOf` 与 `mcpExposed` 生成，`cli` 与 `deeplink` 是固定文本。

HTTP 行为：`GET /help` 给目录；`GET /help?topic=cli` 给详情；未知 topic 回 404 + 可用主题；非 GET 回 405。

### 2.4 命令与命令行

- 命令表加 `lan.info`（`target`，`remote_safe`）与 `lan.help`（`target`、`topic?`，`remote_safe`），
  经 HTTP 取对方 `/info` 与 `/help`；`/info` 404 时回退 `/active`。
- `cli info`：打印对方 `/info`（人类可读；`--json` 原样）。
- `cli help [topic]`：打印对方 `/help`（或带 topic）。
- MCP 工具随命令表自动多出 `agentxx_lan_info` / `agentxx_lan_help`。

### 2.5 构建期 commit

`agent/CMakeLists.txt`：`find_program(GIT_EXECUTABLE git)` + `git rev-parse --short HEAD`，
结果写进 `AGENTXX_GIT_COMMIT` 编译宏（没有 git 或没有 `.git` 时为空串）。

### 2.6 测试

新增 `test/core/test_control_info.h/.cpp`：

- `/info` JSON 的固定字段与 `process.path` / `process.name` 的关系（路径末段 = 名称）；
- commit 为空时字段仍在（值空串）；repo/docs 是绝对地址；
- `/help` 目录含全部主题；每个主题都能生成非空文本；未知主题返回失败；
- `commands` 主题的行数等于注册表的命令数；
- MCP 主题只列 `mcpExposed` 的命令。

## 3. musicxx / lumenxx

各新增一个 `…ApiInfo` 文件（路由 `/info`），在 `onRequest` 里紧跟 `/help`（musicxx）或 `/active`
（lumenxx）之前处理，免鉴权，返回同一份扁平 JSON：

- `app` / `appType`（musicxx=1，lumenxx=2）/ `version`（`SettingStore.versionStr`）/
  `repo` / `protocol`（服务版本号）/ `process`（`Platform.resolvedExecutable`）/ `device`
  （`LanSelfInfo_c.current()`）/ `port` / `endpoints` / `docs`。
- 只读系统信息，不读 Store 的可变状态（`versionStr` 与设备显示名是已有只读快照）。

## 4. 验证

```bash
agent/script/windows_debug_build.bat
agent/build/windows-debug/exec/agentxx_test --log-level warn boundaries control_info control_mcp \
    control_identity control_uri config_keys remote_agent
# 真实运行
agentxx server --host 127.0.0.1 --port 7811
curl http://127.0.0.1:7811/info
curl http://127.0.0.1:7811/help
curl "http://127.0.0.1:7811/help?topic=cli"
agentxx cli info --target 127.0.0.1:7811
```

## 5. 风险

- 删 `/control` 后，外部若真在用会看到 404：本仓库只有文档与测试引用它，musicxx 不认 `appType=3`。
- `AGENTXX_GIT_COMMIT` 依赖构建机有 git；没有时为空串，不影响功能。
- musicxx / lumenxx 是 Flutter 工程，本机没有构建环境时只能做静态检查（`dart analyze` 可用则跑）。
