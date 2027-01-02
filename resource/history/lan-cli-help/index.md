# `/help` 分段与 `/cli` 接口

## 基准

- 日期：2026-12-04
- 提交：`c638257d`
- 难度：A
- 分类：新功能

## 目标

- agentxx 的 `GET /cli` 在没有 `uri` / `argv` 参数时给出一份机器可读的自描述
  （应用、版本、命令表、可用请求体、错误码），与 `/cli/list` 同一份内容。
- `/help` 分段重排：`http` 讲路由、凭据与限流，并带一节“HTTP /cli 接口”，新增 `info` 讲
  `/active` 与 `/info` 的字段；`cli` 仍然讲命令行程序，末尾指向 `topic=http` 里那一节。
- musicxx 的 `/help` 也加 `?topic=` 分段（`http` / `cli` / `mcp` / `endpoints` / `all`），
  不带 `topic` 给目录页，不认识的给 404。
- lumenxx 补 `/cli` 与 `/help`：`/cli` 用工具注册表当命令源，`/help` 用纯文本说明
  `/cli`、`/mcp`、`/info`、`/active`。

## 范围

- agentxx：`agent/lib`（控制面路由、自描述生成、说明文本）、`agent/client`（用法文本）、
  `agent/test`（`control_info` 补断言）、`docs/zh-cn/design/control-plane.md`。
- lumenxx：`lib/manager/LumenxxCliRoute.dart`、`lib/manager/LumenxxApiHelp.dart`、
  `lib/manager/NetServerExt.dart` 的分发、`lib/manager/LumenxxApiInfo.dart` 的 `endpoints`。
- musicxx：`lib/manager/cli/MusicxxApiHelp.dart` 的 `?topic=` 分段、`NetServerExt` 的分发、
  `test/modules/cli_endpoint_test.dart` 与 `test/modules/api_help_http_test.dart`、
  `docs/architecture/10-network-lan.md`。
- 不做：给 lumenxx 增加命令注册表概念（工具名就是命令名）、跨应用指令翻译、
  改 musicxx 已有的 `/cli` 行为。

## 关键决策

- `/cli` 的自描述与 `/cli/list` 共用一份实现（`control/cli_description.*`），两个路径不会漂移。
- 自描述里带 `requests` 与 `errorCodes`：调用方不用先读文档就能拼出合法请求。
- 裸 `GET /cli` 仍然要凭据（本机来源免密）：与 `/cli/list`、`/mcp` 同一道鉴权，不因为
  “只是说明书”就单独开口子。
- `/help` 的主题名保持“`cli` = 命令行程序”：调用方按 `topic=cli` 查命令行用法这一习惯不变；
  HTTP `/cli` 接口的细节放在 `http` 一节的“HTTP /cli 接口”里，两边各指向对方。
- 三家的 `/help` 都用同一套读法：不带 `topic` 给目录，`?topic=<名字>` 给一节，`all` 给全部，
  不认识的 404 并列出可用主题；只有 `GET`。
- lumenxx 的 `/cli` 与 `/mcp` 共用一份口令规则与同一份工具定义；工具名就是命令名，
  不做别名映射。

## 结论

- agentxx：`GET /cli` 与 `/cli/list` 返回同一份自描述（应用、版本、`runtimeId`、`controlProtocol`、
  `ready`、`port`、`commandCount`、`commands`、`endpoints`、`requests`、`errorCodes`），
  由 `control/cli_description.*` 生成；`/cli?uri=` `/cli?argv=` 与 `POST /cli` 行为不变。
- agentxx：`/help` 主题为 `http` / `info` / `cli` / `mcp` / `deeplink` / `commands`；`http` 里有
  “HTTP /cli 接口”一节（请求体、答复、错误码、自描述、例子），`cli` 讲命令行程序并指向它。
- musicxx：`/help` 增加 `?topic=http|cli|mcp|endpoints|all`，目录页给地址、接口与主题列表。
- 命令行只用通用接口：`ping` 只取 `/cli/ping`（对端没有就报不支持、退出码 7），
  `lan.info` 只取 `/info`，不再回退到 `/active`；`/active` 只保留在发现协议里。
- 六个出口（HTTP、命令行、MCP、FFI、插件接口、深链接）都落到 `ControlPlane::runCommand`：
  请求体归一在 `control/request.*`，信封在 `runCommandEnvelope`，`/cli/ping` 就是 `app.ping`。
- lumenxx：新增 `GET /cli`（自描述）、`GET /cli/list`、`GET /cli/ping`、`POST /cli` 与 `GET /help`；
  口令规则与 `/mcp` 相同，命令名就是工具名，命令本身的失败回 200 + `ok:false`。
- 验证：构建通过；`control_info` 98、`control_mcp` 51、`boundaries` 22，
  `remote_agent` / `ffi_c_api` / `wire_roundtrip` 共 1440 项全过；真机检查了 `/cli`、六个主题与命令行行为；
  lumenxx 四个文件 `dart analyze` 无问题；musicxx 的 `/help` 两个测试文件（1 + 50 个用例）全过。
- 遗留：lumenxx 只做了静态检查；musicxx 的 `/mcp` 主题没逐条列工具。详见 `work.md`。
