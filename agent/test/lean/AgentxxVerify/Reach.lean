/-
可达状态不变式与单调性。

每个模块定义 `Reachable`（从初始状态经模型操作能到达的状态）与一个状态不变量 `Inv`，
证明 `reachable_inv : Reachable s → Inv s`。

单调性（操作之后某个字段不比之前小或之前大）：

- M1：`writerEpoch` 只增（`openSession` 与 `cancel`，其余操作不改它）；
- M5：`gen` 只增（`beginMount`，其余操作不改它）；
- M6：`publishedSeq` 只增（`publish`），其余操作保持它不变（`*_publishedSeq` 定理）。

M6 没有在所有操作下都成立的状态字段关系（关注序号、缓冲起点可由调用方任意设置），
它的 `Inv` 是 `True`，可达状态的约束体现在单调性定理里。
-/
import AgentxxVerify.M1Session
import AgentxxVerify.M2Tool
import AgentxxVerify.M2Policy
import AgentxxVerify.M3Task
import AgentxxVerify.M4Event
import AgentxxVerify.M5Extension
import AgentxxVerify.M6Subscriber
import AgentxxVerify.TableOps

namespace AgentxxVerify.M1Reach

open AgentxxVerify
open AgentxxVerify.M1

/-- 可达状态：从初始状态经模型操作能到达的状态 -/
inductive Reachable : State → Prop
  | init : Reachable State.init
  | openSession (s : State) (epoch last committed : Nat) :
      Reachable s → Reachable (openSession s epoch last committed).1
  | prepare (s : State) (count : Nat) : Reachable s → Reachable (prepare s count).1
  | commit (s : State) (count : Nat) : Reachable s → Reachable (commit s count).1
  | release (s : State) : Reachable s → Reachable (release s).1
  | cancel (s : State) : Reachable s → Reachable (cancel s)
  | beginTurn (s : State) (epoch : Nat) : Reachable s → Reachable (beginTurn s epoch).1
  | startStep (s : State) (epoch : Nat) : Reachable s → Reachable (startStep s epoch).1
  | endStep (s : State) (epoch : Nat) : Reachable s → Reachable (endStep s epoch).1
  | endTurn (s : State) (epoch : Nat) : Reachable s → Reachable (endTurn s epoch).1
  | declareTool (s : State) (epoch : Nat) :
      Reachable s → Reachable (declareTool s epoch).1
  | settleTool (s : State) (epoch : Nat) :
      Reachable s → Reachable (settleTool s epoch).1
  | compactionBegin (s : State) (cut spanEnd : Nat) :
      Reachable s → Reachable (compactionBegin s cut spanEnd).1
  | compactionCommit (s : State) (cut spanEnd newUsage : Nat) :
      Reachable s → Reachable (compactionCommit s cut spanEnd newUsage).1
  | compactionAbort (s : State) : Reachable s → Reachable (compactionAbort s).1
  | streamBegin (s : State) : Reachable s → Reachable (streamBegin s).1
  | streamChunk (s : State) : Reachable s → Reachable (streamChunk s).1
  | streamFinalize (s : State) : Reachable s → Reachable (streamFinalize s).1
  | streamAbort (s : State) : Reachable s → Reachable (streamAbort s).1
  | enqueueInput (s : State) (count : Nat) :
      Reachable s → Reachable (enqueueInput s count).1
  | claimInput (s : State) : Reachable s → Reachable (claimInput s).1
  | commitClaim (s : State) : Reachable s → Reachable (commitClaim s).1
  | dropClaim (s : State) : Reachable s → Reachable (dropClaim s).1
  | openInterrupt (s : State) (id epoch : Nat) :
      Reachable s → Reachable (openInterrupt s id epoch).1
  | resolveInterrupt (s : State) (id epoch : Nat) :
      Reachable s → Reachable (resolveInterrupt s id epoch).1

/-- 状态不变量：步骤开着时轮次一定在进行；有认领时认领一定开着 -/
def Inv (s : State) : Prop :=
  (s.stepOpen = true → s.turnActive = true) ∧ (0 < s.inboxClaimed → s.claimOpen = true)

theorem inv_init : Inv State.init := by
  simp [Inv, State.init]

theorem openSession_inv (s : State) (epoch last committed : Nat) (h : Inv s) :
    Inv (openSession s epoch last committed).1 := by
  unfold Inv at h ⊢
  by_cases hc : epoch < s.writerEpoch ∨ last < committed ∨ committed < s.committedSeq
  · simpa [openSession, hc] using h
  · simpa [openSession, hc] using h

theorem prepare_inv (s : State) (count : Nat) (h : Inv s) :
    Inv (prepare s count).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.pending = true
  · simpa [prepare, h1] using h
  · by_cases h2 : count = 0
    · simpa [prepare, h1, h2] using h
    · simpa [prepare, h1, h2] using h

theorem commit_inv (s : State) (count : Nat) (h : Inv s) :
    Inv (commit s count).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.pending = true
  · by_cases h2 : s.pendingCount = count
    · by_cases h3 : 0 < count
      · simpa [commit, h1, h2, h3] using h
      · simpa [commit, h1, h2, h3] using h
    · simpa [commit, h1, h2] using h
  · simpa [commit, h1] using h

theorem release_inv (s : State) (h : Inv s) : Inv (release s).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.pending = true
  · simpa [release, h1] using h
  · simpa [release, h1] using h

theorem cancel_inv (s : State) (h : Inv s) : Inv (cancel s) := by
  unfold Inv at h ⊢
  constructor
  · intro hs
    simp [cancel] at hs
  · simpa [cancel] using h.2

theorem beginTurn_inv (s : State) (epoch : Nat) (h : Inv s) :
    Inv (beginTurn s epoch).1 := by
  unfold Inv at h ⊢
  by_cases h1 : epoch = s.writerEpoch
  · by_cases h2 : s.turnActive = false
    · constructor
      · intro hs
        simp [beginTurn, h1, h2] at hs
      · simpa [beginTurn, h1, h2] using h.2
    · simpa [beginTurn, h1, h2] using h
  · simpa [beginTurn, h1] using h

theorem startStep_inv (s : State) (epoch : Nat) (h : Inv s) :
    Inv (startStep s epoch).1 := by
  unfold Inv at h ⊢
  by_cases h1 : epoch = s.writerEpoch
  · by_cases h2 : s.turnActive = true ∧ s.stepOpen = false
    · constructor
      · intro _
        simp [startStep, h1, h2]
      · simpa [startStep, h1, h2] using h.2
    · simpa [startStep, h1, h2] using h
  · simpa [startStep, h1] using h

theorem endStep_inv (s : State) (epoch : Nat) (h : Inv s) :
    Inv (endStep s epoch).1 := by
  unfold Inv at h ⊢
  by_cases h1 : epoch = s.writerEpoch
  · by_cases h2 : s.turnActive = true ∧ s.stepOpen = true
    · by_cases h3 : s.callsDeclared = s.callsSettled
      · constructor
        · intro hs
          simp [endStep, h1, h2, h3] at hs
        · simpa [endStep, h1, h2, h3] using h.2
      · simpa [endStep, h1, h2, h3] using h
    · simpa [endStep, h1, h2] using h
  · simpa [endStep, h1] using h

theorem endTurn_inv (s : State) (epoch : Nat) (h : Inv s) :
    Inv (endTurn s epoch).1 := by
  unfold Inv at h ⊢
  by_cases h1 : epoch = s.writerEpoch
  · by_cases h2 : s.turnActive = true ∧ s.stepOpen = false
    · constructor
      · intro hs
        simp [endTurn, h1, h2] at hs
      · simpa [endTurn, h1, h2] using h.2
    · simpa [endTurn, h1, h2] using h
  · simpa [endTurn, h1] using h

theorem declareTool_inv (s : State) (epoch : Nat) (h : Inv s) :
    Inv (declareTool s epoch).1 := by
  unfold Inv at h ⊢
  by_cases h1 : epoch = s.writerEpoch
  · by_cases h2 : s.turnActive = true ∧ s.stepOpen = true
    · simpa [declareTool, h1, h2] using h
    · simpa [declareTool, h1, h2] using h
  · simpa [declareTool, h1] using h

theorem settleTool_inv (s : State) (epoch : Nat) (h : Inv s) :
    Inv (settleTool s epoch).1 := by
  unfold Inv at h ⊢
  by_cases h1 : epoch = s.writerEpoch
  · by_cases h2 : s.turnActive = true ∧ s.stepOpen = true
    · by_cases h3 : s.callsSettled < s.callsDeclared
      · simpa [settleTool, h1, h2, h3] using h
      · simpa [settleTool, h1, h2, h3] using h
    · simpa [settleTool, h1, h2] using h
  · simpa [settleTool, h1] using h

theorem compactionBegin_inv (s : State) (cut spanEnd : Nat) (h : Inv s) :
    Inv (compactionBegin s cut spanEnd).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.compacting = true
  · simpa [compactionBegin, hc] using h
  · simpa [compactionBegin, hc] using h

theorem compactionCommit_inv (s : State) (cut spanEnd newUsage : Nat) (h : Inv s) :
    Inv (compactionCommit s cut spanEnd newUsage).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.compacting = true ∧ s.compactCut = cut ∧ s.compactSpan = spanEnd
  · by_cases h2 : cutSafe s cut
    · simpa [compactionCommit, h1, h2] using h
    · simpa [compactionCommit, h1, h2] using h
  · simpa [compactionCommit, h1] using h

theorem compactionAbort_inv (s : State) (h : Inv s) : Inv (compactionAbort s).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.compacting = true
  · simpa [compactionAbort, hc] using h
  · simpa [compactionAbort, hc] using h

theorem streamBegin_inv (s : State) (h : Inv s) : Inv (streamBegin s).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.streamOpen = true
  · simpa [streamBegin, hc] using h
  · simpa [streamBegin, hc] using h

theorem streamChunk_inv (s : State) (h : Inv s) : Inv (streamChunk s).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.streamOpen = true
  · simpa [streamChunk, hc] using h
  · simpa [streamChunk, hc] using h

theorem streamFinalize_inv (s : State) (h : Inv s) : Inv (streamFinalize s).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.streamOpen = true
  · by_cases h2 : s.pending = true
    · simpa [streamFinalize, h1, h2] using h
    · simpa [streamFinalize, h1, h2] using h
  · simpa [streamFinalize, h1] using h

theorem streamAbort_inv (s : State) (h : Inv s) : Inv (streamAbort s).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.streamOpen = true
  · simpa [streamAbort, hc] using h
  · simpa [streamAbort, hc] using h

theorem enqueueInput_inv (s : State) (count : Nat) (h : Inv s) :
    Inv (enqueueInput s count).1 := by
  unfold Inv at h ⊢
  by_cases hc : count = 0
  · simpa [enqueueInput, hc] using h
  · simpa [enqueueInput, hc] using h

theorem claimInput_inv (s : State) (h : Inv s) : Inv (claimInput s).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.claimOpen = true
  · simpa [claimInput, h1] using h
  · by_cases h2 : s.inboxQueued = 0
    · simpa [claimInput, h1, h2] using h
    · constructor
      · simpa [claimInput, h1, h2] using h.1
      · intro _
        simp [claimInput, h1, h2]

theorem commitClaim_inv (s : State) (h : Inv s) : Inv (commitClaim s).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.claimOpen = true
  · constructor
    · simpa [commitClaim, hc] using h.1
    · intro hs
      simp [commitClaim, hc] at hs
  · simpa [commitClaim, hc] using h

theorem dropClaim_inv (s : State) (h : Inv s) : Inv (dropClaim s).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.claimOpen = true
  · constructor
    · simpa [dropClaim, hc] using h.1
    · intro hs
      simp [dropClaim, hc] at hs
  · simpa [dropClaim, hc] using h

theorem openInterrupt_inv (s : State) (id epoch : Nat) (h : Inv s) :
    Inv (openInterrupt s id epoch).1 := by
  unfold Inv at h ⊢
  by_cases h1 : epoch ≠ s.writerEpoch
  · simpa [openInterrupt, h1] using h
  · by_cases h2 : s.interruptOpen = true
    · simpa [openInterrupt, h1, h2] using h
    · simpa [openInterrupt, h1, h2] using h

theorem resolveInterrupt_inv (s : State) (id epoch : Nat) (h : Inv s) :
    Inv (resolveInterrupt s id epoch).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.interruptOpen = true
  · by_cases h2 : id = s.interruptId ∧ epoch = s.writerEpoch ∧ epoch = s.interruptEpoch
    · obtain ⟨h2a, h2b, h2c⟩ := h2
      have hwe : s.writerEpoch = s.interruptEpoch := by rw [← h2b, h2c]
      simpa [resolveInterrupt, h1, h2a, h2b, h2c, hwe] using h
    · simpa [resolveInterrupt, h1, h2] using h
  · simpa [resolveInterrupt, h1] using h

/-- 所有可达状态都满足不变量 -/
theorem reachable_inv (s : State) (h : Reachable s) : Inv s := by
  induction h with
  | init => exact inv_init
  | openSession s epoch last committed _ ih => exact openSession_inv s epoch last committed ih
  | prepare s count _ ih => exact prepare_inv s count ih
  | commit s count _ ih => exact commit_inv s count ih
  | release s _ ih => exact release_inv s ih
  | cancel s _ ih => exact cancel_inv s ih
  | beginTurn s epoch _ ih => exact beginTurn_inv s epoch ih
  | startStep s epoch _ ih => exact startStep_inv s epoch ih
  | endStep s epoch _ ih => exact endStep_inv s epoch ih
  | endTurn s epoch _ ih => exact endTurn_inv s epoch ih
  | declareTool s epoch _ ih => exact declareTool_inv s epoch ih
  | settleTool s epoch _ ih => exact settleTool_inv s epoch ih
  | compactionBegin s cut spanEnd _ ih => exact compactionBegin_inv s cut spanEnd ih
  | compactionCommit s cut spanEnd newUsage _ ih =>
    exact compactionCommit_inv s cut spanEnd newUsage ih
  | compactionAbort s _ ih => exact compactionAbort_inv s ih
  | streamBegin s _ ih => exact streamBegin_inv s ih
  | streamChunk s _ ih => exact streamChunk_inv s ih
  | streamFinalize s _ ih => exact streamFinalize_inv s ih
  | streamAbort s _ ih => exact streamAbort_inv s ih
  | enqueueInput s count _ ih => exact enqueueInput_inv s count ih
  | claimInput s _ ih => exact claimInput_inv s ih
  | commitClaim s _ ih => exact commitClaim_inv s ih
  | dropClaim s _ ih => exact dropClaim_inv s ih
  | openInterrupt s id epoch _ ih => exact openInterrupt_inv s id epoch ih
  | resolveInterrupt s id epoch _ ih => exact resolveInterrupt_inv s id epoch ih

/-! ### 单调性 -/

/-- 打开会话（成功时）采用给定代次，代次不比原来小。 -/
theorem openSession_epoch_mono (s : State) (epoch last committed : Nat) :
    s.writerEpoch ≤ (openSession s epoch last committed).1.writerEpoch := by
  unfold openSession
  by_cases hc : epoch < s.writerEpoch ∨ last < committed ∨ committed < s.committedSeq
  · simp [hc]
  · simp [hc]
    omega

/-- 取消推进写入代次。 -/
theorem cancel_epoch_mono (s : State) : s.writerEpoch ≤ (cancel s).writerEpoch := by
  simp [cancel]

end AgentxxVerify.M1Reach

namespace AgentxxVerify.M2Reach

open AgentxxVerify
open AgentxxVerify.M2

/-- 可达状态：从初始状态经模型操作能到达的状态 -/
inductive Reachable : State → Prop
  | init : Reachable State.init
  | declare (s : State) (step tag : Nat) : Reachable s → Reachable (declare s step tag).1
  | decide (s : State) (tok : Token) (d : Decision) (step : Nat) :
      Reachable s → Reachable (AgentxxVerify.M2.decide s tok d step).1
  | resolveAsk (s : State) (tok : Token) (o : AskOutcome) :
      Reachable s → Reachable (resolveAsk s tok o).1
  | grant (s : State) (tok : Token) : Reachable s → Reachable (grant s tok).1
  | dispatch (s : State) (tok : Token) : Reachable s → Reachable (dispatch s tok).1
  | settle (s : State) (tok : Token) : Reachable s → Reachable (settle s tok).1
  | publish (s : State) (tok : Token) : Reachable s → Reachable (publish s tok).1
  | cancel (s : State) : Reachable s → Reachable (cancel s).1
  | stepEnd (s : State) (step : Nat) : Reachable s → Reachable (stepEnd s step).1

/-- 所有可达状态都满足位置不变量（复用 `M2Tool.lean` 的 `inv_*`） -/
theorem reachable_inv (s : State) (h : Reachable s) : Inv s := by
  induction h with
  | init => exact inv_init
  | declare s step tag _ ih => exact inv_declare s step tag ih
  | decide s tok d step _ ih => exact inv_decide s tok d step ih
  | resolveAsk s tok o _ ih => exact inv_resolveAsk s tok o ih
  | grant s tok _ ih => exact inv_grant s tok ih
  | dispatch s tok _ ih => exact inv_dispatch s tok ih
  | settle s tok _ ih => exact inv_settle s tok ih
  | publish s tok _ ih => exact inv_publish s tok ih
  | cancel s _ ih => exact inv_cancel s ih
  | stepEnd s step _ ih => exact inv_stepEnd s step ih

end AgentxxVerify.M2Reach

namespace AgentxxVerify.M2PolicyReach

open AgentxxVerify
open AgentxxVerify.M2Policy

/-- 可达状态：从初始状态经模型操作能到达的状态 -/
inductive Reachable : State → Prop
  | init : Reachable State.init
  | registerMode (s : State) (id source : Nat) (requiresAsk : Bool) :
      Reachable s → Reachable (registerMode s id source requiresAsk).1
  | unregisterMode (s : State) (id : Nat) :
      Reachable s → Reachable (unregisterMode s id).1
  | setMode (s : State) (id : Nat) : Reachable s → Reachable (setMode s id).1
  | resolveAsk (s : State) (askId : Nat) : Reachable s → Reachable (resolveAsk s askId).1
  | setFullAuth (s : State) (askId : Nat) :
      Reachable s → Reachable (setFullAuth s askId).1
  | disableFullAuth (s : State) : Reachable s → Reachable (disableFullAuth s).1
  | rememberRule (s : State) : Reachable s → Reachable (rememberRule s).1
  | decide (s : State) (fact : Verdict) :
      Reachable s → Reachable (AgentxxVerify.M2Policy.decide s fact).1

/-- 状态不变量：完全授权一定来自最近一次已处理的询问 -/
def Inv (s : State) : Prop := s.fullAuth = true → ∃ id, s.resolvedAsk = some id

theorem inv_init : Inv State.init := by
  intro h
  simp [State.init] at h

theorem registerMode_inv (s : State) (id source : Nat) (requiresAsk : Bool) (h : Inv s) :
    Inv (registerMode s id source requiresAsk).1 := by
  unfold Inv at h ⊢
  by_cases hc : (s.modes id).used = true
  · simpa [registerMode, hc] using h
  · simpa [registerMode, hc] using h

theorem unregisterMode_inv (s : State) (id : Nat) (h : Inv s) :
    Inv (unregisterMode s id).1 := by
  unfold Inv at h ⊢
  by_cases hc : (s.modes id).used = true
  · simpa [unregisterMode, hc] using h
  · simpa [unregisterMode, hc] using h

theorem setMode_inv (s : State) (id : Nat) (h : Inv s) : Inv (setMode s id).1 := by
  unfold Inv at h ⊢
  by_cases hc : (s.modes id).used = true
  · simpa [setMode, hc] using h
  · simpa [setMode, hc] using h

theorem resolveAsk_inv (s : State) (askId : Nat) (_h : Inv s) :
    Inv (resolveAsk s askId).1 := by
  unfold Inv at _h ⊢
  intro _
  exact ⟨askId, by simp [resolveAsk]⟩

theorem setFullAuth_inv (s : State) (askId : Nat) (h : Inv s) :
    Inv (setFullAuth s askId).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.resolvedAsk = some askId
  · intro _
    exact ⟨askId, by simp [setFullAuth, hc]⟩
  · simpa [setFullAuth, hc] using h

theorem disableFullAuth_inv (s : State) (_h : Inv s) :
    Inv (disableFullAuth s).1 := by
  unfold Inv at _h ⊢
  intro hf
  simp [disableFullAuth] at hf

theorem rememberRule_inv (s : State) (h : Inv s) : Inv (rememberRule s).1 := by
  unfold Inv at h ⊢
  simpa [rememberRule] using h

theorem decide_inv (s : State) (fact : Verdict) (h : Inv s) :
    Inv (AgentxxVerify.M2Policy.decide s fact).1 := by
  unfold Inv at h ⊢
  by_cases hc : (s.modes s.currentMode).used = true
  · simpa [AgentxxVerify.M2Policy.decide, hc] using h
  · simpa [AgentxxVerify.M2Policy.decide, hc] using h

/-- 所有可达状态都满足不变量 -/
theorem reachable_inv (s : State) (h : Reachable s) : Inv s := by
  induction h with
  | init => exact inv_init
  | registerMode s id source requiresAsk _ ih =>
    exact registerMode_inv s id source requiresAsk ih
  | unregisterMode s id _ ih => exact unregisterMode_inv s id ih
  | setMode s id _ ih => exact setMode_inv s id ih
  | resolveAsk s askId _ ih => exact resolveAsk_inv s askId ih
  | setFullAuth s askId _ ih => exact setFullAuth_inv s askId ih
  | disableFullAuth s _ ih => exact disableFullAuth_inv s ih
  | rememberRule s _ ih => exact rememberRule_inv s ih
  | decide s fact _ ih => exact decide_inv s fact ih

end AgentxxVerify.M2PolicyReach

namespace AgentxxVerify.M3Reach

open AgentxxVerify
open AgentxxVerify.M3

/-- 可达状态：从初始状态经模型操作能到达的状态 -/
inductive Reachable : State → Prop
  | init : Reachable State.init
  | admit (s : State) : Reachable s → Reachable (admit s).1
  | start (s : State) : Reachable s → Reachable (start s).1
  | finish (s : State) (ok : Bool) : Reachable s → Reachable (finish s ok).1
  | cancel (s : State) : Reachable s → Reachable (cancel s).1
  | registerWaiter (s : State) : Reachable s → Reachable (registerWaiter s).1
  | deliver (s : State) : Reachable s → Reachable (deliver s).1
  | claimResult (s : State) : Reachable s → Reachable (claimResult s).1
  | prune (s : State) : Reachable s → Reachable (prune s).1

/-- 状态不变量：已回收的任务一定在终态 -/
def Inv (s : State) : Prop := M3Table.RecordOk s

/-- 所有可达状态都满足不变量 -/
theorem reachable_inv (s : State) (h : Reachable s) : Inv s := by
  induction h with
  | init => exact M3Table.recordOk_init
  | admit s _ ih => exact M3Table.admit_recordOk s ih
  | start s _ ih => exact M3Table.start_recordOk s ih
  | finish s ok _ ih => exact M3Table.finish_recordOk s ok ih
  | cancel s _ ih => exact M3Table.cancel_recordOk s ih
  | registerWaiter s _ ih => exact M3Table.registerWaiter_recordOk s ih
  | deliver s _ ih => exact M3Table.deliver_recordOk s ih
  | claimResult s _ ih => exact M3Table.claimResult_recordOk s ih
  | prune s _ ih => exact M3Table.prune_recordOk s ih

end AgentxxVerify.M3Reach

namespace AgentxxVerify.M4Reach

open AgentxxVerify
open AgentxxVerify.M4

/-- 可达状态：从初始状态经模型操作能到达的状态 -/
inductive Reachable : State → Prop
  | init : Reachable State.init
  | define (s : State) (owner mask : Nat) : Reachable s → Reachable (define s owner mask).1
  | publish (s : State) (who : Nat) : Reachable s → Reachable (publish s who).1
  | endEvent (s : State) (who : Nat) : Reachable s → Reachable (endEvent s who).1
  | remove (s : State) (who : Nat) : Reachable s → Reachable (remove s who).1
  | watch (s : State) : Reachable s → Reachable (watch s).1
  | fulfill (s : State) : Reachable s → Reachable (fulfill s).1
  | expire (s : State) : Reachable s → Reachable (expire s).1
  | cancelWait (s : State) : Reachable s → Reachable (cancelWait s).1
  | armTimer (s : State) : Reachable s → Reachable (armTimer s).1
  | fireTimer (s : State) : Reachable s → Reachable (fireTimer s).1
  | cancelTimer (s : State) : Reachable s → Reachable (cancelTimer s).1

/-- 状态不变量：有等待记录的事件一定登记过 -/
def Inv (s : State) : Prop := s.wait = .none ∨ s.defined = true

theorem inv_init : Inv State.init := by
  simp [Inv, State.init]

theorem define_inv (s : State) (owner mask : Nat) (_h : Inv s) :
    Inv (define s owner mask).1 := by
  unfold Inv at _h ⊢
  by_cases hc : s.defined = true
  · simp [define, hc]
  · simp [define, hc]

theorem publish_inv (s : State) (who : Nat) (h : Inv s) : Inv (publish s who).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.defined = true
  · by_cases h2 : s.ev = .removed
    · simp [publish, h1, h2]
    · by_cases h3 : canPublish s who = true
      · simp [publish, h1, h2, h3]
      · simp [publish, h1, h2, h3]
  · simpa [publish, h1] using h

theorem endEvent_inv (s : State) (who : Nat) (h : Inv s) : Inv (endEvent s who).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.defined = true
  · by_cases h2 : who = s.owner
    · by_cases h3 : s.ev = .open
      · simp [endEvent, h1, h2, h3]
      · simp [endEvent, h1, h2, h3]
    · simp [endEvent, h1, h2]
  · simpa [endEvent, h1] using h

theorem remove_inv (s : State) (who : Nat) (h : Inv s) : Inv (remove s who).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.defined = true
  · by_cases h2 : who = s.owner
    · by_cases h3 : s.ev = .removed
      · simp [remove, h1, h2, h3]
      · simp [remove, h1, h2, h3]
    · simp [remove, h1, h2]
  · simpa [remove, h1] using h

theorem watch_inv (s : State) (h : Inv s) : Inv (watch s).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.defined = true
  · by_cases h2 : s.wait = .none
    · simp [watch, h1, h2]
    · simp [watch, h1, h2]
  · simpa [watch, h1] using h

theorem fulfill_inv (s : State) (h : Inv s) : Inv (fulfill s).1 := by
  unfold Inv at h ⊢
  by_cases hw : s.wait = .pending
  · have hdef : s.defined = true := by
      rcases h with hnone | hdef
      · rw [hw] at hnone
        simp at hnone
      · exact hdef
    simp [fulfill, hw, hdef]
  · simpa [fulfill, hw] using h

theorem expire_inv (s : State) (h : Inv s) : Inv (expire s).1 := by
  unfold Inv at h ⊢
  by_cases hw : s.wait = .pending
  · have hdef : s.defined = true := by
      rcases h with hnone | hdef
      · rw [hw] at hnone
        simp at hnone
      · exact hdef
    simp [expire, hw, hdef]
  · simpa [expire, hw] using h

theorem cancelWait_inv (s : State) (h : Inv s) : Inv (cancelWait s).1 := by
  unfold Inv at h ⊢
  by_cases hw : s.wait = .pending
  · have hdef : s.defined = true := by
      rcases h with hnone | hdef
      · rw [hw] at hnone
        simp at hnone
      · exact hdef
    simp [cancelWait, hw, hdef]
  · simpa [cancelWait, hw] using h

theorem armTimer_inv (s : State) (h : Inv s) : Inv (armTimer s).1 := by
  unfold Inv at h ⊢
  simpa [armTimer] using h

theorem fireTimer_inv (s : State) (h : Inv s) : Inv (fireTimer s).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.timerArmed = true
  · simpa [fireTimer, hc] using h
  · simpa [fireTimer, hc] using h

theorem cancelTimer_inv (s : State) (h : Inv s) : Inv (cancelTimer s).1 := by
  unfold Inv at h ⊢
  simpa [cancelTimer] using h

/-- 所有可达状态都满足不变量 -/
theorem reachable_inv (s : State) (h : Reachable s) : Inv s := by
  induction h with
  | init => exact inv_init
  | define s owner mask _ ih => exact define_inv s owner mask ih
  | publish s who _ ih => exact publish_inv s who ih
  | endEvent s who _ ih => exact endEvent_inv s who ih
  | remove s who _ ih => exact remove_inv s who ih
  | watch s _ ih => exact watch_inv s ih
  | fulfill s _ ih => exact fulfill_inv s ih
  | expire s _ ih => exact expire_inv s ih
  | cancelWait s _ ih => exact cancelWait_inv s ih
  | armTimer s _ ih => exact armTimer_inv s ih
  | fireTimer s _ ih => exact fireTimer_inv s ih
  | cancelTimer s _ ih => exact cancelTimer_inv s ih

end AgentxxVerify.M4Reach

namespace AgentxxVerify.M5Reach

open AgentxxVerify
open AgentxxVerify.M5

/-- 可达状态：从初始状态经模型操作能到达的状态（分发计划的操作不改记录，不列出） -/
inductive Reachable : State → Prop
  | init : Reachable ({} : State)
  | loadInstance (s : State) : Reachable s → Reachable (loadInstance s).1
  | stopInstance (s : State) : Reachable s → Reachable (stopInstance s).1
  | destroyInstance (s : State) : Reachable s → Reachable (destroyInstance s).1
  | beginMount (s : State) (gen : Nat) : Reachable s → Reachable (beginMount s gen).1
  | registerItem (s : State) (tokGen : Nat) :
      Reachable s → Reachable (registerItem s tokGen).1
  | sealMount (s : State) (tokGen : Nat) : Reachable s → Reachable (sealMount s tokGen).1
  | unmountBegin (s : State) (tokGen : Nat) :
      Reachable s → Reachable (unmountBegin s tokGen).1
  | acquireLease (s : State) (tokGen : Nat) :
      Reachable s → Reachable (acquireLease s tokGen).1
  | releaseLease (s : State) : Reachable s → Reachable (releaseLease s).1
  | cleanupComplete (s : State) : Reachable s → Reachable (cleanupComplete s).1
  | cleanupTimeout (s : State) : Reachable s → Reachable (cleanupTimeout s).1
  | receiveReceipt (s : State) : Reachable s → Reachable (receiveReceipt s).1

/-- 状态不变量：收到清理应答之后挂载一定处于已释放 -/
def Inv (s : State) : Prop := s.cleanupReceipt = true → s.mnt = .released

theorem inv_init : Inv ({} : State) := by
  unfold Inv
  intro h
  simp at h

theorem loadInstance_inv (s : State) (h : Inv s) : Inv (loadInstance s).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.inst = .loading
  · simpa [loadInstance, hc] using h
  · simpa [loadInstance, hc] using h

theorem stopInstance_inv (s : State) (h : Inv s) : Inv (stopInstance s).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.inst = .running
  · by_cases h2 : s.mnt = .idle ∨ s.mnt = .released
    · simpa [stopInstance, h1, h2] using h
    · simpa [stopInstance, h1, h2] using h
  · simpa [stopInstance, h1] using h

theorem destroyInstance_inv (s : State) (h : Inv s) : Inv (destroyInstance s).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.inst = .stopped
  · simpa [destroyInstance, hc] using h
  · simpa [destroyInstance, hc] using h

theorem beginMount_inv (s : State) (gen : Nat) (h : Inv s) :
    Inv (beginMount s gen).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.inst = .running
  · by_cases h2 : s.gen < gen
    · by_cases h3 : canBeginFrom s
      · intro hc
        simp [beginMount, h1, h2, h3] at hc
      · simpa [beginMount, h1, h2, h3] using h
    · simpa [beginMount, h1, h2] using h
  · simpa [beginMount, h1] using h

theorem registerItem_inv (s : State) (tokGen : Nat) (h : Inv s) :
    Inv (registerItem s tokGen).1 := by
  unfold Inv at h ⊢
  by_cases h1 : tokGen = s.gen
  · by_cases h2 : s.mnt = .mounting
    · simpa [registerItem, h1, h2] using h
    · simpa [registerItem, h1, h2] using h
  · simpa [registerItem, h1] using h

theorem sealMount_inv (s : State) (tokGen : Nat) (h : Inv s) :
    Inv (sealMount s tokGen).1 := by
  unfold Inv at h ⊢
  by_cases h1 : tokGen = s.gen
  · by_cases h2 : s.mnt = .mounting
    · intro hc
      simp [sealMount, h1, h2] at hc ⊢
      have hrel : s.mnt = .released := h hc
      rw [h2] at hrel
      exact absurd hrel (by decide)
    · simpa [sealMount, h1, h2] using h
  · simpa [sealMount, h1] using h

theorem unmountBegin_inv (s : State) (tokGen : Nat) (h : Inv s) :
    Inv (unmountBegin s tokGen).1 := by
  unfold Inv at h ⊢
  by_cases h1 : tokGen = s.gen
  · by_cases h2 : s.mnt = .mounting ∨ s.mnt = .active
    · intro hc
      simp [unmountBegin, h1, h2] at hc ⊢
      have hrel : s.mnt = .released := h hc
      rcases h2 with hm | hm
      · rw [hm] at hrel
        exact absurd hrel (by decide)
      · rw [hm] at hrel
        exact absurd hrel (by decide)
    · simpa [unmountBegin, h1, h2] using h
  · simpa [unmountBegin, h1] using h

theorem acquireLease_inv (s : State) (tokGen : Nat) (h : Inv s) :
    Inv (acquireLease s tokGen).1 := by
  unfold Inv at h ⊢
  by_cases h1 : tokGen = s.gen
  · by_cases h2 : s.mnt = .active
    · intro hc
      simp [acquireLease, h1, h2] at hc ⊢
      have hrel : s.mnt = .released := h hc
      rw [h2] at hrel
      exact absurd hrel (by decide)
    · simpa [acquireLease, h1, h2] using h
  · simpa [acquireLease, h1] using h

theorem releaseLease_inv (s : State) (h : Inv s) : Inv (releaseLease s).1 := by
  unfold Inv at h ⊢
  by_cases hc : s.leases = 0
  · simpa [releaseLease, hc] using h
  · simpa [releaseLease, hc] using h

theorem cleanupComplete_inv (s : State) (h : Inv s) : Inv (cleanupComplete s).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.mnt = .unmounting
  · by_cases h2 : s.leases = 0
    · intro _
      simp [cleanupComplete, h1, h2]
    · simpa [cleanupComplete, h1, h2] using h
  · simpa [cleanupComplete, h1] using h

theorem cleanupTimeout_inv (s : State) (h : Inv s) : Inv (cleanupTimeout s).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.mnt = .unmounting
  · intro hc
    simp [cleanupTimeout, h1] at hc ⊢
    have hrel : s.mnt = .released := h hc
    rw [h1] at hrel
    exact absurd hrel (by decide)
  · simpa [cleanupTimeout, h1] using h

theorem receiveReceipt_inv (s : State) (h : Inv s) : Inv (receiveReceipt s).1 := by
  unfold Inv at h ⊢
  by_cases h1 : s.mnt = .quarantined
  · intro _
    simp [receiveReceipt, h1]
  · simpa [receiveReceipt, h1] using h

/-- 所有可达状态都满足不变量 -/
theorem reachable_inv (s : State) (h : Reachable s) : Inv s := by
  induction h with
  | init => exact inv_init
  | loadInstance s _ ih => exact loadInstance_inv s ih
  | stopInstance s _ ih => exact stopInstance_inv s ih
  | destroyInstance s _ ih => exact destroyInstance_inv s ih
  | beginMount s gen _ ih => exact beginMount_inv s gen ih
  | registerItem s tokGen _ ih => exact registerItem_inv s tokGen ih
  | sealMount s tokGen _ ih => exact sealMount_inv s tokGen ih
  | unmountBegin s tokGen _ ih => exact unmountBegin_inv s tokGen ih
  | acquireLease s tokGen _ ih => exact acquireLease_inv s tokGen ih
  | releaseLease s _ ih => exact releaseLease_inv s ih
  | cleanupComplete s _ ih => exact cleanupComplete_inv s ih
  | cleanupTimeout s _ ih => exact cleanupTimeout_inv s ih
  | receiveReceipt s _ ih => exact receiveReceipt_inv s ih

/-- 开始挂载之后代次不比之前小（成功时严格增大） -/
theorem beginMount_gen_mono (s : State) (gen : Nat) :
    s.gen ≤ (beginMount s gen).1.gen := by
  unfold beginMount
  by_cases h1 : s.inst = .running
  · by_cases h2 : s.gen < gen
    · by_cases h3 : canBeginFrom s
      · simp [h1, h2, h3]
        omega
      · simp [h1, h2, h3]
    · simp [h1, h2]
  · simp [h1]

end AgentxxVerify.M5Reach

namespace AgentxxVerify.M6Reach

open AgentxxVerify
open AgentxxVerify.M6

/-- 可达状态：从初始状态经模型操作能到达的状态 -/
inductive Reachable : State → Prop
  | init : Reachable State.init
  | attach (s : State) (seq : Nat) : Reachable s → Reachable (attach s seq).1
  | detach (s : State) : Reachable s → Reachable (detach s).1
  | publish (s : State) (seq : Nat) : Reachable s → Reachable (publish s seq).1
  | ack (s : State) (seq : Nat) : Reachable s → Reachable (ack s seq).1
  | beginGrace (s : State) : Reachable s → Reachable (beginGrace s).1
  | expireGrace (s : State) (allDetached : Bool) :
      Reachable s → Reachable (expireGrace s allDetached).1
  | reconnected (s : State) : Reachable s → Reachable (reconnected s).1

/-- 状态不变量：没有在所有操作下都成立的字段关系 -/
def Inv (_s : State) : Prop := True

theorem reachable_inv (s : State) (h : Reachable s) : Inv s := by
  induction h with
  | init => trivial
  | attach _ _ _ => trivial
  | detach _ _ => trivial
  | publish _ _ _ => trivial
  | ack _ _ _ => trivial
  | beginGrace _ _ => trivial
  | expireGrace _ _ _ => trivial
  | reconnected _ _ => trivial

/-! ### 单调性：`publishedSeq` 只增 -/

theorem attach_publishedSeq (s : State) (seq : Nat) :
    (attach s seq).1.publishedSeq = s.publishedSeq := by
  by_cases h : s.attached = true <;> simp [attach, h]

theorem detach_publishedSeq (s : State) :
    (detach s).1.publishedSeq = s.publishedSeq := by
  by_cases h : s.attached = true <;> simp [detach, h]

theorem publish_publishedSeq_mono (s : State) (seq : Nat) :
    s.publishedSeq ≤ (publish s seq).1.publishedSeq := by
  unfold publish
  by_cases h1 : s.attached = true
  · by_cases h2 : seq ≤ s.publishedSeq
    · simp [h1, h2]
    · have hlt : s.publishedSeq < seq := Nat.lt_of_not_le h2
      simp [h1, h2]
      omega
  · simp [h1]

theorem ack_publishedSeq (s : State) (seq : Nat) :
    (ack s seq).1.publishedSeq = s.publishedSeq := by
  unfold ack
  by_cases h1 : s.attached = true
  · by_cases h2 : seq < s.watermark
    · simp [h1, h2]
    · by_cases h3 : seq > s.publishedSeq
      · simp [h1, h2, h3]
      · simp [h1, h2, h3]
  · simp [h1]

theorem beginGrace_publishedSeq (s : State) :
    (beginGrace s).1.publishedSeq = s.publishedSeq := by
  simp [beginGrace]

theorem expireGrace_publishedSeq (s : State) (allDetached : Bool) :
    (expireGrace s allDetached).1.publishedSeq = s.publishedSeq := by
  unfold expireGrace
  by_cases h1 : s.graceActive = true
  · by_cases h2 : s.graceDone = true
    · simp [h1, h2]
    · by_cases h3 : allDetached = true
      · simp [h1, h2, h3]
      · simp [h1, h2, h3]
  · simp [h1]

theorem reconnected_publishedSeq (s : State) :
    (reconnected s).1.publishedSeq = s.publishedSeq := by
  by_cases h : s.graceActive = true <;> simp [reconnected, h]

end AgentxxVerify.M6Reach
