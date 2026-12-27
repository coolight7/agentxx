/-
测试向量生成器：把受检模块的转移序列写成文本，供 C++ 测试回放比对。

用法（由 `agent/script/lean_check.ps1` / `.sh` 调用）：

    lake exe gen_vectors <输出目录>

生成的文件放在 `agent/test/fixtures/state_machine/` 下。每行一条转移：

    <op> <参数...> | <判定码> [<token>] [<缺失列表>]

- token 写成 `槽位:代次`
- 取消返回的待处理调用写成 `标记:槽位:代次:路由`，路由为 keep / aborted / abortedBefore
- 事件序列由固定种子的伪随机数生成，跨平台可复现（C++ 测试逐行回放）

每个受检模块一份文件（M1 / M2 / M3 / M4 / M5 / M6）。M3 / M4 / M5 / M6 的模型是单个
记录，C++ 侧是一张容量 4 的表：生成器自己按表的规则选键、判重复与表满，模型函数仍
负责记录内部的状态转移。
-/
import AgentxxVerify

namespace AgentxxVerify.Gen

open AgentxxVerify
open AgentxxVerify.M2

/-- 伪随机数发生器（线性同余，固定种子可复现） -/
def lcg (s : Nat) : Nat := (s * 1103515245 + 12345) % 2147483648

def codeName : Code → String
  | .ok => "ok"
  | .full => "full"
  | .staleToken => "staleToken"
  | .wrongPhase => "wrongPhase"
  | .wrongEpoch => "wrongEpoch"
  | .stepMismatch => "stepMismatch"
  | .missingCalls => "missingCalls"
  | .duplicate => "duplicate"
  | .unknown => "unknown"
  | .stale => "stale"
  | .noSuchItem => "noSuchItem"
  | .notAllowed => "notAllowed"
  | .canceled => "canceled"
  | .cycle => "cycle"
  | .notDrained => "notDrained"
  | .pairingBroken => "pairingBroken"

def decisionName : Decision → String
  | .allow => "allow"
  | .deny => "deny"
  | .ask => "ask"

def outcomeName : AskOutcome → String
  | .allowedOnce => "allowedOnce"
  | .rejected => "rejected"
  | .canceled => "canceled"
  | .unavailable => "unavailable"

def routeName : CancelRoute → String
  | .none => "none"
  | .keep => "keep"
  | .aborted => "aborted"
  | .abortedBeforeDispatch => "abortedBefore"

def tokStr (t : Token) : String := s!"{t.idx}:{t.gen}"

/-- 结果里需要比对的部分：判定码 + 新签发的 token + 缺失列表 -/
def report (op : String) (o : Outcome) : String :=
  let tokPart :=
    match o.token with
    | some t => " " ++ tokStr t
    | none => ""
  let missPart :=
    if o.missing.isEmpty then ""
    else " " ++ String.intercalate " " (o.missing.map tokStr)
  s!"{op} | {codeName o.code}{tokPart}{missPart}"

/-- 生成器状态：模型状态、随机数、已知凭据池、下一个调用标记 -/
structure GenState where
  st : State
  rng : Nat
  pool : List Token
  tag : Nat

/-- 从池子里取一个凭据（池子为空时给一个必然失效的凭据） -/
def pick (r : Nat) (pool : List Token) : Token :=
  if pool.isEmpty then { idx := 9, gen := 9 }
  else pool.getD (r % pool.length) { idx := 9, gen := 9 }

def stepDeclare (g : GenState) : GenState × String :=
  let step := g.tag % 3
  let (s2, o) := declare g.st step g.tag
  let pool2 :=
    match o.token with
    | some t => (t :: g.pool).take 8
    | none => g.pool
  ({ g with st := s2, pool := pool2, tag := g.tag + 1 }, report s!"declare {step} {g.tag}" o)

def stepDecide (g : GenState) : GenState × String :=
  let t := pick g.rng g.pool
  let d : Decision :=
    match g.rng % 5 with
    | 0 => .deny
    | 1 => .ask
    | 2 => .ask
    | _ => .allow
  let step := t.idx % 3
  let (s2, o) := decide g.st t d step
  ({ g with st := s2 }, report s!"decide {tokStr t} {decisionName d} {step}" o)

def stepResolve (g : GenState) : GenState × String :=
  let t := pick (g.rng / 7) g.pool
  let oc : AskOutcome :=
    match g.rng % 4 with
    | 0 => .rejected
    | 1 => .canceled
    | 2 => .unavailable
    | _ => .allowedOnce
  let (s2, o) := resolveAsk g.st t oc
  ({ g with st := s2 }, report s!"resolveAsk {tokStr t} {outcomeName oc}" o)

def stepGrant (g : GenState) : GenState × String :=
  let t := pick (g.rng / 3) g.pool
  let (s2, o) := grant g.st t
  ({ g with st := s2 }, report s!"grant {tokStr t}" o)

def stepDispatch (g : GenState) : GenState × String :=
  let t := pick (g.rng / 5) g.pool
  let (s2, o) := dispatch g.st t
  ({ g with st := s2 }, report s!"dispatch {tokStr t}" o)

def stepSettle (g : GenState) : GenState × String :=
  let t := pick (g.rng / 11) g.pool
  let (s2, o) := settle g.st t
  ({ g with st := s2 }, report s!"settle {tokStr t}" o)

def stepPublish (g : GenState) : GenState × String :=
  let t := pick (g.rng / 13) g.pool
  let (s2, o) := publish g.st t
  ({ g with st := s2 }, report s!"publish {tokStr t}" o)

def stepCancel (g : GenState) : GenState × String :=
  let (s2, outs) := cancel g.st
  let items := outs.map fun o =>
    let tk :=
      match o.token with
      | some t => tokStr t
      | none => "-"
    s!"{o.tag}:{tk}:{routeName o.route}"
  ({ g with st := s2 }, s!"cancel | ok {String.intercalate " " items}")

def stepEndStep (g : GenState) : GenState × String :=
  let step := g.rng % 3
  let (s2, o) := stepEnd g.st step
  ({ g with st := s2 }, report s!"stepEnd {step}" o)

def nextOp (g : GenState) : GenState × String :=
  let g1 := { g with rng := lcg g.rng }
  let sel := g.rng % 100
  if sel < 30 then stepDeclare g1
  else if sel < 48 then stepDecide g1
  else if sel < 58 then stepResolve g1
  else if sel < 66 then stepGrant g1
  else if sel < 78 then stepDispatch g1
  else if sel < 85 then stepSettle g1
  else if sel < 90 then stepPublish g1
  else if sel < 95 then stepCancel g1
  else stepEndStep g1

/-- 生成 M2 的一段随机转移序列 -/
def runM2 (seed : Nat) (steps : Nat) : List String :=
  let init : GenState := { st := State.init, rng := seed, pool := [], tag := 0 }
  let rec go (g : GenState) : Nat → List String
    | 0 => []
    | n + 1 =>
      let (g2, line) := nextOp g
      line :: go g2 n
  go init steps

-- ---------------------------------------------------------------------------
-- 记录表（M3 / M4 / M5 / M6）
-- ---------------------------------------------------------------------------

/-- 记录表：键与模型状态的关联列表（最多 4 条，线性查找） -/
abbrev RecTable (S : Type) := List (Nat × S)

/-- 表容量：与 C++ 测试构造模块时给的容量一致 -/
def tableCapacity : Nat := 4

def tableGet {S : Type} (t : RecTable S) (id : Nat) : Option S :=
  (t.find? (fun p => p.1 == id)).map (fun p => p.2)

def tableHas {S : Type} (t : RecTable S) (id : Nat) : Bool :=
  (tableGet t id).isSome

def tablePut {S : Type} (t : RecTable S) (id : Nat) (s : S) : RecTable S :=
  if tableHas t id then t.map (fun p => if p.1 == id then (id, s) else p)
  else (id, s) :: t

def tableDel {S : Type} (t : RecTable S) (id : Nat) : RecTable S :=
  t.filter (fun p => p.1 != id)

/-- 选一个键：多数时候从表里已有的键里挑，偶尔给一个新键（走登记 / 加载的路径） -/
def pickKey {S : Type} (t : RecTable S) (r : Nat) (maxKey : Nat) : Nat :=
  if r % 5 == 0 then 1 + (r / 3) % maxKey
  else
    match t[(r / 7) % t.length]? with
    | some p => p.1
    | none => 1 + (r / 3) % maxKey

/-- 选一个不在表里的键（表满的时候试登记 / 加载，走到「表满」分支） -/
def freshKey {S : Type} (t : RecTable S) (r : Nat) (maxKey : Nat) : Nat :=
  let start := r % maxKey
  match (List.range maxKey).find? (fun i => !tableHas t (1 + (start + i) % maxKey)) with
  | some i => 1 + (start + i) % maxKey
  | none => 1 + start

-- ---------------------------------------------------------------------------
-- M1 SessionModule：单个会话的状态机
-- ---------------------------------------------------------------------------

/-- M1 生成器状态：模型状态与随机数 -/
structure M1Gen where
  st  : M1.State
  rng : Nat

/-- 记录一次转移：更新模型状态并写出「操作 | 判定码」 -/
def m1Out (g : M1Gen) (label : String) (res : M1.State × Code) : M1Gen × String :=
  ({ g with st := res.1 }, s!"{label} | {codeName res.2}")

def m1Run (g : M1Gen) (op : Nat) : M1Gen × String :=
  let r := g.rng
  let s := g.st
  let ep := if r % 6 == 0 then s.writerEpoch + 1 else s.writerEpoch
  match op with
  | 0 =>
    let committed := r % 5
    let last := committed + r % 4
    let epoch := r % 4
    m1Out g s!"open {epoch} {last} {committed}" (M1.openSession s epoch last committed)
  | 1 =>
    let count := 1 + (r / 3) % 3
    m1Out g s!"prepare {count}" (M1.prepare s count)
  | 2 =>
    let count := if r % 3 == 0 then s.pendingCount + 1 else s.pendingCount
    m1Out g s!"commit {count}" (M1.commit s count)
  | 3 => m1Out g "release" (M1.release s)
  | 4 => ({ g with st := M1.cancel s }, "cancel | ok")
  | 5 => m1Out g s!"beginTurn {ep}" (M1.beginTurn s ep)
  | 6 => m1Out g s!"startStep {ep}" (M1.startStep s ep)
  | 7 => m1Out g s!"endStep {ep}" (M1.endStep s ep)
  | 8 => m1Out g s!"endTurn {ep}" (M1.endTurn s ep)
  | 9 => m1Out g s!"declareTool {ep}" (M1.declareTool s ep)
  | 10 => m1Out g s!"settleTool {ep}" (M1.settleTool s ep)
  | 11 =>
    -- 有未配对调用时 cut 取在它的位置前后，方便走到「cut 切开未配对调用」的拒绝分支
    let cut :=
      if s.hasOpenPair then (if r % 5 == 0 then s.openPairAt else s.openPairAt + 1)
      else 1 + r % 4
    let spanEnd := cut + 1
    m1Out g s!"compactBegin {cut} {spanEnd}" (M1.compactionBegin s cut spanEnd)
  | 12 =>
    let cut := if r % 4 == 0 then s.compactCut + 1 else s.compactCut
    let spanEnd := if r % 5 == 0 then s.compactSpan + 1 else s.compactSpan
    let usage := r % 1000
    m1Out g s!"compactCommit {cut} {spanEnd} {usage}"
      (M1.compactionCommit s cut spanEnd usage)
  | 13 => m1Out g "compactAbort" (M1.compactionAbort s)
  | 14 => m1Out g "streamBegin" (M1.streamBegin s)
  | 15 => m1Out g "streamChunk" (M1.streamChunk s)
  | 16 => m1Out g "streamFinalize" (M1.streamFinalize s)
  | 17 => m1Out g "streamAbort" (M1.streamAbort s)
  | 18 =>
    let count := 1 + (r / 5) % 3
    m1Out g s!"enqueue {count}" (M1.enqueueInput s count)
  | 19 => m1Out g "claimInput" (M1.claimInput s)
  | 20 => m1Out g "commitClaim" (M1.commitClaim s)
  | 21 => m1Out g "dropClaim" (M1.dropClaim s)
  | 22 =>
    let id := 1 + r % 3
    m1Out g s!"openInterrupt {id} {ep}" (M1.openInterrupt s id ep)
  | _ =>
    let id := if r %3 == 0 then s.interruptId + 1 else s.interruptId
    m1Out g s!"resolveInterrupt {id} {ep}" (M1.resolveInterrupt s id ep)

/-- 按当前状态挑下一个操作：让轮次、步骤、流式与压缩的转移能走得更深 -/
def m1Choose (g : M1Gen) : Nat :=
  let r := g.rng
  let s := g.st
  let sel := r % 100
  let other := (r / 11) % 24
  if s.streamOpen && sel < 30 then
    if sel < 15 then 15 else 16
  else if !s.streamOpen && sel >= 93 then 14
  else if s.claimOpen && sel < 20 then
    if sel < 10 then 20 else 21
  else if s.inboxQueued > 0 && sel < 12 then 19
  else if !s.compacting && s.hasOpenPair && sel >= 80 && sel < 88 then 11
  else if s.compacting && sel < (if s.hasOpenPair then 40 else 15) then 12
  else if !s.compacting && sel >= 90 && sel < 94 then 11
  else if !s.turnActive then
    if sel < 45 then 5 else if sel < 55 then 1 else if sel < 60 then 2 else other
  else if !s.stepOpen then
    if sel < 40 then 6 else if sel < 55 then 8 else if sel < 60 then 9 else other
  else if s.callsSettled < s.callsDeclared then
    if sel < 50 then 10 else if sel < 60 then 7 else other
  else
    if sel < 30 then 9 else if sel < 50 then 7 else if sel < 58 then 10 else other

/-- 生成 M1 的一段随机转移序列 -/
def runM1 (seed : Nat) (steps : Nat) : List String :=
  let rec go (g : M1Gen) : Nat → List String
    | 0 => []
    | n + 1 =>
      let g1 := { g with rng := lcg g.rng }
      let (g2, line) := m1Run g1 (m1Choose g1)
      line :: go g2 n
  go { st := M1.State.init, rng := seed } steps

-- ---------------------------------------------------------------------------
-- M3 TaskModule：多条记录的表
-- ---------------------------------------------------------------------------

structure M3Gen where
  tbl : RecTable M3.State
  rng : Nat

/-- 对一个已有记录做转移；记录不在表里时判定码是 unknown（C++ 侧查找不到记录） -/
def m3Out (g : M3Gen) (id : Nat) (label : String)
    (f : M3.State → M3.State × Code) : M3Gen × String :=
  match tableGet g.tbl id with
  | none => (g, s!"{label} | unknown")
  | some s =>
    let (s2, code) := f s
    ({ g with tbl := tablePut g.tbl id s2 }, s!"{label} | {codeName code}")

def m3Submit (g : M3Gen) (id : Nat) : M3Gen × String :=
  if tableHas g.tbl id then (g, s!"submit {id} | duplicate")
  else if g.tbl.length >= tableCapacity then (g, s!"submit {id} | full")
  else ({ g with tbl := tablePut g.tbl id M3.State.init }, s!"submit {id} | ok")

def m3Forget (g : M3Gen) (id : Nat) : M3Gen × String :=
  match tableGet g.tbl id with
  | some s =>
    if s.pruned then ({ g with tbl := tableDel g.tbl id }, s!"forget {id} | true")
    else (g, s!"forget {id} | false")
  | none => (g, s!"forget {id} | false")

def m3RouteText (s : M3.State) : String :=
  match M3.deliverRoute s with
  | .toWaiter => "toWaiter"
  | .toSession => "toSession"
  | .eventOnly => "eventOnly"

def m3Run (g : M3Gen) (op : Nat) (id : Nat) : M3Gen × String :=
  let r := g.rng
  match op with
  | 0 => m3Submit g id
  | 1 => m3Out g id s!"admit {id}" M3.admit
  | 2 => m3Out g id s!"start {id}" M3.start
  | 3 =>
    let ok := r % 2 == 0
    m3Out g id s!"finish {id} {if ok then (1 : Nat) else 0}" (fun s => M3.finish s ok)
  | 4 => m3Out g id s!"cancel {id}" M3.cancel
  | 5 => m3Out g id s!"waiter {id}" M3.registerWaiter
  | 6 => m3Out g id s!"deliver {id}" M3.deliver
  | 7 => m3Out g id s!"claim {id}" M3.claimResult
  | 8 => m3Out g id s!"prune {id}" M3.prune
  | 9 => m3Forget g id
  | _ =>
    match tableGet g.tbl id with
    | some s => (g, s!"route {id} | {m3RouteText s}")
    | none => (g, s!"route {id} | eventOnly")

/-- M3 选键与操作：按记录所处的阶段偏向下一步能推进的操作 -/
def m3Choose (g : M3Gen) (r : Nat) : Nat × Nat :=
  let id := pickKey g.tbl r 5
  let sel := (r / 7) % 100
  let other := (r / 13) % 11
  match (if g.tbl.length >= tableCapacity && sel < 15 then some ((freshKey g.tbl r 5, 0)) else none) with
  | some pair => pair
  | none =>
  match tableGet g.tbl id with
  | none => (id, if sel < 60 then 0 else other)
  | some s =>
    if s.pruned then (id, if sel < 35 then 9 else other)
    else
      let op :=
        match s.st with
        | .submitted => if sel < 60 then 1 else if sel < 70 then 4 else other
        | .queued =>
          if sel < 35 then 2 else if sel < 55 then 3 else if sel < 65 then 4 else other
        | .running =>
          if sel < 50 then 3 else if sel < 65 then 4 else if sel < 78 then 5 else other
        | .finished =>
          if sel < 28 then 6 else if sel < 48 then 7 else if sel < 65 then 8 else other
        | .canceled => if sel < 30 then 6 else if sel < 58 then 8 else other
        | .failed => if sel < 30 then 6 else if sel < 58 then 8 else other
      (id, op)

def runM3 (seed : Nat) (steps : Nat) : List String :=
  let rec go (g : M3Gen) : Nat → List String
    | 0 => []
    | n + 1 =>
      let g1 := { g with rng := lcg g.rng }
      let (id, op) := m3Choose g1 g1.rng
      let (g2, line) := m3Run g1 op id
      line :: go g2 n
  go { tbl := [], rng := seed } steps

-- ---------------------------------------------------------------------------
-- M4 EventModule：多条记录的表
-- ---------------------------------------------------------------------------

structure M4Gen where
  tbl : RecTable M4.State
  rng : Nat

def m4Out (g : M4Gen) (key : Nat) (label : String)
    (f : M4.State → M4.State × Code) : M4Gen × String :=
  match tableGet g.tbl key with
  | none => (g, s!"{label} | unknown")
  | some s =>
    let (s2, code) := f s
    ({ g with tbl := tablePut g.tbl key s2 }, s!"{label} | {codeName code}")

def m4Define (g : M4Gen) (key : Nat) : M4Gen × String :=
  let r := g.rng
  let owner := if r % 2 == 0 then 10 else 11
  let mask := if r % 4 == 0 then (2 : Nat) else 0
  let label := s!"define {key} {owner} {mask}"
  if tableHas g.tbl key then (g, s!"{label} | duplicate")
  else if g.tbl.length >= tableCapacity then (g, s!"{label} | full")
  else
    let (s2, code) := M4.define M4.State.init owner mask
    ({ g with tbl := tablePut g.tbl key s2 }, s!"{label} | {codeName code}")

def m4Forget (g : M4Gen) (key : Nat) : M4Gen × String :=
  match tableGet g.tbl key with
  | some s =>
    if s.ev == M4.EvState.removed then
      ({ g with tbl := tableDel g.tbl key }, s!"forget {key} | true")
    else (g, s!"forget {key} | false")
  | none => (g, s!"forget {key} | false")

/-- 发布/结束/移除的调用者：多数时候用记录里的 owner，偶尔给其他订阅者 -/
def m4Who (r : Nat) : Nat :=
  match (r / 3) % 4 with
  | 0 => 10
  | 1 => 11
  | 2 => 1
  | _ => 2

def m4Run (g : M4Gen) (op : Nat) (key : Nat) : M4Gen × String :=
  let r := g.rng
  let who : Nat :=
    match tableGet g.tbl key with
    | some s => if r % 4 == 0 then m4Who r else s.owner
    | none => m4Who r
  match op with
  | 0 => m4Define g key
  | 1 => m4Out g key s!"publish {key} {who}" (fun s => M4.publish s who)
  | 2 => m4Out g key s!"end {key} {who}" (fun s => M4.endEvent s who)
  | 3 => m4Out g key s!"remove {key} {who}" (fun s => M4.remove s who)
  | 4 => m4Forget g key
  | 5 => m4Out g key s!"watch {key}" M4.watch
  | 6 => m4Out g key s!"fulfill {key}" M4.fulfill
  | 7 => m4Out g key s!"expire {key}" M4.expire
  | 8 => m4Out g key s!"cancelWait {key}" M4.cancelWait
  | 9 => m4Out g key s!"armTimer {key}" M4.armTimer
  | 10 => m4Out g key s!"fireTimer {key}" M4.fireTimer
  | _ => m4Out g key s!"cancelTimer {key}" M4.cancelTimer

/-- M4 选键与操作：按事件现状偏向能推进一步的操作 -/
def m4Choose (g : M4Gen) (r : Nat) : Nat × Nat :=
  let key := pickKey g.tbl r 5
  let sel := (r / 7) % 100
  let other := (r / 13) % 12
  match (if g.tbl.length >= tableCapacity && sel < 15 then some ((freshKey g.tbl r 5, 0)) else none) with
  | some pair => pair
  | none =>
  match tableGet g.tbl key with
  | none => (key, if sel < 55 then 0 else other)
  | some s =>
    if s.ev == M4.EvState.removed then (key, if sel < 55 then 4 else other)
    else if s.wait == M4.WaitState.pending then
      (key, if sel < 35 then 6 else if sel < 55 then 7 else if sel < 70 then 8 else other)
    else if s.timerArmed then
      (key, if sel < 30 then 10 else if sel < 45 then 11 else other)
    else if sel < 20 then (key, 5)
    else if sel < 38 then (key, 1)
    else if sel < 55 then (key, 2)
    else if sel < 62 then (key, 9)
    else if sel < 67 then (key, 3)
    else (key, other)

def runM4 (seed : Nat) (steps : Nat) : List String :=
  let rec go (g : M4Gen) : Nat → List String
    | 0 => []
    | n + 1 =>
      let g1 := { g with rng := lcg g.rng }
      let (key, op) := m4Choose g1 g1.rng
      let (g2, line) := m4Run g1 op key
      line :: go g2 n
  go { tbl := [], rng := seed } steps

-- ---------------------------------------------------------------------------
-- M5 ExtensionModule：多条记录的表 + 分发计划
-- ---------------------------------------------------------------------------

structure M5Gen where
  tbl  : RecTable M5.State
  plan : M5.Plan
  rng  : Nat

def m5Out (g : M5Gen) (id : Nat) (label : String)
    (f : M5.State → M5.State × Code) : M5Gen × String :=
  match tableGet g.tbl id with
  | none => (g, s!"{label} | unknown")
  | some s =>
    let (s2, code) := f s
    ({ g with tbl := tablePut g.tbl id s2 }, s!"{label} | {codeName code}")

/-- 带代次参数的操作：代次由记录状态与随机数决定 -/
def m5GenOp (g : M5Gen) (id : Nat) (opName : String) (genOf : M5.State → Nat)
    (f : M5.State → Nat → M5.State × Code) : M5Gen × String :=
  match tableGet g.tbl id with
  | none => (g, s!"{opName} {id} 0 | unknown")
  | some s =>
    let gen := genOf s
    let (s2, code) := f s gen
    ({ g with tbl := tablePut g.tbl id s2 }, s!"{opName} {id} {gen} | {codeName code}")

def m5Load (g : M5Gen) (id : Nat) : M5Gen × String :=
  if tableHas g.tbl id then (g, s!"load {id} | duplicate")
  else if g.tbl.length >= tableCapacity then (g, s!"load {id} | full")
  else
    let (s2, code) := M5.loadInstance ({} : M5.State)
    ({ g with tbl := tablePut g.tbl id s2 }, s!"load {id} | {codeName code}")

def m5Forget (g : M5Gen) (id : Nat) : M5Gen × String :=
  match tableGet g.tbl id with
  | some s =>
    if s.inst == M5.InstState.destroyed then
      ({ g with tbl := tableDel g.tbl id }, s!"forget {id} | true")
    else (g, s!"forget {id} | false")
  | none => (g, s!"forget {id} | false")

def m5PlanOpen (g : M5Gen) : M5Gen × String :=
  let r := g.rng
  let listeners : List Nat :=
    if r % 3 == 0 then [] else if r % 2 == 0 then [101, 102] else [101, 102, 103]
  let argText := listeners.foldl (fun acc l => acc ++ " " ++ toString l) ""
  let (p2, code) := M5.planDispatch g.plan listeners
  ({ g with plan := p2 }, s!"planOpen{argText} | {codeName code}")

def m5PlanNext (g : M5Gen) : M5Gen × String :=
  let (p2, l?, code) := M5.nextListener g.plan
  let l := match l? with
    | some x => toString x
    | none => "-"
  ({ g with plan := p2 }, s!"planNext | {codeName code} {l}")

def m5Run (g : M5Gen) (op : Nat) (id : Nat) : M5Gen × String :=
  let r := g.rng
  let tokGen : M5.State → Nat := fun s => if r % 4 == 0 then s.gen + 1 else s.gen
  match op with
  | 0 => m5Load g id
  | 1 => m5Out g id s!"stop {id}" M5.stopInstance
  | 2 => m5Out g id s!"destroy {id}" M5.destroyInstance
  | 3 => m5Forget g id
  | 4 => m5GenOp g id "beginMount" (fun s => if r % 3 == 0 then s.gen else s.gen + 1)
           (fun s n => M5.beginMount s n)
  | 5 => m5GenOp g id "register" tokGen (fun s n => M5.registerItem s n)
  | 6 => m5GenOp g id "seal" tokGen (fun s n => M5.sealMount s n)
  | 7 => m5GenOp g id "unmountBegin" tokGen (fun s n => M5.unmountBegin s n)
  | 8 => m5GenOp g id "acquireLease" tokGen (fun s n => M5.acquireLease s n)
  | 9 => m5Out g id s!"releaseLease {id}" M5.releaseLease
  | 10 => m5Out g id s!"cleanupComplete {id}" M5.cleanupComplete
  | 11 => m5Out g id s!"cleanupTimeout {id}" M5.cleanupTimeout
  | 12 => m5Out g id s!"receiveReceipt {id}" M5.receiveReceipt
  | 13 => m5PlanOpen g
  | 14 => m5PlanNext g
  | 15 =>
    let l : Nat := if r % 2 == 0 then 101 else 102
    let (p2, code) := M5.leaveListener g.plan l
    ({ g with plan := p2 }, s!"planLeave {l} | {codeName code}")
  | _ =>
    let (p2, code) := M5.closePlan g.plan
    ({ g with plan := p2 }, s!"planClose | {codeName code}")

/-- M5 选键与操作：按实例与挂载状态偏向能推进一步的操作；少量盘子留给分发计划 -/
def m5Choose (g : M5Gen) (r : Nat) : Nat × Nat :=
  let id := pickKey g.tbl r 5
  let sel := (r / 7) % 100
  let other := (r / 13) % 17
  if sel >= 92 then (id, 13 + (r / 17) % 4)
  else if g.tbl.length >= tableCapacity && sel < 12 then (freshKey g.tbl r 5, 0)
  else
    match tableGet g.tbl id with
    | none => (id, if sel < 60 then 0 else other)
    | some s =>
      match s.inst with
      | .destroyed => (id, if sel < 55 then 3 else other)
      | .stopped => (id, if sel < 55 then 2 else other)
      | _ =>
        match s.mnt with
        | .mounting =>
          (id, if sel < 30 then 5 else if sel < 55 then 6 else if sel < 70 then 7 else other)
        | .active =>
          (id, if sel < 25 then 8 else if sel < 50 then 7 else if sel < 60 then 9 else other)
        | .unmounting =>
          (id, if sel < 35 then 10 else if sel < 55 then 11 else if sel < 65 then 9 else other)
        | .quarantined => (id, if sel < 50 then 12 else other)
        | _ => (id, if sel < 40 then 4 else if sel < 60 then 1 else other)

def runM5 (seed : Nat) (steps : Nat) : List String :=
  let rec go (g : M5Gen) : Nat → List String
    | 0 => []
    | n + 1 =>
      let g1 := { g with rng := lcg g.rng }
      let (id, op) := m5Choose g1 g1.rng
      let (g2, line) := m5Run g1 op id
      line :: go g2 n
  go { tbl := [], plan := ({} : M5.Plan), rng := seed } steps

-- ---------------------------------------------------------------------------
-- M6 SubscriberModule：多条记录的表
-- ---------------------------------------------------------------------------

structure M6Gen where
  tbl : RecTable M6.State
  rng : Nat

def m6Out (g : M6Gen) (id : Nat) (label : String)
    (f : M6.State → M6.State × Code) : M6Gen × String :=
  match tableGet g.tbl id with
  | none => (g, s!"{label} | unknown")
  | some s =>
    let (s2, code) := f s
    ({ g with tbl := tablePut g.tbl id s2 }, s!"{label} | {codeName code}")

/-- 参数由记录状态决定的操作（发布序号、确认序号） -/
def m6ArgOp (g : M6Gen) (id : Nat) (opName : String) (argOf : M6.State → Nat)
    (f : M6.State → Nat → M6.State × Code) : M6Gen × String :=
  match tableGet g.tbl id with
  | none => (g, s!"{opName} {id} 0 | unknown")
  | some s =>
    let a := argOf s
    let (s2, code) := f s a
    ({ g with tbl := tablePut g.tbl id s2 }, s!"{opName} {id} {a} | {codeName code}")

def m6Attach (g : M6Gen) (id : Nat) : M6Gen × String :=
  let r := g.rng
  let seq := r % 4
  let label := s!"attach {id} {seq}"
  match tableGet g.tbl id with
  | some s =>
    let (s2, code) := M6.attach s seq
    ({ g with tbl := tablePut g.tbl id s2 }, s!"{label} | {codeName code}")
  | none =>
    if g.tbl.length >= tableCapacity then (g, s!"{label} | full")
    else
      let (s2, code) := M6.attach M6.State.init seq
      ({ g with tbl := tablePut g.tbl id s2 }, s!"{label} | {codeName code}")

def m6Forget (g : M6Gen) (id : Nat) : M6Gen × String :=
  match tableGet g.tbl id with
  | some s =>
    if !s.attached then ({ g with tbl := tableDel g.tbl id }, s!"forget {id} | true")
    else (g, s!"forget {id} | false")
  | none => (g, s!"forget {id} | false")

def m6ReplayText (s : M6.State) (afterSeq : Nat) : String :=
  match M6.replayRequest s afterSeq with
  | .range lo hi => s!"range {lo} {hi}"
  | .fullSync => "fullSync"
  | .stale => "stale"

def m6Run (g : M6Gen) (op : Nat) (id : Nat) : M6Gen × String :=
  let r := g.rng
  match op with
  | 0 => m6Attach g id
  | 1 => m6Out g id s!"detach {id}" M6.detach
  | 2 => m6Forget g id
  | 3 => m6ArgOp g id "publish"
           (fun s => if r % 5 == 0 then s.publishedSeq else s.publishedSeq + 1 + r % 2)
           (fun s a => M6.publish s a)
  | 4 => m6ArgOp g id "ack"
           (fun s =>
             if r % 5 == 0 then s.watermark - 1
             else
               let span := if s.publishedSeq > s.watermark then s.publishedSeq - s.watermark + 1 else 1
               s.watermark + r % span)
           (fun s a => M6.ack s a)
  | 5 =>
    match tableGet g.tbl id with
    | none => (g, s!"replay {id} {r % 4} | stale")
    | some s =>
      let after := r % (s.publishedSeq + 2)
      (g, s!"replay {id} {after} | {m6ReplayText s after}")
  | 6 =>
    -- 缓冲窗口起点：模型没有对应函数，直接改字段（C++ 侧也是直接写）
    match tableGet g.tbl id with
    | none => (g, s!"retain {id} 0 | unknown")
    | some s =>
      let seq := r % 3
      ({ g with tbl := tablePut g.tbl id { s with retainedFrom := seq } },
        s!"retain {id} {seq} | ok")
  | 7 => m6Out g id s!"beginGrace {id}" M6.beginGrace
  | 8 =>
    let all := r % 2 == 0
    m6Out g id s!"expireGrace {id} {if all then (1 : Nat) else 0}"
      (fun s => M6.expireGrace s all)
  | _ => m6Out g id s!"reconnected {id}" M6.reconnected

/-- M6 选键与操作：按是否关注偏向发布/确认/重放，或重新关注 -/
def m6Choose (g : M6Gen) (r : Nat) : Nat × Nat :=
  let id := pickKey g.tbl r 5
  let sel := (r / 7) % 100
  let other := (r / 13) % 10
  match (if g.tbl.length >= tableCapacity && sel < 12 then some ((freshKey g.tbl r 5, 0)) else none) with
  | some pair => pair
  | none =>
  match tableGet g.tbl id with
  | none => (id, if sel < 55 then 0 else other)
  | some s =>
    if s.attached then
      if sel < 20 then (id, 3)
      else if sel < 40 then (id, 4)
      else if sel < 58 then (id, 5)
      else if sel < 70 then (id, 6)
      else if sel < 80 then (id, 7)
      else if sel < 90 then (id, 8)
      else (id, other)
    else
      if sel < 45 then (id, 0) else if sel < 60 then (id, 2) else (id, other)

def runM6 (seed : Nat) (steps : Nat) : List String :=
  let rec go (g : M6Gen) : Nat → List String
    | 0 => []
    | n + 1 =>
      let g1 := { g with rng := lcg g.rng }
      let (id, op) := m6Choose g1 g1.rng
      let (g2, line) := m6Run g1 op id
      line :: go g2 n
  go { tbl := [], rng := seed } steps

-- ---------------------------------------------------------------------------
-- 写文件
-- ---------------------------------------------------------------------------

/-- 写一份向量文件：每段的开头是 `reset | ok`；返回写入的步数 -/
def writeVectors (outDir fileName title note : String) (run : Nat → List String)
    (seeds : List Nat) : IO Nat := do
  let header : List String :=
    [ s!"# {title}（由 agent/test/lean/GenVectors.lean 生成，勿手改）"
    , "# 每行: <op> <参数...> | <预期结果>"
    , s!"# 回放: agentxx_test state_machine（C++ 侧按同一顺序调用 {note}，逐行比对）"
    ]
  let mut lines := header
  let mut total := 0
  let mut seg := 0
  for seed in seeds do
    seg := seg + 1
    let body := run seed
    lines := lines ++ [ s!"# 向量段 {seg}（种子 {seed}）", "reset | ok" ] ++ body
    total := total + body.length
  IO.FS.writeFile (System.FilePath.mk (outDir ++ "/" ++ fileName))
    (String.intercalate "\n" lines ++ "\n")
  IO.println s!"wrote {outDir}/{fileName} ({total} steps)"
  return total

end AgentxxVerify.Gen

def main (args : List String) : IO UInt32 := do
  let outDir : String := match args with
    | d :: _ => d
    | [] => "fixtures"
  IO.FS.createDirAll (System.FilePath.mk outDir)
  -- 模型清单（判定码、枚举、结构字段、操作名）：读 AgentxxVerify 的 olean 环境导出
  Lean.initSearchPath (← Lean.findSysroot)
    (sp := [(← IO.currentDir) / ".lake" / "build" / "lib" / "lean"])
  let env ← Lean.importModules #[{ module := `AgentxxVerify }] {}
  let (schemaText, schemaErrs) := AgentxxVerify.SchemaGen.buildSchema env
  for e in schemaErrs do
    IO.eprintln s!"[schema] {e}"
  if !schemaErrs.isEmpty then
    return 1
  IO.FS.writeFile (System.FilePath.mk (outDir ++ "/schema.txt")) schemaText
  IO.println s!"wrote {outDir}/schema.txt"
  let header :=
    [ "# M2 ToolModule 的测试向量（由 agent/test/lean/GenVectors.lean 生成，勿手改）"
    , "# 每行: <op> <参数...> | <判定码> [token] [缺失列表]"
    , "# 回放: agentxx_test state_machine（C++ 侧按同一顺序调用 verify::ToolModule，逐行比对）"
    ]
  let body1 := AgentxxVerify.Gen.runM2 12345 400
  let body2 := AgentxxVerify.Gen.runM2 987654321 400
  -- 每段以 `reset` 开头：C++ 侧重建模块（初始状态）
  let lines := header ++ ["# 向量段 1（种子 12345）", "reset | ok"] ++ body1
    ++ ["# 向量段 2（种子 987654321）", "reset | ok"] ++ body2
  let path := System.FilePath.mk (outDir ++ "/m2_tool_vectors.txt")
  IO.FS.writeFile path (String.intercalate "\n" lines ++ "\n")
  IO.println s!"wrote {outDir}/m2_tool_vectors.txt ({body1.length + body2.length} steps)"
  -- 其它受检模块：每份文件两段固定种子的转移序列
  let seeds := [12345, 987654321]
  let _ ← AgentxxVerify.Gen.writeVectors outDir "m1_session_vectors.txt"
    "M1 SessionModule 的测试向量" "verify::SessionModule"
    (fun s => AgentxxVerify.Gen.runM1 s 600) seeds
  let _ ← AgentxxVerify.Gen.writeVectors outDir "m3_task_vectors.txt"
    "M3 TaskModule 的测试向量" "verify::TaskModule"
    (fun s => AgentxxVerify.Gen.runM3 s 600) seeds
  let _ ← AgentxxVerify.Gen.writeVectors outDir "m4_event_vectors.txt"
    "M4 EventModule 的测试向量" "verify::EventModule"
    (fun s => AgentxxVerify.Gen.runM4 s 600) seeds
  let _ ← AgentxxVerify.Gen.writeVectors outDir "m5_extension_vectors.txt"
    "M5 ExtensionModule 的测试向量" "verify::ExtensionModule / verify::DispatchPlan"
    (fun s => AgentxxVerify.Gen.runM5 s 600) seeds
  let _ ← AgentxxVerify.Gen.writeVectors outDir "m6_subscriber_vectors.txt"
    "M6 SubscriberModule 的测试向量" "verify::SubscriberModule"
    (fun s => AgentxxVerify.Gen.runM6 s 600) seeds
  return 0
