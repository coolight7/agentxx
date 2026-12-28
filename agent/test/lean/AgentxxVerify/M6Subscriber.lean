import AgentxxVerify.Common

/-!
M6 SubscriberModule：连接对一个会话的关注、进度确认、重放范围与断线宽限。

与 C++ 的对应（`agent/lib/include/agentxx/verify/subscriber_module.h`）：
一个连接的关注状态。模块里每个连接一条记录，字段与这里同名；运行时字段
（已发布序号、缓冲窗口起点）由调用方告知。

| Lean            | C++                              |
|-----------------|----------------------------------|
| `State`         | `verify::subscriber_module.h` 的 `SubscriberRecord` |
| `Replay`        | `verify::ReplayResult`           |
| `attach`        | `SubscriberModule::attach`       |
| `detach`        | `SubscriberModule::detach`       |
| `publish`       | `SubscriberModule::publish`      |
| `ack`           | `SubscriberModule::ack`          |
| `replayRequest` | `SubscriberModule::replay_request` |
| `beginGrace`    | `SubscriberModule::begin_grace`  |
| `expireGrace`   | `SubscriberModule::expire_grace` |
| `reconnected`   | `SubscriberModule::reconnected`  |

证明的性质（`plan.md` §6.1 的 M6-a）：

- `replay_range_bounds`：重放区间落在已发布且在缓冲窗口内的范围里；
- `publish_refused_after_detach`：断开之后不再发布；
- `ack_no_backwards`：确认不倒退，也不能超过已发布序号；
- `grace_once`：宽限过期只取消一次，而且只有全部连接都断开时才生效。
-/

namespace AgentxxVerify.M6

/-- 重放请求的结果 -/
inductive Replay
  | range (lo hi : Nat) -- 增量补拉的区间 [lo, hi]
  | fullSync             -- 缓冲窗口外的请求：要求全量同步
  | stale                -- 没有可重放的内容或连接不合法
  deriving DecidableEq, Repr

/-- 一个连接的关注状态（加上运行时告知的已发布序号与缓冲窗口起点） -/
structure State where
  attached     : Bool := false
  watermark    : Nat := 0
  publishedSeq : Nat := 0
  retainedFrom : Nat := 0
  graceActive  : Bool := false
  graceDone    : Bool := false

def State.init : State := {}

/-- 关注一个会话：重复关注被拒 -/
def attach (s : State) (seq : Nat) : State × Code :=
  if s.attached then (s, .duplicate)
  else ({ s with attached := true, watermark := seq }, .ok)

/-- 断开关注：本来就没关注时返回 unknown -/
def detach (s : State) : State × Code :=
  if !s.attached then (s, .unknown)
  else ({ s with attached := false }, .ok)

/-- 发布一条增量（序号必须前进）：连接断开之后不再发布 -/
def publish (s : State) (seq : Nat) : State × Code :=
  if !s.attached then (s, .wrongPhase)
  else if seq ≤ s.publishedSeq then (s, .wrongPhase)
  else ({ s with publishedSeq := seq }, .ok)

/-- 确认进度：不能倒退，也不能超过已发布序号 -/
def ack (s : State) (seq : Nat) : State × Code :=
  if !s.attached then (s, .unknown)
  else if seq < s.watermark then (s, .wrongPhase)
  else if seq > s.publishedSeq then (s, .wrongPhase)
  else ({ s with watermark := seq }, .ok)

/-- 重放请求：只看已发布且在缓冲窗口内的区间 -/
def replayRequest (s : State) (afterSeq : Nat) : Replay :=
  if !s.attached then .stale
  else if s.publishedSeq ≤ afterSeq then .stale
  else if afterSeq + 1 < s.retainedFrom then .fullSync
  else .range (afterSeq + 1) s.publishedSeq

/-- 告知缓冲窗口里还留着的最早序号（调用方裁掉旧增量之后更新） -/
def setRetainedFrom (s : State) (seq : Nat) : State × Code :=
  ({ s with retainedFrom := seq }, .ok)

/-- 开始断线宽限 -/
def beginGrace (s : State) : State × Code :=
  ({ s with graceActive := true }, .ok)

/-- 宽限到点：只有全部连接都断开时才取消，而且只取消一次 -/
def expireGrace (s : State) (allDetached : Bool) : State × Code :=
  if !s.graceActive then (s, .stale)
  else if s.graceDone then (s, .stale)
  else if !allDetached then (s, .wrongPhase)
  else ({ s with graceActive := false, graceDone := true }, .ok)

/-- 重连：宽限作废（不算取消） -/
def reconnected (s : State) : State × Code :=
  if !s.graceActive then (s, .stale)
  else ({ s with graceActive := false }, .ok)

/-! ### 安全性质 -/

/-- 重放区间落在已发布且在缓冲窗口内的范围里。 -/
theorem replay_range_bounds (s : State) (afterSeq lo hi : Nat)
    (h : replayRequest s afterSeq = .range lo hi) :
    s.retainedFrom ≤ lo ∧ hi = s.publishedSeq ∧ lo ≤ hi := by
  unfold replayRequest at h
  by_cases h1 : s.attached = true
  · by_cases h2 : s.publishedSeq ≤ afterSeq
    · simp [h1, h2] at h
    · by_cases h3 : afterSeq + 1 < s.retainedFrom
      · simp [h1, h2, h3] at h
      · simp only [h1, h2, h3, Bool.not_true, ite_false] at h
        cases h
        omega
  · simp [h1] at h

/-- 断开之后不能再发布增量。 -/
theorem publish_refused_after_detach (s : State) (seq : Nat) (h : s.attached = false) :
    (publish s seq).2 ≠ .ok := by
  simp [publish, h]

/-- 确认进度不能倒退。 -/
theorem ack_no_backwards (s : State) (seq : Nat) (h : seq < s.watermark) :
    (ack s seq).2 ≠ .ok := by
  unfold ack
  by_cases ha : s.attached = true
  · simp [ha, h]
  · simp [ha]

/-- 确认进度不能超过已发布序号。 -/
theorem ack_not_past_published (s : State) (seq : Nat) (h : s.publishedSeq < seq) :
    (ack s seq).2 ≠ .ok := by
  unfold ack
  by_cases ha : s.attached = true
  · by_cases hw : seq < s.watermark
    · simp [ha, hw]
    · simp [ha, hw, h]
  · simp [ha]

/-- 宽限过期只取消一次。 -/
theorem grace_once (s : State) (allDetached : Bool) (h : (expireGrace s allDetached).2 = .ok) :
    (expireGrace (expireGrace s allDetached).1 allDetached).2 ≠ .ok := by
  by_cases ha : s.graceActive = true
  · by_cases hd : s.graceDone = true
    · simp [expireGrace, ha, hd] at h
    · by_cases hx : allDetached = true
      · have hf : (expireGrace s allDetached).1
            = { s with graceActive := false, graceDone := true } := by
          simp [expireGrace, ha, hd, hx]
        rw [hf]
        simp [expireGrace]
      · simp [expireGrace, ha, hd, hx] at h
  · simp [expireGrace, ha] at h

/-- 还有连接连着时，宽限到点不取消（返回 wrongPhase）。 -/
theorem grace_needs_all_detached (s : State) (allDetached : Bool)
    (h : (expireGrace s allDetached).2 = .ok) : allDetached = true := by
  by_cases ha : s.graceActive = true
  · by_cases hd : s.graceDone = true
    · simp [expireGrace, ha, hd] at h
    · by_cases hx : allDetached = true
      · exact hx
      · simp [expireGrace, ha, hd, hx] at h
  · simp [expireGrace, ha] at h

/-- 重连之后宽限不再生效。 -/
theorem reconnected_clears_grace (s : State) : (reconnected s).1.graceActive = false := by
  unfold reconnected
  by_cases h : s.graceActive = true <;> simp_all

end AgentxxVerify.M6
