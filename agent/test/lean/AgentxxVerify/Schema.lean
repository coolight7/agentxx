import Lean
import AgentxxVerify.Common
import AgentxxVerify.Session
import AgentxxVerify.Tool
import AgentxxVerify.Policy
import AgentxxVerify.Task
import AgentxxVerify.Event
import AgentxxVerify.Extension
import AgentxxVerify.Subscriber

/-!
模型清单导出：把受检模块的判定码、枚举构造子、结构字段与默认值、模块操作名与规范定理名
导成一份文本。

`gen_vectors` 在运行时用 `importModules` 读 `AgentxxVerify` 的 olean 环境，调这里的
`buildSchema` 得到文本并写到 `schema.txt`，和其它向量文件一起入库。

清单给 C++ 测试做对照，见 `agent/test/core/test_state_machine.cpp` 的 `testVerifySchema`：
Lean 侧的名字改动会直接让 C++ 侧的声明对不上。

- 判定码：`AgentxxVerify.Code` 的构造子，按定义顺序；
- 枚举与结构：`AgentxxVerify.Session`、`Tool`、`Policy`、`Task`、`Event`、`Extension`、
  `Subscriber` 各命名空间下直接定义的归纳类型。只有一个 `mk` 构造子的是结构，列出字段；
  其余是枚举，列出构造子；
- 结构字段默认值：有默认值的字段导出一行，值为布尔、自然数、空列表、none 或枚举构造子名；
- 操作：`opTable` 里的 Lean 函数名，导出时检查这些名字在环境里存在；
- 规范：每个操作对应的规范定理，即 `<操作>_code` 或 `<操作>_spec`，两者都没有时用
  `specExemptions` 里登记的定理；找不到定理又没登记豁免的操作让导出失败。
-/

namespace AgentxxVerify.SchemaGen

open Lean

/-- 模块名与 Lean 侧模型操作，即产品应调用的函数 -/
def opTable : List (String × List Name) :=
  [ ("Session",
     [ `AgentxxVerify.Session.openSession, `AgentxxVerify.Session.prepare, `AgentxxVerify.Session.commit,
       `AgentxxVerify.Session.release, `AgentxxVerify.Session.cancel, `AgentxxVerify.Session.beginTurn,
       `AgentxxVerify.Session.startStep, `AgentxxVerify.Session.endStep, `AgentxxVerify.Session.endTurn,
       `AgentxxVerify.Session.declareTool, `AgentxxVerify.Session.settleTool,
       `AgentxxVerify.Session.compactionBegin, `AgentxxVerify.Session.compactionCommit,
       `AgentxxVerify.Session.compactionAbort, `AgentxxVerify.Session.streamBegin,
       `AgentxxVerify.Session.streamChunk, `AgentxxVerify.Session.streamFinalize,
       `AgentxxVerify.Session.streamAbort, `AgentxxVerify.Session.enqueueInput,
       `AgentxxVerify.Session.claimInput, `AgentxxVerify.Session.commitClaim, `AgentxxVerify.Session.dropClaim,
       `AgentxxVerify.Session.openInterrupt, `AgentxxVerify.Session.resolveInterrupt ]),
    ("Tool",
     [ `AgentxxVerify.Tool.declare, `AgentxxVerify.Tool.decide, `AgentxxVerify.Tool.resolveAsk,
       `AgentxxVerify.Tool.grant, `AgentxxVerify.Tool.dispatch, `AgentxxVerify.Tool.settle,
       `AgentxxVerify.Tool.publish, `AgentxxVerify.Tool.cancel, `AgentxxVerify.Tool.stepEnd ]),
    ("Policy",
     [ `AgentxxVerify.Policy.registerMode, `AgentxxVerify.Policy.unregisterMode,
       `AgentxxVerify.Policy.setMode, `AgentxxVerify.Policy.resolveAsk,
       `AgentxxVerify.Policy.setFullAuth, `AgentxxVerify.Policy.disableFullAuth,
       `AgentxxVerify.Policy.rememberRule, `AgentxxVerify.Policy.decide,
       `AgentxxVerify.Policy.checkDecisionGen, `AgentxxVerify.Policy.checkPath ]),
    ("Task",
     [ `AgentxxVerify.Task.admit, `AgentxxVerify.Task.start, `AgentxxVerify.Task.finish,
       `AgentxxVerify.Task.cancel, `AgentxxVerify.Task.registerWaiter,
       `AgentxxVerify.Task.deliverRoute, `AgentxxVerify.Task.deliver,
       `AgentxxVerify.Task.claimResult, `AgentxxVerify.Task.prune ]),
    ("Event",
     [ `AgentxxVerify.Event.define, `AgentxxVerify.Event.publish, `AgentxxVerify.Event.endEvent,
       `AgentxxVerify.Event.remove, `AgentxxVerify.Event.watch, `AgentxxVerify.Event.fulfill,
       `AgentxxVerify.Event.expire, `AgentxxVerify.Event.cancelWait, `AgentxxVerify.Event.armTimer,
       `AgentxxVerify.Event.fireTimer, `AgentxxVerify.Event.cancelTimer ]),
    ("Extension",
     [ `AgentxxVerify.Extension.loadInstance, `AgentxxVerify.Extension.stopInstance,
       `AgentxxVerify.Extension.destroyInstance, `AgentxxVerify.Extension.beginMount,
       `AgentxxVerify.Extension.registerItem, `AgentxxVerify.Extension.sealMount,
       `AgentxxVerify.Extension.unmountBegin, `AgentxxVerify.Extension.acquireLease,
       `AgentxxVerify.Extension.releaseLease, `AgentxxVerify.Extension.cleanupComplete,
       `AgentxxVerify.Extension.cleanupTimeout, `AgentxxVerify.Extension.receiveReceipt,
       `AgentxxVerify.Extension.checkDependencies ]),
    ("DispatchPlan",
     [ `AgentxxVerify.Extension.planDispatch, `AgentxxVerify.Extension.nextListener,
       `AgentxxVerify.Extension.leaveListener, `AgentxxVerify.Extension.closePlan ]),
    ("Subscriber",
     [ `AgentxxVerify.Subscriber.attach, `AgentxxVerify.Subscriber.detach, `AgentxxVerify.Subscriber.publish,
       `AgentxxVerify.Subscriber.ack, `AgentxxVerify.Subscriber.replayRequest,
       `AgentxxVerify.Subscriber.setRetainedFrom, `AgentxxVerify.Subscriber.beginGrace,
       `AgentxxVerify.Subscriber.expireGrace, `AgentxxVerify.Subscriber.reconnected ]) ]

/-- 受检模块模型所在的命名空间，导出这里的枚举与结构 -/
def moduleNamespaces : List Name :=
  [ `AgentxxVerify.Session, `AgentxxVerify.Tool, `AgentxxVerify.Policy, `AgentxxVerify.Task,
    `AgentxxVerify.Event, `AgentxxVerify.Extension, `AgentxxVerify.Subscriber ]

private def lastPart (n : Name) : String :=
  match n.toString.splitOn "." with
  | [] => n.toString
  | parts => parts.getLast!

/-- 规范定理所在的命名空间，每个模块的规范定理都放在对应的 `*Spec` 下 -/
def specNamespace : String → Name
  | "Session" => `AgentxxVerify.SessionSpec
  | "Tool" => `AgentxxVerify.ToolSpec
  | "Policy" => `AgentxxVerify.PolicySpec
  | "Task" => `AgentxxVerify.TaskSpec
  | "Event" => `AgentxxVerify.EventSpec
  | "Extension" => `AgentxxVerify.ExtensionSpec
  | "DispatchPlan" => `AgentxxVerify.ExtensionSpec
  | "Subscriber" => `AgentxxVerify.SubscriberSpec
  | _ => `AgentxxVerify.Spec

/-- 没有单独 `<操作>_code` / `<操作>_spec` 定理的操作：规范由列出的定理给出 -/
def specExemptions : List (String × String × List Name) :=
  [ ("Tool", "cancel",
      [ `AgentxxVerify.ToolSpec.cancel_state, `AgentxxVerify.ToolSpec.cancel_outs,
        `AgentxxVerify.ToolSpec.cancel_outs_ok, `AgentxxVerify.ToolSpec.cancel_outs_route_ne_none ]) ]

private def isTheorem (env : Environment) (n : Name) : Bool :=
  match env.find? n with
  | some (.thmInfo _) => true
  | _ => false

/-- 去掉结构默认值外面的 `id` 包装 -/
private partial def stripId : Expr → Expr
  | .app (.app (.const `id _) _) v => stripId v
  | e => e

private partial def headConst? : Expr → Option Name
  | .const n _ => some n
  | .app f _ => headConst? f
  | _ => none

private partial def findNatLit? : Expr → Option Nat
  | .lit (.natVal n) => some n
  | .app f a =>
    match findNatLit? f with
    | some n => some n
    | none => findNatLit? a
  | _ => none

/-- 把字段默认值写成文本：布尔、自然数、空列表、none，或者枚举构造子的名字 -/
private def defaultText (env : Environment) (e : Expr) : Option String :=
  let e := stripId e
  match headConst? e with
  | some n =>
    if n == ``Bool.false then some "false"
    else if n == ``Bool.true then some "true"
    else if n == ``List.nil then some "[]"
    else if n == ``Option.none then some "none"
    else if n == ``OfNat.ofNat then (findNatLit? e).map toString
    else
      match env.find? n with
      | some (.ctorInfo v) => if v.numFields == 0 then some (lastPart n) else none
      | _ => none
  | none => none

/-- 归纳类型的类型是不是命题，如依赖路径 `Extension.Path` 属于 `Prop`；这类不列进清单 -/
private def isPropType (e : Expr) : Bool :=
  match e with
  | .forallE _ _ body _ => isPropType body
  | .sort l => l == Level.zero
  | _ => false

/-- 从环境导出一份清单文本；找不到的名字放进错误列表 -/
def buildSchema (env : Environment) : String × List String := Id.run do
  let mut lines : Array String := #[]
  let mut errs : Array String := #[]
  -- 判定码
  match env.find? `AgentxxVerify.Code with
  | some (.inductInfo v) =>
    for c in v.ctors do
      lines := lines.push s!"code {lastPart c}"
  | _ => errs := errs.push "找不到 AgentxxVerify.Code"
  -- 枚举与结构：按名字排序，保证输出稳定
  let mut types : Array (Name × Array String) := #[]
  let consts := env.constants.fold (init := #[]) fun acc n ci =>
    match ci with
    | .inductInfo v =>
      if moduleNamespaces.contains n.getPrefix && !isPropType v.type then
        acc.push (n, v.ctors.toArray.map lastPart)
      else acc
    | _ => acc
  for (n, ctors) in consts do
    types := types.push (n, ctors)
  let sorted := types.qsort fun a b => a.1.toString < b.1.toString
  for (n, ctors) in sorted do
    if ctors.size == 1 && ctors[0]! == "mk" then
      let info := getStructureInfo env n
      let fields := info.fieldNames.map lastPart
      lines := lines.push s!"struct {n} {String.intercalate " " fields.toList}"
      for f in info.fieldNames do
        -- 没有默认值或默认值写不成文本的字段不导出；C++ 侧对自己声明的结构要求每个
        -- 字段都有默认值行，缺行会报出来；例如 Policy.State 的数组字段不用导出
        if let some fn := getDefaultFnForField? env n f then
          if let some (.defnInfo v) := env.find? fn then
            if let some txt := defaultText env v.value then
              lines := lines.push s!"default {n} {lastPart f} {txt}"
    else
      lines := lines.push s!"enum {n} {String.intercalate " " ctors.toList}"
  -- 操作：名字在环境里必须存在
  for (mod, ops) in opTable do
    for op in ops do
      if env.contains op then
        lines := lines.push s!"op {mod} {lastPart op}"
      else
        errs := errs.push s!"找不到模型操作 {op}"
  -- 操作规范：要么有 `<操作>_code` / `<操作>_spec` 定理，要么登记在豁免清单里
  for (mod, ops) in opTable do
    let ns := specNamespace mod
    for op in ops do
      let short := lastPart op
      let codeName := ns ++ Name.mkSimple (short ++ "_code")
      let specName := ns ++ Name.mkSimple (short ++ "_spec")
      let found : Option Name :=
        if isTheorem env codeName then some codeName
        else if isTheorem env specName then some specName
        else none
      match found, specExemptions.find? (fun e => e.1 == mod && e.2.1 == short) with
      | some thm, none => lines := lines.push s!"spec {mod} {short} {thm}"
      | some _, some _ => errs := errs.push s!"豁免清单里的 {mod}.{short} 已经有规范定理，删掉这一项"
      | none, some e =>
        for thm in e.2.2 do
          if isTheorem env thm then
            lines := lines.push s!"spec {mod} {short} {thm}"
          else
            errs := errs.push s!"豁免 {mod}.{short} 里的定理 {thm} 不存在"
      | none, none =>
        errs := errs.push
          s!"操作 {mod}.{short} 没有规范定理：{codeName} 与 {specName} 都不存在，也没有登记豁免"
  -- 豁免清单里的操作必须是模型操作
  for (mod, short, _) in specExemptions do
    let mut known := false
    for (m, ops) in opTable do
      if m == mod then
        for op in ops do
          if lastPart op == short then known := true
    if !known then
      errs := errs.push s!"豁免清单里的 {mod}.{short} 不是模型操作"
  let header : Array String := #[
    "# 受检模块模型清单，由 agent/test/lean/Schema.lean 从 Lean 环境导出，勿手改",
    "# 行格式: code <判定码> | enum <类型> <构造子>... | struct <类型> <字段>... | op <模块> <操作> | spec <模块> <操作> <定理> | default <类型> <字段> <值>"]
  let text := String.intercalate "\n" ((header ++ lines).toList) ++ "\n"
  return (text, errs.toList)

end AgentxxVerify.SchemaGen

