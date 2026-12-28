# 计划：受检模块防漂移、运行时核对扩面、模型证明加强

## 1. 现状调查

### 1.1 模型与 C++ 的两份对应

- Lean 模型：`agent/test/lean/AgentxxVerify/`（Common + M1Session + M2Tool + M2Policy + M3Task
  + M4Event + M5Extension + M6Subscriber），C++ 是 `agent/lib/include/agentxx/verify/*.h` 与
  `agent/lib/src/verify/*.cpp`。
- 对应关系只写在各自文件头的表格和注释里（字段同名、判定码同名、函数名 snake_case 对应），
  没有自动检查。判定码 `Code` 的 16 个值在 Lean（`Common.lean`）、C++ 枚举（`code.h`）、
  `codeName` 三处各写一遍。
- 结构字段：M1 `State` ↔ `SessionRecord`、M2 `Slot/State/Token` ↔ `Slot/State/Token`、
  M3/M4/M5/M6 的 `State` ↔ `TaskRecord`/`EventRecord`/`ExtensionRecord`/`SubscriberRecord`，
  M5 `Plan` ↔ `DispatchPlan`，M2Policy `ModeSlot` ↔ `ModeSlot`。C++ 记录比模型多表自己的
  簿记字段（`id`/`used`、`key` 等）。

### 1.2 操作与产品调用点

- Lean 模型操作（`M4.endEvent`/`M4.cancelWait`/`M4.cancelTimer` 等）对应 C++ 方法
  （`EventModule::end`/`cancel_wait`/`cancel_timer`），产品在接入点调用。
- 用宽松扫描看过一遍产品代码（`agent/lib/src`、`agent/lib/include`，不含 `verify/`），
  没有调用点的操作：
  - `PolicyModule`：`register_mode`、`unregister_mode`、`set_mode`、`check_decision`、
    `check_path`（权限中间件目前没有“模式”和“规则表”这一层）；
  - `TaskModule::deliver_route`（产品自己算投递去向）；
  - `SubscriberModule::ack`（客户端只在关注时带 `lastSeq`）。
  这些要么接上（投向/确认），要么进显式“未接入”清单。

### 1.3 向量生成与回放

- `GenVectors.lean` 的种子与步数写死在 `main` 里（两段种子 12345 / 987654321，M2 400 步，
  其余 600 步）；`lean_check.ps1`/`.sh` 只是调用 `lake exe gen_vectors <dir>`。
- C++ `agentxx_test state_machine` 逐行回放，遇到不一致打印行号与期望/实际，但没有更短的
  复现手段，也没有“只跑给定操作看 C++ 结果”的入口。

### 1.4 运行时核对现状

- 只有 EventHub 做了记录级核对（中）与全表核对（高，`sweepExpired` 里）；
  订阅模块只比了重放区间（中）。
- M1 会话、M3 任务、M5 扩展只有判定码检查（低）。
- 核对结果只写日志（`[verify] ...`），诊断包（`buildDiagnosticsText`）里看不到。

### 1.5 模型证明现状

- M1/M2/M3/M4/M5/M6 各有一批单步性质（“某操作之后某性质不成立/成立”）。
- M2 有 `Inv` + 每个操作的不变式保持定理（`inv_*`），但没有把它们组织成“可达状态”的命题。
- M3/M4/M5/M6 是“单个记录”的模型：表（键 → 记录、容量、重复键、`forget` 规则）在
  `GenVectors.lean` 里手写模拟，没有进模型，也没有证明。
- 判定码的取值只由 `def` 决定，没有“什么条件下返回哪个码”的命题（改错了只会反映在向量里）。

## 2. 方案

### 2.1 A1 模型清单与对照

- 新增 Lean 侧清单导出：在 `GenVectors.lean` 里用元编程（`import Lean`）在展开期读环境，
  把受检模块的 `Code` 构造子、各枚举（inductive）构造子、各结构的字段名、每个模块的操作
  函数名导出成 `schema.txt`（`gen_vectors` 写到输出目录，和其它向量一起入库）。
  - 结构字段用 `Lean.getStructureInfo env name |>.fieldNames`；
  - 枚举用 `env.find?` 取 `inductInfo.ctors`；
  - 操作是一张 Lean 侧的表（模块 → 函数名列表），导出时检查这些名字在环境里存在。
- C++ 测试 `testVerifySchema()`（`agent/test/core/test_state_machine.cpp`）读 `schema.txt`，
  与 C++ 侧声明对照：
  - 判定码：Lean 列表与 `Code` 枚举顺序、`codeName` 一致；
  - 枚举：构造子名（首字母大写）与 C++ 枚举值一致（C++ 侧声明表里的枚举量在编译期被引用）；
  - 结构：Lean 字段名都在 C++ 记录的成员表里（成员表用 `offsetof` 编译期校验成员存在）；
  - 操作：Lean 操作名与 C++ 声明表的 lean 名一致（声明表用成员指针编译期校验方法存在）。

### 2.2 A2 接入点覆盖

- C++ 声明表每个操作带接收者模式（如 `eventModule_\.publish\(`）。
- 测试扫描 `agent/lib/src` 与 `agent/lib/include`（排除 `verify/`），逐个操作找调用点；
  找不到的操作必须列在 `kNotWired` 显式清单里（带原因），清单与结果必须完全一致。
- 能接上的接上：任务投递去向（`deliver_route`）、订阅确认（`ack`，重关注时带 `lastSeq`）。

### 2.3 A3 向量参数化与 shrink

- `gen_vectors` 增加选项：`--seed N`（可重复）、`--steps N`（M1/M3..M6 步数）、
  `--m2-steps N`；默认值不变。`lean_check.ps1` / `.sh` 增加 `-Seed` / `-Steps` 参数。
- `gen_vectors --expects <ops 文件>`：按给定的操作行跑模型，输出“操作 | 预期结果”。
- `agentxx_test --verify-eval <ops 文件>`：隐藏模式，按给定操作行跑 C++ 模块，输出
  “操作 | 实际结果”。
- `agent/script/verify_shrink.ps1`（与 `.sh`）：给一个操作序列，反复删操作、两边重算，
  只要还出现不一致就保留更短的序列，最后打印最小序列。测试失败时把失败段写到
  `agentxx_verify_repro.txt`（临时目录）方便直接喂给 shrink。

### 2.4 B4 记录级核对

- M3 任务（`async_work.cpp`）：转移后比 `st` ↔ `entry.state`、`delivery` ↔ `entry.delivered`
  （中）；投递时比 `deliver_route` 与产品算出的去向；高等级（`finish` 收尾处）遍历
  `entries_` 全表核对 + 模块里缺记录。
- M6 订阅（`session_endpoint.cpp`）：发布后比 `publishedSeq` ↔ 刚发出的 delta 序号（中）；
  重放对齐已有；高等级在宽限到点/清理时核对关注与宽限字段。
- M5 扩展（`plugin_manager_lifecycle.cpp`）：核对模块记录与产品挂载状态（挂载中/已冻结/
  卸载中/已释放/隔离）与代次；高等级遍历挂载表核对缺记录。
- M1 会话（`context.cpp` 等）：核对产品事实与模型字段（流式槽是否占着 ↔ `streamOpen`、
  待写队列 ↔ `pending`）；高等级在会话保存钩子处核对序号（`lastSeq` ≥ `committedSeq` 等）。

### 2.5 B5 计数进诊断

- `verify::runtime` 增加原子计数（拒绝数、不一致数），`runtimeStats()` / `resetRuntimeStats()`
  导出；`diagnostics.cpp` 的诊断包加一段“受检模块”（开关状态、等级、处理方式、计数）。

### 2.6 C6 记录表语义进 Lean

- 新增 `AgentxxVerify/Table.lean`：参数化表模型 `Table S`（容量、键、记录），带
  `insert`（重复 / 表满 / 成功）、`lookup`、`delete`（按各模块的回收条件）、`keysUnique`、
  `recordsInv`（每条记录满足单记录不变式）等定义与定理；
- M3/M4/M5/M6 各模块定义自己的表级操作（提交/加载/关注走 insert，回收走 delete 并检查条件），
  证明：成功插入后记录数 ≤ 容量、键不重复、每条记录满足单记录不变式；删除只对满足条件的
  记录生效；生成器改用 Lean 的表模型（去掉手写模拟）。
  
### 2.7 C7 可达状态不变式与单调性

- 每个模块定义 `Reachable`（从初始状态经操作闭包）与有意义的 `Inv`，证明
  `∀ s, Reachable s → Inv s`（M2 复用现有 `inv_*`）；
- 补单调性：M6 `publishedSeq` 只增、M5 `gen` 只增（已有）、M1 `writerEpoch` 只增（已有）。

### 2.8 C8 判定码规范

- 每个模块为每个操作写一条“判定码规范”定理：`(op s args).2 = if <守卫> then .ok else .<码>`
  （守卫就是模型里的条件），把“什么状态下返回什么码”固定成命题。

## 3. 验证

- `agent/script/lean_check.ps1`（lake build 0 error 0 warning，重新生成向量与 schema）；
  `-Check` 一致；
- `agentxx_test state_machine`（向量回放 + 新对照检查 + 覆盖检查）；
- `windows_debug_build.bat --quick`（lib + test）与相关模块测试；
- 关闭编译开关的构建仍能编译（`AGENTXX_VERIFY_RUNTIME_CHECKS=OFF` 的临时构建）。

## 4. 风险

- Lean 元编程 API 摸索花时间（`getStructureInfo` / `inductors` 已探明可用）；
- 覆盖检查会暴露未接入的操作（有的接上、有的进清单，需要判断）；
- 运行时核对扩面会暴露产品与模型的偏差（照上一轮的办法按产品行为处理，记进文档）。

## 5. 第二轮（落地情况）

第一轮完成后追加的加强项，细节见 `work.md` D1～D6：

1. 接入 `kNotWired` 剩余 8 项（权限模式、判定代次、路径结论、工具询问结果、任务投递去向、
   订阅确认）；
2. 记录级核对补到工具、权限、会话、任务、事件、扩展与订阅；分模块计数进诊断包；
   测试可用 `AGENTXX_VERIFY_CHECK_LEVEL` / `AGENTXX_VERIFY_ON_FAIL` 做断言模式回归；
3. `verify_runtime` 基准（`agent/benchmark/bench_verify_runtime.h`）；
4. Lean 证明加强：M1 `Inv2`、M2 `epoch`、M2Policy 代次不变量与代次单调、M4 / M5 不变量补齐、
   M6 `setRetainedFrom` / `graceDone` / 重放性质、M2 完整结果与 `cancel` 结果列表规范、
   表级可达不变量、不可达结论与反例；
5. 工具与流程：Schema 导出规范定理（`spec` 行）与字段默认值（`default` 行）、
   `testVerifySchema` 对照字段顺序 / 默认值 / 规范覆盖、`verify_scan.ps1` / `.sh` 多种子扫描；
   CI 现状写进 `verification.md` §5（仓库只有标签发布工作流，不跑这些检查）。
