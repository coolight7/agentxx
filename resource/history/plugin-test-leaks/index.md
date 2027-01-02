# 插件测试：时序竞争与退出泄漏

## 基准
- 日期：2027-01-01
- 提交：`adb5d7dc`
- 难度：C
- 分类：bug 修复

## 目标
- 修掉 `plugin_runtime` 第 2793 行的时序竞争（`leaseCount >= 1` 断言偶发失败）。
- 让 `agentxx_test` 退出时不再有 LeakSanitizer 报告（当前会让进程退出码变 1）。

## 状态
- 已完成

## 范围
- 测试用例：`test_plugin_runtime.cpp`、`test_agent_host.cpp`、`test_plugins.cpp`、
  `test_control_commands.cpp`。
- 主程序、插件与自研库里的泄漏点：JS 引擎回滚注销、net 表回调数据、`LogDispatcher`、
  `NetHub` 的服务 handler、`HttpServer` 阻塞式 `start()` 收尾。
- 不做：插件未按约定关闭时的“保留上下文与 DSO”守卫（那是设计行为，只把这些用例改成正常关闭）。

## 关键决策
- 见 `plan.md` 与 `work.md`。

## 结论
- 时序竞争：`test_plugin_runtime.cpp` 第 1 段改用检查驱动（`gatedDriveFn`）占住插件线程，
  之后的票必定没轮到，断言 `leaseCount == 2` 不再看运气；连跑 5 次通过。
- 退出泄漏：全量从 238 KB / 809 次降到 0（输出里没有 `AddressSanitizer` 字样）。分项：
  - `agent_host` 5 个用例补插件关闭（`shutdownHostAgent`）；
  - 插件侧：JS 引擎回滚捕获 host、net 表回调数据未受理时删除；
  - `LogDispatcher`：没人登记 sink 时不创建、放静态存储、空表不占内存（插件 DSO 本地的那份）；
  - `NetHub` 服务 handler 改弱引用（HTTP / TCP / WS 的 Server 循环引用）；
  - `HttpServer` 阻塞式 `start()` 结束时拆 worker 的 io_context；
  - 测试用例收尾：`plugins` 第 40 节改异步关闭、第 42 节先撤订阅，
    `control_commands` 的超时用例补一次迟到的回答。
- 全量：第一次回归 `passed=56133 failed=3 skipped=5`（3 条失败是 `input_delivery` 的既有抖动，
  未改动的基线同样复现）；续修后 `passed=56139 failed=0 skipped=4`，无 ASan 输出。
- 续修：`input_delivery` 的 `test_oversized_injected_input_offload` 等第一个请求发到模拟器
  再发注入（受理应答比 modelcall 早，注入会跟着第一个请求走掉）；连跑 13 次通过。
