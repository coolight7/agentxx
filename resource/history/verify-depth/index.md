# 受检模块：防漂移检查、运行时核对扩面、模型证明加强

## 基准

- 日期：2026-12-28
- 提交：`c1da464c`
- 难度：A
- 分类：优化

## 目标

1. A 组（减少模型与实现两份之间的漂移）：
   - A1：Lean 导出模型清单（判定码、枚举、结构字段、模块操作），C++ 测试与 C++ 侧声明逐项对照；
   - A2：每个模型操作在产品代码里都有调用点（覆盖检查，未接入的进显式清单）；
   - A3：测试向量生成参数化（种子、步数），不一致时能缩到最小序列（shrink）。
2. B 组（运行时核对）：
   - B4：M1 会话、M3 任务、M5 扩展、M6 订阅的记录级核对（中）+ 高等级全表核对；
   - B5：拒绝与不一致的计数进诊断包。
3. C 组（Lean 证明加强）：
   - C6：记录表语义（键、容量、重复、回收）进 Lean 模型并证明；
   - C7：可达状态不变式与单调性等序列级性质；
   - C8：判定码规范（每个状态下每个操作该返回哪个码）写成命题。

## 目标（第二轮，同日追加）

1. Lean 模型与证明加强：M1 `Inv2`、M2 `epoch` 只增、M2Policy 判定代次不变量与代次单调、
   M4 / M5 不变量补齐、M6 `setRetainedFrom` 与 `graceDone` / 重放性质、M2 完整结果与
   `cancel` 结果列表规范、表级可达不变量、不可达结论与反例；
2. 检查工具与流程：Schema 导出规范定理与字段默认值并由 `testVerifySchema` 对照、
   `verify_scan` 多种子扫描（不一致自动 shrink）、模型／向量／C++ 三方一致、CI 现状写进文档。

## 状态

- 第一轮已完成（分支 `wip/lean`，A1 / A2 / A3、B4 / B5、C6 / C7 / C8 均已提交）
- 第二轮已完成（提交见 `work.md` D1～D6；插件 ABI 凭据化、中间件链分发计划与 CI 接入仍未做）

## 范围

- Lean：`agent/test/lean/AgentxxVerify/*.lean`、`agent/test/lean/GenVectors.lean`（新增清单导出）
- 测试：`agent/test/core/test_state_machine.cpp`、`agent/test/fixtures/state_machine/`
- 产品：`agent/lib/src` 各接入点、`agent/lib/src/verify/runtime.cpp`、
  `agent/lib/include/agentxx/agent/diagnostics.h` 对应的实现
- 脚本：`agent/script/lean_check.ps1` / `.sh`、新增 shrink 脚本
- 文档：`docs/zh-cn/design/verification.md`、`docs/en/design/verification.md`

## 不做

- 插件 ABI 凭据化、中间件链接入（仍待做，原因见 `work.md`）
- 把 Lean 编译成产品里的检查器（另行评估）
- CI 接入（仓库只有标签触发的发布工作流；需要编排见 `verification.md` §5）

## 结论

见 `work.md`。
