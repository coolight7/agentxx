import AgentxxVerify.Common

/-!
M5 ExtensionModule：扩展实例的加载、挂载代次、注册冻结、卸载吊销、租约与清理，
另外包含依赖图的检查与分发计划的分步取用。

与 C++ 的对应（`agent/lib/include/agentxx/verify/extension_module.h`）：

| Lean                | C++                                         |
|---------------------|---------------------------------------------|
| `InstState`         | `verify::InstState`                         |
| `MountState`        | `verify::MountState`                        |
| `State`             | `verify::ExtensionRecord`                   |
| `Plan`              | `verify::DispatchPlan`                      |
| `loadInstance`      | `ExtensionModule::load_instance`            |
| `stopInstance`      | `ExtensionModule::stop_instance`            |
| `destroyInstance`   | `ExtensionModule::destroy_instance`         |
| `beginMount`        | `ExtensionModule::begin_mount`              |
| `registerItem`      | `ExtensionModule::register_item`            |
| `sealMount`         | `ExtensionModule::seal`                     |
| `unmountBegin`      | `ExtensionModule::unmount_begin`            |
| `acquireLease`      | `ExtensionModule::acquire_lease`            |
| `releaseLease`      | `ExtensionModule::release_lease`            |
| `cleanupComplete`   | `ExtensionModule::cleanup_complete`         |
| `cleanupTimeout`    | `ExtensionModule::cleanup_timeout`          |
| `receiveReceipt`    | `ExtensionModule::receive_receipt`          |
| `checkDependencies` | `verify::check_dependencies`                |
| `planDispatch`      | `verify::plan_dispatch`                     |
| `nextListener`      | `verify::next_listener`                     |
| `leaveListener`     | `verify::leave_listener`                    |
| `closePlan`         | `verify::close_plan`                        |

证明的性质（`plan.md` §6.1 的 M5-a、M5-b）：

- `register_refused_after_seal` / `register_refused_after_unmount`：冻结或开始卸载之后不能再登记；
- `lease_needs_active`：只有冻结中的挂载能取租约；
- `lease_refused_after_unmount`：`unmount_begin` 之后旧代次取租约被拒；
- `cleanup_needs_zero_leases`：租约没归零不能释放；
- `cleanup_timeout_once`：超时进隔离只生效一次；
- `quarantine_blocks_generation`：隔离中（没收到清理应答）拒绝新代次挂载；
- `begin_mount_generation`：每次挂载的代次都比上次大；
- `checkDependencies_acyclic`：依赖检查接受的边集没有环；
- `next_listener_once`：取出的监听者要先离开才能取下一位；
- `closed_plan_no_dispatch`：计划关闭之后不再派发。
-/

namespace AgentxxVerify.M5

/-- 扩展实例的状态 -/
inductive InstState
  | loading
  | running
  | stopped
  | destroyed
  deriving DecidableEq, Repr

/-- 一次挂载的状态 -/
inductive MountState
  | idle
  | mounting
  | active       -- 已冻结（seal 之后）
  | unmounting
  | released
  | quarantined
  deriving DecidableEq, Repr

/-- 一个扩展实例（加它最近一次挂载）的状态 -/
structure State where
  inst           : InstState := .loading
  mnt            : MountState := .idle
  /-- 最近一次挂载的代次（从 0 开始，每次挂载递增） -/
  gen            : Nat := 0
  /-- 已登记的条目数（只记数量，条目内容在 C++ 侧的注册表里） -/
  regs           : Nat := 0
  /-- 进行中的租约数 -/
  leases         : Nat := 0
  /-- 隔离之后是否已经收到清理应答 -/
  cleanupReceipt : Bool := false
  deriving DecidableEq, Repr

/-- 加载实例 -/
def loadInstance (s : State) : State × Code :=
  if s.inst = .loading then ({ s with inst := .running }, .ok)
  else (s, .wrongPhase)

/-- 停止实例：没有打开的挂载时才能停 -/
def stopInstance (s : State) : State × Code :=
  if s.inst = .running then
    if s.mnt = .idle ∨ s.mnt = .released then ({ s with inst := .stopped }, .ok)
    else (s, .wrongPhase)
  else (s, .wrongPhase)

/-- 销毁实例：停止之后才能销毁 -/
def destroyInstance (s : State) : State × Code :=
  if s.inst = .stopped then ({ s with inst := .destroyed }, .ok)
  else (s, .wrongPhase)

/-- 当前挂载状态是否允许开始新的一代：闲置、已释放，或隔离且已经收到清理应答 -/
abbrev canBeginFrom (s : State) : Prop :=
  s.mnt = .idle ∨ s.mnt = .released ∨ (s.mnt = .quarantined ∧ s.cleanupReceipt = true)

/-- 开始一代新挂载：实例在运行、代次更大、上一次挂载已结束或已清理 -/
def beginMount (s : State) (gen : Nat) : State × Code :=
  if s.inst = .running then
    if s.gen < gen then
      if canBeginFrom s then
        ({ s with mnt := .mounting, gen := gen, regs := 0, cleanupReceipt := false }, .ok)
      else (s, .wrongPhase)
    else (s, .staleToken)
  else (s, .wrongPhase)

/-- 登记一个条目：凭据代次要对，挂载要还没冻结 -/
def registerItem (s : State) (tokGen : Nat) : State × Code :=
  if tokGen = s.gen then
    if s.mnt = .mounting then ({ s with regs := s.regs + 1 }, .ok)
    else (s, .wrongPhase)
  else (s, .staleToken)

/-- 冻结登记：之后不再接受登记，挂载进入可用状态 -/
def sealMount (s : State) (tokGen : Nat) : State × Code :=
  if tokGen = s.gen then
    if s.mnt = .mounting then ({ s with mnt := .active }, .ok)
    else (s, .wrongPhase)
  else (s, .staleToken)

/-- 开始卸载：还在挂载或已经冻结时都可以，立刻吊销这一代 -/
def unmountBegin (s : State) (tokGen : Nat) : State × Code :=
  if tokGen = s.gen then
    if s.mnt = .mounting ∨ s.mnt = .active then ({ s with mnt := .unmounting }, .ok)
    else (s, .wrongPhase)
  else (s, .staleToken)

/-- 取一个租约：只有冻结中的挂载能取 -/
def acquireLease (s : State) (tokGen : Nat) : State × Code :=
  if tokGen = s.gen then
    if s.mnt = .active then ({ s with leases := s.leases + 1 }, .ok)
    else (s, .wrongPhase)
  else (s, .staleToken)

/-- 归还一个租约 -/
def releaseLease (s : State) : State × Code :=
  if s.leases = 0 then (s, .unknown)
  else ({ s with leases := s.leases - 1 }, .ok)

/-- 清理完成：租约归零才能释放 -/
def cleanupComplete (s : State) : State × Code :=
  if s.mnt = .unmounting then
    if s.leases = 0 then ({ s with mnt := .released }, .ok)
    else (s, .notDrained)
  else (s, .wrongPhase)

/-- 清理超时：进入隔离（资源保持隔离，直到收到清理应答） -/
def cleanupTimeout (s : State) : State × Code :=
  if s.mnt = .unmounting then ({ s with mnt := .quarantined }, .ok)
  else (s, .wrongPhase)

/-- 隔离之后收到清理应答：进入已释放，允许开始新的一代 -/
def receiveReceipt (s : State) : State × Code :=
  if s.mnt = .quarantined then ({ s with mnt := .released, cleanupReceipt := true }, .ok)
  else (s, .wrongPhase)

/-! ### 依赖图检查 -/

/-- 一个节点在给定顺序里的位置（不在顺序里时返回顺序长度） -/
def rankIn (order : List Nat) (x : Nat) : Nat := order.idxOf x

/-- 核对一条依赖 `(依赖方, 被依赖方)`：两端都在顺序里，被依赖的一方排在前面 -/
def edgeOk (order : List Nat) (e : Nat × Nat) : Bool :=
  order.contains e.1 && order.contains e.2 &&
    decide (rankIn order e.2 < rankIn order e.1)

/-- 依赖检查：调用方给出拓扑序，模块核对每条依赖 -/
def checkDependencies (edges : List (Nat × Nat)) (order : List Nat) : Code :=
  if edges.all (edgeOk order) then .ok else .cycle

/-- 一条或多条依赖边组成的路径 -/
inductive Path (edges : List (Nat × Nat)) : Nat → Nat → Prop
  | one {a b : Nat} : (a, b) ∈ edges → Path edges a b
  | step {a b c : Nat} : (a, b) ∈ edges → Path edges b c → Path edges a c

/-! ### 分发计划 -/

/-- 一次分发计划：监听者名单在计划时固定，逐个取用 -/
structure Plan where
  opened    : Bool := false
  listeners : List Nat := []
  cursor    : Nat := 0
  /-- 已取出但还没离开的监听者 -/
  active    : Option Nat := none
  deriving DecidableEq, Repr

/-- 建立分发计划（名单快照）；已有计划时被拒 -/
def planDispatch (p : Plan) (listeners : List Nat) : Plan × Code :=
  if p.opened then (p, .duplicate)
  else ({ opened := true, listeners := listeners, cursor := 0, active := none }, .ok)

/-- 取下一位监听者：返回 `some l` 表示取到，`none` 表示派发完了 -/
def nextListener (p : Plan) : Plan × Option Nat × Code :=
  if p.opened then
    match p.active with
    | some _ => (p, none, .wrongPhase)
    | none =>
      match p.listeners[p.cursor]? with
      | some l => ({ p with cursor := p.cursor + 1, active := some l }, some l, .ok)
      | none => (p, none, .ok)
  else (p, none, .wrongPhase)

/-- 离开监听者：只对当前已取出的那一位有效 -/
def leaveListener (p : Plan) (l : Nat) : Plan × Code :=
  match p.active with
  | none => (p, .unknown)
  | some cur => if cur = l then ({ p with active := none }, .ok) else (p, .unknown)

/-- 关闭计划：之后不再派发 -/
def closePlan (p : Plan) : Plan × Code :=
  if p.opened then ({ p with opened := false, active := none }, .ok)
  else (p, .stale)

/-! ### 安全性质 -/

/-- 冻结之后不再接受登记。 -/
theorem register_refused_after_seal (s : State) (tokGen : Nat) (h : s.mnt = .active) :
    (registerItem s tokGen).2 ≠ .ok := by
  unfold registerItem
  by_cases hg : tokGen = s.gen
  · have hm : s.mnt ≠ .mounting := by simp [h]
    simp [hg, hm]
  · simp [hg]

/-- 开始卸载之后不再接受登记。 -/
theorem register_refused_after_unmount (s : State) (tokGen : Nat)
    (h : s.mnt = .unmounting) : (registerItem s tokGen).2 ≠ .ok := by
  unfold registerItem
  by_cases hg : tokGen = s.gen
  · have hm : s.mnt ≠ .mounting := by simp [h]
    simp [hg, hm]
  · simp [hg]

/-- 只有冻结中的挂载能取到租约。 -/
theorem lease_needs_active (s : State) (tokGen : Nat)
    (h : (acquireLease s tokGen).2 = .ok) : s.mnt = .active := by
  unfold acquireLease at h
  by_cases hg : tokGen = s.gen
  · by_cases hp : s.mnt = .active
    · exact hp
    · simp [hg, hp] at h
  · simp [hg] at h

/-- `unmount_begin` 成功之后挂载处于卸载中。 -/
theorem unmount_begin_phase (s : State) (tokGen : Nat)
    (h : (unmountBegin s tokGen).2 = .ok) : (unmountBegin s tokGen).1.mnt = .unmounting := by
  unfold unmountBegin at h ⊢
  by_cases hg : tokGen = s.gen
  · by_cases hp : s.mnt = .mounting ∨ s.mnt = .active
    · simp [hg, hp]
    · simp [hg, hp] at h
  · simp [hg] at h

/-- `unmount_begin` 之后，旧代次取租约被拒。 -/
theorem lease_refused_after_unmount (s : State) (tokGen : Nat)
    (h : (unmountBegin s tokGen).2 = .ok) (tok' : Nat) :
    (acquireLease (unmountBegin s tokGen).1 tok').2 ≠ .ok := by
  intro hok
  have hact := lease_needs_active _ tok' hok
  rw [unmount_begin_phase s tokGen h] at hact
  exact absurd hact (by decide)

/-- 租约没归零不能释放。 -/
theorem cleanup_needs_zero_leases (s : State) (h : (cleanupComplete s).2 = .ok) :
    s.leases = 0 := by
  unfold cleanupComplete at h
  by_cases hp : s.mnt = .unmounting
  · by_cases hl : s.leases = 0
    · exact hl
    · simp [hp, hl] at h
  · simp [hp] at h

/-- `cleanupComplete` 成功之后挂载处于已释放。 -/
theorem cleanup_complete_phase (s : State) (h : (cleanupComplete s).2 = .ok) :
    (cleanupComplete s).1.mnt = .released := by
  unfold cleanupComplete at h ⊢
  by_cases hp : s.mnt = .unmounting
  · by_cases hl : s.leases = 0
    · simp [hp, hl]
    · simp [hp, hl] at h
  · simp [hp] at h

/-- 超时进隔离只从卸载中进入。 -/
theorem cleanup_timeout_phase (s : State) (h : (cleanupTimeout s).2 = .ok) :
    s.mnt = .unmounting := by
  unfold cleanupTimeout at h
  by_cases hp : s.mnt = .unmounting
  · exact hp
  · simp [hp] at h

/-- 超时进隔离只生效一次。 -/
theorem cleanup_timeout_once (s : State) (h : (cleanupTimeout s).2 = .ok) :
    (cleanupTimeout (cleanupTimeout s).1).2 ≠ .ok := by
  have hm : s.mnt = .unmounting := cleanup_timeout_phase s h
  have hres : (cleanupTimeout s).1 = { s with mnt := .quarantined } := by
    unfold cleanupTimeout
    simp [hm]
  rw [hres]
  unfold cleanupTimeout
  have hne : ¬ (MountState.quarantined = MountState.unmounting) := by decide
  simp [hne]

/-- 隔离中（没收到清理应答）拒绝新代次挂载。 -/
theorem quarantine_blocks_generation (s : State) (gen : Nat)
    (hq : s.mnt = .quarantined) (hr : s.cleanupReceipt = false) :
    (beginMount s gen).2 ≠ .ok := by
  unfold beginMount
  by_cases hi : s.inst = .running
  · by_cases hg : s.gen < gen
    · have hc : ¬ canBeginFrom s := by simp [canBeginFrom, hq, hr]
      simp [hi, hg, hc]
    · simp [hi, hg]
  · simp [hi]

/-- 挂载的代次每次都比上一次大。 -/
theorem begin_mount_generation (s : State) (gen : Nat) (h : (beginMount s gen).2 = .ok) :
    s.gen < gen := by
  unfold beginMount at h
  by_cases hi : s.inst = .running
  · by_cases hg : s.gen < gen
    · exact hg
    · simp [hi, hg] at h
  · simp [hi] at h

/-- 上一次挂载还没结束时，不能再开新的一代。 -/
theorem begin_mount_not_while_open (s : State) (gen : Nat)
    (h : s.mnt = .mounting ∨ s.mnt = .active ∨ s.mnt = .unmounting) :
    (beginMount s gen).2 ≠ .ok := by
  unfold beginMount
  by_cases hi : s.inst = .running
  · by_cases hg : s.gen < gen
    · have hc : ¬ canBeginFrom s := by
        rcases h with h | h | h <;> simp [canBeginFrom, h]
      simp [hi, hg, hc]
    · simp [hi, hg]
  · simp [hi]

/-- 收到清理应答之后挂载进入已释放，并且允许更大代次的新挂载。 -/
theorem receive_receipt_result (s : State) (h : (receiveReceipt s).2 = .ok) :
    (receiveReceipt s).1 = { s with mnt := .released, cleanupReceipt := true } := by
  unfold receiveReceipt at h ⊢
  by_cases hp : s.mnt = .quarantined
  · simp [hp]
  · simp [hp] at h

theorem receipt_allows_new_generation (s : State) (gen : Nat)
    (h : (receiveReceipt s).2 = .ok) (hi : s.inst = .running) (hg : s.gen < gen) :
    (beginMount (receiveReceipt s).1 gen).2 = .ok := by
  rw [receive_receipt_result s h]
  unfold beginMount
  have hc : canBeginFrom { s with mnt := .released, cleanupReceipt := true } := by
    simp [canBeginFrom]
  simp [hi, hg, hc]

/-! 依赖图 -/

/-- 通过依赖检查的每条边，被依赖的一方在顺序里排在前面。 -/
theorem edge_rank_lt (order : List Nat) (edges : List (Nat × Nat))
    (h : edges.all (edgeOk order) = true) {a b : Nat} (hm : (a, b) ∈ edges) :
    rankIn order b < rankIn order a := by
  induction edges with
  | nil => simp at hm
  | cons e rest ih =>
    rw [List.all_cons, Bool.and_eq_true] at h
    rcases List.mem_cons.mp hm with heq | hrest
    · subst heq
      have h1 := h.1
      simp only [edgeOk, Bool.and_eq_true, decide_eq_true_eq] at h1
      exact h1.2
    · exact ih h.2 hrest

/-- 沿路径每走一步，位置（秩）严格变小。 -/
theorem path_rank_lt (order : List Nat) (edges : List (Nat × Nat))
    (h : edges.all (edgeOk order) = true) {a b : Nat} (hp : Path edges a b) :
    rankIn order b < rankIn order a := by
  induction hp with
  | one hm => exact edge_rank_lt order edges h hm
  | step hm _ ih =>
    have h1 := edge_rank_lt order edges h hm
    omega

/-- 依赖检查通过的边集没有环：没有从某个节点回到它自己的路径。 -/
theorem checkDependencies_acyclic (edges : List (Nat × Nat)) (order : List Nat)
    (h : checkDependencies edges order = .ok) : ∀ a, ¬ Path edges a a := by
  intro a hp
  unfold checkDependencies at h
  by_cases hall : edges.all (edgeOk order) = true
  · simp only [hall, ite_true] at h
    have hlt := path_rank_lt order edges hall hp
    omega
  · simp [hall] at h

/-! 分发计划 -/

/-- 计划没打开时 `nextListener` 直接返回 wrongPhase。 -/
theorem next_listener_closed (p : Plan) (hp : p.opened = false) :
    nextListener p = (p, none, .wrongPhase) := by
  unfold nextListener
  simp [hp]

/-- 已经取出一位监听者、还没离开时，`nextListener` 返回 wrongPhase。 -/
theorem next_listener_active (p : Plan) (x : Nat) (ha : p.active = some x) :
    nextListener p = (p, none, .wrongPhase) := by
  unfold nextListener
  by_cases ho : p.opened = true
  · simp [ho, ha]
  · have hcl : p.opened = false := by cases hv : p.opened <;> simp_all
    simp [hcl]

/-- 取到下一位监听者时的结果。 -/
theorem next_listener_take (p : Plan) (x : Nat) (hg : p.listeners[p.cursor]? = some x)
    (ho : p.opened = true) (ha : p.active = none) :
    nextListener p
      = ({ p with cursor := p.cursor + 1, active := some x }, some x, .ok) := by
  unfold nextListener
  simp [ho, ha, hg]

/-- 名单已经走完时的结果。 -/
theorem next_listener_done (p : Plan) (hg : p.listeners[p.cursor]? = none)
    (ho : p.opened = true) (ha : p.active = none) :
    nextListener p = (p, none, .ok) := by
  unfold nextListener
  simp [ho, ha, hg]

/-- 计划关闭之后不再派发。 -/
theorem next_listener_not_ok_of_closed (p : Plan) (hp : p.opened = false) :
    (nextListener p).2.2 ≠ .ok := by
  rw [next_listener_closed p hp]
  simp

/-- 已经取出一位监听者、还没离开时，不再取第二位。 -/
theorem next_listener_not_ok_of_active (p : Plan) (l : Nat) (ha : p.active = some l) :
    (nextListener p).2.2 ≠ .ok := by
  rw [next_listener_active p l ha]
  simp

/-- 取到一位监听者时，它就是当前记录下的那一位。 -/
theorem next_listener_takes (p : Plan) (l : Nat) (h : (nextListener p).2.1 = some l) :
    (nextListener p).1.active = some l := by
  by_cases ho : p.opened = true
  · cases ha : p.active with
    | some x =>
      rw [next_listener_active p x ha] at h
      simp at h
    | none =>
      cases hg : p.listeners[p.cursor]? with
      | none =>
        rw [next_listener_done p hg ho ha] at h
        simp at h
      | some x =>
        rw [next_listener_take p x hg ho ha] at h
        simp at h
        rw [next_listener_take p x hg ho ha, h]
  · have hcl : p.opened = false := by cases hv : p.opened <;> simp_all
    rw [next_listener_closed p hcl] at h
    simp at h

/-- 取到一位监听者之后，在离开它之前不能取下一位。 -/
theorem next_listener_once (p : Plan) (l : Nat) (h : (nextListener p).2.1 = some l) :
    (nextListener (nextListener p).1).2.2 ≠ .ok := by
  exact next_listener_not_ok_of_active _ l (next_listener_takes p l h)

/-- 计划时固定的名单在后续取用与离开中不变。 -/
theorem plan_listeners_fixed (p : Plan) (l : Nat) :
    (nextListener p).1.listeners = p.listeners ∧
      (leaveListener p l).1.listeners = p.listeners := by
  constructor
  · by_cases ho : p.opened = true
    · cases ha : p.active with
      | some x =>
        rw [next_listener_active p x ha]
      | none =>
        cases hg : p.listeners[p.cursor]? with
        | some x =>
          rw [next_listener_take p x hg ho ha]
        | none =>
          rw [next_listener_done p hg ho ha]
    · have hcl : p.opened = false := by cases hv : p.opened <;> simp_all
      rw [next_listener_closed p hcl]
  · unfold leaveListener
    cases p.active with
    | none => rfl
    | some cur =>
      by_cases heq : cur = l <;> simp [heq]

/-- 离开的监听者必须是当前已取出的那一位。 -/
theorem leave_only_active (p : Plan) (l : Nat) (h : (leaveListener p l).2 = .ok) :
    p.active = some l := by
  unfold leaveListener at h
  cases hvar : p.active with
  | none => simp [hvar] at h
  | some cur =>
    by_cases heq : cur = l
    · simp [heq]
    · simp [hvar, heq] at h

/-- 计划关闭之后不再派发。 -/
theorem closed_plan_no_dispatch (p : Plan) (h : (closePlan p).2 = .ok) :
    (nextListener (closePlan p).1).2.2 ≠ .ok := by
  have hclosed : (closePlan p).1.opened = false := by
    unfold closePlan at h ⊢
    by_cases ho : p.opened = true
    · simp [ho]
    · have hcl : p.opened = false := by cases hv : p.opened <;> simp_all
      simp [hcl] at h
  exact next_listener_not_ok_of_closed _ hclosed

/-- 计划已打开时不能重复建立。 -/
theorem plan_dispatch_once (p : Plan) (listeners : List Nat) (h : p.opened = true) :
    (planDispatch p listeners).2 ≠ .ok := by
  unfold planDispatch
  simp [h]

end AgentxxVerify.M5
