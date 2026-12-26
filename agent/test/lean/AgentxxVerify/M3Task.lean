import AgentxxVerify.Common

/-!
M3 TaskModule：异步任务的状态、结果投递与回收。

与 C++ 的对应（`agent/lib/include/agentxx/verify/task_module.h`）：
一个任务的状态机。模块里每个任务一条记录，字段与这里同名；判定码用 `verify::Code`。

| Lean         | C++                              |
|--------------|----------------------------------|
| `TaskState`  | `verify::TaskState`              |
| `Delivery`   | `verify::TaskDelivery`           |
| `State`      | `verify::task_module.h` 的 `TaskRecord` |
| `admit`      | `TaskModule::admit`              |
| `start`      | `TaskModule::start`              |
| `finish`     | `TaskModule::finish`             |
| `cancel`     | `TaskModule::cancel`             |
| `deliver`    | `TaskModule::deliver`            |
| `claimResult`| `TaskModule::claim_result`       |
| `prune`      | `TaskModule::prune`              |

证明的性质（`plan.md` §6.1 的 M3-a）：

- `finish_once` / `cancel_once`：终态一次，终态之后不能改结果或再取消；
- `deliver_once`：结果只投递一次；
- `deliver_route`：有等待者时投递给等待方，结果已被取走时只发事件，都不写会话；
- `prune_only_terminal`：只回收终态任务；
- `claim_once`：结果只能被取走一次。
-/

namespace AgentxxVerify.M3

/-- 任务的状态 -/
inductive TaskState
  | submitted -- 已提交，等待进入队列
  | queued    -- 排队中
  | running   -- 执行中
  | finished  -- 完成（终态）
  | canceled  -- 已取消（终态）
  | failed    -- 失败（终态）
  deriving DecidableEq, Repr

/-- 终态 -/
def TaskState.isTerminal : TaskState → Bool
  | .finished | .canceled | .failed => true
  | _ => false

/-- 结果投递状态 -/
inductive Delivery
  | none
  | delivered
  deriving DecidableEq, Repr

/-- 结果投递去向 -/
inductive Route
  | toWaiter   -- 有等待者：只交给等待方
  | toSession  -- 没人等：写回创建者会话
  | eventOnly  -- 结果已被取走：只发事件
  deriving DecidableEq, Repr

/-- 一个任务的状态 -/
structure State where
  st         : TaskState := .submitted
  hasWaiter  : Bool := false
  delivery   : Delivery := .none
  claimed    : Bool := false
  pruned     : Bool := false

def State.init : State := {}

/-- 进入队列：只有刚提交的任务可以 -/
def admit (s : State) : State × Code :=
  if s.st ≠ .submitted then (s, .wrongPhase)
  else ({ s with st := .queued }, .ok)

/-- 开始执行：只有排队中的任务可以 -/
def start (s : State) : State × Code :=
  if s.st ≠ .queued then (s, .wrongPhase)
  else ({ s with st := .running }, .ok)

/-- 结束：执行中或排队中的任务可以（排队中是排队超时按失败收尾）；`ok` 决定是完成还是失败 -/
def finish (s : State) (ok : Bool) : State × Code :=
  if s.st ≠ .running ∧ s.st ≠ .queued then (s, .wrongPhase)
  else ({ s with st := (if ok then .finished else .failed) }, .ok)

/-- 取消：终态之后不能取消（取消与完成只有一个先生效） -/
def cancel (s : State) : State × Code :=
  if s.st.isTerminal then (s, .wrongPhase)
  else ({ s with st := .canceled }, .ok)

/-- 登记等待者 -/
def registerWaiter (s : State) : State × Code :=
  ({ s with hasWaiter := true }, .ok)

/-- 结果投递去向 -/
def deliverRoute (s : State) : Route :=
  if s.hasWaiter then .toWaiter
  else if s.claimed then .eventOnly
  else .toSession

/-- 投递结果：终态且还没投递过才能投递一次 -/
def deliver (s : State) : State × Code :=
  if !s.st.isTerminal then (s, .wrongPhase)
  else if s.delivery ≠ .none then (s, .wrongPhase)
  else ({ s with delivery := .delivered }, .ok)

/-- 取走结果：只有完成的任务且只能一次 -/
def claimResult (s : State) : State × Code :=
  if s.st ≠ .finished then (s, .wrongPhase)
  else if s.claimed then (s, .wrongPhase)
  else ({ s with claimed := true }, .ok)

/-- 回收：只回收终态任务，且只成功一次 -/
def prune (s : State) : State × Code :=
  if !s.st.isTerminal then (s, .wrongPhase)
  else if s.pruned then (s, .wrongPhase)
  else ({ s with pruned := true }, .ok)

/-! ### 安全性质 -/

/-- 完成之后不能再完成，也不能取消。 -/
theorem finish_once (s : State) (ok : Bool) (h : (finish s ok).2 = .ok) :
    (finish (finish s ok).1 ok).2 ≠ .ok ∧ (cancel (finish s ok).1).2 ≠ .ok := by
  by_cases hr : s.st ≠ .running ∧ s.st ≠ .queued
  · simp [finish, hr] at h
  · have hf : (finish s ok).1 = { s with st := (if ok then TaskState.finished else TaskState.failed) } := by
      simp [finish, hr]
    rw [hf]
    cases ok <;> simp [finish, cancel, TaskState.isTerminal]

/-- 取消之后不能完成、不能再取消。 -/
theorem cancel_once (s : State) (h : (cancel s).2 = .ok) :
    (finish (cancel s).1 true).2 ≠ .ok ∧ (cancel (cancel s).1).2 ≠ .ok := by
  by_cases ht : s.st.isTerminal = true
  · simp [cancel, ht] at h
  · have hc : (cancel s).1 = { s with st := .canceled } := by simp [cancel, ht]
    rw [hc]
    simp [finish, cancel, TaskState.isTerminal]

/-- 失败也是终态：失败之后不能再取消。 -/
theorem failed_terminal (s : State) (h : (finish s false).2 = .ok) :
    (cancel (finish s false).1).2 ≠ .ok := by
  by_cases hr : s.st ≠ .running ∧ s.st ≠ .queued
  · simp [finish, hr] at h
  · have hf : (finish s false).1 = { s with st := .failed } := by simp [finish, hr]
    rw [hf]
    simp [cancel, TaskState.isTerminal]

/-- 排队中的任务也能结束（排队超时按失败收尾），结束后是终态。 -/
theorem finish_queued_terminal (s : State) (h : s.st = .queued) :
    (finish s false).1.st = .failed ∧ (finish s false).2 = .ok := by
  simp [finish, h]

/-- 结果只投递一次。 -/
theorem deliver_once (s : State) (h : (deliver s).2 = .ok) :
    (deliver (deliver s).1).2 ≠ .ok := by
  by_cases ht : s.st.isTerminal = true
  · by_cases hd : s.delivery = .none
    · have hf : (deliver s).1 = { s with delivery := .delivered } := by simp [deliver, ht, hd]
      rw [hf]
      simp [deliver, ht]
    · simp [deliver, ht, hd] at h
  · simp [deliver, ht] at h

/-- 没有到终态的任务不投递结果。 -/
theorem deliver_only_terminal (s : State) (h : s.st.isTerminal = false) :
    (deliver s).2 ≠ .ok := by
  simp [deliver, h]

/-- 只回收终态任务。 -/
theorem prune_only_terminal (s : State) (h : s.st.isTerminal = false) :
    (prune s).2 ≠ .ok := by
  simp [prune, h]

/-- 回收只成功一次。 -/
theorem prune_once (s : State) (h : (prune s).2 = .ok) :
    (prune (prune s).1).2 ≠ .ok := by
  by_cases ht : s.st.isTerminal = true
  · have hf : (prune s).1 = { s with pruned := true } := by
      by_cases hp : s.pruned = true
      · simp [prune, ht, hp] at h
      · simp [prune, ht, hp]
    rw [hf]
    simp [prune, ht]
  · simp [prune, ht] at h

/-- 结果只能被取走一次。 -/
theorem claim_once (s : State) (h : (claimResult s).2 = .ok) :
    (claimResult (claimResult s).1).2 ≠ .ok := by
  by_cases hf : s.st = .finished
  · by_cases hc : s.claimed = true
    · simp [claimResult, hf, hc] at h
    · have hc' : (claimResult s).1 = { s with claimed := true } := by
        simp [claimResult, hf, hc]
      rw [hc']
      simp [claimResult, hf]
  · simp [claimResult, hf] at h

/-- 未完成的任务不能取结果。 -/
theorem claim_only_finished (s : State) (h : s.st ≠ .finished) :
    (claimResult s).2 ≠ .ok := by
  simp [claimResult, h]

/-- 投递去向：写会话的场合一定没有等待者、结果也没被取走。 -/
theorem deliver_route_session (s : State) (h : deliverRoute s = .toSession) :
    s.hasWaiter = false ∧ s.claimed = false := by
  unfold deliverRoute at h
  by_cases hw : s.hasWaiter = true
  · simp [hw] at h
  · by_cases hc : s.claimed = true
    · simp [hw, hc] at h
    · exact ⟨by simpa using hw, by simpa using hc⟩

/-- 有等待者时投递去向是等待方。 -/
theorem deliver_route_waiter (s : State) (h : s.hasWaiter = true) :
    deliverRoute s = .toWaiter := by
  simp [deliverRoute, h]

end AgentxxVerify.M3
