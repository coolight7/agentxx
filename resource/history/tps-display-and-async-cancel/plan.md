# 计划：t/s 显示与后台任务取消

## 1. 背景

三个问题都属于"界面/工具看到的状态与实际不符":

1. 状态栏在流式期间显示 `123t/s`, 但每秒会闪一下 (消失再出现)。速度值虽然每秒更新,
   显示不该中断。
2. 后台任务跑起来后用 `agentxx_async_await` 等结果, 等待期间取消这次工具调用 (打断
   当前轮次), 后台任务会一起被取消。
3. 用 `agentxx_async_manager {opt:"cancel"}` 取消后台任务后, 会话里仍会插入一条
   `[Event] agentxx.agent.async.done` 消息 —— 这个结果已经由工具结果给出, 不应再插一条。

不修的代价: 界面上看不到稳定的实时速度; 后台任务随时被前台打断 (后台执行失去意义);
取消动作在会话里多出一条重复消息。

## 2. 现状调查

### 2.1 t/s 的写入与推送

- `ContextStats`(`agent/lib/include/agentxx/agent/context.h`) 有 `double tps`, 注释写的是
  "由 EventBridge 在流式期间定时更新推送; 无流式时为 0", 但**全仓库没有写入点**
  (只有 `control/commands_session.cpp` 读它)。
- `EventBridge::handleLLMToken`(`agent/lib/src/event/event_stream.cpp`) 累计
  `tpsPendingText_` / `tpsTokenCount_`, 调 `pushTpsIfDue()`。
- `EventBridge::pushTpsIfDue` 按 `tpsPushIntervalSec_`(默认 1 秒) 算最近窗口速度, 经
  `io::makeWireContextStats(ctx, sessionId, stats, tps)` 下发; `tps` 是临时参数, 不进会话统计。
- 其余所有推送点 (`SessionServerAgentIO::sendContextStats`、`EventBridge::handleLLMOutput`、
  `SummarizationMiddlewareHandle` 压缩完成) 都不传 `tps`, 下发 `0`。
- 线协议 `WireContextStats` 在 `tps <= 0` 时省略该字段 (`wire_protocol.h`), 客户端解析成 `0`。
- 客户端 `TUIClientAgentIO::onContextStats` 每次都用 `st.tps = stats.tps` 覆盖;
  状态栏 `StatusBarComponent::OnRender` 的条件是 `st.isStreaming && tps > 0`。

因此只要出现一次不带速度的推送, 状态栏的 `t/s` 就消失, 下一次 tps 推送再出现。
流式期间每秒都会发生的事件里就有一次这种推送: 有后台任务在跑时
`SessionServerAgentIO::scheduleAsyncWorksStatsPush` 每秒调一次 `sendContextStats`
(已跑时长要跟着走), 速度因此在两个来源之间来回覆盖 —— 表现为一闪一闪。
另外 `pushTpsIfDue` 在窗口内没有新 token 时算出的速度是 0, 同样会把显示抹掉。

### 2.2 后台任务的取消来源

- `AsyncWorkManager::submit` 给每条任务建自己的 `CancelToken` (`AsyncWorkEntry::token`),
  `cancel()` / 运行超时 / 关停才置位。
- 后台工具任务的执行体是 `runToolWork`(`agent/lib/src/agent/async_work.cpp`): 它把
  `args["sessionId"]` 补成创建者会话, 然后调 `xxTool->execute_async(args)`。
- 工具拿取消令牌走 `agentxx::tools::getSessionCancelToken(ctx, args)`
  (`agent/lib/src/tools/tool.cpp`) —— 返回**会话当前轮次的令牌**
  (`Session::getCancelToken()`, 每轮在 `BaseAgent::runTurn` 里新建并 `setCancelToken`)。
- 插件工具 (`PluginTool::execute_async`) 把它适配成 `utilxx::CancelTokenPtr` 传给插件运行时;
  命令类插件的实现会轮询这个令牌并杀进程。内置工具 (`git_worktree`) 同样使用它。
- `agentxx_async_await` 的等待用的是会话令牌 (`waitTerminal` 只轮询, 不会去动任务),
  取消等待 = 打断当前轮次 = 会话令牌置位。后台工具任务正好也在用这个令牌, 于是
  工具体被打断、任务按 canceled 收尾 —— 这就是"取消 await 连带取消后台任务"的路径。

### 2.3 结果消息的投递

- `AsyncWorkManager::finishEntry` 是唯一收尾入口: 任务表落终态, 叫醒等待登记
  (`waiters`), 发 `agentxx.agent.async.done` 广播, 并在 `woken == 0` 且
  `notifyDelivery` 非空时把结果直接投递给创建者会话 (界面看到一条 `[Event] ...` 消息)。
- `agentxx_async_await` 靠 `waitTerminal` 的等待登记让 `woken > 0`, 从而不重复投递。
- `AsyncManagerTool` 的 `cancel` 只调 `AgentHost::cancelAsyncWork`, 没有登记等待,
  收尾时 `woken == 0` → 结果照常投递。

## 3. 方案

### 步骤 1: t/s 以 `ContextStats::tps` 为唯一来源

- `agent/lib/include/agentxx/agent/context.h`: 改写 `ContextStats::tps` 注释 —— 当前
  模型调用流的速度, 由 `EventBridge` 维护, 每次统计推送都带上; `0` = 当前不在模型调用里。
- `agent/lib/include/agentxx/agent/io/context_stats_wire.h` 与
  `agent/lib/src/agent/io/context_stats_wire.cpp`: 去掉 `toWireContextStats` /
  `makeWireContextStats` 的 `tps` 参数, 一律取 `stats.tps`。注释同步 (推送点不再有差别)。
- `agent/lib/src/event/event_stream.cpp`:
  - `pushTpsIfDue`: 算出窗口速度后写入 `session_->contextStats->tps`; 窗口内没有新 token
    (算出 0) 时保留上一次的值, 只用它做推送。
  - `settleCurrentStream`: 进入即把 `contextStats->tps` 清 0 (模型调用流结束),
    早退分支之前清零。
  - `handleTurnStart`: 换轮时清 0 (防御上轮异常未结算)。
- `agent/lib/include/agentxx/event/event_stream.h`: 同步 `pushTpsIfDue` 的注释。
- `agent/lib/src/middlewares/summarization.cpp`: 调用点去掉参数 (本就默认 0)。

界面侧不改: `tps > 0` 现在等于"模型调用进行中且有速度", 需要的效果由服务端保证。

验证: `agentxx_test event_bridge` 的 `test_eventbridge_tps` 扩写 —— 推送后
`session->contextStats->tps > 0`; 空窗口 token 不清零; `NODE_END` 后为 0。

### 步骤 2: 后台工具任务用任务自己的取消令牌

- `agent/lib/include/agentxx/tools/tool.h`: 新增内部参数名
  `kAsyncWorkIdArg = "async_work_id"`, 注释说明由后台执行体注入。
- `agent/lib/src/tools/tool.cpp` 的 `getSessionCancelToken`: 参数里有 `async_work_id` 时,
  经 `AgentHost::asyncWorkCancelToken(asyncId, sessionId)` 取该任务的令牌 (任务不存在或
  不属于这个会话则退回会话令牌)。
- `agent/lib/include/agentxx/agent/async_work.h` / `agent/lib/src/agent/async_work.cpp`:
  新增 `AsyncWorkManager::cancelTokenFor(asyncId, creatorSessionId)` (锁内查表, 会话不符返回空)。
- `agent/lib/include/agentxx/agent/agent_host.h` / `src/agent/agent_host.cpp`: 转发一层
  `asyncWorkCancelToken(asyncId, sessionId)`。
- `agent/lib/src/agent/async_work.cpp` 的 `runToolWork`: 参数里补
  `args[kAsyncWorkIdArg] = spec.asyncId`。

效果: 打断轮次只取消等待, 后台工具继续跑; `agentxx_async_manager {opt:"cancel"}` 反而
能真正打断后台工具 (任务令牌就是它置位的那个)。

验证: `agentxx_test async_tools` 新增用例 —— 取消会话令牌后后台任务仍 `done`;
管理工具取消时后台工具真的收到取消。

### 步骤 3: 管理工具取消时接管结果

- `agent/lib/include/agentxx/agent/async_work.h`: `AsyncWorkEntry` 增加
  `bool sessionDeliverySuppressed`; `cancel(asyncId, bool claimResult = false)`。
- `agent/lib/src/agent/async_work.cpp`:
  - `cancel`: 需要接管时在锁内置位 (`queued` 直接收尾的路径也覆盖);
  - `finishEntry`: 读该标记, 为真时跳过会话投递 (广播事件照发), 日志里带出来。
- `agent/lib/include/agentxx/agent/agent_host.h` / `src/agent/agent_host.cpp`:
  `cancelAsyncWork(asyncId, bool claimResult = false)`。
- `agent/lib/src/tools/async_tools.cpp` 的 `AsyncManagerTool`: `opt == "cancel"` 时传 `true`。

验证: `agentxx_test async_tools` 新增用例 —— 管理工具取消后会话收不到
`[Event] agentxx.agent.async.done` 输入, 任务表仍是 `canceled`。

### 步骤 4: 文档

- `docs/zh-cn/design/index.md` 的 t/s 段落: 说明速度存在 `ContextStats::tps`, 每次统计
  推送都带, 流结束清零 (顺带修正写错的默认间隔)。
- `docs/zh-cn/design/events.md`: 第 6 节补"取消会接管结果、不再插消息"; 第 8 节补
  "后台工具任务的取消范围是任务自己"。
- 同步检查 `docs/en/` 对应章节, 无法同步时按规则标注。

## 4. 边界与兼容

- 线协议字段不变 (`context_stats.tps` 仍然省略 0), 老客户端行为不变。
- 插件接口表不变。工具参数里多一个内部键 `async_work_id`, 与既有的 `sessionId` /
  `tool_call_id` 同类 (只由执行层注入, 模型侧 schema 不声明)。
- 后台任务不再跟随轮次取消是行为变化: 打断轮次后任务继续跑, 结果稍后照常投递;
  要停它用 `agentxx_async_manager {opt:"cancel"}` 或关停进程。
- `notify=false` 的任务、子代理任务 (`kind=agent`) 不受步骤 2 影响 (子代理有自己的会话令牌)。

## 5. 验证

- 构建: `agent/script/windows_debug_build.bat`。
- 测试: `agentxx_test async_tools`、`async_work`、`event_bridge`、`tui_widget`、
  `wire_roundtrip`、`boundaries`; 最后整体跑一遍。
- 手工: 本地 TUI 跑一轮长输出, 观察状态栏 t/s 在模型调用期间不消失;
  起一个后台任务后打断轮次, 确认任务仍在跑并在结束后回一条消息;
  用管理工具取消任务, 确认不再插入事件消息。

## 6. 风险

- t/s 清零时机如果漏掉 (如取消/出错路径), 状态栏可能在轮次结束后仍显示速度 ——
  `TurnEnd` 会让客户端 `isStreaming=false`, 双重保证; `handleError` 也走
  `settleCurrentStream`。
- `getSessionCancelToken` 的返回值变化影响所有后台工具: 取消不再随轮次传递是目标行为,
  但若某工具依赖"轮次取消"做资源回收, 需要在任务收尾时自己处理 —— 任务令牌在
  `agentxx_async_manager cancel` 与关停时同样置位。
- `finishEntry` 少一次投递: 只影响管理工具主动取消这一条路径。
- 回滚: 三处改动彼此独立, 可以分别回退 (tps / 取消令牌 / 结果接管)。
