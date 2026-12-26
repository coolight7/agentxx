import AgentxxVerify.Common

/-!
M2 PolicyModule：权限模式登记与切换、判定代次、完全授权与路径判定规则。

与 C++ 的对应（`agent/lib/include/agentxx/verify/policy_module.h`）：

| Lean              | C++                                 |
|-------------------|-------------------------------------|
| `ModeSlot`        | `verify::ModeSlot`                  |
| `State`           | `verify::PolicyModule`              |
| `Verdict`         | `verify::PolicyVerdict`             |
| `PathVerdict`     | `verify::PathVerdict`               |
| `registerMode`    | `PolicyModule::register_mode`       |
| `unregisterMode`  | `PolicyModule::unregister_mode`     |
| `setMode`         | `PolicyModule::set_mode`            |
| `resolveAsk`      | `PolicyModule::resolve_ask`         |
| `setFullAuth`     | `PolicyModule::set_full_auth`       |
| `disableFullAuth` | `PolicyModule::disable_full_auth`   |
| `rememberRule`    | `PolicyModule::remember_rule`       |
| `decide`          | `PolicyModule::decide`              |
| `checkDecisionGen`| `PolicyModule::check_decision`      |
| `checkPath`       | `PolicyModule::check_path`          |

证明的性质（`plan.md` §6.1 的 M2-c）：

- `decide_binds_generation`：判定记录绑定当前的 policy generation；
- `set_mode_advances` / `unregister_mode_advances` / `register_mode_advances` /
  `remember_rule_advances`：模式切换、模式登记或移除、规则变更都推进代次；
- `*_stales_old_decision`：代次推进之后，旧代次上的判定按过期处理；
- `set_full_auth_needs_source` / `set_full_auth_other_refused` / `disable_full_auth_advances`：
  完全授权保留，置位要有一次已处理的询问作来源，随时可以关闭；
- `decide_stale_when_mode_removed`：当前模式被移除之后，判定返回过期并按拒绝处理；
- `check_path_*`：路径判定的先后顺序（拒绝优先，其次根外拒绝，再其次解析结果不一致
  要求批准，最后放行）。
-/

namespace AgentxxVerify.M2Policy

/-- 权限模式表里的一项 -/
structure ModeSlot where
  used        : Bool := false
  /-- 来源：0 = 内置，1 = 插件登记 -/
  source      : Nat := 0
  /-- 这个模式下未命中规则时是否需要询问 -/
  requiresAsk : Bool := false
  deriving DecidableEq, Repr

/-- 权限策略状态（一个会话一份） -/
structure State where
  /-- 判定代次：规则、模式、完全授权有变化就加一 -/
  policyGen    : Nat := 0
  /-- 模式表代次：模式的登记与移除会加一 -/
  modeGen      : Nat := 0
  /-- 当前会话使用的模式编号 -/
  currentMode  : Nat := 0
  /-- 模式表：按编号取，未登记的位置 `used = false` -/
  modes        : Nat → ModeSlot := fun _ => {}
  /-- 是否完全授权 -/
  fullAuth     : Bool := false
  /-- 最近一次已处理的询问编号（完全授权的来源） -/
  resolvedAsk  : Option Nat := none
  /-- 最近一次判定绑定的代次 -/
  decisionGen  : Nat := 0
  /-- 是否做过判定 -/
  hasDecision  : Bool := false

/-- 初始状态：内置模式 0（按规则表判定）已登记 -/
def State.init : State :=
  { currentMode := 0
    modes := fun i => if i = 0 then { used := true, source := 0, requiresAsk := false } else {} }

/-- 登记一个权限模式：同编号已登记时被拒 -/
def registerMode (s : State) (id source : Nat) (requiresAsk : Bool) : State × Code :=
  if (s.modes id).used then (s, .duplicate)
  else
    ({ s with modes := upd s.modes id { used := true, source := source, requiresAsk := requiresAsk },
               modeGen := s.modeGen + 1, policyGen := s.policyGen + 1 }, .ok)

/-- 移除一个权限模式：还在被会话使用的模式被移除后，下一次判定返回过期 -/
def unregisterMode (s : State) (id : Nat) : State × Code :=
  if (s.modes id).used then
    ({ s with modes := upd s.modes id { (s.modes id) with used := false },
               modeGen := s.modeGen + 1, policyGen := s.policyGen + 1 }, .ok)
  else (s, .unknown)

/-- 切换当前会话的权限模式：模式必须已登记 -/
def setMode (s : State) (id : Nat) : State × Code :=
  if (s.modes id).used then
    ({ s with currentMode := id, policyGen := s.policyGen + 1 }, .ok)
  else (s, .unknown)

/-- 记下一次已经处理完的询问（完全授权的来源） -/
def resolveAsk (s : State) (askId : Nat) : State × Code :=
  ({ s with resolvedAsk := some askId }, .ok)

/-- 打开完全授权：必须引用最近一次已处理的询问 -/
def setFullAuth (s : State) (askId : Nat) : State × Code :=
  if s.resolvedAsk = some askId then
    ({ s with fullAuth := true, policyGen := s.policyGen + 1 }, .ok)
  else (s, .stale)

/-- 关闭完全授权：随时可以关 -/
def disableFullAuth (s : State) : State × Code :=
  ({ s with fullAuth := false, policyGen := s.policyGen + 1 }, .ok)

/-- 规则变更（记住或忘掉一条规则） -/
def rememberRule (s : State) : State × Code :=
  ({ s with policyGen := s.policyGen + 1 }, .ok)

/-- 一次判定的结论 -/
inductive Verdict
  | allow
  | deny
  | ask
  deriving DecidableEq, Repr

/-- 完全授权打开时直接允许，否则按调用方给的事实 -/
def effective (s : State) (fact : Verdict) : Verdict :=
  if s.fullAuth then .allow else fact

/-- 判定一个目标：当前模式必须还在；判定记录绑定当前代次 -/
def decide (s : State) (fact : Verdict) : State × Verdict × Code :=
  if (s.modes s.currentMode).used then
    ({ s with hasDecision := true, decisionGen := s.policyGen }, effective s fact, .ok)
  else (s, .deny, .stale)

/-- 判定代次是否还是当前的代次（授权派发前校验） -/
def checkDecisionGen (s : State) (gen : Nat) : Code :=
  if gen = s.policyGen then .ok else .stale

/-- 路径判定的结论 -/
inductive PathVerdict
  | allow
  | requiresApproval
  | deny
  deriving DecidableEq, Repr

/-- 路径判定：被拒目录优先，其次根外拒绝，再其次解析结果不一致要求批准，最后放行 -/
def checkPath (blocked inRoot resolvedSame : Bool) : PathVerdict :=
  if blocked then .deny
  else if inRoot = false then .deny
  else if resolvedSame = false then .requiresApproval
  else .allow

/-! ### 安全性质 -/

/-- 登记模式推进策略代次与模式代次。 -/
theorem register_mode_advances (s : State) (id source : Nat) (requiresAsk : Bool)
    (h : (registerMode s id source requiresAsk).2 = .ok) :
    s.policyGen < (registerMode s id source requiresAsk).1.policyGen ∧
      s.modeGen < (registerMode s id source requiresAsk).1.modeGen := by
  unfold registerMode at h ⊢
  by_cases hused : (s.modes id).used = true
  · simp [hused] at h
  · simp [hused]

/-- 同编号的模式不能登记两次。 -/
theorem register_mode_duplicate (s : State) (id source : Nat) (requiresAsk : Bool)
    (h : (s.modes id).used = true) :
    (registerMode s id source requiresAsk).2 = .duplicate := by
  unfold registerMode
  simp [h]

/-- 移除模式推进策略代次与模式代次。 -/
theorem unregister_mode_advances (s : State) (id : Nat)
    (h : (unregisterMode s id).2 = .ok) :
    s.policyGen < (unregisterMode s id).1.policyGen ∧
      s.modeGen < (unregisterMode s id).1.modeGen := by
  unfold unregisterMode at h ⊢
  by_cases hused : (s.modes id).used = true
  · simp [hused]
  · simp [hused] at h

/-- 移除没登记过的模式返回 unknown。 -/
theorem unregister_mode_unknown (s : State) (id : Nat)
    (h : (s.modes id).used = false) : (unregisterMode s id).2 = .unknown := by
  unfold unregisterMode
  simp [h]

/-- 切换模式推进策略代次。 -/
theorem set_mode_advances (s : State) (id : Nat) (h : (setMode s id).2 = .ok) :
    s.policyGen < (setMode s id).1.policyGen := by
  unfold setMode at h ⊢
  by_cases hused : (s.modes id).used = true
  · simp [hused]
  · simp [hused] at h

/-- 切到没登记过的模式返回 unknown。 -/
theorem set_mode_unknown (s : State) (id : Nat) (h : (s.modes id).used = false) :
    (setMode s id).2 = .unknown := by
  unfold setMode
  simp [h]

/-- 打开完全授权必须引用最近一次已处理的询问。 -/
theorem set_full_auth_needs_source (s : State) (askId : Nat)
    (h : (setFullAuth s askId).2 = .ok) : s.resolvedAsk = some askId := by
  unfold setFullAuth at h
  by_cases hs : s.resolvedAsk = some askId
  · exact hs
  · simp [hs] at h

/-- 引用别的询问编号打开完全授权被拒。 -/
theorem set_full_auth_other_refused (s : State) (askId : Nat)
    (h : s.resolvedAsk ≠ some askId) : (setFullAuth s askId).2 = .stale := by
  unfold setFullAuth
  simp [h]

/-- 打开完全授权推进策略代次。 -/
theorem set_full_auth_advances (s : State) (askId : Nat)
    (h : (setFullAuth s askId).2 = .ok) :
    s.policyGen < (setFullAuth s askId).1.policyGen := by
  unfold setFullAuth at h ⊢
  by_cases hs : s.resolvedAsk = some askId
  · simp [hs]
  · simp [hs] at h

/-- 关闭完全授权推进策略代次，并且之后完全授权是关着的。 -/
theorem disable_full_auth_advances (s : State) :
    s.policyGen < (disableFullAuth s).1.policyGen ∧
      (disableFullAuth s).1.fullAuth = false := by
  unfold disableFullAuth
  simp

/-- 规则变更推进策略代次。 -/
theorem remember_rule_advances (s : State) :
    s.policyGen < (rememberRule s).1.policyGen := by
  unfold rememberRule
  simp

/-- 判定记录绑定当前的策略代次。 -/
theorem decide_binds_generation (s : State) (fact : Verdict)
    (h : (decide s fact).2.2 = .ok) :
    (decide s fact).1.decisionGen = s.policyGen := by
  unfold decide at h ⊢
  by_cases hm : (s.modes s.currentMode).used = true
  · simp [hm]
  · simp [hm] at h

/-- 当前模式被移除之后，判定返回过期并按拒绝处理。 -/
theorem decide_stale_when_mode_removed (s : State) (fact : Verdict)
    (h : (s.modes s.currentMode).used = false) :
    (decide s fact).2.2 = .stale ∧ (decide s fact).2.1 = .deny := by
  unfold decide
  simp [h]

/-- 完全授权打开时，判定直接允许。 -/
theorem decide_full_auth_allows (s : State) (fact : Verdict)
    (hm : (s.modes s.currentMode).used = true) (hf : s.fullAuth = true) :
    (decide s fact).2.1 = .allow := by
  unfold decide effective
  simp [hm, hf]

/-- 没有完全授权时，判定按调用方给的事实。 -/
theorem decide_passes_fact (s : State) (fact : Verdict)
    (hm : (s.modes s.currentMode).used = true) (hf : s.fullAuth = false) :
    (decide s fact).2.1 = fact := by
  unfold decide effective
  simp [hm, hf]

/-- 代次不是当前代次时，判定代次校验返回过期。 -/
theorem check_decision_gen_stale (s : State) (g : Nat) (h : g ≠ s.policyGen) :
    checkDecisionGen s g = .stale := by
  unfold checkDecisionGen
  simp [h]

/-- 切换模式之后，旧代次上的判定过期。 -/
theorem set_mode_stales_old_decision (s : State) (id g : Nat)
    (h : (setMode s id).2 = .ok) (hg : g = s.policyGen) :
    checkDecisionGen (setMode s id).1 g = .stale := by
  apply check_decision_gen_stale
  have hgrow := set_mode_advances s id h
  omega

/-- 登记模式之后，旧代次上的判定过期。 -/
theorem register_mode_stales_old_decision (s : State) (id source : Nat)
    (requiresAsk : Bool) (g : Nat)
    (h : (registerMode s id source requiresAsk).2 = .ok) (hg : g = s.policyGen) :
    checkDecisionGen (registerMode s id source requiresAsk).1 g = .stale := by
  apply check_decision_gen_stale
  have hgrow := (register_mode_advances s id source requiresAsk h).1
  omega

/-- 移除模式之后，旧代次上的判定过期。 -/
theorem unregister_mode_stales_old_decision (s : State) (id g : Nat)
    (h : (unregisterMode s id).2 = .ok) (hg : g = s.policyGen) :
    checkDecisionGen (unregisterMode s id).1 g = .stale := by
  apply check_decision_gen_stale
  have hgrow := (unregister_mode_advances s id h).1
  omega

/-- 规则变更之后，旧代次上的判定过期。 -/
theorem remember_rule_stales_old_decision (s : State) (g : Nat)
    (hg : g = s.policyGen) :
    checkDecisionGen (rememberRule s).1 g = .stale := by
  apply check_decision_gen_stale
  have hgrow := remember_rule_advances s
  omega

/-- 打开完全授权之后，旧代次上的判定过期。 -/
theorem set_full_auth_stales_old_decision (s : State) (askId g : Nat)
    (h : (setFullAuth s askId).2 = .ok) (hg : g = s.policyGen) :
    checkDecisionGen (setFullAuth s askId).1 g = .stale := by
  apply check_decision_gen_stale
  have hgrow := set_full_auth_advances s askId h
  omega

/-- 关闭完全授权之后，旧代次上的判定过期。 -/
theorem disable_full_auth_stales_old_decision (s : State) (g : Nat)
    (hg : g = s.policyGen) :
    checkDecisionGen (disableFullAuth s).1 g = .stale := by
  apply check_decision_gen_stale
  have hgrow := (disable_full_auth_advances s).1
  omega

/-- 路径判定：被拒目录优先拒绝。 -/
theorem check_path_deny_when_blocked (inRoot resolvedSame : Bool) :
    checkPath true inRoot resolvedSame = .deny := by
  simp [checkPath]

/-- 路径判定：根外拒绝。 -/
theorem check_path_deny_outside_root (resolvedSame : Bool) :
    checkPath false false resolvedSame = .deny := by
  simp [checkPath]

/-- 路径判定：词法路径与解析路径不一致时要求批准。 -/
theorem check_path_requires_when_differs :
    checkPath false true false = .requiresApproval := by
  simp [checkPath]

/-- 路径判定：没被拒、在根内、解析一致时放行。 -/
theorem check_path_allow_when_same :
    checkPath false true true = .allow := by
  simp [checkPath]

/-- 路径判定：词法路径与解析路径不一致时一定不放行。 -/
theorem check_path_differs_not_allow (blocked inRoot : Bool) :
    checkPath blocked inRoot false ≠ .allow := by
  cases blocked <;> cases inRoot <;> simp [checkPath]

end AgentxxVerify.M2Policy
