# test-exit-asan-and-session-teardown

## 基准
- 日期：2026-12-31
- 提交：`a7d1434e`
- 难度：C
- 分类：bug 修复

## 目标
- 修复全量测试所有断言通过后进程退出码仍为 1 的问题（Windows Debug ASan 在进程退出阶段报
  heap-use-after-free）
- 修复 `testStandaloneSessionServerIO` 收尾阶段偶发断言失败的问题（`local_host_runtime`
  单跑 20 次复现 3 次）
- 同时修掉验证过程中发现的同模块及其他模块的既有不稳定用例（`testRuntimeLifecycle` 的 init
  失败分支、`test_plugin_executor` 的超预算记录读取）

## 状态
- 已完成

## 范围
- `agent/third_party/cxx_utilxx/src/http_client.cpp`（子模块）：`HttpPoolContextGuard` 的清理时机
- `agent/test/core/test_local_host_runtime.cpp`：`testStandaloneSessionServerIO` 收尾、
  `testRuntimeLifecycle` init 失败分支的等待条件
- `agent/test/plugin/test_plugin_executor.cpp`：超预算统计的等待条件
- 不改对外接口与配置，不改 boost 源码

## 关键决策
- ASan 问题的根因是 asio 服务销毁顺序：`HttpPoolContextGuard` 在析构函数里销毁该上下文上的
  空闲连接，而比它晚注册的 `strand_executor_service` 会先被销毁，连接 socket 的执行器持有
  这个 strand，`~strand_impl` 访问已释放的服务对象。改为在服务 `shutdown()` 里释放：
  `execution_context` 析构时先对全部服务调 `shutdown()`，再逐个销毁服务，此时所有服务都活着，
  与注册先后无关；析构函数里保留一次调用作为直接销毁路径的保险（此时为空操作）
- `testStandaloneSessionServerIO` 的等待条件在停机后恒为真：`endpoint->shutdownSessions()`
  把会话运行时移出登记表后，`hasActiveWork()` 立刻返回 false，轮次实际还在收尾。测试线程随后
  停掉 harness 的 io 线程，残留的轮次协程在测试线程释放 host 时由
  `HostEndpoint::~HostEndpoint` → `shutdownSessionsAndDrain` 的 `ioCtx_->poll_one()` 恢复，
  调用 `ViewHistory::append` 触发 io 线程断言。修复是新增 `shutdownSessionsOnIo`：在 agent io
  线程上先等轮次结束，再停会话运行时并等驱动循环退出，之后才关 harness
- `testRuntimeLifecycle` 的 init 失败分支里 `failed_` 早于 `finishMain()` 置位，`waitUntil`
  只看 `failed` 时 `running()` 可能仍为 true；改为等 `failed && !running`
- `test_plugin_executor` 先自增 `overBudget` 计数、再更新诊断记录，只等计数会读到旧记录；改为
  两者都到 3 再读

## 结论
- ASan 退出报错已修复：`HttpPoolContextGuard` 改在服务 `shutdown()` 阶段释放空闲连接；
  half2 子集由 `EXIT=1` 变为 `passed=7954 failed=0` 且退出码 0，全量测试
  `passed=56123 failed=0` 且退出码 0
- `testStandaloneSessionServerIO` 收尾改到 agent io 线程上等轮次与驱动循环结束：
  `local_host_runtime` 连续 50 次全部通过（修复前 20 次崩 3 次）
- 同时修复 `testRuntimeLifecycle` init 失败分支与 `test_plugin_executor` 预算用例的等待条件，
  两个模块各自连续多次运行全部通过
- 子模块 `cxx_utilxx` 提交 `71f8942`，主仓库提交 `33440adc`（子模块指针）与 `a7d1434e`（测试）
