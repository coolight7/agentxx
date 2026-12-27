import AgentxxVerify.Common

/-!
M4 EventModule：事件的生命周期、等待与定时器。

与 C++ 的对应（`agent/lib/include/agentxx/verify/event_module.h`）：
一个事件的状态机。模块里每个事件一条记录，字段与这里同名；判定码用 `verify::Code`。

| Lean            | C++                              |
|-----------------|----------------------------------|
| `EvState`       | `verify::EventState`             |
| `WaitState`     | `verify::WaitState`              |
| `State`         | `verify::event_module.h` 的 `EventRecord` |
| `define`        | `EventModule::define`            |
| `publish`       | `EventModule::publish`           |
| `end`           | `EventModule::end`               |
| `remove`        | `EventModule::remove`            |
| `watch`         | `EventModule::watch`             |
| `fulfill`       | `EventModule::fulfill`           |
| `expire`        | `EventModule::expire`            |
| `cancelWait`    | `EventModule::cancel_wait`       |
| `armTimer`      | `EventModule::arm_timer`         |
| `fireTimer`     | `EventModule::fire_timer`        |
| `cancelTimer`   | `EventModule::cancel_timer`      |

证明的性质（`plan.md` §6.1 的 M4-a）：

- `publish_reopens_ended`：已结束的事件再发布会重新打开（事件中心在结束之后收到值时会重开事件）；
- `publish_refused_after_remove`：事件移除之后不能再发布；
- `only_owner_can_end`：只有 owner 能结束或移除事件；不是 owner 的调用被拒；
- `publish_refused_without_right`：发布者不在发布名单里时被拒；
- `end_after_reopen`：重新打开之后 owner 能再次结束事件；
- `wait_fulfilled_once`：一个等待最多完成一次（完成、过期、取消之后其他等待转移都被拒）；
- `timer_stale_after_cancel`：定时器取消之后触发无效。
-/

namespace AgentxxVerify.M4

/-- 事件的生命周期 -/
inductive EvState
  | open    -- 可以发布
  | ended   -- 已结束，再发布时重新打开
  | removed -- 已移除，不能再发布
  deriving DecidableEq, Repr

/-- 一次等待的状态 -/
inductive WaitState
  | none      -- 没有等待登记
  | pending   -- 等待中
  | fulfilled -- 已被事件满足
  | expired   -- 已过期
  | canceled  -- 已被取消
  deriving DecidableEq, Repr

/-- 一个事件（含等待与定时器）的状态 -/
structure State where
  defined : Bool := false
  ev : EvState := .open
  owner : Nat := 0
  -- 位掩码：第 i 位为 1 表示 i 号订阅者可以发布（owner 总是可以）
  publishMask : Nat := 0
  wait : WaitState := .none
  timerArmed : Bool := false

def State.init : State := {}

/-- 订阅者能否发布：owner 或掩码里登记过 -/
def canPublish (s : State) (who : Nat) : Bool :=
  who = s.owner || (who < 32 && (s.publishMask / 2 ^ who) % 2 == 1)

/-- 登记事件；重复登记被拒 -/
def define (s : State) (owner : Nat) (mask : Nat) : State × Code :=
  if s.defined then (s, .duplicate)
  else ({ s with defined := true, owner := owner, publishMask := mask, ev := .open }, .ok)

/-- 发布一个值：事件要已登记、没有被移除、并且发布者有权限。
已结束的事件再发布时重新打开（插件卸载、挂载之后旧事件可能接着用）。 -/
def publish (s : State) (who : Nat) : State × Code :=
  if !s.defined then (s, .unknown)
  else if s.ev = .removed then (s, .wrongPhase)
  else if !canPublish s who then (s, .notAllowed)
  else ({ s with ev := .open }, .ok)

/-- 结束事件：只有 owner，事件要在开着的状态 -/
def endEvent (s : State) (who : Nat) : State × Code :=
  if !s.defined then (s, .unknown)
  else if who ≠ s.owner then (s, .notAllowed)
  else if s.ev ≠ .open then (s, .wrongPhase)
  else ({ s with ev := .ended }, .ok)

/-- 移除事件：只有 owner；已结束的事件只生效一次 -/
def remove (s : State) (who : Nat) : State × Code :=
  if !s.defined then (s, .unknown)
  else if who ≠ s.owner then (s, .notAllowed)
  else if s.ev = .removed then (s, .wrongPhase)
  else ({ s with ev := .removed }, .ok)

/-- 登记等待：同一时刻只有一个等待，已有等待时被拒 -/
def watch (s : State) : State × Code :=
  if !s.defined then (s, .unknown)
  else if s.wait ≠ .none then (s, .wrongPhase)
  else ({ s with wait := .pending }, .ok)

/-- 等待完成（事件发布或结束触发）：只能一次 -/
def fulfill (s : State) : State × Code :=
  if s.wait ≠ .pending then (s, .wrongPhase)
  else ({ s with wait := .fulfilled }, .ok)

/-- 等待过期：只能一次 -/
def expire (s : State) : State × Code :=
  if s.wait ≠ .pending then (s, .wrongPhase)
  else ({ s with wait := .expired }, .ok)

/-- 取消等待：只能一次 -/
def cancelWait (s : State) : State × Code :=
  if s.wait ≠ .pending then (s, .wrongPhase)
  else ({ s with wait := .canceled }, .ok)

/-- 装定时器 -/
def armTimer (s : State) : State × Code :=
  ({ s with timerArmed := true }, .ok)

/-- 定时器到点：已取消（或已触发过）之后返回 stale -/
def fireTimer (s : State) : State × Code :=
  if !s.timerArmed then (s, .stale)
  else ({ s with timerArmed := false }, .ok)

/-- 取消定时器（取消之后触发无效） -/
def cancelTimer (s : State) : State × Code :=
  ({ s with timerArmed := false }, .ok)

/-! ### 安全性质 -/

/-- 已结束的事件再发布会重新打开。 -/
theorem publish_reopens_ended (s : State) (who : Nat) (hd : s.defined = true)
    (he : s.ev = .ended) (hp : canPublish s who = true) :
    (publish s who).2 = .ok ∧ (publish s who).1.ev = .open := by
  simp [publish, hd, he, hp]

/-- 移除之后不能再发布。 -/
theorem publish_refused_after_remove (s : State) (who : Nat) (h : s.ev = .removed) :
    (publish s who).2 ≠ .ok := by
  unfold publish
  by_cases h1 : s.defined = true
  · simp [h1, h]
  · simp [h1]

/-- 重新打开之后 owner 能再次结束事件。 -/
theorem end_after_reopen (s : State) (who : Nat) (hd : s.defined = true)
    (he : s.ev = .ended) (hp : canPublish s who = true) (ho : s.owner = who) :
    (endEvent (publish s who).1 who).2 = .ok := by
  have hpub : (publish s who).1 = { s with ev := .open } := by
    unfold publish
    simp [hd, he, hp]
  rw [hpub]
  simp [endEvent, hd, ho]

/-- 不是 owner 的订阅者不能结束事件。 -/
theorem only_owner_can_end (s : State) (who : Nat) (h : who ≠ s.owner) :
    (endEvent s who).2 ≠ .ok := by
  unfold endEvent
  by_cases h1 : s.defined = true
  · simp [h1, h]
  · simp [h1]

/-- 不是 owner 的订阅者不能移除事件。 -/
theorem only_owner_can_remove (s : State) (who : Nat) (h : who ≠ s.owner) :
    (remove s who).2 ≠ .ok := by
  unfold remove
  by_cases h1 : s.defined = true
  · simp [h1, h]
  · simp [h1]

/-- 发布者不在发布名单里时被拒。 -/
theorem publish_refused_without_right (s : State) (who : Nat) (h : canPublish s who = false) :
    (publish s who).2 ≠ .ok := by
  unfold publish
  by_cases h1 : s.defined = true
  · by_cases h2 : s.ev = .removed
    · simp [h1, h2]
    · simp [h1, h2, h]
  · simp [h1]

/-- 一个等待最多完成一次：完成之后，完成、过期、取消都被拒。 -/
theorem wait_fulfilled_once (s : State) (h : (fulfill s).2 = .ok) :
    (fulfill (fulfill s).1).2 ≠ .ok ∧ (expire (fulfill s).1).2 ≠ .ok ∧
      (cancelWait (fulfill s).1).2 ≠ .ok := by
  by_cases hp : s.wait = .pending
  · have hf : (fulfill s).1 = { s with wait := .fulfilled } := by simp [fulfill, hp]
    rw [hf]
    simp [fulfill, expire, cancelWait]
  · simp [fulfill, hp] at h

/-- 过期之后，完成与取消都被拒。 -/
theorem wait_expired_once (s : State) (h : (expire s).2 = .ok) :
    (fulfill (expire s).1).2 ≠ .ok ∧ (cancelWait (expire s).1).2 ≠ .ok := by
  by_cases hp : s.wait = .pending
  · have hf : (expire s).1 = { s with wait := .expired } := by simp [expire, hp]
    rw [hf]
    simp [fulfill, cancelWait]
  · simp [expire, hp] at h

/-- 取消等待之后，完成与过期都被拒。 -/
theorem wait_canceled_once (s : State) (h : (cancelWait s).2 = .ok) :
    (fulfill (cancelWait s).1).2 ≠ .ok ∧ (expire (cancelWait s).1).2 ≠ .ok := by
  by_cases hp : s.wait = .pending
  · have hf : (cancelWait s).1 = { s with wait := .canceled } := by simp [cancelWait, hp]
    rw [hf]
    simp [fulfill, expire]
  · simp [cancelWait, hp] at h

/-- 定时器取消之后触发无效。 -/
theorem timer_stale_after_cancel (s : State) : (fireTimer (cancelTimer s).1).2 = .stale := by
  simp [cancelTimer, fireTimer]

/-- 定时器触发一次之后不再触发。 -/
theorem timer_fire_once (s : State) (h : (fireTimer s).2 = .ok) :
    (fireTimer (fireTimer s).1).2 = .stale := by
  by_cases ha : s.timerArmed = true
  · have hf : (fireTimer s).1 = { s with timerArmed := false } := by
      simp [fireTimer, ha]
    rw [hf]
    simp [fireTimer]
  · simp [fireTimer, ha] at h

/-- 已有等待登记时不再受理新的等待。 -/
theorem watch_refused_when_pending (s : State) (h : s.wait ≠ .none) :
    (watch s).2 ≠ .ok := by
  unfold watch
  by_cases h1 : s.defined = true
  · simp [h1, h]
  · simp [h1]

end AgentxxVerify.M4
