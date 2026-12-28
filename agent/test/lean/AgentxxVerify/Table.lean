/-
记录表模型：编号到记录的表，包括容量、重复键、满表和按键回收。

Task / Event / Extension / Subscriber 的模型都是单个记录的状态机，C++ 侧是多条记录的表。
生成器 `GenVectors.lean` 与表级操作共用这里的定义，下面证明表级的性质：容量、键不重复、
每条记录满足单记录不变式、回收只删一条。

表的记录顺序与生成器一致：新增的键放到表头，更新已有键时留在原位。
-/
import AgentxxVerify.Common

namespace AgentxxVerify

/-- 记录表：容量与键到记录的映射，用线性查找 -/
structure Table (R : Type) where
  cap     : Nat := 4
  records : List (Nat × R) := []
  deriving Repr

namespace Table

variable {R : Type}

/-- 空表 -/
def empty (cap : Nat := 4) : Table R := { cap := cap, records := [] }

/-- 表里有多少条记录 -/
def size (t : Table R) : Nat := t.records.length

/-- 从记录列表里按键找记录，找到第一个就返回 -/
def lookupList (l : List (Nat × R)) (k : Nat) : Option R :=
  match l with
  | [] => none
  | p :: rest => if p.1 == k then some p.2 else lookupList rest k

/-- 记录列表里有没有这个键 -/
def hasList (l : List (Nat × R)) (k : Nat) : Bool :=
  match l with
  | [] => false
  | p :: rest => if p.1 == k then true else hasList rest k

/-- 取一条记录 -/
def get (t : Table R) (k : Nat) : Option R := lookupList t.records k

/-- 键是否在表里 -/
def has (t : Table R) (k : Nat) : Bool := hasList t.records k

/-- 写一条记录：键已存在就原地替换，否则放到表头 -/
def put (t : Table R) (k : Nat) (r : R) : Table R :=
  if t.has k then
    { t with records := t.records.map (fun p => if p.1 == k then (k, r) else p) }
  else
    { t with records := (k, r) :: t.records }

/-- 按键删掉一条记录 -/
def del (t : Table R) (k : Nat) : Table R :=
  { t with records := t.records.filter (fun p => p.1 != k) }

/-- 登记一条新记录：键已存在 → duplicate；满表 → full；否则放到表头 -/
def insert (t : Table R) (k : Nat) (r : R) : Table R × Code :=
  if t.has k then (t, .duplicate)
  else if t.size ≥ t.cap then (t, .full)
  else ({ t with records := (k, r) :: t.records }, .ok)

/-- 表里的键，按记录顺序列出 -/
def keys (t : Table R) : List Nat := t.records.map Prod.fst

/-- 键不重复 -/
def KeysUnique (t : Table R) : Prop := t.keys.Nodup

/-- 每条记录都满足记录级不变式 -/
def RecordsInv (inv : R → Prop) (t : Table R) : Prop :=
  ∀ p ∈ t.records, inv p.2

/-! ### 查找与判定的基本性质 -/

@[simp] theorem lookupList_nil (k : Nat) : lookupList ([] : List (Nat × R)) k = none := rfl

@[simp] theorem lookupList_cons (p : Nat × R) (rest : List (Nat × R)) (k : Nat) :
    lookupList (p :: rest) k = if p.1 == k then some p.2 else lookupList rest k := rfl

@[simp] theorem hasList_nil (k : Nat) : hasList ([] : List (Nat × R)) k = false := rfl

@[simp] theorem hasList_cons (p : Nat × R) (rest : List (Nat × R)) (k : Nat) :
    hasList (p :: rest) k = if p.1 == k then true else hasList rest k := rfl

/-- 找到记录就说明键在表里 -/
theorem has_of_lookup {l : List (Nat × R)} {k : Nat} {r : R} (h : lookupList l k = some r) :
    hasList l k = true := by
  induction l with
  | nil => simp at h
  | cons p rest ih =>
    by_cases hpk : (p.1 == k) = true
    · simp [hasList_cons, hpk]
    · simp [lookupList_cons, hpk] at h
      simp [hasList_cons, hpk, ih h]

/-- 没有记录就说明键不在表里 -/
theorem has_false_of_lookup_none {l : List (Nat × R)} {k : Nat}
    (h : lookupList l k = none) : hasList l k = false := by
  induction l with
  | nil => rfl
  | cons p rest ih =>
    by_cases hpk : (p.1 == k) = true
    · simp [lookupList_cons, hpk] at h
    · simp [lookupList_cons, hpk] at h
      simp [hasList_cons, hpk, ih h]

/-- 键在表里就一定找得到记录 -/
theorem lookup_of_has {l : List (Nat × R)} {k : Nat} (h : hasList l k = true) :
    ∃ r, lookupList l k = some r := by
  induction l with
  | nil => simp at h
  | cons p rest ih =>
    by_cases hpk : (p.1 == k) = true
    · exact ⟨p.2, by simp [lookupList_cons, hpk]⟩
    · simp [hasList_cons, hpk] at h
      obtain ⟨r, hr⟩ := ih h
      exact ⟨r, by simp [lookupList_cons, hpk, hr]⟩

/-- 没有找到记录与键不在表里等价 -/
theorem lookup_none_iff_has_false (l : List (Nat × R)) (k : Nat) :
    lookupList l k = none ↔ hasList l k = false := by
  constructor
  · exact has_false_of_lookup_none
  · intro h
    cases hg : lookupList l k with
    | none => rfl
    | some r =>
      rw [has_of_lookup hg] at h
      cases h

/-- 查到的记录确实在列表里 -/
theorem mem_of_lookup {l : List (Nat × R)} {k : Nat} {r : R} (h : lookupList l k = some r) :
    (k, r) ∈ l := by
  induction l with
  | nil => simp at h
  | cons p rest ih =>
    by_cases hpk : (p.1 == k) = true
    · have hk : p.1 = k := beq_iff_eq.mp hpk
      have hp2 : p.2 = r := by
        simp [lookupList_cons, hpk] at h
        exact h
      have hpr : p = (k, r) := Prod.ext hk hp2
      rw [← hpr]
      exact List.mem_cons_self ..
    · simp [lookupList_cons, hpk] at h
      exact List.mem_cons_of_mem _ (ih h)

/-- 查到的键在键表里 -/
theorem mem_keys_of_lookup (t : Table R) (k : Nat) (r : R) (h : t.get k = some r) :
    k ∈ t.keys := by
  rw [keys, List.mem_map]
  exact ⟨(k, r), mem_of_lookup h, rfl⟩

/-- 键不在表里就不在键表里 -/
theorem not_mem_keys_of_has_false (t : Table R) (k : Nat) (h : t.has k = false) :
    k ∉ t.keys := by
  intro hm
  rw [keys, List.mem_map] at hm
  obtain ⟨p, hp, hp1⟩ := hm
  have hhas : t.has k = true := by
    have aux : ∀ l : List (Nat × R), p ∈ l → (p.1 = k) → hasList l k = true := by
      intro l
      induction l with
      | nil =>
        intro hl
        simp at hl
      | cons q rest ih =>
        intro hl hpk
        rcases List.mem_cons.mp hl with he | hmem
        · subst he
          simp [hasList_cons, hpk]
        · by_cases hq : (q.1 == k) = true
          · simp [hasList_cons, hq]
          · simp [hasList_cons, hq, ih hmem hpk]
    exact aux t.records hp hp1
  rw [h] at hhas
  cases hhas

/-! ### 插入与删除的保证 -/

/-- 成功登记之后记录列表就是「新记录 + 原列表」 -/
theorem records_of_insert_ok (t : Table R) (k : Nat) (r : R)
    (h : (t.insert k r).2 = .ok) : (t.insert k r).1.records = (k, r) :: t.records := by
  by_cases hh : t.has k = true
  · simp [insert, hh] at h
  · by_cases hf : t.size ≥ t.cap
    · simp [insert, hh, hf] at h
    · simp [insert, hh, hf]

/-- 成功登记之后能查到这条记录 -/
theorem get_of_insert_ok (t : Table R) (k : Nat) (r : R) (h : (t.insert k r).2 = .ok) :
    (t.insert k r).1.get k = some r := by
  rw [get, records_of_insert_ok t k r h]
  simp [lookupList_cons]

/-- 重复键不改表 -/
theorem insert_duplicate_eq (t : Table R) (k : Nat) (r : R)
    (h : (t.insert k r).2 = .duplicate) : (t.insert k r).1 = t := by
  by_cases hh : t.has k = true
  · simp [insert, hh]
  · by_cases hf : t.size ≥ t.cap
    · simp [insert, hh, hf] at h
    · simp [insert, hh, hf] at h

/-- 满表不改表 -/
theorem insert_full_eq (t : Table R) (k : Nat) (r : R) (h : (t.insert k r).2 = .full) :
    (t.insert k r).1 = t := by
  by_cases hh : t.has k = true
  · simp [insert, hh] at h
  · by_cases hf : t.size ≥ t.cap
    · simp [insert, hh, hf]
    · simp [insert, hh, hf] at h

/-- 成功登记之后记录数加一 -/
theorem size_insert_ok (t : Table R) (k : Nat) (r : R) (h : (t.insert k r).2 = .ok) :
    (t.insert k r).1.size = t.size + 1 := by
  unfold size
  rw [records_of_insert_ok t k r h]
  simp

/-- 成功登记时原来的表里没有这个键 -/
theorem has_insert_ok_false (t : Table R) (k : Nat) (r : R)
    (h : (t.insert k r).2 = .ok) : t.has k = false := by
  by_cases hh : t.has k = true
  · simp [insert, hh] at h
  · exact Bool.eq_false_iff.mpr hh

/-- 成功登记不会超容量，前提是原来就没超 -/
theorem size_le_cap_of_insert_ok (t : Table R) (k : Nat) (r : R)
    (_hinv : t.size ≤ t.cap) (h : (t.insert k r).2 = .ok) :
    (t.insert k r).1.size ≤ (t.insert k r).1.cap := by
  by_cases hh : t.has k = true
  · simp [insert, hh] at h
  · by_cases hf : t.size ≥ t.cap
    · simp [insert, hh, hf] at h
    · have hlt : t.size < t.cap := by omega
      have hrec : (t.insert k r).1.records = (k, r) :: t.records :=
        records_of_insert_ok t k r h
      have hcap : (t.insert k r).1.cap = t.cap := by simp [insert, hh, hf]
      unfold size
      rw [hrec, hcap]
      simp only [List.length_cons]
      have hsize : t.records.length = t.size := rfl
      omega

/-- 成功登记之后键不重复，前提是原来就不重复 -/
theorem keys_unique_of_insert_ok (t : Table R) (k : Nat) (r : R)
    (hinv : t.KeysUnique) (h : (t.insert k r).2 = .ok) : (t.insert k r).1.KeysUnique := by
  have hnot : t.has k = false := has_insert_ok_false t k r h
  have hmem : k ∉ t.keys := not_mem_keys_of_has_false t k hnot
  unfold KeysUnique keys
  rw [records_of_insert_ok t k r h]
  simp only [List.map_cons]
  exact List.nodup_cons.mpr ⟨hmem, by simpa [keys, KeysUnique] using hinv⟩

/-- 成功登记之后每条记录仍满足记录级不变式 -/
theorem records_inv_of_insert_ok (t : Table R) (k : Nat) (r : R) (inv : R → Prop)
    (hinv : t.RecordsInv inv) (hr : inv r) (h : (t.insert k r).2 = .ok) :
    (t.insert k r).1.RecordsInv inv := by
  intro p hp
  rw [records_of_insert_ok t k r h] at hp
  rcases List.mem_cons.mp hp with hp | hp
  · subst hp
    exact hr
  · exact hinv p hp

/-- 把键 k 的记录过滤掉之后查不到 k -/
theorem lookupList_filter_ne (l : List (Nat × R)) (k : Nat) :
    lookupList (l.filter (fun p => p.1 != k)) k = none := by
  induction l with
  | nil => rfl
  | cons p rest ih =>
    by_cases hb : (p.1 == k) = true
    · have hf : (p.1 != k) = false := by
        change (!(p.1 == k)) = false
        rw [hb]
        rfl
      simp [hf, ih]
    · have hbf : (p.1 == k) = false := Bool.eq_false_iff.mpr hb
      have ht : (p.1 != k) = true := by
        change (!(p.1 == k)) = true
        rw [hbf]
        rfl
      simp [ht, lookupList_cons, hbf, ih]

/-- 删掉键之后查不到它 -/
theorem get_del_self (t : Table R) (k : Nat) : (t.del k).get k = none := by
  unfold del get
  exact lookupList_filter_ne t.records k

/-- 删掉键之后它不在表里 -/
theorem has_del_self (t : Table R) (k : Nat) : (t.del k).has k = false := by
  rw [has, ← lookup_none_iff_has_false]
  simpa [get] using get_del_self t k

/-- 删一条记录不会让表变大 -/
theorem size_del_le (t : Table R) (k : Nat) : (t.del k).size ≤ t.size := by
  unfold del size
  exact List.length_filter_le _ _

/-! ### 原地更新、删除与表内转移 -/

/-- 加过键的表里，替换后的列表还能查到这条记录 -/
theorem lookupList_map_put (l : List (Nat × R)) (k : Nat) (r : R)
    (h : hasList l k = true) :
    lookupList (l.map (fun p => if p.1 == k then (k, r) else p)) k = some r := by
  induction l with
  | nil => simp at h
  | cons p rest ih =>
    by_cases hpk : (p.1 == k) = true
    · have h1 : p.1 = k := beq_iff_eq.mp hpk
      simp [List.map_cons, h1, lookupList_cons]
    · have h1 : ¬ p.1 = k := fun hh => hpk (beq_iff_eq.mpr hh)
      have hrest : hasList rest k = true := by
        simpa [hasList_cons, hpk] using h
      simpa [List.map_cons, h1, lookupList_cons] using ih hrest

/-- 写一条记录之后按键查到的就是刚写的那条 -/
theorem get_put_self (t : Table R) (k : Nat) (r : R) : (t.put k r).get k = some r := by
  unfold put get
  by_cases hh : t.has k = true
  · simp only [hh, ite_true]
    exact lookupList_map_put t.records k r hh
  · simp [hh, lookupList_cons]

/-- 键已经在表里时，写记录不改键表 -/
theorem keys_put_of_has (t : Table R) (k : Nat) (r : R) (h : t.has k = true) :
    (t.put k r).keys = t.keys := by
  unfold keys put
  simp only [h, ite_true, List.map_map]
  apply List.map_congr_left
  intro p _
  simp only [Function.comp]
  by_cases hpk : (p.1 == k) = true
  · simp [beq_iff_eq.mp hpk]
  · simp [hpk]

/-- 键已经在表里时，写记录不改记录数 -/
theorem size_put_of_has (t : Table R) (k : Nat) (r : R) (h : t.has k = true) :
    (t.put k r).size = t.size := by
  unfold size put
  simp only [h, ite_true]
  exact List.length_map _

/-- 表里查到的记录满足记录级不变式 -/
theorem records_inv_get (t : Table R) (k : Nat) (s : R) (inv : R → Prop)
    (hinv : t.RecordsInv inv) (h : t.get k = some s) : inv s := by
  unfold RecordsInv at hinv
  exact hinv (k, s) (mem_of_lookup h)

/-- 写一条满足不变式的记录，表的记录级不变式保持 -/
theorem records_inv_put (t : Table R) (k : Nat) (r : R) (inv : R → Prop)
    (hinv : t.RecordsInv inv) (hr : inv r) : (t.put k r).RecordsInv inv := by
  unfold RecordsInv at hinv ⊢
  unfold put
  by_cases hh : t.has k = true
  · simp only [hh, ite_true]
    intro p hp
    obtain ⟨q, hq, rfl⟩ := List.mem_map.mp hp
    by_cases hqk : (q.1 == k) = true
    · simpa [hqk] using hr
    · simpa [hqk] using hinv q hq
  · simp only [hh]
    intro p hp
    rcases List.mem_cons.mp hp with hp | hp
    · rw [hp]
      exact hr
    · exact hinv p hp

/-- 删记录不破坏记录级不变式 -/
theorem records_inv_del (t : Table R) (k : Nat) (inv : R → Prop)
    (hinv : t.RecordsInv inv) : (t.del k).RecordsInv inv := by
  unfold RecordsInv at hinv ⊢
  unfold del
  intro p hp
  exact hinv p (List.mem_filter.mp hp).1

/-- 删记录不会让键重复 -/
theorem keys_unique_del (t : Table R) (k : Nat) (h : t.KeysUnique) : (t.del k).KeysUnique := by
  unfold KeysUnique keys at h ⊢
  have hsub : ((t.del k).records.map Prod.fst).Sublist (t.records.map Prod.fst) := by
    have hr : (t.del k).records = List.filter (fun p => p.1 != k) t.records := rfl
    rw [hr]
    exact List.Sublist.map Prod.fst List.filter_sublist
  exact List.Sublist.nodup hsub h

/-- 删掉一个键不影响别的键 -/
theorem get_del_ne (t : Table R) {k j : Nat} (h : j ≠ k) : (t.del k).get j = t.get j := by
  unfold del get
  induction t.records with
  | nil => rfl
  | cons p rest ih =>
    by_cases hpk : (p.1 == k) = true
    · have hp1 : p.1 = k := beq_iff_eq.mp hpk
      have hne : (p.1 != k) = false := by
        change (!(p.1 == k)) = false
        rw [hpk]
        rfl
      have hpj : (p.1 == j) = false := by
        cases hh : (p.1 == j) with
        | false => rfl
        | true =>
          have : p.1 = j := beq_iff_eq.mp hh
          rw [hp1] at this
          exact absurd this.symm h
      simp only [List.filter_cons, hne, Bool.false_eq_true, ite_false, lookupList_cons, hpj]
      exact ih
    · have hbf : (p.1 == k) = false := Bool.eq_false_iff.mpr hpk
      have ht : (p.1 != k) = true := by
        change (!(p.1 == k)) = true
        rw [hbf]
        rfl
      simp only [List.filter_cons, ht, ite_true, lookupList_cons]
      by_cases hpj : (p.1 == j) = true
      · simp [hpj]
      · simp [hpj, ih]

/-- 写记录不改表的容量 -/
theorem cap_put (t : Table R) (k : Nat) (r : R) : (t.put k r).cap = t.cap := by
  unfold put
  split <;> rfl

/-- 删记录不改表的容量 -/
theorem cap_del (t : Table R) (k : Nat) : (t.del k).cap = t.cap := rfl

/-- 登记记录不改表的容量 -/
theorem cap_insert (t : Table R) (k : Nat) (r : R) : (t.insert k r).1.cap = t.cap := by
  unfold insert
  by_cases hh : t.has k = true
  · simp [hh]
  · by_cases hf : t.size ≥ t.cap
    · simp [hh, hf]
    · simp [hh, hf]

/-- 对表里的一条记录做转移：记录不在表里时判定码是 unknown -/
def step (t : Table R) (k : Nat) (f : R → R × Code) : Table R × Code :=
  match t.get k with
  | none => (t, .unknown)
  | some s => (t.put k (f s).1, (f s).2)

/-- 表里没有这个键时，表内转移返回 unknown 且不改表 -/
theorem step_none (t : Table R) (k : Nat) (f : R → R × Code) (h : t.get k = none) :
    step t k f = (t, .unknown) := by
  simp [step, h]

/-- 表里有这个键时，表内转移就是更新那一条记录 -/
theorem step_some (t : Table R) (k : Nat) (f : R → R × Code) (s : R)
    (h : t.get k = some s) : step t k f = (t.put k (f s).1, (f s).2) := by
  simp [step, h]

/-- 表内转移保持记录级不变式，前提是转移函数保持它 -/
theorem step_records_inv (t : Table R) (k : Nat) (f : R → R × Code) (inv : R → Prop)
    (hinv : t.RecordsInv inv) (hf : ∀ s, inv s → inv (f s).1) :
    (step t k f).1.RecordsInv inv := by
  unfold step
  cases h : t.get k with
  | none => exact hinv
  | some s =>
    have hs : inv s := records_inv_get t k s inv hinv h
    exact records_inv_put t k (f s).1 inv hinv (hf s hs)

/-- 表内转移不改表之外的内容：键不重复保持 -/
theorem step_keys_unique (t : Table R) (k : Nat) (f : R → R × Code) (h : t.KeysUnique) :
    (step t k f).1.KeysUnique := by
  unfold step
  cases hg : t.get k with
  | none => exact h
  | some s =>
    have hh : t.has k = true := has_of_lookup hg
    unfold KeysUnique at h ⊢
    rw [keys_put_of_has t k (f s).1 hh]
    exact h

/-- 更新已有键时表内转移不改变记录数 -/
theorem step_size_le_cap (t : Table R) (k : Nat) (f : R → R × Code) (hcap : t.size ≤ t.cap) :
    (step t k f).1.size ≤ (step t k f).1.cap := by
  unfold step
  cases hg : t.get k with
  | none => exact hcap
  | some s =>
    have hh : t.has k = true := has_of_lookup hg
    dsimp only
    rw [size_put_of_has t k (f s).1 hh, cap_put]
    exact hcap

/-- 条件成立时才删掉记录：返回新表与是否删除 -/
def forgetIf (t : Table R) (k : Nat) (cond : R → Bool) : Table R × Bool :=
  match t.get k with
  | some s => if cond s then (t.del k, true) else (t, false)
  | none => (t, false)

/-- 删除确实发生时：记录在表里、满足条件，而且删的就是那一条 -/
theorem forgetIf_true (t : Table R) (k : Nat) (cond : R → Bool)
    (h : (forgetIf t k cond).2 = true) :
    ∃ s, t.get k = some s ∧ cond s = true ∧ (forgetIf t k cond).1 = t.del k := by
  cases hg : t.get k with
  | none =>
    simp [forgetIf, hg] at h
  | some s =>
    by_cases hc : cond s = true
    · refine ⟨s, rfl, hc, ?_⟩
      simp [forgetIf, hg, hc]
    · simp [forgetIf, hg, hc] at h

/-- 没有删除时表不变 -/
theorem forgetIf_false_keeps (t : Table R) (k : Nat) (cond : R → Bool)
    (h : (forgetIf t k cond).2 = false) : (forgetIf t k cond).1 = t := by
  cases hg : t.get k with
  | none => simp [forgetIf, hg]
  | some s =>
    by_cases hc : cond s = true
    · simp [forgetIf, hg, hc] at h
    · simp [forgetIf, hg, hc]

/-- 删除之后这个键查不到 -/
theorem forgetIf_dels_self (t : Table R) (k : Nat) (cond : R → Bool)
    (h : (forgetIf t k cond).2 = true) : (forgetIf t k cond).1.get k = none := by
  obtain ⟨s, _, _, hdel⟩ := forgetIf_true t k cond h
  rw [hdel]
  exact get_del_self t k

/-- 删除不会让表变大 -/
theorem forgetIf_size_le (t : Table R) (k : Nat) (cond : R → Bool) :
    (forgetIf t k cond).1.size ≤ t.size := by
  cases hg : t.get k with
  | none => simp [forgetIf, hg]
  | some s =>
    by_cases hc : cond s = true
    · have hres : (forgetIf t k cond).1 = t.del k := by simp [forgetIf, hg, hc]
      rw [hres]
      exact size_del_le t k
    · simp [forgetIf, hg, hc]

/-- 删除只影响目标键，别的键照旧 -/
theorem forgetIf_keeps_other (t : Table R) (k j : Nat) (cond : R → Bool) (h : j ≠ k) :
    (forgetIf t k cond).1.get j = t.get j := by
  cases hg : t.get k with
  | none => simp [forgetIf, hg]
  | some s =>
    by_cases hc : cond s = true
    · have hres : (forgetIf t k cond).1 = t.del k := by simp [forgetIf, hg, hc]
      rw [hres]
      exact get_del_ne t h
    · simp [forgetIf, hg, hc]

/-! ### 保持三条表级不变式的辅助引理 -/

/-- 登记失败时表不变，失败原因是重复键或满表 -/
theorem insert_not_ok_eq (t : Table R) (k : Nat) (r : R)
    (h : (t.insert k r).2 ≠ .ok) : (t.insert k r).1 = t := by
  by_cases hh : t.has k = true
  · simp [insert, hh]
  · by_cases hf : t.size ≥ t.cap
    · simp [insert, hh, hf]
    · simp [insert, hh, hf] at h

/-- 登记一条满足记录不变式的记录保持三条表级不变式 -/
theorem insert_keeps (t : Table R) (k : Nat) (r : R) (inv : R → Prop)
    (hcap : t.size ≤ t.cap) (hu : t.KeysUnique) (hinv : t.RecordsInv inv) (hr : inv r) :
    (t.insert k r).1.size ≤ (t.insert k r).1.cap ∧ (t.insert k r).1.KeysUnique ∧
      (t.insert k r).1.RecordsInv inv := by
  by_cases hok : (t.insert k r).2 = .ok
  · exact ⟨size_le_cap_of_insert_ok t k r hcap hok,
      keys_unique_of_insert_ok t k r hu hok,
      records_inv_of_insert_ok t k r inv hinv hr hok⟩
  · have heq : (t.insert k r).1 = t := insert_not_ok_eq t k r hok
    rw [heq]
    exact ⟨hcap, hu, hinv⟩

/-- 键已经在表里时，写记录保持三条表级不变式，不会多出一条记录 -/
theorem put_keeps (t : Table R) (k : Nat) (r : R) (inv : R → Prop)
    (hcap : t.size ≤ t.cap) (hu : t.KeysUnique) (hinv : t.RecordsInv inv)
    (hr : inv r) (hh : t.has k = true) :
    (t.put k r).size ≤ (t.put k r).cap ∧ (t.put k r).KeysUnique ∧
      (t.put k r).RecordsInv inv := by
  refine ⟨?_, ?_, records_inv_put t k r inv hinv hr⟩
  · rw [size_put_of_has t k r hh, cap_put]
    exact hcap
  · unfold KeysUnique at hu ⊢
    rw [keys_put_of_has t k r hh]
    exact hu

/-- 表内对一条记录做转移保持三条表级不变式，前提是转移函数保持记录不变式 -/
theorem step_keeps (t : Table R) (k : Nat) (f : R → R × Code) (inv : R → Prop)
    (hcap : t.size ≤ t.cap) (hu : t.KeysUnique) (hinv : t.RecordsInv inv)
    (hf : ∀ s, inv s → inv (f s).1) :
    (step t k f).1.size ≤ (step t k f).1.cap ∧ (step t k f).1.KeysUnique ∧
      (step t k f).1.RecordsInv inv :=
  ⟨step_size_le_cap t k f hcap, step_keys_unique t k f hu, step_records_inv t k f inv hinv hf⟩

/-- 条件删除保持三条表级不变式 -/
theorem forgetIf_keeps (t : Table R) (k : Nat) (cond : R → Bool) (inv : R → Prop)
    (hcap : t.size ≤ t.cap) (hu : t.KeysUnique) (hinv : t.RecordsInv inv) :
    (forgetIf t k cond).1.size ≤ (forgetIf t k cond).1.cap ∧
      (forgetIf t k cond).1.KeysUnique ∧ (forgetIf t k cond).1.RecordsInv inv := by
  by_cases hd : (forgetIf t k cond).2 = true
  · obtain ⟨s, _, _, hdel⟩ := forgetIf_true t k cond hd
    rw [hdel]
    refine ⟨?_, keys_unique_del t k hu, records_inv_del t k inv hinv⟩
    have h1 := size_del_le t k
    have h2 := cap_del t k
    omega
  · have hfalse : (forgetIf t k cond).2 = false := Bool.eq_false_iff.mpr hd
    have heq : (forgetIf t k cond).1 = t := forgetIf_false_keeps t k cond hfalse
    rw [heq]
    exact ⟨hcap, hu, hinv⟩

end Table

end AgentxxVerify
