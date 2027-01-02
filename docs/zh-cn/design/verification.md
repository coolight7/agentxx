# 受检模块与形式化验证

> 相关：设计与取舍记录在 `resource/history/veridsh-verified-kernel/` 的 `plan.md` 与 `rationale.md`；
> 用词规范见 [writing-style.md](writing-style.md)；测试模块清单见 [test-modules.md](test-modules.md)。

## 1. 范围

「什么操作可以继续」这类控制决定过去散在各个类与协程里，例如工具调用准备、权限复验、
中断循环、会话待写队列、异步任务标志、插件挂载的布尔状态、重放缓冲等。这次把它们
收进几个显式状态机，称为**受检模块**，代码在 `agent/lib/include/agentxx/verify/` 与
`agent/lib/src/verify/`。

受检模块的共同约定：

- 状态只有少量整数与定长记录，不保存消息正文、工具参数、文件内容等大对象；
- 转移函数是纯判断：不做 I/O、不抛异常、不在转移中分配内存；
- 状态不能从外部改，调用方拿到的只有判定码与凭据，即 token；
- 凭据只能在模块内部构造，只能移动，调用方只能传递，不能自己造。

libagentxx 的其余部分不做形式证明，包括模型调用、工具执行、插件加载、协程调度、网络与
磁盘读写，属于可信基。

## 2. 模块、文件与状态

模块名与文件名一一对应，共七个：`SessionModule`、`ToolModule`、`PolicyModule`、
`TaskModule`、`EventModule`、`ExtensionModule`、`SubscriberModule`。

| 模块 | C++ 实现 | Lean 模型 | 证明状态 |
|---|---|---|---|
| `ToolModule` | `verify/tool_module.h`、`verify/tool_module.cpp` | `agent/test/lean/AgentxxVerify/Tool.lean` | 已建模并由 Lean 证明；测试向量已回放；工具调用路径已接生命周期与取消，见 2.1 |
| `PolicyModule` | `verify/policy_module.h`、`verify/policy_module.cpp` | `agent/test/lean/AgentxxVerify/Policy.lean` | 已建模并由 Lean 证明；已接入权限中间件，见 2.2.1 |
| `SessionModule` | `verify/session_module.h`、`verify/session_module.cpp` | `agent/test/lean/AgentxxVerify/Session.lean` | 已建模并由 Lean 证明；中断位置、日志写入、轮次与步骤、工具配对、压缩事务、流式输出、收件箱认领已接入，见 2.2.3、2.3.1 |
| `TaskModule` | `verify/task_module.h`、`verify/task_module.cpp` | `agent/test/lean/AgentxxVerify/Task.lean` | 已建模并由 Lean 证明；已接入 `AsyncWorkManager`，见 2.3 |
| `EventModule` | `verify/event_module.h`、`verify/event_module.cpp` | `agent/test/lean/AgentxxVerify/Event.lean` | 已建模并由 Lean 证明；已接入 `EventHub`，见 2.3 |
| `ExtensionModule` | `verify/extension_module.h`、`verify/extension_module.cpp` | `agent/test/lean/AgentxxVerify/Extension.lean` | 已建模并由 Lean 证明；挂载生命周期、依赖检查与事件分发已接入，见 2.3.2 |
| `SubscriberModule` | `verify/subscriber_module.h`、`verify/subscriber_module.cpp` | `agent/test/lean/AgentxxVerify/Subscriber.lean` | 已建模并由 Lean 证明；已接入 `SessionRuntime` 与 `HostEndpoint`，见 2.3 |

### 2.1 `ToolModule`

一次工具调用的生命周期、一次性授权、取消之后旧凭据失效与位置代次。

- 状态：当前轮次代次 `epoch`，初始为 1；以及固定容量的调用位置表。每个位置只有代次、
  轮次、步骤号、调用方标记、阶段五个定长字段。
- 阶段 `CallPhase`：`Free` → `Declared` → `Denied` / `AskPending` → `AskRejected` /
  `Granted` → `GrantIssued` → `Dispatched` → `Settled` → `Published`；取消把未完成的调用
  转入 `CanceledBefore` / `CanceledAfter`。`Denied`、`AskRejected`、`Published`、
  `CanceledBefore`、`CanceledAfter` 是终态。
- 转移：`declare`、`decide`、`resolve_ask`、`grant`、`dispatch`、`settle`、`publish`、
  `cancel`、`step_end`。
- 凭据：`CallToken`、`AskToken`、`ToolGrant`、`DispatchToken`、`SettleToken`，内部都是
  「位置下标 + 代次」，由编译器区分用途。
- 判定码 `Code`：`Ok`、`Full`、`StaleToken`、`WrongPhase`、`WrongEpoch`、
  `StepMismatch`、`MissingCalls`；其余受检模块共用这张表，另有 `Duplicate`、`Unknown`、
  `Stale`、`NoSuchItem`、`NotAllowed`、`Canceled`、`Cycle`、`NotDrained`、`PairingBroken`。

Lean 里已证明的性质，见 `Tool.lean`：

| 定理 | 内容 |
|---|---|
| `inv_init`、`inv_declare`、`inv_decide`、`inv_resolveAsk`、`inv_grant`、`inv_dispatch`、`inv_settle`、`inv_publish`、`inv_cancel`、`inv_stepEnd` | 不变量在每一步转移后保持：位置轮次不超过当前轮次；在用的位置里，轮次等于当前轮次或者已到终态 |
| `declare_generation_grows` | 位置复用时新代次严格更大，所以旧凭据的代次对不上、被拒 |
| `dispatch_once` | 授权只能派发一次：派发成功后同一授权再派发被拒 |
| `settle_once`、`publish_once` | 结算与发布各一次 |
| `cancel_fence` | 取消之后，决定、询问、签发、派发、结算用旧凭据一律被拒；只有取消前已结算的调用还能发布保留的结果 |
| `declare_full` | 位置满时声明被拒，不改状态 |
| `stepEnd_ok_clears` | `step_end` 通过后，该步的位置都已回收 |

证明只依赖 Lean 核心库，不引入项目自加公理；`#print axioms` 的结果是 `propext`、
`Quot.sound` 或没有公理，`propext` 与 `Quot.sound` 都是标准公理。

### 2.2 接入点：工具调用 `ToolcallWrapNode::baseRun`

每轮 toolcall 节点在 `baseRun` 里建一个 `verify::ToolModule`，容量等于本轮声明的调用数：

- prepare 循环里先 `declare(step=0, tag=调用下标)`，再把 `PreparedToolCall::declaredIndex`
  写成这个下标；
- prepare 结束：调用已有短路结果就 `decide(Deny)`，不发授权，短路结果包括工具不存在、
  参数解析失败、权限拒绝、重复调用被拒与中断占位；其余调用 `decide(Allow)` 并 `grant`
  拿到一次性授权；
- 每个并发批次执行前对批内调用 `dispatch`，把授权用掉；批内有结果消息的调用依次
  `settle` 与 `publish`，各一次；
- 取消分支：`cancel()` 使轮次代次前进、进行中的调用转终态，并返回需要写占位结果的调用，
  用来做日志与一致性核对；占位消息仍按调用列表补齐；
- 正常路径末尾：`step_end(0)` 确认本步声明的调用都已到终态并回收位置，有未到终态的调用时
  记警告日志。

判定码不是 `Ok` 时只记日志，不改现有行为；拿不到授权就当作这一条不跟踪。凭据留在
`baseRun` 的局部表里：`PreparedToolCall` 会被拷进并发批次，不能放只能移动的凭据。

### 2.2.1 权限策略 `PolicyModule`

`PermissionGroupState`（定义在 `agent/lib/include/agentxx/middlewares/permission_group.h`，
一个根一份，派生 agent 共用）持一份 `verify::PolicyModule`，默认 16 个模式，上限 256：

- 构造时登记内置模式 0，按规则表判定；`setFilesystemPermission` 记完规则后调
  `remember_rule`；根默认授权策略变化时调 `set_access(PolicyAccess)`（`Ask` / `Allow` /
  `Deny`）；会话覆盖与继承解析在权限组里做，不在模型内；
- 运行时核对：改根默认后比对模型里的授权策略（`verifyPolicyAccess`）；路径核对
  （`verifyPathVerdict`）传入会话的有效授权策略调 `check_path`；
- 工具改为运行时自己查权限后，调用前的统一判定不再存在：`Policy.decide` 与
  `Policy.checkDecisionGen` 不再有调用点（登记在 `kNotWired`），模型内容不变；
- 模型不再有 `fullAuth` / `resolvedAsk` 与 `resolve_ask` / `set_full_auth` /
  `disable_full_auth` 操作，改为 `access` 字段与 `set_access`；删掉 `inheritRuntimeStateFrom`
  的规则复制（派生共享权限组，不再重放规则）；
- 删除的内容：`approvedTargets_`、`ApprovedTargets`、`reverifyApprovedTargets`、
  `ReverifyResult`、`approvedTargetsKey`、`reverifyServerId_`，以及事件总线上的
  `Topic::PermissionReverify` / `RequestPermissionReverify` / `RespPermissionReverify`。

### 2.2.2 批准后改参数入口

`middleware_handle.h` 新增 `onToolcallArgsAfterApprovalFunc(in, toolName, args)`：在
`grant` 之后、`dispatch` 之前遍历中间件，返回后参数与批准时的摘要不同就记一条审计日志，
内容是 `Toolcall audit: args changed after approval`，摘要是 FNV-1a 64 位。普通异常转成
这一条调用失败的结果；取消与中断照常重抛。

### 2.2.3 AgentRunner 的中断位置

`Session` 在 `context.h` 里，它持一份 `verify::SessionModule`；`AgentRunner::run` 的中断
循环里：

- 每个 HIL 中断参数先 `open_interrupt(requestId, writerEpoch)`，其中 `requestId` 由
  `Session::nextInterruptRequestId` 发出；`RequestInterrupt` 带上 `requestId` / `epoch`；
- 应答回来后如果取消令牌已置位，先 `cancel()`，推进代次并清掉中断位置，再
  `resolve_interrupt(requestId, epoch)`；判定码不是 `Ok` 时只记日志，这种情况是取消后的迟到
  应答，不写回 resume 值；
- `RespInterrupt` 新增 `requestId` / `epoch`，应答者原样回显；`SessionIO::registerSessionBus` 已同步回显；
  授权策略为 `allow` / `deny` 或处理链 `agentxx.agent.interrupt` 给出决定时，回答由
  `accessPolicyAnswer` / `askInterruptChain` 直接给出，不经过总线应答者；
- 请求方按自己的 `requestId` / `epoch` 调 `resolve_interrupt`，不要求应答者回显；
  测试里直接 `registerServer` 的应答者回显为 0 也照常受理。

### 2.3 其余受检模块

这一节写 `SessionModule`、`TaskModule`、`EventModule`、`ExtensionModule`、`SubscriberModule`。
它们的 C++ 实现与 Lean 模型同名同义。模型是单个记录的状态机，C++ 侧是对应的单份状态
`SessionModule`，或按编号索引的记录表，有 `TaskModule`、`EventModule`、`ExtensionModule`
与 `SubscriberModule`，默认 64 条、上限 4096，找不到返回 `Code::Unknown`。

记录表的语义在 Lean 侧由 `AgentxxVerify/Table.lean` 建模并证明，内容是容量、重复键、表满、
按键回收与记录级不变式，用到 `Table`、`insert`、`put`、`del`、`forgetIf`、`step` 与相关定理。
表级操作在 `AgentxxVerify/TableOps.lean`，包括 `TaskTable`、`EventTable`、`ExtensionTable`、
`SubscriberTable` 的 `submit` / `define` / `load` / `attach` / `forget`。生成器与 C++ 共用这套
语义，测试在 `agentxx_test state_machine` 的定向用例里。

已接入的位置：

| 模块 | 接入点 | 说明 |
|---|---|---|
| `SessionModule` | `AgentRunner`、`BaseAgent::runInternalAsync`、`Session`、`session_store_hooks`、`toolcall`、`summarization`、`session_endpoint` | 见 2.2.3 与 2.3.1 |
| `TaskModule` | `AsyncWorkManager`，在 `async_work.h/.cpp` | 任务表同一把锁内：submit/admit、start、finish/cancel、deliver、claim_result、register_waiter、prune + forget，其中 forget 负责复用表项。排队超时按 `finish(id, false)` 从排队中结束，模型允许排队中结束 |
| `EventModule` | `EventHub`，在 `event/hub.h/.cpp` | 每条记录在模块里有一个数字编号；define/publish/end/remove/watch/fulfill/expire/cancel_wait/arm_timer/fire_timer/cancel_timer 保持同步。一条记录只跟踪一个等待，模型里也是一份等待状态。事件结束后再发布会重新打开事件，模块与产品一致，见 `publish_reopens_ended` |
| `ExtensionModule` | `PluginManager`、`PluginMount`、`PluginTool`、`EventStream`，其中 `EventStream` 是事件总线 | 见 2.3.2 |
| `SubscriberModule` | `SessionRuntime`、`HostEndpoint` | `sendFocusState` 里调用 attach、reconnected、retained_from、replay_request，并与实际补发的内容核对，重放出去的 delta 也记到这条连接的已发布序号上；`publishFromSession` 里 publish；`unfocusSession` 与 `onDisconnect` 通知 detach；`startGraceTimer` 里 begin_grace；`onGraceExpired` 里 expire_grace 后 forget。模块的已发布序号只跟着发给这条连接的 delta 走：断开期间会话照常产出 delta，所以重放区间的比对只在已发布序号与重放缓冲最新序号相同时做，不同步时跳过 |

`ExtensionModule` 的接入见 2.3.2。

`EventModule` 两处产品与模型的差别，接入点照下面的方式上报：

- 重复登记：`EventHub::define` 再次登记同名事件时可以改归属、放宽发布名单，名单只升不降，
  而模型的 `define` 不能改已有记录。接入点按「remove → forget → define」重建这条记录，
  并把已结束状态与跟踪中的等待按产品当前状态补回。
- 结束事件：产品按发布名单 `mayPublish` 放行，模型只允许 owner 结束，见
  `only_owner_can_end`。接入点以记录归属的身份调 `end`，核对的是状态转移，只在开着时
  生效。

### 2.3.1 会话日志、轮次与收件箱

`Session` 在 `context.h` 里，持一份 `verify::SessionModule`；判定码不是 `Ok` 只记日志，
不改现有行为。

- 打开会话：`SessionStore::loadSession` 给出 `journalSeq`，即日志已提交到哪一条。
  `SessionsManager::restoreSessionFrom` 调 `open(writerEpoch, journalSeq, journalSeq)`，
  把已分配序号、已提交序号与写入代次从它起算；写入代次取 `loadSession` 从库 meta 读到的
  `writer_epoch`，模块自己已经前进过时取较大的值。
- 日志写入：`session_store_hooks.cpp` 的 `writeSessionJournalEvent` 用 `prepare_append(1)` →
  写库 → `commit(1)` 包住一次日志写入。写失败调 `release()`；流式定稿已经占好一条
  `pendingCount = 1` 时，这次写入直接提交它。`SessionStore` 的九个写日志方法都走它：
  四个展示历史与上下文写入回调，即追加、更新、重写展示历史与保存 LLM 上下文；还有
  收件箱的新增、投递、状态，以及用量与标题。调用方拿不到 `Session` 时不跟踪。
- 轮次与步骤：`SessionTurnScope`，在 `agent_runner.h/.cpp`，在 `AgentRunner::run` 开头
  开一轮、开一步；图执行结束时调用 `end_step` → `end_turn`，中断处理与恢复也算在图执行
  里；被拒或异常退出时直接 `cancel()`，例如取消或协程被销毁。
  `BaseAgent::runInternalAsync` 用于 A2A、ACP、训练与一次性输入，用的是同一个作用域。
  `BaseAgent::runTurnAsync` 在轮次出错或取消时再 `cancel()` 一次。
- 工具配对：`toolcall.cpp` 的 `declareCall` 调 `declare_tool`，`publishCall` 调 `settle_tool`，
  与 `ToolModule` 各自记账。
- 压缩事务：`SummarizationMiddlewareHandle::runCompaction` 开头 `compaction_begin(cut, spanEnd)`，
  写入压缩后的用量后 `compaction_commit`；中途离开时由局部守卫 `compaction_abort` 归还
  位置，取消、中断与异常都是这样。
- 流式输出：`Session::beginStreamingView` / `appendStreamingText` / `mergeStreamingThink` /
  `finalizeStreamingView` / `clearStreamingView` 对应 `stream_begin` / `stream_chunk` /
  `stream_finalize` / `stream_abort`，只在装了写入回调的会话上跟踪。
- 收件箱：按条记。`run()` 从队列取出一条输入时记「`enqueue_input(1)` → `claim_input()`」，
  因为模型一次认领整个队列，所以先放一条再认领；写完已投递状态后 `commit_claim()`。
  放弃一条还没认领的输入时，`persistInputDropped` 记成「入队 → 认领 → 放弃认领」，
  最后一环是 `drop_claim`。受理与恢复不记模块，模型的计数只跟着实际投递与丢弃走，
  不对应队列长度。

已知差异：

- 一轮只开一步：同一轮里的多次模型调用与工具批都算在这一步里；计划里一步对应一次模型
  调用。中断恢复后重新执行工具批时配对可能不完整，`end_step` 被拒，用 `cancel()` 收尾。
- 日志写入全部走 `writeSessionJournalEvent`，见上：四个展示历史与上下文回调、收件箱
  新增/投递/状态、用量、标题；调用方拿不到 `Session` 时不跟踪，例如会话不在内存里时
  改标题。
- 流式定稿占下的那一条由下一次展示历史写入提交；展示历史按窗口合并写入，所以再次定稿前
  先刷出待写入队列，队列已被清掉时用 `release()` 归还位置。日志序号以数据库为准，模块里
  的计数只跟着走，可能差一两条事件。
- 收件箱按条记，见上：模型一次认领整个队列，所以认领前先记一条入队；模型没有
  “从队列直接丢弃”的转移，放弃一条输入走「入队 → 认领 → 放弃认领」。
- 展示增量为 `InsertMessage` 与 `UpdateMessage`，由 `ViewHistory` 在写入生效后经 `Session`
  的增量回调发出。持久化模式下写库成功才发，也就是日志已提交，写失败不发；内存模式下
  没有会话库，在写入内存窗口后立即发。增量取自提交的那一行，附件只留元数据，`dataUrl`
  不入增量，与日志载荷同一规则。流式 token、节点起止等瞬时增量仍由 `EventBridge`
  即时发出。
  - 需要客户端立即看到的消息写入，例如 `EventBridge`、插件写历史与中断提示，写完马上调
    `flushViewMessages()` 提交；只有“文本追加到已定稿行”这类已有 token 增量的更新不发
    `UpdateMessage`，对应 `appendToStepRow`，照常按节流窗口合并写入。
  - 写库失败时那条降级提示行，角色是 `role: Tip`，本身没有提交，仍直接发给对端。
- 模块的 `writerEpoch` 从库的 `writer_epoch` 起算。模块作废代次后把新代次写回库 meta，
  由 `noteWriterEpoch` 完成，只增不减；数据库每次打开写连接仍会把 `writer_epoch` 加一，
  两边可能相差写连接的次数。
- `loadSession` 遇到尾部不完整或投影落后只在内存里重放，不写库；真正修库在下一次打开写连接时。

### 2.3.2 插件挂载、依赖与分发

`PluginManager` 在 `plugin_manager.h` 里，它持一份 `verify::ExtensionModule`；一条模块记录
对应**一次插件挂载**，即一个实例在一个 agent 上的挂载，编号记在
`PluginMount::Entry::mount` 的 `extensionRecordId`。判定码不是 `Ok` 只记日志，不改插件行为。

- 挂载：`PluginMount::mountOneAsync` 开头 `extensionBeginMount` →
  `extensionModule().load_instance` + `begin_mount(id, 1)`；挂载期间的登记各记一次
  `register_item`，包括工具、工具权限、提示词、图节点类型、图定义以及 skill、memory、
  mcp 资源；挂载回调成功时 `seal`，没有挂载入口时同样；挂载失败回滚、或等待期间挂载
  记录消失时，用同一个编号 `unmount_begin` → `cleanup_complete`。
- 卸载：`unmountOneAsync` / `detachInstance` 开头 `unmount_begin`；插件 unmount 回调与
  注册撤销之后先 `cleanup_complete` 进入 Released，再 `stop_instance` → `destroy_instance` →
  `forget` 回收记录名额。
- 租约：插件代码在记录冻结中时取一个租约 `acquire_lease`，执行结束时归还 `release_lease`，
  取消与异常也一样。各接入点用同一个守卫类 `ExtensionLease`，头文件在
  `agentxx/plugin/extension_lease.h`，覆盖四处：插件工具调用 `PluginTool::execute_async`、
  图节点回调 `PluginGraphNode::run`、命令执行与广播回调。命令执行指插件命令处理协程
  运行期间；广播回调含结束回调，每次回调取还。
- 隔离：卸载清理时还有租约没归零，`cleanup_complete` 返回 `NotDrained`，就按清理超时处理：
  `cleanup_timeout` 进入 `Quarantined`。最后一个租约归还时补记清理应答 `receive_receipt`，
  进入 `Released` 并销毁记录。
- 依赖：`loadConfiguredPlugins` 在 `topoSortPlugins` 之后把每条依赖与排序结果交给
  `check_dependencies`；每条依赖写作「依赖方、被依赖方」，有环或缺项时返回 `Cycle`
  并记日志。
- 分发：`EventStream::publish`，在 `event_bus.h`，把监听者名单交给 `plan_dispatch`，逐个
  `next_listener` / `leave_listener`，派发完 `close_plan`。

已知差异：

- 模块记录的加载/停止/销毁状态跟着挂载走：建记录时进入运行状态，清理完成时停掉并
  销毁；实例在进程里的加载与卸载本身没有单独的记录。
- 插件 ABI 没改：`PluginxxScopeRef.mount_seq` 仍是挂载序号，vtable 调用没有带模块签发的凭据；
  注册与租约的凭据是记录当前代次，由 `PluginMount` 与 `ExtensionLease` 守卫内部取用。
- 冻结之后与开始卸载之后的登记，产品仍然接受，因为脚本运行器在挂载回调返回之后才
  登记工具；模块会拒，判定码是 `wrongPhase`，只记调试日志；挂载期间的登记正常计入。
- 租约记在插件工具调用、图节点回调、命令执行与广播回调上，广播回调含结束回调；
  功能埋点中的能力实现行与中间件链等其他插件代码路径没有记租约。
- 广播回调在插件执行线程上运行，所以 `PluginManager` 的扩展模块入口用一把互斥锁串行；
  包装回调的上下文和订阅句柄一样由实例保活到实例销毁，退订后不单独释放。
- 命令的租约从命令处理协程开始算到返回，超时与取消时同样归还，不跟随插件自己的异步回调
  继续持有。
- 卸载时不等租约归零：直接按清理超时进入隔离，等最后一个租约归还再补清理应答。
- 分发计划只用在事件总线的监听者派发上；中间件链与广播订阅的派发未改，后者在
  `agent/third_party/cxx_pluginxx` 里。

| 模块 | 模块管的转移 | 主要定理 |
|---|---|---|
| `SessionModule` | 打开时采用进度、日志准备/提交/归还、取消推进写入代次、轮次与步骤、工具声明与结算、压缩事务、流式分块与定稿、收件箱认领/提交/丢弃 | `open_adopts`、`open_refuses_stale_epoch`、`open_refuses_bad_progress`、`open_refuses_rewind`；`prepare_last_seq_mono`、`commit_needs_pending`、`commit_once`、`commit_advances`；`cancel_advances_epoch`、`old_epoch_refused_*` 六个转移；`begin_turn_single_lane`、`start_step_needs_open_turn`、`end_step_needs_pairing`、`end_turn_needs_closed_step`、`settle_needs_declared`；`compaction_commit_needs_safe_cut`、`compaction_commit_refuses_unsafe_cut`、`compaction_commit_rewrites_usage`、`compaction_commit_once`、`compaction_begin_single`；`stream_chunk_keeps_seq`、`stream_finalize_once`、`stream_finalize_advances`；`claim_once`、`commit_claim_once`、`claim_keeps_promoted`、`commit_promotes` |
| `TaskModule` | 提交、入队、开始、完成/失败、取消、登记等待者、结果投递与取走、回收 | `finish_once`、`cancel_once`、`failed_terminal`、`deliver_once`、`deliver_only_terminal`、`prune_only_terminal`、`prune_once`、`claim_once`、`claim_only_finished`、`deliver_route_waiter`、`deliver_route_session` |
| `EventModule` | 登记、发布、结束、移除、等待的完成、过期与取消、定时器的装、触发与取消 | `publish_reopens_ended`、`publish_refused_after_remove`、`only_owner_can_end`、`only_owner_can_remove`、`publish_refused_without_right`、`end_after_reopen`、`wait_fulfilled_once`、`wait_expired_once`、`wait_canceled_once`、`timer_stale_after_cancel`、`timer_fire_once`、`watch_refused_when_pending` |
| `ExtensionModule` | 加载/停止/销毁实例、挂载代次、登记/冻结/卸载、租约与清理、隔离与清理应答；依赖检查；分发计划 | `register_refused_after_seal`、`register_refused_after_unmount`、`lease_needs_active`、`lease_refused_after_unmount`、`cleanup_needs_zero_leases`、`cleanup_timeout_once`、`quarantine_blocks_generation`、`receipt_allows_new_generation`、`begin_mount_generation`、`begin_mount_not_while_open`；`checkDependencies_acyclic`；`next_listener_once`、`plan_listeners_fixed`、`leave_only_active`、`closed_plan_no_dispatch`、`plan_dispatch_once` |
| `SubscriberModule` | 关注/断开、发布、确认进度、重放请求、缓冲窗口起点、断线宽限与重连 | `replay_range_bounds`、`publish_refused_after_detach`、`ack_no_backwards`、`ack_not_past_published`、`grace_once`、`grace_needs_all_detached`、`reconnected_clears_grace` |

几处写法上的简化，C++ 与 Lean 一致，测试里能直接看到：

- `SessionModule` 的中断位置只记「有没有开着、请求编号、代次」；待确认输入跨轮次结转不在
  模型里；
- `ExtensionModule` 的一条记录对应一次挂载，即一个实例在一个 agent 上的挂载；实例可以同时
  挂在多个 agent 上，记录销毁后用 `forget` 回收名额，同 `TaskModule` 与 `SubscriberModule`
  的表项回收；
- `ExtensionModule` 的依赖检查由调用方给出先后顺序，模块核对每条依赖：两端都在顺序里，
  被依赖方排在前面。`checkDependencies_acyclic` 证明核对通过的边集没有环。
  `ExtensionRecord` 不放注册条目内容，只记已登记条目数；
- `SubscriberModule` 的已发布序号与缓冲窗口起点由调用方告知模块，对应 `publish` 与
  `set_retained_from`。

### 2.4 Lean 侧的文件与检查

`agent/test/lean/AgentxxVerify/` 下除各模块模型外的文件：

| 文件 | 内容 |
|---|---|
| `Common.lean` | 判定码 `Code` |
| `Table.lean` | 参数化记录表 `Table R`：容量、键、记录；`get` / `has` / `put` / `del` / `insert` / `keys` / `KeysUnique` / `RecordsInv` / `forgetIf` / `step`；证明插入成功后记录数不超过容量、键不重复、每条记录满足记录级不变式，删除只在条件成立时删掉目标那一条且不影响别的键，表内转移保持这些性质；另有保持这三条表级不变式的辅助引理 `insert_keeps` / `put_keeps` / `step_keeps` / `forgetIf_keeps` 与 `insert_not_ok_eq`，后者说明登记失败时表不变 |
| `TableOps.lean` | `Task`、`Event`、`Extension`、`Subscriber` 的表级操作与记录级不变式：`TaskTable.submit` / `forget`、`EventTable.define` / `forget`、`ExtensionTable.load` / `forget`、`SubscriberTable.attach` / `forget` / `setRetainedFrom`；每个单记录操作保持记录级不变式的引理 `*_recordOk`；以及表级可达：`Reachable` 表示从空表经登记、保持记录不变式的单记录转移与回收能到达的表，`reachable_inv` 说明可达的表不超容量、键不重复、每条记录满足记录级不变式 |
| `Spec.lean` | 规范定理：判定码规范 84 条 `<操作>_code`，右边与模型的条件分支一致；取值规范 5 条 `<操作>_spec`，分别是 `Session.cancel`、`Policy.checkPath`、`Task.deliverRoute`、`Subscriber.replayRequest`、`Subscriber.setRetainedFrom`。`Tool` 的 8 个操作另有完整结果规范 `*_outcome`，内容包括判定码、新签发凭据、标记、缺失列表与取消路由；`Tool.cancel` 没有单一判定码，由 `cancel_state` / `cancel_outs` / `cancel_outs_ok` / `cancel_outs_route_ne_none` 一组定理给出规范，取消返回的结果列表逐条对应仍在进行中的阶段位置、凭据、标记与取消路由 |
| `Reach.lean` | 每个模块的 `Reachable`，表示从初始状态经操作能到达的状态，以及不变量 `reachable_inv : Reachable s → Inv s`；另有第二组不变量 `Inv2`、各模块的单调性、不可达结论与说明某些字段关系不是不变量的反例，见下表 |
| `Schema.lean` | 从 Lean 环境导出判定码、枚举构造子、结构字段与默认值、模型操作名与规范定理名；`spec` 行要求每个操作有 `<操作>_code` 或 `<操作>_spec` 定理，没有的登记在 `specExemptions` 里由一组定理给规范，两者都没有时导出失败。`gen_vectors` 把它写成 `agent/test/fixtures/state_machine/schema.txt` |

不变量与单调性，见 `Reach.lean`：

| 模块 | `Inv` | 备注 |
|---|---|---|
| `Session` | `stepOpen` 开着时轮次一定在进行；`inboxClaimed > 0` 时认领一定开着。第二组 `Inv2`：`turnEpoch ≤ writerEpoch`；`pending = true` 与 `0 < pendingCount` 等价；`callsSettled ≤ callsDeclared`；认领开着时认领代次大于 0 | 另证 `openSession` 成功后 `writerEpoch` 不小于原来、`cancel` 使 `writerEpoch` 不减；不可达结论 `unreachable_step_open_without_turn`、`unreachable_claim_without_gen`、`unreachable_turnEpoch_gt`、`unreachable_pending_mismatch`；反例 `reachable_committed_gt_last_exists` 说明 `committedSeq ≤ lastSeq` 不是不变量 |
| `Tool` | 复用 `Tool.lean` 的 `Inv`：位置轮次不超过当前轮次，在用的位置满足 `SlotInv` | `reachable_inv` 逐操作使用 `inv_*`；`epoch` 初始为 1 且只增，见 `cancel_epoch_advances`、`cancel_epoch_mono`，其余 8 个操作由 `*_epoch` 保持它不变；另有 `reachable_epoch_ge_one` 与不可达结论 `unreachable_epoch_zero` |
| `Policy` | `decisionGen ≤ policyGen` | 代次只增：`registerMode_gen_mono`、`unregisterMode_gen_mono`、`setMode_policyGen_mono`、`setAccess_policyGen_mono`、`rememberRule_policyGen_mono`、`decide_policyGen`；不可达结论 `unreachable_decisionGen_gt` |
| `Task` | 已回收的任务一定在终态，见 `TaskTable.RecordOk` | 复用 `TableOps.lean` 的 `*_recordOk` |
| `Event` | `wait = .none` 或 `defined = true`；没有登记过的记录一定处于 `ev = open`、`owner = 0`、`publishMask = 0` | 不可达结论 `unreachable_wait_without_defined`、`unreachable_owner_of_undefined` |
| `Extension` | 收到清理应答之后挂载一定处于已释放，即 `cleanupReceipt = true → mnt = .released`；挂载不是闲置时挂载代次大于 0；有租约时挂载不是闲置 | 另证 `beginMount_gen_mono`：`gen` 只增；不可达结论 `unreachable_mount_without_gen`、`unreachable_leases_on_idle` |
| `Subscriber` | `True`：关注序号与缓冲起点可由调用方任意设置，没有字段关系在所有操作下成立 | `publish_publishedSeq_mono` 只增，其余操作包括 `setRetainedFrom` 都保持 `publishedSeq` 不变，见 `*_publishedSeq`；`graceDone` 只增不减，见 `*_graceDone`、`expireGrace_graceDone`，取消过一次之后重新开始宽限也不会再取消，见 `grace_once_after_restart`；两个反例说明 `watermark ≤ publishedSeq` 与 `graceDone → ¬graceActive` 不是不变量，见 `counterexample_watermark_gt_published`、`counterexample_grace_active_after_done` |

模型清单与调用点覆盖的测试在 `agentxx_test state_machine`：

- `testVerifySchema`：读 `schema.txt`，与 C++ 声明表双向对照判定码、枚举项、结构字段与
  操作名。字段用 `offsetof` 在编译期校验存在，操作用成员指针校验存在。结构字段数与顺序
  要跟模型一致；模型导出的字段默认值要等于 C++ 默认构造出来的记录里的值，两侧表示不同的
  字段登记在 `kFieldDefaultSkips` 里并写明原因，目前只有 `Extension.Plan.active` 一项。
  每个模型操作至少一条规范定理，未登记豁免的操作正好一条，豁免操作是一组；豁免清单
  `kSpecExempt` 与 Lean 侧 `specExemptions` 对应，目前只有 `Tool.cancel`。
- `testVerifyCoverage`：扫描 `agent/lib/{src,include}`，跳过 `verify/`，找每个模型操作的
  调用点。找不到的必须列在 `kNotWired` 显式清单里，清单与扫描结果必须一致。现有 3 项
  未接入（`std::array<NotWiredDecl, 3>`）：`Tool.resolveAsk`（工具调用前的统一权限判定已去掉，
  工具在运行时自己查权限）、`Policy.decide` 与 `Policy.checkDecisionGen`（判定结论不再在调用前
  记录与核对），每项都写着原因；新增模型操作先接入，接入前登记在这里并写明原因。

## 3. 运行时检查

Lean 证明约束的是模型；实现在运行时拿同一份模型再核一遍，偏差当场报出来。这一层可以
整个关掉，由编译开关控制；打开的构建里由两个配置决定查多少、出错怎么处理。

### 3.1 编译开关

- CMake 选项 `AGENTXX_VERIFY_RUNTIME_CHECKS`，定义在 `agent/CMakeLists.txt`：非 Release 构建
  默认开，含 Debug；Release 默认关；`-DAGENTXX_VERIFY_RUNTIME_CHECKS=ON/OFF` 可以覆盖。
  顶层把它放进传给 lib / client / test 三个嵌套工程的公共参数。
- 库在 `agent/lib/CMakeLists.txt` 里把它导成编译宏 `AGENTXX_VERIFY_RUNTIME=1/0`，选 PUBLIC，
  随安装的 `agentxx_static` / `agentxx_shared` 一起传给消费方，所以库、测试、客户端拿到
  同一个取值；宏没有定义时按 0 处理，见 `verify/runtime.h`。
- 关闭时接入点整块不参与编译：`if constexpr (verify::kRuntimeChecks)` 里的模块调用与
  上报都被去掉，回到没有检查时的代码路径，不带影子状态，也没有检查开销。

### 3.2 两个配置

```yaml
verify:
  check_level: medium   # low | medium | high，默认 medium
  on_fail: warn         # warn | assert，默认 warn
```

- 键 `verify.check_level`、`verify.on_fail` 是服务端配置键，定义在 `agentxx/agent/config_map.h`，
  见 [config-keys.md](config-keys.md) 与 [configuration.md](configuration.md) §5.1。
- `agent/client/main.cpp` 的 `applyServerRuntimeConfig` 读到两个值后调
  `verify::setRuntimeOptions`，进程启动时生效一次；非法取值在解析层记警告并保留默认值。
- 只在编译开关打开的构建里有效：关掉时这两个键不改变任何行为。
- 诊断包由 `buildDiagnosticsText` 生成，其中加一段 `## verify checks`：`compiled_in=yes/no`、
  当前等级与处理方式，以及 `refused` 与 `mismatches` 两个合计计数。`refused` 是判定码不是
  `Ok` 的次数，`mismatches` 是核对不一致的次数。之后按模块分列
  `- module <名字>: refused=… mismatches=…`，只列非零的模块；模块名是 `session` /
  `toolcall` / `policy` / `task` / `event` / `extension` / `subscriber` / `other`，
  按上报的 `what` 第一个词归类，`toolcall` 归到工具调用模型。计数来自
  `verify::runtimeStats()` 与 `resetRuntimeStats()`，也可用 `verify::moduleRuntimeStats()`
  取单个模块的数，编译开关关闭时恒为 0。
- 测试入口 `agent/test/test.cpp` 读两个环境变量覆盖运行时选项：
  `AGENTXX_VERIFY_CHECK_LEVEL` 取 `low` / `medium` / `high`，`AGENTXX_VERIFY_ON_FAIL` 取
  `warn` / `assert`，非法值以退出码 2 结束。断言模式的回归就是带上这两个变量重跑测试：
  全部等级都执行，出现一次拒绝或核对不一致就断言失败。
- 开销基准在 `agentxx_benchmark verify_runtime`，代码在 `agent/benchmark/bench_verify_runtime.h`，
  测两类开销：调用点的固定开销，包括 `check` 判定码是 `Ok` 时的快速返回、被等级过滤掉的
  高等级检查；以及几个模块转移本身的开销，包括会话流式与收件箱周期、一次工具调用的完整
  生命周期、一次权限判定。Debug 构建上的一次参考值，测量时还有其他进程占着约三分之一的
  CPU，只作数量级参考：`Ok` 快速返回约 120 ns/次、等级过滤约 128 ns/次、会话流式周期约
  60 ns、收件箱周期约 40 ns、工具调用生命周期约 761 ns、权限判定加代次校验约 50 ns。

### 3.3 检查等级

`verify::CheckLevel` 按一次检查的开销分三级，等级不高于配置值才执行：

| 等级 | 查什么 | 开销 |
|---|---|---|
| `low` | 一次转移的判定码，即模块调用本身 | 一次模块调用，不分配、不遍历 |
| `medium` | 转移之后核对这一条记录：EventHub 的状态、等待、`defined` / `owner` / `publishMask`、定时器标志；订阅模块的重放区间、发布/关注字段、缓冲窗口起点与产品关注集合的对应项；任务记录的 `st` / `delivery` / `claimed` / `pruned` / `hasWaiter`；扩展记录的挂载状态、登记数、`inst` 与清理应答标记；工具调用位置的阶段；权限模式登记或注销后的模式代次；会话的流式槽、轮次与步骤标志、压缩事务、收件箱认领、恢复进度、提交与归还后的待提交状态 | 几次字段比较 |
| `high` | 遍历全部记录：EventHub 的 `sweepExpired` 核对每条记录的状态与等待、定时源与模块里的定时器标志、模块里缺了哪条记录；任务表在收尾处核对全部任务记录与模块里缺的记录；宽限到点时核对全部订阅者记录与产品的关注集合；步结束后工具调用位置全部回到空闲；插件挂载表全部记录与模块里缺的记录 | 随记录数增长，由周期任务或收尾路径执行 |

`low` 在所有等级下都执行，`medium` 在 medium 与 high 下执行，`high` 只在 high 下执行。

### 3.4 处理方式

| 取值 | 做什么 |
|---|---|
| `warn`，默认 | 记一条警告日志，内容是 `[verify] <操作> refused: <主题> code=<判定码>` 或 `[verify] <比对> mismatch: <主题> (<说明>)`，行为不变 |
| `assert` | 记一条错误日志后断言失败：测试里换成回调计数，由 `verify::setAssertHandler` 设置，产品里 `std::abort()` |

上报入口有两个：判定码不是 `Ok` 时用 `verify::check`，核对不一致时用
`verify::reportMismatch`；接入点用带格式的 `verify::checkf(level, what, code, "id={}", id)`，
主题只在确实要报告时才格式化。

### 3.5 上报的写法

- 判定码：`what` 写成 `"<模块> model <操作>"`，例如 `event model publish`、
  `task model deliver`、`session model open`、`subscriber model attach`、
  `extension model begin_mount`、`toolcall verify declare`。
- 核对不一致：`what` 写成 `"<模块> model <字段或比对名>"`，例如 `event model state`、
  `event model wait`、`event model timer`、`event model records`、`subscriber model replay`、
  `subscriber model record`、`subscriber model retainedFrom`、`task model record`、
  `extension model record`、`session model record`。
- 预期就是拒绝的操作不算不一致，按预期值比较，例如取消之后迟到的中断应答应返回 `Stale`。

## 4. C++ 与 Lean 的对应

`verify/tool_module.h` 的类型与 `Tool.lean` 的定义同名同义：

| Lean | C++ |
|---|---|
| `Phase` | `verify::CallPhase` |
| `State` | `verify::ToolModule` 的调用位置表与 `epoch_` |
| `Token`，模型里一个结构，C++ 分类型 | `verify::CallToken` / `AskToken` / `ToolGrant` / `DispatchToken` / `SettleToken` |
| `declare`、`decide`、`resolveAsk`、`grant`、`dispatch`、`settle`、`publish`、`cancel`、`stepEnd` | `ToolModule` 的同名函数，`resolveAsk` 对应 `resolve_ask` |
| `Code` | `verify::Code` |

两处已知的写法差异：

- 模型里的容量 `Cap` 固定为 4，证明里要逐项判定；C++ 的容量由构造参数给出，默认 32、
  上限 256。满表拒绝与代次只增的结论不依赖具体容量。
- 模型里所有凭据都是同一个 `Token` 结构，由阶段检查区分用途；C++ 用不同的类型让编译器检查用途。

改受检模块的状态或转移时，要同时改 Lean 模型与证明，并用下面的脚本重新生成测试向量。

## 5. 怎么跑检查

检查由 `agent/script/` 下的独立脚本运行，不进普通构建，也不进 CI。

```powershell
# Windows：Lean 证明 + 重新生成测试向量
pwsh -NoProfile -File agent/script/lean_check.ps1
# 只核对仓库里的向量是否与模型一致，不覆盖文件
pwsh -NoProfile -File agent/script/lean_check.ps1 -Check
# 换种子与步数重新生成，-Seed 可重复
pwsh -NoProfile -File agent/script/lean_check.ps1 -Seed 7 -Seed 99 -Steps 400 -ToolSteps 300
# 多种子随机扫描：每个种子生成一套操作序列，Lean 模型与 C++ 实现各算一遍逐行比对
pwsh -NoProfile -File agent/script/verify_scan.ps1
pwsh -NoProfile -File agent/script/verify_scan.ps1 -Seed 1,2,3 -Steps 300 -ToolSteps 200
# ESBMC 有界检查，未安装时退出码 2
pwsh -NoProfile -File agent/script/esbmc_check.ps1
# 以上两件一起跑；ESBMC 未安装时只报告跳过
pwsh -NoProfile -File agent/script/verify_check.ps1
```

```bash
# Linux / macOS 上同名脚本，参数一致
agent/script/lean_check.sh [--check] [--seed N]... [--steps N] [--tool-steps N]
agent/script/verify_scan.sh [--seed 1,2,3] [--steps N] [--tool-steps N] [--test-exe <路径>] [--out <目录>]
agent/script/esbmc_check.sh
agent/script/verify_check.sh [--check]
```

工具链查找顺序：先看环境变量 `AGENTXX_LEAN_BIN`，它指向含 `lake` 的目录；然后是本机已知的
工具链目录；最后是 `PATH`。Lean 版本固定在 `agent/test/lean/lean-toolchain`，值为
`leanprover/lean4:v4.36.0`，工程只依赖核心库，没有 Mathlib，也不需要联网。

CI：仓库里只有 `.github/workflows/release.yml`，它在推送标签时打包发布产物，不跑 Lean
证明与向量回放，原因是发布用的 runner 上没有 Lean 工具链，也不构建测试程序。上面这些检查
目前都在本地手动跑。如果要接进 CI，任务需要装 Lean 4.36.0 工具链或者缓存
`agent/test/lean/.lake`，构建 `agentxx_test`，然后依次跑 `agentxx_test state_machine` 与
`lean_check --check`，可选再加 `verify_scan`。

### 5.1 测试向量

`agent/test/lean/GenVectors.lean` 用固定种子的伪随机数生成转移序列，把「操作 → 预期结果」
写成文本，放在 `agent/test/fixtures/state_machine/`：

```
declare 0 0 | ok 0:1
decide 0 1 ask 0 | ok 0:1
cancel | ok 0:0:1:abortedBefore
```

六个受检模块各一份文件，`ToolModule` 一份，其余五个模块各一份：

| 文件 | 回放调用的模块 | 每行比对的结果 |
|---|---|---|
| `session_vectors.txt` | `verify::SessionModule` | 判定码，覆盖打开、日志、轮次步骤、压缩、流式、收件箱与中断 |
| `tool_vectors.txt` | `verify::ToolModule` | 判定码、新签发的凭据、缺失列表、取消路由；凭据写成「位置:代次」 |
| `task_vectors.txt` | `verify::TaskModule` | 判定码、`forget` 的返回值、投递去向 |
| `event_vectors.txt` | `verify::EventModule` | 判定码、`forget` 的返回值 |
| `extension_vectors.txt` | `verify::ExtensionModule` 与分发计划 | 判定码、`forget` 的返回值、取到的监听者 |
| `subscriber_vectors.txt` | `verify::SubscriberModule` | 判定码、`forget` 的返回值、重放结果，取 `range lo hi`、`fullSync` 或 `stale` |

`TaskModule`、`EventModule`、`ExtensionModule`、`SubscriberModule` 的模型是单个记录，C++ 侧
是一张容量 4 的表：表语义与表级操作由 Lean 的 `Table.lean` 与 `TableOps.lean` 定义并证明，
生成器只负责选键与写出结果。每份文件两段固定种子，分别是 12345 与 987654321，每段 600 步，
工具调用 400 步；种子与步数可由脚本参数或 `gen_vectors` 的 `--seed` / `--steps` /
`--tool-steps` 改。每段开头是 `reset | ok`，C++ 侧据此重建模块。

`gen_vectors <输出目录> --expects <操作文件>` 按给定的操作序列跑 Lean 模型，写出
`expects.txt`；`agentxx_test --verify-eval <操作文件>` 是隐藏模式，按同一序列跑 C++ 模块并
打印实际结果；`agent/script/verify_shrink.ps1` 与同名 `.sh` 反复删操作、两边重算，
只要还出现不一致就保留更短的序列。用法见脚本头部。

`agent/script/verify_scan.ps1` 与同名 `.sh` 把这两步合在一起做多种子扫描：每个种子先用
`gen_vectors` 生成各模块的向量文件，去掉每行的预期结果当作操作序列，再让 Lean 模型用
`--expects`、C++ 实现用 `--verify-eval`，各算一遍并逐行比对。不一致的序列存到输出目录
并调 `verify_shrink` 缩到最短。默认 5 个种子，取 1 到 5；默认 600 步，工具调用 400 步。

`agentxx_test state_machine` 逐行回放这些向量，按同一顺序调用 C++ 侧对应模块，比对每行
「|」右边的预期结果。任何一行不一致都说明 C++ 实现与 Lean 模型出现了偏差。

### 5.2 ESBMC 有界检查

`agent/test/lean/esbmc/tool_bmc.cpp` 是 `ToolModule` 转移规则的一份不依赖标准库的副本，
只用定长数组与整数状态，带不变量与语义性质的断言。脚本按
`--function main --unwind 10 --ir --quiet` 运行 ESBMC，主循环展开 4 步。
它检查的是有界步数内的规则副本，不替代 Lean 证明。

- 已在 ESBMC 8.9 上跑通，环境是 Windows x86_64 发行包，自带 Z3 v4.13.3：`esbmc_check.ps1`
  退出码 0，`0 of 103 properties failed`，用时约 55 秒。Linux 上还没有跑过。
- 103 条属性里有入口自己写的断言，包括不变量、一次授权只派发一次、结算与发布各一次、
  取消后旧凭据被拒；也有 ESBMC 自动加的数组下标与对齐检查。
- 步数取 4：求解时间随展开步数增长很快，2 步约 4 秒，4 步约 55 秒，6 步超过 10 分钟
  没有结束；4 步已经能走到声明 → 决定 → 授权 → 派发 → 结算 → 发布和取消的序列。
- 求解用 `--ir`，即整数算术：入口里的数值都很小，例如轮次、代次、步号，整数算术与位向量
  算术在这些值上结果相同；默认的位向量编码慢得多，2 步超过 5 分钟没有结果，手动中断。
  也试过 `--parallel-solving`，4 步反而要 174 秒，没有采用。
- 非确定值用 `pick` 取，ESBMC 下用 `__ESBMC_assume` 限定范围；不写取模，取模在同样
  步数下更慢，4 步要 82 秒。
- 是不是在 ESBMC 下由 `__ESBMC_execution` 判断，8.x 定义它，不定义 `__ESBMC__`。
  非 ESBMC 分支把 `nondet_uint` 换成固定种子的伪随机数，用 `clang++ tool_bmc.cpp`
  编译并运行，断言全部成立。

## 6. 证明覆盖与可信基

- **被证明的**：Lean 模型里的状态机与不变量由 `lake build` 检查证明。内容有记录表语义与
  表级可达不变式，在 `Table.lean` 与 `TableOps.lean`；每个操作的规范，在 `Spec.lean`，
  包括 `<操作>_code` 与 `<操作>_spec` 定理、`Tool` 的完整结果规范和 `cancel` 结果列表
  规范；每个模块的可达状态不变量、第二组不变量、单调性、不可达结论与反例，在 `Reach.lean`。
- **模型与 C++ 的对照**：`schema.txt` 与 C++ 声明表的双向检查由 `testVerifySchema` 完成，
  检查判定码、枚举项、结构字段与顺序、字段默认值、操作名与规范定理覆盖；模型操作在
  C++ 里的调用点覆盖检查由 `testVerifyCoverage` 完成，未接入项进 `kNotWired` 清单，现有
  3 项（`Tool.resolveAsk`、`Policy.decide`、`Policy.checkDecisionGen`，原因见第 2.2.1 节
  与测试里的登记）；第 5.1 节的向量回放，以及第 5.1 节的多种子扫描，做到 Lean 模型、C++ 实现与向量
  三方一致。
- **未被证明的**：C++ 实现本身、编译器与工具链、libagentxx 的其余模块、插件、操作系统、
  模型。C++ 与模型的一致性靠第 4 节的对应约定、第 5.1 节的向量回放测试、第 3 节的运行时
  检查与代码评审保证，不把 C++ 实现称为「已证明」。
- **尚未接入的部分**：插件 ABI 的凭据化，即 `PluginxxScopeRef` 与 vtable 调用带模块签发的
  凭据；中间件链与广播订阅的分发计划，在第三方 `cxx_pluginxx` 里。六个受检模块已接入产品
  路径，各自差异见 2.3.1、2.3.2；接入点的定理只约束模块本身，不改变其余代码。

## 7. 识别约定与检查

- 受检模块属于 `agent/lib` 的子模块 `verify`，它不引用 libagentxx 的其它子模块，
  `boundaries` 规则 18 的清单里登记为 `{"verify", ""}`。
- 凭据只能由受检模块签发。测试回放需要的凭据工厂是 `agentxx::verify::TokenReplay`，
  定义在 `agent/test/include/agentxx-test/core/token_replay.h`，产品代码不得引用；
  `boundaries` 的模块边界规则会检查。
- 受检模块的状态只在拥有它的线程上访问，工具调用的批次在 agent 的 io 线程上运行；
  不加锁，跨线程时先切回拥有者线程再调用。
