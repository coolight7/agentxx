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
