/-
agentxx 受检模块的 Lean 模型根文件。

每个模块一个文件，导入顺序不敏感：模块文件只依赖 `Common.lean`；`Table.lean` 是
记录表模型，`TableOps.lean` 汇总各模块的表级操作。
由 `agent/script/lean_check.ps1` / `agent/script/lean_check.sh` 运行 `lake build` 检查证明。
-/
import AgentxxVerify.Common
import AgentxxVerify.Tool
import AgentxxVerify.Policy
import AgentxxVerify.Event
import AgentxxVerify.Task
import AgentxxVerify.Subscriber
import AgentxxVerify.Extension
import AgentxxVerify.Session
import AgentxxVerify.Table
import AgentxxVerify.TableOps
import AgentxxVerify.Spec
import AgentxxVerify.Reach
import AgentxxVerify.Schema
