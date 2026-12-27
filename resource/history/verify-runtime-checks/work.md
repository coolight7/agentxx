# 实施记录：受检模块运行时检查完善

## 步骤 1：运行时检查入口（`verify::runtime`）

新增 `agent/lib/include/agentxx/verify/runtime.h` 与 `agent/lib/src/verify/runtime.cpp`：

- `kRuntimeChecks`（`AGENTXX_VERIFY_RUNTIME != 0`，宏未定义时按 0）；
- `CheckLevel {Low, Medium, High}`、`CheckAction {Warn, Assert}`、`RuntimeOptions{level, action}`，
  默认「中 + 警告」，两个原子量存当前选项（启动时写一次，读方不加锁）；
- `levelEnabled(level)`：`level <= options.level`，低 ≤ 中 ≤ 高；
- `check(level, what, subject, code)`：判定码不是 `Ok` 且等级执行时，按处理方式记
  `XX_LOGW`（`[verify] <what> refused: <subject> code=<码>`）或 `XX_LOGE` 后断言失败；
- `checkf(level, what, code, fmt, args...)`：模板版本，主题只在要报告时才格式化；
- `reportMismatch(level, what, subject, detail)`：核对不一致，日志
  `[verify] <what> mismatch: <subject> (<detail>)`；
- 断言失败的默认动作是 `std::abort()`；`setAssertHandler` 给测试换回调（回调返回后调用方
  照常继续，相当于软断言）；
- `checkLevelFromText` / `checkActionFromText`（大小写不敏感）与 `checkLevelName` /
  `checkActionName`，给配置解析与日志用。

## 步骤 2：编译开关

- `agent/CMakeLists.txt`：在 `XX_IS_DEBUG_D` / `XX_IS_RELEASE_D` 归一之后加
  `option(AGENTXX_VERIFY_RUNTIME_CHECKS ...)`，Release 默认 OFF、其余（含 Debug）默认 ON；
  加进 `_AGENTXX_COMMON_CMAKE_ARGS` 传给 lib / client / test 三个嵌套工程。
- `agent/lib/CMakeLists.txt`：未传入时按 `XX_IS_RELEASE_D` 补默认；对
  `_AGENTXX_USAGE_TARGETS`（OBJECT + shared + static）加
  `PUBLIC AGENTXX_VERIFY_RUNTIME=1/0`，随安装的 `agentxx_static` / `agentxx_shared` 导出给
  消费方（库、测试、客户端同一个取值）。
- 接入点整块写在 `if constexpr (verify::kRuntimeChecks)` 里，关闭时模块调用与上报都不参与
  编译。

## 步骤 3：两个配置键

- yaml `verify.check_level`（low / medium / high，默认 medium）、`verify.on_fail`
  （warn / assert，默认 warn），归属服务端；
- `agent/client/include/agentxx-client/config_loader.h`：`YamlVerifyConfig` 段；
  `agent/client/src/config_loader_sections.{h,cpp}`：`parseVerifySection`（非法值记
  `[Config] Warning: unknown verify.check_level ...` 并保留默认）；
  `agent/client/src/config_loader.cpp`：调 `parseVerifySection`；**并把 `verify` 加进
  `isKnownTopLevelKey`**（否则合并时整段被当作未知顶层键丢掉）；
- `agent/lib/include/agentxx/agent/config_map.h`：`kVerifyCheckLevel` / `kVerifyOnFail`；
- `agent/client/main.cpp` 的 `applyServerRuntimeConfig`：读到两个值后调
  `verify::setRuntimeOptions`（进程启动一次）；
- `agent/test/core/test_config_keys.cpp` 登记两个键，用
  `AGENTXX_UPDATE_CONFIG_KEYS=1 agentxx_test config_keys` 重新生成
  `agent/schema/config-keys.json` 与 `docs/zh-cn/design/config-keys.md`。

## 步骤 4：接入点改造

所有判定码上报改走 `verify::check` / `verify::checkf`，整块包在
`if constexpr (verify::kRuntimeChecks)` 里，`what` 统一写成 `"<模块> model <操作>"`（工具调用
是 `toolcall verify <操作>`）。改的文件：

写法：整段只有检查的函数（EventHub 的几个 `verify*`、订阅模块的两个辅助函数、
`SessionTurnScope::finish` 的模型部分、工具调用的五个匿名函数、插件挂载的 7 个
`extension*`、`ExtensionLease` 构造、`writeSessionJournalEvent` 的模型部分）把正文放进
`if constexpr (verify::kRuntimeChecks) { ... }`；要给出返回值的（`writeSessionJournalEvent`、
`extensionBeginMount`、`extensionAcquireLease`）关闭时直接返回原结果。
用 `if constexpr (!kRuntimeChecks) { return ...; }` 提前返回的写法在关闭的构建里会引出
MSVC C4702（“无法访问的代码”），一轮 Release 构建就上百条，所以统一改成上面的写法。

改动清单：

`event/hub.cpp`、`agent/async_work.cpp`、`agent/context.cpp`、`agent/agent_runner.cpp`、
`agent/session_store_hooks.cpp`、`agent/io/session_endpoint.cpp`、`middlewares/permission.cpp`、
`middlewares/summarization.cpp`、`nodes/toolcall.cpp`、`plugin/plugin_manager_lifecycle.cpp`、
`plugin/plugin_mount.cpp`（删掉未用的匿名命名空间）、`event/event_bus.h`（`publish` 抽出
`dispatchOne`，计划检查整段进 `if constexpr`，关闭时直接按快照顺序派发）、
`plugin/extension_lease.h`。

## 步骤 5：EventHub 状态核对

- 中（每次转移之后，`verifyReconcileRecord`）：EventHub 记录的 `rec.state`（`Open` ↔ 模块
  `Open`，`Ended` / `Expired` ↔ 模块 `Ended`，模块 `Removed` 算不一致）与跟踪中的等待
  （`verifyWaitId` ↔ 模块 `wait == Pending`）；
- 高（`sweepExpired` 末尾，`verifyReconcileAll`）：遍历 `records_`，逐条核对状态与等待并比
  定时源（`timers_` 里有没有这条记录 ↔ 模块 `timerArmed`），再报模块里缺了哪条记录
  （只在模块表装得下全部记录时报，避免表满导致的误报）。

## 步骤 6：核对与全量测试暴露的差异（已处理）

1. **重复登记 `define`**：产品可改归属、放宽发布名单（只升不降），模型的 `define` 不能改
   已有记录；`verifyDefineRecord` 发现归属或名单变了就按 `remove → forget → define` 重新
   对齐，并把已结束状态（`end`）与跟踪中的等待（`watch`）按产品当前状态补回。`RecordEntry`
   增加 `verifyMask` 用来比较。
2. **非 owner 结束事件**：产品按 `mayPublish`（含发布名单）放行，模型只允许 owner
   （`only_owner_can_end`）；接入点改成以记录归属身份调 `end`，核对状态转移
   （开着才能结束）。
3. **收件箱记账**：模型一次认领整个队列，产品是一条一条取的。改成：取到一条输入时记
   `enqueue_input(1)` → `claim_input()`，写完已投递状态 `commit_claim()`；放弃一条没认领的
   输入记 `enqueue_input(1)` → `claim_input()` → `drop_claim()`；受理与恢复不记模块。
4. **取消之后的中断应答**：`resolve_interrupt` 返回 `Stale` 是预期结果（`cancel` 已清掉
   位置）；按预期值比较，与预期不同才上报。
5. **订阅模块重放区间核对**：模型的已发布序号只跟着发给这条连接的 delta 走（断开期间
   会话照常产出 delta），所以只在「已发布序号 = 重放缓冲最新序号」时比对 `replay_request`
   的区间与实际补发的 delta（并比 lo / hi）；重放出去的 delta 也记到这条连接的已发布序号
   上；`DeltaReplayBuffer` 增加 `newestSeq()`。
6. **重复定时器**：`fireTimer` 触发后，产品把重复定时源留在表里接着触发，模块侧要重新
   `arm_timer`（原来第二次触发会判 `Stale`）。

## 步骤 7：Lean 向量生成器与 C++ 回放

- `agent/test/lean/GenVectors.lean`：新增记录表辅助（`RecTable` / `tableGet` / `tablePut` /
  `tableDel` / `pickKey` / `freshKey`）与 `runM1` / `runM3` / `runM4` / `runM5` / `runM6`，
  每段 600 步、两个种子（12345、987654321）；`main` 写六份向量文件。生成器按表规则选键
  （多数时候挑已有的键，偶尔给新键，表满时走 `freshKey`），并按当前状态挑操作让转移能
  走到深处（M1 的轮次/步骤/流式/压缩、M5 的挂载阶段、M6 的关注状态、M4 的等待与定时器）。
- 生成的文件（`agent/test/fixtures/state_machine/`）：`m1_session_vectors.txt`、
  `m3_task_vectors.txt`、`m4_event_vectors.txt`、`m5_extension_vectors.txt`、
  `m6_subscriber_vectors.txt`；`m2_tool_vectors.txt` 内容未变。
- M3 / M4 / M5 / M6 的模型是单个记录，C++ 侧是容量 4 的表：生成器自己判重复与表满，
  记录不存在时输出 `unknown`，`forget` 按 C++ 的规则模拟（M3 要 `pruned`、M4 要
  `removed`、M5 要 `destroyed`、M6 要已断开）。
- `agent/test/core/test_state_machine.cpp`：新增 `replayVectorFile`（通用读行器）、
  `argU32` 与五个 `replayMxVectors()`，在 `testStateMachine()` 里逐个调用；
  向量里出现过的判定码覆盖了全部 16 个值（含 `pairingBroken`、`notDrained`、`full`）。

## 验证

- 构建：`agent/script/windows_debug_build.bat --quick`（lib + test，最后一次全部改动之后
  重建）exit 0；`--quick lib`、`--quick test` 也分步过。
- 编译开关关闭的构建（Release 默认路径）：把 nested lib 的 `CMakeCache.txt` 与
  `cpm-package-lock.cmake` 复制到临时构建目录 `agent/build/windows-debug/verify-off-check`，
  `cmake -S agent/lib -B <dir> -DAGENTXX_VERIFY_RUNTIME_CHECKS=OFF` 后
  `cmake --build <dir> --config Debug --target agentxx_static` 通过，`AGENTXX_VERIFY_RUNTIME=0`
  进到每个编译单元，改动过的编译单元（hub / session_endpoint / toolcall /
  plugin_manager_lifecycle / agent_runner / session_store_hooks）没有警告。验证完删掉临时目录
  （它配置时会在源码树里生成一个 `agent/ep/`，一并删掉）。
- `agent/script/lean_check.ps1`：lake build 0 error 0 warning，生成六份向量文件；
  `-Check` 通过。
- `agentxx_test state_machine`：passed=7326 failed=0（含五份新向量 5×1200 行）。
- 重新生成配置键后 `agentxx_test config_keys`：passed=214 failed=0（含 `verify.check_level` /
  `verify.on_fail` 两条）。
- `agentxx_test boundaries`：passed=26 failed=0。
- 批量跑 25 个模块（state_machine、config_keys、boundaries、event_*、async_*、
  session_persistence、session_admin、session_sync、input_delivery、summarization、cancel、
  race_guards、toolcall_parallel、agent、permission）：Total passed=10854 failed=0，日志里没有
  `[verify] ... refused` / `mismatch`（只剩 `state_machine` 里断言处理测试自己产生的 3 条
  `[Error] [verify] test ... (assert)`）。
- 改完接点写法（整段放进 `if constexpr`）后再跑一轮，共 33 个模块（上面 25 个再加 events、
  event_stream、plugins、plugin_host_mount、plugin_executor、plugin_dispatch、plugin_cleanup、
  plugin_broadcast）：Total passed=12559 failed=0，同样没有 `[verify]` 报告。
- `remote_agent` 单独跑：passed=409 failed=4，四项都是下面说的既有失败，没有新增
  （这四项后来单独修了，见文末）。

## 未完成与遗留

- 无。
- 全量测试（修复后）：`agentxx_test --log-level warn` → Total passed=55407 failed=0 skipped=0。

## 后补：`remote_agent` 的四项失败已修复

提交 `6a680b95`（`测试: 中断展示行用例给会话绑上端点适配口`）：

- 现象：`test_session_controller_interrupt_row_lifecycle` 等不到中断行的插入增量与覆盖增量
  （`agent/test/core/test_remote_agent.cpp` 第 888、898、933、945 行）。
- 原因：`5100b145` 把展示增量改成由 `ViewHistory` 在写入生效后发出，
  `Session::emitViewDelta` 需要 `session->io`（产品里由 `BaseAgent::runTurnAsync`
  在轮次开始时设成端点的适配口）；这个用例不跑轮次，直接调 `rt->handleInterrupt(...)`，
  会话的 `io` 为空，增量被丢掉。
- 处理：用例里建好会话后加一行 `sess->io = rt->ioAdapter();`（与 `test_event_bridge.cpp`
  里 `session->io = io` 的做法相同），让它对应产品里询问时的状态；产品代码没改
  （询问只会从 `session->io` 上的处理器进来，轮次进行中 io 一定有值）。
- 复测：`agentxx_test remote_agent` → passed=418 failed=0；全量 `agentxx_test --log-level warn` →
  Total passed=55407 failed=0 skipped=0。
