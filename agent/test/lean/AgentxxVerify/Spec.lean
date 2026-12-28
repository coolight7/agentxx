/-
判定码规范：每个模型操作的判定码由哪些条件决定。

每个操作一条 `<操作>_code` 定理：左边是操作的判定码，右边与模型里的条件分支一致：
条件成立返回 `.ok`，不成立返回模型里写的拒绝码。先查凭据再查阶段这类多级条件，
按模型的嵌套顺序写出。

不返回判定码的操作单独说明或写出取值规范：

- `Session.cancel`、`Tool.cancel` 只返回新状态，其中 `Tool.cancel` 还返回结果列表，
  没有单一判定码；
- `Task.deliverRoute`、`Subscriber.replayRequest` 返回各自的结果枚举，用 `*_spec` 写出取值；
- `Policy.checkPath` 返回路径判定枚举，用 `checkPath_spec` 写出取值。
-/
import AgentxxVerify.Session
import AgentxxVerify.Tool
import AgentxxVerify.Policy
import AgentxxVerify.Task
import AgentxxVerify.Event
import AgentxxVerify.Extension
import AgentxxVerify.Subscriber

namespace AgentxxVerify.Spec

/-- 状态 × 判定码的结果对按条件分支取值后，判定码等于对应分支的判定码 -/
theorem ite_snd {α : Type} (c : Prop) [Decidable c] (a b : α × Code) :
    (if c then a else b).2 = if c then a.2 else b.2 := by
  by_cases h : c <;> simp [h]

/-- 计划 × 监听者 × 判定码的三元组按条件分支取值后，判定码等于对应分支的判定码 -/
theorem ite_snd2 {α β : Type} (c : Prop) [Decidable c] (a b : α × β × Code) :
    (if c then a else b).2.2 = if c then a.2.2 else b.2.2 := by
  by_cases h : c <;> simp [h]

end AgentxxVerify.Spec

namespace AgentxxVerify.SessionSpec

open AgentxxVerify
open AgentxxVerify.Session
open AgentxxVerify.Spec

theorem openSession_code (s : State) (epoch last committed : Nat) :
    (openSession s epoch last committed).2 =
      if epoch < s.writerEpoch ∨ last < committed ∨ committed < s.committedSeq
        then .wrongEpoch else .ok := by
  unfold openSession
  by_cases h : epoch < s.writerEpoch ∨ last < committed ∨ committed < s.committedSeq
  · simp [h]
  · simp [h]

theorem prepare_code (s : State) (count : Nat) :
    (prepare s count).2 =
      if s.pending then .wrongPhase else if count = 0 then .wrongPhase else .ok := by
  unfold prepare
  by_cases h1 : s.pending = true
  · simp [h1]
  · by_cases h2 : count = 0
    · simp [h1, h2]
    · simp [h1, h2]

theorem commit_code (s : State) (count : Nat) :
    (commit s count).2 =
      if s.pending then
        if s.pendingCount = count then
          (if 0 < count then .ok else .staleToken)
        else .staleToken
      else .staleToken := by
  unfold commit
  simp [ite_snd]

theorem release_code (s : State) :
    (release s).2 = if s.pending then .ok else .stale := by
  unfold release
  simp [ite_snd]

/-- 取消的完整状态变化：写入代次加一，轮次、步骤、工具调用计数、流式输出标记与中断标记清掉，
    其余字段保持原值。模型里逐字段列出变化的字段，便于与 C++ 的 `SessionModule::cancel` 对照 -/
theorem cancel_spec (s : State) :
    cancel s =
      { s with writerEpoch := s.writerEpoch + 1, turnActive := false, stepOpen := false,
               callsDeclared := 0, callsSettled := 0, streamOpen := false,
               interruptOpen := false } := rfl

/-- 取消不改变日志进度与待提交的追加 -/
theorem cancel_keeps_seq (s : State) :
    (cancel s).lastSeq = s.lastSeq ∧ (cancel s).committedSeq = s.committedSeq ∧
      (cancel s).pending = s.pending ∧ (cancel s).pendingCount = s.pendingCount := by
  simp [cancel]

/-- 取消不改变压缩事务、用量与收件箱认领 -/
theorem cancel_keeps_rest (s : State) :
    (cancel s).compacting = s.compacting ∧ (cancel s).compactCut = s.compactCut ∧
      (cancel s).compactSpan = s.compactSpan ∧ (cancel s).usage = s.usage ∧
      (cancel s).inboxQueued = s.inboxQueued ∧ (cancel s).inboxClaimed = s.inboxClaimed ∧
      (cancel s).inboxPromoted = s.inboxPromoted ∧ (cancel s).claimOpen = s.claimOpen ∧
      (cancel s).claimGen = s.claimGen := by
  simp [cancel]

theorem beginTurn_code (s : State) (epoch : Nat) :
    (beginTurn s epoch).2 =
      if epoch = s.writerEpoch then
        (if s.turnActive = false then .ok else .wrongPhase)
      else .wrongEpoch := by
  unfold beginTurn
  simp [ite_snd]

theorem startStep_code (s : State) (epoch : Nat) :
    (startStep s epoch).2 =
      if epoch = s.writerEpoch then
        (if s.turnActive = true ∧ s.stepOpen = false then .ok else .wrongPhase)
      else .wrongEpoch := by
  unfold startStep
  simp [ite_snd]

theorem endStep_code (s : State) (epoch : Nat) :
    (endStep s epoch).2 =
      if epoch = s.writerEpoch then
        if s.turnActive = true ∧ s.stepOpen = true then
          (if s.callsDeclared = s.callsSettled then .ok else .missingCalls)
        else .wrongPhase
      else .wrongEpoch := by
  unfold endStep
  simp [ite_snd]

theorem endTurn_code (s : State) (epoch : Nat) :
    (endTurn s epoch).2 =
      if epoch = s.writerEpoch then
        (if s.turnActive = true ∧ s.stepOpen = false then .ok else .wrongPhase)
      else .wrongEpoch := by
  unfold endTurn
  simp [ite_snd]

theorem declareTool_code (s : State) (epoch : Nat) :
    (declareTool s epoch).2 =
      if epoch = s.writerEpoch then
        (if s.turnActive = true ∧ s.stepOpen = true then .ok else .wrongPhase)
      else .wrongEpoch := by
  unfold declareTool
  simp [ite_snd]

theorem settleTool_code (s : State) (epoch : Nat) :
    (settleTool s epoch).2 =
      if epoch = s.writerEpoch then
        if s.turnActive = true ∧ s.stepOpen = true then
          (if s.callsSettled < s.callsDeclared then .ok else .wrongPhase)
        else .wrongPhase
      else .wrongEpoch := by
  unfold settleTool
  simp [ite_snd]

theorem compactionBegin_code (s : State) (cut spanEnd : Nat) :
    (compactionBegin s cut spanEnd).2 = if s.compacting then .wrongPhase else .ok := by
  unfold compactionBegin
  simp [ite_snd]

theorem compactionCommit_code (s : State) (cut spanEnd newUsage : Nat) :
    (compactionCommit s cut spanEnd newUsage).2 =
      if s.compacting = true ∧ s.compactCut = cut ∧ s.compactSpan = spanEnd then
        (if cutSafe s cut then .ok else .pairingBroken)
      else .stale := by
  unfold compactionCommit
  simp [ite_snd, cutSafe]

theorem compactionAbort_code (s : State) :
    (compactionAbort s).2 = if s.compacting then .ok else .stale := by
  unfold compactionAbort
  simp [ite_snd]

theorem streamBegin_code (s : State) :
    (streamBegin s).2 = if s.streamOpen then .duplicate else .ok := by
  unfold streamBegin
  simp [ite_snd]

theorem streamChunk_code (s : State) :
    (streamChunk s).2 = if s.streamOpen then .ok else .wrongPhase := by
  unfold streamChunk
  simp [ite_snd]

theorem streamFinalize_code (s : State) :
    (streamFinalize s).2 =
      if s.streamOpen then (if s.pending then .wrongPhase else .ok) else .stale := by
  unfold streamFinalize
  simp [ite_snd]

theorem streamAbort_code (s : State) :
    (streamAbort s).2 = if s.streamOpen then .ok else .stale := by
  unfold streamAbort
  simp [ite_snd]

theorem enqueueInput_code (s : State) (count : Nat) :
    (enqueueInput s count).2 = if count = 0 then .wrongPhase else .ok := by
  unfold enqueueInput
  simp [ite_snd]

theorem claimInput_code (s : State) :
    (claimInput s).2 =
      if s.claimOpen then .wrongPhase
      else if s.inboxQueued = 0 then .noSuchItem
      else .ok := by
  unfold claimInput
  simp [ite_snd]

theorem commitClaim_code (s : State) :
    (commitClaim s).2 = if s.claimOpen then .ok else .stale := by
  unfold commitClaim
  simp [ite_snd]

theorem dropClaim_code (s : State) :
    (dropClaim s).2 = if s.claimOpen then .ok else .stale := by
  unfold dropClaim
  simp [ite_snd]

theorem openInterrupt_code (s : State) (id epoch : Nat) :
    (openInterrupt s id epoch).2 =
      if epoch ≠ s.writerEpoch then .wrongEpoch
      else if s.interruptOpen then .wrongPhase
      else .ok := by
  unfold openInterrupt
  simp [ite_snd]

theorem resolveInterrupt_code (s : State) (id epoch : Nat) :
    (resolveInterrupt s id epoch).2 =
      if s.interruptOpen = true then
        if id = s.interruptId ∧ epoch = s.writerEpoch ∧ epoch = s.interruptEpoch then .ok
        else .stale
      else .stale := by
  unfold resolveInterrupt
  simp [ite_snd]

end AgentxxVerify.SessionSpec

namespace AgentxxVerify.ToolSpec

open AgentxxVerify
open AgentxxVerify.Tool
open AgentxxVerify.Spec

theorem declare_code (s : State) (step tag : Nat) :
    (declare s step tag).2.code = if freeSlot s = none then .full else .ok := by
  cases hg : freeSlot s with
  | none => simp [declare, hg]
  | some i => simp [declare, hg]

theorem decide_code (s : State) (tok : Token) (d : Decision) (step : Nat) :
    (AgentxxVerify.Tool.decide s tok d step).2.code =
      match tokenSlot s tok with
      | none => tokenCode s tok
      | some i =>
        let sl := s.slots i
        if sl.phase ≠ .declared then .wrongPhase
        else if sl.step ≠ step then .stepMismatch
        else .ok := by
  unfold AgentxxVerify.Tool.decide
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h1 : (s.slots i).phase ≠ .declared
    · simp [h1]
    · by_cases h2 : (s.slots i).step ≠ step
      · simp [h1, h2]
      · cases d <;> simp [h1, h2]

theorem resolveAsk_code (s : State) (tok : Token) (o : AskOutcome) :
    (resolveAsk s tok o).2.code =
      match tokenSlot s tok with
      | none => tokenCode s tok
      | some i =>
        if (s.slots i).phase ≠ .askPending then .wrongPhase else .ok := by
  unfold resolveAsk
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .askPending
    · simp [h]
    · cases o <;> simp [h]

theorem grant_code (s : State) (tok : Token) :
    (grant s tok).2.code =
      match tokenSlot s tok with
      | none => tokenCode s tok
      | some i => if (s.slots i).phase ≠ .granted then .wrongPhase else .ok := by
  unfold grant
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .granted <;> simp [h]

theorem dispatch_code (s : State) (tok : Token) :
    (dispatch s tok).2.code =
      match tokenSlot s tok with
      | none => tokenCode s tok
      | some i => if (s.slots i).phase ≠ .grantIssued then .wrongPhase else .ok := by
  unfold dispatch
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .grantIssued <;> simp [h]

theorem settle_code (s : State) (tok : Token) :
    (settle s tok).2.code =
      match tokenSlot s tok with
      | none => tokenCode s tok
      | some i => if (s.slots i).phase ≠ .dispatched then .wrongPhase else .ok := by
  unfold settle
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .dispatched <;> simp [h]

theorem publish_code (s : State) (tok : Token) :
    (publish s tok).2.code =
      match tokenSlot s tok with
      | none => tokenCode s tok
      | some i => if (s.slots i).phase ≠ .settled then .wrongPhase else .ok := by
  unfold publish
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .settled <;> simp [h]

theorem stepEnd_code (s : State) (step : Nat) :
    (stepEnd s step).2.code =
      if (stepPending s step).isEmpty then .ok else .missingCalls := by
  unfold stepEnd
  by_cases h : (stepPending s step).isEmpty = true
  · simp [h]
  · simp [h]

/-! ### 完整结果规范：判定码之外的凭据、调用标记、缺失列表与取消去向 -/

/-- `declare` 的完整结果：成功时给出新位置与调用标记，新位置是下标最小的空闲位置，
    代次在旧代次上加一；满表失败时只有判定码 -/
theorem declare_outcome (s : State) (step tag : Nat) :
    (declare s step tag).2 =
      (match freeSlot s with
       | none => ({ code := .full } : Outcome)
       | some i =>
         ({ code := .ok, token := some { idx := i.val, gen := (s.slots i).gen + 1 },
            tag := tag } : Outcome)) := by
  cases h : freeSlot s with
  | none => simp [declare, h]
  | some i => simp [declare, h]

/-- `decide` 的完整结果：成功时 `ask` 把询问凭据交回，即调用方的凭据原样返回，
    其余判定不带凭据，调用标记取自位置；失败时只有判定码 -/
theorem decide_outcome (s : State) (tok : Token) (d : Decision) (step : Nat) :
    (AgentxxVerify.Tool.decide s tok d step).2 =
      (match tokenSlot s tok with
       | none => ({ code := tokenCode s tok } : Outcome)
       | some i =>
         let sl := s.slots i
         if sl.phase ≠ .declared then ({ code := .wrongPhase } : Outcome)
         else if sl.step ≠ step then ({ code := .stepMismatch } : Outcome)
         else
           ({ code := .ok,
              token := (match d with | .ask => some tok | _ => none),
              tag := sl.tag } : Outcome)) := by
  unfold AgentxxVerify.Tool.decide
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h1 : (s.slots i).phase ≠ .declared
    · simp [h1]
    · by_cases h2 : (s.slots i).step ≠ step
      · simp [h1, h2]
      · cases d <;> simp [h1, h2]

/-- `resolveAsk` 的完整结果：`allowedOnce` 签发该位置的凭据，其余询问结果不带凭据；
    调用标记取自位置；失败时只有判定码 -/
theorem resolveAsk_outcome (s : State) (tok : Token) (o : AskOutcome) :
    (resolveAsk s tok o).2 =
      (match tokenSlot s tok with
       | none => ({ code := tokenCode s tok } : Outcome)
       | some i =>
         let sl := s.slots i
         if sl.phase ≠ .askPending then ({ code := .wrongPhase } : Outcome)
         else
           match o with
           | .allowedOnce =>
             ({ code := .ok, token := some { idx := i.val, gen := sl.gen },
                tag := sl.tag } : Outcome)
           | _ => ({ code := .ok, tag := sl.tag } : Outcome)) := by
  unfold resolveAsk
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .askPending
    · simp [h]
    · cases o <;> simp [h]

/-- `grant` 的完整结果：成功时签发该位置的凭据，调用标记取自位置；失败时只有判定码 -/
theorem grant_outcome (s : State) (tok : Token) :
    (grant s tok).2 =
      (match tokenSlot s tok with
       | none => ({ code := tokenCode s tok } : Outcome)
       | some i =>
         let sl := s.slots i
         if sl.phase ≠ .granted then ({ code := .wrongPhase } : Outcome)
         else
           ({ code := .ok, token := some { idx := i.val, gen := sl.gen },
              tag := sl.tag } : Outcome)) := by
  unfold grant
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .granted <;> simp [h]

/-- `dispatch` 的完整结果：成功时签发该位置的凭据，调用标记取自位置；失败时只有判定码 -/
theorem dispatch_outcome (s : State) (tok : Token) :
    (dispatch s tok).2 =
      (match tokenSlot s tok with
       | none => ({ code := tokenCode s tok } : Outcome)
       | some i =>
         let sl := s.slots i
         if sl.phase ≠ .grantIssued then ({ code := .wrongPhase } : Outcome)
         else
           ({ code := .ok, token := some { idx := i.val, gen := sl.gen },
              tag := sl.tag } : Outcome)) := by
  unfold dispatch
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .grantIssued <;> simp [h]

/-- `settle` 的完整结果：成功时签发该位置的凭据，调用标记取自位置；失败时只有判定码 -/
theorem settle_outcome (s : State) (tok : Token) :
    (settle s tok).2 =
      (match tokenSlot s tok with
       | none => ({ code := tokenCode s tok } : Outcome)
       | some i =>
         let sl := s.slots i
         if sl.phase ≠ .dispatched then ({ code := .wrongPhase } : Outcome)
         else
           ({ code := .ok, token := some { idx := i.val, gen := sl.gen },
              tag := sl.tag } : Outcome)) := by
  unfold settle
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .dispatched <;> simp [h]

/-- `publish` 的完整结果：成功时不签发新凭据，调用标记取自位置；失败时只有判定码 -/
theorem publish_outcome (s : State) (tok : Token) :
    (publish s tok).2 =
      (match tokenSlot s tok with
       | none => ({ code := tokenCode s tok } : Outcome)
       | some i =>
         let sl := s.slots i
         if sl.phase ≠ .settled then ({ code := .wrongPhase } : Outcome)
         else ({ code := .ok, tag := sl.tag } : Outcome)) := by
  unfold publish
  cases tokenSlot s tok with
  | none => rfl
  | some i =>
    dsimp only
    by_cases h : (s.slots i).phase ≠ .settled <;> simp [h]

/-- `stepEnd` 的完整结果：通过时缺失列表为空；未通过时缺失列表就是该步未到终态的调用凭据 -/
theorem stepEnd_outcome (s : State) (step : Nat) :
    (stepEnd s step).2 =
      (if (stepPending s step).isEmpty then ({ code := .ok } : Outcome)
       else ({ code := .missingCalls, missing := stepPending s step } : Outcome)) := by
  unfold stepEnd
  by_cases h : (stepPending s step).isEmpty = true
  · simp [h]
  · simp [h]

/-- 取消的状态变化：轮次代次加一，位置按取消规则改写 -/
theorem cancel_state (s : State) :
    (cancel s).1 =
      { s with epoch := s.epoch + 1, slots := fun i => cancelSlot s (s.slots i) } := rfl

/-- 取消返回的结果列表：条目恰好来自未空闲且在取消路径上的位置，带上该位置的凭据、
    调用标记与取消去向 -/
theorem cancel_outs (s : State) (o : Outcome) :
    o ∈ (cancel s).2 ↔
      ∃ i : Fin Cap,
        ((s.slots i).phase = .declared ∨ (s.slots i).phase = .askPending ∨
          (s.slots i).phase = .granted ∨ (s.slots i).phase = .grantIssued ∨
          (s.slots i).phase = .dispatched ∨ (s.slots i).phase = .settled) ∧
        o = { code := .ok, token := some { idx := i.val, gen := (s.slots i).gen },
              tag := (s.slots i).tag, route := cancelRoute (s.slots i).phase } := by
  unfold cancel
  constructor
  · intro h
    rw [List.mem_filterMap] at h
    obtain ⟨i, _, hf⟩ := h
    refine ⟨i, ?_, ?_⟩
    · cases hp : (s.slots i).phase <;> simp_all [cancelOutcome]
    · cases hp : (s.slots i).phase <;> simp_all [cancelOutcome]
  · rintro ⟨i, hphase, rfl⟩
    rw [List.mem_filterMap]
    refine ⟨i, List.mem_finRange i, ?_⟩
    unfold cancelOutcome
    rcases hphase with h | h | h | h | h | h <;> simp [h]

/-- 取消列表里的每条结果判定码都是 `ok`，并且带一个下标在界内的位置凭据 -/
theorem cancel_outs_ok (s : State) (o : Outcome) (h : o ∈ (cancel s).2) :
    o.code = .ok ∧ ∃ t, o.token = some t ∧ t.idx < Cap := by
  rw [cancel_outs] at h
  obtain ⟨i, _, rfl⟩ := h
  exact ⟨rfl, _, rfl, i.isLt⟩

/-- 取消列表里的每条结果都有取消去向，不会是 `none` -/
theorem cancel_outs_route_ne_none (s : State) (o : Outcome) (h : o ∈ (cancel s).2) :
    o.route ≠ .none := by
  rw [cancel_outs] at h
  obtain ⟨i, hph, rfl⟩ := h
  rcases hph with hp | hp | hp | hp | hp | hp <;> simp [cancelRoute, hp]

end AgentxxVerify.ToolSpec

namespace AgentxxVerify.PolicySpec

open AgentxxVerify
open AgentxxVerify.Policy
open AgentxxVerify.Spec

theorem registerMode_code (s : State) (id source : Nat) (requiresAsk : Bool) :
    (registerMode s id source requiresAsk).2 =
      if (s.modes id).used then .duplicate else .ok := by
  unfold registerMode
  simp [ite_snd]

theorem unregisterMode_code (s : State) (id : Nat) :
    (unregisterMode s id).2 = if (s.modes id).used then .ok else .unknown := by
  unfold unregisterMode
  simp [ite_snd]

theorem setMode_code (s : State) (id : Nat) :
    (setMode s id).2 = if (s.modes id).used then .ok else .unknown := by
  unfold setMode
  simp [ite_snd]

theorem resolveAsk_code (s : State) (askId : Nat) : (resolveAsk s askId).2 = .ok := by
  unfold resolveAsk
  rfl

theorem setFullAuth_code (s : State) (askId : Nat) :
    (setFullAuth s askId).2 = if s.resolvedAsk = some askId then .ok else .stale := by
  unfold setFullAuth
  simp [ite_snd]

theorem disableFullAuth_code (s : State) : (disableFullAuth s).2 = .ok := by
  unfold disableFullAuth
  rfl

theorem rememberRule_code (s : State) : (rememberRule s).2 = .ok := by
  unfold rememberRule
  rfl

theorem decide_code (s : State) (fact : Verdict) :
    (AgentxxVerify.Policy.decide s fact).2.2 =
      if (s.modes s.currentMode).used then .ok else .stale := by
  unfold AgentxxVerify.Policy.decide
  by_cases h : (s.modes s.currentMode).used = true
  · simp [h]
  · simp [h]

theorem checkDecisionGen_code (s : State) (gen : Nat) :
    checkDecisionGen s gen = if gen = s.policyGen then .ok else .stale := by
  unfold checkDecisionGen
  rfl

theorem checkPath_spec (blocked inRoot resolvedSame : Bool) :
    checkPath blocked inRoot resolvedSame =
      if blocked then .deny
      else if inRoot = false then .deny
      else if resolvedSame = false then .requiresApproval
      else .allow := by
  unfold checkPath
  rfl

end AgentxxVerify.PolicySpec

namespace AgentxxVerify.TaskSpec

open AgentxxVerify
open AgentxxVerify.Task
open AgentxxVerify.Spec

theorem admit_code (s : State) :
    (admit s).2 = if s.st ≠ .submitted then .wrongPhase else .ok := by
  unfold admit
  simp [ite_snd]

theorem start_code (s : State) :
    (start s).2 = if s.st ≠ .queued then .wrongPhase else .ok := by
  unfold start
  simp [ite_snd]

theorem finish_code (s : State) (ok : Bool) :
    (finish s ok).2 = if s.st ≠ .running ∧ s.st ≠ .queued then .wrongPhase else .ok := by
  unfold finish
  simp [ite_snd]

theorem cancel_code (s : State) :
    (cancel s).2 = if s.st.isTerminal then .wrongPhase else .ok := by
  unfold cancel
  simp [ite_snd]

theorem registerWaiter_code (s : State) : (registerWaiter s).2 = .ok := by
  unfold registerWaiter
  rfl

theorem deliverRoute_spec (s : State) :
    deliverRoute s = if s.hasWaiter then .toWaiter else if s.claimed then .eventOnly else .toSession := by
  unfold deliverRoute
  rfl

theorem deliver_code (s : State) :
    (deliver s).2 =
      if !s.st.isTerminal then .wrongPhase
      else if s.delivery ≠ .none then .wrongPhase
      else .ok := by
  unfold deliver
  simp [ite_snd]

theorem claimResult_code (s : State) :
    (claimResult s).2 =
      if s.st ≠ .finished then .wrongPhase
      else if s.claimed then .wrongPhase
      else .ok := by
  unfold claimResult
  simp [ite_snd]

theorem prune_code (s : State) :
    (prune s).2 =
      if !s.st.isTerminal then .wrongPhase
      else if s.pruned then .wrongPhase
      else .ok := by
  unfold prune
  simp [ite_snd]

end AgentxxVerify.TaskSpec

namespace AgentxxVerify.EventSpec

open AgentxxVerify
open AgentxxVerify.Event
open AgentxxVerify.Spec

theorem define_code (s : State) (owner mask : Nat) :
    (define s owner mask).2 = if s.defined then .duplicate else .ok := by
  unfold define
  simp [ite_snd]

theorem publish_code (s : State) (who : Nat) :
    (publish s who).2 =
      if !s.defined then .unknown
      else if s.ev = .removed then .wrongPhase
      else if !canPublish s who then .notAllowed
      else .ok := by
  unfold publish
  simp [ite_snd]

theorem endEvent_code (s : State) (who : Nat) :
    (endEvent s who).2 =
      if !s.defined then .unknown
      else if who ≠ s.owner then .notAllowed
      else if s.ev ≠ .open then .wrongPhase
      else .ok := by
  unfold endEvent
  simp [ite_snd]

theorem remove_code (s : State) (who : Nat) :
    (remove s who).2 =
      if !s.defined then .unknown
      else if who ≠ s.owner then .notAllowed
      else if s.ev = .removed then .wrongPhase
      else .ok := by
  unfold remove
  simp [ite_snd]

theorem watch_code (s : State) :
    (watch s).2 =
      if !s.defined then .unknown
      else if s.wait ≠ .none then .wrongPhase
      else .ok := by
  unfold watch
  simp [ite_snd]

theorem fulfill_code (s : State) :
    (fulfill s).2 = if s.wait ≠ .pending then .wrongPhase else .ok := by
  unfold fulfill
  simp [ite_snd]

theorem expire_code (s : State) :
    (expire s).2 = if s.wait ≠ .pending then .wrongPhase else .ok := by
  unfold expire
  simp [ite_snd]

theorem cancelWait_code (s : State) :
    (cancelWait s).2 = if s.wait ≠ .pending then .wrongPhase else .ok := by
  unfold cancelWait
  simp [ite_snd]

theorem armTimer_code (s : State) : (armTimer s).2 = .ok := by
  unfold armTimer
  rfl

theorem fireTimer_code (s : State) :
    (fireTimer s).2 = if !s.timerArmed then .stale else .ok := by
  unfold fireTimer
  simp [ite_snd]

theorem cancelTimer_code (s : State) : (cancelTimer s).2 = .ok := by
  unfold cancelTimer
  rfl

end AgentxxVerify.EventSpec

namespace AgentxxVerify.ExtensionSpec

open AgentxxVerify
open AgentxxVerify.Extension
open AgentxxVerify.Spec

theorem loadInstance_code (s : State) :
    (loadInstance s).2 = if s.inst = .loading then .ok else .wrongPhase := by
  unfold loadInstance
  simp [ite_snd]

theorem stopInstance_code (s : State) :
    (stopInstance s).2 =
      if s.inst = .running then
        (if s.mnt = .idle ∨ s.mnt = .released then .ok else .wrongPhase)
      else .wrongPhase := by
  unfold stopInstance
  simp [ite_snd]

theorem destroyInstance_code (s : State) :
    (destroyInstance s).2 = if s.inst = .stopped then .ok else .wrongPhase := by
  unfold destroyInstance
  simp [ite_snd]

theorem beginMount_code (s : State) (gen : Nat) :
    (beginMount s gen).2 =
      if s.inst = .running then
        if s.gen < gen then
          (if canBeginFrom s then .ok else .wrongPhase)
        else .staleToken
      else .wrongPhase := by
  unfold beginMount
  simp [ite_snd, canBeginFrom]

theorem registerItem_code (s : State) (tokGen : Nat) :
    (registerItem s tokGen).2 =
      if tokGen = s.gen then (if s.mnt = .mounting then .ok else .wrongPhase)
      else .staleToken := by
  unfold registerItem
  simp [ite_snd]

theorem sealMount_code (s : State) (tokGen : Nat) :
    (sealMount s tokGen).2 =
      if tokGen = s.gen then (if s.mnt = .mounting then .ok else .wrongPhase)
      else .staleToken := by
  unfold sealMount
  simp [ite_snd]

theorem unmountBegin_code (s : State) (tokGen : Nat) :
    (unmountBegin s tokGen).2 =
      if tokGen = s.gen then
        (if s.mnt = .mounting ∨ s.mnt = .active then .ok else .wrongPhase)
      else .staleToken := by
  unfold unmountBegin
  simp [ite_snd]

theorem acquireLease_code (s : State) (tokGen : Nat) :
    (acquireLease s tokGen).2 =
      if tokGen = s.gen then (if s.mnt = .active then .ok else .wrongPhase)
      else .staleToken := by
  unfold acquireLease
  simp [ite_snd]

theorem releaseLease_code (s : State) :
    (releaseLease s).2 = if s.leases = 0 then .unknown else .ok := by
  unfold releaseLease
  simp [ite_snd]

theorem cleanupComplete_code (s : State) :
    (cleanupComplete s).2 =
      if s.mnt = .unmounting then (if s.leases = 0 then .ok else .notDrained)
      else .wrongPhase := by
  unfold cleanupComplete
  simp [ite_snd]

theorem cleanupTimeout_code (s : State) :
    (cleanupTimeout s).2 = if s.mnt = .unmounting then .ok else .wrongPhase := by
  unfold cleanupTimeout
  simp [ite_snd]

theorem receiveReceipt_code (s : State) :
    (receiveReceipt s).2 = if s.mnt = .quarantined then .ok else .wrongPhase := by
  unfold receiveReceipt
  simp [ite_snd]

theorem checkDependencies_code (edges : List (Nat × Nat)) (order : List Nat) :
    checkDependencies edges order = if edges.all (edgeOk order) then .ok else .cycle := by
  unfold checkDependencies
  rfl

theorem planDispatch_code (p : Plan) (listeners : List Nat) :
    (planDispatch p listeners).2 = if p.opened then .duplicate else .ok := by
  unfold planDispatch
  simp [ite_snd]

theorem nextListener_code (p : Plan) :
    (nextListener p).2.2 =
      if p.opened = true then
        match p.active with
        | some _ => .wrongPhase
        | none => .ok
      else .wrongPhase := by
  unfold nextListener
  by_cases ho : p.opened = true
  · simp only [ho, ite_true]
    cases p.active with
    | some x => simp
    | none =>
      cases hg : p.listeners[p.cursor]? with
      | none => simp
      | some x => simp
  · simp [ho]

theorem leaveListener_code (p : Plan) (l : Nat) :
    (leaveListener p l).2 =
      match p.active with
      | none => .unknown
      | some cur => if cur = l then .ok else .unknown := by
  unfold leaveListener
  cases p.active with
  | none => rfl
  | some cur =>
    dsimp only
    by_cases h : cur = l <;> simp [h]

theorem closePlan_code (p : Plan) :
    (closePlan p).2 = if p.opened then .ok else .stale := by
  unfold closePlan
  simp [ite_snd]

end AgentxxVerify.ExtensionSpec

namespace AgentxxVerify.SubscriberSpec

open AgentxxVerify
open AgentxxVerify.Subscriber
open AgentxxVerify.Spec

theorem attach_code (s : State) (seq : Nat) :
    (attach s seq).2 = if s.attached then .duplicate else .ok := by
  unfold attach
  simp [ite_snd]

theorem detach_code (s : State) :
    (detach s).2 = if !s.attached then .unknown else .ok := by
  unfold detach
  simp [ite_snd]

theorem publish_code (s : State) (seq : Nat) :
    (publish s seq).2 =
      if !s.attached then .wrongPhase
      else if seq ≤ s.publishedSeq then .wrongPhase
      else .ok := by
  unfold publish
  simp [ite_snd]

theorem ack_code (s : State) (seq : Nat) :
    (ack s seq).2 =
      if !s.attached then .unknown
      else if seq < s.watermark then .wrongPhase
      else if seq > s.publishedSeq then .wrongPhase
      else .ok := by
  unfold ack
  simp [ite_snd]

theorem replayRequest_spec (s : State) (afterSeq : Nat) :
    replayRequest s afterSeq =
      if !s.attached then .stale
      else if s.publishedSeq ≤ afterSeq then .stale
      else if afterSeq + 1 < s.retainedFrom then .fullSync
      else .range (afterSeq + 1) s.publishedSeq := by
  unfold replayRequest
  rfl

/-- 告知缓冲窗口起点：只改 `retainedFrom`，其余字段不变，判定码总是 `ok` -/
theorem setRetainedFrom_spec (s : State) (seq : Nat) :
    (setRetainedFrom s seq).1 = { s with retainedFrom := seq } ∧
      (setRetainedFrom s seq).2 = .ok := by
  simp [setRetainedFrom]

theorem setRetainedFrom_code (s : State) (seq : Nat) :
    (setRetainedFrom s seq).2 = .ok := by
  simp [setRetainedFrom]

theorem beginGrace_code (s : State) : (beginGrace s).2 = .ok := by
  unfold beginGrace
  rfl

theorem expireGrace_code (s : State) (allDetached : Bool) :
    (expireGrace s allDetached).2 =
      if !s.graceActive then .stale
      else if s.graceDone then .stale
      else if !allDetached then .wrongPhase
      else .ok := by
  unfold expireGrace
  simp [ite_snd]

theorem reconnected_code (s : State) :
    (reconnected s).2 = if !s.graceActive then .stale else .ok := by
  unfold reconnected
  simp [ite_snd]

end AgentxxVerify.SubscriberSpec
