/-
测试向量生成器：把受检模块的转移序列写成文本，供 C++ 测试回放比对。

用法，由 `agent/script/lean_check.ps1` 与 `.sh` 调用：

    lake exe gen_vectors <输出目录>

生成的文件放在 `agent/test/fixtures/state_machine/` 下。每行一条转移：

    <op> <参数...> | <判定码> [<token>] [<缺失列表>]

- token 写成 `位置:代次`
- 取消返回的待处理调用写成 `标记:位置:代次:路由`，路由为 keep / aborted / abortedBefore
- 事件序列由固定种子的伪随机数生成，跨平台可复现，C++ 测试逐行回放

每个受检模块一份文件，分别是 Session、Tool、Task、Event、Extension、Subscriber。
Task、Event、Extension、Subscriber 的模型是单个记录，C++ 侧是一张容量 4 的记录表。
表的定义在 `AgentxxVerify.Table`，表级操作由 `TaskTable`、`EventTable`、`ExtensionTable`、
`SubscriberTable` 提供，见 `TableOps.lean`；生成器只负责挑键与写出结果。
-/
import AgentxxVerify

namespace AgentxxVerify.Gen

open AgentxxVerify
open AgentxxVerify.Tool

/-- 伪随机数发生器，线性同余，固定种子可复现 -/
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

/-- 一次转移的结果文本：判定码 + 新签发的 token + 缺失列表 -/
def outcomeText (o : Outcome) : String :=
  let tokPart :=
    match o.token with
    | some t => " " ++ tokStr t
    | none => ""
  let missPart :=
    if o.missing.isEmpty then ""
    else " " ++ String.intercalate " " (o.missing.map tokStr)
  s!"{codeName o.code}{tokPart}{missPart}"

/-- 结果里需要比对的部分：判定码 + 新签发的 token + 缺失列表 -/
def report (op : String) (o : Outcome) : String :=
  s!"{op} | {outcomeText o}"

/-- 取消返回的条目文本：`ok`，后面每条形如 `tag:token:route`；结果没有 token 时写 `-`

向量生成与 `--expects` 共用这一个写法，结果列表为空时不会多出行尾空格。 -/
def cancelText (outs : List Outcome) : String :=
  outs.foldl
    (fun acc o =>
      let tk :=
        match o.token with
        | some t => tokStr t
        | none => "-"
      acc ++ s!" {o.tag}:{tk}:{routeName o.route}")
    "ok"

/-- 生成器状态：模型状态、随机数、已知凭据池、下一个调用标记 -/
structure GenState where
  st : State
  rng : Nat
  pool : List Token
  tag : Nat

/-- 从池子里取一个凭据，池子为空时给一个必然失效的凭据 -/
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
  ({ g with st := s2 }, s!"cancel | {cancelText outs}")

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

/-- 生成 Tool 的一段随机转移序列 -/
def runTool (seed : Nat) (steps : Nat) : List String :=
  let init : GenState := { st := State.init, rng := seed, pool := [], tag := 0 }
  let rec go (g : GenState) : Nat → List String
    | 0 => []
    | n + 1 =>
      let (g2, line) := nextOp g
      line :: go g2 n
  go init steps

-- ---------------------------------------------------------------------------
-- 记录表：Task / Event / Extension / Subscriber
-- ---------------------------------------------------------------------------

/-- 选一个键：多数时候从表里已有的键里挑，偶尔给一个新键，用来走登记或加载的路径 -/
def pickKey {S : Type} (t : Table S) (r : Nat) (maxKey : Nat) : Nat :=
  if r % 5 == 0 then 1 + (r / 3) % maxKey
  else
    match t.records[(r / 7) % t.records.length]? with
    | some p => p.1
    | none => 1 + (r / 3) % maxKey

/-- 选一个不在表里的键；表满的时候试登记或加载，走到「表满」分支 -/
def freshKey {S : Type} (t : Table S) (r : Nat) (maxKey : Nat) : Nat :=
  let start := r % maxKey
  match (List.range maxKey).find? (fun i => !t.has (1 + (start + i) % maxKey)) with
  | some i => 1 + (start + i) % maxKey
  | none => 1 + start

-- ---------------------------------------------------------------------------
-- SessionModule：单个会话的状态机
-- ---------------------------------------------------------------------------

/-- Session 生成器状态：模型状态与随机数 -/
structure SessionGen where
  st  : Session.State
  rng : Nat

/-- 记录一次转移：更新模型状态并写出「操作 | 判定码」 -/
def sessionOut (g : SessionGen) (label : String) (res : Session.State × Code) : SessionGen × String :=
  ({ g with st := res.1 }, s!"{label} | {codeName res.2}")

def sessionRun (g : SessionGen) (op : Nat) : SessionGen × String :=
  let r := g.rng
  let s := g.st
  let ep := if r % 6 == 0 then s.writerEpoch + 1 else s.writerEpoch
  match op with
  | 0 =>
    let committed := r % 5
    let last := committed + r % 4
    let epoch := r % 4
    sessionOut g s!"open {epoch} {last} {committed}" (Session.openSession s epoch last committed)
  | 1 =>
    let count := 1 + (r / 3) % 3
    sessionOut g s!"prepare {count}" (Session.prepare s count)
  | 2 =>
    let count := if r % 3 == 0 then s.pendingCount + 1 else s.pendingCount
    sessionOut g s!"commit {count}" (Session.commit s count)
  | 3 => sessionOut g "release" (Session.release s)
  | 4 => ({ g with st := Session.cancel s }, "cancel | ok")
  | 5 => sessionOut g s!"beginTurn {ep}" (Session.beginTurn s ep)
  | 6 => sessionOut g s!"startStep {ep}" (Session.startStep s ep)
  | 7 => sessionOut g s!"endStep {ep}" (Session.endStep s ep)
  | 8 => sessionOut g s!"endTurn {ep}" (Session.endTurn s ep)
  | 9 => sessionOut g s!"declareTool {ep}" (Session.declareTool s ep)
  | 10 => sessionOut g s!"settleTool {ep}" (Session.settleTool s ep)
  | 11 =>
    -- 有未配对调用时 cut 取在它的位置前后，方便走到「cut 切开未配对调用」的拒绝分支
    let cut :=
      if s.hasOpenPair then (if r % 5 == 0 then s.openPairAt else s.openPairAt + 1)
      else 1 + r % 4
    let spanEnd := cut + 1
    sessionOut g s!"compactBegin {cut} {spanEnd}" (Session.compactionBegin s cut spanEnd)
  | 12 =>
    let cut := if r % 4 == 0 then s.compactCut + 1 else s.compactCut
    let spanEnd := if r % 5 == 0 then s.compactSpan + 1 else s.compactSpan
    let usage := r % 1000
    sessionOut g s!"compactCommit {cut} {spanEnd} {usage}"
      (Session.compactionCommit s cut spanEnd usage)
  | 13 => sessionOut g "compactAbort" (Session.compactionAbort s)
  | 14 => sessionOut g "streamBegin" (Session.streamBegin s)
  | 15 => sessionOut g "streamChunk" (Session.streamChunk s)
  | 16 => sessionOut g "streamFinalize" (Session.streamFinalize s)
  | 17 => sessionOut g "streamAbort" (Session.streamAbort s)
  | 18 =>
    let count := 1 + (r / 5) % 3
    sessionOut g s!"enqueue {count}" (Session.enqueueInput s count)
  | 19 => sessionOut g "claimInput" (Session.claimInput s)
  | 20 => sessionOut g "commitClaim" (Session.commitClaim s)
  | 21 => sessionOut g "dropClaim" (Session.dropClaim s)
  | 22 =>
    let id := 1 + r % 3
    sessionOut g s!"openInterrupt {id} {ep}" (Session.openInterrupt s id ep)
  | _ =>
    let id := if r %3 == 0 then s.interruptId + 1 else s.interruptId
    sessionOut g s!"resolveInterrupt {id} {ep}" (Session.resolveInterrupt s id ep)

/-- 按当前状态挑下一个操作：让轮次、步骤、流式与压缩的转移能走得更深 -/
def sessionChoose (g : SessionGen) : Nat :=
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

/-- 生成 Session 的一段随机转移序列 -/
def runSession (seed : Nat) (steps : Nat) : List String :=
  let rec go (g : SessionGen) : Nat → List String
    | 0 => []
    | n + 1 =>
      let g1 := { g with rng := lcg g.rng }
      let (g2, line) := sessionRun g1 (sessionChoose g1)
      line :: go g2 n
  go { st := Session.State.init, rng := seed } steps

-- ---------------------------------------------------------------------------
-- TaskModule：多条记录的表
-- ---------------------------------------------------------------------------

structure TaskGen where
  tbl : Table Task.State
  rng : Nat

/-- 对一个已有记录做转移；记录不在表里时判定码是 unknown，C++ 侧也查找不到记录 -/
def taskOut (g : TaskGen) (id : Nat) (label : String)
    (f : Task.State → Task.State × Code) : TaskGen × String :=
  let (tbl2, code) := Table.step g.tbl id f
  ({ g with tbl := tbl2 }, s!"{label} | {codeName code}")

def taskSubmit (g : TaskGen) (id : Nat) : TaskGen × String :=
  let (tbl2, code) := TaskTable.submit g.tbl id
  ({ g with tbl := tbl2 }, s!"submit {id} | {codeName code}")

def taskForget (g : TaskGen) (id : Nat) : TaskGen × String :=
  let (tbl2, gone) := TaskTable.forget g.tbl id
  ({ g with tbl := tbl2 }, s!"forget {id} | {gone}")

def taskRouteText (s : Task.State) : String :=
  match Task.deliverRoute s with
  | .toWaiter => "toWaiter"
  | .toSession => "toSession"
  | .eventOnly => "eventOnly"

def taskRun (g : TaskGen) (op : Nat) (id : Nat) : TaskGen × String :=
  let r := g.rng
  match op with
  | 0 => taskSubmit g id
  | 1 => taskOut g id s!"admit {id}" Task.admit
  | 2 => taskOut g id s!"start {id}" Task.start
  | 3 =>
    let ok := r % 2 == 0
    taskOut g id s!"finish {id} {if ok then (1 : Nat) else 0}" (fun s => Task.finish s ok)
  | 4 => taskOut g id s!"cancel {id}" Task.cancel
  | 5 => taskOut g id s!"waiter {id}" Task.registerWaiter
  | 6 => taskOut g id s!"deliver {id}" Task.deliver
  | 7 => taskOut g id s!"claim {id}" Task.claimResult
  | 8 => taskOut g id s!"prune {id}" Task.prune
  | 9 => taskForget g id
  | _ =>
    match g.tbl.get id with
    | some s => (g, s!"route {id} | {taskRouteText s}")
    | none => (g, s!"route {id} | eventOnly")

/-- Task 选键与操作：按记录所处的阶段偏向下一步能推进的操作 -/
def taskChoose (g : TaskGen) (r : Nat) : Nat × Nat :=
  let id := pickKey g.tbl r 5
  let sel := (r / 7) % 100
  let other := (r / 13) % 11
  match (if g.tbl.size >= g.tbl.cap && sel < 15 then some ((freshKey g.tbl r 5, 0)) else none) with
  | some pair => pair
  | none =>
  match g.tbl.get id with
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

def runTask (seed : Nat) (steps : Nat) : List String :=
  let rec go (g : TaskGen) : Nat → List String
    | 0 => []
    | n + 1 =>
      let g1 := { g with rng := lcg g.rng }
      let (id, op) := taskChoose g1 g1.rng
      let (g2, line) := taskRun g1 op id
      line :: go g2 n
  go { tbl := Table.empty, rng := seed } steps

-- ---------------------------------------------------------------------------
-- EventModule：多条记录的表
-- ---------------------------------------------------------------------------

structure EventGen where
  tbl : Table Event.State
  rng : Nat

def eventOut (g : EventGen) (key : Nat) (label : String)
    (f : Event.State → Event.State × Code) : EventGen × String :=
  let (tbl2, code) := Table.step g.tbl key f
  ({ g with tbl := tbl2 }, s!"{label} | {codeName code}")

def eventDefine (g : EventGen) (key : Nat) : EventGen × String :=
  let r := g.rng
  let owner := if r % 2 == 0 then 10 else 11
  let mask := if r % 4 == 0 then (2 : Nat) else 0
  let label := s!"define {key} {owner} {mask}"
  let (tbl2, code) := EventTable.define g.tbl key owner mask
  ({ g with tbl := tbl2 }, s!"{label} | {codeName code}")

def eventForget (g : EventGen) (key : Nat) : EventGen × String :=
  let (tbl2, gone) := EventTable.forget g.tbl key
  ({ g with tbl := tbl2 }, s!"forget {key} | {gone}")

/-- 发布/结束/移除的调用者：多数时候用记录里的 owner，偶尔给其他订阅者 -/
def eventWho (r : Nat) : Nat :=
  match (r / 3) % 4 with
  | 0 => 10
  | 1 => 11
  | 2 => 1
  | _ => 2

def eventRun (g : EventGen) (op : Nat) (key : Nat) : EventGen × String :=
  let r := g.rng
  let who : Nat :=
    match g.tbl.get key with
    | some s => if r % 4 == 0 then eventWho r else s.owner
    | none => eventWho r
  match op with
  | 0 => eventDefine g key
  | 1 => eventOut g key s!"publish {key} {who}" (fun s => Event.publish s who)
  | 2 => eventOut g key s!"end {key} {who}" (fun s => Event.endEvent s who)
  | 3 => eventOut g key s!"remove {key} {who}" (fun s => Event.remove s who)
  | 4 => eventForget g key
  | 5 => eventOut g key s!"watch {key}" Event.watch
  | 6 => eventOut g key s!"fulfill {key}" Event.fulfill
  | 7 => eventOut g key s!"expire {key}" Event.expire
  | 8 => eventOut g key s!"cancelWait {key}" Event.cancelWait
  | 9 => eventOut g key s!"armTimer {key}" Event.armTimer
  | 10 => eventOut g key s!"fireTimer {key}" Event.fireTimer
  | _ => eventOut g key s!"cancelTimer {key}" Event.cancelTimer

/-- Event 选键与操作：按事件现状偏向能推进一步的操作 -/
def eventChoose (g : EventGen) (r : Nat) : Nat × Nat :=
  let key := pickKey g.tbl r 5
  let sel := (r / 7) % 100
  let other := (r / 13) % 12
  match (if g.tbl.size >= g.tbl.cap && sel < 15 then some ((freshKey g.tbl r 5, 0)) else none) with
  | some pair => pair
  | none =>
  match g.tbl.get key with
  | none => (key, if sel < 55 then 0 else other)
  | some s =>
    if s.ev == Event.EvState.removed then (key, if sel < 55 then 4 else other)
    else if s.wait == Event.WaitState.pending then
      (key, if sel < 35 then 6 else if sel < 55 then 7 else if sel < 70 then 8 else other)
    else if s.timerArmed then
      (key, if sel < 30 then 10 else if sel < 45 then 11 else other)
    else if sel < 20 then (key, 5)
    else if sel < 38 then (key, 1)
    else if sel < 55 then (key, 2)
    else if sel < 62 then (key, 9)
    else if sel < 67 then (key, 3)
    else (key, other)

def runEvent (seed : Nat) (steps : Nat) : List String :=
  let rec go (g : EventGen) : Nat → List String
    | 0 => []
    | n + 1 =>
      let g1 := { g with rng := lcg g.rng }
      let (key, op) := eventChoose g1 g1.rng
      let (g2, line) := eventRun g1 op key
      line :: go g2 n
  go { tbl := Table.empty, rng := seed } steps

-- ---------------------------------------------------------------------------
-- ExtensionModule：多条记录的表和分发计划
-- ---------------------------------------------------------------------------

structure ExtensionGen where
  tbl  : Table Extension.State
  plan : Extension.Plan
  rng  : Nat

def extensionOut (g : ExtensionGen) (id : Nat) (label : String)
    (f : Extension.State → Extension.State × Code) : ExtensionGen × String :=
  let (tbl2, code) := Table.step g.tbl id f
  ({ g with tbl := tbl2 }, s!"{label} | {codeName code}")

/-- 带代次参数的操作：代次由记录状态与随机数决定 -/
def extensionGenOp (g : ExtensionGen) (id : Nat) (opName : String) (genOf : Extension.State → Nat)
    (f : Extension.State → Nat → Extension.State × Code) : ExtensionGen × String :=
  match g.tbl.get id with
  | none => (g, s!"{opName} {id} 0 | unknown")
  | some s =>
    let gen := genOf s
    let (s2, code) := f s gen
    ({ g with tbl := g.tbl.put id s2 }, s!"{opName} {id} {gen} | {codeName code}")

def extensionLoad (g : ExtensionGen) (id : Nat) : ExtensionGen × String :=
  let (tbl2, code) := ExtensionTable.load g.tbl id
  ({ g with tbl := tbl2 }, s!"load {id} | {codeName code}")

def extensionForget (g : ExtensionGen) (id : Nat) : ExtensionGen × String :=
  let (tbl2, gone) := ExtensionTable.forget g.tbl id
  ({ g with tbl := tbl2 }, s!"forget {id} | {gone}")

def extensionPlanOpen (g : ExtensionGen) : ExtensionGen × String :=
  let r := g.rng
  let listeners : List Nat :=
    if r % 3 == 0 then [] else if r % 2 == 0 then [101, 102] else [101, 102, 103]
  let argText := listeners.foldl (fun acc l => acc ++ " " ++ toString l) ""
  let (p2, code) := Extension.planDispatch g.plan listeners
  ({ g with plan := p2 }, s!"planOpen{argText} | {codeName code}")

def extensionPlanNext (g : ExtensionGen) : ExtensionGen × String :=
  let (p2, l?, code) := Extension.nextListener g.plan
  let l := match l? with
    | some x => toString x
    | none => "-"
  ({ g with plan := p2 }, s!"planNext | {codeName code} {l}")

def extensionRun (g : ExtensionGen) (op : Nat) (id : Nat) : ExtensionGen × String :=
  let r := g.rng
  let tokGen : Extension.State → Nat := fun s => if r % 4 == 0 then s.gen + 1 else s.gen
  match op with
  | 0 => extensionLoad g id
  | 1 => extensionOut g id s!"stop {id}" Extension.stopInstance
  | 2 => extensionOut g id s!"destroy {id}" Extension.destroyInstance
  | 3 => extensionForget g id
  | 4 => extensionGenOp g id "beginMount" (fun s => if r % 3 == 0 then s.gen else s.gen + 1)
           (fun s n => Extension.beginMount s n)
  | 5 => extensionGenOp g id "register" tokGen (fun s n => Extension.registerItem s n)
  | 6 => extensionGenOp g id "seal" tokGen (fun s n => Extension.sealMount s n)
  | 7 => extensionGenOp g id "unmountBegin" tokGen (fun s n => Extension.unmountBegin s n)
  | 8 => extensionGenOp g id "acquireLease" tokGen (fun s n => Extension.acquireLease s n)
  | 9 => extensionOut g id s!"releaseLease {id}" Extension.releaseLease
  | 10 => extensionOut g id s!"cleanupComplete {id}" Extension.cleanupComplete
  | 11 => extensionOut g id s!"cleanupTimeout {id}" Extension.cleanupTimeout
  | 12 => extensionOut g id s!"receiveReceipt {id}" Extension.receiveReceipt
  | 13 => extensionPlanOpen g
  | 14 => extensionPlanNext g
  | 15 =>
    let l : Nat := if r % 2 == 0 then 101 else 102
    let (p2, code) := Extension.leaveListener g.plan l
    ({ g with plan := p2 }, s!"planLeave {l} | {codeName code}")
  | _ =>
    let (p2, code) := Extension.closePlan g.plan
    ({ g with plan := p2 }, s!"planClose | {codeName code}")

/-- Extension 选键与操作：按实例与挂载状态偏向能推进一步的操作；少量盘子留给分发计划 -/
def extensionChoose (g : ExtensionGen) (r : Nat) : Nat × Nat :=
  let id := pickKey g.tbl r 5
  let sel := (r / 7) % 100
  let other := (r / 13) % 17
  if sel >= 92 then (id, 13 + (r / 17) % 4)
  else if g.tbl.size >= g.tbl.cap && sel < 12 then (freshKey g.tbl r 5, 0)
  else
    match g.tbl.get id with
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

def runExtension (seed : Nat) (steps : Nat) : List String :=
  let rec go (g : ExtensionGen) : Nat → List String
    | 0 => []
    | n + 1 =>
      let g1 := { g with rng := lcg g.rng }
      let (id, op) := extensionChoose g1 g1.rng
      let (g2, line) := extensionRun g1 op id
      line :: go g2 n
  go { tbl := Table.empty, plan := ({} : Extension.Plan), rng := seed } steps

-- ---------------------------------------------------------------------------
-- SubscriberModule：多条记录的表
-- ---------------------------------------------------------------------------

structure SubscriberGen where
  tbl : Table Subscriber.State
  rng : Nat

def subscriberOut (g : SubscriberGen) (id : Nat) (label : String)
    (f : Subscriber.State → Subscriber.State × Code) : SubscriberGen × String :=
  let (tbl2, code) := Table.step g.tbl id f
  ({ g with tbl := tbl2 }, s!"{label} | {codeName code}")

/-- 参数由记录状态决定的操作：发布序号与确认序号 -/
def subscriberArgOp (g : SubscriberGen) (id : Nat) (opName : String) (argOf : Subscriber.State → Nat)
    (f : Subscriber.State → Nat → Subscriber.State × Code) : SubscriberGen × String :=
  match g.tbl.get id with
  | none => (g, s!"{opName} {id} 0 | unknown")
  | some s =>
    let a := argOf s
    let (s2, code) := f s a
    ({ g with tbl := g.tbl.put id s2 }, s!"{opName} {id} {a} | {codeName code}")

def subscriberAttach (g : SubscriberGen) (id : Nat) : SubscriberGen × String :=
  let r := g.rng
  let seq := r % 4
  let (tbl2, code) := SubscriberTable.attach g.tbl id seq
  ({ g with tbl := tbl2 }, s!"attach {id} {seq} | {codeName code}")

def subscriberForget (g : SubscriberGen) (id : Nat) : SubscriberGen × String :=
  let (tbl2, gone) := SubscriberTable.forget g.tbl id
  ({ g with tbl := tbl2 }, s!"forget {id} | {gone}")

def subscriberReplayText (s : Subscriber.State) (afterSeq : Nat) : String :=
  match Subscriber.replayRequest s afterSeq with
  | .range lo hi => s!"range {lo} {hi}"
  | .fullSync => "fullSync"
  | .stale => "stale"

def subscriberRun (g : SubscriberGen) (op : Nat) (id : Nat) : SubscriberGen × String :=
  let r := g.rng
  match op with
  | 0 => subscriberAttach g id
  | 1 => subscriberOut g id s!"detach {id}" Subscriber.detach
  | 2 => subscriberForget g id
  | 3 => subscriberArgOp g id "publish"
           (fun s => if r % 5 == 0 then s.publishedSeq else s.publishedSeq + 1 + r % 2)
           (fun s a => Subscriber.publish s a)
  | 4 => subscriberArgOp g id "ack"
           (fun s =>
             if r % 5 == 0 then s.watermark - 1
             else
               let span := if s.publishedSeq > s.watermark then s.publishedSeq - s.watermark + 1 else 1
               s.watermark + r % span)
           (fun s a => Subscriber.ack s a)
  | 5 =>
    match g.tbl.get id with
    | none => (g, s!"replay {id} {r % 4} | stale")
    | some s =>
      let after := r % (s.publishedSeq + 2)
      (g, s!"replay {id} {after} | {subscriberReplayText s after}")
  | 6 =>
    let seq := r % 3
    let (tbl2, code) := SubscriberTable.setRetainedFrom g.tbl id seq
    ({ g with tbl := tbl2 }, s!"retain {id} {seq} | {codeName code}")
  | 7 => subscriberOut g id s!"beginGrace {id}" Subscriber.beginGrace
  | 8 =>
    let all := r % 2 == 0
    subscriberOut g id s!"expireGrace {id} {if all then (1 : Nat) else 0}"
      (fun s => Subscriber.expireGrace s all)
  | _ => subscriberOut g id s!"reconnected {id}" Subscriber.reconnected

/-- Subscriber 选键与操作：按是否关注偏向发布/确认/重放，或重新关注 -/
def subscriberChoose (g : SubscriberGen) (r : Nat) : Nat × Nat :=
  let id := pickKey g.tbl r 5
  let sel := (r / 7) % 100
  let other := (r / 13) % 10
  match (if g.tbl.size >= g.tbl.cap && sel < 12 then some ((freshKey g.tbl r 5, 0)) else none) with
  | some pair => pair
  | none =>
  match g.tbl.get id with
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

def runSubscriber (seed : Nat) (steps : Nat) : List String :=
  let rec go (g : SubscriberGen) : Nat → List String
    | 0 => []
    | n + 1 =>
      let g1 := { g with rng := lcg g.rng }
      let (id, op) := subscriberChoose g1 g1.rng
      let (g2, line) := subscriberRun g1 op id
      line :: go g2 n
  go { tbl := Table.empty, rng := seed } steps

-- ---------------------------------------------------------------------------
-- 写文件
-- ---------------------------------------------------------------------------

/-- 写一份向量文件：每段的开头是 `reset | ok`；返回写入的步数 -/
def writeVectors (outDir fileName title note : String) (run : Nat → List String)
    (seeds : List Nat) : IO Nat := do
  let header : List String :=
    [ s!"# {title}，由 agent/test/lean/GenVectors.lean 生成，勿手改"
    , "# 每行: <op> <参数...> | <预期结果>"
    , s!"# 回放: agentxx_test state_machine，C++ 侧按同一顺序调用 {note}，逐行比对"
    ]
  let mut lines := header
  let mut total := 0
  let mut seg := 0
  for seed in seeds do
    seg := seg + 1
    let body := run seed
    lines := lines ++ [ s!"# 向量段 {seg}，种子 {seed}", "reset | ok" ] ++ body
    total := total + body.length
  IO.FS.writeFile (System.FilePath.mk (outDir ++ "/" ++ fileName))
    (String.intercalate "\n" lines ++ "\n")
  IO.println s!"wrote {outDir}/{fileName} ({total} steps)"
  return total

-- ---------------------------------------------------------------------------
-- 操作序列求值，用于 `--expects`：按给定的操作行跑模型，写出「操作 | 预期结果」
-- 给 `agentxx_test --verify-eval` 与 `agent/script/verify_shrink` 用
-- ---------------------------------------------------------------------------

/-- 只认十进制数字；`String.toNat?` 对符号和空串太宽松 -/
def parseNat (s : String) : Option Nat :=
  if s.isEmpty || !s.all (fun c => '0' ≤ c && c ≤ '9') then none
  else some (s.foldl (fun acc c => acc * 10 + (c.toNat - '0'.toNat)) 0)

private def dropHeadWs : List Char → List Char
  | c :: rest => if c = ' ' || c = '\t' || c = '\r' then dropHeadWs rest else c :: rest
  | [] => []

/-- 去掉首尾空白，包括空格、制表符与回车 -/
def trimWs (s : String) : String :=
  String.ofList ((dropHeadWs s.toList).reverse |> dropHeadWs |> List.reverse)

private def splitWsGo (acc : List String) (cur : List Char) : List Char → List String
  | [] =>
    if cur.isEmpty then acc.reverse else (String.ofList cur.reverse :: acc).reverse
  | c :: rest =>
    if c = ' ' || c = '\t' then
      splitWsGo (if cur.isEmpty then acc else String.ofList cur.reverse :: acc) [] rest
    else
      splitWsGo acc (c :: cur) rest

/-- 按空白切分一行，与 C++ 侧 `splitSpaces` 一致：连续的空白算一个分隔，不收空项 -/
def splitWs (s : String) : List String :=
  splitWsGo [] [] (s.toList ++ [' '])

/-- 解析凭据文本 `位置:代次` -/
def parseTok (s : String) : Option Token :=
  match s.splitOn ":" with
  | [a, b] =>
    match parseNat a, parseNat b with
    | some i, some g => some { idx := i, gen := g }
    | _, _ => none
  | _ => none

private def parseNats : List String → Option (List Nat)
  | [] => some []
  | s :: rest =>
    match parseNat s, parseNats rest with
    | some n, some ns => some (n :: ns)
    | _, _ => none

/-- 表内一条记录的转移：记录不在表里时结果是 unknown -/
private def tableStep {S : Type} (tbl : Table S) (id : Nat)
    (f : S → S × Code) : Table S × String :=
  let (tbl2, code) := Table.step tbl id f
  (tbl2, codeName code)

/-- Session 操作行求值 -/
def sessionEval (st : Session.State) (parts : List String) : Option (Session.State × String) :=
  let codeOut (r : Session.State × Code) : Option (Session.State × String) := some (r.1, codeName r.2)
  match parts with
  | ["reset"] => some (Session.State.init, "ok")
  | ["cancel"] => some (Session.cancel st, "ok")
  | ["release"] => codeOut (Session.release st)
  | ["streamBegin"] => codeOut (Session.streamBegin st)
  | ["streamChunk"] => codeOut (Session.streamChunk st)
  | ["streamFinalize"] => codeOut (Session.streamFinalize st)
  | ["streamAbort"] => codeOut (Session.streamAbort st)
  | ["compactAbort"] => codeOut (Session.compactionAbort st)
  | ["claimInput"] => codeOut (Session.claimInput st)
  | ["commitClaim"] => codeOut (Session.commitClaim st)
  | ["dropClaim"] => codeOut (Session.dropClaim st)
  | ["open", a, b, c] => do
    let ep ← parseNat a
    let last ← parseNat b
    let committed ← parseNat c
    codeOut (Session.openSession st ep last committed)
  | ["prepare", a] => do
    let n ← parseNat a
    codeOut (Session.prepare st n)
  | ["commit", a] => do
    let n ← parseNat a
    codeOut (Session.commit st n)
  | ["enqueue", a] => do
    let n ← parseNat a
    codeOut (Session.enqueueInput st n)
  | ["beginTurn", a] => do
    let ep ← parseNat a
    codeOut (Session.beginTurn st ep)
  | ["startStep", a] => do
    let ep ← parseNat a
    codeOut (Session.startStep st ep)
  | ["endStep", a] => do
    let ep ← parseNat a
    codeOut (Session.endStep st ep)
  | ["endTurn", a] => do
    let ep ← parseNat a
    codeOut (Session.endTurn st ep)
  | ["declareTool", a] => do
    let ep ← parseNat a
    codeOut (Session.declareTool st ep)
  | ["settleTool", a] => do
    let ep ← parseNat a
    codeOut (Session.settleTool st ep)
  | ["compactBegin", a, b] => do
    let cut ← parseNat a
    let spanEnd ← parseNat b
    codeOut (Session.compactionBegin st cut spanEnd)
  | ["compactCommit", a, b, c] => do
    let cut ← parseNat a
    let spanEnd ← parseNat b
    let usage ← parseNat c
    codeOut (Session.compactionCommit st cut spanEnd usage)
  | ["openInterrupt", a, b] => do
    let id ← parseNat a
    let ep ← parseNat b
    codeOut (Session.openInterrupt st id ep)
  | ["resolveInterrupt", a, b] => do
    let id ← parseNat a
    let ep ← parseNat b
    codeOut (Session.resolveInterrupt st id ep)
  | _ => none

/-- Tool 操作行求值 -/
def toolEval (st : State) (parts : List String) : Option (State × String) :=
  match parts with
  | ["reset"] => some (State.init, "ok")
  | ["declare", a, b] => do
    let step ← parseNat a
    let tag ← parseNat b
    let (s2, o) := declare st step tag
    some (s2, outcomeText o)
  | ["decide", t, d, a] => do
    let tok ← parseTok t
    let dec ← match d with
      | "allow" => some Decision.allow
      | "deny" => some Decision.deny
      | "ask" => some Decision.ask
      | _ => none
    let step ← parseNat a
    let (s2, o) := decide st tok dec step
    some (s2, outcomeText o)
  | ["resolveAsk", t, o] => do
    let tok ← parseTok t
    let oc ← match o with
      | "allowedOnce" => some AskOutcome.allowedOnce
      | "rejected" => some AskOutcome.rejected
      | "canceled" => some AskOutcome.canceled
      | "unavailable" => some AskOutcome.unavailable
      | _ => none
    let (s2, out) := resolveAsk st tok oc
    some (s2, outcomeText out)
  | ["grant", t] => do
    let tok ← parseTok t
    let (s2, o) := grant st tok
    some (s2, outcomeText o)
  | ["dispatch", t] => do
    let tok ← parseTok t
    let (s2, o) := dispatch st tok
    some (s2, outcomeText o)
  | ["settle", t] => do
    let tok ← parseTok t
    let (s2, o) := settle st tok
    some (s2, outcomeText o)
  | ["publish", t] => do
    let tok ← parseTok t
    let (s2, o) := publish st tok
    some (s2, outcomeText o)
  | ["cancel"] =>
    let (s2, outs) := cancel st
    some (s2, cancelText outs)
  | ["stepEnd", a] => do
    let step ← parseNat a
    let (s2, o) := stepEnd st step
    some (s2, outcomeText o)
  | _ => none

-- ---------------------------------------------------------------------------
-- 各模块的操作行求值：Task / Event / Extension / Subscriber
-- ---------------------------------------------------------------------------

/-- Task 操作行求值，表容量 4，键为任务号 -/
def taskEval (tbl : Table Task.State) (parts : List String) :
    Option (Table Task.State × String) :=
  match parts with
  | ["reset"] => some (Table.empty, "ok")
  | ["submit", a] => do
    let id ← parseNat a
    let (tbl2, code) := TaskTable.submit tbl id
    some (tbl2, codeName code)
  | ["admit", a] => do
    let id ← parseNat a
    some (tableStep tbl id Task.admit)
  | ["start", a] => do
    let id ← parseNat a
    some (tableStep tbl id Task.start)
  | ["finish", a, b] => do
    let id ← parseNat a
    let ok ← parseNat b
    some (tableStep tbl id (fun s => Task.finish s (ok != 0)))
  | ["cancel", a] => do
    let id ← parseNat a
    some (tableStep tbl id Task.cancel)
  | ["waiter", a] => do
    let id ← parseNat a
    some (tableStep tbl id Task.registerWaiter)
  | ["deliver", a] => do
    let id ← parseNat a
    some (tableStep tbl id Task.deliver)
  | ["claim", a] => do
    let id ← parseNat a
    some (tableStep tbl id Task.claimResult)
  | ["prune", a] => do
    let id ← parseNat a
    some (tableStep tbl id Task.prune)
  | ["forget", a] => do
    let id ← parseNat a
    let (tbl2, gone) := TaskTable.forget tbl id
    some (tbl2, if gone then "true" else "false")
  | ["route", a] => do
    let id ← parseNat a
    match tbl.get id with
    | some s => some (tbl, taskRouteText s)
    | none => some (tbl, "eventOnly")
  | _ => none

/-- Event 操作行求值，表容量 4，键为事件号 -/
def eventEval (tbl : Table Event.State) (parts : List String) :
    Option (Table Event.State × String) :=
  match parts with
  | ["reset"] => some (Table.empty, "ok")
  | ["define", k, a, b] => do
    let key ← parseNat k
    let owner ← parseNat a
    let mask ← parseNat b
    let (tbl2, code) := EventTable.define tbl key owner mask
    some (tbl2, codeName code)
  | ["publish", k, a] => do
    let key ← parseNat k
    let who ← parseNat a
    some (tableStep tbl key (fun s => Event.publish s who))
  | ["end", k, a] => do
    let key ← parseNat k
    let who ← parseNat a
    some (tableStep tbl key (fun s => Event.endEvent s who))
  | ["remove", k, a] => do
    let key ← parseNat k
    let who ← parseNat a
    some (tableStep tbl key (fun s => Event.remove s who))
  | ["forget", k] => do
    let key ← parseNat k
    let (tbl2, gone) := EventTable.forget tbl key
    some (tbl2, if gone then "true" else "false")
  | ["watch", k] => do
    let key ← parseNat k
    some (tableStep tbl key Event.watch)
  | ["fulfill", k] => do
    let key ← parseNat k
    some (tableStep tbl key Event.fulfill)
  | ["expire", k] => do
    let key ← parseNat k
    some (tableStep tbl key Event.expire)
  | ["cancelWait", k] => do
    let key ← parseNat k
    some (tableStep tbl key Event.cancelWait)
  | ["armTimer", k] => do
    let key ← parseNat k
    some (tableStep tbl key Event.armTimer)
  | ["fireTimer", k] => do
    let key ← parseNat k
    some (tableStep tbl key Event.fireTimer)
  | ["cancelTimer", k] => do
    let key ← parseNat k
    some (tableStep tbl key Event.cancelTimer)
  | _ => none

/-- Extension 求值状态：记录表 + 分发计划 -/
structure ExtensionEvalState where
  tbl  : Table Extension.State
  plan : Extension.Plan

/-- Extension 表内记录的转移，分发计划保持不变 -/
private def extensionTableStep (st : ExtensionEvalState) (id : Nat) (f : Extension.State → Extension.State × Code) :
    ExtensionEvalState × String :=
  let (tbl2, out) := tableStep st.tbl id f
  ({ st with tbl := tbl2 }, out)

/-- Extension 操作行求值 -/
def extensionEval (st : ExtensionEvalState) (parts : List String) : Option (ExtensionEvalState × String) :=
  match parts with
  | ["reset"] => some ({ tbl := Table.empty, plan := {} }, "ok")
  | ["load", a] => do
    let id ← parseNat a
    let (tbl2, code) := ExtensionTable.load st.tbl id
    some ({ st with tbl := tbl2 }, codeName code)
  | ["stop", a] => do
    let id ← parseNat a
    some (extensionTableStep st id Extension.stopInstance)
  | ["destroy", a] => do
    let id ← parseNat a
    some (extensionTableStep st id Extension.destroyInstance)
  | ["forget", a] => do
    let id ← parseNat a
    let (tbl2, gone) := ExtensionTable.forget st.tbl id
    some ({ st with tbl := tbl2 }, if gone then "true" else "false")
  | ["releaseLease", a] => do
    let id ← parseNat a
    some (extensionTableStep st id Extension.releaseLease)
  | ["cleanupComplete", a] => do
    let id ← parseNat a
    some (extensionTableStep st id Extension.cleanupComplete)
  | ["cleanupTimeout", a] => do
    let id ← parseNat a
    some (extensionTableStep st id Extension.cleanupTimeout)
  | ["receiveReceipt", a] => do
    let id ← parseNat a
    some (extensionTableStep st id Extension.receiveReceipt)
  | ["beginMount", a, g] => do
    let id ← parseNat a
    let gen ← parseNat g
    some (extensionTableStep st id (fun s => Extension.beginMount s gen))
  | ["register", a, g] => do
    let id ← parseNat a
    let gen ← parseNat g
    some (extensionTableStep st id (fun s => Extension.registerItem s gen))
  | ["seal", a, g] => do
    let id ← parseNat a
    let gen ← parseNat g
    some (extensionTableStep st id (fun s => Extension.sealMount s gen))
  | ["unmountBegin", a, g] => do
    let id ← parseNat a
    let gen ← parseNat g
    some (extensionTableStep st id (fun s => Extension.unmountBegin s gen))
  | ["acquireLease", a, g] => do
    let id ← parseNat a
    let gen ← parseNat g
    some (extensionTableStep st id (fun s => Extension.acquireLease s gen))
  | ["planNext"] =>
    let (p2, l?, code) := Extension.nextListener st.plan
    let l := match l? with
      | some x => toString x
      | none => "-"
    some ({ st with plan := p2 }, s!"{codeName code} {l}")
  | ["planLeave", a] => do
    let l ← parseNat a
    let (p2, code) := Extension.leaveListener st.plan l
    some ({ st with plan := p2 }, codeName code)
  | ["planClose"] =>
    let (p2, code) := Extension.closePlan st.plan
    some ({ st with plan := p2 }, codeName code)
  | "planOpen" :: rest => do
    let ls ← parseNats rest
    let (p2, code) := Extension.planDispatch st.plan ls
    some ({ st with plan := p2 }, codeName code)
  | _ => none

/-- Subscriber 操作行求值，表容量 4，键为订阅号 -/
def subscriberEval (tbl : Table Subscriber.State) (parts : List String) :
    Option (Table Subscriber.State × String) :=
  match parts with
  | ["reset"] => some (Table.empty, "ok")
  | ["attach", a, b] => do
    let id ← parseNat a
    let seq ← parseNat b
    let (tbl2, code) := SubscriberTable.attach tbl id seq
    some (tbl2, codeName code)
  | ["detach", a] => do
    let id ← parseNat a
    some (tableStep tbl id Subscriber.detach)
  | ["forget", a] => do
    let id ← parseNat a
    let (tbl2, gone) := SubscriberTable.forget tbl id
    some (tbl2, if gone then "true" else "false")
  | ["publish", a, b] => do
    let id ← parseNat a
    let seq ← parseNat b
    some (tableStep tbl id (fun s => Subscriber.publish s seq))
  | ["ack", a, b] => do
    let id ← parseNat a
    let seq ← parseNat b
    some (tableStep tbl id (fun s => Subscriber.ack s seq))
  | ["replay", a, b] => do
    let id ← parseNat a
    let after ← parseNat b
    match tbl.get id with
    | none => some (tbl, "stale")
    | some s => some (tbl, subscriberReplayText s after)
  | ["retain", a, b] => do
    let id ← parseNat a
    let seq ← parseNat b
    some (tableStep tbl id (fun s => Subscriber.setRetainedFrom s seq))
  | ["beginGrace", a] => do
    let id ← parseNat a
    some (tableStep tbl id Subscriber.beginGrace)
  | ["expireGrace", a, b] => do
    let id ← parseNat a
    let all ← parseNat b
    some (tableStep tbl id (fun s => Subscriber.expireGrace s (all != 0)))
  | ["reconnected", a] => do
    let id ← parseNat a
    some (tableStep tbl id Subscriber.reconnected)
  | _ => none

/-- 依次跑完操作行，返回「操作 | 预期结果」各行 -/
private def runEval {S : Type} (init : S) (step : S → List String → Option (S × String))
    (lines : List String) : Except String (List String) :=
  let rec go (st : S) : List String → Except String (List String)
    | [] => .ok []
    | l :: rest =>
      let parts := splitWs l
      match step st parts with
      | none => .error s!"无法求值的操作行: {l}"
      | some (st2, out) =>
        match go st2 rest with
        | .error e => .error e
        | .ok tail => .ok ((s!"{String.intercalate " " parts} | {out}") :: tail)
  go init lines

/-- 按模块名求值整段操作序列，模块名是 session、tool、task、event、extension、subscriber -/
def evalOps (moduleName : String) (opLines : List String) : Except String (List String) :=
  match moduleName with
  | "session" => runEval Session.State.init sessionEval opLines
  | "tool" => runEval (State.init : State) toolEval opLines
  | "task" => runEval (Table.empty : Table Task.State) taskEval opLines
  | "event" => runEval (Table.empty : Table Event.State) eventEval opLines
  | "extension" => runEval ({ tbl := Table.empty, plan := {} } : ExtensionEvalState) extensionEval opLines
  | "subscriber" => runEval (Table.empty : Table Subscriber.State) subscriberEval opLines
  | _ => .error s!"未知模块 `{moduleName}`，可用 session、tool、task、event、extension、subscriber"

end AgentxxVerify.Gen

/-- 命令行参数：输出目录、种子、步数与 `--expects` 模式 -/
structure GenOptions where
  outDir  : Option String := none
  seeds   : List Nat := []
  steps   : Nat := 600
  toolSteps : Nat := 400
  expects : Option String := none

private def needNat (flag v : String) : Except String Nat :=
  match AgentxxVerify.Gen.parseNat v with
  | some n => .ok n
  | none => .error s!"{flag} 需要数字，得到 `{v}`"

private def parseGenOptions : List String → Except String GenOptions
  | [] => .ok {}
  | "--seed" :: v :: rest => do
    let n ← needNat "--seed" v
    let o ← parseGenOptions rest
    -- 递归先走完后面的参数，这里往前插才能保持命令行上的顺序
    return { o with seeds := n :: o.seeds }
  | "--steps" :: v :: rest => do
    let n ← needNat "--steps" v
    let o ← parseGenOptions rest
    return { o with steps := n }
  | "--tool-steps" :: v :: rest => do
    let n ← needNat "--tool-steps" v
    let o ← parseGenOptions rest
    return { o with toolSteps := n }
  | "--expects" :: v :: rest => do
    let o ← parseGenOptions rest
    return { o with expects := some v }
  | "--seed" :: [] | "--steps" :: [] | "--tool-steps" :: [] | "--expects" :: [] =>
    .error "选项后面缺少参数"
  | a :: rest =>
    if a.toList.head? == some '-' then .error s!"未知选项 `{a}`"
    else do
      let o ← parseGenOptions rest
      return { o with outDir := some a }

/-- `--expects` 模式：按操作文件跑模型，写出 `expects.txt` -/
private def runExpects (outDir opsPath : String) : IO UInt32 := do
  let text ← IO.FS.readFile (System.FilePath.mk opsPath)
  let lines := ((text.splitOn "\n").map AgentxxVerify.Gen.trimWs).filter
    (fun l => !l.isEmpty && l.toList.head? != some '#')
  let (modName?, body) :=
    match lines with
    | l :: rest =>
      match AgentxxVerify.Gen.splitWs l with
      | ["module", m] => (some m, rest)
      | _ => (none, rest)
    | [] => (none, [])
  let m ← match modName? with
    | some m => pure m
    | none => do
      IO.eprintln s!"[gen_vectors] {opsPath} 第一行应是 `module <模块名>`，模块名是 session、tool、task、event、extension、subscriber"
      return 1
  match AgentxxVerify.Gen.evalOps m body with
  | .error e =>
    IO.eprintln s!"[gen_vectors] {e}"
    return 1
  | .ok outs =>
    let header :=
      [ "# 操作序列的模型预期结果，由 gen_vectors --expects 生成，给 verify_shrink 用"
      , "# 每行: <op> <参数...> | <预期结果>" ]
    IO.FS.writeFile (System.FilePath.mk (outDir ++ "/expects.txt"))
      (String.intercalate "\n" (header ++ outs) ++ "\n")
    IO.println s!"wrote {outDir}/expects.txt ({outs.length} ops)"
    return 0

/-- 默认模式：写模型清单与各模块的测试向量 -/
private def runGenerate (outDir : String) (opts : GenOptions) : IO UInt32 := do
  -- 模型清单：判定码、枚举、结构字段与操作名，读 AgentxxVerify 的 olean 环境导出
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
  let seeds := if opts.seeds.isEmpty then [12345, 987654321] else opts.seeds
  let header :=
    [ "# ToolModule 的测试向量，由 agent/test/lean/GenVectors.lean 生成，勿手改"
    , "# 每行: <op> <参数...> | <判定码> [token] [缺失列表]"
    , "# 回放: agentxx_test state_machine，C++ 侧按同一顺序调用 verify::ToolModule，逐行比对"
    ]
  -- 每段以 `reset` 开头：C++ 侧据此重建模块的初始状态
  let mut seg := 0
  let mut toolLines := header
  let mut toolTotal := 0
  for seed in seeds do
    seg := seg + 1
    let body := AgentxxVerify.Gen.runTool seed opts.toolSteps
    toolLines := toolLines ++ [ s!"# 向量段 {seg}，种子 {seed}", "reset | ok" ] ++ body
    toolTotal := toolTotal + body.length
  IO.FS.writeFile (System.FilePath.mk (outDir ++ "/tool_vectors.txt"))
    (String.intercalate "\n" toolLines ++ "\n")
  IO.println s!"wrote {outDir}/tool_vectors.txt ({toolTotal} steps)"
  -- 其它受检模块：每份文件按种子分段的转移序列
  let _ ← AgentxxVerify.Gen.writeVectors outDir "session_vectors.txt"
    "SessionModule 的测试向量" "verify::SessionModule"
    (fun s => AgentxxVerify.Gen.runSession s opts.steps) seeds
  let _ ← AgentxxVerify.Gen.writeVectors outDir "task_vectors.txt"
    "TaskModule 的测试向量" "verify::TaskModule"
    (fun s => AgentxxVerify.Gen.runTask s opts.steps) seeds
  let _ ← AgentxxVerify.Gen.writeVectors outDir "event_vectors.txt"
    "EventModule 的测试向量" "verify::EventModule"
    (fun s => AgentxxVerify.Gen.runEvent s opts.steps) seeds
  let _ ← AgentxxVerify.Gen.writeVectors outDir "extension_vectors.txt"
    "ExtensionModule 的测试向量" "verify::ExtensionModule / verify::DispatchPlan"
    (fun s => AgentxxVerify.Gen.runExtension s opts.steps) seeds
  let _ ← AgentxxVerify.Gen.writeVectors outDir "subscriber_vectors.txt"
    "SubscriberModule 的测试向量" "verify::SubscriberModule"
    (fun s => AgentxxVerify.Gen.runSubscriber s opts.steps) seeds
  return 0

def main (args : List String) : IO UInt32 := do
  let opts ← match parseGenOptions args with
    | .ok o => pure o
    | .error e =>
      IO.eprintln s!"[gen_vectors] {e}"
      IO.eprintln "用法: gen_vectors <输出目录> [--seed N]... [--steps N] [--tool-steps N] [--expects <操作文件>]"
      return 1
  let outDir : String := opts.outDir.getD "fixtures"
  IO.FS.createDirAll (System.FilePath.mk outDir)
  match opts.expects with
  | some opsPath => runExpects outDir opsPath
  | none => runGenerate outDir opts
