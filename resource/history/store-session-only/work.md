# 实际改动与验证

## 改动清单

### 存储层

- `agent/lib/include/agentxx/store/store_types.h` / `src/store/store_types.cpp`
  - 删除 `StoreScope` 与全部作用域函数 (`hostScope` / `sessionScope` / `agentScope`、
    `defaultScopeOf`、`sameScope` 等)。
  - `StoreRef` 只剩 `ns` + `id`; `text()` 输出 `命名空间:id`。
  - `StoreRef::parse` 改为 `std::expected<StoreRef, std::string>`: 接受 `ns:id` 与纯数字,
    `session/`、`agent/`、`host/` 前缀返回"作用域已移除"的错误文本。
- `agent/lib/include/agentxx/store/value_store.h` / `src/store/value_store.cpp`
  - 删除 `SqliteStore`、`StoreRegistry`、`NamespaceState` 与最近条目缓存。
  - `ValueStore` 主体只包 `SessionStore`: `get/put/replace/lastId(sessionId, ns, ...)`;
    新增 `pinnedSessionId` 与 `forSessionTree(sessionId)` (会话树)。
  - 没有会话库 (关闭持久化) 时用进程内副本 `MemoryStore` (32 MB 上限, 超出淘汰最旧),
    只保证本进程可见; 有会话库但写失败时 `put` 返回 0, 不退回内存。
- `agent/lib/include/agentxx/agent/session_store.h` / `src/agent/session_store.cpp`
  - 新增 `updateShareStoreItem` (只更新已存在条目; 空 = 写失败, false = 条目不存在)。
  - `addShareStoreItem` 仍是唯一的 id 分配入口 (库内 `MAX(id)+1`)。

### 事件中心

- `agent/lib/include/agentxx/event/hub.h` / `src/event/hub.cpp`
  - `EventValue` 只留 `Json value` + `bytes`; 删除 `stored` / `ref` / `preview` / `inlineValue`。
  - 删除 `Config::storeScope`; 新增 `maxRetainedBytes` (默认 32 MB)。
  - 发布不再写存储; 新增 `retainedBytes_` 与 `trimRetainedBytes()` (超出预算淘汰旧记录)。
  - `contentText(sessionId, eventName, values)` 去掉 `refs`: 超过阈值时写入**接收会话**的
    `event` 命名空间。
  - 删除 `WaitEntry::valueRefs` / `coalescedRefs` 与 `resolveValue` 的存储回读分支。

### 后台任务

- `agent/lib/include/agentxx/agent/async_work.h` / `src/agent/async_work.cpp`
  - 条目去掉 `resultRef` / `resultInline`, 只留 `resultText` / `resultPreview` / `resultBytes`。
  - 完成时不再写存储; 广播值在结果超过 2 KB 时只给预览, 投递值带全文 (投递时按接收会话转存)。
  - `entryJson` 直接给 `result` 正文; 新增 `pruneFinishedEntries()` (保留最近 100 条且
    结果正文总量不超过 32 MB, 超出从最旧的丢)。

### 调用点与会话树

- `agent/lib/src/util/share_store_offload.cpp`、`include/agentxx/util/share_store_offload.h`:
  `StoreScope` 参数改为 `sessionId`。
- `agent/lib/src/nodes/toolcall.cpp`、`src/nodes/session_context.cpp`、`src/agent/base_agent.cpp`:
  转存调用改用会话 id。
- `agent/lib/src/agent/base_agent.cpp`: `value_store` 初始化步骤只建会话库入口。
- `agent/lib/src/agent/agent_host.cpp`: 子代理统一继承 `forSessionTree(parentSessionId)`;
  删除 `storeRegistry` 与 `storeRegistries_` (`include/agentxx/agent/agent_host.h` 同步)。
- `agent/lib/src/agent/training.cpp`、`src/agent/base_agent.cpp`: 删除 `forgetSession` 调用。

### 插件接口

- `agent/lib/include/agentxx/plugin/api/plugin_api.h`: IID 换成 `agent_session3`,
  `get_share_store` / `add_share_store` 删除 `scope` 参数; VERSION / MIN_VERSION / 基线重置。
- `agent/lib/src/plugin/plugin_manager_vtable.cpp`、`include/agentxx/plugin/plugin_mount.h`:
  去掉作用域判断, 按 `session_id` + `ns` 读写。
- `agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`: `addShareStore` /
  `addShareStoreAsync` 删除 `scope` 形参。
- `agent/plugins/agentxx_javascript_engine/agentxx_javascript_engine.cpp`: JS 绑定删除 `scope`。

### 工具与提示词

- `agent/lib/src/tools/share_store.cpp`: 句柄解析改用 expected, 错误文本更新;
  `update` 在条目不存在时报"not found"。
- `agent/lib/src/tools/async_tools.cpp`: 任务结果文本不再引用 `resultRef`。
- `agent/lib/src/agent/prompt.cpp`: `agentxx_async_query` / `async_await` 的说明改为
  "结果留在任务项, 超长时投递/查询写入本会话存储"。

### 测试

- `test_share_store`、`test_event_hub`、`test_session_persistence`、`test_storage_consistency`、
  `test_subagent_bus`、`test_memgrowth`、`test_summarization`、`bench_mem_logical.h` 跟随新接口。
- `test_storage_consistency` 去掉"纯内存 share store"后端。

### 文档

- `docs/zh-cn/design/index.md`、`events.md`、`plugins.md`、`tui.md`;
  `docs/en/design/index.md`、`plugins.md`。

## 验证

### 构建

- `agent/script/windows_debug_build.bat`: `EXIT=0` (lib / client / test / benchmark 全部通过)。
- 插件: `pwsh -NoProfile -File agent/script/build_plugins.ps1` → 24/24 目标成功 (含
  `agentxx_javascript_engine`, 用的是新的共享存储接口)。

### 测试 (`agentxx_test --log-level warn`)

| 模块 | 结果 |
|---|---|
| share_store | passed=77 failed=0 |
| event_hub | passed=293 failed=0 |
| event_subagent | passed=52 failed=0 |
| async_work | passed=138 failed=0 |
| async_tools | passed=178 failed=0 |
| input_delivery | passed=140 failed=0 |
| session_persistence | passed=748 failed=0 |
| storage_consistency | passed=203 failed=0 |
| summarization | passed=485 failed=0 |
| subagent_bus | passed=19 failed=0 |
| memgrowth | passed=15 failed=0 |
| tui_tool_header | passed=179 failed=0 |
| boundaries | passed=22 failed=0 |
| config_keys | passed=223 failed=0 |
| plugins / plugin_runtime / plugin_sdk / plugin_bridge / plugin_dispatch / plugin_executor /
  plugin_resources / plugin_cleanup / plugin_point / plugin_net / plugin_broadcast /
  plugin_agent_runtime / plugin_example_runtime / plugin_example_chatbot /
  plugin_multi_mount / plugin_multi_instance | 全部 failed=0 |

上面这些模块加上 24 个插件模块里的 15 个, 在最后一次改动后同一次运行 (同一份二进制与
插件目录): **6161 条断言通过, 0 失败, `EXIT=0`**。其中共享存储/事件/后台任务相关的
核心模块合计 2772 条 (22 + 223 + 203 + 179 + 293 + 52 + 138 + 178 + 19 + 77 + 748 +
140 + 485 + 15), 插件侧合计 3389 条。`plugin_example_chatbot` 跑得久 (约 3 分钟),
单独跑: passed=268 failed=0。全量合计 **6429 条**。

### 与本改动无关的失败

- `plugin_feature`: 8 条 —— `example_feature` 插件挂载被拒
  (`register_command(echo) rejected: 本 agent 没有控制面`), 失败点全在命令注册上。
- `plugin_host_mount`: 2 条 —— 断言 `PluginManager::kInterfaceTableCount == 18`,
  而它现在是 19 (工作区里另一份未提交的控制面改动加了一张表), 与共享存储无关。
