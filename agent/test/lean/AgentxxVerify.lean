/-
agentxx 受检模块的 Lean 模型根文件。

每个模块一个文件，导入顺序不敏感（模块文件只依赖 `Common.lean`；`Table.lean` 是
记录表模型，`TableOps.lean` 汇总各模块的表级操作）。
由 `agent/script/lean_check.ps1` / `agent/script/lean_check.sh` 运行 `lake build` 机检。
-/
import AgentxxVerify.Common
import AgentxxVerify.M2Tool
import AgentxxVerify.M2Policy
import AgentxxVerify.M4Event
import AgentxxVerify.M3Task
import AgentxxVerify.M6Subscriber
import AgentxxVerify.M5Extension
import AgentxxVerify.M1Session
import AgentxxVerify.Table
import AgentxxVerify.TableOps
import AgentxxVerify.Spec
import AgentxxVerify.Reach
import AgentxxVerify.Schema
