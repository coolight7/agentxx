# 受检模块与形式化验证

> 相关：设计与取舍记录在 `resource/history/veridsh-verified-kernel/`（`plan.md`、`rationale.md`）；
> 用词规范见 [writing-style.md](writing-style.md)；测试模块清单见 [test-modules.md](test-modules.md)。

## 1. 范围

「什么操作可以继续」这类控制决定过去散在各个类与协程里（工具调用准备、权限复验、
中断循环、会话待写队列、异步任务标志、插件挂载的布尔状态、重放缓冲等）。这次把它们
收进几个显式状态机，称为**受检模块**：代码在 `agent/lib/include/agentxx/verify/` 与
`agent/lib/src/verify/`。

受检模块的共同约定：

- 状态只有少量整数与定长记录，不保存消息正文、工具参数、文件内容等大对象；
- 转移函数是纯判断：不做 I/O、不抛异常、不在转移中分配内存；
- 状态不能从外部改，调用方拿到的只有判定码与凭据（token）；
- 凭据是只能在模块内部构造、只能移动的类型，调用方只能传递、不能自己造。

libagentxx 的其余部分（模型调用、工具执行、插件加载、协程调度、网络与磁盘读写）不做
形式证明，属于可信基。

## 2. 模块、文件与状态

| 模块 | C++ 实现 | Lean 模型 | 证明状态 |
|---|---|---|---|
| M2 工具调用 `ToolModule` | `verify/tool_module.h`、`verify/tool_module.cpp` | `agent/test/lean/AgentxxVerify/M2Tool.lean` | 已建模并机检；测试已接（向量回放）；工具调用路径已接生命周期与取消（见 2.2） |
| M2 权限策略 `PolicyModule` | `verify/policy_module.h` | 见 `plan.md` 的 M2-c | 待实施 |
| M1 会话 `SessionModule` | 见 `plan.md` 的 M1 | 见 `plan.md` 的 M1-a 至 M1-d | 待实施 |
| M3 任务 `TaskModule` | 见 `plan.md` 的 M3 | `plan.md` 的 M3-a | 待实施 |
| M4 事件 `EventModule` | 见 `plan.md` 的 M4 | `plan.md` 的 M4-a | 待实施 |
| M5 扩展 `ExtensionModule` | 见 `plan.md` 的 M5 | `plan.md` 的 M5-a 至 M5-b | 待实施 |
| M6 订阅 `SubscriberModule` | 见 `plan.md` 的 M6 | `plan.md` 的 M6-a | 待实施 |

### 2.1 M2 `ToolModule`

一次工具调用的生命周期、一次性授权、取消围栏与位置代次。

- 状态：当前轮次代次 `epoch`（初始 1）与有界的调用位置表。每个位置只有代次、轮次、
  步骤号、调用方标记、阶段五个定长字段。
- 阶段（`CallPhase`）：`Free` → `Declared` → `Denied` / `AskPending` → `AskRejected` /
  `Granted` → `GrantIssued` → `Dispatched` → `Settled` → `Published`；取消把未完成的调用
  转入 `CanceledBefore` / `CanceledAfter`。`Denied`、`AskRejected`、`Published`、
  `CanceledBefore`、`CanceledAfter` 是终态。
- 转移：`declare`、`decide`、`resolve_ask`、`grant`、`dispatch`、`settle`、`publish`、
  `cancel`、`step_end`。
- 凭据：`CallToken`、`AskToken`、`ToolGrant`、`DispatchToken`、`SettleToken`，
  内部都是「位置下标 + 代次」，由编译器区分用途。
- 判定码（`Code`）：`Ok`、`Full`、`StaleToken`、`WrongPhase`、`WrongEpoch`、
  `StepMismatch`、`MissingCalls`。

Lean 里机检的性质（`M2Tool.lean`）：

| 定理 | 内容 |
|---|---|
| `inv_init`、`inv_declare`、`inv_decide`、`inv_resolveAsk`、`inv_grant`、`inv_dispatch`、`inv_settle`、`inv_publish`、`inv_cancel`、`inv_stepEnd` | 不变量在每一步转移后保持：位置轮次不超过当前轮次；在用的位置里，轮次等于当前轮次或者已到终态 |
| `declare_generation_grows` | 位置复用时新代次严格更大，所以旧凭据的代次对不上、被拒 |
| `dispatch_once` | 授权只能派发一次：派发成功后同一授权再派发被拒 |
| `settle_once`、`publish_once` | 结算与发布各一次 |
| `cancel_fence` | 取消之后，决定、询问、签发、派发、结算用旧凭据一律被拒；只有取消前已结算的调用还能发布保留的结果 |
| `declare_full` | 位置满时声明被拒，不改状态 |
| `stepEnd_ok_clears` | `step_end` 通过后，该步的位置都已回收 |

证明只依赖 Lean 核心库，不引入项目自加公理；`#print axioms` 的结果是 `propext`、
`Quot.sound`（标准公理）或没有公理。

### 2.2 接入点：工具调用（`ToolcallWrapNode::baseRun`）

每轮 toolcall 节点在 `baseRun` 里建一个 `verify::ToolModule`（容量 = 本轮声明的调用数）：

- prepare 循环里先 `declare(step=0, tag=调用下标)`，再把 `PreparedToolCall::declaredIndex`
  写成这个下标；
- prepare 结束：有短路结果（工具不存在 / 参数解析失败 / 权限拒绝 / 重复调用被拒 /
  中断占位）的调用 `decide(Deny)`，不发授权；其余 `decide(Allow)` 并 `grant` 拿到一次性授权；
- 每个并发批次执行前对批内调用 `dispatch`（授权用掉）；批内有结果消息的调用 `settle` →
  `publish`（各一次）；
- 取消分支：`cancel()` 使轮次代次前进、进行中的调用转终态，并返回需要写占位结果的调用
  （用于日志与一致性核对；占位消息仍按调用列表补齐）；
- 正常路径末尾：`step_end(0)` 确认本步声明的调用都已到终态并回收位置，有未到终态的调用时
  记警告日志。

判定码不是 `Ok` 时只记日志，不改现有行为（拿不到授权就当作这一条不跟踪）。凭据留在
`baseRun` 的局部表里：`PreparedToolCall` 会被拷进并发批次，不能放只能移动的凭据。

尚未接入的部分（计划里的 M2、M1 剩余项）：`PolicyModule`（权限模式、一次性授权替代
`approvedTargets_`、`reverifyApprovedTargets` 的删除）、中间件的批准后改参数入口
`onToolcallArgsAfterApproval`、`AgentRunner` 的中断位置槽位。

## 3. C++ 与 Lean 的对应

`verify/tool_module.h` 的类型与 `M2Tool.lean` 的定义同名同义：

| Lean | C++ |
|---|---|
| `Phase` | `verify::CallPhase` |
| `State` | `verify::ToolModule` 的调用位置表与 `epoch_` |
| `Token`（一个结构，C++ 分类型） | `verify::CallToken` / `AskToken` / `ToolGrant` / `DispatchToken` / `SettleToken` |
| `declare`、`decide`、`resolveAsk`、`grant`、`dispatch`、`settle`、`publish`、`cancel`、`stepEnd` | `ToolModule` 的同名函数（`resolveAsk` 对应 `resolve_ask`） |
| `Code` | `verify::Code` |

两处已知的写法差异：

- 模型里的容量 `Cap` 固定为 4（证明里要逐项判定）；C++ 的容量由构造参数给出，
  默认 32、上限 256。满表拒绝与代次只增的结论不依赖具体容量。
- 模型里所有凭据都是同一个 `Token` 结构，由阶段检查区分用途；C++ 用不同的类型让编译器检查用途。

改受检模块的状态或转移时，要同时改 Lean 模型与证明，并用下面的脚本重新生成测试向量。

## 4. 怎么跑检查

检查由 `agent/script/` 下的独立脚本运行，不进普通构建，也不进 CI。

```powershell
# Windows：Lean 证明 + 重新生成测试向量
pwsh -NoProfile -File agent/script/lean_check.ps1
# 只核对仓库里的向量是否与模型一致（不覆盖文件）
pwsh -NoProfile -File agent/script/lean_check.ps1 -Check
# ESBMC 有界检查（未安装时退出码 2）
pwsh -NoProfile -File agent/script/esbmc_check.ps1
# 以上两件一起跑；ESBMC 未安装时只报告跳过
pwsh -NoProfile -File agent/script/verify_check.ps1
```

```bash
# Linux / macOS 上同名脚本（参数一致）
agent/script/lean_check.sh [--check]
agent/script/esbmc_check.sh
agent/script/verify_check.sh [--check]
```

工具链查找顺序：环境变量 `AGENTXX_LEAN_BIN`（含 `lake` 的目录）→ 本机已知的工具链目录 →
`PATH`。Lean 版本固定在 `agent/test/lean/lean-toolchain`（`leanprover/lean4:v4.36.0`），
工程只依赖核心库，没有 Mathlib，也不需要联网。

### 4.1 测试向量

`agent/test/lean/GenVectors.lean` 用固定种子的伪随机数生成转移序列，把「操作 → 判定码、
新签发的凭据、缺失列表」写成文本，放在 `agent/test/fixtures/state_machine/`：

```
declare 0 0 | ok 0:1
decide 0 1 ask 0 | ok 0:1
cancel | ok 0:0:1:abortedBefore
```

`agentxx_test state_machine` 逐行回放这些向量（同一顺序调用 C++ 的 `verify::ToolModule`），
比对判定码、凭据（位置:代次）与缺失列表。任何一行不一致都说明 C++ 实现与 Lean 模型出现了偏差。

### 4.2 ESBMC 有界检查

`agent/test/lean/esbmc/m2_tool_bmc.cpp` 是 M2 转移规则的一份不依赖标准库的副本
（定长数组 + 整数状态），带不变量与语义性质的断言，由 ESBMC 按 `--unwind 10` 展开
（循环 8 步）。它检查的是有界步数内的规则副本，不替代 Lean 证明；结论与展开步数记在
本节下面。

- 已确认可编译运行：用本地 `clang++` 编译并运行，断言全部成立（用固定种子的伪随机数
  代替 `nondet_uint`）。
- 尚未运行 ESBMC 本身：当前机器没有安装 ESBMC，`esbmc_check.ps1` 会以退出码 2 报告未安装。
  装好后运行脚本即可补齐这一行记录；预期命令与展开步数是 `--function main --unwind 10`。

## 5. 证明覆盖与可信基

- **被证明的**：Lean 模型里的状态机与不变量（由 `lake build` 机检）。
- **未被证明的**：C++ 实现本身、编译器与工具链、libagentxx 的其余模块、插件、操作系统、模型。
  C++ 与模型的一致性靠第 3 节的对应约定、第 4.1 节的向量回放测试与代码评审保证，
  不把 C++ 实现称为「已证明」。

## 6. 识别约定与检查

- 受检模块属于 `agent/lib` 的子模块 `verify`，它不引用 libagentxx 的其它子模块
  （`boundaries` 规则 18 的清单里登记为 `{"verify", ""}`）。
- 凭据只能由受检模块签发。测试回放需要的凭据工厂是 `agentxx::verify::TokenReplay`
  （定义在 `agent/test/include/agentxx-test/core/token_replay.h`），产品代码不得引用；
  `boundaries` 的模块边界规则会检查。
- 受检模块的状态只在拥有它的线程上访问（工具调用的批次在 agent 的 io 线程上运行），
  不加锁；跨线程时先切回拥有者线程再调用。
