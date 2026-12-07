# 实施记录

## 进度
- [x] 步骤 1: t/s 以 `ContextStats::tps` 为唯一来源 (2026-12-07)
- [x] 步骤 2: 后台工具任务用任务自己的取消令牌 (2026-12-07)
- [x] 步骤 3: 管理工具取消时接管结果 (2026-12-07)
- [x] 步骤 4: 文档与测试 (2026-12-07)

## 步骤 1: t/s 以 `ContextStats::tps` 为唯一来源

- `agent/lib/include/agentxx/agent/context.h`: 补 `ContextStats::tps` 的说明 (唯一来源,
  流结束清零, 0 = 不在模型调用里)
- `agent/lib/include/agentxx/agent/io/context_stats_wire.h` 与
  `agent/lib/src/agent/io/context_stats_wire.cpp`: 去掉 `tps` 参数, 改用 `stats.tps`
- `agent/lib/src/event/event_stream.cpp`:
  - `pushTpsIfDue`: 算出的窗口速度写入 `contextStats->tps`; 窗口内没有新 token 时保留旧值
  - `settleCurrentStream`: 返回"清零前是否有速度", 并把 `contextStats->tps` 清零
  - `handleNodeEnd`: 流结束时补推一次统计 (带 0 速度), 界面在工具执行期间不再显示旧速度
  - `handleTurnStart`: 换轮清零
- `agent/lib/include/agentxx/event/event_stream.h`: 注释同步, `settleCurrentStream` 改返回 bool

验证: `agentxx_test event_bridge` 的 `test_eventbridge_tps` 扩写 —— 推送后
`contextStats->tps > 0`; 空窗口推送保留该值且线消息仍带它; `NODE_END` 后为 0 并补推一次
`tps == 0` 的统计。

## 步骤 2: 后台工具任务用任务自己的取消令牌

- `agent/lib/include/agentxx/tools/tool.h`: 新增内部参数名 `kAsyncWorkIdArg`
- `agent/lib/src/tools/tool.cpp`: `getSessionCancelToken` 见到 `async_work_id` 时经
  `AgentHost::asyncWorkCancelToken` 取任务令牌 (限创建者会话), 取不到才退回会话令牌
- `agent/lib/include/agentxx/agent/async_work.h`、`agent/lib/src/agent/async_work.cpp`:
  新增 `AsyncWorkManager::cancelTokenFor`; `runToolWork` 注入 `async_work_id`
- `agent/lib/include/agentxx/agent/agent_host.h`、`agent/lib/src/agent/agent_host.cpp`:
  转发 `asyncWorkCancelToken`

验证: `agentxx_test async_tools` 的 `test_await_cancel_keeps_task` —— 会话轮次令牌取消后
`agentxx_async_await` 自己退出, 后台任务仍是 `running` 并最终 `done`; 工具体拿得到令牌
(不是会话令牌) 也没有看到取消。

## 步骤 3: 管理工具取消时接管结果

- `agent/lib/include/agentxx/agent/async_work.h`: `AsyncWorkEntry::sessionDeliverySuppressed`,
  `cancel(asyncId, claimResult)`
- `agent/lib/src/agent/async_work.cpp`: 锁内置位; `finishEntry` 为真时跳过会话投递 (广播照发),
  日志加 `suppressed`
- `agent/lib/include/agentxx/agent/agent_host.h`、`agent/lib/src/agent/agent_host.cpp`:
  `cancelAsyncWork(asyncId, claimResult)`
- `agent/lib/src/tools/async_tools.cpp`: 管理工具 `cancel` 传 `claimResult=true`

验证: `agentxx_test async_tools` 的 `test_manager_cancel_claims_result` —— 取消后任务表
`canceled`、广播已发 (`delivered=true`)、会话没有 `[Event] agentxx.agent.async.done` 输入;
工具体观察到了任务令牌被置位。

## 文档与模型提示词

- `docs/zh-cn/design/index.md`: t/s 统计段落 (默认间隔改为 1s, 说明唯一来源与清零时机)
- `docs/zh-cn/design/events.md`: §6 结果投递补"管理工具取消会接管结果"; §8 后台工具任务的
  取消范围与 `async_work_id`; §8.1 / §8.2 改成"任务令牌能通知工具体"
- `docs/zh-cn/design/tui.md`: 状态栏速度的来源与显示条件
- `docs/en/design/index.md`: 同步 tps 段落
- `agent/lib/src/agent/prompt.cpp`: `agentxx_async_await` / `_manager` / `_run` 的提示词
  按新行为补一句 (取消等待不影响任务; 取消任务不再插消息; 运行超时会提示工具体停止)

## 验证

- 构建: `agent/script/windows_debug_build.bat` (成功)
- 定向测试: `async_tools` / `async_work` / `event_bridge` / `boundaries` / `tui_widget` /
  `wire_roundtrip` / `wire_schema` / `remote_agent` / `event_delivery` / `event_tools` /
  `config_keys` / `prompt_*` / `assembly_snapshot_io` / `feature_points` 全部通过
- 全量测试: `agentxx_test --log-level warn` → `Total: passed=44969 failed=0`
  (该次运行在"节点结束补推一次统计"之前; 之后重跑受影响的模块仍全通过)
- 文档用词: `agentxx_test boundaries` 通过

## 遗留事项

- 后台任务的取消仍不是"保证立刻停下": 不检查取消令牌的工具会跑到自己的超时, 任务层不再
  等它并丢弃结果 (设计文档 §8.2 已写明)。
- 状态栏的 t/s 依赖服务端推送, 头一秒 (首次推送前) 不显示, 与改造前一致。
