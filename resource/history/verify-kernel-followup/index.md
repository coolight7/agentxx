# 受检模块接入收尾（M4 重开、M1 日志提交对齐、M5 租约覆盖、EventBridge 增量）

## 基准

- 日期：2026-12-27
- 提交：`90732165`
- 难度：B
- 分类：优化

## 目标

- `veridsh-verified-kernel` 收尾后遗留的几处差异与未完成项，按用户选定继续实施：
  1. M4：改 Lean 模型（与证明）与 C++，允许事件结束后再发布并把事件重新打开
     （插件卸载、挂载时会重开事件，必须支持）；
  2. M1：收件箱、用量、标题的日志写入也经受检模块的 `prepare_append` / `commit`，
     `writerEpoch` 与数据库的 `writer_epoch` 对齐；
  3. M1 小口：`drop_claim` 接入产品路径；非 `AgentSession` 应答者的 `ReqInterrupt`
     回显 `reqId` / `epoch`；
  4. M5：租约覆盖插件图节点回调、广播处理器与命令；
  5. EventBridge：展示增量改由已提交日志派生。

## 状态

- 已完成（分支 `wip/lean`）

## 范围

- 涉及时：`agent/lib/src/verify/event_module.cpp`、`agent/test/lean/AgentxxVerify/M4Event.lean`、
  `agent/lib/src/event/hub.cpp`、`agent/lib/src/agent/*`、`agent/lib/src/plugin/*`、
  `agent/lib/src/agent/stream/*`、测试与文档（`docs/zh-cn/design/verification.md` 及英文版）。
- 不做：ESBMC 在 Linux 上跑；插件 ABI 凭据化；`cxx_pluginxx` 里的中间件链与广播订阅分发计划。

## 关键决策

- 分支：`wip/lean` 从原 `main`（c5574634）复制，`main` 退回 `origin/main`（41290df2）。
- M4 改模型（不改产品）：`publish` 在 `ended` 状态下重新打开事件，`removed` 仍被拒。

## 结论

- M4（`5c8b1004`、`3228644b`）：事件结束后再发布改为重新打开（模型、C++、测试、文档）。
- M1 小口（`ecdcd69e`、`ad0ee3c0`）：放弃输入接 `drop_claim`；中断回显说明更正。
- M1 日志提交对齐（`45903def`、`a6856522`）：收件箱、用量、标题写入也经受检模块，
  `writerEpoch` 与库的 `writer_epoch` 对齐。
- M5 租约（`dd7a80e6`、`90732165`、`19d81642`）：`ExtensionLease` 守卫覆盖工具调用、
  图节点回调、命令执行、广播回调（含结束回调）；`PluginManager` 的扩展模块入口加锁串行。
- EventBridge 展示增量：消息级增量改由 `ViewHistory` 在写入生效后经 `Session` 的增量回调
  发出（持久化模式写库成功才发；内存模式立即发），详见 `work.md`。
- 验证：Lean `lean_check.ps1 -Check` 通过；Windows debug 构建及插件、会话、事件、TUI
  相关测试模块通过；`boundaries` 26/26。
- 遗留：广播订阅包装上下文与订阅句柄同寿（不随退订释放）；功能埋点与中间件链的插件
  代码路径未记租约；ESBMC 在 Linux 未跑；插件 ABI 凭据化与 `cxx_pluginxx` 分发计划未做。
