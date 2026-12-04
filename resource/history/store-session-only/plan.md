# 实施计划: 共享存储只属于会话

## 1. 现状调查

### 1.1 三个存放地点

| 作用域 | 路径 | 谁写 | 谁读 |
|---|---|---|---|
| Session | `{dataDir}/sqlite/sessions/{sid}/session.db` 的 `store` 表 | 工具输出转存 `nodes/toolcall.cpp:794`、后台工具任务 `agent/async_work.cpp:477`、事件投递 `event/hub.cpp:1163`、会话上下文 `nodes/session_context.cpp:173`、`agentxx_share_store` 工具 | 同名工具的 `get` 分支 |
| Agent | `{dataDir}/sqlite/store/agent/{agentId}.db` | 插件 `plugin_manager_vtable.cpp:4107`（`scope=agent`）、事件中心 `hub.cpp:599` 的默认作用域分支 | 插件 `:4063` |
| Host | `{dataDir}/sqlite/store/host.db` | 事件值 `hub.cpp:599`、后台任务结果 `async_work.cpp:1187` | `hub.cpp:1183`、`async_work.cpp:1680`、`plugin_manager_vtable.cpp:4063` |

### 1.2 库文件的生命周期

- `SqliteStore`（`store/value_store.cpp:45` 建表、`:170` host.db、`:186` agent 库）
  懒打开，`openTried_` 一次失败后本进程不再重试。
- `StoreRegistry`（`store/value_store.h:68`）按 `dataDir` 在 `AgentHost` 里只建一份
  （`agent_host.cpp:391`），同一进程的多个 agent 共用 `SqliteStore` 对象。
- 两个库都只有 `store(ns, id, value)` 一张表，`ValueStore` 没有删除接口，
  `hub.cpp:324-325` 淘汰事件记录时不删值，`AsyncWorkManager::entries_` 里已完成的任务
  从不清理 —— 所以两个库只增不减。
- 会话库相反：随会话目录一起删除，是有界的。

### 1.3 id 与缓存

- `ValueStore::put` 用内存里的 `state.lastId + 1` 取号（`value_store.cpp:363` 起），
  `NamespaceState.lastId`（`value_store.h:94`）每个 `ValueStore` 一份，
  而后端按 agentId 共享 —— 同进程两个同名 agent（都叫 `root`）会互相覆盖 id。
- 写入用 `ON CONFLICT(ns,id) DO UPDATE`（`value_store.cpp:117`），重复 id 静默覆盖。
- `NamespaceState.recent` 缓存 3 条，命中后不回库，没有跨进程失效。

### 1.4 会话库已有的取号入口

`SessionStore::addShareStoreItem`（`session_store.cpp:2070`）在一条 INSERT 里用
`(SELECT COALESCE(MAX(id),0)+1 FROM store WHERE ns=?)` 取号，再按 rowid 读回 id；
`shareStoreLastId`（`:1974`）只查 `MAX(id)`。会话库有写租约，写者只有一个进程。

### 1.5 子代理

- 子代理有自己的 `AgentContext`，`sessions->sessionStore` 为空（`agent_host.cpp:1290` 附近注释），
  所以 `BaseAgent::init` 建出的 `ValueStore` 没有会话库，只能写进程内存。
- `sameContext` 模式下才继承父级 `store`（`agent_host.cpp:1308` 附近），其余模式子代理
  自己写内存。子代理结果文本回到父会话后，其中的 `call:3` 句柄在父会话里解析不到
  （如果父会话自己也有 `call:3`，会取到另一段内容）。

### 1.6 插件接口

`agentxx_agent_session2`（`plugin_api.h:648` 起）的 `get_share_store` / `add_share_store`
带 `scope` 参数（`session` / `agent` / `host`）；kit 封装在
`agent_plugin_kit.h:964`、`:2017`；JS 引擎在 `agentxx_javascript_engine.cpp:5966`、`:7840`。

## 2. 设计

### 2.1 句柄与作用域

- 删除 `StoreScope` 及其全部函数（`toText(Kind)`、`parseScopeKind`、`defaultScopeKindOf`、
  `defaultScopeOf`、`sameScope`、`sessionScope` / `agentScope` / `hostScope`）。
- `StoreRef` 只剩 `{StoreNamespace ns; size_t id;}`，`text()` 输出 `命名空间:id`
  （`tool:3` / `call:7` / `event:12`），与今天会话作用域的输出完全一致。
- `StoreRef::parse` 改成 `std::expected<StoreRef, std::string>`：
  - `命名空间:id` 正常解析；纯数字按 `tool` 解析；
  - 带 `session/` / `agent/` / `host/` 前缀时返回明确错误
    （"作用域已移除，直接用 `命名空间:id`"），旧文本不会变成看不懂的语法错误。

### 2.2 ValueStore 只包会话库

- 构造参数只剩 `std::shared_ptr<SessionStore>` 与 `std::string pinnedSessionId`。
- 方法签名带会话 id：`get(sid, ns, id)`、`put(sid, ns, value)`、
  `replace(sid, ns, id, value)`、`lastId(sid, ns)`；`pinnedSessionId` 非空时忽略传入的 sid
  （会话树场景，见 2.3）。
- 实现直接转调 `SessionStore::getShareStoreItem` / `addShareStoreItem` /
  `updateShareStoreItem` / `shareStoreLastId`；id 由库内分配，不再有内存计数器。
- 没有会话库（关闭持久化）时用进程内副本：只保证本进程可见，id 从 1 开始。
  有会话库但写失败（磁盘满 / 写租约被别人持有）时 `put` 返回 0，不退回内存
  （否则同一个 id 可能对应两份内容）。
- 删除：`SqliteStore`、`StoreRegistry`、`NamespaceState`、`recent` 缓存、
  `forgetSession`、`recentSnapshot`、`AgentHost::storeRegistry` 与 `storeRegistries_`。
- `forSessionTree(sid)`：返回共享同一 `SessionStore`、`pinnedSessionId = sid` 的新实例
  （子代理用）。

### 2.3 会话树共用一个库

- 子代理创建时（`agent_host.cpp` 子代理上下文那段）把父级 store 换成
  `requestCtx->store->forSessionTree(parentSessionId)`；父级没有 store 时保持为空。
  原来只在 `sameContext` 下继承，现在所有子代理都继承，id 空间与会话一致。
- 这样 `toolcall.cpp:794` 传子代理自己的 `sessionId` 时，实际写入的是父会话的库；
  子代理结果文本里的 `call:3` 在父会话可读，子代理自己也能读（同一个 `SessionStore`）。
- `sameContext` 模式本来就与父会话同 session id，行为不变。

### 2.4 事件中心

- `Config` 删 `storeScope`；`EventValue` 删 `stored` / `ref` / `preview`，只留
  `Json value` 与 `size_t bytes`（正文就在记录里，投递时再决定是否转存）。
- 发布（`hub.cpp:590-630`）不再写存储：直接 `history.push_back({value, bytes})`，
  累加 `retainedBytes_`。
- 保留预算：`kRetainedBytes`（32 MB）。超过时按"最旧的已结束记录优先"淘汰整条记录
  （沿用 `hub.cpp:300-330` 的淘汰循环），淘汰同时扣减字节数；没有已结束记录时淘汰最旧一条
  并记一次警告。
- 投递（`contentText`，`hub.cpp:1113`）：
  - 参数只剩 `(sessionId, eventName, values)`，删 `refs`、`singleStoredValue`、`hintOf`；
  - 后台工具任务的结果仍不二次转存（保持 `isAsyncResultEvent && asyncValuesAreToolKind` 分支）；
  - 文本超过 `contentLimitLength` 时调 `offloadShareStoreIfOversized(ctx, sessionId, Event, ...)`，
    写入**接收会话**的库，文本里给 `event:<id>`。
- `dispatchValue` 去掉 `ref` 参数；`WaitEntry::valueRefs` 删除；`resolveValue` 删除
  （记录里就是正文），事件查询工具直接用 `value.value`。

### 2.5 后台任务

- `AsyncWorkEntry` 删 `resultRef` / `resultPreview` / `resultInline`，只留 `resultText`
  与 `resultBytes`（正文只有一份来源：任务项）。
- 完成时不再写存储。两段内容分开构造：
  - **投递值**（交给创建者会话 / 查询方）：带全文 `content`，由
    `EventHub::contentText` 在投递时按接收会话转存；
  - **广播值**（`postValue` 给插件 / 外部订阅者）：正文不超过 2 KB 时给全文，
    超过时只给 `resultPreview` + `resultBytes`（不再有 `resultRef`）。
- `agentxx_async_query` 读任务结果：正文超过阈值时写入**请求方会话**的库，返回
  `event:<id>` 句柄；同一任务被不同会话查询时各自写各自的一份。
- 保留：任务项按"最近 100 条已结束 + 总字节 32 MB"清理，清理时连同 `resultText` 一起释放
  （现在 `entries_` 从不清理，是另一个只增不减的地方）。
- `listJson` 去掉 `resultRef`，保留 `resultPreview` / `resultBytes` / `hasResult`。

### 2.6 工具输出

`offloadToolResultIfOversized` / `offloadShareStoreIfOversized`
（`util/share_store_offload.h`）把 `StoreScope` 参数换成 `sessionId`；其余逻辑不变
（按行截断、`call:<id>` 提示、失败时返回原文）。

### 2.7 插件接口

- 表 IID 换成 `agentxx_agent_session3`（删参数属于改签名，按规则必须换 IID），
  `VERSION` / `MIN_VERSION` 重置为 1，`BASELINE_SIZE` 重置为完整布局。
- `get_share_store(host, agent, session_id, ns, id, cb, ud, err)`；
  `add_share_store(host, agent, session_id, ns, content, cb, ud, err)`。
- `PluginMount::getShareStore` / `addShareStore`（`plugin_manager_vtable.cpp:4025`）
  删作用域判断，直接按 `session_id` 走 `ctx->store`。
- kit（`agent_plugin_kit.h:964`、`:2017`）删 `scope` 形参；JS 引擎删 `scope` 参数
  （脚本里原来的 `scope` 位置改为 `ns`）。
- 同步改 `boundaries` 的表清单/签名校验、`docs/zh-cn/design/plugins.md` 的接口表。

### 2.8 诊断

`diagnostics.cpp` 去掉共享库路径/条目统计，保留会话库统计；`AgentHost` 不再有
`storeRegistry` 相关输出。

## 3. 删除清单

| 删除 | 位置 |
|---|---|
| `SqliteStore`、`StoreRegistry` | `store/value_store.h`、`store/value_store.cpp` |
| `StoreScope` 与作用域函数 | `store/store_types.h`、`store/store_types.cpp` |
| `store/host.db`、`store/agent/*.db` 的创建与读取 | 同上 |
| `EventHub::Config::storeScope`、`EventValue::stored/ref/preview`、`resolveValue` | `event/hub.h`、`event/hub.cpp` |
| 任务项的 `resultRef` / `resultInline` | `agent/async_work.h`、`agent/async_work.cpp` |
| 插件接口的 `scope` 参数（`session2` → `session3`） | `plugin/api/plugin_api.h` 等 |
| `AgentHost::storeRegistry` / `storeRegistries_` | `agent/agent_host.h`、`agent/agent_host.cpp` |

## 4. 兼容与升级

| 对象 | 处理 |
|---|---|
| 旧 `store/host.db`、`store/agent/*.db` | 不再读写；文件留着不删，发布说明写一句可自行删除 |
| 旧句柄 `host/call:7`、`agent/event:3` | 解析时返回明确错误，提示用 `命名空间:id` |
| `event:12` 句柄 | 语义变为"本会话的 event 12"；投递到哪个会话就写在哪个会话 |
| 插件 | 改用 `agent_session3`；用 `scope` 参数的脚本要改成 `ns` 一个参数 |
| 配置 | 不新增键；预算用代码常量，需要可调时再加 `event.retain_bytes` |
| 会话库 schema | 不变（v4，`store` 表结构本来就够用） |

## 5. 分步实施

1. `store_types.{h,cpp}`：删作用域，`StoreRef` 只留 `ns:id`，`parse` 返回 expected。
2. `value_store.{h,cpp}`：只包会话库 + `pinnedSessionId`，删两个后端类。
3. `util/share_store_offload.{h,cpp}` 与全部调用点：`StoreScope` → `sessionId`。
4. `event/hub.{h,cpp}`：发布不写库、投递时写接收会话、保留预算、删 `refs` 与 `resolveValue`。
5. `agent/async_work.{h,cpp}`：结果留在任务项、投递/查询时写入、任务项清理。
6. `agent/agent_host.{h,cpp}`：子代理按会话树继承、删 `storeRegistry`；
   `agent/base_agent.cpp` 的 `value_store` 步骤改简单。
7. `plugin/api/*`、`plugin_manager_vtable.cpp`、kit、JS 引擎：`session3` 与删参数。
8. `tools/share_store.cpp`：解析改 expected，错误文本更新。
9. 诊断与文档；测试跟着改。

## 6. 测试

| 模块 | 关注点 |
|---|---|
| `share_store` | 句柄只有 `ns:id`；`host/`、`agent/` 前缀报明确错误；id 由会话库分配；并发 put 不重号 |
| `event_hub` | 发布不产生库文件；投递到会话后 `event:<id>` 可读；两个会话各自一份；预算淘汰 |
| `async_work` | 结果留在任务项；投递到创建者会话可读；另一个会话查询时写入自己的库；任务项清理 |
| `session_persistence` | `lastId` 从会话库读；会话删除后句柄不可读 |
| `storage_consistency` | 不再出现 `sqlite/store/` 目录 |
| `plugin_feature` / `plugin_host_mount` | 接口表 `session3` 签名与 `boundaries` 校验 |
| 新增 | 子代理工具输出句柄在父会话可读；跑一轮后 `sqlite/store/` 不存在 |

## 7. 风险

| 风险 | 处理 |
|---|---|
| 一个会话树里父会话与子代理写同一个库 | 同一个 `SessionStore` 对象 + 其内部 mutex，单进程内串行 |
| 会话库写失败（磁盘满 / 没有写租约） | `put` 返回 0，文本保持原样，不再产生取不到的句柄 |
| 事件值留在内存 | 32 MB 预算 + 淘汰最旧记录；不再有磁盘增长 |
| 大任务结果在投递值与广播值里各留一份 | 广播值超过 2 KB 只给预览；任务项保留一份正文，按数量与字节清理 |
| 旧句柄失效 | 文档与错误文本说明；`call:`/`tool:`/`input:` 语义不变 |
