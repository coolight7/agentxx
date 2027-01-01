# 实施记录

## 进度
- [x] 第一步：`plugin_runtime` 第 2793 行改用检查驱动拿确定时序
- [x] 第二步：`agent_host` 5 个用例补插件关闭
- [x] 第三步：JS 引擎回滚动作捕获 host
- [x] 第四步：`xx_cnet_call` / `xx_net_call` 未受理时删回调数据
- [x] 第五步：`plugins` 第 40 节改用 `shutdownAsync` 收尾
- [x] 第六步：`LogDispatcher` 没人登记 sink 时不建派发器
- [x] 第七步：`plugins` 第 42 节收尾先撤订阅
- [x] 第八步：`NetHub` 的服务 handler 改弱引用（HTTP / TCP / WS）
- [x] 第九步：`HttpServer` 阻塞式 `start()` 结束时拆掉 worker 的 io_context
- [x] 第十步：`LogDispatcher` 放静态存储、空表不占内存
- [x] 第十一步：`control_commands` 的等待超时用例补一次迟到的回答
- [x] 第十二步：构建 + 按模块复量泄漏，全量回归
- [x] 第十三步：`input_delivery` 注入用例的时序竞争

## 第一步：`plugin_runtime` 第 2793 行的时序竞争

- `agent/test/plugin/test_plugin_runtime.cpp` 驱动请求用例第 1 段：先用 `gatedDriveFn`
  占住插件线程，等它进入（`gate.entered`）再申请要断言的票，然后断言
  `probe.calls == 0`、`activeDriverCount == 2`、`leaseCount == 2`；放行后 `drainAll` 再断言
  执行一次、计数归零。原来那段"先读 calls/activeDriverCount 再读 leaseCount"的条件断言去掉。
- 验证：`agentxx_test --log-level warn plugin_runtime` 连跑 5 次全过（passed=849）。

## 第二步：`agent_host` 5 个用例补插件关闭

- `agent/test/core/test_agent_host.cpp` 新增 `shutdownHostAgent(host, agent)`：
  `co_await agent->shutdownAsync(5s)`（拆挂载）+ `co_await host->pluginHost()->shutdownAsync(15s)`
  （stop/destroy 走完）。
- 5 个加载过插件的用例在协程收尾前调用它：`test_host_spawn_inherit_env`（math）及 4 个
  `agentxx_filesystem` 用例。
- 验证：`agent_host` 泄漏从 196027 字节 / 479 次降到 0。

## 第三步：JS 引擎回滚动作捕获 host

- `agent/plugins/agentxx_javascript_engine/js_engine_capability.cpp` 两个回滚动作
  （`registerGraphNodeRow` 与 `provideCapabilityRow` 登记的）：
  `unregHost` 在登记时捕获 `pctx->host`，回滚时不再读已被置空的 `pctx->host`；
  `unregHost == nullptr` 时直接跳过。
- 原因：`destroyInstanceOnJsThread` 先把 `pctx->host = nullptr` 再 `rollbackScriptEffects`，
  回滚里的注销请求拿到空 host 被拒（`plugin runtime is unavailable`），主程序给错误串分配的
  内存也因为 host 为空释放不了（`pluginxx_host_free` 见 host 为空直接返回）。

## 第四步：`xx_cnet_call` / `xx_net_call` 未受理时删回调数据

- `agent/lib/src/plugin/client/client_plugin_manager.cpp` 的 `xx_cnet_call` 与
  `agent/lib/src/plugin/plugin_vtable_net.cpp` 的 `xx_net_call`：
  完成回调数据 `new std::shared_ptr<OpCore>(core)` 改存 `cbData`，`rc != PLUGINXX_RESULT_OK`
  （未受理、回调不会来）时 `delete cbData`。

## 第五步：`plugins` 第 40 节（`test_start_fail_plugin`）改用异步收尾

- `agent/test/plugin/test_plugins.cpp` 第 40 节末尾的同步 `shutdownAll()` 换成
  `co_await sctx->pluginManager->shutdownAsync(15s)`：同步路径不等 stop 事务，
  实例被按"保留上下文与 DSO"留着（日志 `Plugin 'test_start_fail_plugin' destroyed with
  lifecycle stop pending`），连带它的上下文、订阅、字符串一起泄漏。

## 第六步：没人登记 sink 时不建 `LogDispatcher`

- `agent/third_party/cxx_utilxx_base/src/log.cpp`：加 `g_dispatcherInUse` 标志，
  `addSink` / `setModuleLevel` 时置位；`xxLogPrint` 两个重载在没人登记时直接返回，
  不构造派发器。
- 原因：插件动态库各自静态链一份 utilxx_base 且从不登记 sink，以前每个 DSO 第一次打日志
  就建出一个"故意不析构"的派发器（80 字节 + 40 字节接收器表）；DSO 卸载后这块内存
  不可达，ASan 算成泄漏（`agent_host` 4 次、`plugins` 若干次、`plugin_executor` 1 次）。
- 主程序里照旧（有 sink → 行为不变，仍是有意不析构的单例）。

## 第七步：`plugins` 第 42 节（`round_start_probe`）收尾先撤订阅

- `agent/test/plugin/test_plugins.cpp` 第 42 节：`shutdownAll()` 之前加
  `roundCtx->pluginManager->detachAll(probeInst.get())`。
- 原因：`PluginxxSubscription::registry` 是 `shared_ptr<BroadcastRegistry>`，注册表里的回调
  又捕获了 `shared_ptr<PluginxxSubscription>`，不撤订阅两者互相留着。`probeInst` 是手工
  构造的伪实例，`shutdownAll()` 不会撤它的订阅（第 37 节的伪实例调过 `detachAll`，所以没事）。

## 第八步：`NetHub` 服务 handler 改弱引用

- `agent/third_party/cxx_utilxx/src/net_hub.cpp` 三处 handler 捕获 `std::weak_ptr<Server>`
  代替 `shared_ptr<Server>`：HTTP 兜底 handler（`listenHttpServer`）、TCP 接入
  （`listenTcpServer`）、WebSocket 升级（`listenWsServer`）。锁不到 Server 时：HTTP 回 503，
  TCP 断开连接，WS 直接返回。
- 原因：`Server` 持有 `HttpServer` / `TcpServer`，服务的 handler 又捕获 `shared_ptr<Server>`
  → 环；`closeAllOf` / `stopServers` 把服务从 `servers` 表里删掉后内存收不回来。
- 验证：`plugin_net` 从 1633 字节 / 12 次降到 0，`client_plugins` 从 1635 字节 / 12 次降到 0。

## 第九步：`HttpServer` 阻塞式 `start()` 结束时拆 worker 的 io_context

- `agent/third_party/cxx_utilxx/src/http_server.cpp` 的 `start()`：
  - 开头 `weak_from_this().lock()` 多抱一份自己（清理时可能释放掉最后一个外部引用）；
  - 线程 join 完以后 `acceptor_.reset(); workers_.clear();`。
- 原因：`stop()` 里 `ioCtx.stop()` 让已取消的 accept 完成回调留在队列里不再执行，协程帧
  里的 `keepAlive`（`shared_ptr<HttpServer>`）和对象互相留着：对象不析构 → io_context 不析构
  → 协程帧不销毁 → 引用不释放。阻塞式 `start()` 用完即停（`stopped_` 置位后不能再 start），
  所以在 join 之后就把 worker 拆掉。
- 验证：`chatbot_media_io` 从 15157 字节 / 137 次降到 0；`http_recorder` 单独跑与全量跑都不再泄漏。

## 第十步：`LogDispatcher` 放静态存储、空表不占内存

- `agent/third_party/cxx_utilxx_base/src/log.cpp`、`include/utilxx_base/log.h`：
  - `instance()` 改用静态存储 + placement new（`g_dispatcherStorage`），不再 `new` 到堆上；
    依然不调用析构函数（原来的原因不变）。
  - sink 表 / 模块级别表：没有内容时存空指针（`addSink` / `removeSink` / `dispatch` /
    `flush` / `clearModuleLevels` 补上空指针判断；构造函数的初始空表去掉）。
- 原因：`agentxx_chatbot` 插件在自己的 DSO 里登记日志 sink（`HostLogSink`），首次登记会建出
  DSO 本地的派发器；卸载前 `removeSink` 已经调了，但派发器对象与最后一份空表仍在堆上，
  DSO 卸载后算泄漏（80 + 40 + 16 字节）。

## 第十一步：`control_commands` 的等待超时用例补一次迟到的回答

- `agent/test/core/test_control_commands.cpp` 的 `FakePluginCommandState` / `fakePluginCommandExecute`：
  `answer = false` 时记下插件收到的回调，用例超时断言之后再调一次（迟到的回答），
  把主程序交给插件的回调凭据还回去。
- 原因：命令回调凭据是主程序 `new` 出来交给插件、由插件回调释放的；用例里的假执行体
  故意不回，凭据就一直没人释放（测试跑完算 16 + 32 字节泄漏）。

## 第十二步：验证

- 构建：`AGENTXX_BUILD_PARALLEL=10 bash agent/script/linux_debug_build.sh`。
- 单模块（`--log-level warn`，看退出码与 `SUMMARY: AddressSanitizer`）：
  - `agent_host` / `plugin_executor` / `plugin_runtime` / `plugins` / `client_plugins` /
    `plugin_net` / `chatbot_media_io` / `http_recorder` / `plugin_example_chatbot` /
    `control_commands`：全部退出码 0，无泄漏报告。
- 全量（`agentxx_test --log-level warn`）：`Total: passed=56133 failed=3 skipped=5`，
  输出里没有 `AddressSanitizer` / `LeakSanitizer` 字样；3 条失败全在 `input_delivery`
  （`test_oversized_injected_input_offload`，见第十三步）。

## 第十三步：`input_delivery` 注入用例的时序竞争

- `agent/test/core/test_input_delivery.cpp` 的 `test_oversized_injected_input_offload`：
  发完 "first turn" 并收到受理应答后，再等一次 `g_da_sim_request_count >= 1`
  （第一个请求真的发到模拟器）才发 next-step 与 inject。
- 原因：受理应答比第一次 modelcall 早；若不等，两条注入会落在第一次 modelcall 的边界之前，
  跟着第一个请求一起走。用例断言的是“注入跟着下一个请求走”—— 第二个请求（工具调用后的那个）
  里就没有 inject 了。调试日志实测：失败时
  `steer -> callLLM enter -> drain steps=1 injects=1 -> sim 请求带 inject`，
  下一个请求不带；修复后是
  `callLLM enter -> steer -> sim 请求不带 -> callLLM enter -> drain steps=1 injects=1 -> sim 请求带 inject`。
- 模拟器对每个响应有 250ms 延迟，等到第一个请求发出后再发注入，到第二个边界时间充裕。
- 验证：`agentxx_test --log-level warn input_delivery` 连跑 8 + 5 次全过（passed=153）；
  全量 `agentxx_test --log-level warn`：`Total: passed=56139 failed=0 skipped=4`，无 ASan 输出。

## 遗留事项
- `test_next_step_injection` 有同类的“注入早于第一次边界”可能，但它的断言
  （Steered + 上下文里有注入内容）两种时序都能过，不动。
- `cxx_utilxx` / `cxx_utilxx_base` 两个子模块的改动已各自提交，主仓库的 gitlink 一并更新。
