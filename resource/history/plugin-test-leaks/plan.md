# 计划：插件测试的时序竞争与退出泄漏

## 1. 背景

合入上游后跑全量测试，进程退出时 LeakSanitizer 报泄漏（全量约 238 KB / 809 次分配，
每次运行的字节数还不同），退出码因此是 1；另外 `plugin_runtime` 第 2793 行
（`leaseCount >= 1`）是一条时序竞争断言，单独跑该模块 3 次会失败 1 次。

## 2. 现状调查

### 2.1 `plugin_runtime` 第 2793 行

`agent/test/plugin/test_plugin_runtime.cpp` 的协程驱动用例：

- `request_driver` 申请一张票（`ticket`），插件的驱动线程可能立刻执行它；
- 断言 `f.provider->lifetime->leaseCount() >= 1` 的外层条件是
  `probe.calls.load() == 0 && f.provider->activeDriverCount() > 0`：
  先读 `probe.calls`、再读 `activeDriverCount()`、最后才读 `leaseCount()`；
- 三次读数之间驱动线程可以把票跑完并释放 lease，于是条件成立但 `leaseCount()` 读到 0。
  注释里已经提到“两次读数之间请求可能已经完成”，但只防了 `activeDriverCount`。

同一用例第 4 段已经用“检查驱动”（`gatedDriveFn`，占住插件线程直到测试放行）拿确定时序。

### 2.2 退出泄漏

按模块单独跑（`--log-level warn <模块>`）看 LeakSanitizer：

| 模块 | 泄漏 | 来源 |
|---|---|---|
| `agent_host` | 196 KB / 479 次 | 5 个用例 `loadPluginsAsync` 后从不关插件：销毁时插件还欠着 stop，框架按设计保留上下文与 DSO |
| `plugins` | 6~7 KB / 58~66 次 | JS 引擎回滚注销时 `pctx->host` 已被置空：错误串（`setTableOpError`）用空 host 释放不了；另有 DSO 内对象的间接泄漏 |
| `client_plugins` | 1.7 KB / 16 次 | `xx_cnet_call` 未受理时不删回调数据（16 字节 ×2）；client 侧插件卸载时同类错误串 |
| `plugin_executor` | 120 B / 2 次 | JS 引擎插件线程里分配的对象（DSO 已卸载，符号解不出） |
| `plugin_runtime` / `tui_settings` / `tui_form` 等 | 0 | 只有“保留上下文”的告警日志，没有实际泄漏 |

`agent_host` 的 5 个用例（`test_agent_host.cpp`）：
`test_host_spawn_inherit_env`（1753 加载 `agentxx_math`）、
`test_host_subagent_permission_bubble`（2102）、
`test_host_subagent_foreground_permission_result`（2216）、
（2348）、（2526）（后四者加载 `agentxx_filesystem`）。
每个用例都只有 `host->loadPluginsAsync()`，没有 `agent->shutdownAsync()` /
`pluginManager->shutdownAsync()`，销毁时打日志
`PluginManager ('agent') destroyed with pending plugin shutdown`。

JS 引擎（`agent/plugins/agentxx_javascript_engine`）：

- `destroyInstanceOnJsThread`（`js_engine.h`）先把 `pctx->host = nullptr`（“后续任务不得再调用主程序”），
  随后才 `rollbackScriptEffects(pctx, runRollback)` → `pctx->runRollback()`；
- 两个回滚动作在运行时读 `rawCtx->host` 再调 `submitTableOpNoWait`：
  `js_engine_capability.cpp:376`（`unregister_node_type`）与 `:616`（`unregister_capability`）；
- host 为空时表调用按“未受理”返回错误串（`setTableOpError` 用主程序堆分配），
  而释放错误串也要主程序 host（`pluginxx_host_free` 见 host 为空直接返回）→ 泄漏；
- 同文件其余回滚动作（工具/订阅等）在登记时就把 `host` 捕获进 lambda，只有这两处读运行时字段。

client 侧网络表（`agent/lib/src/plugin/client/client_plugin_manager.cpp` 的 `xx_cnet_call`）：

- 完成回调数据 `new std::shared_ptr<OpCore>(core)` 交给 `netCallAsync`，由完成回调释放；
- `rc != PLUGINXX_RESULT_OK`（未受理）时回调不会来，这个 `new` 没人删 → 16 字节泄漏。

## 3. 方案

1. `plugin_runtime` 用例：第 1 段先用检查驱动占住插件线程（与第 4 段相同手法），
   再申请 `ticket`，此时断言“未执行时持有 lease”没有竞争；放行后再走 `drainAll`。
2. `agent_host` 5 个用例：协程末尾补 `co_await agent->shutdownAsync(...)`
   与 `co_await host->pluginHost()->shutdownAsync(...)`（都是 owner 的异步路径，在 io 还转着时做完）。
3. JS 引擎两个回滚动作：像其它回滚动作那样在登记时捕获 `host`，
   不再在回滚时读 `pctx->host`。
4. `xx_cnet_call`：未受理分支把自己申请的完成回调数据删掉。
5. 重新构建，按模块量 LeakSanitizer，剩下的（如 `plugin_executor` 的 120 字节）
   再逐个查。

## 4. 边界与兼容

- 只改实现与用例，不改对外接口、插件接口表、wire/JSON 字段。
- JS 引擎回滚改动只影响脚本卸载时的注销：改后能真的注销（之前 host 为空时走不通）。

## 5. 验证

- 构建：`AGENTXX_BUILD_PARALLEL=10 bash agent/script/linux_debug_build.sh`。
- 单模块：`agentxx_test --log-level warn plugin_runtime agent_host plugins client_plugins plugin_executor`
  逐个看 `SUMMARY: AddressSanitizer`（期望没有）。
- `plugin_runtime` 连跑 5 次不再失败。
- 全量：`agentxx_test --log-level warn`，期望 `failed=0` 且退出码 0。

## 6. 风险

- `agent->shutdownAsync()` 会写会话、关事件中心：用例末尾调用，断言都在它之前，影响小；
- JS 引擎回滚时捕获的 host 若已失效（插件已被卸载而 DSO 还在），调用会被主程序拒掉
  （`enterPluginHost` 失败），与改前结果相同，只是错误串这次能释放。

## 7. 实施中新增的修正

按模块复量后又查出四个同类的循环引用 / 早退缺失，一并修掉（细节见 `work.md` 第七至十一步）：

- `plugins` 第 42 节：伪实例的订阅与注册表互相留着，收尾先 `detachAll`；
- `cxx_utilxx` 的 `NetHub`：服务的 handler 强引用 `Server`，服务持有服务的实例 → 环；
- `cxx_utilxx` 的 `HttpServer`：阻塞式 `start()` 结束时拆掉 worker 的 io_context（停止后的队列里
  还留着抱着 `shared_ptr<HttpServer>` 的协程帧）；
- `cxx_utilxx_base` 的 `LogDispatcher`：改放静态存储、空表不占内存（插件 DSO 卸载后的堆对象）；
- `control_commands`：等待超时用例的插件回调凭据没人释放，补一次迟到的回答；
- `input_delivery` 的注入落点用例：等第一个请求发到模拟器后再发注入（受理应答比 modelcall 早，
  不等的话注入会跟着第一个请求一起走，第二个请求里就没有 inject 了）。
