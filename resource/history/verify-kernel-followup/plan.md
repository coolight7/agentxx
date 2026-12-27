# 计划：受检模块接入收尾

## 1. 背景

`veridsh-verified-kernel` 收尾后还剩几处差异（见 `docs/zh-cn/design/verification.md` §2.3.1、
§2.3.2 与 `work.md` 的遗留事项）。用户选定继续做：

1. M4：改 Lean 模型与 C++，允许事件结束后再发布（重新打开事件）——插件卸载/挂载时会重开事件；
2. M1：收件箱、用量、标题的日志写入也经受检模块的 `prepare_append` / `commit`；
   `writerEpoch` 与数据库的 `writer_epoch` 对齐；
3. M1 小口：`drop_claim` 接入产品路径；非 `AgentSession` 应答者的 `ReqInterrupt` 回显；
4. M5：租约覆盖图节点回调、广播处理器与命令；
5. EventBridge：展示增量改由已提交日志派生。

不做：ESBMC 在 Linux 上跑；插件 ABI 凭据化；`cxx_pluginxx` 的中间件链与广播订阅分发计划。

## 2. 现状调查

### 2.1 M4 事件（`verify/event_module.cpp`、`event/hub.cpp`、`M4Event.lean`）

- 产品：`EventHub::publishValueEx` 在记录 `state != Open` 时把状态改回 `Open`
  （`hub.cpp` 中「已被 end 的事件再收到值: 记录保留, 但重新打开」一段），再调
  `eventModule_.publish(...)` 只记日志。
- 模块：`EventModule::publish` 在 `ev != Open` 时返回 `Code::WrongPhase`，所以每次重开都会
  记一条 `event model publish refused ... wrongPhase`。
- Lean：`M4.publish` 同样是 `ev ≠ .open` 即 `wrongPhase`，性质 `publish_refused_after_end`。
- `endEventEx` 对已结束的事件直接返回（幂等），不再调模块的 `end`。
- `removeEvent` / 淘汰走 `verifyForgetRecord`：`remove`（只 owner）+ `forget`（清表项）。

### 2.2 M1 日志提交与写入代次（`session_store.cpp`、`session_store_hooks.cpp`、`session_store_hooks.h`）

- `SessionStore` 的每个写方法都走 `SessionJournalDb::commitEvent`（日志 + 投影 + 进度同事务）：
  `appendViewMessage`、`updateViewMessage`、`rewriteViewMessages`、`saveLlmMessages`、
  `addSessionInput`、`markSessionInputPromoted`、`setSessionInputStatus`、`addUsage`、
  `setSessionTitle`。
- 模块只包住前四个：`session_store_hooks.cpp` 的 `writeJournalEvent`（`prepare_append(1)` →
  写库 → `commit(1)` / 失败 `release()`）。其余五个写方法的调用方直接调 store。
- 调用方：
  - `InputLedger::persistAdmitted` / `persistStatus`（`input_ledger.cpp`）← `SessionRuntime::persistInputAdmitted`
    / `persistInputStatus` / `persistInputDropped`（`session_endpoint.cpp`，有 `session()`）与
    `InputLedger::loadPending`（不可读条目置 dropped）；
  - `addUsage`：`modelcall.cpp` 的记账 lambda（有 `agentCtx->usageAccountSessions->get(id)`）；
  - `markSessionInputPromoted`：`session_context.cpp` 的 `markSessionInputPromoted` 辅助函数
    （有 `ctx->sessions->get(sessionId)`）；
  - `setSessionTitle`：`host_endpoint.cpp` 的 `AgentEndpoint::renameSession`、
    `plugin_manager_runtime.cpp` 的 `runtimeStartChannel`（都有 `ctx->sessions` 可取 Session）。
- 写入代次：`SessionModule::writerEpoch` 由 `open(epoch, ...)` 设置、`cancel()` 加一；
  `context.cpp` 的 `restoreSessionFrom` 调用 `open(record().writerEpoch, journalSeq, journalSeq)`，
  代次传的是模块自己的值（等于没同步）。数据库的 `writer_epoch` 在 `SessionDb::dbs()` 打开写连接时
  `SessionJournalDb::claimWriterEpoch` 加一，`loadSession` 不读它。

### 2.3 M1 小口（`session_endpoint.cpp`、`agent_runner.cpp`）

- `claim_input` 在 `SessionRuntime::run` 取到条目后调用，随后 `commit_claim`；`drop_claim`
  在整个 lib 里没有调用点。丢弃收件箱条目走 `SessionInbox::removeItem` / `clearAll` →
  `persistInputDropped`，只改数据库状态。
- 中断：`AgentRunner::run` 里 `open_interrupt(reqId, epoch)`，等待应答后
  `resolve_interrupt(interruptReqId, interruptEpoch)`（用的是请求自己的值）；`agent_io.cpp`
  与 `async_work.cpp` 的应答者都回显 `reqId` / `epoch`。

### 2.4 M5 租约（`plugin_mount.cpp`、`plugin_manager_adapters.cpp`、`plugin_manager.h`）

- 目前只有 `PluginTool::execute_async`（`plugin_manager_adapters.cpp`）在开头
  `extensionAcquireLease`、结束 `extensionReleaseLease`。
- 其余插件代码路径（图节点回调、广播处理器、命令）未取租约，待实现前确认入口。

### 2.5 EventBridge 增量（`stream/event_bridge.cpp`、`view_history.cpp`、`session_meta.h`）

- `EventBridge::emitDelta` 用 `session_->nextDeltaSeq()` 分配 `WireDelta.seq`，消息写入
  （`appendViewMessage` / `updateViewMessage`）后立即发 `InsertMessage` / `UpdateMessage`；
  写入库是节流的（`ViewHistory::enqueueViewPersist` → `flushPendingViewOps` →
  `writeJournalEvent`），所以增量可能先于日志提交发出，写失败时客户端副本与日志不一致。
- 详见实施记录里的方案与结论。

## 3. 方案

依次实施，每步单独提交（代码与文档分开）：

1. M4：`M4Event.lean` 的 `publish` 改为「`removed` 拒绝；否则检查权限；通过后把 `ev` 置回
   `open`」，换掉 `publish_refused_after_end` 性质（新增 `publish_reopens_ended`、
   `publish_refused_after_remove`，`publish_refused_without_right` 保留）；同步
   `EventModule::publish`、`test_state_machine.cpp` 的 `testEventModule`、文档。
2. M1 小口：`SessionRuntime::persistInputDropped` 等放弃输入的位置接 `drop_claim`；
   `ReqInterrupt` 不回显的应答者补测试与文档。
3. M5：插件图节点回调、广播处理器、命令取/还租约。
4. M1 日志提交对齐：把 `writeJournalEvent` 提到 `session_store_hooks.h` 供调用方使用，
   五个写方法按调用方拿到的 `Session` 包一层；`loadSession` 读出 `writer_epoch`，
   `restoreSessionFrom` 用它调用 `open`；模块 `cancel()` 之后把新代次写回库的 meta。
5. EventBridge：见实施记录。

## 4. 边界与兼容

- 不改对外接口（线路协议不变；`RespInterrupt` 字段不变）。
- M4 的 Lean 性质变化只影响 `verification.md` 与 `state_machine` 测试。
- 数据库 schema 不变（仍是 v5）；`writer_epoch` 的含义与原来一致（只增）。

## 5. 验证

- `agent/script/lean_check.ps1 -Check`（改 Lean 后跑一次 `lean_check.ps1` 再 `-Check`）。
- `agentxx_test state_machine`、`event_hub`、`event_tools`、`event_stream`、`event_subagent`、
  `session_schema`、`session_persistence`、`session_sync`、`input_delivery`、`persist_semantics`、
  `storage_consistency`、`view_replica`、`plugin_*`、`boundaries` 等相关模块。
- Windows debug 构建（`windows_debug_build.bat --quick test`）。

## 6. 风险

- 在写入路径外面多包一层模块调用只影响日志；写失败路径要保证 `release()`。
- `restoreSessionFrom` 用库的代次调 `open`：代次比模块现有值小时会被拒（只记日志），不会崩。
- EventBridge 改动碰到展示流的热路径，需要回归 `view_replica`、`wire_roundtrip`、TUI 相关测试。
