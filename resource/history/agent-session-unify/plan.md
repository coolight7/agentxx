# 计划：所有 agent 会话一视同仁，外部可查看

## 1. 背景

进程里有四类由 agent 跑的会话：根会话、`agentxx_agent_run` 建的 agent 会话、一次性子代理、
后台 agent 任务（`async_work` 的 `kind=agent`）。现在只有根会话有完整的会话运行时
（`SessionRuntime`）：能按地址关注、收到同步与增量、看上下文统计与队列、经待处理中断表问用户。
其余三类各走各的路：

- agent 会话由 `AgentHost::driveAgentSession` 驱动，轮次请求里 `io = nullptr`，产出只有主程序总线上的
  `agent.progress` / `agent.done` 和记录里的 `lastReplyText`；外部看不到它的对话过程，也不能关注它。
- 一次性子代理与后台任务由 `spawnOneTask` 派生独立 agent，跑完即回收，没有对外地址；
  后台任务只在 `async_works` 清单里有一个 id 和状态。
- 会话列表把 `kind` 非空的行全部跳过（`agent` / `subagent`），client 只能看到根会话。

不做的代价：用户看不到后台 agent 做了什么，只能等最终回复；插件想展示任务进度只能自己订阅
`agent.progress` 再拼；每加一种会话都要重复实现一遍输入、取消、中断、回收；后续加 client 展示
还要再改一次端点。

## 2. 现状调查

### 2.1 四类会话对照

| 种类 | 入口 | 会话 id | 驱动 | 输出 | list.db kind | 对外地址 |
|---|---|---|---|---|---|---|
| 根会话 | `session_focus` / `user_input` | 调用方给 | `SessionRuntime::run()`（`session_endpoint.cpp:2287`） | `SessionIO`：delta / sync / 上下文统计 / 队列 / 标题 / 中断 | 空 | `(根 id, 会话 id)` |
| agent 会话 | `agentxx_agent_run`（`events::ReqAgentRun`，根与子 agent 的总线上都注册） | `agent_<type>_<agentId>_<n>` 或调用方指定 | `AgentHost::driveAgentSession`（`agent_host.cpp:2553`） | 主程序总线 `agent.progress` / `agent.done`；`AgentSessionRecord::lastReplyText` | `agent` | 无 |
| 一次性子代理 | `service.subagent.execute` / `spawnBatch` → `spawnOneTask`（`agent_host.cpp:1035`） | 内部生成 | `spawnOneTask` 里 `subagent->init()` 后跑一轮 | 无 io；HIL 冒泡到父会话总线 | `subagent` | 无 |
| 后台任务 `kind=agent` | `agentxx_async_run` / `agentxx.agent.async` → `AsyncWorkManager` → `spawnOneTask` | `async-<n>` | 同上 | 结果按事件投递；清单在 `WireAsyncWorks` 里随创建者会话下发 | `subagent` | 无（只在 `async_works` 清单里出现） |

同上下文子代理跑在父会话上，不单独存在，不在本次范围。

### 2.2 根会话路径

- 地址与路由：`HostEndpoint::handleSessionFocus` → `findAgentEndpoint(agentId)` → `routeSessionMessage` →
  `AgentEndpoint::getOrCreateSession(sessionId)`。`agentId` 必须是 `HostEndpoint::agents_` 里已挂载的根。
- `SessionRuntime`（`host_endpoint.h:91`）：
  - `agent()` 取 `agentEndpoint_->agent()`（根 agent），`agentId_` 是根 id，`sessionId_` 是会话 id。
  - `run()` 预热 `agent->agentContext->getSessionAsync(sessionId_)`、恢复待处理中断
    （`host->interrupts().restoreSession(sess)`）、`sess->inputSink = weak_from_this()`，然后循环
    `inbox_` 取输入 → `agent->runSessionTurnAsync(..., io = shared_from_this())`（`SessionIO`）。
  - `publish` → `publishFromSession`：delta 进 `DeltaReplayBuffer` 再 `HostEndpoint::publishSession`
    （只发关注该会话的连接）。
  - 中断：`requestInterrupt` 调 `PendingInterruptCenter::ask`，`agentId` 填 `agentId_`（根 id），
    `agentType` 取 `agentConfig->agentName`。
  - 停止规则：`stop()` / `stopImpl()`（`session_endpoint.cpp:2534`）、宽限期
    （`onUiConnectionsLost()` → `startGraceTimer()` → 到期取消轮次）。
  - 管理：`AgentSessionDirectory`（按 sessionId 取/建、停止、退役列表）。

### 2.3 agent 会话路径

- `AgentHost::runAgentSession`（`agent_host.cpp:2701`）：找登记或从库加载 `AgentSessionRecord`；
  空闲时把消息入 `session->queue()` 并 `ensureAgentSessionDriver`，忙时登记待注入输入；
  最后在 `waiter` 上等本轮结束（`wakeAgentSessionWaiters`），按 `lastOutcome` / `lastReplyText` 回 `RespAgentRun`。
- `createAgentSession`（`agent_host.cpp:2292`）：`makeSubagentConfig(..., SubagentInherit::full())` 派生配置 →
  `createAgentInstance` → `injectShared` → 记用量/存储跟随创建者 → `claimStoreRoot` → 节点登记 →
  `registerAgentService`（子 agent 也能再建 agent 会话）→ `agent->init()` → 权限状态继承 →
  `subCtx->getSession(agentSessionId)` → `bindIoThread` → 会话总线 + `registerAgentSessionInterruptResponders`
  → 写 `AgentSessionRecord`、`session->inputSink = rec->sink`（`AgentSessionInputSink`，`agent_host.cpp:205`）。
- `driveAgentSession`：循环取队列 → `runSessionTurnAsync`（`io = nullptr`，`callback` 只把 `LLM_TOKEN`
  转成 `publishProgress`）→ `noteTurnOutcome` → 记录 `lastReplyText` → 结束后 `publishDone` 与
  `sweepAgentSessions()`。
- 回收：`sweepAgentSessions()`（`agent_host.cpp:3213`）按 `agentSessionIdleTimeout`（默认 5 分钟）与
  `maxAgentSessions`（默认 5，LRU 用 `useSeq`）销毁；`detachAgentSessionRecord` 清 `inputSink`、
  失效中断、唤醒等待者；`scheduleAgentSessionCollapse` 关闭节点。
- 中断：`registerAgentSessionInterruptResponders` 在会话总线上注册 `ReqInterrupt` / `ReqPermission`，
  经 `PendingInterruptCenter::ask(PendingInterruptAsk{agentId = 派生节点 id, sessionId = agentSessionId, ...})`
  等用户回答；全量列表经 `pending_interrupts` 广播给所有连接。

### 2.4 一次性子代理与后台任务

- `spawnOneTask`（`agent_host.cpp:1035`）：`makeSubagentConfig` 派生、节点登记、`subagent->init()`、
  会话 `subCtx->getSession(subagentSessionId)`、按 `AsyncInterruptPolicy` 决定 HIL 冒泡到父会话总线
  （`subSession->bus = parentSession->bus`）或固定作答、写 meta `session_kind = subagent`，跑一轮后回收节点。
- `AsyncWorkManager`（`async_work.h`）：`AsyncWorkKind::Agent` 的任务经 `host->spawnOneTask`
  （`async_work.cpp:1163`）执行，`asyncId` 同时是任务 agent 的 sessionId；`AsyncWorkView` 有
  `asyncId` / `kind` / `name` / `state` / `elapsedMs` / `queueAhead`；`WireAsyncWorks` 随所属会话下发。

### 2.5 地址、列表与中断的现状

- 地址：线协议所有会话级消息都带 `(agentId, sessionId)`；`HostEndpoint::handleSessionFocus` 要求
  `agentId` 是已挂载根；`SessionRuntime::agentId()` 用于回包地址、模型与权限状态、host tool 调用。
- 列表：`SessionListDb`（`session_list_db.h`）`kind` 为空 / `agent` / `subagent`；
  `SessionCatalog::listSessions`（`session_catalog.cpp:282`）、`listSessionsPage`（301）、
  `searchSessions`（340）都跳过 `kind` 非空的行；`list_sessions` 应答每项只有
  `sessionId` / `title` / `lastActiveMs` / `storeBytes`。
- 中断：`PendingInterruptCenter` 进程一份，`resolve` 按 `interruptId` 定位（不看 `agentId` / `sessionId`）；
  `WirePendingInterrupt` 带 `agentId` / `sessionId` / `agentType` / `sessionTitle`；
  agent 会话的 `agentId` 现在是派生节点 id（不在根表里），根会话的是根 id。
- 后台任务清单：`WireAsyncWorkItem.id` 就是 `asyncId`（= 任务会话 id），清单里没有会话地址与所属根。

### 2.6 插件与控制面已有的入口

- 插件工具：`agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query`（`tools/subagent.h`，
  经根总线上的 `events::ReqAgentRun` / `AgentCancel` / `AgentQuery` 服务，`registerAgentService`）。
- 插件接口表 `agentxx.agent.session`（`plugin_api.h:642` 起）：按 `(agent 作用域, session_id)` 读共享存储、
  工作目录、取消标记、展示历史与 LLM 上下文读写；没有列出会话、关注会话、发输入的成员。
- `agentxx.agent.async` 表：提交/取消后台任务、查任务。
- 控制面：`commands_session.cpp` 的 `session.*` 命令走 `AgentEndpoint` / `SessionRuntime` 的直接服务接口；
  `commands_app.cpp` 的 `async.list` / `async.cancel` 走 `AsyncWorkManager`。

### 2.7 约束

- **单驱动者**：`Session::inputSink` 同一时刻只能有一个驱动者（`session_input_sink.h` 的不变式）；
  `SessionRuntime::run` 与 `AgentSessionInputSink` 现在各占一边。
- **线程**：`AgentHost` 与 `HostEndpoint` 共用同一个 io_context（`HostEndpoint::create` 取
  `host->ioCtx()`），`SessionRuntime` 与 agent 会话都在这个执行器上，不需要跨线程投递。
- **会话存储**：`SessionClaims::claimStoreRoot` 保证同一会话库不被两个 agent 同时打开；会话目录
  `{存储根}/{会话 id}/session.db` 与根会话同层，`list.db` 的 `kind` 区分种类。
- **会话 id 空间**：agent 会话 id 可以来自调用方（`agentxx_agent_run` 的 `agentSessionId`），与根会话 id
  在同一个存储根下共用目录名，没有冲突检查。
- **接口表**：只能表尾追加成员，`VERSION` +1，读取用 `ifaceHas`；每张表有四件套由 `boundaries` 校验。
- **受检模块**：`SessionRuntime` 里有多处 `verify::kRuntimeChecks` 接入点（`SubscriberModule` /
  `SessionModule`）；非根会话接入时这些检查同样生效。
- 文档规则（`docs/zh-cn/design/index.md` 远程通信一节）：现在写的是"只有根可寻址，子代理不对外"，要改。

## 3. 方案

### 3.1 目标形态

1. **地址**：所有会话的地址都是 `(所属根 id, 会话 id)`。会话种类（根会话 / agent 会话 / 子代理 /
   后台任务）与 `agentType` 是会话属性，在列表、`pending_interrupts`、`async_works` 里带出来。
2. **运行时**：所有会话都由 `SessionRuntime` 驱动（`SessionRuntime` 增加"本会话用的 agent"与种类属性），
   删掉 `AgentHost::driveAgentSession` 与 `AgentSessionInputSink` 这条并行路径。
3. **可见性**：`list_sessions` 能按种类列出会话（默认仍只列根会话，新增参数打开）；关注会话即可拿到
   完整同步、增量、上下文统计、队列、标题、中断；一次性子代理与后台任务在运行期间可关注，
   结束后运行时停止，历史仍可从会话库只读查看。
4. **管理**：插件与控制面用同一套会话地址做列表、关注、发输入、取消、查结果。

### 3.2 第 1 步：`SessionRuntime` 支持外部指定的 agent 与会话属性

改动：
- `SessionRuntime` 加成员：`std::shared_ptr<BaseAgent> agent_`（空 = 用 `AgentEndpoint` 的根 agent，
  `agent()` 优先返回它）、`SessionKind kind_`（`Root` / `Agent` / `Subagent`）、`agentType_`、
  `creatorAgentId_` / `creatorSessionId_`；构造参数用一个小的 `SessionSpec` 结构带上这些。
- 按种类区分的规则：
  - 宽限期（`onUiConnectionsLost`）：只对 `Root` 生效；`Agent` / `Subagent` 不因没有界面连接而取消轮次。
  - 模型与权限状态：`AgentEndpoint` 的模型清单与权限状态是根级的；非根会话的模型读它自己的 agent，
    不进 `model_list` / `permission_state` 推送（这两项只在 `Root` 会话首次关注时补发）。
- `AgentEndpoint::getOrCreateSession` 增加一个带 `SessionSpec` 的重载，供非根会话建运行时。

验证：`agent_host`、`agent_session`、`remote_agent`、`session_sync` 行为不变；新增一条用例：
手工建一个 `Subagent` 种类的运行时，能关注、能收到同步与 delta、断开连接不触发宽限期取消。

### 3.3 第 2 步：agent 会话改由 `SessionRuntime` 驱动

改动：
- `AgentHost::runAgentSession` 改为：解析目标根（创建者所属根）→ `HostEndpoint::findAgentEndpoint(rootId)`
  → 取/建会话运行时（工厂里做现在 `createAgentSession` / `loadAgentSession` 的活：派生 agent、
  `claimStoreRoot`、节点登记、`init()`、权限继承、会话与总线）→ `submitUserInput` / 入队 →
  `waitTurnResult` 等本轮结束 → 用最近一轮结果组装 `RespAgentRun`。
- `cancelAgentSession` → `SessionRuntime::cancelTurn()`（保留"只取消当前轮、队列置暂停"的语义）；
  `queryAgentSession` → 读会话运行时的状态（运行中 / 排队 / 中断 / 最近一轮结果），冷会话仍读库。
- 删除：`driveAgentSession`、`ensureAgentSessionDriver`、`AgentSessionInputSink`、
  `submitAgentSessionInput`、`resumeAgentSessionInterrupt`，以及 `AgentSessionRecord` 里只服务于驱动循环
  的字段（`running` / `cancelToken` / `cancelRequested` / `resumeRequested` / `waiters` / `sink` /
  `lastOutcome` / `lastError` / `lastReplyText`）。`AgentSessionRecord` 只保留登记部分：会话 id、
  派生节点 id、agent 类型、创建者、`lastActive`、`useSeq`，以及回收决策用的状态。
- 回收：`sweepAgentSessions` 改成调 `AgentEndpoint::stopSession`（停止运行时），规则保持
  （空闲超时 + LRU 上限）；`SessionRuntime` 提供"是否空闲 / 最后一次活动时间"查询。
- 中断：`PendingInterruptAsk.agentId` 改为所属根 id（现在传的是派生节点 id），`agentType` 不变；
  `WirePendingInterrupt` 的地址与 `session_focus` 一致。
- 进度事件：`agent.progress` / `agent.done` 保留（插件还在订），改由会话运行时的 delta 事件转出；
  或者让插件改用会话事件（待定，见 §7）。

验证：`agent_host`、`agent_session`、`plugin_agent_runtime`、`control_commands`；新增用例：
agent 会话能被关注并收到 delta / sync、能在运行中被取消、能收到并回答中断、能按种类列出。

### 3.4 第 3 步：子代理与后台任务会话接入运行时

改动：
- `spawnOneTask` 在运行期间也为会话建一个 `Subagent` 种类的 `SessionRuntime`（归属创建者根），
  跑完后停止运行时（节点照旧回收）；`asyncId` 的任务会话 id 就是地址里的会话 id。
- 取消与中断：后台任务的取消仍走 `AsyncWorkManager::cancel`（置取消令牌），令牌与运行时轮次的令牌
  用同一个；HIL 冒泡策略（`AsyncInterruptPolicy`）与冒泡目标不变。
- 同上下文子代理不建新会话（跑在父会话上），不单独寻址。

验证：`plugin_agent_runtime`、`control_commands`、`agent_host`；新增用例：运行中的后台任务会话可被关注
看到 delta，结束后能从库读到历史。

### 3.5 第 4 步：列表、线协议与回收规则

改动：
- `SessionListDb` / `SessionCatalog`：列表查询加"是否包含非根会话"参数，返回项加 `kind` / `agentType` /
  `creatorSessionId`（根会话这几项为空）；`searchSessions` 同样处理。
- 线协议（加字段，不改既有字段的含义）：
  - `WireListSessions` 加 `includeAgentSessions`（或 `kinds` 位掩码）；
  - `list_sessions` 应答每项加 `kind` / `agentType` / `parentSessionId`；
  - `WireAsyncWorkItem` 加 `sessionId` 与 `agentId`（所属根）；
  - 唯一的语义变化：`WirePendingInterrupt.agentId` 改为所属根 id（与第 2 步的
    `PendingInterruptAsk.agentId` 一致），协议版本号 +1 并在文档说明。
- 回收：有连接关注时不做空闲回收（只受 LRU 上限约束，LRU 优先淘汰无人关注的）；一次性子代理与
  后台任务会话跑完即停止运行时，只留库里的历史。
- 生成物：改 `wire_messages.h` / `wire_protocol.h` 后重新生成 `wire-protocol-fields.md` 与
  `wire-schema.json`。

验证：`session_sync`、`remote_agent`、`tui_settings`、`boundaries`（协议字段文档一致）、`config_keys`。

### 3.6 第 5 步：client 展示

改动（TUI 为主）：
- 会话列表按种类分组：根会话照旧，agent 会话 / 子代理 / 后台任务归到各自的组（或挂在创建者会话下面）；
  列表项显示 `agentType` 与最近活动时间。
- 关注一个非根会话与根会话走同一套：`session_focus` → 同步与增量 → 消息列表渲染；只读会话禁用输入框。
- 中断弹窗：`pending_interrupts` 里非根会话的中断照常弹出（`agentId` 已是所属根 id，可直接定位会话）。
- 后台任务段：从 `async_works` 清单点进任务会话（有运行时或从库读历史）。

验证：`tui_settings`、`tui_interrupt`、`tui_lazy_view`、`tui_input`。

### 3.7 第 6 步：插件接口

改动：
- 在 `agentxx.agent.session` 表尾追加成员（`VERSION` +1，读取用 `ifaceHas`）：
  - `list_sessions`（带种类过滤与分页，异步回调返回 JSON 数组）；
  - `focus_session` / `unfocus_session`（订阅会话事件）；
  - `submit_input` / `cancel_session` / `query_session`（对 agent 会话等价于 `agentxx_agent_*` 工具）。
- 或在 `agentxx.agent.async` 表补任务会话地址查询（`asyncId` → 所属根 + 会话 id）。
- 表数量不变（只追加成员），`boundaries` 的接口表校验跟着更新版本号宏。

验证：`boundaries`、`plugin_agent_runtime`、`plugin_example_runtime`、`plugin_sdk`。

### 3.8 第 7 步：文档

- `docs/zh-cn/design/index.md` 远程通信一节：把"只有根可寻址，子代理不对外"改为"每个会话都属于某个根"；
  补会话种类、可见性与回收规则。
- `docs/en/design/index.md` 同步。
- `docs/zh-cn/design/plugins.md`（`agentxx.agent.session` 表追加的成员）。
- `AGENTS.md` §2 关键类型（`SessionRuntime` 支持指定 agent；`AgentSessionRecord` 只剩登记）。

## 4. 边界与兼容

- 线协议：第 4 步加字段（`includeAgentSessions`、列表项 `kind` / `agentType` / `parentSessionId`、
  `WireAsyncWorkItem.sessionId`），协议版本号 v6 → v7；`WirePendingInterrupt.agentId` 语义变化
  （派生节点 id 改为所属根 id），客户端要按新语义处理；生成物重新生成。
- 插件接口表：`agentxx.agent.session` 表尾追加成员，`VERSION` +1，`MIN_VERSION` 不变，读取用 `ifaceHas`。
- 数据格式：`list.db` 的 `kind` 列已有，不迁移；`AgentSessionRecord` 字段删减不涉及持久化。
- 破坏性：允许（未发布），但要同步改测试与文档。
- 不做：给一次性子代理注入新输入（只读查看）；跨进程查看别的进程的会话；子代理会话的独立权限设置。

## 5. 验证

- 构建：`agent/script/windows_debug_build.bat --quick all`。
- 测试：`agent`、`agent_host`、`agent_session`、`local_host_runtime`、`remote_agent`、`session_sync`、
  `session_persistence`、`event_bridge`、`interrupt_bus`、`message_supplement`、`persist_semantics`、
  `race_guards`、`jsonl_mode`、`jsonl_runner`、`plugin_agent_runtime`、`plugin_example_runtime`、
  `plugin_example_chatbot`、`ffi_c_api`、`control_commands`、`tui_settings`、`tui_interrupt`、`tui_input`、
  `boundaries`、`config_keys`。
- 新增用例（按步）：非根会话的关注 / 同步 / 增量 / 取消 / 中断 / 列表 / 回收；后台任务会话运行中可关注；
  插件表新成员。
- 手工检查：TUI 会话列表分组与任务会话查看。

## 6. 风险

- `SessionRuntime` 里 `agent()` 的语义从"根 agent"变成"本会话的 agent"：所有用 `agent()` 的地方
  （模型、权限、host tool、`getSessionAsync`、`AgentContext`）要逐个核对；根会话路径不能变。
- 单驱动者不变式：`Session::inputSink` 只能有一个；第 2 步要把 `AgentSessionInputSink` 摘干净，
  否则事件中心投递会进错驱动者。
- 中断地址语义变化（`WirePendingInterrupt.agentId`）会打到 `interrupt_bus` / `tui_interrupt` /
  `remote_agent` 的断言，要一起改。
- 回收与关注冲突：外部关注中的会话被 LRU 回收会让客户端停在旧状态；要有关注优先规则与测试。
- 会话 id 冲突：`agentSessionId` 与根会话 id 共用同一根下的会话 id 空间，创建时要检查 `list.db` 的
  `kind` 与现有运行时，避免把根会话当 agent 会话加载。
- 受检模块：`SessionRuntime` 的 verify 接入点对非根会话同样生效，要补对应模型或说明。
- 一次性子代理建运行时的开销（每个子代理一个 `SessionRuntime` + `DeltaReplayBuffer`）：只在运行期间建，
  跑完立即停止；必要时给子代理种类关掉重放缓冲。
- 回滚：按步提交，每步可单独回退；第 1 步不动行为，第 2 步之后回退要连带恢复 `driveAgentSession`。

## 7. 待确认的决策

1. 地址沿用 `(所属根 id, 会话 id)`（推荐）还是新增会话种类维度 / 新消息族？
2. 一次性子代理与后台任务：只读查看（推荐），还是也允许外部发输入？
3. 外部有关注时是否阻止空闲回收（推荐：延长空闲超时 + LRU 优先淘汰无人关注的）？
4. 列表：`list_sessions` 加参数与字段（推荐）还是新增消息 `list_agent_sessions`？
5. 插件接口：`agentxx.agent.session` 表尾追加成员（推荐，表数不变）还是新表？
6. 远程 WS 客户端是否与本地一样能看到全部会话（推荐：与现有鉴权相同，不另分权限）？
7. `agent.progress` / `agent.done` 两个总线事件保留（由会话运行时转出）还是让插件改用会话事件？
8. 是否保留 `AgentSessionRecord` 的 LRU 上限（5）与空闲超时（5 分钟）作为默认值？
