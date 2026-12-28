/-
模块记录表操作：M3 / M4 / M5 / M6 的表级操作（登记 / 加载 / 关注走 `Table.insert`，
回收走 `Table.forgetIf`），以及每个模块的记录级不变式。

每个模块的证明：

- `*_ok_size_le`：登记成功后记录数不超过容量；
- `*_ok_keys_unique`：登记成功后键不重复；
- `*_ok_records_inv`：登记成功后每条记录满足记录级不变式；
- `forget_*`：回收只在记录满足条件时删掉它，删除只删一条、别的键不受影响；
- `*_recordOk`：每个单记录操作都保持记录级不变式（配合 `Table.step_records_inv`）。
-/
import AgentxxVerify.Table
import AgentxxVerify.M3Task
import AgentxxVerify.M4Event
import AgentxxVerify.M5Extension
import AgentxxVerify.M6Subscriber

namespace AgentxxVerify.M3Table

/-- 单记录不变式：已回收的任务一定在终态 -/
def RecordOk (s : M3.State) : Prop := s.pruned = true → s.st.isTerminal = true

theorem recordOk_init : RecordOk M3.State.init := by
  intro h
  simp [M3.State.init] at h

/-- 提交任务：表里没有这个键时登记一条初始记录 -/
def submit (t : Table M3.State) (id : Nat) : Table M3.State × Code :=
  Table.insert t id M3.State.init

theorem submit_ok_size_le (t : Table M3.State) (id : Nat) (hcap : t.size ≤ t.cap)
    (h : (submit t id).2 = .ok) :
    (submit t id).1.size ≤ (submit t id).1.cap :=
  Table.size_le_cap_of_insert_ok t id M3.State.init hcap h

theorem submit_ok_keys_unique (t : Table M3.State) (id : Nat) (hu : t.KeysUnique)
    (h : (submit t id).2 = .ok) : (submit t id).1.KeysUnique :=
  Table.keys_unique_of_insert_ok t id M3.State.init hu h

theorem submit_ok_records_inv (t : Table M3.State) (id : Nat)
    (hinv : t.RecordsInv RecordOk) (h : (submit t id).2 = .ok) :
    (submit t id).1.RecordsInv RecordOk :=
  Table.records_inv_of_insert_ok t id M3.State.init RecordOk hinv recordOk_init h

/-- 回收任务：只有已回收标记的任务从表里删掉 -/
def forget (t : Table M3.State) (id : Nat) : Table M3.State × Bool :=
  Table.forgetIf t id (fun s => s.pruned)

theorem forget_true (t : Table M3.State) (id : Nat) (h : (forget t id).2 = true) :
    ∃ s, t.get id = some s ∧ s.pruned = true ∧ (forget t id).1 = t.del id :=
  Table.forgetIf_true t id (fun s => s.pruned) h

theorem forget_false_keeps (t : Table M3.State) (id : Nat)
    (h : (forget t id).2 = false) : (forget t id).1 = t :=
  Table.forgetIf_false_keeps t id (fun s => s.pruned) h

theorem forget_dels_self (t : Table M3.State) (id : Nat) (h : (forget t id).2 = true) :
    (forget t id).1.get id = none :=
  Table.forgetIf_dels_self t id (fun s => s.pruned) h

theorem forget_size_le (t : Table M3.State) (id : Nat) :
    (forget t id).1.size ≤ t.size :=
  Table.forgetIf_size_le t id (fun s => s.pruned)

theorem forget_keeps_other (t : Table M3.State) (id j : Nat) (h : j ≠ id) :
    (forget t id).1.get j = t.get j :=
  Table.forgetIf_keeps_other t id j (fun s => s.pruned) h

theorem admit_recordOk (s : M3.State) (h : RecordOk s) : RecordOk (M3.admit s).1 := by
  by_cases hg : s.st = .submitted
  · have hres : (M3.admit s).1 = { s with st := .queued } := by simp [M3.admit, hg]
    rw [hres]
    intro hp
    have ht : s.st.isTerminal = true := h hp
    rw [hg] at ht
    simp [M3.TaskState.isTerminal] at ht
  · have hres : (M3.admit s).1 = s := by simp [M3.admit, hg]
    rw [hres]
    exact h

theorem start_recordOk (s : M3.State) (h : RecordOk s) : RecordOk (M3.start s).1 := by
  by_cases hg : s.st = .queued
  · have hres : (M3.start s).1 = { s with st := .running } := by simp [M3.start, hg]
    rw [hres]
    intro hp
    have ht : s.st.isTerminal = true := h hp
    rw [hg] at ht
    simp [M3.TaskState.isTerminal] at ht
  · have hres : (M3.start s).1 = s := by simp [M3.start, hg]
    rw [hres]
    exact h

theorem finish_recordOk (s : M3.State) (ok : Bool) (h : RecordOk s) :
    RecordOk (M3.finish s ok).1 := by
  by_cases hc : s.st = .running ∨ s.st = .queued
  · have hres : (M3.finish s ok).1
        = { s with st := (if ok then .finished else .failed) } := by
      unfold M3.finish
      rcases hc with hc | hc <;> simp [hc]
    rw [hres]
    intro _
    cases ok <;> simp [M3.TaskState.isTerminal]
  · have h1 : s.st ≠ .running := fun hh => hc (Or.inl hh)
    have h2 : s.st ≠ .queued := fun hh => hc (Or.inr hh)
    have hres : (M3.finish s ok).1 = s := by simp [M3.finish, h1, h2]
    rw [hres]
    exact h

theorem cancel_recordOk (s : M3.State) (h : RecordOk s) : RecordOk (M3.cancel s).1 := by
  by_cases ht : s.st.isTerminal = true
  · have hres : (M3.cancel s).1 = s := by simp [M3.cancel, ht]
    rw [hres]
    exact h
  · have hres : (M3.cancel s).1 = { s with st := .canceled } := by simp [M3.cancel, ht]
    rw [hres]
    intro hp
    exact absurd (h hp) ht

theorem registerWaiter_recordOk (s : M3.State) (h : RecordOk s) :
    RecordOk (M3.registerWaiter s).1 := by
  intro hp
  exact h hp

theorem deliver_recordOk (s : M3.State) (h : RecordOk s) : RecordOk (M3.deliver s).1 := by
  by_cases ht : s.st.isTerminal = true
  · by_cases hd : s.delivery = .none
    · have hres : (M3.deliver s).1 = { s with delivery := .delivered } := by
        simp [M3.deliver, ht, hd]
      rw [hres]
      intro hp
      exact h hp
    · have hres : (M3.deliver s).1 = s := by simp [M3.deliver, ht, hd]
      rw [hres]
      exact h
  · have hres : (M3.deliver s).1 = s := by simp [M3.deliver, ht]
    rw [hres]
    exact h

theorem claimResult_recordOk (s : M3.State) (h : RecordOk s) :
    RecordOk (M3.claimResult s).1 := by
  by_cases hf : s.st = .finished
  · by_cases hc : s.claimed = true
    · have hres : (M3.claimResult s).1 = s := by simp [M3.claimResult, hf, hc]
      rw [hres]
      exact h
    · have hres : (M3.claimResult s).1 = { s with claimed := true } := by
        simp [M3.claimResult, hf, hc]
      rw [hres]
      intro hp
      exact h hp
  · have hres : (M3.claimResult s).1 = s := by simp [M3.claimResult, hf]
    rw [hres]
    exact h

theorem prune_recordOk (s : M3.State) (h : RecordOk s) : RecordOk (M3.prune s).1 := by
  by_cases ht : s.st.isTerminal = true
  · by_cases hp : s.pruned = true
    · have hres : (M3.prune s).1 = s := by simp [M3.prune, ht, hp]
      rw [hres]
      exact h
    · have hres : (M3.prune s).1 = { s with pruned := true } := by
        simp [M3.prune, ht, hp]
      rw [hres]
      intro _
      exact ht
  · have hres : (M3.prune s).1 = s := by simp [M3.prune, ht]
    rw [hres]
    exact h

/-! ### 表级可达不变量 -/

/-- 表级可达：从空表开始，经提交（登记）、单记录转移与回收到达的表。
单记录转移写成任意保持记录不变式的函数（各个 `*_recordOk` 引理给出这一步）。 -/
inductive Reachable : Table M3.State → Prop
  | empty (cap : Nat) : Reachable (Table.empty cap)
  | submit (t : Table M3.State) (id : Nat) : Reachable t → Reachable (submit t id).1
  | step (t : Table M3.State) (id : Nat) (f : M3.State → M3.State × Code)
      (hf : ∀ s, RecordOk s → RecordOk (f s).1) :
      Reachable t → Reachable (Table.step t id f).1
  | forget (t : Table M3.State) (id : Nat) : Reachable t → Reachable (forget t id).1

/-- 可达的表不超容量、键不重复、每条记录满足记录不变式 -/
theorem reachable_inv (t : Table M3.State) (h : Reachable t) :
    t.size ≤ t.cap ∧ t.KeysUnique ∧ t.RecordsInv RecordOk := by
  induction h with
  | empty cap =>
    refine ⟨?_, ?_, ?_⟩
    · simp [Table.empty, Table.size]
    · unfold Table.KeysUnique Table.keys Table.empty
      simp
    · intro p hp
      simp [Table.empty] at hp
  | submit t id _ ih =>
    exact Table.insert_keeps t id M3.State.init RecordOk ih.1 ih.2.1 ih.2.2 recordOk_init
  | step t id f hf _ ih =>
    exact Table.step_keeps t id f RecordOk ih.1 ih.2.1 ih.2.2 hf
  | forget t id _ ih =>
    exact Table.forgetIf_keeps t id (fun s => s.pruned) RecordOk ih.1 ih.2.1 ih.2.2

end AgentxxVerify.M3Table

namespace AgentxxVerify.M4Table

open AgentxxVerify

/-- 单记录不变式：表里的记录都是登记过的事件 -/
def RecordOk (s : M4.State) : Prop := s.defined = true

/-- 登记事件：表里没有这个键时登记一条新记录 -/
def define (t : Table M4.State) (key owner mask : Nat) : Table M4.State × Code :=
  Table.insert t key (M4.define M4.State.init owner mask).1

theorem define_init_recordOk (owner mask : Nat) :
    RecordOk (M4.define M4.State.init owner mask).1 := by
  simp [RecordOk, M4.define, M4.State.init]

theorem define_ok_size_le (t : Table M4.State) (key owner mask : Nat)
    (hcap : t.size ≤ t.cap) (h : (define t key owner mask).2 = .ok) :
    (define t key owner mask).1.size ≤ (define t key owner mask).1.cap :=
  Table.size_le_cap_of_insert_ok t key _ hcap h

theorem define_ok_keys_unique (t : Table M4.State) (key owner mask : Nat)
    (hu : t.KeysUnique) (h : (define t key owner mask).2 = .ok) :
    (define t key owner mask).1.KeysUnique :=
  Table.keys_unique_of_insert_ok t key _ hu h

theorem define_ok_records_inv (t : Table M4.State) (key owner mask : Nat)
    (hinv : t.RecordsInv RecordOk) (h : (define t key owner mask).2 = .ok) :
    (define t key owner mask).1.RecordsInv RecordOk :=
  Table.records_inv_of_insert_ok t key _ RecordOk hinv (define_init_recordOk owner mask) h

/-- 回收事件：只有已移除的事件从表里删掉 -/
def forget (t : Table M4.State) (key : Nat) : Table M4.State × Bool :=
  Table.forgetIf t key (fun s => s.ev == M4.EvState.removed)

theorem forget_true (t : Table M4.State) (key : Nat) (h : (forget t key).2 = true) :
    ∃ s, t.get key = some s ∧ (s.ev == M4.EvState.removed) = true ∧
      (forget t key).1 = t.del key :=
  Table.forgetIf_true t key (fun s => s.ev == M4.EvState.removed) h

theorem forget_false_keeps (t : Table M4.State) (key : Nat)
    (h : (forget t key).2 = false) : (forget t key).1 = t :=
  Table.forgetIf_false_keeps t key (fun s => s.ev == M4.EvState.removed) h

theorem forget_dels_self (t : Table M4.State) (key : Nat)
    (h : (forget t key).2 = true) : (forget t key).1.get key = none :=
  Table.forgetIf_dels_self t key (fun s => s.ev == M4.EvState.removed) h

theorem forget_size_le (t : Table M4.State) (key : Nat) :
    (forget t key).1.size ≤ t.size :=
  Table.forgetIf_size_le t key (fun s => s.ev == M4.EvState.removed)

theorem forget_keeps_other (t : Table M4.State) (key j : Nat) (h : j ≠ key) :
    (forget t key).1.get j = t.get j :=
  Table.forgetIf_keeps_other t key j (fun s => s.ev == M4.EvState.removed) h

theorem publish_recordOk (s : M4.State) (who : Nat) (h : RecordOk s) :
    RecordOk (M4.publish s who).1 := by
  unfold RecordOk at h ⊢
  unfold M4.publish
  simp only [h, Bool.not_true, Bool.false_eq_true, ite_false]
  split
  · simp_all
  · split <;> simp_all

theorem endEvent_recordOk (s : M4.State) (who : Nat) (h : RecordOk s) :
    RecordOk (M4.endEvent s who).1 := by
  unfold RecordOk at h ⊢
  unfold M4.endEvent
  simp only [h, Bool.not_true, Bool.false_eq_true, ite_false]
  split
  · simp_all
  · split <;> simp_all

theorem remove_recordOk (s : M4.State) (who : Nat) (h : RecordOk s) :
    RecordOk (M4.remove s who).1 := by
  unfold RecordOk at h ⊢
  unfold M4.remove
  simp only [h, Bool.not_true, Bool.false_eq_true, ite_false]
  split
  · simp_all
  · split <;> simp_all

theorem watch_recordOk (s : M4.State) (h : RecordOk s) : RecordOk (M4.watch s).1 := by
  unfold RecordOk at h ⊢
  unfold M4.watch
  simp only [h, Bool.not_true, Bool.false_eq_true, ite_false]
  split <;> simp_all

theorem fulfill_recordOk (s : M4.State) (h : RecordOk s) : RecordOk (M4.fulfill s).1 := by
  unfold RecordOk at h ⊢
  unfold M4.fulfill
  split <;> simp_all

theorem expire_recordOk (s : M4.State) (h : RecordOk s) : RecordOk (M4.expire s).1 := by
  unfold RecordOk at h ⊢
  unfold M4.expire
  split <;> simp_all

theorem cancelWait_recordOk (s : M4.State) (h : RecordOk s) :
    RecordOk (M4.cancelWait s).1 := by
  unfold RecordOk at h ⊢
  unfold M4.cancelWait
  split <;> simp_all

theorem armTimer_recordOk (s : M4.State) (h : RecordOk s) :
    RecordOk (M4.armTimer s).1 := by
  unfold RecordOk at h ⊢
  exact h

theorem fireTimer_recordOk (s : M4.State) (h : RecordOk s) :
    RecordOk (M4.fireTimer s).1 := by
  unfold RecordOk at h ⊢
  unfold M4.fireTimer
  split <;> simp_all

theorem cancelTimer_recordOk (s : M4.State) (h : RecordOk s) :
    RecordOk (M4.cancelTimer s).1 := by
  unfold RecordOk at h ⊢
  exact h

/-! ### 表级可达不变量 -/

/-- 表级可达：从空表开始，经事件登记、单记录转移与回收到达的表。 -/
inductive Reachable : Table M4.State → Prop
  | empty (cap : Nat) : Reachable (Table.empty cap)
  | define (t : Table M4.State) (key owner mask : Nat) :
      Reachable t → Reachable (define t key owner mask).1
  | step (t : Table M4.State) (key : Nat) (f : M4.State → M4.State × Code)
      (hf : ∀ s, RecordOk s → RecordOk (f s).1) :
      Reachable t → Reachable (Table.step t key f).1
  | forget (t : Table M4.State) (key : Nat) : Reachable t → Reachable (forget t key).1

/-- 可达的表不超容量、键不重复、每条记录满足记录不变式 -/
theorem reachable_inv (t : Table M4.State) (h : Reachable t) :
    t.size ≤ t.cap ∧ t.KeysUnique ∧ t.RecordsInv RecordOk := by
  induction h with
  | empty cap =>
    refine ⟨?_, ?_, ?_⟩
    · simp [Table.empty, Table.size]
    · unfold Table.KeysUnique Table.keys Table.empty
      simp
    · intro p hp
      simp [Table.empty] at hp
  | define t key owner mask _ ih =>
    exact Table.insert_keeps t key (M4.define M4.State.init owner mask).1 RecordOk
      ih.1 ih.2.1 ih.2.2 (define_init_recordOk owner mask)
  | step t key f hf _ ih =>
    exact Table.step_keeps t key f RecordOk ih.1 ih.2.1 ih.2.2 hf
  | forget t key _ ih =>
    exact Table.forgetIf_keeps t key (fun s => s.ev == M4.EvState.removed) RecordOk
      ih.1 ih.2.1 ih.2.2

end AgentxxVerify.M4Table

namespace AgentxxVerify.M5Table

open AgentxxVerify

/-- 单记录不变式：停止或销毁的实例没有打开的挂载 -/
def RecordOk (s : M5.State) : Prop :=
  (s.inst = .stopped ∨ s.inst = .destroyed) → (s.mnt = .idle ∨ s.mnt = .released)

/-- 加载实例：表里没有这个键时登记一条新记录 -/
def load (t : Table M5.State) (id : Nat) : Table M5.State × Code :=
  Table.insert t id (M5.loadInstance ({} : M5.State)).1

theorem load_init_recordOk : RecordOk (M5.loadInstance ({} : M5.State)).1 := by
  unfold RecordOk
  simp [M5.loadInstance]

theorem load_ok_size_le (t : Table M5.State) (id : Nat) (hcap : t.size ≤ t.cap)
    (h : (load t id).2 = .ok) : (load t id).1.size ≤ (load t id).1.cap :=
  Table.size_le_cap_of_insert_ok t id _ hcap h

theorem load_ok_keys_unique (t : Table M5.State) (id : Nat) (hu : t.KeysUnique)
    (h : (load t id).2 = .ok) : (load t id).1.KeysUnique :=
  Table.keys_unique_of_insert_ok t id _ hu h

theorem load_ok_records_inv (t : Table M5.State) (id : Nat)
    (hinv : t.RecordsInv RecordOk) (h : (load t id).2 = .ok) :
    (load t id).1.RecordsInv RecordOk :=
  Table.records_inv_of_insert_ok t id _ RecordOk hinv load_init_recordOk h

/-- 回收实例：只有已销毁的实例从表里删掉 -/
def forget (t : Table M5.State) (id : Nat) : Table M5.State × Bool :=
  Table.forgetIf t id (fun s => s.inst == M5.InstState.destroyed)

theorem forget_true (t : Table M5.State) (id : Nat) (h : (forget t id).2 = true) :
    ∃ s, t.get id = some s ∧ (s.inst == M5.InstState.destroyed) = true ∧
      (forget t id).1 = t.del id :=
  Table.forgetIf_true t id (fun s => s.inst == M5.InstState.destroyed) h

theorem forget_false_keeps (t : Table M5.State) (id : Nat)
    (h : (forget t id).2 = false) : (forget t id).1 = t :=
  Table.forgetIf_false_keeps t id (fun s => s.inst == M5.InstState.destroyed) h

theorem forget_dels_self (t : Table M5.State) (id : Nat) (h : (forget t id).2 = true) :
    (forget t id).1.get id = none :=
  Table.forgetIf_dels_self t id (fun s => s.inst == M5.InstState.destroyed) h

theorem forget_size_le (t : Table M5.State) (id : Nat) :
    (forget t id).1.size ≤ t.size :=
  Table.forgetIf_size_le t id (fun s => s.inst == M5.InstState.destroyed)

theorem forget_keeps_other (t : Table M5.State) (id j : Nat) (h : j ≠ id) :
    (forget t id).1.get j = t.get j :=
  Table.forgetIf_keeps_other t id j (fun s => s.inst == M5.InstState.destroyed) h

theorem loadInstance_recordOk (s : M5.State) (h : RecordOk s) :
    RecordOk (M5.loadInstance s).1 := by
  unfold RecordOk at h ⊢
  unfold M5.loadInstance
  split <;> simp_all

theorem stopInstance_recordOk (s : M5.State) (h : RecordOk s) :
    RecordOk (M5.stopInstance s).1 := by
  unfold RecordOk at h ⊢
  by_cases hi : s.inst = .running
  · by_cases hm : s.mnt = .idle ∨ s.mnt = .released
    · have hres : (M5.stopInstance s).1 = { s with inst := .stopped } := by
        simp [M5.stopInstance, hi, hm]
      rw [hres]
      intro _
      exact hm
    · have hres : (M5.stopInstance s).1 = s := by
        simp [M5.stopInstance, hi, hm]
      rw [hres]
      exact h
  · have hres : (M5.stopInstance s).1 = s := by simp [M5.stopInstance, hi]
    rw [hres]
    exact h

theorem destroyInstance_recordOk (s : M5.State) (h : RecordOk s) :
    RecordOk (M5.destroyInstance s).1 := by
  unfold RecordOk at h ⊢
  by_cases hi : s.inst = .stopped
  · have hres : (M5.destroyInstance s).1 = { s with inst := .destroyed } := by
      simp [M5.destroyInstance, hi]
    rw [hres]
    intro _
    exact h (Or.inl hi)
  · have hres : (M5.destroyInstance s).1 = s := by simp [M5.destroyInstance, hi]
    rw [hres]
    exact h

theorem beginMount_recordOk (s : M5.State) (gen : Nat) (h : RecordOk s) :
    RecordOk (M5.beginMount s gen).1 := by
  unfold RecordOk at h ⊢
  by_cases hi : s.inst = .running
  · by_cases hg : s.gen < gen
    · by_cases hc : M5.canBeginFrom s
      · have hres : (M5.beginMount s gen).1
            = { s with mnt := .mounting, gen := gen, regs := 0, cleanupReceipt := false } := by
          simp [M5.beginMount, hi, hg, hc]
        rw [hres]
        intro hst
        rw [hi] at hst
        simp at hst
      · have hres : (M5.beginMount s gen).1 = s := by
          simp [M5.beginMount, hi, hg, hc]
        rw [hres]
        exact h
    · have hres : (M5.beginMount s gen).1 = s := by simp [M5.beginMount, hi, hg]
      rw [hres]
      exact h
  · have hres : (M5.beginMount s gen).1 = s := by simp [M5.beginMount, hi]
    rw [hres]
    exact h

theorem registerItem_recordOk (s : M5.State) (tokGen : Nat) (h : RecordOk s) :
    RecordOk (M5.registerItem s tokGen).1 := by
  unfold RecordOk at h ⊢
  by_cases htok : tokGen = s.gen
  · by_cases hm : s.mnt = .mounting
    · have hres : (M5.registerItem s tokGen).1 = { s with regs := s.regs + 1 } := by
        simp [M5.registerItem, htok, hm]
      rw [hres]
      exact h
    · have hres : (M5.registerItem s tokGen).1 = s := by
        simp [M5.registerItem, htok, hm]
      rw [hres]
      exact h
  · have hres : (M5.registerItem s tokGen).1 = s := by simp [M5.registerItem, htok]
    rw [hres]
    exact h

theorem sealMount_recordOk (s : M5.State) (tokGen : Nat) (h : RecordOk s) :
    RecordOk (M5.sealMount s tokGen).1 := by
  unfold RecordOk at h ⊢
  by_cases htok : tokGen = s.gen
  · by_cases hm : s.mnt = .mounting
    · have hres : (M5.sealMount s tokGen).1 = { s with mnt := .active } := by
        simp [M5.sealMount, htok, hm]
      rw [hres]
      intro hst
      have hmn := h hst
      rw [hm] at hmn
      simp at hmn
    · have hres : (M5.sealMount s tokGen).1 = s := by
        simp [M5.sealMount, htok, hm]
      rw [hres]
      exact h
  · have hres : (M5.sealMount s tokGen).1 = s := by simp [M5.sealMount, htok]
    rw [hres]
    exact h

theorem unmountBegin_recordOk (s : M5.State) (tokGen : Nat) (h : RecordOk s) :
    RecordOk (M5.unmountBegin s tokGen).1 := by
  unfold RecordOk at h ⊢
  by_cases htok : tokGen = s.gen
  · by_cases hm : s.mnt = .mounting ∨ s.mnt = .active
    · have hres : (M5.unmountBegin s tokGen).1 = { s with mnt := .unmounting } := by
        simp [M5.unmountBegin, htok, hm]
      rw [hres]
      intro hst
      have hmn := h hst
      rcases hm with hm | hm <;> rw [hm] at hmn <;> simp at hmn
    · have hres : (M5.unmountBegin s tokGen).1 = s := by
        simp [M5.unmountBegin, htok, hm]
      rw [hres]
      exact h
  · have hres : (M5.unmountBegin s tokGen).1 = s := by simp [M5.unmountBegin, htok]
    rw [hres]
    exact h

theorem acquireLease_recordOk (s : M5.State) (tokGen : Nat) (h : RecordOk s) :
    RecordOk (M5.acquireLease s tokGen).1 := by
  unfold RecordOk at h ⊢
  by_cases htok : tokGen = s.gen
  · by_cases hm : s.mnt = .active
    · have hres : (M5.acquireLease s tokGen).1 = { s with leases := s.leases + 1 } := by
        simp [M5.acquireLease, htok, hm]
      rw [hres]
      intro hst
      have hmn := h hst
      rw [hm] at hmn
      simp at hmn
    · have hres : (M5.acquireLease s tokGen).1 = s := by
        simp [M5.acquireLease, htok, hm]
      rw [hres]
      exact h
  · have hres : (M5.acquireLease s tokGen).1 = s := by simp [M5.acquireLease, htok]
    rw [hres]
    exact h

theorem releaseLease_recordOk (s : M5.State) (h : RecordOk s) :
    RecordOk (M5.releaseLease s).1 := by
  unfold RecordOk at h ⊢
  by_cases hl : s.leases = 0
  · have hres : (M5.releaseLease s).1 = s := by simp [M5.releaseLease, hl]
    rw [hres]
    exact h
  · have hres : (M5.releaseLease s).1 = { s with leases := s.leases - 1 } := by
      simp [M5.releaseLease, hl]
    rw [hres]
    exact h

theorem cleanupComplete_recordOk (s : M5.State) (h : RecordOk s) :
    RecordOk (M5.cleanupComplete s).1 := by
  unfold RecordOk at h ⊢
  by_cases hm : s.mnt = .unmounting
  · by_cases hl : s.leases = 0
    · have hres : (M5.cleanupComplete s).1 = { s with mnt := .released } := by
        simp [M5.cleanupComplete, hm, hl]
      rw [hres]
      intro hst
      have hmn := h hst
      rw [hm] at hmn
      simp at hmn
    · have hres : (M5.cleanupComplete s).1 = s := by simp [M5.cleanupComplete, hm, hl]
      rw [hres]
      exact h
  · have hres : (M5.cleanupComplete s).1 = s := by simp [M5.cleanupComplete, hm]
    rw [hres]
    exact h

theorem cleanupTimeout_recordOk (s : M5.State) (h : RecordOk s) :
    RecordOk (M5.cleanupTimeout s).1 := by
  unfold RecordOk at h ⊢
  by_cases hm : s.mnt = .unmounting
  · have hres : (M5.cleanupTimeout s).1 = { s with mnt := .quarantined } := by
      simp [M5.cleanupTimeout, hm]
    rw [hres]
    intro hst
    have hmn := h hst
    rw [hm] at hmn
    simp at hmn
  · have hres : (M5.cleanupTimeout s).1 = s := by simp [M5.cleanupTimeout, hm]
    rw [hres]
    exact h

theorem receiveReceipt_recordOk (s : M5.State) (h : RecordOk s) :
    RecordOk (M5.receiveReceipt s).1 := by
  unfold RecordOk at h ⊢
  by_cases hm : s.mnt = .quarantined
  · have hres : (M5.receiveReceipt s).1 = { s with mnt := .released, cleanupReceipt := true } := by
      simp [M5.receiveReceipt, hm]
    rw [hres]
    intro _
    exact Or.inr rfl
  · have hres : (M5.receiveReceipt s).1 = s := by simp [M5.receiveReceipt, hm]
    rw [hres]
    exact h

/-! ### 表级可达不变量 -/

/-- 表级可达：从空表开始，经实例加载、单记录转移与回收到达的表。 -/
inductive Reachable : Table M5.State → Prop
  | empty (cap : Nat) : Reachable (Table.empty cap)
  | load (t : Table M5.State) (id : Nat) : Reachable t → Reachable (load t id).1
  | step (t : Table M5.State) (id : Nat) (f : M5.State → M5.State × Code)
      (hf : ∀ s, RecordOk s → RecordOk (f s).1) :
      Reachable t → Reachable (Table.step t id f).1
  | forget (t : Table M5.State) (id : Nat) : Reachable t → Reachable (forget t id).1

/-- 可达的表不超容量、键不重复、每条记录满足记录不变式 -/
theorem reachable_inv (t : Table M5.State) (h : Reachable t) :
    t.size ≤ t.cap ∧ t.KeysUnique ∧ t.RecordsInv RecordOk := by
  induction h with
  | empty cap =>
    refine ⟨?_, ?_, ?_⟩
    · simp [Table.empty, Table.size]
    · unfold Table.KeysUnique Table.keys Table.empty
      simp
    · intro p hp
      simp [Table.empty] at hp
  | load t id _ ih =>
    exact Table.insert_keeps t id _ RecordOk ih.1 ih.2.1 ih.2.2 load_init_recordOk
  | step t id f hf _ ih =>
    exact Table.step_keeps t id f RecordOk ih.1 ih.2.1 ih.2.2 hf
  | forget t id _ ih =>
    exact Table.forgetIf_keeps t id (fun s => s.inst == M5.InstState.destroyed) RecordOk
      ih.1 ih.2.1 ih.2.2

end AgentxxVerify.M5Table

namespace AgentxxVerify.M6Table

open AgentxxVerify

/-- 单记录不变式：关注序号与缓冲起点可以由调用方任意设置，没有在所有操作下都成立的状态谓词 -/
def RecordOk (_s : M6.State) : Prop := True

/-- 关注会话：记录已在表里就更新它；不在表里且表没满就登记一条新记录 -/
def attach (t : Table M6.State) (id : Nat) (seq : Nat) : Table M6.State × Code :=
  match t.get id with
  | some s => (t.put id (M6.attach s seq).1, (M6.attach s seq).2)
  | none => Table.insert t id (M6.attach M6.State.init seq).1

theorem attach_init_recordOk (seq : Nat) : RecordOk (M6.attach M6.State.init seq).1 :=
  True.intro

theorem attach_ok_size_le (t : Table M6.State) (id : Nat) (seq : Nat)
    (hcap : t.size ≤ t.cap) (h : (attach t id seq).2 = .ok) :
    (attach t id seq).1.size ≤ (attach t id seq).1.cap := by
  cases hg : t.get id with
  | none =>
    simp [attach, hg] at h ⊢
    exact Table.size_le_cap_of_insert_ok t id _ hcap h
  | some s =>
    simp [attach, hg] at h ⊢
    have hh : t.has id = true := Table.has_of_lookup hg
    rw [Table.size_put_of_has t id _ hh, Table.cap_put]
    exact hcap

theorem attach_ok_keys_unique (t : Table M6.State) (id : Nat) (seq : Nat)
    (hu : t.KeysUnique) (h : (attach t id seq).2 = .ok) :
    (attach t id seq).1.KeysUnique := by
  cases hg : t.get id with
  | none =>
    simp [attach, hg] at h ⊢
    exact Table.keys_unique_of_insert_ok t id _ hu h
  | some s =>
    simp [attach, hg] at h ⊢
    have hh : t.has id = true := Table.has_of_lookup hg
    unfold Table.KeysUnique at hu ⊢
    rw [Table.keys_put_of_has t id _ hh]
    exact hu

theorem attach_ok_records_inv (t : Table M6.State) (id : Nat) (seq : Nat)
    (hinv : t.RecordsInv RecordOk) (h : (attach t id seq).2 = .ok) :
    (attach t id seq).1.RecordsInv RecordOk := by
  cases hg : t.get id with
  | none =>
    simp [attach, hg] at h ⊢
    exact Table.records_inv_of_insert_ok t id _ RecordOk hinv True.intro h
  | some s =>
    simp [attach, hg] at h ⊢
    exact Table.records_inv_put t id _ RecordOk hinv True.intro

/-- 回收连接：只有没在关注的记录从表里删掉 -/
def forget (t : Table M6.State) (id : Nat) : Table M6.State × Bool :=
  Table.forgetIf t id (fun s => !s.attached)

theorem forget_true (t : Table M6.State) (id : Nat) (h : (forget t id).2 = true) :
    ∃ s, t.get id = some s ∧ s.attached = false ∧ (forget t id).1 = t.del id := by
  obtain ⟨s, hget, hc, hdel⟩ := Table.forgetIf_true t id (fun s => !s.attached) h
  exact ⟨s, hget, by simpa using hc, hdel⟩

theorem forget_false_keeps (t : Table M6.State) (id : Nat)
    (h : (forget t id).2 = false) : (forget t id).1 = t :=
  Table.forgetIf_false_keeps t id (fun s => !s.attached) h

theorem forget_dels_self (t : Table M6.State) (id : Nat) (h : (forget t id).2 = true) :
    (forget t id).1.get id = none :=
  Table.forgetIf_dels_self t id (fun s => !s.attached) h

theorem forget_size_le (t : Table M6.State) (id : Nat) :
    (forget t id).1.size ≤ t.size :=
  Table.forgetIf_size_le t id (fun s => !s.attached)

theorem forget_keeps_other (t : Table M6.State) (id j : Nat) (h : j ≠ id) :
    (forget t id).1.get j = t.get j :=
  Table.forgetIf_keeps_other t id j (fun s => !s.attached) h

theorem attach_recordOk (s : M6.State) (seq : Nat) (_h : RecordOk s) :
    RecordOk (M6.attach s seq).1 := True.intro

theorem detach_recordOk (s : M6.State) (_h : RecordOk s) : RecordOk (M6.detach s).1 := True.intro

theorem publish_recordOk (s : M6.State) (seq : Nat) (_h : RecordOk s) :
    RecordOk (M6.publish s seq).1 := True.intro

theorem ack_recordOk (s : M6.State) (seq : Nat) (_h : RecordOk s) :
    RecordOk (M6.ack s seq).1 := True.intro

/-- 告知缓冲窗口起点：记录在表里才更新（记录查找走 `Table.step`） -/
def setRetainedFrom (t : Table M6.State) (id : Nat) (seq : Nat) : Table M6.State × Code :=
  Table.step t id (fun s => M6.setRetainedFrom s seq)

theorem setRetainedFrom_recordOk (s : M6.State) (seq : Nat) (_h : RecordOk s) :
    RecordOk (M6.setRetainedFrom s seq).1 := True.intro

theorem beginGrace_recordOk (s : M6.State) (_h : RecordOk s) :
    RecordOk (M6.beginGrace s).1 := True.intro

theorem expireGrace_recordOk (s : M6.State) (allDetached : Bool) (_h : RecordOk s) :
    RecordOk (M6.expireGrace s allDetached).1 := True.intro

theorem reconnected_recordOk (s : M6.State) (_h : RecordOk s) :
    RecordOk (M6.reconnected s).1 := True.intro

/-! ### 表级可达不变量 -/

/-- 表级可达：从空表开始，经关注、单记录转移与回收到达的表（记录不变式恒成立）。 -/
inductive Reachable : Table M6.State → Prop
  | empty (cap : Nat) : Reachable (Table.empty cap)
  | attach (t : Table M6.State) (id : Nat) (seq : Nat) :
      Reachable t → Reachable (attach t id seq).1
  | step (t : Table M6.State) (id : Nat) (f : M6.State → M6.State × Code) :
      Reachable t → Reachable (Table.step t id f).1
  | forget (t : Table M6.State) (id : Nat) : Reachable t → Reachable (forget t id).1

/-- 可达的表不超容量、键不重复、每条记录满足记录不变式 -/
theorem reachable_inv (t : Table M6.State) (h : Reachable t) :
    t.size ≤ t.cap ∧ t.KeysUnique ∧ t.RecordsInv RecordOk := by
  induction h with
  | empty cap =>
    refine ⟨?_, ?_, ?_⟩
    · simp [Table.empty, Table.size]
    · unfold Table.KeysUnique Table.keys Table.empty
      simp
    · intro p hp
      simp [Table.empty] at hp
  | attach t id seq _ ih =>
    obtain ⟨hcap, hu, hinv⟩ := ih
    cases hg : t.get id with
    | none =>
      have hkeeps := Table.insert_keeps t id (M6.attach M6.State.init seq).1 RecordOk
        hcap hu hinv True.intro
      simpa [attach, hg] using hkeeps
    | some s =>
      have hh : t.has id = true := Table.has_of_lookup hg
      have hkeeps := Table.put_keeps t id (M6.attach s seq).1 RecordOk hcap hu hinv True.intro hh
      simpa [attach, hg] using hkeeps
  | step t id f _ ih =>
    exact Table.step_keeps t id f RecordOk ih.1 ih.2.1 ih.2.2 (fun _ _ => True.intro)
  | forget t id _ ih =>
    exact Table.forgetIf_keeps t id (fun s => !s.attached) RecordOk ih.1 ih.2.1 ih.2.2

/-- 告知缓冲窗口起点是表内转移，可达状态转移后仍可达。 -/
theorem setRetainedFrom_reachable (t : Table M6.State) (id seq : Nat) (h : Reachable t) :
    Reachable (setRetainedFrom t id seq).1 :=
  Reachable.step t id (fun s => M6.setRetainedFrom s seq) h

end AgentxxVerify.M6Table
