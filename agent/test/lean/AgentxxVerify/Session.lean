import AgentxxVerify.Common

/-!
SessionModule：会话日志的序号与提交、写入代次、轮次与步骤的开闭顺序、工具配对、
压缩事务、流式定稿与收件箱认领。

对应的 C++ 头文件是 `agent/lib/include/agentxx/verify/session_module.h`：

| Lean               | C++                                      |
|--------------------|------------------------------------------|
| `State`            | `verify::SessionRecord`                  |
| `openSession`      | `SessionModule::open`                    |
| `prepare`          | `SessionModule::prepare_append`          |
| `commit`           | `SessionModule::commit`                  |
| `release`          | `SessionModule::release`                 |
| `cancel`           | `SessionModule::cancel`                  |
| `beginTurn`        | `SessionModule::begin_turn`              |
| `startStep`        | `SessionModule::start_step`              |
| `endStep`          | `SessionModule::end_step`                |
| `endTurn`          | `SessionModule::end_turn`                |
| `declareTool`      | `SessionModule::declare_tool`            |
| `settleTool`       | `SessionModule::settle_tool`             |
| `compactionBegin`  | `SessionModule::compaction_begin`        |
| `compactionCommit` | `SessionModule::compaction_commit`       |
| `compactionAbort`  | `SessionModule::compaction_abort`        |
| `streamBegin`      | `SessionModule::stream_begin`            |
| `streamChunk`      | `SessionModule::stream_chunk`            |
| `streamFinalize`   | `SessionModule::stream_finalize`         |
| `streamAbort`      | `SessionModule::stream_abort`            |
| `claimInput`       | `SessionModule::claim_input`             |
| `commitClaim`      | `SessionModule::commit_claim`            |
| `dropClaim`        | `SessionModule::drop_claim`              |
| `openInterrupt`    | `SessionModule::open_interrupt`          |
| `resolveInterrupt` | `SessionModule::resolve_interrupt`       |

证明的性质：

- `prepare_last_seq_mono` / `commit_needs_pending` / `commit_once` /
  `commit_advances`：日志序号只增；只有准备过的区间能提交，而且只提交一次；
- `cancel_advances_epoch` / `old_epoch_refused`：取消推进写入代次，旧代次的授权全部拒绝，
  判定码为 `wrongEpoch`；
- `begin_turn_single_lane` / `start_step_needs_open_turn` / `end_step_needs_pairing` /
  `end_turn_needs_closed_step`：同一时刻一轮、一步；步骤结束要求工具配对完整；
- `settle_needs_declared`：没有声明的调用不能结算；
- `compaction_commit_needs_safe_cut` / `compaction_commit_rewrites_usage` /
  `compaction_commit_once` / `compaction_begin_single`：压缩提交不切开未配对的调用，
  提交后改写用量，同一时刻只有一个压缩事务；
- `stream_chunk_keeps_seq` / `stream_finalize_once` / `stream_finalize_advances`：
  流式分块不占日志序号，定稿只成功一次，并且推进序号；
- `claim_once` / `commit_claim_once` / `claim_keeps_promoted` / `commit_promotes`：
  收件箱认领一次、提交一次；认领本身不改变已提交条数，提交才把认领的条目记入终态；
- `open_interrupt_needs_epoch` / `open_interrupt_single` / `resolve_interrupt_once` /
  `cancel_stales_interrupt`：中断询问占当前代次的一个位置，同时只有一个；应答要带编号
  与代次而且只成功一次；取消清掉位置并推进代次，迟到的应答被判 `stale`。

说明：待确认输入跨轮次结转等转移不在本模型里。C++ 侧的 `SessionModule` 同样只放纯状态
转移，其余留给调用方。
-/

namespace AgentxxVerify.Session

/-- 一个会话的状态，字段与 C++ 的 `verify::SessionRecord` 同名 -/
structure State where
  /-- 已分配的日志序号上限 -/
  lastSeq       : Nat := 0
  /-- 已提交的日志序号 -/
  committedSeq  : Nat := 0
  /-- 是否有一个已经准备、还没提交的追加 -/
  pending       : Bool := false
  /-- 已准备的追加条数 -/
  pendingCount  : Nat := 0
  /-- 写入代次：取消时加一，旧代次的授权全部作废 -/
  writerEpoch   : Nat := 0
  /-- 是否有一轮在进行 -/
  turnActive    : Bool := false
  /-- 这一轮的代次 -/
  turnEpoch     : Nat := 0
  /-- 这一轮的步骤号 -/
  turnStep      : Nat := 0
  /-- 当前步骤是否开着 -/
  stepOpen      : Bool := false
  /-- 本步已声明的工具调用数 -/
  callsDeclared : Nat := 0
  /-- 本步已有终态结果的工具调用数 -/
  callsSettled  : Nat := 0
  /-- 是否有一个进行中的压缩事务 -/
  compacting    : Bool := false
  /-- 压缩事务的 cut 位置 -/
  compactCut    : Nat := 0
  /-- 压缩事务覆盖到的位置 -/
  compactSpan   : Nat := 0
  /-- 日志里是否有一个还没配对的工具调用 -/
  hasOpenPair   : Bool := false
  /-- 未配对调用的位置 -/
  openPairAt    : Nat := 0
  /-- 当前记录的用量，压缩提交后改写 -/
  usage         : Nat := 0
  /-- 是否有一个打开的流式输出 -/
  streamOpen    : Bool := false
  /-- 已经收到的分块数 -/
  streamChunks  : Nat := 0
  /-- 收件箱里等待认领的条目数 -/
  inboxQueued   : Nat := 0
  /-- 已认领、还没提交的条目数 -/
  inboxClaimed  : Nat := 0
  /-- 已提交的条目数，这些条目已经到终态 -/
  inboxPromoted : Nat := 0
  /-- 是否有一个还没提交的认领 -/
  claimOpen     : Bool := false
  /-- 认领代次，每认领一次加一 -/
  claimGen      : Nat := 0
  /-- 是否有一个等着应答的中断询问 -/
  interruptOpen : Bool := false
  /-- 这条询问的请求编号 -/
  interruptId   : Nat := 0
  /-- 这条询问所属的写入代次 -/
  interruptEpoch : Nat := 0
  deriving DecidableEq, Repr

/-- 加载完成后的初始状态 -/
def State.init : State := {}

/-! ### 打开：采用库里记录的进度 -/

/-- 打开会话：采用库里记录的写入代次、已分配序号与已提交序号。
    代次不能倒退、已提交序号不能回退、最后序号不能小于已提交序号。 -/
def openSession (s : State) (epoch last committed : Nat) : State × Code :=
  if epoch < s.writerEpoch ∨ last < committed ∨ committed < s.committedSeq then (s, .wrongEpoch)
  else ({ s with writerEpoch := epoch, lastSeq := last, committedSeq := committed }, .ok)

/-- 打开成功后采用给定的代次与序号。 -/
theorem open_adopts (s : State) (epoch last committed : Nat)
    (h : (openSession s epoch last committed).2 = .ok) :
    (openSession s epoch last committed).1.writerEpoch = epoch ∧
      (openSession s epoch last committed).1.lastSeq = last ∧
      (openSession s epoch last committed).1.committedSeq = committed := by
  unfold openSession at h ⊢
  by_cases hbad : epoch < s.writerEpoch ∨ last < committed ∨ committed < s.committedSeq
  · simp [hbad] at h
  · simp [hbad]

/-- 代次比当前旧时拒绝打开，判定码为 `wrongEpoch`。 -/
theorem open_refuses_stale_epoch (s : State) (epoch last committed : Nat)
    (h : epoch < s.writerEpoch) : (openSession s epoch last committed).2 = .wrongEpoch := by
  unfold openSession
  have hbad : epoch < s.writerEpoch ∨ last < committed ∨ committed < s.committedSeq :=
    Or.inl h
  simp [hbad]

/-- 最后序号小于已提交序号时拒绝打开，判定码为 `wrongEpoch`。 -/
theorem open_refuses_bad_progress (s : State) (epoch last committed : Nat)
    (h : last < committed) : (openSession s epoch last committed).2 = .wrongEpoch := by
  unfold openSession
  have hbad : epoch < s.writerEpoch ∨ last < committed ∨ committed < s.committedSeq :=
    Or.inr (Or.inl h)
  simp [hbad]

/-- 已提交序号回退时拒绝打开，判定码为 `wrongEpoch`。 -/
theorem open_refuses_rewind (s : State) (epoch last committed : Nat)
    (h : committed < s.committedSeq) : (openSession s epoch last committed).2 = .wrongEpoch := by
  unfold openSession
  have hbad : epoch < s.writerEpoch ∨ last < committed ∨ committed < s.committedSeq :=
    Or.inr (Or.inr h)
  simp [hbad]

/-! ### 日志：序号、准备与提交 -/

/-- 准备一段连续追加：没有正在准备的追加、条数大于零 -/
def prepare (s : State) (count : Nat) : State × Code :=
  if s.pending then (s, .wrongPhase)
  else if count = 0 then (s, .wrongPhase)
  else
    ({ s with pending := true, pendingCount := count,
               lastSeq := max s.lastSeq (s.committedSeq + count) }, .ok)

/-- 提交准备过的追加：条数要对，而且只能提交一次 -/
def commit (s : State) (count : Nat) : State × Code :=
  if s.pending then
    if s.pendingCount = count then
      if 0 < count then
        ({ s with pending := false, pendingCount := 0,
                   committedSeq := s.committedSeq + count }, .ok)
      else (s, .staleToken)
    else (s, .staleToken)
  else (s, .staleToken)

/-- 归还准备过但没有提交的追加 -/
def release (s : State) : State × Code :=
  if s.pending then ({ s with pending := false, pendingCount := 0 }, .ok)
  else (s, .stale)

/-- 取消：推进写入代次，结束进行中的轮次与流式输出，清掉中断询问位置 -/
def cancel (s : State) : State :=
  { s with writerEpoch := s.writerEpoch + 1, turnActive := false, stepOpen := false,
           callsDeclared := 0, callsSettled := 0, streamOpen := false,
           interruptOpen := false }

/-! ### 轮次与步骤 -/

/-- 开始一轮：代次要对，当前没有进行中的轮次 -/
def beginTurn (s : State) (epoch : Nat) : State × Code :=
  if epoch = s.writerEpoch then
    if s.turnActive = false then
      ({ s with turnActive := true, turnEpoch := epoch, turnStep := 0, stepOpen := false,
                 callsDeclared := 0, callsSettled := 0, hasOpenPair := false }, .ok)
    else (s, .wrongPhase)
  else (s, .wrongEpoch)

/-- 开始一步：轮次进行中，上一步已经结束 -/
def startStep (s : State) (epoch : Nat) : State × Code :=
  if epoch = s.writerEpoch then
    if s.turnActive = true ∧ s.stepOpen = false then
      ({ s with turnStep := s.turnStep + 1, stepOpen := true,
                 callsDeclared := 0, callsSettled := 0, hasOpenPair := false }, .ok)
    else (s, .wrongPhase)
  else (s, .wrongEpoch)

/-- 结束一步：步骤开着，并且本步声明的工具调用都已有终态结果 -/
def endStep (s : State) (epoch : Nat) : State × Code :=
  if epoch = s.writerEpoch then
    if s.turnActive = true ∧ s.stepOpen = true then
      if s.callsDeclared = s.callsSettled then
        ({ s with stepOpen := false, hasOpenPair := false }, .ok)
      else (s, .missingCalls)
    else (s, .wrongPhase)
  else (s, .wrongEpoch)

/-- 结束一轮：没有开着的步骤 -/
def endTurn (s : State) (epoch : Nat) : State × Code :=
  if epoch = s.writerEpoch then
    if s.turnActive = true ∧ s.stepOpen = false then ({ s with turnActive := false }, .ok)
    else (s, .wrongPhase)
  else (s, .wrongEpoch)

/-- 声明一个工具调用：步骤开着，代次要对；同时记录未配对调用的位置 -/
def declareTool (s : State) (epoch : Nat) : State × Code :=
  if epoch = s.writerEpoch then
    if s.turnActive = true ∧ s.stepOpen = true then
      ({ s with callsDeclared := s.callsDeclared + 1,
                 hasOpenPair := true, openPairAt := s.lastSeq }, .ok)
    else (s, .wrongPhase)
  else (s, .wrongEpoch)

/-- 结算一个工具调用：只有声明过、还没结算的才能结算；全部结算后清除未配对标记 -/
def settleTool (s : State) (epoch : Nat) : State × Code :=
  if epoch = s.writerEpoch then
    if s.turnActive = true ∧ s.stepOpen = true then
      if s.callsSettled < s.callsDeclared then
        ({ s with callsSettled := s.callsSettled + 1,
                   hasOpenPair := decide (s.callsSettled + 1 < s.callsDeclared) }, .ok)
      else (s, .wrongPhase)
    else (s, .wrongPhase)
  else (s, .wrongEpoch)

/-! ### 压缩事务 -/

/-- 压缩的 cut 不切开未配对的工具调用：没有未配对调用，或者 cut 不晚于它的位置 -/
abbrev cutSafe (s : State) (cut : Nat) : Prop :=
  s.hasOpenPair = false ∨ cut ≤ s.openPairAt

/-- 开始一个压缩事务：同一时刻只有一个 -/
def compactionBegin (s : State) (cut spanEnd : Nat) : State × Code :=
  if s.compacting then (s, .wrongPhase)
  else ({ s with compacting := true, compactCut := cut, compactSpan := spanEnd }, .ok)

/-- 提交压缩事务：cut 不能切开未配对的调用；提交后改写用量 -/
def compactionCommit (s : State) (cut spanEnd newUsage : Nat) : State × Code :=
  if s.compacting = true ∧ s.compactCut = cut ∧ s.compactSpan = spanEnd then
    if cutSafe s cut then ({ s with compacting := false, usage := newUsage }, .ok)
    else (s, .pairingBroken)
  else (s, .stale)

/-- 放弃压缩事务 -/
def compactionAbort (s : State) : State × Code :=
  if s.compacting then ({ s with compacting := false }, .ok)
  else (s, .stale)

/-! ### 流式输出 -/

/-- 打开流式输出：一次只能开一个 -/
def streamBegin (s : State) : State × Code :=
  if s.streamOpen then (s, .duplicate)
  else ({ s with streamOpen := true, streamChunks := 0 }, .ok)

/-- 收到一个分块：只累计，不改日志序号 -/
def streamChunk (s : State) : State × Code :=
  if s.streamOpen then ({ s with streamChunks := s.streamChunks + 1 }, .ok)
  else (s, .wrongPhase)

/-- 定稿：结束流式输出，为整条消息准备一个日志序号 -/
def streamFinalize (s : State) : State × Code :=
  if s.streamOpen then
    if s.pending then (s, .wrongPhase)
    else
      ({ s with streamOpen := false, pending := true, pendingCount := 1,
                 lastSeq := max s.lastSeq (s.committedSeq + 1) }, .ok)
  else (s, .stale)

/-- 放弃流式输出：不占日志序号 -/
def streamAbort (s : State) : State × Code :=
  if s.streamOpen then ({ s with streamOpen := false }, .ok)
  else (s, .stale)

/-! ### 收件箱 -/

/-- 收件箱里新来一批等待认领的条目 -/
def enqueueInput (s : State) (count : Nat) : State × Code :=
  if count = 0 then (s, .wrongPhase)
  else ({ s with inboxQueued := s.inboxQueued + count }, .ok)

/-- 认领收件箱里等待的条目：一次只能有一个进行中的认领 -/
def claimInput (s : State) : State × Code :=
  if s.claimOpen then (s, .wrongPhase)
  else if s.inboxQueued = 0 then (s, .noSuchItem)
  else
    ({ s with claimOpen := true, claimGen := s.claimGen + 1,
               inboxClaimed := s.inboxClaimed + s.inboxQueued, inboxQueued := 0 }, .ok)

/-- 提交认领：认领的条目进入已提交的终态 -/
def commitClaim (s : State) : State × Code :=
  if s.claimOpen then
    ({ s with claimOpen := false, inboxPromoted := s.inboxPromoted + s.inboxClaimed,
               inboxClaimed := 0 }, .ok)
  else (s, .stale)

/-- 放弃认领：认领的条目被丢弃 -/
def dropClaim (s : State) : State × Code :=
  if s.claimOpen then ({ s with claimOpen := false, inboxClaimed := 0 }, .ok)
  else (s, .stale)

/-! ### 中断询问 -/

/-- 开一个中断询问位置：代次要是当前的，同一时刻只有一个 -/
def openInterrupt (s : State) (id epoch : Nat) : State × Code :=
  if epoch ≠ s.writerEpoch then (s, .wrongEpoch)
  else if s.interruptOpen then (s, .wrongPhase)
  else ({ s with interruptOpen := true, interruptId := id, interruptEpoch := epoch }, .ok)

/-- 应答一个中断询问：编号与代次都要对，而且只成功一次；取消之后迟到的应答返回 stale -/
def resolveInterrupt (s : State) (id epoch : Nat) : State × Code :=
  if s.interruptOpen = true then
    if id = s.interruptId ∧ epoch = s.writerEpoch ∧ epoch = s.interruptEpoch then
      ({ s with interruptOpen := false }, .ok)
    else (s, .stale)
  else (s, .stale)

/-! ### 安全性质：日志 -/

/-- 日志序号只增不减。 -/
theorem prepare_last_seq_mono (s : State) (count : Nat) :
    s.lastSeq ≤ (prepare s count).1.lastSeq := by
  unfold prepare
  by_cases hp : s.pending = true
  · simp [hp]
  · by_cases hc : count = 0
    · simp [hp, hc]
    · simp only [hp, hc, ite_false]
      exact Nat.le_max_left _ _

/-- 准备追加不改动已提交序号。 -/
theorem prepare_keeps_committed (s : State) (count : Nat) :
    (prepare s count).1.committedSeq = s.committedSeq := by
  unfold prepare
  by_cases hp : s.pending = true
  · simp [hp]
  · by_cases hc : count = 0
    · simp [hp, hc]
    · simp [hp, hc]

/-- 准备过的追加没提交之前，不能再准备第二个。 -/
theorem prepare_twice_refused (s : State) (count : Nat)
    (h : (prepare s count).2 = .ok) (count2 : Nat) :
    (prepare (prepare s count).1 count2).2 ≠ .ok := by
  unfold prepare at h ⊢
  by_cases hp : s.pending = true
  · simp [hp] at h
  · by_cases hc : count = 0
    · simp [hp, hc] at h
    · simp [hp, hc]

/-- 只有准备过的追加才能提交。 -/
theorem commit_needs_pending (s : State) (count : Nat)
    (h : (commit s count).2 = .ok) : s.pending = true := by
  unfold commit at h
  by_cases hp : s.pending = true
  · exact hp
  · simp [hp] at h

/-- 提交只成功一次。 -/
theorem commit_once (s : State) (count : Nat) (h : (commit s count).2 = .ok)
    (count2 : Nat) : (commit (commit s count).1 count2).2 ≠ .ok := by
  unfold commit at h ⊢
  by_cases hp : s.pending = true
  · by_cases hc : s.pendingCount = count
    · by_cases hpos : 0 < count
      · simp [hp, hc, hpos]
      · simp [hp, hc, hpos] at h
    · simp [hp, hc] at h
  · simp [hp] at h

/-- 提交让已提交序号前进。 -/
theorem commit_advances (s : State) (count : Nat) (h : (commit s count).2 = .ok) :
    s.committedSeq < (commit s count).1.committedSeq := by
  unfold commit at h ⊢
  by_cases hp : s.pending = true
  · by_cases hc : s.pendingCount = count
    · by_cases hpos : 0 < count
      · simp [hp, hc, hpos]
      · simp [hp, hc, hpos] at h
    · simp [hp, hc] at h
  · simp [hp] at h

/-! ### 安全性质：写入代次 -/

/-- 取消推进写入代次。 -/
theorem cancel_advances_epoch (s : State) : s.writerEpoch < (cancel s).writerEpoch := by
  unfold cancel
  simp

/-- 取消结束进行中的轮次。 -/
theorem cancel_clears_turn (s : State) : (cancel s).turnActive = false := by
  unfold cancel
  simp

/-- 取消之后，旧代次开始轮次被拒，判定码为 `wrongEpoch`。 -/
theorem old_epoch_refused_begin_turn (s : State) :
    (beginTurn (cancel s) s.writerEpoch).2 = .wrongEpoch := by
  unfold beginTurn cancel
  simp

/-- 取消之后，旧代次开始步骤被拒，判定码为 `wrongEpoch`。 -/
theorem old_epoch_refused_start_step (s : State) :
    (startStep (cancel s) s.writerEpoch).2 = .wrongEpoch := by
  unfold startStep cancel
  simp

/-- 取消之后，旧代次结束步骤被拒，判定码为 `wrongEpoch`。 -/
theorem old_epoch_refused_end_step (s : State) :
    (endStep (cancel s) s.writerEpoch).2 = .wrongEpoch := by
  unfold endStep cancel
  simp

/-- 取消之后，旧代次结束轮次被拒，判定码为 `wrongEpoch`。 -/
theorem old_epoch_refused_end_turn (s : State) :
    (endTurn (cancel s) s.writerEpoch).2 = .wrongEpoch := by
  unfold endTurn cancel
  simp

/-- 取消之后，旧代次声明工具调用被拒，判定码为 `wrongEpoch`。 -/
theorem old_epoch_refused_declare_tool (s : State) :
    (declareTool (cancel s) s.writerEpoch).2 = .wrongEpoch := by
  unfold declareTool cancel
  simp

/-- 取消之后，旧代次结算工具调用被拒，判定码为 `wrongEpoch`。 -/
theorem old_epoch_refused_settle_tool (s : State) :
    (settleTool (cancel s) s.writerEpoch).2 = .wrongEpoch := by
  unfold settleTool cancel
  simp

/-! ### 安全性质：轮次、步骤与工具配对 -/

/-- 同一时刻只有一轮：进行中时不能再开始一轮。 -/
theorem begin_turn_single_lane (s : State) (epoch : Nat)
    (h : (beginTurn s epoch).2 = .ok) : s.turnActive = false := by
  unfold beginTurn at h
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = false
    · exact ha
    · simp [he, ha] at h
  · simp [he] at h

/-- 没开始轮次时不能开始步骤。 -/
theorem start_step_needs_open_turn (s : State) (epoch : Nat)
    (h : (startStep s epoch).2 = .ok) : s.turnActive = true := by
  unfold startStep at h
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = true ∧ s.stepOpen = false
    · exact ha.1
    · simp [he, ha] at h
  · simp [he] at h

/-- 步骤结束时，本步声明的工具调用都已有终态结果，配对完整。 -/
theorem end_step_needs_pairing (s : State) (epoch : Nat)
    (h : (endStep s epoch).2 = .ok) : s.callsDeclared = s.callsSettled := by
  unfold endStep at h
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = true ∧ s.stepOpen = true
    · by_cases hp : s.callsDeclared = s.callsSettled
      · exact hp
      · simp [he, ha, hp] at h
    · simp [he, ha] at h
  · simp [he] at h

/-- 步骤没结束之前不能结束轮次。 -/
theorem end_turn_needs_closed_step (s : State) (epoch : Nat)
    (h : (endTurn s epoch).2 = .ok) : s.stepOpen = false := by
  unfold endTurn at h
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = true ∧ s.stepOpen = false
    · exact ha.2
    · simp [he, ha] at h
  · simp [he] at h

/-- 没有声明的调用不能结算，本步的结算数不会超过声明数。 -/
theorem settle_needs_declared (s : State) (epoch : Nat)
    (h : (settleTool s epoch).2 = .ok) : s.callsSettled < s.callsDeclared := by
  unfold settleTool at h
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = true ∧ s.stepOpen = true
    · by_cases hp : s.callsSettled < s.callsDeclared
      · exact hp
      · simp [he, ha, hp] at h
    · simp [he, ha] at h
  · simp [he] at h

/-! ### 安全性质：压缩事务 -/

/-- 压缩提交要求 cut 没有切开未配对的工具调用。 -/
theorem compaction_commit_needs_safe_cut (s : State) (cut spanEnd newUsage : Nat)
    (h : (compactionCommit s cut spanEnd newUsage).2 = .ok) : cutSafe s cut := by
  unfold compactionCommit at h
  by_cases hm : s.compacting = true ∧ s.compactCut = cut ∧ s.compactSpan = spanEnd
  · by_cases hs : cutSafe s cut
    · exact hs
    · simp [hm, hs] at h
  · simp [hm] at h

/-- 压缩提交改写用量。 -/
theorem compaction_commit_rewrites_usage (s : State) (cut spanEnd newUsage : Nat)
    (h : (compactionCommit s cut spanEnd newUsage).2 = .ok) :
    (compactionCommit s cut spanEnd newUsage).1.usage = newUsage := by
  unfold compactionCommit at h ⊢
  by_cases hm : s.compacting = true ∧ s.compactCut = cut ∧ s.compactSpan = spanEnd
  · by_cases hs : cutSafe s cut
    · simp [hm, hs]
    · simp [hm, hs] at h
  · simp [hm] at h

/-- 压缩事务提交只成功一次。 -/
theorem compaction_commit_once (s : State) (cut spanEnd newUsage : Nat)
    (h : (compactionCommit s cut spanEnd newUsage).2 = .ok)
    (cut2 spanEnd2 usage2 : Nat) :
    (compactionCommit (compactionCommit s cut spanEnd newUsage).1 cut2 spanEnd2 usage2).2
      ≠ .ok := by
  have hm : (compactionCommit s cut spanEnd newUsage).1.compacting = false := by
    unfold compactionCommit at h ⊢
    by_cases h0 : s.compacting = true ∧ s.compactCut = cut ∧ s.compactSpan = spanEnd
    · by_cases hs : cutSafe s cut
      · simp [h0, hs]
      · simp [h0, hs] at h
    · simp [h0] at h
  generalize hq : (compactionCommit s cut spanEnd newUsage).1 = q at hm ⊢
  unfold compactionCommit
  simp [hm]

/-- 同一时刻只有一个压缩事务：事务进行中不能开始第二个。 -/
theorem compaction_begin_single (s : State) (cut spanEnd : Nat)
    (h : s.compacting = true) : (compactionBegin s cut spanEnd).2 ≠ .ok := by
  unfold compactionBegin
  simp [h]

/-- 声明工具调用之后记录未配对标记。 -/
theorem declare_opens_pair (s : State) (epoch : Nat)
    (h : (declareTool s epoch).2 = .ok) : (declareTool s epoch).1.hasOpenPair = true := by
  unfold declareTool at h ⊢
  by_cases he : epoch = s.writerEpoch
  · by_cases ha : s.turnActive = true ∧ s.stepOpen = true
    · simp [he, ha]
    · simp [he, ha] at h
  · simp [he] at h

/-- 未配对的调用位置晚于 cut 时，压缩提交拒绝，判定码为 `pairingBroken`。 -/
theorem compaction_commit_refuses_unsafe_cut (s : State) (cut spanEnd newUsage : Nat)
    (hm : s.compacting = true ∧ s.compactCut = cut ∧ s.compactSpan = spanEnd)
    (hpair : s.hasOpenPair = true) (hcut : s.openPairAt < cut) :
    (compactionCommit s cut spanEnd newUsage).2 = .pairingBroken := by
  unfold compactionCommit
  have hunsafe : ¬ cutSafe s cut := by
    simp [cutSafe, hpair]
    omega
  simp [hm, hunsafe]

/-! ### 安全性质：流式输出 -/

/-- 流式分块不占日志序号，也不改动已提交序号。 -/
theorem stream_chunk_keeps_seq (s : State) :
    (streamChunk s).1.lastSeq = s.lastSeq ∧
      (streamChunk s).1.committedSeq = s.committedSeq := by
  unfold streamChunk
  by_cases ho : s.streamOpen = true
  · simp [ho]
  · simp [ho]

/-- 流式定稿只成功一次。 -/
theorem stream_finalize_once (s : State) (h : (streamFinalize s).2 = .ok) :
    (streamFinalize (streamFinalize s).1).2 ≠ .ok := by
  have hclosed : (streamFinalize s).1.streamOpen = false := by
    unfold streamFinalize at h ⊢
    by_cases ho : s.streamOpen = true
    · by_cases hp : s.pending = true
      · simp [ho, hp] at h
      · simp [ho, hp]
    · simp [ho] at h
  generalize hq : (streamFinalize s).1 = q at hclosed ⊢
  unfold streamFinalize
  simp [hclosed]

/-- 流式定稿推进日志序号，不会减少。 -/
theorem stream_finalize_advances (s : State) (h : (streamFinalize s).2 = .ok) :
    s.lastSeq ≤ (streamFinalize s).1.lastSeq := by
  unfold streamFinalize at h ⊢
  by_cases ho : s.streamOpen = true
  · by_cases hp : s.pending = true
    · simp [ho, hp] at h
    · simp only [ho, hp]
      exact Nat.le_max_left _ _
  · simp [ho] at h

/-! ### 安全性质：收件箱 -/

/-- 认领一次：还有认领没提交时不能再认领。 -/
theorem claim_once (s : State) (h : (claimInput s).2 = .ok) :
    (claimInput (claimInput s).1).2 ≠ .ok := by
  have hopen : (claimInput s).1.claimOpen = true := by
    unfold claimInput at h ⊢
    by_cases ho : s.claimOpen = true
    · simp [ho] at h
    · by_cases hq : s.inboxQueued = 0
      · simp [ho, hq] at h
      · simp [ho, hq]
  generalize hq : (claimInput s).1 = q at hopen ⊢
  unfold claimInput
  simp [hopen]

/-- 提交认领只成功一次。 -/
theorem commit_claim_once (s : State) (h : (commitClaim s).2 = .ok) :
    (commitClaim (commitClaim s).1).2 ≠ .ok := by
  have hclosed : (commitClaim s).1.claimOpen = false := by
    unfold commitClaim at h ⊢
    by_cases ho : s.claimOpen = true
    · simp [ho]
    · simp [ho] at h
  generalize hq : (commitClaim s).1 = q at hclosed ⊢
  unfold commitClaim
  simp [hclosed]

/-- 认领本身不改变已提交的条目数，提交认领才会改变。 -/
theorem claim_keeps_promoted (s : State) :
    (claimInput s).1.inboxPromoted = s.inboxPromoted := by
  unfold claimInput
  by_cases ho : s.claimOpen = true
  · simp [ho]
  · by_cases hq : s.inboxQueued = 0
    · simp [ho, hq]
    · simp [ho, hq]

/-- 提交认领把认领的条目记入终态。 -/
theorem commit_promotes (s : State) (h : (commitClaim s).2 = .ok) :
    (commitClaim s).1.inboxPromoted = s.inboxPromoted + s.inboxClaimed := by
  unfold commitClaim at h ⊢
  by_cases ho : s.claimOpen = true
  · simp [ho]
  · simp [ho] at h

/-! ### 安全性质：中断询问 -/

/-- 中断询问占用当前代次的位置：代次不对开不了，判定码为 `wrongEpoch`。 -/
theorem open_interrupt_needs_epoch (s : State) (id epoch : Nat)
    (h : (openInterrupt s id epoch).2 = .ok) : epoch = s.writerEpoch := by
  unfold openInterrupt at h
  by_cases he : epoch = s.writerEpoch
  · exact he
  · simp [he] at h

/-- 同一时刻只有一个中断询问：开着时不能再开。 -/
theorem open_interrupt_single (s : State) (id epoch : Nat)
    (h : (openInterrupt s id epoch).2 = .ok) (id2 epoch2 : Nat) :
    (openInterrupt (openInterrupt s id epoch).1 id2 epoch2).2 ≠ .ok := by
  have hopen : (openInterrupt s id epoch).1.interruptOpen = true := by
    unfold openInterrupt at h ⊢
    by_cases he : epoch = s.writerEpoch
    · by_cases ho : s.interruptOpen = true
      · simp [he, ho] at h
      · simp [he, ho]
    · simp [he] at h
  generalize hq : (openInterrupt s id epoch).1 = q at hopen ⊢
  unfold openInterrupt
  by_cases he2 : epoch2 = q.writerEpoch
  · simp [he2, hopen]
  · simp [he2]

/-- 中断应答只成功一次：同一位置不能应答两次。 -/
theorem resolve_interrupt_once (s : State) (id epoch : Nat)
    (h : (resolveInterrupt s id epoch).2 = .ok) :
    (resolveInterrupt (resolveInterrupt s id epoch).1 id epoch).2 ≠ .ok := by
  have hclosed : (resolveInterrupt s id epoch).1.interruptOpen = false := by
    unfold resolveInterrupt at h ⊢
    split
    · split
      · simp
      · simp_all
    · simp_all
  generalize hq : (resolveInterrupt s id epoch).1 = q at hclosed ⊢
  unfold resolveInterrupt
  simp [hclosed]

/-- 取消之后，迟到的中断应答被判失效，判定码为 `stale`。 -/
theorem cancel_stales_interrupt (s : State) (id epoch : Nat) :
    (resolveInterrupt (cancel s) id epoch).2 = .stale := by
  unfold resolveInterrupt cancel
  simp

/-- 取消之后，旧代次开中断询问被拒，判定码为 `wrongEpoch`。 -/
theorem old_epoch_refused_open_interrupt (s : State) (id : Nat) :
    (openInterrupt (cancel s) id s.writerEpoch).2 = .wrongEpoch := by
  unfold openInterrupt cancel
  simp

end AgentxxVerify.Session

