import AgentxxVerify.Common

/-!
M2 ToolModule：一次工具调用的生命周期（声明 → 决策 → 授权 → 派发 → 结算 → 发布）、
取消围栏与槽位代次。

与 C++ 的对应（`agent/lib/include/agentxx/verify/tool_module.h`，实现
`agent/lib/src/verify/tool_module.cpp`）：

| Lean            | C++                                      |
|-----------------|------------------------------------------|
| `Phase`         | `verify::CallPhase`                      |
| `State`         | `verify::ToolModule` 的槽位表与 `epoch_` |
| `Token`         | `verify::CallToken` / `AskToken` / `ToolGrant` / `DispatchToken` / `SettleToken`（同一个 idx+gen，C++ 用不同类型区分用途） |
| `declare`       | `ToolModule::declare`                    |
| `decide`        | `ToolModule::decide`（`ask` 时同时签发 AskToken） |
| `resolveAsk`    | `ToolModule::resolve_ask`                |
| `grant`         | `ToolModule::grant`                      |
| `dispatch`      | `ToolModule::dispatch`                   |
| `settle`        | `ToolModule::settle`                     |
| `publish`       | `ToolModule::publish`                    |
| `cancel`        | `ToolModule::cancel`                     |
| `stepEnd`       | `ToolModule::step_end`                   |
| `Code`          | `verify::Code`（判定码）                 |

模型里的容量 `Cap` 固定为 4（见 `Common.lean`）；C++ 侧的槽位表容量可配置，
满表拒绝的结论不依赖具体容量（`freeSlot_none` 对任意表成立）。

证明的性质（对应 `plan.md` §6.1 的 M2-a、M2-b）：

- `inv_*`：不变量在每一步转移后保持；
- `declare_generation_grows`：槽位复用时新代次严格更大，因此旧 token 被拒；
- `dispatch_once` / `settle_once` / `publish_once`：一次授权只能派发一次，结算与发布各一次；
- `cancel_fence`：取消之后只有已结算的槽位还能被 token 寻址；决定/询问/签发/派发/结算都失败；
- `declare_full`：槽位满时声明被拒（不覆盖在用槽位）；
- `stepEnd_ok_clears`：`stepEnd` 通过后该步的槽位都已回收。
-/

namespace AgentxxVerify.M2

/-- 一次工具调用的阶段。 -/
inductive Phase
  | free           -- 槽位空闲
  | declared       -- 已声明，等待参数修正后的权限判定
  | denied         -- 判定拒绝（终态）
  | askPending     -- 已发起询问，等待用户应答
  | askRejected    -- 询问被拒 / 取消 / 不可用（终态）
  | granted        -- 允许，授权尚未签发
  | grantIssued    -- 授权已签发，等待派发
  | dispatched     -- 执行体已启动
  | settled        -- 结果已知，等待发布
  | published      -- 结果已发布（终态）
  | canceledBefore -- 取消发生在派发之前（终态）
  | canceledAfter  -- 取消发生在派发之后（终态）
  deriving DecidableEq, Repr

/-- 终态：不再接受任何 token 转移。 -/
def Phase.isTerminal : Phase → Bool
  | .denied | .askRejected | .published | .canceledBefore | .canceledAfter => true
  | _ => false

/-- 权限判定的三种结果。 -/
inductive Decision
  | allow
  | deny
  | ask
  deriving DecidableEq, Repr

/-- 询问的结果。 -/
inductive AskOutcome
  | allowedOnce
  | rejected
  | canceled
  | unavailable
  deriving DecidableEq, Repr

/-- 取消时对一次调用的处理方式。 -/
inductive CancelRoute
  | none
  | keep                    -- 结果已结算：保留结果
  | aborted                 -- 已派发未结算：写取消信封
  | abortedBeforeDispatch   -- 未派发：直接写取消占位
  deriving DecidableEq, Repr

/-- 一个槽位（只放定长字段：代次、轮次、步骤、调用方的标记、阶段）。 -/
structure Slot where
  gen : Nat := 0
  epoch : Nat := 0
  step : Nat := 0
  tag : Nat := 0
  phase : Phase := .free
  deriving DecidableEq, Repr

/-- 模块状态：当前轮次代次与有界槽位表。 -/
structure State where
  epoch : Nat
  slots : Fin Cap → Slot

def State.init : State := { epoch := 1, slots := fun _ => {} }

/-- 凭据：槽位下标 + 代次。C++ 用不同的类型区分用途，模型里都用它。 -/
structure Token where
  idx : Nat
  gen : Nat
  deriving DecidableEq, Repr

/-- 一次转移的结果。 -/
structure Outcome where
  code : Code := .ok
  token : Option Token := none
  tag : Nat := 0
  route : CancelRoute := .none
  missing : List Token := []
  deriving DecidableEq, Repr

/-- 按 token 取槽位：下标在界内、槽位在用、代次相符、轮次相符才返回。 -/
def tokenSlot (s : State) (tok : Token) : Option (Fin Cap) :=
  if h : tok.idx < Cap then
    if (s.slots ⟨tok.idx, h⟩).phase = .free then none
    else if (s.slots ⟨tok.idx, h⟩).gen ≠ tok.gen then none
    else if (s.slots ⟨tok.idx, h⟩).epoch ≠ s.epoch then none
    else some ⟨tok.idx, h⟩
  else none

/-- 取不到槽位时的判定码（失败原因）。 -/
def tokenCode (s : State) (tok : Token) : Code :=
  if h : tok.idx < Cap then
    if (s.slots ⟨tok.idx, h⟩).phase = .free then .staleToken
    else if (s.slots ⟨tok.idx, h⟩).gen ≠ tok.gen then .staleToken
    else if (s.slots ⟨tok.idx, h⟩).epoch ≠ s.epoch then .wrongEpoch
    else .ok
  else .staleToken

/-- 改一个槽位的阶段（其余字段不动）。 -/
def advance (s : State) (i : Fin Cap) (ph : Phase) : State :=
  { s with slots := upd s.slots i { s.slots i with phase := ph } }

/-- 第一个空闲槽位（下标最小的）。 -/
def freeSlot (s : State) : Option (Fin Cap) :=
  (List.finRange Cap).find? fun i => decide ((s.slots i).phase = .free)

/-- 声明：占用一个空闲槽位，代次加一。 -/
def declare (s : State) (step tag : Nat) : State × Outcome :=
  match freeSlot s with
  | none => (s, { code := .full })
  | some i =>
    let fresh : Slot :=
      { gen := (s.slots i).gen + 1, epoch := s.epoch, step := step, tag := tag,
        phase := .declared }
    ({ s with slots := upd s.slots i fresh },
     { code := .ok, token := some { idx := i.val, gen := fresh.gen }, tag := tag })

/-- 权限判定（参数修正之后调用）。`ask` 时在结果里签发 AskToken。 -/
def decide (s : State) (tok : Token) (d : Decision) (step : Nat) : State × Outcome :=
  match tokenSlot s tok with
  | none => (s, { code := tokenCode s tok })
  | some i =>
    let sl := s.slots i
    if sl.phase ≠ .declared then (s, { code := .wrongPhase })
    else if sl.step ≠ step then (s, { code := .stepMismatch })
    else
      let ph : Phase :=
        match d with
        | .allow => .granted
        | .deny => .denied
        | .ask => .askPending
      (advance s i ph,
       { code := .ok, token := (match d with | .ask => some tok | _ => none), tag := sl.tag })

/-- 询问应答：只允许一次；`allowedOnce` 签发一次性授权。 -/
def resolveAsk (s : State) (tok : Token) (o : AskOutcome) : State × Outcome :=
  match tokenSlot s tok with
  | none => (s, { code := tokenCode s tok })
  | some i =>
    let sl := s.slots i
    if sl.phase ≠ .askPending then (s, { code := .wrongPhase })
    else
      match o with
      | .allowedOnce =>
        (advance s i .grantIssued,
         { code := .ok, token := some { idx := i.val, gen := sl.gen }, tag := sl.tag })
      | _ =>
        (advance s i .askRejected, { code := .ok, tag := sl.tag })

/-- 允许路径签发授权（一次性）。 -/
def grant (s : State) (tok : Token) : State × Outcome :=
  match tokenSlot s tok with
  | none => (s, { code := tokenCode s tok })
  | some i =>
    let sl := s.slots i
    if sl.phase ≠ .granted then (s, { code := .wrongPhase })
    else
      (advance s i .grantIssued,
       { code := .ok, token := some { idx := i.val, gen := sl.gen }, tag := sl.tag })

/-- 派发：只有已签发且未用过的授权能派发一次。 -/
def dispatch (s : State) (tok : Token) : State × Outcome :=
  match tokenSlot s tok with
  | none => (s, { code := tokenCode s tok })
  | some i =>
    let sl := s.slots i
    if sl.phase ≠ .grantIssued then (s, { code := .wrongPhase })
    else
      (advance s i .dispatched,
       { code := .ok, token := some { idx := i.val, gen := sl.gen }, tag := sl.tag })

/-- 结算：对已派发的调用记一次结果。 -/
def settle (s : State) (tok : Token) : State × Outcome :=
  match tokenSlot s tok with
  | none => (s, { code := tokenCode s tok })
  | some i =>
    let sl := s.slots i
    if sl.phase ≠ .dispatched then (s, { code := .wrongPhase })
    else
      (advance s i .settled,
       { code := .ok, token := some { idx := i.val, gen := sl.gen }, tag := sl.tag })

/-- 发布：结果只能发布一次。 -/
def publish (s : State) (tok : Token) : State × Outcome :=
  match tokenSlot s tok with
  | none => (s, { code := tokenCode s tok })
  | some i =>
    let sl := s.slots i
    if sl.phase ≠ .settled then (s, { code := .wrongPhase })
    else (advance s i .published, { code := .ok, tag := sl.tag })

/-- 取消时一次调用的处理方式（未派发 / 已结算保留 / 已派发未结算写取消信封）。 -/
def cancelRoute : Phase → CancelRoute
  | .settled => .keep
  | .dispatched => .aborted
  | _ => .abortedBeforeDispatch

/-- 取消后一个槽位的新值：在途调用转终态，已结算的保留结果但轮次跟到当前轮次。 -/
def cancelSlot (s : State) (sl : Slot) : Slot :=
  match sl.phase with
  | .declared | .askPending | .granted | .grantIssued => { sl with phase := .canceledBefore }
  | .dispatched => { sl with phase := .canceledAfter }
  | .settled => { sl with epoch := s.epoch + 1 }
  | _ => sl

/-- 取消时一个槽位对应的一条结果：未空闲且在取消路径上的调用返回一条，终态与空闲的不返回 -/
def cancelOutcome (s : State) (i : Fin Cap) : Option Outcome :=
  let sl := s.slots i
  match sl.phase with
  | .declared | .askPending | .granted | .grantIssued | .dispatched | .settled =>
    some ({ code := .ok, token := some { idx := i.val, gen := sl.gen }, tag := sl.tag,
            route := cancelRoute sl.phase } : Outcome)
  | _ => none

/-- 取消：轮次代次前进，在途调用转入终态；返回需要写占位结果的调用。 -/
def cancel (s : State) : State × List Outcome :=
  ({ s with epoch := s.epoch + 1, slots := fun i => cancelSlot s (s.slots i) },
   (List.finRange Cap).filterMap (cancelOutcome s))

/-- 步骤结束：还停留在该步且未到终态的调用（需要调用方补占位）。 -/
def stepPending (s : State) (step : Nat) : List Token :=
  (List.finRange Cap).filterMap fun i =>
    let sl := s.slots i
    if sl.phase ≠ .free ∧ sl.step = step ∧ sl.phase.isTerminal = false then
      some { idx := i.val, gen := sl.gen }
    else none

/-- 步骤结束通过后回收该步的槽位。 -/
def stepFree (s : State) (step : Nat) : State :=
  { s with slots := fun i =>
      let sl := s.slots i
      if sl.phase ≠ .free ∧ sl.step = step then { sl with phase := .free } else sl }

/-- 步骤结束：该步的调用全部到终态才通过，通过后回收这些槽位。 -/
def stepEnd (s : State) (step : Nat) : State × Outcome :=
  if (stepPending s step).isEmpty then
    (stepFree s step, { code := .ok })
  else
    (s, { code := .missingCalls, missing := stepPending s step })

/-! ### 不变量 -/

/-- 单个槽位的不变量：在用槽位的轮次等于当前轮次，或者已到终态。 -/
def SlotInv (epoch : Nat) (sl : Slot) : Prop :=
  sl.phase ≠ .free → sl.epoch = epoch ∨ sl.phase.isTerminal = true

/-- 状态不变量：槽位轮次不超过当前轮次；每个槽位满足 `SlotInv`。 -/
def Inv (s : State) : Prop :=
  (∀ i, (s.slots i).epoch ≤ s.epoch) ∧ (∀ i, SlotInv s.epoch (s.slots i))

theorem inv_init : Inv State.init := by
  constructor
  · intro i; simp [State.init]
  · intro i; simp [SlotInv, State.init]

/-- 改一个槽位后不变量保持（新槽位自己满足两条条件）。 -/
theorem inv_set (s : State) (i : Fin Cap) (sl : Slot) (hs : Inv s)
    (hepoch : sl.epoch ≤ s.epoch) (hslot : SlotInv s.epoch sl) :
    Inv { s with slots := upd s.slots i sl } := by
  constructor
  · intro j
    by_cases hj : j = i
    · subst hj; simpa [upd] using hepoch
    · simp [upd, hj, hs.1 j]
  · intro j
    by_cases hj : j = i
    · subst hj; simpa [upd] using hslot
    · simpa [upd, hj] using hs.2 j

/-- 只改阶段（`advance`）后不变量保持：原槽位在用时轮次等于当前轮次。 -/
theorem inv_advance (s : State) (i : Fin Cap) (ph : Phase) (hs : Inv s)
    (hsame : (s.slots i).epoch = s.epoch) : Inv (advance s i ph) := by
  apply inv_set _ i _ hs
  · simp [hsame]
  · intro _; left; exact hsame

/-! ### 槽位查找的性质 -/

theorem tokenSlot_sound {s : State} {tok : Token} {i : Fin Cap}
    (h : tokenSlot s tok = some i) :
    (s.slots i).phase ≠ .free ∧ (s.slots i).gen = tok.gen ∧
      (s.slots i).epoch = s.epoch ∧ i.val = tok.idx := by
  unfold tokenSlot at h
  split at h
  · rename_i hidx
    split at h
    · simp at h
    · rename_i h1
      split at h
      · simp at h
      · rename_i h2
        split at h
        · simp at h
        · rename_i h3
          simp at h
          subst h
          exact ⟨h1, by simpa using h2, by simpa using h3, rfl⟩
  · simp at h

/-- 槽位阶段改成另一个非空闲阶段后，同一个 token 仍然指向同一个槽位。 -/
theorem tokenSlot_advance {s : State} {tok : Token} {i : Fin Cap} (ph : Phase)
    (h : tokenSlot s tok = some i) (hne : ph ≠ .free) :
    tokenSlot (advance s i ph) tok = some i := by
  have hs := tokenSlot_sound h
  have hidx : tok.idx < Cap := by rw [← hs.2.2.2]; exact i.isLt
  unfold tokenSlot
  split
  · rename_i hlt
    have heq : (⟨tok.idx, hlt⟩ : Fin Cap) = i := by
      apply Fin.ext
      exact hs.2.2.2.symm
    simp only [advance]
    simp [heq, upd, hne, hs.2.1, hs.2.2.1]
  · exact absurd hidx (by assumption)

theorem freeSlot_sound {s : State} {i : Fin Cap} (h : freeSlot s = some i) :
    (s.slots i).phase = .free := by
  unfold freeSlot at h
  have := List.find?_some h
  simpa using this

/-- 判定码为 `ok` 时一定能取到槽位（两者对同一个 token 是同一套条件）。 -/
theorem tokenSlot_of_tokenCode_ok {s : State} {tok : Token} (h : tokenCode s tok = .ok) :
    ∃ i, tokenSlot s tok = some i := by
  unfold tokenCode at h
  by_cases hidx : tok.idx < Cap
  · simp only [hidx, ↓reduceDIte] at h
    by_cases hfree : (s.slots ⟨tok.idx, hidx⟩).phase = .free
    · simp [hfree] at h
    · by_cases hgen : (s.slots ⟨tok.idx, hidx⟩).gen = tok.gen
      · by_cases hep : (s.slots ⟨tok.idx, hidx⟩).epoch = s.epoch
        · refine ⟨⟨tok.idx, hidx⟩, ?_⟩
          unfold tokenSlot
          simp [hidx, hfree, hgen, hep]
        · simp [hfree, hgen, hep] at h
      · simp [hfree, hgen] at h
  · simp [hidx] at h

/-- 取不到槽位时，判定码不是 `ok`。 -/
theorem tokenCode_ne_ok_of_tokenSlot_none {s : State} {tok : Token}
    (h : tokenSlot s tok = none) : tokenCode s tok ≠ .ok := by
  intro hok
  obtain ⟨i, hi⟩ := tokenSlot_of_tokenCode_ok hok
  rw [h] at hi
  simp at hi

theorem freeSlot_none {s : State} (h : freeSlot s = none) :
    ∀ i : Fin Cap, (s.slots i).phase ≠ .free := by
  intro i
  unfold freeSlot at h
  have := (List.find?_eq_none.mp h) i (List.mem_finRange i)
  simpa using this

/-! ### 转移保持不变量 -/

theorem inv_declare (s : State) (step tag : Nat) (hs : Inv s) :
    Inv (declare s step tag).1 := by
  unfold declare
  split
  · exact hs
  · rename_i i _
    apply inv_set _ i _ hs
    · simp
    · intro _; left; simp

theorem inv_decide (s : State) (tok : Token) (d : Decision) (step : Nat) (hs : Inv s) :
    Inv (decide s tok d step).1 := by
  unfold decide
  split
  · exact hs
  · rename_i i hlook
    have h := tokenSlot_sound hlook
    by_cases h1 : (s.slots i).phase ≠ .declared
    · simpa [h1] using hs
    · by_cases h2 : (s.slots i).step ≠ step
      · simpa [h1, h2] using hs
      · simpa [h1, h2] using inv_advance s i _ hs h.2.2.1

theorem inv_resolveAsk (s : State) (tok : Token) (o : AskOutcome) (hs : Inv s) :
    Inv (resolveAsk s tok o).1 := by
  unfold resolveAsk
  split
  · exact hs
  · rename_i i hlook
    have h := tokenSlot_sound hlook
    by_cases h1 : (s.slots i).phase ≠ .askPending
    · simpa [h1] using hs
    · cases o <;> simpa [h1] using inv_advance s i _ hs h.2.2.1

theorem inv_grant (s : State) (tok : Token) (hs : Inv s) : Inv (grant s tok).1 := by
  unfold grant
  split
  · exact hs
  · rename_i i hlook
    have h := tokenSlot_sound hlook
    by_cases h1 : (s.slots i).phase ≠ .granted
    · simpa [h1] using hs
    · simpa [h1] using inv_advance s i _ hs h.2.2.1

theorem inv_dispatch (s : State) (tok : Token) (hs : Inv s) : Inv (dispatch s tok).1 := by
  unfold dispatch
  split
  · exact hs
  · rename_i i hlook
    have h := tokenSlot_sound hlook
    by_cases h1 : (s.slots i).phase ≠ .grantIssued
    · simpa [h1] using hs
    · simpa [h1] using inv_advance s i _ hs h.2.2.1

theorem inv_settle (s : State) (tok : Token) (hs : Inv s) : Inv (settle s tok).1 := by
  unfold settle
  split
  · exact hs
  · rename_i i hlook
    have h := tokenSlot_sound hlook
    by_cases h1 : (s.slots i).phase ≠ .dispatched
    · simpa [h1] using hs
    · simpa [h1] using inv_advance s i _ hs h.2.2.1

theorem inv_publish (s : State) (tok : Token) (hs : Inv s) : Inv (publish s tok).1 := by
  unfold publish
  split
  · exact hs
  · rename_i i hlook
    have h := tokenSlot_sound hlook
    by_cases h1 : (s.slots i).phase ≠ .settled
    · simpa [h1] using hs
    · simpa [h1] using inv_advance s i _ hs h.2.2.1

/-- 取消后一个槽位的轮次不超过取消后的轮次。 -/
theorem cancelSlot_epoch (s : State) (sl : Slot) (h : sl.epoch ≤ s.epoch) :
    (cancelSlot s sl).epoch ≤ s.epoch + 1 := by
  unfold cancelSlot
  rcases sl with ⟨gen, epoch, step, tag, phase⟩
  cases phase <;> simp_all <;> omega

/-- 取消后一个槽位满足 `SlotInv`（终态，或轮次已跟到新轮次）。 -/
theorem cancelSlot_inv (s : State) (sl : Slot) (h : sl.epoch ≤ s.epoch)
    (hi : SlotInv s.epoch sl) : SlotInv (s.epoch + 1) (cancelSlot s sl) := by
  unfold SlotInv cancelSlot
  rcases sl with ⟨gen, epoch, step, tag, phase⟩
  cases phase <;> simp_all [Phase.isTerminal]

theorem inv_cancel (s : State) (hs : Inv s) : Inv (cancel s).1 := by
  unfold cancel
  constructor
  · intro i
    exact cancelSlot_epoch s (s.slots i) (hs.1 i)
  · intro i
    exact cancelSlot_inv s (s.slots i) (hs.1 i) (hs.2 i)

theorem inv_stepEnd (s : State) (step : Nat) (hs : Inv s) : Inv (stepEnd s step).1 := by
  unfold stepEnd
  by_cases h : (stepPending s step).isEmpty = true
  · simp only [h, ite_true, stepFree]
    constructor
    · intro i
      have hle := hs.1 i
      by_cases hc : (s.slots i).phase ≠ .free ∧ (s.slots i).step = step
      · simp [hc, hle]
      · simp [hc, hle]
    · intro i
      by_cases hc : (s.slots i).phase ≠ .free ∧ (s.slots i).step = step
      · simp [hc]
        intro hne
        exact absurd rfl hne
      · simp [hc]
        exact hs.2 i
  · simp only [Bool.not_eq_true] at h
    simp only [h]
    exact hs

/-! ### 安全性质 -/

/-- 槽位复用时新代次严格更大：旧 token 的代次与新槽位不符，因而被拒。 -/
theorem declare_generation_grows (s : State) (step tag : Nat)
    (hok : (declare s step tag).2.code = .ok) :
    ∃ i : Fin Cap, ∃ tok : Token,
      (declare s step tag).2.token = some tok ∧
        tok.gen = (s.slots i).gen + 1 ∧
        ((declare s step tag).1.slots i).gen = tok.gen ∧
        (s.slots i).phase = .free := by
  cases hfree : freeSlot s with
  | none => simp [declare, hfree] at hok
  | some i =>
    have hsound := freeSlot_sound hfree
    refine ⟨i, { idx := i.val, gen := (s.slots i).gen + 1 }, ?_, rfl, ?_, hsound⟩
    · simp [declare, hfree]
    · simp [declare, hfree, upd]

/-- 槽位满时声明被拒（不覆盖在用槽位）。 -/
theorem declare_full (s : State) (step tag : Nat) (h : freeSlot s = none) :
    (declare s step tag).2.code = .full ∧ (declare s step tag).1 = s := by
  unfold declare
  rw [h]
  exact ⟨rfl, rfl⟩

/-- 一次授权只能派发一次：派发成功后同一授权再派发被拒。 -/
theorem dispatch_once (s : State) (tok : Token)
    (hok : (dispatch s tok).2.code = .ok) :
    (dispatch (dispatch s tok).1 tok).2.code ≠ .ok := by
  cases hlook : tokenSlot s tok with
  | none =>
    simp [dispatch, hlook] at hok
    exact absurd hok (tokenCode_ne_ok_of_tokenSlot_none hlook)
  | some i =>
    have hsound := tokenSlot_sound hlook
    by_cases hph : (s.slots i).phase ≠ .grantIssued
    · simp [dispatch, hlook, hph] at hok
    · have hs' : (dispatch s tok).1 = advance s i .dispatched := by
        simp [dispatch, hlook, hph]
      have hl2 : tokenSlot (advance s i .dispatched) tok = some i :=
        tokenSlot_advance .dispatched hlook (by decide)
      rw [hs']
      unfold dispatch
      simp only [hl2]
      simp [advance, upd]

/-- 结算只能一次：结算成功后同一凭据再结算被拒。 -/
theorem settle_once (s : State) (tok : Token)
    (hok : (settle s tok).2.code = .ok) :
    (settle (settle s tok).1 tok).2.code ≠ .ok := by
  cases hlook : tokenSlot s tok with
  | none =>
    simp [settle, hlook] at hok
    exact absurd hok (tokenCode_ne_ok_of_tokenSlot_none hlook)
  | some i =>
    have hsound := tokenSlot_sound hlook
    by_cases hph : (s.slots i).phase ≠ .dispatched
    · simp [settle, hlook, hph] at hok
    · have hs' : (settle s tok).1 = advance s i .settled := by simp [settle, hlook, hph]
      have hl2 : tokenSlot (advance s i .settled) tok = some i :=
        tokenSlot_advance .settled hlook (by decide)
      rw [hs']
      unfold settle
      simp only [hl2]
      simp [advance, upd]

/-- 发布只能一次：发布成功后同一凭据再发布被拒。 -/
theorem publish_once (s : State) (tok : Token)
    (hok : (publish s tok).2.code = .ok) :
    (publish (publish s tok).1 tok).2.code = .wrongPhase := by
  cases hlook : tokenSlot s tok with
  | none =>
    simp [publish, hlook] at hok
    exact absurd hok (tokenCode_ne_ok_of_tokenSlot_none hlook)
  | some i =>
    have hsound := tokenSlot_sound hlook
    by_cases hph : (s.slots i).phase ≠ .settled
    · simp [publish, hlook, hph] at hok
    · have hs' : (publish s tok).1 = advance s i .published := by simp [publish, hlook, hph]
      have hl2 : tokenSlot (advance s i .published) tok = some i :=
        tokenSlot_advance .published hlook (by decide)
      rw [hs']
      unfold publish
      simp only [hl2]
      simp [advance, upd]

/-- 取消后的槽位（若其轮次已跟到新轮次）必是取消前已结算的。 -/
theorem cancelSlot_phase_of_epoch {s : State} {sl : Slot} (hle : sl.epoch ≤ s.epoch)
    (hep : (cancelSlot s sl).epoch = s.epoch + 1) : sl.phase = .settled := by
  unfold cancelSlot at hep
  rcases sl with ⟨gen, epoch, step, tag, phase⟩
  cases phase <;> simp_all <;> omega

/-- 取消之后，只有取消前已结算的槽位还能被 token 寻址（用于发布保留的结果）。 -/
theorem tokenSlot_cancel {s : State} (hs : Inv s) {tok : Token} {i : Fin Cap}
    (h : tokenSlot (cancel s).1 tok = some i) : (s.slots i).phase = .settled := by
  have hsound := tokenSlot_sound h
  exact cancelSlot_phase_of_epoch (hs.1 i) hsound.2.2.1

/-- 取消之后，决定/询问/签发/派发/结算都不再可能成功（旧凭据一律被拒）。 -/
theorem cancel_fence (s : State) (hs : Inv s) (tok : Token) :
    (decide (cancel s).1 tok .allow 0).2.code ≠ .ok ∧
    (resolveAsk (cancel s).1 tok .allowedOnce).2.code ≠ .ok ∧
    (grant (cancel s).1 tok).2.code ≠ .ok ∧
    (dispatch (cancel s).1 tok).2.code ≠ .ok ∧
    (settle (cancel s).1 tok).2.code ≠ .ok := by
  have hsettled : ∀ {i : Fin Cap}, tokenSlot (cancel s).1 tok = some i →
      ((cancel s).1.slots i).phase = .settled := by
    intro i hi
    have := tokenSlot_cancel hs hi
    simp [cancel, cancelSlot, this]
  refine ⟨?_, ?_, ?_, ?_, ?_⟩
  · cases hlook : tokenSlot (cancel s).1 tok with
    | none => simp [decide, hlook, tokenCode_ne_ok_of_tokenSlot_none hlook]
    | some i => simp [decide, hlook, hsettled hlook]
  · cases hlook : tokenSlot (cancel s).1 tok with
    | none => simp [resolveAsk, hlook, tokenCode_ne_ok_of_tokenSlot_none hlook]
    | some i => simp [resolveAsk, hlook, hsettled hlook]
  · cases hlook : tokenSlot (cancel s).1 tok with
    | none => simp [grant, hlook, tokenCode_ne_ok_of_tokenSlot_none hlook]
    | some i => simp [grant, hlook, hsettled hlook]
  · cases hlook : tokenSlot (cancel s).1 tok with
    | none => simp [dispatch, hlook, tokenCode_ne_ok_of_tokenSlot_none hlook]
    | some i => simp [dispatch, hlook, hsettled hlook]
  · cases hlook : tokenSlot (cancel s).1 tok with
    | none => simp [settle, hlook, tokenCode_ne_ok_of_tokenSlot_none hlook]
    | some i => simp [settle, hlook, hsettled hlook]

/-- 步骤结束时，该步的槽位在通过后都已回收（阶段为空闲）。 -/
theorem stepEnd_ok_clears (s : State) (step : Nat)
    (hok : (stepEnd s step).2.code = .ok) :
    ∀ i : Fin Cap, (s.slots i).step = step → ((stepEnd s step).1.slots i).phase = .free := by
  intro i hi
  unfold stepEnd at hok ⊢
  by_cases hempty : (stepPending s step).isEmpty = true
  · simp only [hempty, ite_true, stepFree]
    by_cases hc : (s.slots i).phase ≠ .free ∧ (s.slots i).step = step
    · simp [hc]
    · have hph : (s.slots i).phase = .free := by
        by_cases h : (s.slots i).phase = .free
        · exact h
        · exact absurd ⟨h, hi⟩ hc
      simp [hph]
  · simp [hempty] at hok

end AgentxxVerify.M2
