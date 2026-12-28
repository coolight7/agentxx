/-
可达状态不变式与单调性。

每个模块定义 `Reachable`，表示从初始状态经模型操作能到达的状态，并给出一个状态不变量
`Inv`，证明 `reachable_inv : Reachable s → Inv s`。

单调性，即操作之后某个字段不会变小或不会变大：

- Session：`writerEpoch` 只增，由 `openSession` 与 `cancel` 推进，其余操作不改它；
- Extension：`gen` 只增，由 `beginMount` 推进，其余操作不改它；
- Subscriber：`publishedSeq` 只增，由 `publish` 推进，其余操作保持它不变，
  见 `*_publishedSeq` 定理。

Subscriber 没有在所有操作下都成立的状态字段关系：关注序号与缓冲起点可由调用方任意设置。
它的 `Inv` 是 `True`，可达状态的约束体现在单调性定理里。
-/
import AgentxxVerify.Session
import AgentxxVerify.Tool
import AgentxxVerify.Policy
import AgentxxVerify.Task
import AgentxxVerify.Event
import AgentxxVerify.Extension
import AgentxxVerify.Subscriber
import AgentxxVerify.TableOps

namespace AgentxxVerify.SessionReach

open AgentxxVerify
open AgentxxVerify.Session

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

/-! ### 更强的不变量：字段之间的关系 -/

/-- 第二个状态不变量：
- 这一轮的代次不超过写入代次；
- 有未提交的追加当且仅当待提交条数大于零；
- 本步已结算的工具调用数不超过已声明数；
- 有进行中的认领时，认领代次大于零
-/
def Inv2 (s : State) : Prop :=
  s.turnEpoch ≤ s.writerEpoch ∧
    (s.pending = true ↔ 0 < s.pendingCount) ∧
    s.callsSettled ≤ s.callsDeclared ∧
    (s.claimOpen = true → 0 < s.claimGen)

theorem inv2_init : Inv2 State.init := by
  simp [Inv2, State.init]

theorem openSession_inv2 (s : State) (epoch last committed : Nat) (h : Inv2 s) :
    Inv2 (openSession s epoch last committed).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hc : epoch < s.writerEpoch ∨ last < committed ∨ committed < s.committedSeq
  · simpa [openSession, hc] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · have hres : (openSession s epoch last committed).1
        = { s with writerEpoch := epoch, lastSeq := last, committedSeq := committed } := by
      simp [openSession, hc]
    rw [hres]
    refine ⟨?_, h2, h3, h4⟩
    have he : ¬ epoch < s.writerEpoch := fun hh => hc (Or.inl hh)
    have hle : s.writerEpoch ≤ epoch := Nat.le_of_not_lt he
    exact Nat.le_trans h1 hle

theorem prepare_inv2 (s : State) (count : Nat) (h : Inv2 s) :
    Inv2 (prepare s count).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hp : s.pending = true
  · simpa [prepare, hp] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · by_cases hc : count = 0
    · simpa [prepare, hp, hc] using And.intro h1 (And.intro h2 (And.intro h3 h4))
    · have hpos : 0 < count := Nat.pos_of_ne_zero hc
      have hres : (prepare s count).1
          = { s with pending := true, pendingCount := count,
                     lastSeq := max s.lastSeq (s.committedSeq + count) } := by
        simp [prepare, hp, hc]
      rw [hres]
      refine ⟨h1, ?_, h3, h4⟩
      simp [hpos]

theorem commit_inv2 (s : State) (count : Nat) (h : Inv2 s) : Inv2 (commit s count).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hp : s.pending = true
  · by_cases hc : s.pendingCount = count
    · by_cases hpos : 0 < count
      · have hres : (commit s count).1
            = { s with pending := false, pendingCount := 0,
                       committedSeq := s.committedSeq + count } := by
          simp [commit, hp, hc, hpos]
        rw [hres]
        refine ⟨h1, ?_, h3, h4⟩
        simp
      · simpa [commit, hp, hc, hpos] using And.intro h1 (And.intro h2 (And.intro h3 h4))
    · simpa [commit, hp, hc] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · simpa [commit, hp] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem release_inv2 (s : State) (h : Inv2 s) : Inv2 (release s).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hp : s.pending = true
  · have hres : (release s).1 = { s with pending := false, pendingCount := 0 } := by
      simp [release, hp]
    rw [hres]
    refine ⟨h1, ?_, h3, h4⟩
    simp
  · simpa [release, hp] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem cancel_inv2 (s : State) (h : Inv2 s) : Inv2 (cancel s) := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  unfold cancel
  refine ⟨?_, h2, ?_, h4⟩
  · dsimp only
    omega
  · dsimp only
    omega

theorem beginTurn_inv2 (s : State) (epoch : Nat) (h : Inv2 s) :
    Inv2 (beginTurn s epoch).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = false
    · have hres : (beginTurn s epoch).1
          = { s with turnActive := true, turnEpoch := epoch, turnStep := 0, stepOpen := false,
                     callsDeclared := 0, callsSettled := 0, hasOpenPair := false } := by
        simp [beginTurn, he, ha]
      rw [hres]
      refine ⟨?_, h2, ?_, h4⟩
      · dsimp only
        omega
      · dsimp only
        omega
    · simpa [beginTurn, he, ha] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · simpa [beginTurn, he] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem startStep_inv2 (s : State) (epoch : Nat) (h : Inv2 s) :
    Inv2 (startStep s epoch).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = true ∧ s.stepOpen = false
    · have hres : (startStep s epoch).1
          = { s with turnStep := s.turnStep + 1, stepOpen := true,
                     callsDeclared := 0, callsSettled := 0, hasOpenPair := false } := by
        simp [startStep, he, ha]
      rw [hres]
      refine ⟨h1, h2, ?_, h4⟩
      dsimp only
      omega
    · simpa [startStep, he, ha] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · simpa [startStep, he] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem endStep_inv2 (s : State) (epoch : Nat) (h : Inv2 s) :
    Inv2 (endStep s epoch).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = true ∧ s.stepOpen = true
    · by_cases hp : s.callsDeclared = s.callsSettled
      · have hres : (endStep s epoch).1 = { s with stepOpen := false, hasOpenPair := false } := by
          simp [endStep, he, ha, hp]
        rw [hres]
        exact ⟨h1, h2, h3, h4⟩
      · simpa [endStep, he, ha, hp] using And.intro h1 (And.intro h2 (And.intro h3 h4))
    · simpa [endStep, he, ha] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · simpa [endStep, he] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem endTurn_inv2 (s : State) (epoch : Nat) (h : Inv2 s) :
    Inv2 (endTurn s epoch).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = true ∧ s.stepOpen = false
    · have hres : (endTurn s epoch).1 = { s with turnActive := false } := by
        simp [endTurn, he, ha]
      rw [hres]
      exact ⟨h1, h2, h3, h4⟩
    · simpa [endTurn, he, ha] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · simpa [endTurn, he] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem declareTool_inv2 (s : State) (epoch : Nat) (h : Inv2 s) :
    Inv2 (declareTool s epoch).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = true ∧ s.stepOpen = true
    · have hres : (declareTool s epoch).1
          = { s with callsDeclared := s.callsDeclared + 1,
                     hasOpenPair := true, openPairAt := s.lastSeq } := by
        simp [declareTool, he, ha]
      rw [hres]
      refine ⟨h1, h2, ?_, h4⟩
      dsimp only
      omega
    · simpa [declareTool, he, ha] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · simpa [declareTool, he] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem settleTool_inv2 (s : State) (epoch : Nat) (h : Inv2 s) :
    Inv2 (settleTool s epoch).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = true ∧ s.stepOpen = true
    · by_cases hp : s.callsSettled < s.callsDeclared
      · have hres : (settleTool s epoch).1
            = { s with callsSettled := s.callsSettled + 1,
                       hasOpenPair := decide (s.callsSettled + 1 < s.callsDeclared) } := by
          simp [settleTool, he, ha, hp]
        rw [hres]
        refine ⟨h1, h2, ?_, h4⟩
        dsimp only
        omega
      · simpa [settleTool, he, ha, hp] using And.intro h1 (And.intro h2 (And.intro h3 h4))
    · simpa [settleTool, he, ha] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · simpa [settleTool, he] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem compactionBegin_inv2 (s : State) (cut spanEnd : Nat) (h : Inv2 s) :
    Inv2 (compactionBegin s cut spanEnd).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hc : s.compacting = true
  · simpa [compactionBegin, hc] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · have hres : (compactionBegin s cut spanEnd).1
        = { s with compacting := true, compactCut := cut, compactSpan := spanEnd } := by
      simp [compactionBegin, hc]
    rw [hres]
    exact ⟨h1, h2, h3, h4⟩

theorem compactionCommit_inv2 (s : State) (cut spanEnd newUsage : Nat) (h : Inv2 s) :
    Inv2 (compactionCommit s cut spanEnd newUsage).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hm : s.compacting = true ∧ s.compactCut = cut ∧ s.compactSpan = spanEnd
  · by_cases hs : cutSafe s cut
    · have hres : (compactionCommit s cut spanEnd newUsage).1
          = { s with compacting := false, usage := newUsage } := by
        simp [compactionCommit, hm, hs]
      rw [hres]
      exact ⟨h1, h2, h3, h4⟩
    · simpa [compactionCommit, hm, hs] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · simpa [compactionCommit, hm] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem compactionAbort_inv2 (s : State) (h : Inv2 s) :
    Inv2 (compactionAbort s).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hc : s.compacting = true
  · have hres : (compactionAbort s).1 = { s with compacting := false } := by
      simp [compactionAbort, hc]
    rw [hres]
    exact ⟨h1, h2, h3, h4⟩
  · simpa [compactionAbort, hc] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem streamBegin_inv2 (s : State) (h : Inv2 s) : Inv2 (streamBegin s).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hc : s.streamOpen = true
  · simpa [streamBegin, hc] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · have hres : (streamBegin s).1 = { s with streamOpen := true, streamChunks := 0 } := by
      simp [streamBegin, hc]
    rw [hres]
    exact ⟨h1, h2, h3, h4⟩

theorem streamChunk_inv2 (s : State) (h : Inv2 s) : Inv2 (streamChunk s).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hc : s.streamOpen = true
  · have hres : (streamChunk s).1 = { s with streamChunks := s.streamChunks + 1 } := by
      simp [streamChunk, hc]
    rw [hres]
    exact ⟨h1, h2, h3, h4⟩
  · simpa [streamChunk, hc] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem streamFinalize_inv2 (s : State) (h : Inv2 s) : Inv2 (streamFinalize s).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases h1open : s.streamOpen = true
  · by_cases h2pending : s.pending = true
    · simpa [streamFinalize, h1open, h2pending] using And.intro h1 (And.intro h2 (And.intro h3 h4))
    · have hres : (streamFinalize s).1
          = { s with streamOpen := false, pending := true, pendingCount := 1,
                     lastSeq := max s.lastSeq (s.committedSeq + 1) } := by
        simp [streamFinalize, h1open, h2pending]
      rw [hres]
      refine ⟨h1, ?_, h3, h4⟩
      simp
  · simpa [streamFinalize, h1open] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem streamAbort_inv2 (s : State) (h : Inv2 s) : Inv2 (streamAbort s).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hc : s.streamOpen = true
  · have hres : (streamAbort s).1 = { s with streamOpen := false } := by
      simp [streamAbort, hc]
    rw [hres]
    exact ⟨h1, h2, h3, h4⟩
  · simpa [streamAbort, hc] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem enqueueInput_inv2 (s : State) (count : Nat) (h : Inv2 s) :
    Inv2 (enqueueInput s count).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hc : count = 0
  · simpa [enqueueInput, hc] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · have hres : (enqueueInput s count).1 = { s with inboxQueued := s.inboxQueued + count } := by
      simp [enqueueInput, hc]
    rw [hres]
    exact ⟨h1, h2, h3, h4⟩

theorem claimInput_inv2 (s : State) (h : Inv2 s) : Inv2 (claimInput s).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases h1open : s.claimOpen = true
  · simpa [claimInput, h1open] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · by_cases hq : s.inboxQueued = 0
    · simpa [claimInput, h1open, hq] using And.intro h1 (And.intro h2 (And.intro h3 h4))
    · have hres : (claimInput s).1
          = { s with claimOpen := true, claimGen := s.claimGen + 1,
                     inboxClaimed := s.inboxClaimed + s.inboxQueued, inboxQueued := 0 } := by
        simp [claimInput, h1open, hq]
      rw [hres]
      refine ⟨h1, h2, h3, ?_⟩
      intro _
      simp

theorem commitClaim_inv2 (s : State) (h : Inv2 s) : Inv2 (commitClaim s).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hc : s.claimOpen = true
  · have hres : (commitClaim s).1
        = { s with claimOpen := false, inboxPromoted := s.inboxPromoted + s.inboxClaimed,
                   inboxClaimed := 0 } := by
      simp [commitClaim, hc]
    rw [hres]
    refine ⟨h1, h2, h3, ?_⟩
    intro hcl
    simp at hcl
  · simpa [commitClaim, hc] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem dropClaim_inv2 (s : State) (h : Inv2 s) : Inv2 (dropClaim s).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases hc : s.claimOpen = true
  · have hres : (dropClaim s).1 = { s with claimOpen := false, inboxClaimed := 0 } := by
      simp [dropClaim, hc]
    rw [hres]
    refine ⟨h1, h2, h3, ?_⟩
    intro hcl
    simp at hcl
  · simpa [dropClaim, hc] using And.intro h1 (And.intro h2 (And.intro h3 h4))

theorem openInterrupt_inv2 (s : State) (id epoch : Nat) (h : Inv2 s) :
    Inv2 (openInterrupt s id epoch).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases h1ne : epoch ≠ s.writerEpoch
  · simpa [openInterrupt, h1ne] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · by_cases h2open : s.interruptOpen = true
    · simpa [openInterrupt, h1ne, h2open] using And.intro h1 (And.intro h2 (And.intro h3 h4))
    · have hres : (openInterrupt s id epoch).1
          = { s with interruptOpen := true, interruptId := id, interruptEpoch := epoch } := by
        simp [openInterrupt, h1ne, h2open]
      rw [hres]
      exact ⟨h1, h2, h3, h4⟩

theorem resolveInterrupt_inv2 (s : State) (id epoch : Nat) (h : Inv2 s) :
    Inv2 (resolveInterrupt s id epoch).1 := by
  unfold Inv2 at h ⊢
  rcases h with ⟨h1, h2, h3, h4⟩
  by_cases h1open : s.interruptOpen = true
  · by_cases h2ok : id = s.interruptId ∧ epoch = s.writerEpoch ∧ epoch = s.interruptEpoch
    · have hwe : s.writerEpoch = s.interruptEpoch := by
        rw [← h2ok.2.1, h2ok.2.2]
      have hres : (resolveInterrupt s id epoch).1 = { s with interruptOpen := false } := by
        simp [resolveInterrupt, h1open, h2ok, hwe]
      rw [hres]
      exact ⟨h1, h2, h3, h4⟩
    · simpa [resolveInterrupt, h1open, h2ok] using And.intro h1 (And.intro h2 (And.intro h3 h4))
  · simpa [resolveInterrupt, h1open] using And.intro h1 (And.intro h2 (And.intro h3 h4))

/-- 所有可达状态都满足第二个不变量 -/
theorem reachable_inv2 (s : State) (h : Reachable s) : Inv2 s := by
  induction h with
  | init => exact inv2_init
  | openSession s epoch last committed _ ih => exact openSession_inv2 s epoch last committed ih
  | prepare s count _ ih => exact prepare_inv2 s count ih
  | commit s count _ ih => exact commit_inv2 s count ih
  | release s _ ih => exact release_inv2 s ih
  | cancel s _ ih => exact cancel_inv2 s ih
  | beginTurn s epoch _ ih => exact beginTurn_inv2 s epoch ih
  | startStep s epoch _ ih => exact startStep_inv2 s epoch ih
  | endStep s epoch _ ih => exact endStep_inv2 s epoch ih
  | endTurn s epoch _ ih => exact endTurn_inv2 s epoch ih
  | declareTool s epoch _ ih => exact declareTool_inv2 s epoch ih
  | settleTool s epoch _ ih => exact settleTool_inv2 s epoch ih
  | compactionBegin s cut spanEnd _ ih => exact compactionBegin_inv2 s cut spanEnd ih
  | compactionCommit s cut spanEnd newUsage _ ih =>
    exact compactionCommit_inv2 s cut spanEnd newUsage ih
  | compactionAbort s _ ih => exact compactionAbort_inv2 s ih
  | streamBegin s _ ih => exact streamBegin_inv2 s ih
  | streamChunk s _ ih => exact streamChunk_inv2 s ih
  | streamFinalize s _ ih => exact streamFinalize_inv2 s ih
  | streamAbort s _ ih => exact streamAbort_inv2 s ih
  | enqueueInput s count _ ih => exact enqueueInput_inv2 s count ih
  | claimInput s _ ih => exact claimInput_inv2 s ih
  | commitClaim s _ ih => exact commitClaim_inv2 s ih
  | dropClaim s _ ih => exact dropClaim_inv2 s ih
  | openInterrupt s id epoch _ ih => exact openInterrupt_inv2 s id epoch ih
  | resolveInterrupt s id epoch _ ih => exact resolveInterrupt_inv2 s id epoch ih

/-! ### 不可达的状态组合 -/

/-- 步骤开着而轮次不在进行的状态不可达 -/
theorem unreachable_step_open_without_turn (s : State) (h : Reachable s) :
    ¬ (s.stepOpen = true ∧ s.turnActive = false) := by
  have hi := (reachable_inv s h).1
  intro hc
  have ht : s.turnActive = true := hi hc.1
  rw [hc.2] at ht
  simp at ht

/-- 有进行中的认领而认领代次为零的状态不可达 -/
theorem unreachable_claim_without_gen (s : State) (h : Reachable s) :
    ¬ (s.claimOpen = true ∧ s.claimGen = 0) := by
  have hi := (reachable_inv2 s h).2.2.2
  intro hc
  have hpos := hi hc.1
  omega

/-- 轮次代次大于写入代次的状态不可达 -/
theorem unreachable_turnEpoch_gt (s : State) (h : Reachable s) :
    ¬ (s.writerEpoch < s.turnEpoch) := by
  have hi := (reachable_inv2 s h).1
  omega

/-- 有未提交的追加而待提交条数为零的状态不可达 -/
theorem unreachable_pending_mismatch (s : State) (h : Reachable s) :
    ¬ (s.pending = true ∧ s.pendingCount = 0) := by
  intro hc
  have hi := (reachable_inv2 s h).2.1
  have hpos : 0 < s.pendingCount := hi.mp hc.1
  omega

/-- 已提交序号超过最后序号的状态在模型里可以到达：`openSession` 可以在有待提交追加时
    把 `lastSeq` 调低。这说明两条序号之间不设状态不变量，只能靠调用顺序保证；
    产品在打开会话时还没有待提交的追加。 -/
theorem reachable_committed_gt_last_exists :
    ∃ s, Reachable s ∧ s.lastSeq < s.committedSeq := by
  refine ⟨(commit (openSession (prepare State.init 5).1 0 0 0).1 5).1, ?_, ?_⟩
  · exact Reachable.commit _ 5
      (Reachable.openSession _ 0 0 0 (Reachable.prepare _ 5 Reachable.init))
  · decide

/-! ### 单调性 -/

/-- 打开会话成功时采用给定代次，代次不比原来小。 -/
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

end AgentxxVerify.SessionReach

namespace AgentxxVerify.ToolReach

open AgentxxVerify
open AgentxxVerify.Tool

/-- 可达状态：从初始状态经模型操作能到达的状态 -/
inductive Reachable : State → Prop
  | init : Reachable State.init
  | declare (s : State) (step tag : Nat) : Reachable s → Reachable (declare s step tag).1
  | decide (s : State) (tok : Token) (d : Decision) (step : Nat) :
      Reachable s → Reachable (AgentxxVerify.Tool.decide s tok d step).1
  | resolveAsk (s : State) (tok : Token) (o : AskOutcome) :
      Reachable s → Reachable (resolveAsk s tok o).1
  | grant (s : State) (tok : Token) : Reachable s → Reachable (grant s tok).1
  | dispatch (s : State) (tok : Token) : Reachable s → Reachable (dispatch s tok).1
  | settle (s : State) (tok : Token) : Reachable s → Reachable (settle s tok).1
  | publish (s : State) (tok : Token) : Reachable s → Reachable (publish s tok).1
  | cancel (s : State) : Reachable s → Reachable (cancel s).1
  | stepEnd (s : State) (step : Nat) : Reachable s → Reachable (stepEnd s step).1

/-- 所有可达状态都满足位置不变量，复用 `Tool.lean` 的 `inv_*` -/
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

/-! ### 轮次代次只增 -/

theorem declare_epoch (s : State) (step tag : Nat) :
    (declare s step tag).1.epoch = s.epoch := by
  cases h : freeSlot s <;> simp [declare, h]

theorem decide_epoch (s : State) (tok : Token) (d : Decision) (step : Nat) :
    (AgentxxVerify.Tool.decide s tok d step).1.epoch = s.epoch := by
  unfold AgentxxVerify.Tool.decide
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h1 : (s.slots i).phase ≠ .declared
    · simp [h1]
    · by_cases h2 : (s.slots i).step ≠ step
      · simp [h1, h2]
      · simp [h1, h2, advance]

theorem resolveAsk_epoch (s : State) (tok : Token) (o : AskOutcome) :
    (resolveAsk s tok o).1.epoch = s.epoch := by
  unfold resolveAsk
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .askPending
    · simp [h]
    · cases o <;> simp [h, advance]

theorem grant_epoch (s : State) (tok : Token) :
    (grant s tok).1.epoch = s.epoch := by
  unfold grant
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .granted <;> simp [h, advance]

theorem dispatch_epoch (s : State) (tok : Token) :
    (dispatch s tok).1.epoch = s.epoch := by
  unfold dispatch
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .grantIssued <;> simp [h, advance]

theorem settle_epoch (s : State) (tok : Token) :
    (settle s tok).1.epoch = s.epoch := by
  unfold settle
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .dispatched <;> simp [h, advance]

theorem publish_epoch (s : State) (tok : Token) :
    (publish s tok).1.epoch = s.epoch := by
  unfold publish
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .settled <;> simp [h, advance]

theorem stepEnd_epoch (s : State) (step : Nat) :
    (stepEnd s step).1.epoch = s.epoch := by
  unfold stepEnd
  by_cases h : (stepPending s step).isEmpty = true
  · simp [stepFree, h]
  · simp [h]

theorem cancel_epoch_advances (s : State) : (cancel s).1.epoch = s.epoch + 1 := by
  simp [cancel]

theorem cancel_epoch_mono (s : State) : s.epoch ≤ (cancel s).1.epoch := by
  rw [cancel_epoch_advances]
  omega

/-- 所有可达状态的轮次代次都不小于初始值 1 -/
theorem reachable_epoch_ge_one (s : State) (h : Reachable s) : 1 ≤ s.epoch := by
  induction h with
  | init => simp [State.init]
  | declare s step tag _ ih =>
    rw [declare_epoch]
    exact ih
  | decide s tok d step _ ih =>
    rw [decide_epoch]
    exact ih
  | resolveAsk s tok o _ ih =>
    rw [resolveAsk_epoch]
    exact ih
  | grant s tok _ ih =>
    rw [grant_epoch]
    exact ih
  | dispatch s tok _ ih =>
    rw [dispatch_epoch]
    exact ih
  | settle s tok _ ih =>
    rw [settle_epoch]
    exact ih
  | publish s tok _ ih =>
    rw [publish_epoch]
    exact ih
  | cancel s _ ih =>
    rw [cancel_epoch_advances]
    omega
  | stepEnd s step _ ih =>
    rw [stepEnd_epoch]
    exact ih

/-- 轮次代次为零的状态不可达 -/
theorem unreachable_epoch_zero (s : State) (h : Reachable s) : s.epoch ≠ 0 := by
  have hge := reachable_epoch_ge_one s h
  omega

end AgentxxVerify.ToolReach

namespace AgentxxVerify.PolicyReach

open AgentxxVerify
open AgentxxVerify.Policy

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
      Reachable s → Reachable (AgentxxVerify.Policy.decide s fact).1

/-- 状态不变量：完全授权一定来自最近一次已处理的询问；判定代次不超过策略代次 -/
def Inv (s : State) : Prop :=
  (s.fullAuth = true → ∃ id, s.resolvedAsk = some id) ∧ s.decisionGen ≤ s.policyGen

theorem inv_init : Inv State.init := by
  constructor
  · intro h
    simp [State.init] at h
  · simp [State.init]

theorem registerMode_inv (s : State) (id source : Nat) (requiresAsk : Bool) (h : Inv s) :
    Inv (registerMode s id source requiresAsk).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hfull, hgen⟩
  by_cases hc : (s.modes id).used = true
  · simpa [registerMode, hc] using And.intro hfull hgen
  · have hres : (registerMode s id source requiresAsk).1
        = { s with modes := upd s.modes id
                           { used := true, source := source, requiresAsk := requiresAsk },
                   modeGen := s.modeGen + 1, policyGen := s.policyGen + 1 } := by
      simp [registerMode, hc]
    rw [hres]
    refine ⟨?_, ?_⟩
    · intro hf
      exact hfull hf
    · simp
      omega

theorem unregisterMode_inv (s : State) (id : Nat) (h : Inv s) :
    Inv (unregisterMode s id).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hfull, hgen⟩
  by_cases hc : (s.modes id).used = true
  · have hres : (unregisterMode s id).1
        = { s with modes := upd s.modes id { (s.modes id) with used := false },
                   modeGen := s.modeGen + 1, policyGen := s.policyGen + 1 } := by
      simp [unregisterMode, hc]
    rw [hres]
    refine ⟨?_, ?_⟩
    · intro hf
      exact hfull hf
    · simp
      omega
  · simpa [unregisterMode, hc] using And.intro hfull hgen

theorem setMode_inv (s : State) (id : Nat) (h : Inv s) : Inv (setMode s id).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hfull, hgen⟩
  by_cases hc : (s.modes id).used = true
  · have hres : (setMode s id).1
        = { s with currentMode := id, policyGen := s.policyGen + 1 } := by
      simp [setMode, hc]
    rw [hres]
    refine ⟨?_, ?_⟩
    · intro hf
      exact hfull hf
    · simp
      omega
  · simpa [setMode, hc] using And.intro hfull hgen

theorem resolveAsk_inv (s : State) (askId : Nat) (h : Inv s) :
    Inv (resolveAsk s askId).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hfull, hgen⟩
  have hres : (resolveAsk s askId).1 = { s with resolvedAsk := some askId } := by
    simp [resolveAsk]
  rw [hres]
  refine ⟨?_, ?_⟩
  · intro _
    exact ⟨askId, rfl⟩
  · simpa using hgen

theorem setFullAuth_inv (s : State) (askId : Nat) (h : Inv s) :
    Inv (setFullAuth s askId).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hfull, hgen⟩
  by_cases hc : s.resolvedAsk = some askId
  · have hres : (setFullAuth s askId).1
        = { s with fullAuth := true, policyGen := s.policyGen + 1 } := by
      simp [setFullAuth, hc]
    rw [hres]
    refine ⟨?_, ?_⟩
    · intro _
      exact ⟨askId, hc⟩
    · simp
      omega
  · simpa [setFullAuth, hc] using And.intro hfull hgen

theorem disableFullAuth_inv (s : State) (h : Inv s) :
    Inv (disableFullAuth s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hfull, hgen⟩
  have hres : (disableFullAuth s).1
      = { s with fullAuth := false, policyGen := s.policyGen + 1 } := by
    simp [disableFullAuth]
  rw [hres]
  refine ⟨?_, ?_⟩
  · intro hf
    simp at hf
  · simp
    omega

theorem rememberRule_inv (s : State) (h : Inv s) : Inv (rememberRule s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hfull, hgen⟩
  have hres : (rememberRule s).1 = { s with policyGen := s.policyGen + 1 } := by
    simp [rememberRule]
  rw [hres]
  refine ⟨?_, ?_⟩
  · intro hf
    exact hfull hf
  · simp
    omega

theorem decide_inv (s : State) (fact : Verdict) (h : Inv s) :
    Inv (AgentxxVerify.Policy.decide s fact).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hfull, hgen⟩
  by_cases hc : (s.modes s.currentMode).used = true
  · have hres : (AgentxxVerify.Policy.decide s fact).1
        = { s with hasDecision := true, decisionGen := s.policyGen } := by
      simp [AgentxxVerify.Policy.decide, hc]
    rw [hres]
    refine ⟨?_, ?_⟩
    · intro hf
      exact hfull hf
    · simp
  · simpa [AgentxxVerify.Policy.decide, hc] using And.intro hfull hgen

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

/-! ### 两个代次只增 -/

/-- 登记模式：策略代次与模式代次都不减，成功时都加一 -/
theorem registerMode_gen_mono (s : State) (id source : Nat) (requiresAsk : Bool) :
    s.policyGen ≤ (registerMode s id source requiresAsk).1.policyGen ∧
      s.modeGen ≤ (registerMode s id source requiresAsk).1.modeGen := by
  unfold registerMode
  by_cases hc : (s.modes id).used = true <;> simp [hc]

/-- 移除模式：策略代次与模式代次都不减，成功时都加一 -/
theorem unregisterMode_gen_mono (s : State) (id : Nat) :
    s.policyGen ≤ (unregisterMode s id).1.policyGen ∧
      s.modeGen ≤ (unregisterMode s id).1.modeGen := by
  unfold unregisterMode
  by_cases hc : (s.modes id).used = true <;> simp [hc]

/-- 切换模式：策略代次不减，成功时加一；模式代次不变 -/
theorem setMode_policyGen_mono (s : State) (id : Nat) :
    s.policyGen ≤ (setMode s id).1.policyGen ∧ (setMode s id).1.modeGen = s.modeGen := by
  unfold setMode
  by_cases hc : (s.modes id).used = true <;> simp [hc]

/-- 登记一次询问：两个代次都不变 -/
theorem resolveAsk_policyGen (s : State) (askId : Nat) :
    (resolveAsk s askId).1.policyGen = s.policyGen ∧
      (resolveAsk s askId).1.modeGen = s.modeGen := by
  simp [resolveAsk]

/-- 打开完全授权：策略代次不减，成功时加一；模式代次不变 -/
theorem setFullAuth_policyGen_mono (s : State) (askId : Nat) :
    s.policyGen ≤ (setFullAuth s askId).1.policyGen ∧
      (setFullAuth s askId).1.modeGen = s.modeGen := by
  unfold setFullAuth
  by_cases hc : s.resolvedAsk = some askId <;> simp [hc]

/-- 关闭完全授权：策略代次加一，模式代次不变 -/
theorem disableFullAuth_policyGen_mono (s : State) :
    s.policyGen ≤ (disableFullAuth s).1.policyGen ∧
      (disableFullAuth s).1.modeGen = s.modeGen := by
  simp [disableFullAuth]

/-- 规则变更：策略代次加一，模式代次不变 -/
theorem rememberRule_policyGen_mono (s : State) :
    s.policyGen ≤ (rememberRule s).1.policyGen ∧ (rememberRule s).1.modeGen = s.modeGen := by
  simp [rememberRule]

/-- 判定：两个代次都不变 -/
theorem decide_policyGen (s : State) (fact : Verdict) :
    (AgentxxVerify.Policy.decide s fact).1.policyGen = s.policyGen ∧
      (AgentxxVerify.Policy.decide s fact).1.modeGen = s.modeGen := by
  unfold AgentxxVerify.Policy.decide
  by_cases hc : (s.modes s.currentMode).used = true <;> simp [hc]

/-- 判定代次超过策略代次的状态不可达 -/
theorem unreachable_decisionGen_gt (s : State) (h : Reachable s) :
    ¬ (s.policyGen < s.decisionGen) := by
  have hi := (reachable_inv s h).2
  omega

end AgentxxVerify.PolicyReach

namespace AgentxxVerify.TaskReach

open AgentxxVerify
open AgentxxVerify.Task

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
def Inv (s : State) : Prop := TaskTable.RecordOk s

/-- 所有可达状态都满足不变量 -/
theorem reachable_inv (s : State) (h : Reachable s) : Inv s := by
  induction h with
  | init => exact TaskTable.recordOk_init
  | admit s _ ih => exact TaskTable.admit_recordOk s ih
  | start s _ ih => exact TaskTable.start_recordOk s ih
  | finish s ok _ ih => exact TaskTable.finish_recordOk s ok ih
  | cancel s _ ih => exact TaskTable.cancel_recordOk s ih
  | registerWaiter s _ ih => exact TaskTable.registerWaiter_recordOk s ih
  | deliver s _ ih => exact TaskTable.deliver_recordOk s ih
  | claimResult s _ ih => exact TaskTable.claimResult_recordOk s ih
  | prune s _ ih => exact TaskTable.prune_recordOk s ih

end AgentxxVerify.TaskReach

namespace AgentxxVerify.EventReach

open AgentxxVerify
open AgentxxVerify.Event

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

/-- 状态不变量：
- 有等待记录的事件一定登记过；
- 没有登记过的事件字段都是初始值：事件开着，owner 与发布名单为零
-/
def Inv (s : State) : Prop :=
  (s.wait = .none ∨ s.defined = true) ∧
    (s.defined = false → s.ev = .open ∧ s.owner = 0 ∧ s.publishMask = 0)

theorem inv_init : Inv State.init := by
  simp [Inv, State.init]

theorem define_inv (s : State) (owner mask : Nat) (h : Inv s) :
    Inv (define s owner mask).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hw, hd⟩
  by_cases hc : s.defined = true
  · simp [define, hc]
  · have hres : (define s owner mask).1
        = { s with defined := true, owner := owner, publishMask := mask, ev := .open } := by
      simp [define, hc]
    rw [hres]
    exact ⟨Or.inr rfl, fun hf => by simp at hf⟩

theorem publish_inv (s : State) (who : Nat) (h : Inv s) : Inv (publish s who).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hw, hd⟩
  by_cases h1 : s.defined = true
  · by_cases h2 : s.ev = .removed
    · simp [publish, h1, h2]
    · by_cases h3 : canPublish s who = true
      · have hres : (publish s who).1 = { s with ev := .open } := by
          simp [publish, h1, h2, h3]
        rw [hres]
        exact ⟨hw, fun hf => by rw [hf] at h1; simp at h1⟩
      · simp [publish, h1, h2, h3]
  · simpa [publish, h1] using And.intro hw hd

theorem endEvent_inv (s : State) (who : Nat) (h : Inv s) : Inv (endEvent s who).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hw, hd⟩
  by_cases h1 : s.defined = true
  · by_cases h2 : who = s.owner
    · by_cases h3 : s.ev = .open
      · have hres : (endEvent s who).1 = { s with ev := .ended } := by
          simp [endEvent, h1, h2, h3]
        rw [hres]
        exact ⟨hw, fun hf => by rw [hf] at h1; simp at h1⟩
      · simp [endEvent, h1, h2, h3]
    · simp [endEvent, h1, h2]
  · simpa [endEvent, h1] using And.intro hw hd

theorem remove_inv (s : State) (who : Nat) (h : Inv s) : Inv (remove s who).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hw, hd⟩
  by_cases h1 : s.defined = true
  · by_cases h2 : who = s.owner
    · by_cases h3 : s.ev = .removed
      · simp [remove, h1, h2, h3]
      · have hres : (remove s who).1 = { s with ev := .removed } := by
          simp [remove, h1, h2, h3]
        rw [hres]
        exact ⟨hw, fun hf => by rw [hf] at h1; simp at h1⟩
    · simp [remove, h1, h2]
  · simpa [remove, h1] using And.intro hw hd

theorem watch_inv (s : State) (h : Inv s) : Inv (watch s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hw, hd⟩
  by_cases h1 : s.defined = true
  · by_cases h2 : s.wait = .none
    · have hres : (watch s).1 = { s with wait := .pending } := by
        simp [watch, h1, h2]
      rw [hres]
      exact ⟨Or.inr h1, fun hf => by rw [hf] at h1; simp at h1⟩
    · simp [watch, h1, h2]
  · simpa [watch, h1] using And.intro hw hd

theorem fulfill_inv (s : State) (h : Inv s) : Inv (fulfill s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hw, hd⟩
  by_cases hp : s.wait = .pending
  · have hdef : s.defined = true := by
      rcases hw with hnone | hdef
      · rw [hp] at hnone
        simp at hnone
      · exact hdef
    have hres : (fulfill s).1 = { s with wait := .fulfilled } := by
      simp [fulfill, hp]
    rw [hres]
    exact ⟨Or.inr hdef, fun hf => by rw [hf] at hdef; simp at hdef⟩
  · simpa [fulfill, hp] using And.intro hw hd

theorem expire_inv (s : State) (h : Inv s) : Inv (expire s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hw, hd⟩
  by_cases hp : s.wait = .pending
  · have hdef : s.defined = true := by
      rcases hw with hnone | hdef
      · rw [hp] at hnone
        simp at hnone
      · exact hdef
    have hres : (expire s).1 = { s with wait := .expired } := by
      simp [expire, hp]
    rw [hres]
    exact ⟨Or.inr hdef, fun hf => by rw [hf] at hdef; simp at hdef⟩
  · simpa [expire, hp] using And.intro hw hd

theorem cancelWait_inv (s : State) (h : Inv s) : Inv (cancelWait s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hw, hd⟩
  by_cases hp : s.wait = .pending
  · have hdef : s.defined = true := by
      rcases hw with hnone | hdef
      · rw [hp] at hnone
        simp at hnone
      · exact hdef
    have hres : (cancelWait s).1 = { s with wait := .canceled } := by
      simp [cancelWait, hp]
    rw [hres]
    exact ⟨Or.inr hdef, fun hf => by rw [hf] at hdef; simp at hdef⟩
  · simpa [cancelWait, hp] using And.intro hw hd

theorem armTimer_inv (s : State) (h : Inv s) : Inv (armTimer s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hw, hd⟩
  simpa [armTimer] using And.intro hw hd

theorem fireTimer_inv (s : State) (h : Inv s) : Inv (fireTimer s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hw, hd⟩
  by_cases hc : s.timerArmed = true
  · simpa [fireTimer, hc] using And.intro hw hd
  · simpa [fireTimer, hc] using And.intro hw hd

theorem cancelTimer_inv (s : State) (h : Inv s) : Inv (cancelTimer s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨hw, hd⟩
  simpa [cancelTimer] using And.intro hw hd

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

/-! ### 不可达的状态组合 -/

/-- 没登记过的事件不会有等待记录 -/
theorem unreachable_wait_without_defined (s : State) (h : Reachable s) :
    ¬ (s.wait ≠ .none ∧ s.defined = false) := by
  have hw := (reachable_inv s h).1
  intro hc
  rcases hw with hnone | hdef
  · exact hc.1 hnone
  · rw [hc.2] at hdef
    simp at hdef

/-- 没登记过的事件不会带 owner 或发布名单 -/
theorem unreachable_owner_of_undefined (s : State) (h : Reachable s)
    (hd : s.defined = false) : s.owner = 0 ∧ s.publishMask = 0 ∧ s.ev = .open := by
  have hi := (reachable_inv s h).2 hd
  exact ⟨hi.2.1, hi.2.2, hi.1⟩

end AgentxxVerify.EventReach

namespace AgentxxVerify.ExtensionReach

open AgentxxVerify
open AgentxxVerify.Extension

/-- 可达状态：从初始状态经模型操作能到达的状态；分发计划的操作不改记录，不列出 -/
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

/-- 状态不变量：
- 收到清理应答之后挂载处于已释放；
- 离开闲置状态的挂载一定有代次，挂载代次从 0 开始，只有 `beginMount` 推进；
- 闲置时不会有未归还的租约
-/
def Inv (s : State) : Prop :=
  (s.cleanupReceipt = true → s.mnt = .released) ∧
    (s.mnt ≠ .idle → 0 < s.gen) ∧
    (0 < s.leases → s.mnt ≠ .idle)

theorem inv_init : Inv ({} : State) := by
  simp [Inv]

theorem loadInstance_inv (s : State) (h : Inv s) : Inv (loadInstance s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hc : s.inst = .loading
  · have hres : (loadInstance s).1 = { s with inst := .running } := by
      simp [loadInstance, hc]
    rw [hres]
    exact ⟨h1, h2, h3⟩
  · simpa [loadInstance, hc] using And.intro h1 (And.intro h2 h3)

theorem stopInstance_inv (s : State) (h : Inv s) : Inv (stopInstance s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hc : s.inst = .running
  · by_cases hm : s.mnt = .idle ∨ s.mnt = .released
    · have hres : (stopInstance s).1 = { s with inst := .stopped } := by
        simp [stopInstance, hc, hm]
      rw [hres]
      exact ⟨h1, h2, h3⟩
    · simpa [stopInstance, hc, hm] using And.intro h1 (And.intro h2 h3)
  · simpa [stopInstance, hc] using And.intro h1 (And.intro h2 h3)

theorem destroyInstance_inv (s : State) (h : Inv s) : Inv (destroyInstance s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hc : s.inst = .stopped
  · have hres : (destroyInstance s).1 = { s with inst := .destroyed } := by
      simp [destroyInstance, hc]
    rw [hres]
    exact ⟨h1, h2, h3⟩
  · simpa [destroyInstance, hc] using And.intro h1 (And.intro h2 h3)

theorem beginMount_inv (s : State) (gen : Nat) (h : Inv s) :
    Inv (beginMount s gen).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hc : s.inst = .running
  · by_cases hgrow : s.gen < gen
    · by_cases hcan : canBeginFrom s
      · have hres : (beginMount s gen).1
            = { s with mnt := .mounting, gen := gen, regs := 0, cleanupReceipt := false } := by
          simp [beginMount, hc, hgrow, hcan]
        rw [hres]
        refine ⟨?_, ?_, ?_⟩
        · intro hf
          simp at hf
        · intro _
          dsimp only
          omega
        · intro _
          simp
      · simpa [beginMount, hc, hgrow, hcan] using And.intro h1 (And.intro h2 h3)
    · simpa [beginMount, hc, hgrow] using And.intro h1 (And.intro h2 h3)
  · simpa [beginMount, hc] using And.intro h1 (And.intro h2 h3)

theorem registerItem_inv (s : State) (tokGen : Nat) (h : Inv s) :
    Inv (registerItem s tokGen).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hg : tokGen = s.gen
  · by_cases hm : s.mnt = .mounting
    · have hres : (registerItem s tokGen).1 = { s with regs := s.regs + 1 } := by
        simp [registerItem, hg, hm]
      rw [hres]
      exact ⟨h1, h2, h3⟩
    · simpa [registerItem, hg, hm] using And.intro h1 (And.intro h2 h3)
  · simpa [registerItem, hg] using And.intro h1 (And.intro h2 h3)

theorem sealMount_inv (s : State) (tokGen : Nat) (h : Inv s) :
    Inv (sealMount s tokGen).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hg : tokGen = s.gen
  · by_cases hm : s.mnt = .mounting
    · have hres : (sealMount s tokGen).1 = { s with mnt := .active } := by
        simp [sealMount, hg, hm]
      rw [hres]
      have hg0 : 0 < s.gen := h2 (by rw [hm]; decide)
      refine ⟨?_, ?_, ?_⟩
      · intro hrc
        have hrel := h1 hrc
        rw [hm] at hrel
        simp at hrel
      · intro _
        exact hg0
      · intro _
        simp
    · simpa [sealMount, hg, hm] using And.intro h1 (And.intro h2 h3)
  · simpa [sealMount, hg] using And.intro h1 (And.intro h2 h3)

theorem unmountBegin_inv (s : State) (tokGen : Nat) (h : Inv s) :
    Inv (unmountBegin s tokGen).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hg : tokGen = s.gen
  · by_cases hm : s.mnt = .mounting ∨ s.mnt = .active
    · have hres : (unmountBegin s tokGen).1 = { s with mnt := .unmounting } := by
        simp [unmountBegin, hg, hm]
      rw [hres]
      have hg0 : 0 < s.gen :=
        h2 (by rcases hm with hh | hh <;> rw [hh] <;> decide)
      refine ⟨?_, ?_, ?_⟩
      · intro hrc
        have hrel := h1 hrc
        rcases hm with hh | hh <;> rw [hh] at hrel <;> simp at hrel
      · intro _
        exact hg0
      · intro _
        simp
    · simpa [unmountBegin, hg, hm] using And.intro h1 (And.intro h2 h3)
  · simpa [unmountBegin, hg] using And.intro h1 (And.intro h2 h3)

theorem acquireLease_inv (s : State) (tokGen : Nat) (h : Inv s) :
    Inv (acquireLease s tokGen).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hg : tokGen = s.gen
  · by_cases hm : s.mnt = .active
    · have hres : (acquireLease s tokGen).1 = { s with leases := s.leases + 1 } := by
        simp [acquireLease, hg, hm]
      rw [hres]
      have hg0 : 0 < s.gen := h2 (by rw [hm]; decide)
      refine ⟨?_, ?_, ?_⟩
      · intro hrc
        have hrel := h1 hrc
        rw [hm] at hrel
        simp at hrel
      · intro _
        exact hg0
      · intro _
        simp [hm]
    · simpa [acquireLease, hg, hm] using And.intro h1 (And.intro h2 h3)
  · simpa [acquireLease, hg] using And.intro h1 (And.intro h2 h3)

theorem releaseLease_inv (s : State) (h : Inv s) : Inv (releaseLease s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hl : s.leases = 0
  · simpa [releaseLease, hl] using And.intro h1 (And.intro h2 h3)
  · have hres : (releaseLease s).1 = { s with leases := s.leases - 1 } := by
      simp [releaseLease, hl]
    rw [hres]
    refine ⟨h1, h2, ?_⟩
    intro hpos
    exact h3 (by omega)

theorem cleanupComplete_inv (s : State) (h : Inv s) : Inv (cleanupComplete s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hm : s.mnt = .unmounting
  · by_cases hl : s.leases = 0
    · have hres : (cleanupComplete s).1 = { s with mnt := .released } := by
        simp [cleanupComplete, hm, hl]
      rw [hres]
      have hg0 : 0 < s.gen := h2 (by rw [hm]; decide)
      refine ⟨?_, ?_, ?_⟩
      · intro _
        simp
      · intro _
        exact hg0
      · intro _
        simp
    · simpa [cleanupComplete, hm, hl] using And.intro h1 (And.intro h2 h3)
  · simpa [cleanupComplete, hm] using And.intro h1 (And.intro h2 h3)

theorem cleanupTimeout_inv (s : State) (h : Inv s) : Inv (cleanupTimeout s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hm : s.mnt = .unmounting
  · have hres : (cleanupTimeout s).1 = { s with mnt := .quarantined } := by
      simp [cleanupTimeout, hm]
    rw [hres]
    have hg0 : 0 < s.gen := h2 (by rw [hm]; decide)
    refine ⟨?_, ?_, ?_⟩
    · intro hrc
      have hrel := h1 hrc
      rw [hm] at hrel
      simp at hrel
    · intro _
      exact hg0
    · intro _
      simp
  · simpa [cleanupTimeout, hm] using And.intro h1 (And.intro h2 h3)

theorem receiveReceipt_inv (s : State) (h : Inv s) : Inv (receiveReceipt s).1 := by
  unfold Inv at h ⊢
  rcases h with ⟨h1, h2, h3⟩
  by_cases hm : s.mnt = .quarantined
  · have hres : (receiveReceipt s).1
        = { s with mnt := .released, cleanupReceipt := true } := by
      simp [receiveReceipt, hm]
    rw [hres]
    have hg0 : 0 < s.gen := h2 (by rw [hm]; decide)
    refine ⟨?_, ?_, ?_⟩
    · intro _
      simp
    · intro _
      exact hg0
    · intro _
      simp
  · simpa [receiveReceipt, hm] using And.intro h1 (And.intro h2 h3)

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

/-! ### 单调性与不可达组合 -/

/-- 打开新的一代挂载后挂载代次不回退。 -/
theorem beginMount_gen_mono (s : State) (gen : Nat) :
    s.gen ≤ (beginMount s gen).1.gen := by
  by_cases h1 : s.inst = .running
  · by_cases h2 : s.gen < gen
    · by_cases h3 : canBeginFrom s
      · have hres : (beginMount s gen).1
            = { s with mnt := .mounting, gen := gen, regs := 0, cleanupReceipt := false } := by
          simp [beginMount, h1, h2, h3]
        rw [hres]
        dsimp only
        omega
      · simp [beginMount, h1, h2, h3]
    · simp [beginMount, h1, h2]
  · simp [beginMount, h1]

/-- 挂载不在闲置状态时挂载代次一定大于零。 -/
theorem unreachable_mount_without_gen (s : State) (h : Reachable s) :
    ¬ (s.mnt ≠ .idle ∧ s.gen = 0) := by
  have hi := (reachable_inv s h).2.1
  intro hc
  have := hi hc.1
  omega

/-- 闲置状态下不会有未归还的租约。 -/
theorem unreachable_leases_on_idle (s : State) (h : Reachable s) :
    ¬ (0 < s.leases ∧ s.mnt = .idle) := by
  have hi := (reachable_inv s h).2.2
  intro hc
  exact hi hc.1 hc.2

end AgentxxVerify.ExtensionReach

namespace AgentxxVerify.SubscriberReach

open AgentxxVerify
open AgentxxVerify.Subscriber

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
  | setRetainedFrom (s : State) (seq : Nat) :
      Reachable s → Reachable (setRetainedFrom s seq).1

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
  | setRetainedFrom _ _ _ => trivial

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

theorem setRetainedFrom_publishedSeq (s : State) (seq : Nat) :
    (setRetainedFrom s seq).1.publishedSeq = s.publishedSeq := by
  simp [setRetainedFrom]

/-! ### 单调性：`graceDone` 只增不减 -/

theorem attach_graceDone (s : State) (seq : Nat) :
    (attach s seq).1.graceDone = s.graceDone := by
  by_cases h : s.attached = true <;> simp [attach, h]

theorem detach_graceDone (s : State) :
    (detach s).1.graceDone = s.graceDone := by
  by_cases h : s.attached = true <;> simp [detach, h]

theorem publish_graceDone (s : State) (seq : Nat) :
    (publish s seq).1.graceDone = s.graceDone := by
  unfold publish
  by_cases h1 : s.attached = true
  · by_cases h2 : seq ≤ s.publishedSeq <;> simp [h1, h2]
  · simp [h1]

theorem ack_graceDone (s : State) (seq : Nat) :
    (ack s seq).1.graceDone = s.graceDone := by
  unfold ack
  by_cases h1 : s.attached = true
  · by_cases h2 : seq < s.watermark
    · simp [h1, h2]
    · by_cases h3 : seq > s.publishedSeq <;> simp [h1, h2, h3]
  · simp [h1]

theorem beginGrace_graceDone (s : State) :
    (beginGrace s).1.graceDone = s.graceDone := by
  simp [beginGrace]

/-- 宽限已经取消过之后，任何一次到期操作都不会清掉完成标记。 -/
theorem expireGrace_graceDone (s : State) (allDetached : Bool)
    (h : s.graceDone = true) : (expireGrace s allDetached).1.graceDone = true := by
  unfold expireGrace
  by_cases h1 : s.graceActive = true
  · simp [h1, h]
  · simp [h1, h]

theorem reconnected_graceDone (s : State) :
    (reconnected s).1.graceDone = s.graceDone := by
  by_cases h : s.graceActive = true <;> simp [reconnected, h]

theorem setRetainedFrom_graceDone (s : State) (seq : Nat) :
    (setRetainedFrom s seq).1.graceDone = s.graceDone := by
  simp [setRetainedFrom]

/-- 宽限只取消一次：取消过一次之后，重新开始宽限也不会再取消。 -/
theorem grace_once_after_restart (s : State) (h : (expireGrace s true).2 = .ok) :
    (expireGrace (beginGrace (expireGrace s true).1).1 true).2 ≠ .ok := by
  have hf : (expireGrace s true).1
      = { s with graceActive := false, graceDone := true } := by
    by_cases h1 : s.graceActive = true
    · by_cases h2 : s.graceDone = true
      · simp [expireGrace, h1, h2] at h
      · simp [expireGrace, h1, h2]
    · simp [expireGrace, h1] at h
  rw [hf]
  simp [expireGrace, beginGrace]

/-! ### 反例：这两个字段关系不是可达状态的不变量 -/

/-- 关注时可以带着比已发布序号更大的 watermark，`watermark ≤ publishedSeq` 不成立。 -/
theorem counterexample_watermark_gt_published :
    ∃ s : State, Reachable s ∧ s.publishedSeq < s.watermark := by
  refine ⟨(attach {} 1).1, Reachable.attach {} 1 Reachable.init, ?_⟩
  simp [attach]

/-- 宽限取消过之后还能再开始一次，`graceDone → ¬graceActive` 不成立。 -/
theorem counterexample_grace_active_after_done :
    ∃ s : State, Reachable s ∧ s.graceDone = true ∧ s.graceActive = true := by
  refine ⟨(beginGrace (expireGrace (beginGrace State.init).1 true).1).1,
    Reachable.beginGrace _
      (Reachable.expireGrace _ true (Reachable.beginGrace _ Reachable.init)),
    ?_, ?_⟩
  · simp [State.init, beginGrace, expireGrace]
  · simp [State.init, beginGrace, expireGrace]

end AgentxxVerify.SubscriberReach
