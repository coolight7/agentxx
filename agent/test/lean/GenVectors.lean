/-
测试向量生成器：把受检模块的转移序列写成文本，供 C++ 测试回放比对。

用法（由 `agent/script/lean_check.ps1` / `.sh` 调用）：

    lake exe gen_vectors <输出目录>

生成的文件放在 `agent/test/fixtures/state_machine/` 下。每行一条转移：

    <op> <参数...> | <判定码> [<token>] [<缺失列表>]

- token 写成 `槽位:代次`
- 取消返回的待处理调用写成 `标记:槽位:代次:路由`，路由为 keep / aborted / abortedBefore
- 事件序列由固定种子的伪随机数生成，跨平台可复现（C++ 测试逐行回放）
-/
import AgentxxVerify.M2Tool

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

end AgentxxVerify.Gen

def main (args : List String) : IO UInt32 := do
  let outDir : String := match args with
    | d :: _ => d
    | [] => "fixtures"
  IO.FS.createDirAll (System.FilePath.mk outDir)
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
  return 0
