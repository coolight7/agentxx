# 计划：测试退出阶段的 ASan 报错与收尾竞争

## 1. 背景

全量测试 `agentxx_test -f --log-level warn` 所有断言通过（`passed=56123 failed=0`），但进程退出码为
1；Windows Debug ASan 在进程退出阶段报 heap-use-after-free。另外 `local_host_runtime` 单模块运行
20 次有 3 次在 `testStandaloneSessionServerIO` 收尾时断言失败并生成 crash 文件。两者都不是控制面
HTTP `/agent` 改动引入的，但会挡住“全量测试退出码 0”的验收。

## 2. 现状调查

### 2.1 全量测试退出码 1（ASan heap-use-after-free）

- 现象：断言统计已打印 `Total: passed=... failed=0`，随后 ASan 报
  `heap-use-after-free ... strand_executor_service.ipp:98 in strand_executor_service::strand_impl::~strand_impl`。
- 之前栈符号化错乱（帧名落在无关用例上），原因是 `agent/build/windows-debug/exec/agentxx_test.pdb`
  还是 12 月 19 日的旧文件；把 `agentxx_test_repo-build/Debug/agentxx_test.pdb` 复制到 `exec/`
  后栈可正确还原。
- 真实调用链（`main` 的 io_context 析构）：
  `io_context::~io_context` → `execution_context::~execution_context` →
  `service_registry::destroy_services` → `HttpPoolContextGuard::~HttpPoolContextGuard` →
  `HttpConnectionPool::dropContext` → 销毁空闲 `PooledConnection` → 销毁 socket 的
  `any_io_executor`（执行器是 `strand`）→ `strand_impl::~strand_impl` 访问 `service_`
  → 该 `strand_executor_service` 对象已被 `destroy_services` 释放。
- 服务注册与销毁顺序：asio 把新服务插在 `first_service_` 表头，销毁从表头开始（后注册先销毁）。
  `HttpPoolContextGuard` 在 `createConnection` 里、socket 创建之后注册；但 `strand_executor_service`
  是首次 `make_strand` 时惰性注册的（`HttpClient::requestAsync` 的外部取消令牌绑定执行器时创建）。
  同一个 io_context 上只要先建过普通连接（注册了守卫）、后来带取消令牌的请求又注册了 strand 服务，
  销毁时 strand 服务先死，守卫析构函数随后销毁带 strand 执行器的空闲连接 → UAF。
- 该 UAF 只在某些模块组合下出现，是因为需要那个 io_context 同时有：守卫已注册 + 之后注册了 strand
  服务 + 池里留有使用 strand 执行器的空闲连接。

### 2.2 testStandaloneSessionServerIO 断言失败

- 断言：`ViewHistory::append` 的 `assertIoThread()`（`mutable state must only be accessed on the
  bound io thread`）。
- 用例结构：`RuntimeHarness` 给 `agent->ioCtx` 单独线程；测试协程在测试框架的线程上跑。
  用例用 `endpoint->submitLocalMessage` 投递输入，等 `lastAssistantContent` 非空后收尾：
  ```
  endpoint->shutdownSessions();
  waitUntil([&] { return !endpoint->hasActiveWork(); });
  co_await agent->shutdownAsync(...);
  harness.shutdown();
  ```
- 问题一：`shutdownSessions()` 调 `stopAll()` 把会话运行时从登记表移到退役列表，
  `hasActiveWork()` 只遍历登记表，立刻返回 false；这个等待没有起到作用。
- 问题二：看到回答正文时轮次可能还在做收尾（`turnActive` 还要过一会儿才清）。此时
  `shutdownSessions()` 触发取消，轮次走到错误分支；`harness.shutdown()` 停掉 io 线程后，队列里可能
  还有未执行的协程恢复。测试线程释放 host 时 `HostEndpoint::~HostEndpoint` →
  `shutdownSessionsAndDrain()` 在测试线程上 `ioCtx_->restart()` + `poll_one()`，把轮次协程恢复到
  错误线程，`session->appendViewMessage` 触发 io 线程断言。
- 问题三：`shutdownSessions()` 等端点操作应从绑定的 io 线程发起，用例原来直接在测试线程调用。

### 2.3 验证过程中发现的其它不稳定用例

- `testRuntimeLifecycle` init 失败分支：`failed_` 在 `finishMain()` 之前置位，`waitUntil(failed)` 返回时
  `running()` 可能还是 true，后面 `XX_TEST_EXPECT_FALSE(runtime->running())` 偶发失败（80 次里 1 次）。
- `test_plugin_executor` 的 `test_callback_budget`：`runPluginDispatch` 先
  `stats->overBudget.fetch_add(1)`，再调 `notePluginCallbackOverBudget` 更新诊断记录；用例只等计数
  到 3 就读 `overBudgetTop`，可能读到记录仍为 2（本次验证时复现 1 次，之前也出现过）。

## 3. 方案

1. `HttpPoolContextGuard` 的清理从析构函数移到 `shutdown()` 重写：
   - `execution_context::~execution_context()` 先 `service_registry_->shutdown_services()` 对全部服务
     调用 `shutdown()`，再 `destroy_services()` 销毁服务对象；在 `shutdown()` 阶段清理时所有服务对象
     都还在，销毁 socket / 定时器不会碰到已释放的服务
   - 析构函数保留一次 `dropContext` 调用，覆盖绕过 `shutdown()` 直接 `destroy()` 的路径；此时
     空闲连接已被 `shutdown()` 清空，是一次空操作
   - 更新 `HttpPoolContextGuard`、`dropContext`、`createConnection` 的注释，说明新的清理时机
2. 测试侧新增 `shutdownSessionsOnIo(agentEx, endpoint)`：在 agent io 线程上等 `!hasActiveWork()`、
   调 `shutdownSessions()`、再等 `!hasRunningSessions()`（1ms 定时器轮询，超时 20s）；出错时返回
   false，用例断言它返回 true
   - `testStandaloneSessionServerIO` 收尾改调这个辅助函数，然后 `agent->shutdownAsync` + `harness.shutdown`
3. `testRuntimeLifecycle` init 失败分支等待 `runtime->failed() && !runtime->running()`
4. `test_plugin_executor` 预算用例等待 `overBudget == 3` 且 `overBudgetTop(1)[0].count == 3` 后再继续

## 4. 边界与兼容

- 只改 `cxx_utilxx` 子模块的实现文件与测试文件；接口、配置、协议都不变。
- `HttpPoolContextGuard::shutdown()` 的清理内容与原来构造函数里的完全一致（释放该上下文的空闲连接、
  摘掉该上下文的排队等待者并取消其定时器）。
- `cxx_utilxx` 是自研子模块：先在子模块提交，再在主仓库提交子模块指针更新。
- 未改 boost 源码；测试用的 PDB 副本只影响 build 目录，不入库。

## 5. 验证

- 构建：`agent/script/windows_debug_build.bat --quick all`（改动后重建库、客户端与测试）；
  `cxx_utilxx` 目标单独增量编译并安装后由上面的脚本重新链接。
- `local_host_runtime` 连续运行 50 次全部通过（修复前 20 次崩 3 次）。
- `plugin_executor` 连续运行 30 次全部通过。
- 复现 ASan 的模块组合（`mcp` 到 `memgrowth` 去掉 `remote_agent` 等，46 个模块）退出码 0。
- 全量 `agentxx_test -f --log-level warn`：`failed=0` 且退出码 0。
- `boundaries` 通过；改动文件 LF。

## 6. 风险

- 服务 `shutdown()` 阶段销毁 socket：此时 `win_iocp_io_context` 已停止，但服务对象与 socket 服务都在；
  销毁走的是 `win_iocp_socket_service_base::destroy`（关闭句柄、释放实现），不依赖事件循环运行。
  风险低；已验证相关模块与全量测试。
- 测试辅助 `shutdownSessionsOnIo` 把等待放在 harness io 线程上，若驱动循环卡住会在 20s 后返回 false
  并让断言失败，不会静默通过。
