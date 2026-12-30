# 实施记录

## 进度
- [x] 项 1：主会话重启恢复中断
- [x] 项 3：`agentxx_agent_run` 附件
- [x] 项 2：`agent_type` 扩展点
- [x] 项 5：agent 运行进度通知
- [x] 项 4：agent 会话存储重构（全局会话表、平级存储）
- [x] 项 6：文档与注释修正
- [x] 项 7：`kind=agent` 后台任务（用户确认不改，代码与 `events.md` 现状保留）

## 第一步：主会话重启恢复中断

改动的文件：
- `agent/lib/include/agentxx/agent/pending_interrupt.h`、`agent/lib/src/agent/pending_interrupt.cpp`
  - 条目带截止时间定时器（`armTimeoutTimer`）；`ask()`、`restoreSession()` 都挂定时器，`finish()` 取消。
  - `restoreSession()` 恢复条目后按原 `deadlineMs` 计时，已经过期的直接按超时结束。
  - `resolve()`：无 channel 的恢复条目在 `finish` 后经 `Session::inputSink` 调 `submitInterruptResume()`；
    没有驱动者时记日志。
- `agent/lib/include/agentxx/agent/session_input_sink.h`
  - 加 `submitInterruptResume()`（默认返回 false）。
- `agent/lib/include/agentxx/agent/base_agent.h`、`agent/lib/src/agent/base_agent.cpp`
  - `TurnRequest::InputMode` 加 `Resume`；新方法 `resumeInterruptedTurnAsync` 与 `hasInterruptedTurn`。
  - 修正检查点恢复判定：`engine->get_state` 的快照是 `GraphState::serialize` 结构，中断时的
    graphData 在 `channels.<xx_savedGraphData>.value` 下（原代码在顶层找这个键，一直找不到）。
  - 恢复判定移到轮次开始的各种登记之前：`Resume` 模式找不到可恢复状态时直接返回错误，不留痕迹。
- `agent/lib/include/agentxx/agent/io/host_endpoint.h`、`agent/lib/src/agent/io/session_endpoint.cpp`
  - `SessionRuntime::run()` 预热后调用 `host->interrupts().restoreSession(sess)`；
    实现 `submitInterruptResume()`（置标记并唤醒驱动循环）；空闲分支检查标记，跑
    `runInterruptResumeTurn()`（与普通轮次同样的队列状态 / `WireTurnResult` / 统计 / 结果记录）。
- `agent/lib/include/agentxx/agent/agent_host.h`、`agent/lib/src/agent/agent_host.cpp`
  - agent 会话：`AgentSessionRecord::resumeRequested`、`AgentSessionInputSink::submitInterruptResume()`
    → `resumeAgentSessionInterrupt`；`driveAgentSession` 在队列空/暂停且可恢复时跑恢复轮次。
  - 文件头过时的"强制子代理嵌套深度与并发预算"描述一并删掉。
- `agent/test/core/test_agent_session.cpp`
  - 新用例 9「主会话重启恢复中断」：根会话进入 HIL 中断 → 复制会话库模拟重启 → 新容器加载会话后
    恢复待处理列表（原中断 id / 时间）、推全量列表 → 应答后跑恢复轮次，展示历史出现第二轮回复、
    Tip 更新为已处理；另校对拷出的 `graph_checkpoint` 带 `xx_savedGraphData`。

验证：
- `windows_debug_build.bat --quick test` 编译通过
- `agentxx_test --log-level warn agent_session`：182 通过 0 失败
- `agent_host remote_agent session_persistence subagent_tool async_tools async_work event_subagent
  input_delivery session_sync control_commands`：2796 通过 0 失败
- `boundaries` 26 项通过（修正了新注释里的停用词 "装载"），`prompt_stability`、`test_modules` 通过
- `git diff --check` 无输出

## 第二步：`agentxx_agent_run` 附件

改动的文件：
- `agent/lib/include/agentxx/event/events.h`：`ReqAgentRun` 加 `attachments`（`std::vector<agent::MediaAttachment>`）。
- `agent/lib/src/tools/subagent.cpp`
  - 匿名命名空间新增 `parseAttachmentsArg`：数组元素是字符串时按路径/URL 处理（取文件名作 displayName，
    按后缀定 `mediaTypeFromExtension` 与 `mimeTypeFromExtension`，未知后缀默认图片）；对象走
    `MediaAttachment::fromJson`；其它类型或超过 `kMaxAttachmentsPerMessage` 抛 `std::invalid_argument`。
  - `AgentRunTool::get_definition()` 的 schema 加 `attachments`；`execute_async` 填 `req.attachments`。
- `agent/lib/src/agent/agent_host.cpp`：`runAgentSession` 空闲分支把附件带进队列项；运行中带附件时按主会话
  规则进队列作为下一轮（不解除暂停），无附件仍走 next-step 待注入输入。
- `agent/lib/src/agent/prompt.cpp`：`agentxx_agent_run` 的 depict 与参数说明补 `attachments`。
- `agent/test/core/test_agent_session.cpp`：新用例 10「agent 会话 run 附件」：路径与对象两种写法、
  用户展示行的附件字段、模型未声明图片/音频输入时正文出现 `Unsupport media` 提示、超过 5 个被参数校验拒绝。
- `docs/zh-cn/design/index.md`、`docs/en/design/index.md`：工具表与流程图的参数和带附件行为。

说明：工具实现不直接 include `agentxx/base/media_attachment.h`（boundaries 规则 18 不允许 `tools`
直接引用 `base`），类型经 `event/events.h` 取得。

验证：
- `windows_debug_build.bat --quick test` 编译通过
- `agentxx_test --log-level warn agent_session`：195 通过 0 失败
- `boundaries` 26 项、`prompt_stability` 19 项、`test_modules` 3 项通过

## 第三步：`agent_type` 注册扩展点

改动的文件：
- 新增 `agent/lib/include/agentxx/agent/agent_type.h`、`agent/lib/src/agent/agent_type.cpp`
  - `AgentTypeSpec { name, depict, systemPrompt, owner }`、`AgentTypeRegistry`（每个 agent 一份）：
    构造时登记内置 `agentxx.agent_task`（depict 改写为 `Independent agent session with its own
    message context.`）；`validateAgentTypeName` 内置/代码须 `agentxx.<名字>`、插件须
    `plugin.<插件名>.<名字>`（复用 `agentxx/event/naming.h` 的语法与 `isPluginTopic`）。
  - `removeByOwner` 供插件挂载撒销；`unregisterType` 只允许同名 owner。
- `agent/lib/include/agentxx/agent/context.h`：`AgentContext::agentTypes`（默认构造即有一份）。
- `agent/lib/include/agentxx/tools/subagent.h`、`agent/lib/src/tools/subagent.cpp`：
  - 去掉 `SubAgentManagerTool::subAgentList` 与 `SubAgentNormalTask`；类型枚举、描述、
    `executeImpl` 校验改读 `ctx->agentTypes`；
  - `AgentSessionToolBase` 去掉 `manager_` 参数，类型名/描述从 `agentTypes` 取。
- `agent/lib/src/middlewares/subagent_manager.cpp`：不再手工插默认模板，三工具改用新构造签名。
- `agent/lib/src/middlewares/summarization.cpp`：内部压缩子代理名改 `agentxx.agent_task`。
- `agent/lib/src/agent/agent_host.cpp`：`runAgentSession` 默认 `agentxx.agent_task` 并在调用者注册表里
  校验（未知类型报 `Arg \`agent_type\` is not one of [...]`）；`createAgentSession` 模板
  `systemPrompt` 非空时作新会话系统提示词（仍要求原样保留），为空沿用调用会话的。
- `agent/lib/src/agent/prompt.cpp`、`agent/lib/include/agentxx/event/events.h`：默认名与名字族说明。
- 插件接口表 `agentxx.agent.agent_type`（新表）：
  - `agent/lib/include/agentxx/plugin/api/plugin_api.h`（`AgentxxPluginAgentTypeSpec`、
    `AgentxxPluginAgentTypeIface`）、`plugin_iface_meta.h` 特化；
  - 新增 `agent/lib/src/plugin/plugin_vtable_agent_type.cpp`，`plugin_manager_vtable.cpp` 分发，
    `plugin_vtable_common.h` 声明；
  - `plugin_mount.h` / `plugin_manager_adapters.cpp` / `plugin_mount.cpp`：`registerAgentType` /
    `unregisterAgentType`、`Entry::AgentTypeRecords`、`revokeEntry` / `clearInstanceRecords` 撤销、
    `registrationInventory.agentTypes`；
  - `plugin_manager.h`：`kInterfaceTableCount` 9+10 → 9+11；
  - `agent_plugin_kit.h`：`AgentIfaces::agentType` + `registerAgentTypeAsync` / `unregisterAgentTypeAsync`。
- 测试：
  - `agent/test/core/test_subagent_tool.cpp`：测试内模板名改 `agentxx.*`、enum 含内置项、注册表
    命名校验/重名/owner 撒销检查；
  - `agent/test/core/test_agent_session.cpp`：新用例 11「agent 类型模板」（enum/描述、模板系统提示词、
    未知类型在工具与主程序两侧报错）；
  - `agent/test/plugin/test_plugin_host_mount.cpp`：表清单与计数 20，新用例 14b 走真挂载登记/注销/
    拆挂载自动撒销；
  - `test_agent_host.cpp` / `test_summarization.cpp` / `test_async_tools.cpp` / `test_event_subagent.cpp`：
    值改 `agentxx.agent_task`，删掉旧的 `subAgentList` 手工登记；
  - `test_boundaries.cpp`：计数 19→20、agent 业务表 10→11、合计 25→26，规则 10 成员顺序清单加新表。
- 文档：`docs/zh-cn/design/plugins.md`（§8 计数与表清单、新增 §8.1.4）、`docs/zh-cn/design/index.md`
  （工具表、agent 会话流程、接口表计数）、`AGENTS.md`；`docs/en/design/plugins.md` 与
  `docs/en/design/index.md` 对应章节同步。

验证：
- `windows_debug_build.bat --quick test` 编译通过
- `agent_session` 209、`subagent_tool` 199、`plugin_host_mount` 172、`boundaries` 26 全部通过
- `summarization` 485、`agent_host` 350、`async_tools` 198、`event_subagent` 69、
  `prompt_stability` 19、`test_modules` 3 通过
- 其余受影响模块（plugin_runtime / plugin_sdk / plugins / plugin_cleanup / plugin_dispatch /
  plugin_multi_mount / plugin_multi_instance / plugin_agent_runtime / client_plugins / remote_agent /
  session_persistence / async_work / share_store / wire_roundtrip / wire_schema / control_commands /
  input_delivery / session_sync / tui_interrupt / agent）：9014 通过 0 失败

## 第四步：agent 运行进度通知

改动的文件：
- `agent/lib/include/agentxx/agent/agent_host.h`、`agent/lib/src/agent/agent_host.cpp`
  - 新增 `AgentHost::publishDone(agentId, parentAgentId, hasError, errorMessage)`：经 `hostBus_`
    的 executor 发布 `HostTopic::AgentDone`（`EventHostDone`）。`spawnOneTask` 里内联的发布块改调它。
  - `driveAgentSession`：
    - `progressCb` 除累加 `turnText` 外，把流式片段按 `kind` "token" / "thinking" 经
      `publishProgress` 发到主程序总线（用 `weak_from_this()` 保活判断，容器销毁后不发）；
    - 每轮结束发 `turn_end`；
    - 记 `ranAnyTurn`，驱动循环退出后发一条 `agent.done`（`parentAgentId` 为创建者 agent，
      `hasError` 取 `lastOutcome == Failed`，`errorMessage` 取 `lastError`）；空驱动不发。
- `agent/lib/include/agentxx/event/event_host.h`：`AgentProgress` / `AgentDone` / `EventHostProgress` /
  `EventHostDone` 注释补上 agent 会话也会发布、kind 取值与 `parentAgentId` 含义。
- `agent/test/core/test_agent_session.cpp`：新用例 12「运行进度事件」：订阅容器总线的
  `agent.progress` 与 `agent.done`，断言 token 片段拼起来含本轮正文、`turn_end` 1 条、
  `agent.done` 1 条且 `agentId` 为会话节点、`parentAgentId` 为 `root`、`hasError` false。
- `docs/zh-cn/design/index.md`、`docs/en/design/index.md`：agent 会话流程图加进度发布行，
  hostBus 主题表 `agent.progress` / `agent.done` 两行补说明。

验证：
- `windows_debug_build.bat --quick test` 编译通过（`event_host.h` 改动重编了很多文件，首次耗时较长）
- `agent_session` 224、`agent_host` 350、`boundaries` 26、`prompt_stability` 19、`subagent_tool` 199、
  `remote_agent` 425 通过
- `test_modules` 3、`summarization` 485、`session_persistence` 751、`async_work` 158、
  `event_subagent` 69、`input_delivery` 152、`session_sync` 61、`control_commands` 446、
  `async_tools` 198 通过

## 第五步：文档与注释修正

改动的文件：
- 删掉“子代理嵌套深度/并发预算”的旧说法：
  - `agent/lib/include/agentxx/event/event_host.h`（`AgentSpawn` 注释）、
    `agent/lib/include/agentxx/tools/subagent.h`（`parseSubagentBatchFromInterrupt` 参数说明）、
    `agent/lib/src/agent/agent_host.cpp`（子代理委派总线注释）；
  - `docs/zh-cn/design/index.md`（AgentHost 表行、hostBus `agent.spawn` 行、测试文件清单注释）；
  - `docs/en/design/index.md` 对应两处。
- 旧名字 `subagent_task` 改 `agentxx.agent_task`：`agent/lib/include/agentxx/middlewares/summarization.h`
  的 `doSummarizeWithLLM` 参数说明、`agent/test/core/test_summarization.cpp` 的 T17 注释。
- hostBus 主题表补上表头缺的“方向”列（中英文）。
- 项 7：用户确认 `kind=agent` 后台任务不用改，`docs/zh-cn/design/events.md` 的对应描述保持原样。

验证：
- `windows_debug_build.bat --quick test` 编译通过
- `boundaries` 26、`prompt_stability` 19、`test_modules` 3、`subagent_tool` 199、`agent_host` 350、
  `agent_session` 224、`summarization` 485 全部通过

## 第六步：agent 会话存储重构（项 4）

改动的文件：
- 新增 `agent/lib/include/agentxx/agent/session_list_db.h`、`agent/lib/src/agent/session_list_db.cpp`
  - `SessionListDb`：`{会话存储根}/list.db`，一张
    `sessions(session_id PK, title, title_source, last_active_ms, kind, agent_type)` 表，
    索引 `(last_active_ms DESC, session_id ASC)`；`exists` / `loadAll` / `upsert` / `replaceAll`，
    每次操作开临时连接，失败只记日志（内容可由会话目录扫描重建）。
  - 自由函数 `syncSessionListRow(listDb, sessionId, sessionDb)`：从会话库 meta 读回标题、标题来源、
    最近活动时间、种类、agent 类型写进索引行；`kind` 为空且 `agent_type` 非空判为 `agent`。
- `agent/lib/include/agentxx/agent/session_db.h`：`session_store_detail` 加 `kMetaAgentType`
  (`agent_type`) 与 `kMetaSessionKind` (`session_kind`)，注释补上 list.db。
- `agent/lib/src/agent/session_db.cpp`：写连接打开并领取写入方代次后调一次 `syncSessionListRow`，
  日志恢复或重放改过标题、最近活动时间时索引也跟上。
- `agent/lib/src/agent/session_store.cpp`
  - `Impl` 加 `SessionListDb listDb`（构造用 `db.rootDir()`）；
    `appendViewMessage`、`rewriteViewMessages`、`setSessionTitle` 写入后同步索引行；
    `setMetaText` 写 `agent_type` 或 `session_kind` 时同步索引行（分支改成 if/else）。
- `agent/lib/include/agentxx/agent/session_catalog.h`、`agent/lib/src/agent/session_catalog.cpp`
  - `SessionCatalog` 持有 `SessionListDb listDb_`；`listSessions`、`listSessionsPage`、
    `searchSessions` 先读 `list.db`（不存在或读不了时按目录扫描重建并尽量写回），只看 `kind` 为空的行；
    标题命中用 C++ 子串匹配，正文命中仍查 `view_message`；`listSessionsPage` 在内存里过滤、排序、切片；
    `storeBytes` 仍按会话目录统计。
- `agent/lib/include/agentxx/agent/session_store.h`：列表入口注释更新。
- `agent/lib/include/agentxx/agent/agent_host.h`、`agent/lib/src/agent/agent_host.cpp`
  - `subagentStoreRoot(parentConfig, parentSessionId)` 换成 `sessionStoreRootOf(config)`：
    只看创建者的 `enableSessionStore` 与存储根（`sessionStoreDirectory`，为空时 `getSessionsDir(dataDir)`），
    不再拼父会话 id 与 `agent/`；`spawnOneTask`、`createAgentSession`、`loadAgentSession`、
    `queryAgentSession` 冷会话分支都用这个根；一次性子代理（非同一上下文、有自己的会话库）在 meta 写
    `session_kind = subagent`。
- `agent/lib/src/agent/session_claims.cpp`、`agent/lib/include/agentxx/agent/session_claims.h`
  - 平级后 agent 会话与根会话共用同一个存储根：`claimStoreRoot` 冲突判定改为“新占整根与任何占用冲突，
    新占某个会话只与同名会话冲突”。
- 测试：
  - `agent/test/core/test_agent_host.cpp`：嵌套目录断言改平级，sameContext 改为对比存储根下的子目录集合；
  - `agent/test/core/test_agent_session.cpp`：路径断言改平级（含 id 清洗），新用例 13
    「agent 会话平级存储与全局列表」：agent 会话落 `{根}/{id}/session.db`、不在 `listSessions`、
    `list.db` 有 `kind=agent` 行，agent 会话里的 `AgentRunTool` 再建 agent 会话也落同一层、
    没有 `<id>/agent` 子目录；
  - `agent/test/core/test_async_work.cpp`：路径改平级；
  - `agent/test/core/test_session_persistence.cpp`：新用例 `testSessionListIndex`（索引写入、改名同步、
    `agent` 与 `subagent` 行不显示、分页与检索、删 `list.db` 后重建）。
- 文档：zh/en `design/index.md`（agent 会话流程图、存储路径、会话列表数据源、SQLite 持久化一节、
  数据目录示例）；`docs/zh-cn/design/events.md` async 子代理会话目录段改平级并补 list.db。

说明：
- 旧嵌套目录（`{根}/{父会话 id}/agent/...`）不读取、不迁移，与会话库旧版本直接丢弃的约定一致。
- agent 会话与根会话共用存储根，`SessionClaims` 的冲突规则随平级一起调整。

验证：
- `windows_debug_build.bat --quick test` 编译通过
- `boundaries` 26、`agent_session` 243、`agent_host` 350、`session_persistence` 777、
  `session_schema` 225、`session_admin` 55、`async_work` 158：1834 通过 0 失败
- 全量回归（event_subagent / session_sync / control_commands / input_delivery / summarization /
  subagent_tool / remote_agent / prompt_stability / test_modules / share_store / plugin_agent_runtime /
  plugin_runtime / plugin_host_mount / agent / wire_roundtrip / wire_schema）：4874 通过 0 失败
- 加前面的 1834 项，本次收尾合计 6708 通过 0 失败
- `git diff --check` 无输出

## 遗留事项

- 旧嵌套目录（`{根}/{父会话 id}/agent/...`）不读取、不迁移。
- 项 7 按用户意见不改。
