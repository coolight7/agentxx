import AgentxxVerify.Common

/-!
PolicyModule：权限模式登记与切换、判定代次、授权策略与路径判定规则。

对应的 C++ 头文件是 `agent/lib/include/agentxx/verify/policy_module.h`：

| Lean              | C++                                 |
|-------------------|-------------------------------------|
| `ModeSlot`        | `verify::ModeSlot`                  |
| `PolicyAccess`    | `verify::PolicyAccess`              |
| `State`           | `verify::PolicyModule`              |
| `Verdict`         | `verify::PolicyVerdict`             |
| `PathVerdict`     | `verify::PathVerdict`               |
| `registerMode`    | `PolicyModule::register_mode`       |
| `unregisterMode`  | `PolicyModule::unregister_mode`     |
| `setMode`         | `PolicyModule::set_mode`            |
| `setAccess`       | `PolicyModule::set_access`          |
| `rememberRule`    | `PolicyModule::remember_rule`       |
| `decide`          | `PolicyModule::decide`              |
| `checkDecisionGen`| `PolicyModule::check_decision`      |
| `checkPath`       | `PolicyModule::check_path`          |

证明的性质：

- `decide_binds_generation`：判定记录绑定当前的 policy generation；
- `set_mode_advances` / `unregister_mode_advances` / `register_mode_advances` /
  `remember_rule_advances` / `set_access_advances`：模式切换、模式登记或移除、规则变更、
  授权策略设置都推进代次；
- `*_stales_old_decision`：代次推进之后，旧代次上的判定按过期处理；
- `decide_access_allow` / `decide_access_ask` / `decide_access_deny_ask` /
  `decide_access_deny_keep`：授权策略决定判定结论，`allow` 直接允许，`ask` 按事实，
  `deny` 只把"要询问"的改判拒绝；
- `decide_stale_when_mode_removed`：当前模式被移除之后，判定返回过期并按拒绝处理；
- `check_path_*`：路径判定的先后顺序是被拒目录、授权策略、根外拒绝、解析结果不一致时
  要求批准，最后放行。
-/

namespace AgentxxVerify.Policy

/-- 授权策略：同时决定权限判定的结果与需要询问时怎么处理 -/
inductive PolicyAccess
  | ask
  | allow
  | deny
  deriving DecidableEq, Repr

/-- 权限模式表里的一项 -/
structure ModeSlot where
  used        : Bool := false
  /-- 来源：0 = 内置，1 = 插件登记 -/
  source      : Nat := 0
  /-- 这个模式下未命中规则时是否需要询问 -/
  requiresAsk : Bool := false
  deriving DecidableEq, Repr

/-- 权限策略状态，一个根 agent 一份 -/
structure State where
  /-- 判定代次：规则、模式、授权策略有变化就加一 -/
  policyGen    : Nat := 0
  /-- 模式表代次：模式的登记与移除会加一 -/
  modeGen      : Nat := 0
  /-- 当前会话使用的模式编号 -/
  currentMode  : Nat := 0
  /-- 模式表：按编号取，未登记的位置 `used = false` -/
  modes        : Nat → ModeSlot := fun _ => {}
  /-- 根默认授权策略 -/
  access       : PolicyAccess := .ask
  /-- 最近一次判定绑定的代次 -/
  decisionGen  : Nat := 0
  /-- 是否做过判定 -/
  hasDecision  : Bool := false

/-- 初始状态：内置模式 0 已登记，按规则表判定 -/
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

/-- 设置授权策略：每次都推进策略代次 -/
def setAccess (s : State) (access : PolicyAccess) : State × Code :=
  ({ s with access := access, policyGen := s.policyGen + 1 }, .ok)

/-- 规则变更：记住或忘掉一条规则 -/
def rememberRule (s : State) : State × Code :=
  ({ s with policyGen := s.policyGen + 1 }, .ok)

/-- 一次判定的结论 -/
inductive Verdict
  | allow
  | deny
  | ask
  deriving DecidableEq, Repr

/-- 授权策略对判定结论的作用：
`allow` 直接允许，`ask` 按调用方给的事实，`deny` 把"要询问"的改判拒绝 -/
def effective (s : State) (fact : Verdict) : Verdict :=
  match s.access with
  | .allow => .allow
  | .deny =>
    match fact with
    | .ask => .deny
    | v => v
  | .ask => fact

/-- 判定一个目标：当前模式必须还在；判定记录绑定当前代次 -/
def decide (s : State) (fact : Verdict) : State × Verdict × Code :=
  if (s.modes s.currentMode).used then
    ({ s with hasDecision := true, decisionGen := s.policyGen }, effective s fact, .ok)
  else (s, .deny, .stale)

/-- 判定代次是否还是当前的代次，授权派发前校验 -/
def checkDecisionGen (s : State) (gen : Nat) : Code :=
  if gen = s.policyGen then .ok else .stale

/-- 路径判定的结论 -/
inductive PathVerdict
  | allow
  | requiresApproval
  | deny
  deriving DecidableEq, Repr

/-- 路径判定：被拒目录优先，其次按授权策略，再其次根外拒绝，
再其次解析结果不一致要求批准，最后放行 -/
def checkPath (access : PolicyAccess) (blocked inRoot resolvedSame : Bool) : PathVerdict :=
  if blocked then .deny
  else
    match access with
    | .allow => .allow
    | .deny => .deny
    | .ask =>
      if inRoot = false then .deny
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

/-- 设置授权策略推进策略代次，并且策略变成设置的那个值。 -/
theorem set_access_advances (s : State) (access : PolicyAccess) :
    s.policyGen < (setAccess s access).1.policyGen ∧
      (setAccess s access).1.access = access := by
  unfold setAccess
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

/-- 授权策略为 allow 时，判定直接允许。 -/
theorem decide_access_allow (s : State) (fact : Verdict)
    (hm : (s.modes s.currentMode).used = true) (ha : s.access = .allow) :
    (decide s fact).2.1 = .allow := by
  unfold decide effective
  simp [hm, ha]

/-- 授权策略为 ask 时，判定按调用方给的事实。 -/
theorem decide_access_ask (s : State) (fact : Verdict)
    (hm : (s.modes s.currentMode).used = true) (ha : s.access = .ask) :
    (decide s fact).2.1 = fact := by
  unfold decide effective
  simp [hm, ha]

/-- 授权策略为 deny 时，要询问的判定改判拒绝。 -/
theorem decide_access_deny_ask (s : State)
    (hm : (s.modes s.currentMode).used = true) (ha : s.access = .deny) :
    (decide s .ask).2.1 = .deny := by
  unfold decide effective
  simp [hm, ha]

/-- 授权策略为 deny 时，已经允许的判定仍按允许。 -/
theorem decide_access_deny_keep (s : State) (fact : Verdict)
    (hm : (s.modes s.currentMode).used = true) (ha : s.access = .deny)
    (hf : fact ≠ .ask) :
    (decide s fact).2.1 = fact := by
  unfold decide effective
  simp [hm, ha]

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

/-- 设置授权策略之后，旧代次上的判定过期。 -/
theorem set_access_stales_old_decision (s : State) (access : PolicyAccess) (g : Nat)
    (hg : g = s.policyGen) :
    checkDecisionGen (setAccess s access).1 g = .stale := by
  apply check_decision_gen_stale
  have hgrow := (set_access_advances s access).1
  omega

/-- 路径判定：被拒目录优先拒绝 -/
theorem check_path_deny_when_blocked (access : PolicyAccess) (inRoot resolvedSame : Bool) :
    checkPath access true inRoot resolvedSame = .deny := by
  simp [checkPath]

/-- 路径判定：授权策略为 allow 时直接放行 -/
theorem check_path_allow_when_access_allow (inRoot resolvedSame : Bool) :
    checkPath .allow false inRoot resolvedSame = .allow := by
  simp [checkPath]

/-- 路径判定：授权策略为 deny 时直接拒绝 -/
theorem check_path_deny_when_access_deny (inRoot resolvedSame : Bool) :
    checkPath .deny false inRoot resolvedSame = .deny := by
  simp [checkPath]

/-- 路径判定：根外拒绝 -/
theorem check_path_deny_outside_root (resolvedSame : Bool) :
    checkPath .ask false false resolvedSame = .deny := by
  simp [checkPath]

/-- 路径判定：词法路径与解析路径不一致时要求批准 -/
theorem check_path_requires_when_differs :
    checkPath .ask false true false = .requiresApproval := by
  simp [checkPath]

/-- 路径判定：没被拒、在根内、解析一致时放行 -/
theorem check_path_allow_when_same :
    checkPath .ask false true true = .allow := by
  simp [checkPath]

/-- 路径判定：授权策略为 ask 时，词法路径与解析路径不一致就不放行 -/
theorem check_path_differs_not_allow (blocked inRoot : Bool) :
    checkPath .ask blocked inRoot false ≠ .allow := by
  cases blocked <;> cases inRoot <;> simp [checkPath]

end AgentxxVerify.Policy
