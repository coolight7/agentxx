# 实施记录

## 进度
- [x] 复现 ASan 退出报错；同步 PDB 后定位到 `strand_executor_service` 服务对象被先释放
- [x] 修复 `cxx_utilxx` 的 `HttpPoolContextGuard` 清理时机（子模块提交 `71f8942`）
- [x] 修复 `testStandaloneSessionServerIO` 收尾（在 agent io 线程等轮次与驱动循环结束）
- [x] 修复 `testRuntimeLifecycle` init 失败分支与 `test_plugin_executor` 预算用例的等待条件
- [x] 验证：`local_host_runtime` 50 次、`plugin_executor` 30 次、half2 46 个模块退出码 0
- [x] 全量测试 `passed=56123 failed=0`，退出码 0；`boundaries` 通过

## 第一步：ASan 退出报错
- `exec/agentxx_test.pdb` 是旧文件，ASan 栈符号化错乱（帧名落在无关用例上）；把嵌套构建的
  `Debug/agentxx_test.pdb` 复制到 `exec` 后栈正确
- 真实调用链：`main` 的 `io_context` 析构 → `service_registry::destroy_services` →
  `HttpPoolContextGuard::~HttpPoolContextGuard` → `dropContext` 销毁空闲 `PooledConnection` →
  socket 的执行器（strand）析构 → `strand_impl::~strand_impl` 访问已释放的 `strand_executor_service`
- 原因：asio 服务后注册先销毁；守卫在首次建连时注册，之后带取消令牌的 `requestAsync` 才注册
  `strand_executor_service`，销毁时后者先被释放

## 第二步：连接池守卫修复
- 改 `agent/third_party/cxx_utilxx/src/http_client.cpp`：`HttpPoolContextGuard` 增加 `shutdown()`
  重写并在其中 `dropContext`；析构函数保留一次调用（`shutdown` 阶段已清空，变成空操作）；相关注释同步
- 子模块提交 `71f8942` `HTTP: 连接池在 io_context 的 shutdown 阶段释放空闲连接`；主仓库提交
  `33440adc` 更新子模块指针
- 验证：half2 子集（46 个模块）修复前 `EXIT=1` 且报 ASan heap-use-after-free，修复后
  `passed=7954 failed=0`、`EXIT=0`

## 第三步：testStandaloneSessionServerIO
- `agent/test/core/test_local_host_runtime.cpp` 新增 `shutdownSessionsOnIo`：在 agent io 线程上
  先等 `!hasActiveWork()`，调 `shutdownSessions()`，再等 `!hasRunningSessions()`（1ms 定时器轮询，
  20s 超时；超时返回 false）
- 用例收尾改用它；不再在测试线程直接调端点停机，也不再依赖停机后恒为 true 的 `!hasActiveWork()` 等待
- 验证：修复前单模块 20 次崩溃 3 次；修复后连续 50 次全部通过

## 第四步：验证中发现的其它竞争
- `testRuntimeLifecycle`：init 失败分支改为等 `runtime->failed() && !runtime->running()`（原因：
  `failed_` 先于 `finishMain()` 置位；修复前 80 次里失败 1 次）
- `test_plugin_executor`：预算用例改为等 `overBudget == 3` 且 `overBudgetTop(1)[0].count == 3`
  （原因：计数先自增、诊断记录随后更新；half2 验证时曾读到 2）；修复后单模块连续 30 次通过
- 主仓库提交 `a7d1434e` 包含这两处测试改动

## 验证
- 构建：
  - `agent/script/windows_debug_build.bat --quick all` 通过；`cxx_utilxx` 目标先增量编译并安装，
    再由 quick 构建重新链接
  - 完整构建 `agent/script/windows_debug_build.bat` 通过（EXIT=0；结尾复制 `exec` 到
    `windows-debug-output` 因 Agentxx 正在运行占用文件失败，脚本按约定忽略）
  - 完整构建后的 `exec/agentxx_test.exe` 抽样 `remote_agent local_host_runtime plugin_executor
    control_info`：`passed=1339 failed=0`，退出码 0
- 测试：
  - `local_host_runtime` 连续 50 次：全部通过
  - `plugin_executor` 连续 30 次：全部通过
  - half2 子集 46 个模块：`passed=7954 failed=0 skipped=0`，退出码 0
  - 全量 `agentxx_test -f --log-level warn`：`passed=56123 failed=0 skipped=0`，退出码 0
  - `boundaries`：`passed=26 failed=0`
- 文件行尾：改动文件 `w/lf`；`git diff --check` 无输出

## 遗留事项
- `cxx_utilxx` 子模块提交 `71f8942` 只在本地，需要随主仓库一起推送
