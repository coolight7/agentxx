/-
共用定义：槽位下标与代次、槽位表更新、判定码。

所有受检模块的 Lean 模型都只依赖 Lean 4 核心库。模型里的"槽位表"是
`Fin Cap → Slot`（Cap 是固定的模型容量），原因是 `List.find?` 一类的枚举在
证明里需要逐项判定；容量本身不影响结论——`declare` 满表拒绝、代次只增
这两条对任意 Cap 成立（见各模块的 `*_full` / `*_generation` 定理）。
-/

namespace AgentxxVerify

/-- 模型里的槽位容量（C++ 侧是可配置的容量，默认值见各模块头文件）。 -/
abbrev Cap : Nat := 4

/-- 函数式槽位表更新：只改第 `i` 项。 -/
def upd {α : Type} {β : Type} [DecidableEq α] (f : α → β) (i : α) (v : β) : α → β :=
  fun j => if j = i then v else f j

@[simp] theorem upd_self {α β : Type} [DecidableEq α] (f : α → β) (i : α) (v : β) :
    upd f i v i = v := by simp [upd]

@[simp] theorem upd_ne {α β : Type} [DecidableEq α] (f : α → β) {i j : α} (h : j ≠ i) (v : β) :
    upd f i v j = f j := by simp [upd, h]

/-- 受检模块共用的判定码。 -/
inductive Code
  | ok
  | full           -- 槽位已满
  | staleToken     -- 槽位空闲 / 代次不符 / 下标越界
  | wrongPhase     -- 当前阶段不接受该转移
  | wrongEpoch     -- 轮次代次不符（取消之后旧凭据）
  | stepMismatch   -- 步骤号不符
  | missingCalls   -- 还有未到终态的调用
  | duplicate
  | unknown
  | stale
  | noSuchItem
  | notAllowed
  | canceled
  | cycle          -- 依赖图成环（找不到拓扑序）
  | notDrained     -- 还有未归还的租约（清理未完成）
  | pairingBroken  -- 工具调用与结果的配对不完整（压缩切到了未配对的位置）
  deriving DecidableEq, Repr

end AgentxxVerify
