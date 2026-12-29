# 实施记录

## 进度
- [x] 第一步：删 `async_work.session_store` 配置键与 `AsyncWorkSpec` 存储字段
- [x] 第二步：子代理会话存储跟随创建者主会话开关
- [x] 第三步：会话 id 回传与 `session_id` 续跑参数（工具层 + 解析）
- [x] 第四步：`spawnOneTask` 续跑分支
- [x] 第五步：`agentxx_async_run` 去掉子代理特化并支持后台直派
- [x] 第六步：更新测试
- [x] 第七步：更新中英文文档与生成物

## 第一步：删配置键与后台任务存储字段
- 配置与客户端：`config.h` 删 `asyncWorkSessionStore`；`config_map.h` 删键常量；
  `config_loader.h` / `config_loader_sections.cpp` / `main.cpp` 删 `async_work.session_store`；
  `plugin_manager_runtime_config.cpp` 删 `asyncWork.sessionStore` 解析；
  `assembly_snapshot.cpp` 删字段与渲染。
- 后台任务：`async_work.h` 删 `AsyncWorkSpec::sessionStore/sessionStoreDir/sessionStoreRoot`；
  `async_work.cpp` 删提交时的存储根计算、提交时 claim、`finishEntry` 的 `releaseClaim` 与释放。
- 插件：`plugin_api.h` 保留 `session_store` 字段位置并标为忽略；
  `agent_plugin_kit.h`、`plugin_vtable_runtime.cpp`、`js_engine_agent_bridge.cpp` 删读写。
- 验证：构建通过；`subagent_tool`、`async_tools`、`event_subagent` 首轮全过。

## 第二步：子代理会话存储跟随创建者主会话开关
- `agent_host.cpp` 新增 `subagentStoreRoot(parentConfig, parentSessionId)`：创建者
  `enableSessionStore` 为 false 或父会话 id 为空时返回空；目录 =
  `{sessionStoreDirectory 或 dataDir/sqlite/sessions}/{清洗后的父会话 id}/agent`。
- `spawnOneTask` 在 `applyAsyncWorkOverrides` 之后设置子代理的 `enableSessionStore` 与
  `sessionStoreDirectory`；同上下文模式与创建者未开存储时关掉并清目录。
- `makeSubagentConfig` 仍先清掉父配置的会话存储（注释已更新）。
- 验证：`async_work` 的存储用例改写为按创建者配置开存储。

## 第三步：会话 id 回传与 `session_id` 续跑参数
- `SubagentTask` 增 `resumeSessionId`；`RespSubagentBatchItem` 增 `sessionId`（在 `agentId` 后）。
- `subagent.h` 新增 `renderSubagentSessionFooter`；`buildSubagentResumeValues`：
  正常结果有会话 id 时末尾附 `\n\n[subagent session: <id>]`，错误对象多 `sessionId` 键。
- `parseSubagentBatchFromInterrupt`：`tasks[]` 与单发格式都读 `session_id` → `resumeSessionId`。
- `SubAgentManagerTool`：`parseTask` 读 `session_id`；`modelCall` 清空 `task.sessionId`
  （执行层注入的调用会话 id 不当同上下文）；校验带 `session_id` 时必须有 `message`、
  不能带 `messages`；中断参数转发 `session_id`。
- `prompt.cpp`：`agentxx_subagent` 说明与 `session_id` 参数描述改成续跑口径。
- 验证：`subagent_tool` 186 项全过（新增校验/转发/footer 用例）。

## 第四步：`spawnOneTask` 续跑分支
- 校验：同上下文 + 续跑冲突、未开存储、会话库 `session.db` 不存在，三种情况都返回错误响应。
- `subagentSessionId = resumeSessionId`；`TurnRequest` 走 `UserText` 追加本次 `message`，
  新建仍走 `Messages`。
- 响应（成功/失败/取消/未处理中断/异常）在会话库文件存在时带 `sessionId`。
- `async_work.cpp`：`kind=agent` 任务收尾时把会话标识行追加到结果正文。
- 验证：`agent_host` 337 项全过（新增 `test_host_subagent_session_store_and_resume`：
  写库、续跑恢复历史、不存在/未开存储/冲突报错、后台工具路径结果与会话行）。

## 第五步：`agentxx_async_run` 去掉子代理特化
- `async_tools.cpp`：删 `toolName == "agentxx_subagent"` 分支，统一 `kind=Tool` 提交。
- `subagent.cpp`：参数带 `kAsyncWorkIdArg` 时不经 `requestInterrupt`，直接
  `parseSubagentBatchFromInterrupt` + 总线 `request(Topic::Subagent)` + `buildSubagentResumeValues`；
  总线无响应时每个任务写一条错误对象。取消令牌取 `getSessionCancelToken`。
- `prompt.cpp`：`agentxx_async_run` 的说明与 `tool`/`label` 参数描述去掉子代理特化措辞。
- 验证：`async_tools` 198 项全过；`agent_host` 的后台工具路径用例通过。

## 第六步：测试
- 改动：`test_subagent_tool.cpp`、`test_async_tools.cpp`、`test_async_work.cpp`、
  `test_config_keys.cpp`、`test_plugin_agent_runtime.cpp`、`test_agent_host.cpp`。
- 首轮：`event_subagent` 68 过、`async_work` 155 过 2 挂、`async_tools` 198 过、
  `subagent_tool` 186 过、`agent_host` 337 过。两处失败是改写后的断言误以为
  `storeOwnersJson()` 为空（根 agent 自己开了存储时会占整根），已改为按会话后缀检查。
- 回归（第一批，共 11960 项全过）：`boundaries`、`state_machine`、`assembly_snapshot`、
  `config_validation`、`config_keys`、`prompt_stability`、`plugin_runtime`、`event_subagent`、
  `async_work`（158）、`async_tools`、`subagent_bus`、`subagent_tool`、`agent_host`（341）、
  `session_persistence`、`input_delivery`、`fake_provider`、`session_admin`、
  `prompt_stability_io`、`prompt_cache_prefix`、`plugin_agent_runtime`、`summarization`、`agent`。
- 回归（第二批，共 1858 项全过）：`observability`、`storage_consistency`、`event_delivery`、
  `feature_points`、`event_bridge`、`local_host_runtime`、`remote_agent`、`permission`、
  `session_sync`、`shutdown_stages`、`cancel`、`race_guards`、`message_supplement`、
  `checkpoint_store`、`usage_ledger`、`toolcall_parallel`、`jsonl_mode`。

## 第七步：文档与生成物
- 生成物：带 `AGENTXX_UPDATE_CONFIG_KEYS=1` 跑 `config_keys` 重生成
  `agent/schema/config-keys.json`（count 67）与 `docs/zh-cn/design/config-keys.md`（删 `async_work.session_store`）。
- 中文文档：`index.md`（子代理工具行、后台任务段、统一轮次段、子代理流程图与要点、
  §7 claim 说明、用量段）、`events.md`（工具表、§8 kind 说明与示意代码、`会话写入磁盘` 条目重写、
  8.1/8.2 释放说明、测试表）、`plugins.md`（`submit_async_work` 参数、`asyncWork` 配置行）、
  `configuration.md`（服务端配置行）。
- 英文文档：`docs/en/design/index.md`（对应段落与流程图）、`configuration.md`。
- 行尾：对 `git diff --name-only HEAD`（排除 third_party）与任务记录文件逐字节检查，无 CR、无 BOM。
- 收尾时改了 `subagent.cpp` 两处注释错字与 `events.md` 一个全角括号，并重跑了一次
  `--quick lib test` 确认仍能编译。

## 遗留事项
- 续跑时同一子代理会话被占用（claim 拒绝）没有单独的自动化用例；如需可在
  `test_agent_host.cpp` 补一个并发续跑用例。
- 仓库没有删除会话的入口，子代理会话目录只能随父会话目录一起删除；如需单独清理要另做功能。
