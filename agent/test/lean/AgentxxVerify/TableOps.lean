/-
模块记录表操作：Task / Event / Extension / Subscriber 的表级操作，其中登记、加载、
关注走 `Table.insert`，回收走 `Table.forgetIf`；以及每个模块的记录级不变式。

每个模块的证明：

- `*_ok_size_le`：登记成功后记录数不超过容量；
- `*_ok_keys_unique`：登记成功后键不重复；
- `*_ok_records_inv`：登记成功后每条记录满足记录级不变式；
- `forget_*`：回收只在记录满足条件时删掉它，删除只删一条、别的键不受影响；
- `*_recordOk`：每个单记录操作都保持记录级不变式，配合 `Table.step_records_inv` 使用。
-/
import AgentxxVerify.Table
import AgentxxVerify.Task
import AgentxxVerify.Event
import AgentxxVerify.Extension
import AgentxxVerify.Subscriber

namespace AgentxxVerify.TaskTable

/-- 单记录不变式：已回收的任务一定在终态 -/
def RecordOk (s : Task.State) : Prop := s.pruned = true → s.st.isTerminal = true

theorem recordOk_init : RecordOk Task.State.init := by
  intro h
  simp [Task.State.init] at h

/-- 提交任务：表里没有这个键时登记一条初始记录 -/
def submit (t : Table Task.State) (id : Nat) : Table Task.State × Code :=
  Table.insert t id Task.State.init

theorem submit_ok_size_le (t : Table Task.State) (id : Nat) (hcap : t.size ≤ t.cap)
    (h : (submit t id).2 = .ok) :
    (submit t id).1.size ≤ (submit t id).1.cap :=
  Table.size_le_cap_of_insert_ok t id Task.State.init hcap h

theorem submit_ok_keys_unique (t : Table Task.State) (id : Nat) (hu : t.KeysUnique)
    (h : (submit t id).2 = .ok) : (submit t id).1.KeysUnique :=
  Table.keys_unique_of_insert_ok t id Task.State.init hu h

theorem submit_ok_records_inv (t : Table Task.State) (id : Nat)
    (hinv : t.RecordsInv RecordOk) (h : (submit t id).2 = .ok) :
    (submit t id).1.RecordsInv RecordOk :=
  Table.records_inv_of_insert_ok t id Task.State.init RecordOk hinv recordOk_init h

/-- 回收任务：只有已回收标记的任务从表里删掉 -/
def forget (t : Table Task.State) (id : Nat) : Table Task.State × Bool :=
  Table.forgetIf t id (fun s => s.pruned)

theorem forget_true (t : Table Task.State) (id : Nat) (h : (forget t id).2 = true) :
    ∃ s, t.get id = some s ∧ s.pruned = true ∧ (forget t id).1 = t.del id :=
  Table.forgetIf_true t id (fun s => s.pruned) h

theorem forget_false_keeps (t : Table Task.State) (id : Nat)
    (h : (forget t id).2 = false) : (forget t id).1 = t :=
  Table.forgetIf_false_keeps t id (fun s => s.pruned) h

theorem forget_dels_self (t : Table Task.State) (id : Nat) (h : (forget t id).2 = true) :
    (forget t id).1.get id = none :=
  Table.forgetIf_dels_self t id (fun s => s.pruned) h

theorem forget_size_le (t : Table Task.State) (id : Nat) :
    (forget t id).1.size ≤ t.size :=
  Table.forgetIf_size_le t id (fun s => s.pruned)

theorem forget_keeps_other (t : Table Task.State) (id j : Nat) (h : j ≠ id) :
    (forget t id).1.get j = t.get j :=
  Table.forgetIf_keeps_other t id j (fun s => s.pruned) h

theorem admit_recordOk (s : Task.State) (h : RecordOk s) : RecordOk (Task.admit s).1 := by
  by_cases hg : s.st = .submitted
  · have hres : (Task.admit s).1 = { s with st := .queued } := by simp [Task.admit, hg]
    rw [hres]
    intro hp
    have ht : s.st.isTerminal = true := h hp
    rw [hg] at ht
    simp [Task.TaskState.isTerminal] at ht
  · have hres : (Task.admit s).1 = s := by simp [Task.admit, hg]
    rw [hres]
    exact h

theorem start_recordOk (s : Task.State) (h : RecordOk s) : RecordOk (Task.start s).1 := by
  by_cases hg : s.st = .queued
  · have hres : (Task.start s).1 = { s with st := .running } := by simp [Task.start, hg]
    rw [hres]
    intro hp
    have ht : s.st.isTerminal = true := h hp
    rw [hg] at ht
    simp [Task.TaskState.isTerminal] at ht
  · have hres : (Task.start s).1 = s := by simp [Task.start, hg]
    rw [hres]
    exact h

theorem finish_recordOk (s : Task.State) (ok : Bool) (h : RecordOk s) :
    RecordOk (Task.finish s ok).1 := by
  by_cases hc : s.st = .running ∨ s.st = .queued
  · have hres : (Task.finish s ok).1
        = { s with st := (if ok then .finished else .failed) } := by
      unfold Task.finish
      rcases hc with hc | hc <;> simp [hc]
    rw [hres]
    intro _
    cases ok <;> simp [Task.TaskState.isTerminal]
  · have h1 : s.st ≠ .running := fun hh => hc (Or.inl hh)
    have h2 : s.st ≠ .queued := fun hh => hc (Or.inr hh)
    have hres : (Task.finish s ok).1 = s := by simp [Task.finish, h1, h2]
    rw [hres]
    exact h

theorem cancel_recordOk (s : Task.State) (h : RecordOk s) : RecordOk (Task.cancel s).1 := by
  by_cases ht : s.st.isTerminal = true
  · have hres : (Task.cancel s).1 = s := by simp [Task.cancel, ht]
    rw [hres]
    exact h
  · have hres : (Task.cancel s).1 = { s with st := .canceled } := by simp [Task.cancel, ht]
    rw [hres]
    intro hp
    exact absurd (h hp) ht

theorem registerWaiter_recordOk (s : Task.State) (h : RecordOk s) :
    RecordOk (Task.registerWaiter s).1 := by
  intro hp
  exact h hp

theorem deliver_recordOk (s : Task.State) (h : RecordOk s) : RecordOk (Task.deliver s).1 := by
  by_cases ht : s.st.isTerminal = true
  · by_cases hd : s.delivery = .none
    · have hres : (Task.deliver s).1 = { s with delivery := .delivered } := by
        simp [Task.deliver, ht, hd]
      rw [hres]
      intro hp
      exact h hp
    · have hres : (Task.deliver s).1 = s := by simp [Task.deliver, ht, hd]
      rw [hres]
      exact h
  · have hres : (Task.deliver s).1 = s := by simp [Task.deliver, ht]
    rw [hres]
    exact h

theorem claimResult_recordOk (s : Task.State) (h : RecordOk s) :
    RecordOk (Task.claimResult s).1 := by
  by_cases hf : s.st = .finished
  · by_cases hc : s.claimed = true
    · have hres : (Task.claimResult s).1 = s := by simp [Task.claimResult, hf, hc]
      rw [hres]
      exact h
    · have hres : (Task.claimResult s).1 = { s with claimed := true } := by
        simp [Task.claimResult, hf, hc]
      rw [hres]
      intro hp
      exact h hp
  · have hres : (Task.claimResult s).1 = s := by simp [Task.claimResult, hf]
    rw [hres]
    exact h

theorem prune_recordOk (s : Task.State) (h : RecordOk s) : RecordOk (Task.prune s).1 := by
  by_cases ht : s.st.isTerminal = true
  · by_cases hp : s.pruned = true
    · have hres : (Task.prune s).1 = s := by simp [Task.prune, ht, hp]
      rw [hres]
      exact h
    · have hres : (Task.prune s).1 = { s with pruned := true } := by
        simp [Task.prune, ht, hp]
      rw [hres]
      intro _
      exact ht
  · have hres : (Task.prune s).1 = s := by simp [Task.prune, ht]
    rw [hres]
    exact h

/-! ### 表级可达不变量 -/

/-- 表级可达：从空表开始，经提交即登记、单记录转移与回收到达的表。
单记录转移写成任意保持记录不变式的函数，各个 `*_recordOk` 引理给出这一步。 -/
inductive Reachable : Table Task.State → Prop
  | empty (cap : Nat) : Reachable (Table.empty cap)
  | submit (t : Table Task.State) (id : Nat) : Reachable t → Reachable (submit t id).1
  | step (t : Table Task.State) (id : Nat) (f : Task.State → Task.State × Code)
      (hf : ∀ s, RecordOk s → RecordOk (f s).1) :
      Reachable t → Reachable (Table.step t id f).1
  | forget (t : Table Task.State) (id : Nat) : Reachable t → Reachable (forget t id).1

/-- 可达的表不超容量、键不重复、每条记录满足记录不变式 -/
theorem reachable_inv (t : Table Task.State) (h : Reachable t) :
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
    exact Table.insert_keeps t id Task.State.init RecordOk ih.1 ih.2.1 ih.2.2 recordOk_init
  | step t id f hf _ ih =>
    exact Table.step_keeps t id f RecordOk ih.1 ih.2.1 ih.2.2 hf
  | forget t id _ ih =>
    exact Table.forgetIf_keeps t id (fun s => s.pruned) RecordOk ih.1 ih.2.1 ih.2.2

end AgentxxVerify.TaskTable

namespace AgentxxVerify.EventTable

open AgentxxVerify

/-- 单记录不变式：表里的记录都是登记过的事件 -/
def RecordOk (s : Event.State) : Prop := s.defined = true

/-- 登记事件：表里没有这个键时登记一条新记录 -/
def define (t : Table Event.State) (key owner mask : Nat) : Table Event.State × Code :=
  Table.insert t key (Event.define Event.State.init owner mask).1

theorem define_init_recordOk (owner mask : Nat) :
    RecordOk (Event.define Event.State.init owner mask).1 := by
  simp [RecordOk, Event.define, Event.State.init]

theorem define_ok_size_le (t : Table Event.State) (key owner mask : Nat)
    (hcap : t.size ≤ t.cap) (h : (define t key owner mask).2 = .ok) :
    (define t key owner mask).1.size ≤ (define t key owner mask).1.cap :=
  Table.size_le_cap_of_insert_ok t key _ hcap h

theorem define_ok_keys_unique (t : Table Event.State) (key owner mask : Nat)
    (hu : t.KeysUnique) (h : (define t key owner mask).2 = .ok) :
    (define t key owner mask).1.KeysUnique :=
  Table.keys_unique_of_insert_ok t key _ hu h

theorem define_ok_records_inv (t : Table Event.State) (key owner mask : Nat)
    (hinv : t.RecordsInv RecordOk) (h : (define t key owner mask).2 = .ok) :
    (define t key owner mask).1.RecordsInv RecordOk :=
  Table.records_inv_of_insert_ok t key _ RecordOk hinv (define_init_recordOk owner mask) h

/-- 回收事件：只有已移除的事件从表里删掉 -/
def forget (t : Table Event.State) (key : Nat) : Table Event.State × Bool :=
  Table.forgetIf t key (fun s => s.ev == Event.EvState.removed)

theorem forget_true (t : Table Event.State) (key : Nat) (h : (forget t key).2 = true) :
    ∃ s, t.get key = some s ∧ (s.ev == Event.EvState.removed) = true ∧
      (forget t key).1 = t.del key :=
  Table.forgetIf_true t key (fun s => s.ev == Event.EvState.removed) h

theorem forget_false_keeps (t : Table Event.State) (key : Nat)
    (h : (forget t key).2 = false) : (forget t key).1 = t :=
  Table.forgetIf_false_keeps t key (fun s => s.ev == Event.EvState.removed) h

theorem forget_dels_self (t : Table Event.State) (key : Nat)
    (h : (forget t key).2 = true) : (forget t key).1.get key = none :=
  Table.forgetIf_dels_self t key (fun s => s.ev == Event.EvState.removed) h

theorem forget_size_le (t : Table Event.State) (key : Nat) :
    (forget t key).1.size ≤ t.size :=
  Table.forgetIf_size_le t key (fun s => s.ev == Event.EvState.removed)

theorem forget_keeps_other (t : Table Event.State) (key j : Nat) (h : j ≠ key) :
    (forget t key).1.get j = t.get j :=
  Table.forgetIf_keeps_other t key j (fun s => s.ev == Event.EvState.removed) h

theorem publish_recordOk (s : Event.State) (who : Nat) (h : RecordOk s) :
    RecordOk (Event.publish s who).1 := by
  unfold RecordOk at h ⊢
  unfold Event.publish
  simp only [h, Bool.not_true, Bool.false_eq_true, ite_false]
  split
  · simp_all
  · split <;> simp_all

theorem endEvent_recordOk (s : Event.State) (who : Nat) (h : RecordOk s) :
    RecordOk (Event.endEvent s who).1 := by
  unfold RecordOk at h ⊢
  unfold Event.endEvent
  simp only [h, Bool.not_true, Bool.false_eq_true, ite_false]
  split
  · simp_all
  · split <;> simp_all

theorem remove_recordOk (s : Event.State) (who : Nat) (h : RecordOk s) :
    RecordOk (Event.remove s who).1 := by
  unfold RecordOk at h ⊢
  unfold Event.remove
  simp only [h, Bool.not_true, Bool.false_eq_true, ite_false]
  split
  · simp_all
  · split <;> simp_all

theorem watch_recordOk (s : Event.State) (h : RecordOk s) : RecordOk (Event.watch s).1 := by
  unfold RecordOk at h ⊢
  unfold Event.watch
  simp only [h, Bool.not_true, Bool.false_eq_true, ite_false]
  split <;> simp_all

theorem fulfill_recordOk (s : Event.State) (h : RecordOk s) : RecordOk (Event.fulfill s).1 := by
  unfold RecordOk at h ⊢
  unfold Event.fulfill
  split <;> simp_all

theorem expire_recordOk (s : Event.State) (h : RecordOk s) : RecordOk (Event.expire s).1 := by
  unfold RecordOk at h ⊢
  unfold Event.expire
  split <;> simp_all

theorem cancelWait_recordOk (s : Event.State) (h : RecordOk s) :
    RecordOk (Event.cancelWait s).1 := by
  unfold RecordOk at h ⊢
  unfold Event.cancelWait
  split <;> simp_all

theorem armTimer_recordOk (s : Event.State) (h : RecordOk s) :
    RecordOk (Event.armTimer s).1 := by
  unfold RecordOk at h ⊢
  exact h

theorem fireTimer_recordOk (s : Event.State) (h : RecordOk s) :
    RecordOk (Event.fireTimer s).1 := by
  unfold RecordOk at h ⊢
  unfold Event.fireTimer
  split <;> simp_all

theorem cancelTimer_recordOk (s : Event.State) (h : RecordOk s) :
    RecordOk (Event.cancelTimer s).1 := by
  unfold RecordOk at h ⊢
  exact h

/-! ### 表级可达不变量 -/

/-- 表级可达：从空表开始，经事件登记、单记录转移与回收到达的表。 -/
inductive Reachable : Table Event.State → Prop
  | empty (cap : Nat) : Reachable (Table.empty cap)
  | define (t : Table Event.State) (key owner mask : Nat) :
      Reachable t → Reachable (define t key owner mask).1
  | step (t : Table Event.State) (key : Nat) (f : Event.State → Event.State × Code)
      (hf : ∀ s, RecordOk s → RecordOk (f s).1) :
      Reachable t → Reachable (Table.step t key f).1
  | forget (t : Table Event.State) (key : Nat) : Reachable t → Reachable (forget t key).1

/-- 可达的表不超容量、键不重复、每条记录满足记录不变式 -/
theorem reachable_inv (t : Table Event.State) (h : Reachable t) :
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
    exact Table.insert_keeps t key (Event.define Event.State.init owner mask).1 RecordOk
      ih.1 ih.2.1 ih.2.2 (define_init_recordOk owner mask)
  | step t key f hf _ ih =>
    exact Table.step_keeps t key f RecordOk ih.1 ih.2.1 ih.2.2 hf
  | forget t key _ ih =>
    exact Table.forgetIf_keeps t key (fun s => s.ev == Event.EvState.removed) RecordOk
      ih.1 ih.2.1 ih.2.2

end AgentxxVerify.EventTable

namespace AgentxxVerify.ExtensionTable

open AgentxxVerify

/-- 单记录不变式：停止或销毁的实例没有打开的挂载 -/
def RecordOk (s : Extension.State) : Prop :=
  (s.inst = .stopped ∨ s.inst = .destroyed) → (s.mnt = .idle ∨ s.mnt = .released)

/-- 加载实例：表里没有这个键时登记一条新记录 -/
def load (t : Table Extension.State) (id : Nat) : Table Extension.State × Code :=
  Table.insert t id (Extension.loadInstance ({} : Extension.State)).1

theorem load_init_recordOk : RecordOk (Extension.loadInstance ({} : Extension.State)).1 := by
  unfold RecordOk
  simp [Extension.loadInstance]

theorem load_ok_size_le (t : Table Extension.State) (id : Nat) (hcap : t.size ≤ t.cap)
    (h : (load t id).2 = .ok) : (load t id).1.size ≤ (load t id).1.cap :=
  Table.size_le_cap_of_insert_ok t id _ hcap h

theorem load_ok_keys_unique (t : Table Extension.State) (id : Nat) (hu : t.KeysUnique)
    (h : (load t id).2 = .ok) : (load t id).1.KeysUnique :=
  Table.keys_unique_of_insert_ok t id _ hu h

theorem load_ok_records_inv (t : Table Extension.State) (id : Nat)
    (hinv : t.RecordsInv RecordOk) (h : (load t id).2 = .ok) :
    (load t id).1.RecordsInv RecordOk :=
  Table.records_inv_of_insert_ok t id _ RecordOk hinv load_init_recordOk h

/-- 回收实例：只有已销毁的实例从表里删掉 -/
def forget (t : Table Extension.State) (id : Nat) : Table Extension.State × Bool :=
  Table.forgetIf t id (fun s => s.inst == Extension.InstState.destroyed)

theorem forget_true (t : Table Extension.State) (id : Nat) (h : (forget t id).2 = true) :
    ∃ s, t.get id = some s ∧ (s.inst == Extension.InstState.destroyed) = true ∧
      (forget t id).1 = t.del id :=
  Table.forgetIf_true t id (fun s => s.inst == Extension.InstState.destroyed) h

theorem forget_false_keeps (t : Table Extension.State) (id : Nat)
    (h : (forget t id).2 = false) : (forget t id).1 = t :=
  Table.forgetIf_false_keeps t id (fun s => s.inst == Extension.InstState.destroyed) h

theorem forget_dels_self (t : Table Extension.State) (id : Nat) (h : (forget t id).2 = true) :
    (forget t id).1.get id = none :=
  Table.forgetIf_dels_self t id (fun s => s.inst == Extension.InstState.destroyed) h

theorem forget_size_le (t : Table Extension.State) (id : Nat) :
    (forget t id).1.size ≤ t.size :=
  Table.forgetIf_size_le t id (fun s => s.inst == Extension.InstState.destroyed)

theorem forget_keeps_other (t : Table Extension.State) (id j : Nat) (h : j ≠ id) :
    (forget t id).1.get j = t.get j :=
  Table.forgetIf_keeps_other t id j (fun s => s.inst == Extension.InstState.destroyed) h

theorem loadInstance_recordOk (s : Extension.State) (h : RecordOk s) :
    RecordOk (Extension.loadInstance s).1 := by
  unfold RecordOk at h ⊢
  unfold Extension.loadInstance
  split <;> simp_all

theorem stopInstance_recordOk (s : Extension.State) (h : RecordOk s) :
    RecordOk (Extension.stopInstance s).1 := by
  unfold RecordOk at h ⊢
  by_cases hi : s.inst = .running
  · by_cases hm : s.mnt = .idle ∨ s.mnt = .released
    · have hres : (Extension.stopInstance s).1 = { s with inst := .stopped } := by
        simp [Extension.stopInstance, hi, hm]
      rw [hres]
      intro _
      exact hm
    · have hres : (Extension.stopInstance s).1 = s := by
        simp [Extension.stopInstance, hi, hm]
      rw [hres]
      exact h
  · have hres : (Extension.stopInstance s).1 = s := by simp [Extension.stopInstance, hi]
    rw [hres]
    exact h

theorem destroyInstance_recordOk (s : Extension.State) (h : RecordOk s) :
    RecordOk (Extension.destroyInstance s).1 := by
  unfold RecordOk at h ⊢
  by_cases hi : s.inst = .stopped
  · have hres : (Extension.destroyInstance s).1 = { s with inst := .destroyed } := by
      simp [Extension.destroyInstance, hi]
    rw [hres]
    intro _
    exact h (Or.inl hi)
  · have hres : (Extension.destroyInstance s).1 = s := by simp [Extension.destroyInstance, hi]
    rw [hres]
    exact h

theorem beginMount_recordOk (s : Extension.State) (gen : Nat) (h : RecordOk s) :
    RecordOk (Extension.beginMount s gen).1 := by
  unfold RecordOk at h ⊢
  by_cases hi : s.inst = .running
  · by_cases hg : s.gen < gen
    · by_cases hc : Extension.canBeginFrom s
      · have hres : (Extension.beginMount s gen).1
            = { s with mnt := .mounting, gen := gen, regs := 0, cleanupReceipt := false } := by
          simp [Extension.beginMount, hi, hg, hc]
        rw [hres]
        intro hst
        rw [hi] at hst
        simp at hst
      · have hres : (Extension.beginMount s gen).1 = s := by
          simp [Extension.beginMount, hi, hg, hc]
        rw [hres]
        exact h
    · have hres : (Extension.beginMount s gen).1 = s := by simp [Extension.beginMount, hi, hg]
      rw [hres]
      exact h
  · have hres : (Extension.beginMount s gen).1 = s := by simp [Extension.beginMount, hi]
    rw [hres]
    exact h

theorem registerItem_recordOk (s : Extension.State) (tokGen : Nat) (h : RecordOk s) :
    RecordOk (Extension.registerItem s tokGen).1 := by
  unfold RecordOk at h ⊢
  by_cases htok : tokGen = s.gen
  · by_cases hm : s.mnt = .mounting
    · have hres : (Extension.registerItem s tokGen).1 = { s with regs := s.regs + 1 } := by
        simp [Extension.registerItem, htok, hm]
      rw [hres]
      exact h
    · have hres : (Extension.registerItem s tokGen).1 = s := by
        simp [Extension.registerItem, htok, hm]
      rw [hres]
      exact h
  · have hres : (Extension.registerItem s tokGen).1 = s := by simp [Extension.registerItem, htok]
    rw [hres]
    exact h

theorem sealMount_recordOk (s : Extension.State) (tokGen : Nat) (h : RecordOk s) :
    RecordOk (Extension.sealMount s tokGen).1 := by
  unfold RecordOk at h ⊢
  by_cases htok : tokGen = s.gen
  · by_cases hm : s.mnt = .mounting
    · have hres : (Extension.sealMount s tokGen).1 = { s with mnt := .active } := by
        simp [Extension.sealMount, htok, hm]
      rw [hres]
      intro hst
      have hmn := h hst
      rw [hm] at hmn
      simp at hmn
    · have hres : (Extension.sealMount s tokGen).1 = s := by
        simp [Extension.sealMount, htok, hm]
      rw [hres]
      exact h
  · have hres : (Extension.sealMount s tokGen).1 = s := by simp [Extension.sealMount, htok]
    rw [hres]
    exact h

theorem unmountBegin_recordOk (s : Extension.State) (tokGen : Nat) (h : RecordOk s) :
    RecordOk (Extension.unmountBegin s tokGen).1 := by
  unfold RecordOk at h ⊢
  by_cases htok : tokGen = s.gen
  · by_cases hm : s.mnt = .mounting ∨ s.mnt = .active
    · have hres : (Extension.unmountBegin s tokGen).1 = { s with mnt := .unmounting } := by
        simp [Extension.unmountBegin, htok, hm]
      rw [hres]
      intro hst
      have hmn := h hst
      rcases hm with hm | hm <;> rw [hm] at hmn <;> simp at hmn
    · have hres : (Extension.unmountBegin s tokGen).1 = s := by
        simp [Extension.unmountBegin, htok, hm]
      rw [hres]
      exact h
  · have hres : (Extension.unmountBegin s tokGen).1 = s := by simp [Extension.unmountBegin, htok]
    rw [hres]
    exact h

theorem acquireLease_recordOk (s : Extension.State) (tokGen : Nat) (h : RecordOk s) :
    RecordOk (Extension.acquireLease s tokGen).1 := by
  unfold RecordOk at h ⊢
  by_cases htok : tokGen = s.gen
  · by_cases hm : s.mnt = .active
    · have hres : (Extension.acquireLease s tokGen).1 = { s with leases := s.leases + 1 } := by
        simp [Extension.acquireLease, htok, hm]
      rw [hres]
      intro hst
      have hmn := h hst
      rw [hm] at hmn
      simp at hmn
    · have hres : (Extension.acquireLease s tokGen).1 = s := by
        simp [Extension.acquireLease, htok, hm]
      rw [hres]
      exact h
  · have hres : (Extension.acquireLease s tokGen).1 = s := by simp [Extension.acquireLease, htok]
    rw [hres]
    exact h

theorem releaseLease_recordOk (s : Extension.State) (h : RecordOk s) :
    RecordOk (Extension.releaseLease s).1 := by
  unfold RecordOk at h ⊢
  by_cases hl : s.leases = 0
  · have hres : (Extension.releaseLease s).1 = s := by simp [Extension.releaseLease, hl]
    rw [hres]
    exact h
  · have hres : (Extension.releaseLease s).1 = { s with leases := s.leases - 1 } := by
      simp [Extension.releaseLease, hl]
    rw [hres]
    exact h

theorem cleanupComplete_recordOk (s : Extension.State) (h : RecordOk s) :
    RecordOk (Extension.cleanupComplete s).1 := by
  unfold RecordOk at h ⊢
  by_cases hm : s.mnt = .unmounting
  · by_cases hl : s.leases = 0
    · have hres : (Extension.cleanupComplete s).1 = { s with mnt := .released } := by
        simp [Extension.cleanupComplete, hm, hl]
      rw [hres]
      intro hst
      have hmn := h hst
      rw [hm] at hmn
      simp at hmn
    · have hres : (Extension.cleanupComplete s).1 = s := by simp [Extension.cleanupComplete, hm, hl]
      rw [hres]
      exact h
  · have hres : (Extension.cleanupComplete s).1 = s := by simp [Extension.cleanupComplete, hm]
    rw [hres]
    exact h

theorem cleanupTimeout_recordOk (s : Extension.State) (h : RecordOk s) :
    RecordOk (Extension.cleanupTimeout s).1 := by
  unfold RecordOk at h ⊢
  by_cases hm : s.mnt = .unmounting
  · have hres : (Extension.cleanupTimeout s).1 = { s with mnt := .quarantined } := by
      simp [Extension.cleanupTimeout, hm]
    rw [hres]
    intro hst
    have hmn := h hst
    rw [hm] at hmn
    simp at hmn
  · have hres : (Extension.cleanupTimeout s).1 = s := by simp [Extension.cleanupTimeout, hm]
    rw [hres]
    exact h

theorem receiveReceipt_recordOk (s : Extension.State) (h : RecordOk s) :
    RecordOk (Extension.receiveReceipt s).1 := by
  unfold RecordOk at h ⊢
  by_cases hm : s.mnt = .quarantined
  · have hres : (Extension.receiveReceipt s).1 = { s with mnt := .released, cleanupReceipt := true } := by
      simp [Extension.receiveReceipt, hm]
    rw [hres]
    intro _
    exact Or.inr rfl
  · have hres : (Extension.receiveReceipt s).1 = s := by simp [Extension.receiveReceipt, hm]
    rw [hres]
    exact h

/-! ### 表级可达不变量 -/

/-- 表级可达：从空表开始，经实例加载、单记录转移与回收到达的表。 -/
inductive Reachable : Table Extension.State → Prop
  | empty (cap : Nat) : Reachable (Table.empty cap)
  | load (t : Table Extension.State) (id : Nat) : Reachable t → Reachable (load t id).1
  | step (t : Table Extension.State) (id : Nat) (f : Extension.State → Extension.State × Code)
      (hf : ∀ s, RecordOk s → RecordOk (f s).1) :
      Reachable t → Reachable (Table.step t id f).1
  | forget (t : Table Extension.State) (id : Nat) : Reachable t → Reachable (forget t id).1

/-- 可达的表不超容量、键不重复、每条记录满足记录不变式 -/
theorem reachable_inv (t : Table Extension.State) (h : Reachable t) :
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
    exact Table.forgetIf_keeps t id (fun s => s.inst == Extension.InstState.destroyed) RecordOk
      ih.1 ih.2.1 ih.2.2

end AgentxxVerify.ExtensionTable

namespace AgentxxVerify.SubscriberTable

open AgentxxVerify

/-- 单记录不变式：关注序号与缓冲起点可以由调用方任意设置，没有在所有操作下都成立的状态谓词 -/
def RecordOk (_s : Subscriber.State) : Prop := True

/-- 关注会话：记录已在表里就更新它；不在表里且表没满就登记一条新记录 -/
def attach (t : Table Subscriber.State) (id : Nat) (seq : Nat) : Table Subscriber.State × Code :=
  match t.get id with
  | some s => (t.put id (Subscriber.attach s seq).1, (Subscriber.attach s seq).2)
  | none => Table.insert t id (Subscriber.attach Subscriber.State.init seq).1

theorem attach_init_recordOk (seq : Nat) : RecordOk (Subscriber.attach Subscriber.State.init seq).1 :=
  True.intro

theorem attach_ok_size_le (t : Table Subscriber.State) (id : Nat) (seq : Nat)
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

theorem attach_ok_keys_unique (t : Table Subscriber.State) (id : Nat) (seq : Nat)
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

theorem attach_ok_records_inv (t : Table Subscriber.State) (id : Nat) (seq : Nat)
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
def forget (t : Table Subscriber.State) (id : Nat) : Table Subscriber.State × Bool :=
  Table.forgetIf t id (fun s => !s.attached)

theorem forget_true (t : Table Subscriber.State) (id : Nat) (h : (forget t id).2 = true) :
    ∃ s, t.get id = some s ∧ s.attached = false ∧ (forget t id).1 = t.del id := by
  obtain ⟨s, hget, hc, hdel⟩ := Table.forgetIf_true t id (fun s => !s.attached) h
  exact ⟨s, hget, by simpa using hc, hdel⟩

theorem forget_false_keeps (t : Table Subscriber.State) (id : Nat)
    (h : (forget t id).2 = false) : (forget t id).1 = t :=
  Table.forgetIf_false_keeps t id (fun s => !s.attached) h

theorem forget_dels_self (t : Table Subscriber.State) (id : Nat) (h : (forget t id).2 = true) :
    (forget t id).1.get id = none :=
  Table.forgetIf_dels_self t id (fun s => !s.attached) h

theorem forget_size_le (t : Table Subscriber.State) (id : Nat) :
    (forget t id).1.size ≤ t.size :=
  Table.forgetIf_size_le t id (fun s => !s.attached)

theorem forget_keeps_other (t : Table Subscriber.State) (id j : Nat) (h : j ≠ id) :
    (forget t id).1.get j = t.get j :=
  Table.forgetIf_keeps_other t id j (fun s => !s.attached) h

theorem attach_recordOk (s : Subscriber.State) (seq : Nat) (_h : RecordOk s) :
    RecordOk (Subscriber.attach s seq).1 := True.intro

theorem detach_recordOk (s : Subscriber.State) (_h : RecordOk s) : RecordOk (Subscriber.detach s).1 := True.intro

theorem publish_recordOk (s : Subscriber.State) (seq : Nat) (_h : RecordOk s) :
    RecordOk (Subscriber.publish s seq).1 := True.intro

theorem ack_recordOk (s : Subscriber.State) (seq : Nat) (_h : RecordOk s) :
    RecordOk (Subscriber.ack s seq).1 := True.intro

/-- 告知缓冲窗口起点：记录在表里才更新，记录查找经 `Table.step` 进行 -/
def setRetainedFrom (t : Table Subscriber.State) (id : Nat) (seq : Nat) : Table Subscriber.State × Code :=
  Table.step t id (fun s => Subscriber.setRetainedFrom s seq)

theorem setRetainedFrom_recordOk (s : Subscriber.State) (seq : Nat) (_h : RecordOk s) :
    RecordOk (Subscriber.setRetainedFrom s seq).1 := True.intro

theorem beginGrace_recordOk (s : Subscriber.State) (_h : RecordOk s) :
    RecordOk (Subscriber.beginGrace s).1 := True.intro

theorem expireGrace_recordOk (s : Subscriber.State) (allDetached : Bool) (_h : RecordOk s) :
    RecordOk (Subscriber.expireGrace s allDetached).1 := True.intro

theorem reconnected_recordOk (s : Subscriber.State) (_h : RecordOk s) :
    RecordOk (Subscriber.reconnected s).1 := True.intro

/-! ### 表级可达不变量 -/

/-- 表级可达：从空表开始，经关注、单记录转移与回收到达的表，这里的记录不变式恒成立。 -/
inductive Reachable : Table Subscriber.State → Prop
  | empty (cap : Nat) : Reachable (Table.empty cap)
  | attach (t : Table Subscriber.State) (id : Nat) (seq : Nat) :
      Reachable t → Reachable (attach t id seq).1
  | step (t : Table Subscriber.State) (id : Nat) (f : Subscriber.State → Subscriber.State × Code) :
      Reachable t → Reachable (Table.step t id f).1
  | forget (t : Table Subscriber.State) (id : Nat) : Reachable t → Reachable (forget t id).1

/-- 可达的表不超容量、键不重复、每条记录满足记录不变式 -/
theorem reachable_inv (t : Table Subscriber.State) (h : Reachable t) :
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
      have hkeeps := Table.insert_keeps t id (Subscriber.attach Subscriber.State.init seq).1 RecordOk
        hcap hu hinv True.intro
      simpa [attach, hg] using hkeeps
    | some s =>
      have hh : t.has id = true := Table.has_of_lookup hg
      have hkeeps := Table.put_keeps t id (Subscriber.attach s seq).1 RecordOk hcap hu hinv True.intro hh
      simpa [attach, hg] using hkeeps
  | step t id f _ ih =>
    exact Table.step_keeps t id f RecordOk ih.1 ih.2.1 ih.2.2 (fun _ _ => True.intro)
  | forget t id _ ih =>
    exact Table.forgetIf_keeps t id (fun s => !s.attached) RecordOk ih.1 ih.2.1 ih.2.2

/-- 告知缓冲窗口起点是表内转移，可达状态转移后仍可达。 -/
theorem setRetainedFrom_reachable (t : Table Subscriber.State) (id seq : Nat) (h : Reachable t) :
    Reachable (setRetainedFrom t id seq).1 :=
  Reachable.step t id (fun s => Subscriber.setRetainedFrom s seq) h

end AgentxxVerify.SubscriberTable
