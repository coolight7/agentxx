# agentxx 控制面：CLI / HTTP / MCP / 深链接 / 局域网发现

## 基准

- 日期：2026-12-02
- 提交：`2a0d2776`
- 难度：SS
- 分类：新功能

## 目标

- 给 agentxx 增加四条外部控制入口：命令行（`agentxx cli`）、HTTP（`/cli`）、MCP（`/mcp`）、
  深链接（`agentxx://`），四者共用同一张命令表。
- 每个进程的 agent 端有一个 app runtime ID；单机多进程时命令行能列出全部 runtime，并指定其中
  一个连接、发送命令。
- 加入 musicxx / lumenxx「共享与控制」的局域网发现（同一个 mDNS 服务 `_boolxx-service._udp`）：
  agentxx 能被它们列出，agentxx 命令行也能发现它们并向它们发送命令。
- 控制面（HTTP / MCP / 深链接接收 / 局域网发现）全部由 **agent 端**在启动时建好，
  client 端不参与；控制面本身不做开关。
- 给 FFI 增加"执行一条 CLI 命令并拿回结果"的入口，让嵌入方程序（自己起服务的 app）把收到的
  命令原样转进 agentxx。
- 给插件一张接口表：插件能注册自己的命令（与内置命令同表、同答复形状），也能调用任何命令。

## 状态

- 设计完成，四轮确认已定（第三轮：`/agent` 本机免密、插件接口；第四轮：空密码随机生成、示例放
  `example_feature`）；按 `plan.md` 3.15 的 P0 开始实施。本目录只有方案，没有实现。

## 范围

- 涉及模块：`agent/lib`（新增 `agentxx/control` 模块、FFI 新导出与 op、`AgentServer` 与
  `SessionServerAgentIO` 的少量接入点）、`agent/client`（`agentxx cli`、`agentxx mcp`、
  深链接接收进程）、`agent/test`（新增测试模块）、配置与文档。
- 配置只新增 `server` 段的三个键（`host` / `agentServer.public` / `agentServer.password`）。
- 明确不做：媒体共享（`/getSrc`、`/parseSrc`）、同步播放、账号体系、HTTPS/TLS、
  Android 界面侧的链接接收、macOS 的 `.app` 封装。

## 关键决策

- 控制面是一个 HTTP 服务：命令面 `/cli`、事件面 `/cli/stream`（SSE）、MCP `/mcp`、设备信息
  `/active` 共用一个端口；agent 端启动时一并建好，地址取 `server.host`（默认 `0.0.0.0`）。
- `/agent` 单独由 `server.agentServer.public` 控制是否允许非本机连接，默认不允许；本机来源
  （回环或本机网卡地址）直接通过、不校验密码。凭据改名：`--token` → `--password`
  （旧名保留为别名）；密码为空时启动生成一枚随机密码并写日志。
- 一个进程一个 runtime ID（形如 `ax-7f3c9a12`）。本机发现读注册文件，跨设备发现走 mDNS，
  两条通道在命令行里合并、按 ID 去重。
- 局域网身份声明 `appType=3`、`app=agentxx`，沿用 musicxx 的 TXT 字段与 `/active` 结构；
  不使用它的 `sign`（agentxx 没有账号），跨设备只认密码或令牌。
- 会话命令由"控制面客户端端点"接入已有的 `SessionServerAgentIO`，不另起一个轮次驱动，
  避免同一会话出现两个驱动者。
- 运行形态改名：原来的 `cli`（stdio 交互）改为 `stdio`；`cli` 这个名字给控制命令行。
- 深链接先分清"接收进程"和"执行者"：接收进程只解析、选目标、转发一次，真正执行在目标
  runtime 的 agent 端；多进程时的目标规则是"`target` 参数 → 最近活跃的带界面 runtime →
  唯一 runtime → 报错"，不广播、不猜两次。链接只承载 `remote_safe` 命令，`local` 与
  `remote_confirm` 一律拒绝（网页也能触发自定义链接）。
- FFI 执行入口：同步导出函数 `agentxx_ffi_cli_exec`（给 app 的服务线程）+ 异步 op `cli.exec`，
  两者共用一份实现；`AGENTXX_FFI_API_VERSION` 5 → 6，导出符号 24 → 25。
- 插件面：agent 侧新增一张业务表 `agentxx.agent.control`（注册 / 注销 / 调用命令），插件命令与
  内置命令共用一张表、一套参数检查与答复信封；插件也能调用任何命令。命令的定义与执行只有一份，
  HTTP / MCP / CLI / FFI / 插件五个出口都只是包装。接口表 18 → 19 张。
- MCP 复用已有的 `agentxx::protocol::McpServer`（HTTP + SSE + stdio 三种传输都已有测试），
  只做"命令表 → 工具表"的映射。

## 结论

设计阶段。实施完成后在此补：最终接口、验证命令、与计划的差异、遗留事项。
