# 工作记录：受检模块防漂移、运行时核对扩面、模型证明加强

## 2026-12-28 A1 / A2 模型清单与接入点覆盖（提交 a280aeff）

- 新增 `agent/test/lean/AgentxxVerify/Schema.lean`：从 Lean 环境导出判定码、枚举、结构字段、
  操作名，`GenVectors` 写到 `agent/test/fixtures/state_machine/schema.txt`。
- `agent/test/core/test_state_machine.cpp`：
  - `testVerifySchema()`：读 `schema.txt` 与 C++ 声明表（字段 offsets、枚举项、操作名）双向对照；
  - `testVerifyCoverage()`：扫 `agent/lib/{src,include}`（跳过 `verify/`）找每个操作的调用点，
    找不到的必须列在 `kNotWired`（8 项，带原因），清单与扫描结果必须一致。
- 验证：`lake build` 0 error 0 warning；`lake exe gen_vectors` 重新生成后其它向量逐字节不变；
  `agentxx_test state_machine` passed=7586 failed=0。

## 2026-12-28 A3 向量参数化、按操作求值与失败序列缩短（提交 cae55486）

- `GenVectors.lean`：
  - `gen_vectors <输出目录> [--seed N]... [--steps N] [--m2-steps N] [--expects <操作文件>]`；
  - 新增各模块的操作行求值（`m1Eval` … `m6Eval`、`evalOps`），`--expects` 时写 `expects.txt`；
  - `report` 拆出 `outcomeText`（行为不变）。
- `test_state_machine.cpp`：
  - 各模块回放 lambda 提成求值器（`M1Eval` … `M6Eval`，共同基类 `LineEvaluator`），
    回放函数与 `--verify-eval` 共用同一份代码；
  - `replayVectorFile` 记录当前段，首次不一致时写
    `<临时目录>/agentxx_verify_repro_<模块>.txt`（可直接喂给 shrink）；
  - `runVerifyEval()` 打印 `<op> | <实际结果>`，由 `test.cpp` 的 `--verify-eval` 隐藏模式调用。
- 脚本：`lean_check.ps1` / `.sh` 加 `-Seed` / `-Steps` / `-M2Steps`（`--seed` / `--steps` /
  `--m2-steps`）；新增 `agent/script/verify_shrink.ps1` / `.sh`（ddmin，两边各算一遍）。
- 验证：
  - 六份向量的操作序列喂给 `gen_vectors --expects`，结果与原向量预期逐行一致（6812 行）；
  - 同一批操作序列喂给 `agentxx_test --verify-eval`，与 `expects.txt` 逐行一致（6812 行）；
  - `verify_shrink.ps1`：无失败时直接报「两边结果一致」；用改写输出的假 exe 触发不一致，
    10 步序列缩到 2 步（`submit 1` / `admit 1`）并打印不一致行；
  - `sh -n` 两个 `.sh` 通过；`lean_check.ps1 -Check` 通过。

## 2026-12-28 B4 / B5 记录级核对扩面与计数进诊断包（提交 d0d804c4）

- `verify/runtime.h` / `runtime.cpp`：`RuntimeStats{refused, mismatches}` 与
  `runtimeStats()` / `resetRuntimeStats()`，`check` / `reportMismatch` 里累加（编译开关关掉时不计）。
- `diagnostics.cpp`：诊断包加 `## verify checks` 段（`compiled_in` / `level` / `action` 与
  `refused` / `mismatches`）。
- 记录级核对（中）与全表核对（高）：
  - `async_work.cpp`：任务提交、启动、结束、取消后核对 `st` / `delivery` / `claimed` / `pruned`，
    收尾处遍历 `entries_` 全表核对并检查模块里多出来的记录；
  - `session_endpoint.cpp`：发布与重放后核对 `publishedSeq`，关注后核对 `attached` / `watermark`，
    宽限到点时（高）核对全部订阅者记录与产品关注集合是否一致；
  - `plugin_mount.cpp`：挂载开始、封存、卸载后核对 `mnt` / `regs` / 插件表的挂载标记；
  - `context.cpp`：流式视图开始、结束、清除后核对模型的 `streamOpen`。
- 验证：`windows_debug_build.bat --quick` 无错；13 个相关测试模块 passed=10368 failed=0；
  临时把默认核对等级改为 High 重跑 21 个模块，没有真实不一致；`state_machine` 计数断言通过；
  `observability` 断言诊断包含 `## verify checks` 与计数行。

## 2026-12-28 C6 记录表模型与表级操作（Lean）

- 新增 `agent/test/lean/AgentxxVerify/Table.lean`：参数化记录表 `Table R`（容量、键、记录），
  `get` / `has` / `put` / `del` / `insert` / `keys` / `KeysUnique` / `RecordsInv` / `forgetIf` /
  `step`，以及以下证明：
  - 插入：`records_of_insert_ok`、`get_of_insert_ok`、`insert_duplicate_eq`、`insert_full_eq`、
    `size_insert_ok`、`size_le_cap_of_insert_ok`、`keys_unique_of_insert_ok`、
    `records_inv_of_insert_ok`；
  - 原地更新：`get_put_self`、`keys_put_of_has`、`size_put_of_has`、`records_inv_put`、`cap_put`；
  - 删除：`get_del_self`、`has_del_self`、`size_del_le`、`keys_unique_del`、`records_inv_del`、
    `get_del_ne`、`forgetIf_*`（删除只在条件成立时发生、删除只删目标键、别的键不受影响）；
  - 表内转移：`step_none` / `step_some` / `step_records_inv` / `step_keys_unique` /
    `step_size_le_cap`。
- 新增 `agent/test/lean/AgentxxVerify/TableOps.lean`：M3 / M4 / M5 / M6 的表级操作与证明：
  - `M3Table`：`submit`（`Table.insert`）、`forget`（`Table.forgetIf`，条件是 `pruned`），
    记录级不变式 `pruned = true → 终态`；
  - `M4Table`：`define`、`forget`（条件 `ev == removed`），记录级不变式 `defined = true`；
  - `M5Table`：`load`、`forget`（条件 `inst == destroyed`），记录级不变式
    `stopped / destroyed → 挂载是 idle / released`；
  - `M6Table`：`attach`（记录在表里就更新，不在表里且没满就插入）、`forget`（条件 `!attached`），
    记录级不变式是 `True`（关注序号与缓冲起点可由调用方任意设置）。
  每个模块都有 `*_ok_size_le` / `*_ok_keys_unique` / `*_ok_records_inv` 与 `forget_*`，
  以及每个单记录操作保持记录级不变式的引理（`*_recordOk`）。
- `GenVectors.lean`：去掉手写的 `RecTable` / `tableGet` / `tableHas` / `tablePut` / `tableDel`，
  改用 `Table` 与 `M3Table` / `M4Table` / `M5Table` / `M6Table` 的操作。
- 验证：`lake build` 0 error 0 warning；`lean_check.ps1` 重新生成的 6 份向量与 `schema.txt`
  逐字节不变（`git status` 无改动）；用 `gen_vectors --expects` 重算 M1 / M3 / M4 / M5 / M6
  与向量预期逐行一致（1202 行每份）；`agentxx_test state_machine` passed=7590 failed=0；
  `agentxx_test boundaries` passed=26 failed=0。

## 2026-12-28 C8 判定码规范定理（Lean）

- 新增 `agent/test/lean/AgentxxVerify/Spec.lean`：每个模型操作一条 `<操作>_code` 定理，
  左边是操作的判定码，右边照抄模型里的条件分支（守卫成立返回 `.ok`，不成立返回模型里
  写的拒绝码），按模块分命名空间（`M1Spec` / `M2Spec` / `M2PolicySpec` / `M3Spec` /
  `M4Spec` / `M5Spec` / `M6Spec`），共 86 条；两个辅助引理 `ite_snd` / `ite_snd2`
  把条件分支的结果投影到判定码。
- 不返回判定码的操作另写取值规范：`M3.deliverRoute`（`deliverRoute_spec`）、
  `M6.replayRequest`（`replayRequest_spec`）、`M2Policy.checkPath`（`checkPath_spec`）；
  `M1.cancel` 与 `M2.cancel` 只返回新状态（后者还返回结果列表），文件头记明没有单一判定码。
- 验证：`lake build` 0 error 0 warning。

## 2026-12-28 C7 可达状态不变式与单调性（Lean）

- 新增 `agent/test/lean/AgentxxVerify/Reach.lean`：每个模块定义 `Reachable`（从初始状态经
  模型操作能到达的状态）与状态不变量 `Inv`，证明 `reachable_inv`：
  - M1：`stepOpen` 开着时轮次一定在进行；`inboxClaimed > 0` 时认领一定开着；
    另证 `openSession` 成功后 `writerEpoch` 不比原来小、`cancel` 使 `writerEpoch` 不减
    （其余操作不改 `writerEpoch`）；
  - M2：复用 `M2Tool.lean` 的 `Inv` 与 `inv_*`（位置不变量）逐操作归纳；
  - M2Policy：`fullAuth = true` 时 `resolvedAsk` 一定记着某个询问编号；
  - M3：复用 `M3Table.RecordOk`（已回收的任务在终态）与 `*_recordOk` 逐操作归纳；
  - M4：有等待记录的事件一定登记过（`wait = .none ∨ defined = true`）；
  - M5：收到清理应答之后挂载处于已释放（`cleanupReceipt = true → mnt = .released`），
    并证 `beginMount_gen_mono`：`gen` 只增；
  - M6：`Inv` 为 `True`（关注序号与缓冲起点可被调用方任意设置，没有字段关系在所有操作下
    成立），`publishedSeq` 的单调性逐操作给出：`publish_publishedSeq_mono` 只增，
    其余 6 个操作为 `*_publishedSeq` 定理保持不变。
- 验证：`lake build` 0 error 0 warning；`lean_check.ps1 -Check` 测试向量与仓库一致；
  `agentxx_test state_machine` passed=7590 failed=0；`agentxx_test boundaries` passed=26 failed=0。

## 2026-12-28 D1 接入任务投递去向与订阅确认（commit 5366d8c4）

- `agent/lib/src/agent/async_work.cpp`：新增 `taskRouteName()` 与 `verifyTaskRoute()`；
  完成投递（`finishEntry` 第二段）在锁内调 `taskModule_.deliver_route(taskId)` 并按产品
  实际去向（交给等待方 / 写回会话 / 只发事件）核对。两处已知差异跳过：
  `modelRoute==ToWaiter && woken==0`（等待方离开，模型不清 `hasWaiter`）、
  `productRoute==EventOnly && resultClaimed`（取消的任务被接管，模型只允许完成态取走）。
- `agent/lib/src/agent/io/session_endpoint.cpp`：新增 `verifySubscriberAck()`；
  `sendFocusState` 的已连接分支在 `focus.lastSeq` 落在已发布范围内时调
  `subscriberModule_.ack(subId, focus.lastSeq)` 并核对；超出已发布序号时跳过。
- `agent/test/core/test_state_machine.cpp`：`kNotWired` 删 `Task.deliverRoute`、
  `Subscriber.ack`。

## 2026-12-28 D2 接入权限模式、判定代次、路径结论与工具询问结果（commit 1c778c40）

- `agent/lib/src/middlewares/permission.cpp` / `permission.h`：
  - 权限模式登记/切换：`selectPolicyMode` 按模式编号 `register_mode` / `unregister_mode` /
    `set_mode` 并核对模式代次前进；`applyPermissionMode` 设置 `noRuleOperator`
    （Pass→ALLOW / Deny→DENY / AllAsk,Ask→INTERRUPT）；析构时注销自己登记的模式；
    `inheritRuntimeStateFrom` 复制父当前模式。
  - 判定代次：`checkToolPermission` 两处 `decide` 后记录会话的判定代次；
    `onToolcallArgsAfterApprovalFunc` 用 `check_decision` 核对参数修正之后的授权仍有效。
  - 路径结论：`explainTarget` 拆成 `explainTargetRaw` + 包装，包装按
    `policy_.check_path(blocked, inRoot, true)` 核对可对应的两种结论（被拒→Deny、
    根内→Allow，根外不核对）。
  - 询问结果：`checkTargetPermission` / `requestPermission` 经 `PermissionAskInfo*`
    返回是否询问与询问结果（`AllowedOnce` / `Rejected`），无上下文/无总线/无应答者时记
    `Unavailable`。
- `agent/lib/src/agent/base_agent.cpp`：`initMiddleware` 改用 `applyPermissionMode` 设置模式。
- `agent/lib/src/nodes/toolcall.cpp` / `toolcall.h`：`PreparedToolCall` 记录询问信息；
  按询问是否发生、是否允许、是否被短路分别走 `askAllowedCall` / `askRejectedCall` /
  `grantCall` / `denyCall` 模型调用（`decide` + `resolve_ask`）。
- `agent/test/core/test_state_machine.cpp`：`kNotWired` 清空（8 项全部接入）；
  `kNotWired` 改成空 `std::array`（MSVC 不允许零长数组）。

## 2026-12-28 D3 记录级核对补到工具、权限、会话、任务、事件、扩展与订阅（commit c1868b41）

- `toolcall.cpp`：`verifyToolCallPhase`（中，核对 `phase_of`）、`verifyToolSlotsFree`
  （高，步结束后全部位置回到空闲）。
- `permission.cpp`：模式登记/注销后核对模式代次前进。
- `context.cpp`：`verifySessionStreamFinalized`（流式定稿后 `streamOpen=false` 且
  `pending`、`pendingCount==1`）；`restoreSessionFrom` 的 `open` 后核对进度。
- `session_store_hooks.cpp`：提交 / 归还后会话模型回到无待提交状态。
- `agent_runner.cpp`：`verifySessionTurn` 在开始/结束步骤、结束轮次、取消后核对轮次与步骤标志。
- `summarization.cpp`：`verifySessionCompaction` 在压缩开始 / 提交 / 放弃后核对压缩事务。
- `session_endpoint.cpp`：`verifySessionInbox` 在认领 / 提交 / 放弃认领后核对认领状态；
  重关注时核对 `retainedFrom`。
- `async_work.cpp`：任务记录核对补 `claimed`；`claim_result` 成功后置位；
  `register_waiter` 后核对 `hasWaiter`。
- `event/hub.cpp`：事件记录核对补 `defined` / `owner` / `publishMask`。
- `verify/extension_module` 加 `used_count()`；`plugin_mount.cpp` 的挂载记录核对补
  `inst` 与 `cleanupReceipt`；`PluginManager::verifyExtensionMountsAll()`（高，遍历挂载表）；
  `plugin_manager_lifecycle.cpp` 的 `extensionCompleteUnmount` 结束后调用。

## 2026-12-28 D4 分模块计数、断言模式回归入口与开销基准（commit 234a4640）

- `agent/lib/include/agentxx/verify/runtime.h` / `src/verify/runtime.cpp`：
  `CheckModule`（`session` / `toolcall` / `policy` / `task` / `event` / `extension` /
  `subscriber` / `other`）、`checkModuleOf()`（按 `what` 的第一个词归类）、
  `checkModuleName()`、`ModuleRuntimeStats`、`RuntimeStats::byModule`、
  `moduleRuntimeStats()`；上报时按模块累加，清零时一并清零。
  `checkf` / `check` / `reportMismatch` 的编译开关分支改成 `if constexpr (kRuntimeChecks)`
  并给参数加 `[[maybe_unused]]`，关掉时不再有不可达代码警告。
- `agent/lib/src/agent/diagnostics.cpp`：`## verify checks` 段的合计行之后按模块列出
  `- module <name>: refused=… mismatches=…`（只列非零模块）。
- `agent/test/test.cpp`：环境变量 `AGENTXX_VERIFY_CHECK_LEVEL`（low|medium|high）与
  `AGENTXX_VERIFY_ON_FAIL`（warn|assert）在测试入口覆盖运行时检查选项，
  断言模式下出现不一致直接中止进程。
- `agent/test/core/test_state_machine.cpp`：`testVerifyRuntime` 增加分模块计数、
  合计等于总数、清零、归类与模块名断言；`test_observability.cpp` 校验模块计数行。
- `agent/benchmark/bench_verify_runtime.h`（新）+ `benchmark_main.cpp`：新增
  `verify_runtime` 基准模块：`check` 的 Ok 快速返回与等级过滤、`SessionModule` 流式周期与
  收件箱周期、`ToolModule` 一次调用生命周期、`PolicyModule` 判定与代次校验；
  一次迭代做 64 次，并打印平均每次开销。
- `agent/lib/src/agent/async_work.cpp`：`verifyTaskRoute` 去掉未使用的 `mod` 参数
  （关掉检查的构建里 C4100 警告）。
- 验证：
  - `windows_debug_build.bat --quick lib test` 通过。
  - `state_machine` passed=7618、`observability` passed=119、`async_work` passed=146、
    `permission` passed=41、`toolcall_parallel` passed=58，均 failed=0，无 `[verify]` 警告。
  - 断言模式回归（`AGENTXX_VERIFY_CHECK_LEVEL=high` + `AGENTXX_VERIFY_ON_FAIL=assert`）跑
    16 个模块（state_machine、observability、permission、async_work、event_hub、
    summarization、agent、toolcall_parallel、cancel、input_delivery、local_host_runtime、
    event_delivery、event_stream、fake_provider、session_sync、session_persistence）：
    Total passed=10232 failed=0，没有触发断言。
  - `AGENTXX_VERIFY_RUNTIME_CHECKS=OFF` 临时构建（复制 nested lib 的 `CMakeCache.txt` 与
    `cpm-package-lock.cmake` 到 `agent/build/windows-debug/verify-off-check`，
    `cmake -S agent/lib -B <dir> -DAGENTXX_VERIFY_RUNTIME_CHECKS=OFF` 后编 `agentxx_static`）：
    exit 0，`verify` 相关编译单元无警告；验证后删除临时目录与生成的 `agent/ep/`。
  - `verify_runtime` 基准（Debug 构建，跑前系统 CPU 约 33%～38% 被别的进程占用，
    数据只作数量级参考）：`check` Ok 快速返回约 120 ns/次，等级过滤约 128 ns/次；
    `SessionModule` 流式周期（4 个转移）约 60 ns、收件箱周期约 40 ns；
    `ToolModule` 一次调用生命周期（7 个转移）约 761 ns；`PolicyModule` 判定加代次校验约 50 ns。

## 2026-12-28 D5 Lean 不变量与规范加强、Schema 覆盖与默认值对照（commit 8e7ea20f）

- 模型补漏：`M6Subscriber.lean` 加 `setRetainedFrom`（对应 C++ `SubscriberModule::set_retained_from`），
  并加进 `Schema.lean` 的 `opTable`；`GenVectors.lean` 的 `retain` 一律走
  `M6Table.setRetainedFrom`，不再直接改记录字段。
- `Spec.lean`：
  - M1 加 `cancel_spec` / `cancel_keeps_seq` / `cancel_keeps_rest`；
  - M2 的 8 个操作加完整结果规范 `*_outcome`（判定码、新签发凭据、标记、缺失列表、取消路由），
    `cancel` 加结果列表规范 `cancel_state` / `cancel_outs` / `cancel_outs_ok` /
    `cancel_outs_route_ne_none`（输出列表逐条对应仍在进行中的阶段位置、凭据、标记与路由）；
  - M6 加 `setRetainedFrom_spec` / `setRetainedFrom_code`。
- `Reach.lean`：
  - M1 第二组不变量 `Inv2`（`turnEpoch ≤ writerEpoch`、`pending = true ↔ 0 < pendingCount`、
    `callsSettled ≤ callsDeclared`、`claimOpen → 0 < claimGen`）与 4 条不可达结论
    （`unreachable_step_open_without_turn`、`unreachable_claim_without_gen`、
    `unreachable_turnEpoch_gt`、`unreachable_pending_mismatch`）；反例
    `reachable_committed_gt_last_exists` 说明 `committedSeq ≤ lastSeq` 不是不变量；
  - M2：`epoch` 初始 1 且只增（`cancel_epoch_advances`、`cancel_epoch_mono`，其余操作
    `*_epoch` 保持不变），`reachable_epoch_ge_one`、`unreachable_epoch_zero`；
  - M2Policy 不变量加 `decisionGen ≤ policyGen`，8 条代次单调定理，
    `unreachable_decisionGen_gt`；
  - M4 不变量加强（未登记过的记录 `ev = open`、`owner = 0`、`publishMask = 0`），
    `unreachable_wait_without_defined`、`unreachable_owner_of_undefined`；
  - M5 不变量加强（`mnt ≠ idle → 0 < gen`、`0 < leases → mnt ≠ idle`），
    `unreachable_mount_without_gen`、`unreachable_leases_on_idle`；
  - M6：`Reachable` 加 `setRetainedFrom`；`graceDone` 只增不减（`*_graceDone`、
    `expireGrace_graceDone`）；`grace_once_after_restart`；`setRetainedFrom_publishedSeq`；
    两个反例 `counterexample_watermark_gt_published`、
    `counterexample_grace_active_after_done`。
- `Table.lean` / `TableOps.lean`：`insert_not_ok_eq`、`insert_keeps`、`put_keeps`、`step_keeps`、
  `forgetIf_keeps`；M3 / M4 / M5 / M6 加表级 `Reachable` 与 `reachable_inv`（可达的表不超容量、
  键不重复、每条记录满足记录级不变式）；`M6Table.setRetainedFrom` 与
  `setRetainedFrom_reachable`。
- `Schema.lean`：导出 `spec <模块> <操作> <定理>` 与 `default <类型> <字段> <值>` 两类行；
  每个操作要有 `<操作>_code` 或 `<操作>_spec` 定理，没有的登记 `specExemptions`（目前只有
  `Tool.cancel`，由 4 条定理给规范），豁免过时、定理不存在或操作缺规范都让 `gen_vectors`
  失败；字段默认值支持布尔、自然数、空列表、none 与枚举构造子名。文件头清单与文档同步更新。
- `agent/test/core/test_state_machine.cpp`：
  - `kOps` 增 `Subscriber.setRetainedFrom`（`set_retained_from`）；
  - `testVerifySchema` 增三类检查：结构字段数与顺序要跟模型一致；模型导出的字段默认值要等于
    C++ 默认构造出来的记录字段（`FieldDecl` 多一列 `defaultText`，`XX_FIELD` 取
    `defaultTextOf(T{}.f)`，枚举按模型构造子名、模式来源按数值；两侧表示不同的字段登记在
    `kFieldDefaultSkips`，目前只有 `M5.Plan.active`）；每个操作至少一条规范定理，普通操作
    正好一条，豁免操作一组（`kSpecExempt` 与 Lean 的 `specExemptions` 对应）。
- 测试向量：`lean_check.ps1` 重新生成 `schema.txt`（+169 行）与 `m2_tool_vectors.txt`
  （取消结果为空的行去掉行尾空格）。
- 验证：
  - `lake build` 0 error 0 warning；`lean_check.ps1 -Check` 通过；
  - `windows_debug_build.bat --quick test` 通过；`agentxx_test state_machine` passed=7765 failed=0；
  - 反向验证（临时改 `schema.txt`）：改一条默认值、删一条 `spec` 行、调换两个字段，三种
    情况分别报 `[FAIL]`（默认值不一致、操作没有规范定理、字段顺序不一致），复原后 failed=0；
  - 种子 1..5 的扫描（`verify_scan.ps1`，17030 步）与种子 12345 / 987654321（6812 步）全部一致。

## 2026-12-28 D6 多种子随机扫描脚本（commit e62a71d8）

- 新增 `agent/script/verify_scan.ps1` 与 `.sh`：每个种子先 `gen_vectors` 生成向量文件，
  去掉每行的预期结果写出操作文件（首行 `module m1..m6`），再让 Lean 模型
  （`gen_vectors --expects`）与 C++ 实现（`agentxx_test --verify-eval`）各算一遍逐行比对
  （去掉行尾空白后比较）；不一致的序列存到输出目录，并调用 `verify_shrink` 缩到最短。
  默认 5 个种子（1..5）、600 步（M2 400 步）；参数 `-Seed` / `-Steps` / `-M2Steps` /
  `-TestExe` / `-Out` / `-MaxShrinkRuns` / `-NoShrink`（`.sh` 用 `--seed` 等小写形式）。
- `verify_scan.ps1`：`-Seed` 改成逗号分隔字符串再切分（`pwsh -File` 传数组参数不可靠，
  且原先 `$seed` 循环变量与 `$Seed` 参数大小写冲突，导致结尾统计打印成 1）。
- 验证：
  - `verify_scan.ps1` 默认参数：5 个种子 × 6 个模块共 17030 步全部一致；
    `-Seed 12345,987654321 -Steps 600 -M2Steps 400`：6812 步全部一致（与向量文件同序列，
    即模型预期、向量预期与 C++ 实现三方一致）；
  - `-Seed 21,22 -Steps 50 -M2Steps 30` 与 `-Seed 7 -Steps 150 -M2Steps 100` 通过；
  - `verify_shrink.ps1` 对一致序列仍报「两边结果一致，没有可缩短的失败」；
  - `bash -n agent/script/verify_scan.sh` 通过（Linux 上未实际运行）。
