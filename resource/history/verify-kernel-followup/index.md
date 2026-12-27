# 受检模块接入收尾（M4 重开、M1 日志提交对齐、M5 租约覆盖、EventBridge 增量）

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

- 进行中（分支 `wip/lean`）

## 范围

- 涉及时：`agent/lib/src/verify/event_module.cpp`、`agent/test/lean/AgentxxVerify/M4Event.lean`、
  `agent/lib/src/event/hub.cpp`、`agent/lib/src/agent/*`、`agent/lib/src/plugin/*`、
  `agent/lib/src/agent/stream/*`、测试与文档（`docs/zh-cn/design/verification.md` 及英文版）。
- 不做：ESBMC 在 Linux 上跑；插件 ABI 凭据化；`cxx_pluginxx` 里的中间件链与广播订阅分发计划。

## 关键决策

- 分支：`wip/lean` 从原 `main`（c5574634）复制，`main` 退回 `origin/main`（41290df2）。
- M4 改模型（不改产品）：`publish` 在 `ended` 状态下重新打开事件，`removed` 仍被拒。

## 结论

- 待收尾时补全。
