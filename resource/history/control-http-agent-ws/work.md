# 实施记录

## 进度
- [x] 建任务记录、现状调查与实施计划，2026-12-30
- [x] 第一步：新增 `control/agent_ws.*`（`/agent` WS 路由与鉴权入口）
- [x] 第二步：控制面统一 HTTP 服务所有权（删掉 `attach` / `attachHttpServer`）
- [x] 第三步：`server` 形态改由控制面监听，`tui` / `stdio` 传 `agentPublic`
- [x] 第四步：`LocalHostRuntime` 增加 `primaryRuntime`，修插件通道改端点配置、默认会话与停控制面的问题
- [x] 第五步：改 `/info` 与测试，补新增用例
- [x] 第六步：更新中文与英文文档，清理残留引用并全量验证

## 第一步：
新增 `agent/lib/include/agentxx/control/agent_ws.h` 与 `agent/lib/src/control/agent_ws.cpp`。
`installAgentWsRoute` 在 HTTP 服务上装 `/agent` 的 WebSocket 路由；`serveAgentWsConnection`
读首帧 `WireHello`，非本机来源按 `agentServerPublic` 与 `password` 检查（密码为空时也拒绝），
通过后挂 `TransportLogSink` 并把首帧交给 `HostEndpoint::serveTransport`。

## 第二步：
`control_http.*` 删除 `attach` 与 `externalHttp_`，只保留自建 `HttpServer` 的路径；
`ControlPlane::Config` 增加 `agentServerPublic`，删除 `attachHttpServer`；`installControlRoutes`
里加装 `/agent` 路由；`info.cpp` 的 `endpoints` 对所有形态都含 `/agent`。

## 第三步：
`agent/client/main.cpp` 删除 `AgentServer` 相关代码：`setupControlPlane` 增加
`agentServerPublic` 参数（tui/stdio 传 `yamlCfg.server.agentPublic`，server 传
`in.yaml().server.agentPublic`）；`runServerMode` 建 host 后由 `controlPlane->start()` 监听，
信号处理调 `controlPlane->stop()`。`mode_runners.cpp` 删除未使用的 include。
`agent_server.h/.cpp` 删除；`ws_io_transport.*`、`agent_io.cpp` 与测试里提到它的注释改为
控制面 `/agent` 路由的说法。

## 第四步：
`LocalHostRuntime::Config` 增加 `primaryRuntime = true`；`runMain` 只在主运行壳设置 host 端点配置、
设控制面默认会话、启动与停止控制面。插件通道 `runtimeStartChannel` 传 `primaryRuntime = false`
与 `historyTail = 0`（不改端点配置后由通道自己声明完整同步）。

## 第五步：
`test_control_info.cpp` 改为 server 与 tui 的 `makeInfoInputs` 都含 `/agent`；
`test_remote_agent.cpp` 的 `test_agent_server_multi_client` 改名为 `test_endpoint_multi_client`，
去掉 `AgentServer`，直接调 `HostEndpoint::serveTransport`；新增 `test_agent_ws_auth`
（未开 public / 错误密码 / 空密码三条拒绝分支、正确密码与进程内来源两条成功分支）与
`test_control_http_agent_ws`（TUI 配置下控制面 HTTP 的 `/agent` 与进程内 channel 同关注一个会话，
都收到 delta，请求应答只回发起连接）；`test_local_host_runtime.cpp` 新增 `testRuntimePrimaryFlag`
（附加运行壳不改端点配置与默认会话；关掉附加运行壳不停控制面；主运行壳停止时停控制面）。

## 第六步：
文档更新：`docs/zh-cn/design/control-plane.md` §8/§9/§11、`docs/zh-cn/design/index.md`、
`docs/zh-cn/design/events.md`、`docs/en/design/index.md`。全仓 grep
`AgentServer|agent_server|attachHttpServer`，除历史记录外无命中。

## 行为差异
- `server` 形态不再打印 `[agent_server] ... password=...`；随机密码仍由 `resolveServerPassword` 打印。
- HTTP 访问日志在所有开 HTTP 的形态都关闭（旧 `AgentServer` 默认开）。
- 打开 `server.agentServer.public` 但没有配置密码时，非本机 `/agent` 连接一律被拒
  （旧 `AgentServer` 会自己生成随机密码，外来的连接同样连不上）。

## 验证
- 构建：
  - `agent/script/windows_debug_build.bat` 完整构建通过（2026-12-31）。
  - 改完最后的测试与注释后（`d098c3b0`）跑 `agent/script/windows_debug_build.bat --quick all`，
    库、客户端与测试工程重新配置并编译通过，`exec` 里的可执行文件更新到当前源码。
- 测试（`agent/build/windows-debug/exec/agentxx_test.exe`）：
  - 相关模块 `remote_agent local_host_runtime control_info control_commands control_identity
    control_uri control_mcp boundaries plugin_runtime plugin_host_mount plugin_example_runtime
    plugin_agent_runtime jsonl_mode`：`passed=2471 failed=0 skipped=0`，退出码 0。
  - 全量 `agentxx_test -f --log-level warn`：`passed=56123 failed=0 skipped=0`。进程退出码为 1，
    原因是 Windows Debug 的 ASan 在进程静态析构阶段报 heap-use-after-free（符号化指向
    `test_chatbot_task.cpp:244`）。切回本任务之前的 `d45b487f` 构建跑同一批模块能复现同样的报错，
    与本次改动无关。
  - 另一次全量运行在 `local_host_runtime` 模块的既有用例 `testStandaloneSessionServerIO` 收尾
    析构处断言失败：`HostEndpoint::~HostEndpoint` 调 `shutdownSessionsAndDrain`，在非 io 线程
    `ioCtx_->poll_one()` 恢复的轮次协程调 `ViewHistory::append`，触发 io 线程断言。该用例与这段
    代码本次都没有改动，单跑 `local_host_runtime` 20 次复现 3 次，属于既有问题；重跑全量通过。
- 手工检查：`agentxx.exe server --host 127.0.0.1 --port 17009 --password testpw`（工作目录为临时
  目录）：
  - `GET /info` 返回 200，`runtime.mode=server`，`endpoints` 含 `/agent`；
  - 向 `ws://127.0.0.1:17009/agent` 发 `{"type":"hello","protocolVersion":6}` 收到
    `hello_ack ok=true`；发 `protocolVersion=5` 收到 `hello_ack ok=false`（版本过旧说明），说明握手
    由 host 端点处理；
  - 启动日志只有 `[server] Listening on ...` 与 `[control] control plane ready ...`，不再打印
    `[agent_server] ... password=...`。
- `git ls-files --eol`：本次新增与修改的文件是 `w/lf`；全仓（除 `resource/history`、build 与
  third_party）搜索 `AgentServer|agent_server|attachHttpServer` 无命中。

## 遗留事项
- 无计划内遗留。`jsonl` 模式按计划不变；会话 io 接口拆分另开任务。
- 顺带发现两处既有问题，本次未改：全量测试进程退出时的 ASan 静态析构 heap-use-after-free；
  `testStandaloneSessionServerIO` 收尾时 `HostEndpoint::~HostEndpoint` 在非 io 线程 `poll_one`
  引发的 io 线程断言，间歇复现。
