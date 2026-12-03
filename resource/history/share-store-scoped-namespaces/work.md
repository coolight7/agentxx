# 实施记录

## 进度

- [x] 第一步：存储类型与 `ValueStore`（schema v4 + 迁移）
- [x] 第二步：写入方改用 `ValueStore`（工具输出 / 用户输入 / 注入输入 / 手动存储）
- [x] 第三步：事件值写主程序作用域，去掉事件 `ttl` / `linger`
- [x] 第四步：后台任务结果写 store，去掉任务 `linger` 与正文截断
- [x] 第五步：插件接口换新 IID、文档与英文同步
- [x] 验证：构建、重点模块测试、插件单独构建、配置键重新生成

## 第一步：存储类型与 ValueStore

- 改动文件：
  - 新增 `agent/lib/include/agentxx/store/store_types.h`、`value_store.h`、
    `agent/lib/src/store/store_types.cpp`、`agent/lib/src/store/value_store.cpp`
  - `agent/lib/include/agentxx/agent/session_store.h`、`agent/lib/src/agent/session_store.cpp`
  - `agent/lib/include/agentxx/agent/context.h`、`agent_host.h`、`agent/lib/src/agent/agent_host.cpp`
  - `agent/lib/include/agentxx/agent/config.h`、`agent/lib/src/agent/base_agent.cpp`
  - `agent/lib/include/agentxx/middlewares/middleware.h`、`agent/lib/src/middlewares/middleware.cpp`
  - `agent/benchmark/bench_mem_logical.h`、`agent/lib/src/util/diagnostics.cpp`
  - `agent/test/core/test_session_persistence.cpp`、`test_storage_consistency.cpp`
- 关键改动：
  - `StoreNamespace`（tool / call / input / event / broadcast）、`StoreScope`
    （Session / Agent / Host）、`StoreRef`（`[作用域/]命名空间:id`，纯数字按 Session / tool）。
  - `SqliteStore`（`{dataDir}/sqlite/store/host.db` 与 `sqlite/store/agent/{id}.db`）
    + `StoreRegistry`（同一路径只建一个实例）+ `ValueStore`（会话作用域走会话库，
    其余走库文件；没有后端时退回内存；每个 (作用域, 命名空间) 缓存最近 3 条，
    单值超过 8 KB 不进缓存；读未分配的 id 抛参数错误）。
  - 会话库 schema v4：`store` 表改成 `(ns, id)` 主键；v3 → v4 迁移把旧行放进 `tool`，
    迁移前备份 `session.db.bak.v3`；四个 share store 接口都带 `ns`。
  - `AgentContext::store` 取代 `MiddlewareContext::SessionShareStore` 与三个读写方法；
    `AgentConfig::sharedShareStoreContext` 删除，子代理改由
    `AgentHost::spawnOneTask` 直接继承父级 `store` 指针。
  - `BaseAgent::init` 新增 `value_store` 步骤（`middleware_context` 之后、`event_hub` 之前），
    `cleanupSession` 额外调用 `store->forgetSession`。
- 验证：`agentxx_test session_schema share_store session_persistence storage_consistency`
  （`session_schema` 121 项、`storage_consistency` 260 项、`share_store` 71 项、
  `session_persistence` 748 项全部通过）。

## 第二步：写入方改用 ValueStore

- 改动文件：
  - `agent/lib/include/agentxx/util/share_store_offload.h`、`agent/lib/src/util/share_store_offload.cpp`
  - 调用点：`agent/lib/src/nodes/toolcall.cpp`、`agent/lib/src/nodes/session_context.cpp`、
    `agent/lib/src/agent/base_agent.cpp`、`agent/lib/src/agent/training.cpp`、
    `agent/lib/src/agent/async_work.cpp`
  - `agent/lib/src/tools/share_store.cpp`、`agent/lib/src/agent/prompt.cpp`
  - `agent/test/core/test_share_store.cpp`、`test_input_delivery.cpp`、`test_summarization.cpp`、
    `test_subagent_bus.cpp`、`test_memgrowth.cpp`
- 关键改动：
  - `offloadShareStoreIfOversized` / `offloadToolResultIfOversized` 增加作用域与命名空间参数；
    工具输出写 `Session` / `Call`，用户输入与注入输入写 `Session` / `Input`。
  - `agentxx_share_store` 的 `id` 参数接受句柄 `[作用域/]命名空间:id`，`new` 返回
    `{"id": N, "ref": "tool:N"}`；`get` 支持取回 `event:<id>` 等其它命名空间；
    空 id、非法句柄、未分配的 id 都按参数错误拒绝。
  - 取回提示文本改成句柄形式（`call:7` / `input:3` / `event:12`），`prompt.cpp`
    与工具参数说明同步。
- 验证：`share_store`（71 项）、`input_delivery`（140 项）、`summarization`（485 项）通过。

## 第三步：事件值写主程序作用域

- 改动文件：
  - `agent/lib/include/agentxx/event/hub.h`、`agent/lib/src/event/hub.cpp`
  - `agent/lib/src/agent/assembly_snapshot.cpp`（快照去掉 `linger_ms`）
  - `agent/test/core/test_event_hub.cpp`、`test_event_subagent.cpp`
- 关键改动：
  - `EventDefineSpec` 删除 `ttl` / `linger`；事件记录不再按时间回收，只在
    `maxEvents` 满时淘汰最旧的已结束记录（新增 `eventsEvicted` 统计）。
  - `EventValue{stored, ref, preview, bytes}`：达到 `contentLimitLength` 的值写
    `Config::storeScope`（默认主程序作用域）的 `event` 命名空间，记录里只留引用与预览；
    `contentText` 能按引用直接给取回提示（单值已存过时不写第二份）。
  - 后台工具任务（`kind=tool`）的结果正文由工具执行层决定，事件中心不再二次转存。
- 验证：`event_hub`（294 项）、`event_tools`（97 项）、`event_delivery`（62 项）、
  `event_subagent`（52 项）通过。

## 第四步：后台任务结果写 store

- 改动文件：
  - `agent/lib/include/agentxx/agent/async_work.h`、`agent/lib/src/agent/async_work.cpp`
  - `agent/lib/src/tools/async_tools.cpp`
  - `agent/lib/src/plugin/plugin_manager_runtime_config.cpp`
  - `agent/client/include/agentxx-client/config_loader.h`、`agent/client/src/config_loader.cpp`、
    `agent/client/main.cpp`
  - `agent/plugins/agentxx_chatbot/agentxx_chatbot.cpp`
  - `agent/test/core/test_async_work.cpp`、`test_async_tools.cpp`、`test_config_keys.cpp`、
    `agent/test/plugin/test_plugin_agent_runtime.cpp`
- 关键改动：
  - `AsyncWorkSpec` / `AsyncWorkEntry` 删除 `lingerMs` / `resultMaxBytes` /
    `lingerDeadlineSteadyMs` / `resultText`，改存 `resultRef` / `resultPreview` /
    `resultBytes`；去掉按时间清扫（`sweepLingerLocked`）。
  - `finishEntry` 在取任务表锁之前把正文写进共享存储（主程序作用域的 `event` 命名空间），
    条目只留引用、预览与字节数；没有存储后端时保留不超过 2 KB 的内存副本。
  - 结果事件：工具结果带工具层给出的全文（工具层说了算），子代理回答小结果内联、
    大结果只给 `resultRef` / `resultPreview` / `resultBytes`；正文内联时不再重复给预览。
  - `listJson` 先按提交序号取最新的若干条，再按提交顺序输出（`async-10` 不会挤掉新任务）。
  - 配置：删除 `async_work.linger_ms` 与 `async_work.result_max_bytes`
    （`AgentConfig`、客户端解析、快照、`config-keys.md` 与 `config-keys.json` 同步）。
  - `agentxx_chatbot` 在 `result` 为空时退回 `resultPreview`。
- 验证：`async_work`（138 项）、`async_tools`（178 项）、`config_keys`（223 项，
  重新生成后通过）通过。

## 第五步：插件接口与文档

- 改动文件：
  - `agent/lib/include/agentxx/plugin/api/plugin_api.h`、
    `agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`、
    `agent/lib/include/agentxx/plugin/plugin_mount.h`、
    `agent/lib/src/plugin/plugin_manager_vtable.cpp`
  - `agent/plugins/agentxx_javascript_engine/agentxx_javascript_engine.cpp`
  - `agent/lib/src/plugin/builtin_tool_renderers.cpp`
  - 文档：`docs/zh-cn/design/events.md`、`index.md`、`plugins.md`、`tui.md`、
    `config-keys.md`（生成物）、`docs/en/design/index.md`、`docs/en/design/plugins.md`
  - `TODOS.md`（删除已完成的条目）
- 关键改动：
  - 会话接口表换新 IID `agentxx_agent_session2`（`agent_session2`，VERSION 1，四件套按新布局重置），
    `get_share_store` / `add_share_store` 增加 `scope` 与 `ns` 参数；
    kit 的 `addShareStore` / `addShareStoreAsync` 尾部追加可选参数。
  - JS 引擎的 `getShareStore` / `addShareStore` 接受可选的 `scope` / `ns`。
  - 工具行折叠内容：句柄形态（`call:7`）原样显示，纯数字仍写 `#7`；`new` 优先取结果里的 `ref`。
  - 文档补“共享存储与句柄”一节（作用域、命名空间、库文件位置、缓存与生命周期）、
    会话库 `store` 表结构与会话表新 IID、任务表与事件记录的时限说明。
- 验证：`boundaries`（22 项）、`tui_tool_header`（179 项）、`client_plugins`（945 项）、
  `assembly_snapshot`（38 项）、`memgrowth`（15 项）通过。

## 验证汇总

- 构建：`agent/script/windows_debug_build.bat`，`EXIT=0`（最终一次编译基于已提交的源码）。
- 重点模块（最终二进制）：`boundaries` 22、`config_keys` 223、`session_schema` 121、
  `storage_consistency` 260、`tui_tool_header` 179、`event_hub` 294、`async_work` 138、
  `async_tools` 178、`share_store` 71、`session_persistence` 748、`input_delivery` 140、
  `summarization` 485，合计 2859 项全部通过。
- 全量跑（`-f`）：前 40702 项通过，在 `plugin_feature` 停下；后面 19 个模块单独跑（3470 项）
  只有 `plugin_host_mount` 失败。两个失败都与本次改动无关：
  - `plugin_feature`：`example_feature` 在 `mount` 里注册命令，测试夹具没有注入控制面，
    `register_command` 按“本 agent 没有控制面”拒绝，整个挂载失败（控制面已经在 HEAD 里）；
  - `plugin_host_mount`：测试硬编码 18 张接口表，而 `kInterfaceTableCount` 已是 19
    （控制面新增 `agentxx_agent_control`），清单里也少了这张表。
- 插件：`agent/script/build_plugins.ps1` 全部 ok（77.3s）；`plugins` 723 项、`plugin_*`
  各模块（除上面两个现有失败）通过。
- 配置键：`AGENTXX_UPDATE_CONFIG_KEYS=1 agentxx_test config_keys` 重新生成
  `agent/schema/config-keys.json` 与 `docs/zh-cn/design/config-keys.md`（键数 73 → 71）。

## 遗留事项

- 广播值不转存（本次决定），以后需要时再挂存储钩子。
- `Host` 作用域暂不做跨进程写租约。
- 任务条目只增不减，后续按需加条数上限。
- 事件记录仍只在内存，不做跨重启回放。
- 英文文档只同步了共享存储、会话表 IID 与工具说明三处，其余章节仍落后于中文。
