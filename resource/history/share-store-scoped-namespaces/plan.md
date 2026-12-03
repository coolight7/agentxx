# 计划：共享存储作用域、命名空间与去除存活时间限制

## 1. 背景

现在有三类"值"会因为时间到了被丢掉，或者只能短暂保存：

- 后台任务条目在任务结束后只保留 `async_work.linger_ms`（默认 5 分钟），
  正文还被 `async_work.result_max_bytes`（默认 8192 字节）截断；
- 事件记录在 `endEvent` 之后只保留 `linger`（默认 60 秒），
  没有结束的事件虽然有 `ttl`（默认 0 = 不限），但值整份放在内存里；
- 广播频道的当前值没有时间限制，但它和事件记录里的值一样是整份内存副本，
  大载荷会一直占着。

这三处的问题不是"值应该活多久"，而是"值放在哪里"。只要正文还在内存里，
去掉时间限制只是把"到点释放"换成"进程内一直占着"；反过来，把正文放进
可长期保存的 share store，内存里只留引用，时间限制才有条件去掉。

同时，share store 现在只有一条 `store(id, value)` 表，所有写入方共用一个 id 空间：
`agentxx_share_store` 手动存储、工具输出压缩、用户输入压缩、注入输入压缩、
事件内容转存无法区分。本次把 share store 改成"作用域 + 命名空间 + id"，
作用域在写入时单独指定（不跟命名空间绑定），为以后跨 session、跨 agent、
跨进程共享同一份 call / event 留出位置。

## 2. 现状调查

### 2.1 各类值现在放在哪里、活多久

| 数据 | 存放位置 | 现在的存活时间 | 回收者 |
|---|---|---|---|
| 后台任务条目 | `AsyncWorkManager::entries_`（内存） | 运行中 + 结束后 `async_work.linger_ms`（默认 300000 ms） | `sweepLingerLocked()`，每次 `submit()` 扫一遍（`async_work.cpp:558`、`661`） |
| 后台任务结果正文 | `AsyncWorkEntry::resultText`（内存） | 同上 | 同上；写入前按 `async_work.result_max_bytes`（默认 8192 B）截断（`async_work.cpp:1211`） |
| 后台任务结果事件值 | 事件 `agentxx.agent.async.done` 的 `history` | 未结束一直保留（最多 `historyLimit` 8 条）；结束后 60 s | `sweepExpired()`（`hub.cpp:1651`）、256 条记录预算（`hub.cpp:261`） |
| 事件值 | 事件记录的 `history` | `ttl` 默认 0（不自动过期）；结束后 60 s | 同上 |
| 事件镜像到广播的值 | `BroadcastRegistry::latest` | 到 `endEvent` 为止 | `endEvent` → `BroadcastRegistry::end`（`hub.cpp:698`） |
| 广播频道当前值 | `BroadcastRegistry::latest` | 没有时间限制 | 频道删除 / 插件卸载 / `end` 清空 / 进程退出 |
| share store 条目 | 会话库 `session.db` 的 `store` 表 | 与会话库同寿命 | 只有删除会话目录 |
| share store 内存副本 | `MiddlewareContext::shareStore`（每会话 LRU 3 条；无持久化时是全量 map） | 会话状态清理前 | `cleanupSession()` / 进程退出 |

补充事实：

- 事件值不按会话分：`EventHub::publishValueEx` 不带 session，`originSession`
  只记录首次创建事件的会话。真正选择"存进哪个会话"的只有投递时的
  `EventHub::contentText(sessionId, ...)`。
- 事件值的 1 MB 硬上限（`EventHub::Config::valueHardBytes`）和 2 K 字符的转存阈值
  只在发布与投递时生效；记录里的 `history` 一直保存完整 Json。
- 同一个后台任务正文最多同时存在三份：`entry.resultText`（截断 8 KB）、
  事件值 `content`（完整）、广播频道 `latest`（完整）；投递文本还可能再往
  接收会话的 store 写第四份（`contentText` → `offloadShareStoreIfOversized`）。
- 广播没有过期逻辑：`cache: latest` 的频道只要不结束、不删除，就一直占着一份载荷。
  插件卸载时由 `removeChannelsOwnedBy` 清掉。

### 2.2 存储核心（文件 → 函数）

| 文件 | 现状 |
|---|---|
| `agent/lib/include/agentxx/agent/session_store.h` | `kSchemaVersion = 3`（第 61 行）；`getShareStoreItem` / `setShareStoreItem` / `addShareStoreItem` / `shareStoreLastId`（第 320~335 行） |
| `agent/lib/src/agent/session_store.cpp` | `kSessionSchema` 里的 `store(id INTEGER PRIMARY KEY, value TEXT)`（第 70 行）；`applyMigrationStep`（第 622 行，当前只有 1~3 步）；share store 四个实现（第 1931~2020 行） |
| `agent/lib/include/agentxx/middlewares/middleware.h` | `MiddlewareContext::SessionShareStore`（第 429 行）：`LruCache<size_t, string> cache{3}` + `lastId`；`shareStore` 按 sessionId 存（第 510 行）；三个读写方法（第 642~651 行） |
| `agent/lib/src/middlewares/middleware.cpp` | `shareStoreState`（第 262 行）、`checkShareStoreId`（第 279 行）、`ensureShareStoreItemCached`（第 296 行）、`get/set/add`（第 315~370 行）、`cleanupSession`（第 377 行） |
| `agent/lib/include/agentxx/util/share_store_offload.h` / `src/util/share_store_offload.cpp` | `ShareStoreOffload{offloaded, storeId, text}`；`offloadShareStoreIfOversized` 与 `offloadToolResultIfOversized`；提示文本 `kOffloadHintPrefix` |
| `agent/lib/include/agentxx/agent/config.h` | `sharedShareStoreContext`（第 392 行，同上下文子代理桥接）；`asyncWorkLingerMs`（第 554 行）；`asyncWorkResultMaxBytes`（第 557 行） |

### 2.3 写入方

| 位置 | 写入内容 | 现在的 id 空间 |
|---|---|---|
| `agent/lib/src/tools/share_store.cpp` `SessionShareStoreTool::execute_async` | 模型手动 `new` / `update` | 会话 / 单一 id 空间 |
| `agent/lib/src/nodes/toolcall.cpp` `finalizeToolCall` | 前台工具输出超过阈值 | 同上 |
| `agent/lib/src/agent/async_work.cpp` `runToolWork` | 后台工具输出超过阈值 | 同上 |
| `agent/lib/src/agent/base_agent.cpp` `runTurnAsync`（第 1690 行附近） | 用户输入超过 `userInputSummaryLimitLength` | 同上 |
| `agent/lib/src/nodes/session_context.cpp` `contextTextForInjectedInput` | 注入输入超过同一阈值 | 同上 |
| `agent/lib/src/event/hub.cpp` `contentText`（第 1013 行） | 投递文本超过 `contentLimitLength` | 接收会话 / 单一 id 空间 |
| `agent/lib/src/agent/async_work.cpp` `finishEntry`（第 1126 行） | 结果正文进事件值（完整）与 `resultText`（截断） | — |

### 2.4 读回方

| 位置 | 现状 |
|---|---|
| `agent/lib/src/tools/share_store.cpp` | `get` 只按数字 `id` 读取，行切片（`offset` / `limit`） |
| `agent/lib/src/agent/async_work.cpp` `entryJson`（第 1531 行） | 输出 `result`（截断后的正文） |
| `agent/lib/src/tools/async_tools.cpp` `renderEntryDetail`（第 134 行） | 有 `result` 就贴正文 |
| `agent/lib/src/event/hub.cpp` `flushWait` / `dispatchValue` | 直接使用记录里的 Json 值 |
| `agent/lib/include/agentxx/event/hub.h` / `src/event/hub_text.cpp` | `EventRecord::history` 是 `std::deque<Json>`；`renderEventValuesText` 接收 `std::vector<Json>` |

### 2.5 配置、诊断、插件接口与测试

| 位置 | 现状 |
|---|---|
| `agent/lib/src/plugin/plugin_manager_runtime_config.cpp`（第 391~397 行） | 解析 `asyncWork.lingerMs` / `resultMaxBytes` |
| `agent/lib/src/agent/assembly_snapshot.cpp`（第 476、557 行） | 快照里带 `linger_ms` 与 `schema_version` |
| `agent/benchmark/bench_mem_logical.h`（第 178 行） | 统计 `middlewareHandleContext->shareStore` |
| `agent/lib/include/agentxx/plugin/api/plugin_api.h`（第 646~700 行） | 会话接口表 v5：`get_share_store` / `add_share_store` 只有 session 与数字 id |
| `agent/lib/src/plugin/plugin_manager_vtable.cpp`（第 678、730 行） | 两个成员的实现 |
| `agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`（第 942、1972 行） | `addShareStore` / `addShareStoreAsync` 等包装 |
| `agent/plugins/agentxx_chatbot/agentxx_chatbot.cpp`（第 1289 行） | 用 `entry["result"]` 取任务结果开头 |
| 测试 | `test_share_store`、`test_session_persistence`（第 476、755 行）、`test_storage_consistency`、`test_session_schema`、`test_async_work`（第 444 行 linger 用例）、`test_async_tools`、`test_event_hub`、`test_event_tools`、`test_event_delivery`、`test_event_subagent`、`test_input_delivery`、`test_plugins`、`test_plugin_agent_runtime`、`test_boundaries` |

## 3. 方案

### 3.1 类型与接口

新增 `agent/lib/include/agentxx/store/store_types.h`：

```cpp
namespace agentxx {
namespace store {

/// 命名空间（本次把 Async 合并进 Event）
enum class StoreNamespace : uint8_t {
    Tool = 0,  // agentxx_share_store 手动存储
    Call,      // 工具输出（函数调用结果）
    Input,     // 用户输入 / 注入输入
    Event,     // 事件值 + 后台任务结果
    Broadcast, // 预留：本次没有写入者
};

/// 作用域：与命名空间独立，每次写入时单独给
struct StoreScope {
    enum class Kind : uint8_t { Session, Agent, Host };

    Kind        kind = Kind::Session;
    /// Session: 会话 id；Agent: agent id；Host: 空
    std::string id;
};

/// 一个条目的完整地址
struct StoreRef {
    StoreScope     scope;
    StoreNamespace ns;
    size_t         id = 0;

    /// 对模型展示的句柄：作用域与命名空间默认值相同时省略作用域前缀
    /// - tool / call / input 默认 Session：`call:7`
    /// - event 默认 Host：`event:12`
    /// - 其它作用域：`host/call:7`、`agent/event:3`
    std::string text() const;

    /// 解析 `[session|agent|host/]<命名空间>:<id>`；纯数字按 `tool`（旧提示）
    static std::optional<StoreRef>
        parse(std::string_view text, std::string_view currentSessionId, std::string_view currentAgentId);
};

std::string_view toText(StoreNamespace ns);                       // "tool" / "call" / ...
std::optional<StoreNamespace> parseNamespace(std::string_view);   // 失败返回 nullopt

/// 命名空间的默认作用域（只用于省略作用域前缀的句柄解析与展示）
StoreScope::Kind defaultScopeKindOf(StoreNamespace ns);
// Tool / Call / Input -> Session；Event / Broadcast -> Host

} // namespace store
} // namespace agentxx
```

新增 `agent/lib/include/agentxx/store/value_store.h` 与 `agent/lib/src/store/value_store.cpp`：

```cpp
namespace agentxx {
namespace store {

/// (作用域, 命名空间) 的独立状态
struct NamespaceState {
    /// 最近使用的条目（环形缓冲，容量 3）；单值超过 8 KB 不放入
    utilxx_base::LruCache<size_t, std::string> recent{3};
    /// 已分配 id 的最大值；首次访问时从库中读取
    size_t lastId = 0;
    /// 没有可用的库，或者写库失败时的内存副本（与现在的无持久化行为一致）
    std::map<size_t, std::string> memoryOnly;
};

/// 进程级存储后端：host 库 + 各 agent 库
class StoreRegistry {
public:
    /// dataDir 为空时全部退回内存
    explicit StoreRegistry(std::string dataDir);
    // 每个 agent 一份库文件（agentId 按会话目录同一套规则处理文件名）；首次使用时创建
    std::shared_ptr<SqliteStore> agentStore(std::string_view agentId);
    std::shared_ptr<SqliteStore> hostStore();
};

/// 一个 agent 看到的存储入口
class ValueStore {
public:
    ValueStore(std::shared_ptr<StoreRegistry> registry,
               std::shared_ptr<agentxx::agent::SessionStore> sessionStore,
               std::string agentId);

    std::optional<std::string> get(const StoreScope&, StoreNamespace, size_t id);
    /// 分配新 id 并写入；返回新 id
    size_t put(const StoreScope&, StoreNamespace, std::string_view value);
    /// 覆盖已有 id（id 必须已分配）
    bool replace(const StoreScope&, StoreNamespace, size_t id, std::string_view value);
    size_t lastId(const StoreScope&, StoreNamespace);

    /// 清理该会话的缓存（会话删除时调用；库里的内容不动）
    void forgetSession(std::string_view sessionId);

private:
    // 每个 (scopeKey, ns) 一份 NamespaceState；锁只保护表与缓存，
    // 调用数据库时不持锁（数据库自己有互斥）
    std::map<std::string, NamespaceState, std::less<>> states_;
    std::mutex mutex_;
};

} // namespace store
} // namespace agentxx
```

`SqliteStore` 是新增的小类，封装 `agentxx::util::SqliteDb` 与同一张 `store` 表，
提供 `get` / `put` / `replace` / `lastId`；agent 与 host 作用域各用一个实例或共用
同一个数据库文件的连接池，具体在实现时按现有 `SessionStore` 的写法处理。

id 分配：`store` 表是 `PRIMARY KEY(ns, id)`，`id` 不是 `INTEGER PRIMARY KEY`，
`last_insert_rowid()` 返回的是 rowid，不能当 id 用。实现上按命名空间在内存里记
`lastId`（首次访问时用 `SELECT COALESCE(MAX(id),0) FROM store WHERE ns=?` 读出），
插入时显式写 `lastId + 1`。单一写者（会话写租约 / 进程内一把锁）保证不会撞号。

约定：

- 单值超过 `kRecentMaxValueBytes = 8 * 1024` 字节时不放进 `recent`；
  读的时候直接查库，命中也不放回缓存。
- 缓存容量 3 条（沿用现在的 `kCacheCapacity`）。
- 所有值都写库：会话作用域写 `session.db`，agent 作用域写
  `{dataDir}/sqlite/store/agent/{agentId}.db`，host 作用域写
  `{dataDir}/sqlite/store/host.db`；没有 `dataDir` 时退回内存。
- 本次不删除已经写入的值：模型可能还拿着旧 id（例如单值事件被覆盖、
  记录被预算淘汰之后）。库会随发布次数增长，清理策略留到以后
  （见第 8 节）。
- `ValueStore` 内部加锁：事件值会被不同 agent 的 io 线程读，host 库不能假设单线程。
- 写库失败时把值放进 `memoryOnly` 并记一条警告，保证本进程内还能读到。

### 3.2 数据表与迁移

会话库 `store` 表（schema v4）：

```sql
CREATE TABLE IF NOT EXISTS store (
    ns    TEXT    NOT NULL,
    id    INTEGER NOT NULL,
    value TEXT    NOT NULL,
    PRIMARY KEY (ns, id)
);
```

迁移步骤 `applyMigrationStep` 增加 `case 4`（会话库 v3 → v4）：

1. 检查 `store` 表有没有 `ns` 列（`PRAGMA table_info(store)`）；
2. 没有则：`DROP TABLE IF EXISTS store_migrate_v4` →
   `CREATE TABLE store_migrate_v4(...)` →
   `INSERT INTO store_migrate_v4(ns, id, value) SELECT 'tool', id, value FROM store` →
   `DROP TABLE store` → `ALTER TABLE store_migrate_v4 RENAME TO store`；
3. 旧行全部落在 `tool` 命名空间，历史消息里的纯数字提示继续指向它们；
4. 迁移在同一事务里执行（`applyMigrationStep` 的外层已包事务），失败回滚；
   迁移前的备份由现有逻辑生成。

`kSchemaVersion` 从 3 改为 4；`kSessionSchema` 直接按新表结构创建新库
（`applyMigrationStep(1)` 会跑到 `case 4`，`case 4` 必须是幂等的）。

agent / host 库（`SqliteStore`）用同一张 `store` 表；建表语句与上面一致，
不需要迁移（新文件）。

### 3.3 句柄与提示文本

提示文本保留首行 `[Content offloaded.`（界面折叠预览靠它跳过提示行）：

```text
[Content offloaded. Use the `agentxx_share_store` tool to fetch the content by ID call:7. Total 300 lines, show [1, 60], hide [61, 300].]
[Content offloaded. Use the `agentxx_share_store` tool to fetch the full content by ID event:12. Total 1 lines.]
```

- `agentxx_share_store` 的 `id` 仍声明为 string：
  - 纯数字 → `Session` 作用域 / `tool` 命名空间（旧提示、旧调用）；
  - `call:7`、`input:3`、`event:12` → 按命名空间默认作用域；
  - `host/call:7`、`agent/event:3`、`session/event:5` → 显式作用域；
  - 不认识的命名空间或作用域按参数错误抛出。
- `new` 只写 `Session` / `tool`；返回 `{"id": 12, "ref": "tool:12"}`，`id` 保持数字。
- `update` 按解析出的地址覆盖；缺省 `tool`。
- `get` / `update` 的 id 校验沿用现在的规则：id 为 0，或大于该 (作用域, 命名空间)
  已分配的最大值，按参数错误抛出（`Share store id(...) is out of range, max allocated id is N`）；
  条目不存在（例如只有高位 id 的旧数据）返回 `not found`。

### 3.4 各写入方改造

| 写入方 | 作用域 | 命名空间 | 触发条件 |
|---|---|---|---|
| `SessionShareStoreTool`（手动 `new` / `update`） | `Session`（当前会话） | `Tool` | 总是写 |
| 前台工具输出 `finalizeToolCall` | `Session` | `Call` | 正文达到 `toolcallSummaryLimitOutputLength` |
| 后台工具输出 `runToolWork` | `Session`（创建者会话） | `Call` | 同上 |
| 用户输入 `runTurnAsync` | `Session` | `Input` | 达到 `userInputSummaryLimitLength` |
| 注入输入 `contextTextForInjectedInput` | `Session` | `Input` | 同上 |
| 事件值 `EventHub::publishValueEx` | `Host`（`EventHub::Config::storeScope`，默认 Host） | `Event` | 单值正文达到 `contentLimitLength` |
| 后台任务结果 `AsyncWorkManager::finishEntry` | `Host`（跟随事件中心的配置） | `Event` | 总是写（所有结果都保留 id） |

接口调整：

```cpp
struct ShareStoreOffload {
    bool     offloaded = false;
    StoreRef ref;                    // 原来的 size_t storeId
    std::string text;
};

// 会话作用域时 scope.id 就是会话 id（替代原来的 sessionId 参数）
ShareStoreOffload offloadShareStoreIfOversized(
    const std::shared_ptr<AgentContext>& agentContext,
    const StoreScope&                    scope,
    StoreNamespace                       ns,
    std::string_view                     text,
    size_t                               limitLength);

bool offloadToolResultIfOversized(
    const std::shared_ptr<AgentContext>& agentContext,
    const std::map<std::string, std::string>& toolExtra,
    const StoreScope&                    scope,
    StoreNamespace                       ns,
    ToolResult&                          result);
```

`AgentContext` 增加：

```cpp
/// 共享存储入口（由 BaseAgent::init 创建；子代理继承父级的指针）
std::shared_ptr<agentxx::store::ValueStore> store;
```

`BaseAgent::init` 在 `sessionStore` 与 `agentId` 确定之后创建 `ValueStore`；
`StoreRegistry` 由 `AgentHost` 持有并按 `agentConfig->dataDir` 懒创建
（`host->storeRegistry()`），没有 host 时 `BaseAgent::init` 自建一个。
`AgentHost::spawnOneTask` 把父上下文的 `store` 直接赋给子上下文。这样同上下文
压缩子代理写入的引用与父会话是同一份 id 空间，原来的
`AgentConfig::sharedShareStoreContext` 桥接可以删除。

删除 `MiddlewareContext::SessionShareStore`、`shareStore` 成员与
`get/set/addShareStoreItemValue`；`MiddlewareContext::cleanupSession` 只保留
graphData 与各 handle state 的清理，两个调用点
（`base_agent.cpp:2326`、`training.cpp:985`）在调用之后再加一句
`agentContext->store->forgetSession(sessionId)`。

`SessionShareStoreTool::createSummarizationToolHandle` 的去重 key 从
`share_store:<id>` 改成带作用域与命名空间的形式（如 `share_store:session/tool:7`），
避免不同命名空间的同号 id 被当成同一个调用。

### 3.5 事件中心改造

`agent/lib/include/agentxx/event/hub.h`：

- `EventDefineSpec` 删除 `ttl` 与 `linger`；`historyLimit` 保留。
- `EventRecord` 删除 `lingerMs`；`history` 从 `std::deque<Json>` 改成
  `std::deque<EventValue>`：

```cpp
struct EventValue {
    bool        stored = false;   // true: 正文在 share store
    StoreRef    ref;              // stored = true 时有效
    Json        inlineValue;      // stored = false 时的值
    std::string preview;          // stored = true 时给人看的开头片段
    size_t      bytes = 0;
};
```

- `EventHub::Config` 增加 `StoreScope storeScope`（默认 `hostScope()`）；
  `contentLimitLength` 保留，作为"要不要写 store"的阈值（沿用现在的字符阈值，
  比较时用 `valueBytesOf(value)` 近似）。没有 `AgentContext::store` 时退回内联，
  仍受 `valueHardBytes` 限制。
- `RecordEntry` 删除 `ttlDeadlineMs` / `lingerDeadlineMs`。
- `listEventsJson` / `queryEvent` 对已存储的值输出
  `{"stored": true, "ref": "event:12", "bytes": 123, "preview": "..."}`，
  不再展开完整正文。
- `EventWait.values` 仍是 `std::vector<Json>`：投递/回放时先解析。
- `flushWait` / `dispatchValue` 使用解析后的 Json；解析失败时用 `preview`
  作为字符串值，并记一条警告。

`agent/lib/src/event/hub.cpp`：

- `publishValueEx`：
  1. 发布前照旧检查 `valueHardBytes`；
  2. `EventValue ev`：正文 `value.dump().size()` 达到 `contentLimitLength` 时
     `store->put(storeScope, Event, value.dump())` 并填 `ref` / `bytes` / `preview`，
     否则内联 `value`；
  3. `history` 存 `ev`；当前这次投递仍用原始 `Json`（不需要回读）。
     **不管当前有没有等待者都写**：后注册的等待靠记录回放，回放要能从 store 读到。
- `ensureRecord`：`maxEvents` 满了以后不再依赖"到期的记录"，改为按
  `endedAtMs` 淘汰最旧的已结束记录（新增 `stats_.eventsEvicted`）；
  一条已结束的都没有时按原样拒绝。
- `endEvent` 删除 `lingerDeadlineMs` 计算。
- `sweepExpired` 删除事件 `ttl` / `linger` 分支；等待超时、合并窗口、定时源保留。
- `contentText`：
  - 签名改为
    `contentText(sessionId, eventName, const std::vector<Json>& values, const std::vector<StoreRef>& refs = {})`；
  - 只有一个值且带引用、渲染文本仍超过阈值时，直接返回该引用的提示，
    不再二次写 store；
  - 多个值合成后超过阈值时，把合成文本写 `storeScope` / `Event`，返回新提示；
  - 删除 `asyncValuesAreToolKind` 例外（后台工具结果改为只带引用与预览）。
- `removeEvent` / `removeEventsOfOwner` 不变。

广播镜像保持现状：`publishValueEx` 仍把完整的 `value.dump()` 写给同名广播频道；
本次不考虑广播转存（见第 5 节与 `index.md` 的"明确不做"）。

### 3.6 后台任务改造

`agent/lib/include/agentxx/agent/async_work.h`：

- `AsyncWorkSpec` 删除 `lingerMs`、`resultMaxBytes`。
- `AsyncWorkEntry` 删除 `resultText`、`lingerMs`、`resultMaxBytes`、
  `lingerDeadlineSteadyMs`；新增：

```cpp
StoreRef    resultRef;       // 正文在 share store 的地址
std::string resultPreview;   // 开头片段（列表与插件展示用，固定 200 字符）
size_t      resultBytes = 0; // 正文字节数
uint64_t    seq = 0;         // 提交序号，供列表倒序与分页
```

`agent/lib/src/agent/async_work.cpp`：

- `submit()` 删除 `sweepLingerLocked()` 调用；删除该函数。
- 读取配置时删除 `lingerMs` / `resultMaxBytes` 两行。
- `finishEntry`：
  1. 取 `creator->store` 与事件中心的 `storeScope`（没有事件中心时用
     `hostScope()`）；
  2. `ref = store->put(storeScope, StoreNamespace::Event, content)`。
     **这一步放在取 `entries_` 锁之前**：写库可能阻塞，不要占着管理器的锁；
  3. 条目保存 `resultRef` / `resultPreview` / `resultBytes`；
  4. 事件值改为：

     ```json
     {
       "asyncId": "...", "kind": "tool", "name": "...",
       "resultRef": "event:12", "resultPreview": "...", "resultBytes": 12345,
       "hasError": false, "canceled": false, "errorMessage": "",
       "creatorSessionId": "...", "startedAtMs": 0, "finishedAtMs": 0
     }
     ```

     正文小于 `kInlineResultBytes = 2048` 时额外带 `"content": "..."`（方便插件与旧读者，
     正文本身仍然已经写入 store）；大结果不再带 `content`。
  5. 投递文本沿用 `contentText`：小结果正文内联；大结果的 `[Content]` 是带
     `resultRef` / `resultPreview` 的 JSON（不再套标准卸载提示），模型按
     `event:<id>` 取回，其他字段（`hasError` / `canceled` / 时间）仍然一眼可见。
  6. store 不可用或写库失败时退回：条目保留 `resultPreview`，事件值带
     `content`（截断到 8 KB），记一条警告。这条回退只用于没有存储的场合。
- `entryJson`：输出 `resultRef` / `resultPreview` / `resultBytes`；
  `resultBytes <= 2048` 时再从 store 读回正文填 `result`（查询与等待用）。
  读库放在**释放 `entries_` 锁之后**：先拷贝条目字段，再查 store。
- `listJson`：先按创建者、会话、状态过滤，再按 `seq` 倒序，最后截断
  `limit`（修掉现在 `std::map` 按字符串排序、`limit` 先截掉新任务的问题）。
- `waitTerminal` 不变（等待只在内存里，终态即结束）。

`agent/lib/src/tools/async_tools.cpp`：

- `renderEntryDetail`：有 `result` 就贴正文；没有 `result` 但有一个已分配的
  `resultRef` 时输出：

  ```text
  result: event:12 (12345 bytes, preview: ...)
  ```

- `agentxx_async_await` 的返回值随之变化；小结果仍然直接给正文。
- `agentxx_async_query` 的列表项不变（不展示正文）。

### 3.7 配置、诊断与基准

- `AgentConfig` 删除 `asyncWorkLingerMs`、`asyncWorkResultMaxBytes`
  （`config.h` 第 554、557 行）与 `sharedShareStoreContext`（第 392 行）。
- `plugin_manager_runtime_config.cpp` 删除 `lingerMs` / `resultMaxBytes`
  两段解析；旧 yaml 键按未知键忽略。
- `assembly_snapshot.cpp` 删除 `linger_ms` / `result_max_bytes`，
  schema 版本自动变成 4。
- `benchmark/bench_mem_logical.h`：改为统计 `AgentContext::store` 的
  `recent` 缓存（名字仍用 `agent.middleware.share_store`，说明改成
  "按命名空间保留的最近条目"）。
- `config-keys.md` 删除 `async_work.linger_ms` 与 `async_work.result_max_bytes`
  两行及示例（该文件由扫描生成，改源码后重新生成）。

### 3.8 插件接口与 FFI

`agentxx_agent_session`（`plugin_api.h` 第 646 行起）本次改动包含**改签名**。
按 [AGENTS.md](../../../AGENTS.md) §3.3 的规则，改签名、删成员、重排不能只升 `VERSION`，
要换 IID：

- 新 IID：`AGENTXX_PLUGIN_IFACE_AGENT_SESSION = AGENTXX_TABLE_ID("agent_session2")`
  （具体名字在实现时和 `boundaries` 的清单、`plugins.md` 对齐，保持
  `<应用名>_<表名>` 的下划线拼法）；
- 四件套一起重置：新 IID / `VERSION = 1` / `MIN_VERSION = 1` /
  `BASELINE_SIZE = sizeof(AgentxxPluginSessionIface)`；
- `boundaries` 规则 8（接口表名集合）与规则 9（四件套）同步；
  `docs/zh-cn/design/plugins.md` 的接口表清单改成新名字。

新布局：

```c
PluginxxOperatorHandle*(PLUGINXX_CALL* get_share_store)(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* scope,      // "session" / "agent" / "host"
    const PluginxxStringView* ns,         // "tool" / "call" / "input" / "event" / "broadcast"
    int64_t                   id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
);
PluginxxOperatorHandle*(PLUGINXX_CALL* add_share_store)(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* scope,
    const PluginxxStringView* ns,
    const PluginxxStringView* content,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
);
```

- `plugin_manager_vtable.cpp` 的两个实现改为调用 `AgentContext::store`；
  `scope` 为空按 `session`，`ns` 为空按 `tool`。
- `agent_plugin_kit.h` 的 `getShareStore` / `addShareStore` /
  `addShareStoreAsync` 跟着加参数。
- `agentxx_agent_runtime` 的 `get_async_work` 返回增加 `resultRef` /
  `resultPreview` / `resultBytes`；`result` 只在小结果时出现。表版本不需要改
  （载荷形状变化），但在 `plugins.md` 与 kit 注释里写明。
- FFI 目前没有共享存储相关的 op；本次不新增。以后新增
  `session.store.get` 一类 op 时按同样的破坏性方式改 op 表、`ffi_api.h`、
  `ffi.md` 与 `agent/ffi/dart/ffigen.yaml`。

### 3.9 文档

- `docs/zh-cn/design/events.md`：§3 状态机去掉 ttl / linger；§5 提示格式与
  大值处理；§8 任务表去掉 linger、结果存 store；§9 预算与阈值；§13 广播不转存；
  §14 测试表。
- `docs/zh-cn/design/index.md`：会话库说明、共享存储的作用域与命名空间、
  `[Content offloaded.` 的 id 形式。
- `docs/zh-cn/design/plugins.md`：会话接口表换新 IID、共享存储参数、后台任务结果字段。
- `docs/zh-cn/design/config-keys.md`：删除两个 `async_work` 键。
- `docs/en/design/` 对应章节同步（英文可以晚一轮，但要在文首写翻译基准）。
- `agent/lib/src/agent/prompt.cpp`：`agentxx_share_store` 的工具说明与
  `kCoreRuntimePrompt` 里的 `[Content offloaded. ...]` 说明改成带命名空间的句柄；
  `agentxx_async_await` / `agentxx_async_query` 的说明补一句：大结果只给
  `resultRef`，用 `agentxx_share_store` 按该 id 取回。

### 3.10 改动文件清单

新增：

| 文件 | 内容 |
|---|---|
| `agent/lib/include/agentxx/store/store_types.h` | `StoreNamespace` / `StoreScope` / `StoreRef` 与文本转换 |
| `agent/lib/include/agentxx/store/value_store.h` | `ValueStore` / `StoreRegistry` 接口 |
| `agent/lib/src/store/value_store.cpp` | 缓存、id 分配、作用域分派、`SqliteStore` |

修改：

| 文件 | 改动 |
|---|---|
| `agent/lib/include/agentxx/agent/session_store.h`、`src/agent/session_store.cpp` | schema v4、迁移、带命名空间的读写 |
| `agent/lib/include/agentxx/middlewares/middleware.h`、`src/middlewares/middleware.cpp` | 删除 `SessionShareStore` 与相关方法 |
| `agent/lib/include/agentxx/util/share_store_offload.h`、`src/util/share_store_offload.cpp` | 作用域与命名空间参数、新提示文本 |
| `agent/lib/src/tools/share_store.cpp` | 句柄解析、新 `ns` 行为 |
| `agent/lib/src/nodes/toolcall.cpp`、`src/agent/async_work.cpp`、`src/agent/base_agent.cpp`、`src/nodes/session_context.cpp` | 四个写入调用点改用 `ValueStore` |
| `agent/lib/include/agentxx/event/hub.h`、`src/event/hub.cpp`、`src/event/hub_text.cpp` | `EventValue`、去掉 ttl/linger、写入与回放 |
| `agent/lib/include/agentxx/agent/async_work.h`、`src/agent/async_work.cpp` | 结果引用、去掉 linger 与正文截断、列表排序 |
| `agent/lib/src/tools/async_tools.cpp` | `renderEntryDetail` 展示引用 |
| `agent/lib/include/agentxx/agent/context.h`、`src/agent/base_agent.cpp`、`src/agent/agent_host.cpp` | `AgentContext::store`、创建与子代理继承 |
| `agent/lib/include/agentxx/agent/config.h`、`src/plugin/plugin_manager_runtime_config.cpp`、`src/agent/assembly_snapshot.cpp` | 删除 `lingerMs` / `resultMaxBytes` / `sharedShareStoreContext` |
| `agent/lib/include/agentxx/plugin/api/plugin_api.h`、`src/plugin/plugin_manager_vtable.cpp`、`include/agentxx/plugin/api/agent_plugin_kit.h` | 新 IID + `scope` / `ns` 参数 |
| `agent/plugins/agentxx_chatbot/agentxx_chatbot.cpp` | 读 `resultPreview` |
| `agent/benchmark/bench_mem_logical.h` | 统计新的最近条目缓存 |
| `agent/lib/src/agent/prompt.cpp` | 工具与运行时说明 |
| 测试模块 | 见第 6 节 |
| `docs/zh-cn/design/*`、`docs/en/design/*` | 见 3.9 |

## 4. 分步实施

每一步单独构建、跑相关测试，再进入下一步。

### 第一步：存储类型与 ValueStore（行为不变）

- 新增 `store_types.h` / `value_store.h` / `value_store.cpp`。
- 会话库 schema v4 与迁移；`SessionStore` 增加带命名空间的重载，
  旧重载暂留并转调 `tool`。
- `AgentContext::store` 与 `BaseAgent::init` 的创建、`AgentHost::spawnOneTask`
  的继承。
- 单元测试：命名空间隔离、作用域解析、句柄文本、8 KB 不进缓存、迁移。
- 验证：`agentxx_test session_schema share_store session_persistence storage_consistency`。

### 第二步：写入方改用 ValueStore（读回方式暂不变）

- `offloadShareStoreIfOversized` / `offloadToolResultIfOversized` 增加作用域与
  命名空间参数；四个调用点改名空间：
  工具输出 `Call`、用户输入 `Input`、注入输入 `Input`。
- `agentxx_share_store` 工具支持 `[scope/]ns:id`，`new` 写 `Session` / `Tool`。
- 提示文本改成带命名空间的写法；`prompt.cpp` 同步。
- 删除 `MiddlewareContext::SessionShareStore` 与相关方法；
  `AgentConfig::sharedShareStoreContext` 删除，改用 `AgentContext::store` 继承。
  旧的两参数 `SessionStore` 重载在第二步结束时删除。
- 验证：`share_store`、`input_delivery`、`toolcall` 相关测试、
  `summarization`（同上下文子代理）。

### 第三步：事件值写入 host 作用域、去掉事件时限

- `EventValue`、`EventRecord::history`、`contentText`、`publishValueEx`、
  `ensureRecord`、`endEvent`、`sweepExpired`、`listEventsJson`。
- 删除 `EventDefineSpec::ttl` / `linger`；预算淘汰最旧的已结束记录。
- 验证：`event_hub`、`event_tools`、`event_delivery`、`event_subagent`。

### 第四步：后台任务结果写 store、去掉任务时限

- `AsyncWorkEntry` / `AsyncWorkSpec`、`finishEntry`、`entryJson`、`listJson`、
  `renderEntryDetail`、配置解析、快照。
- 删除 `sweepLingerLocked` 与两个配置键。
- 更新 `agentxx_chatbot` 读取 `resultPreview`。
- 验证：`async_work`、`async_tools`、`event_subagent`、`plugin_*`。

### 第五步：插件接口换新 IID 与文档

- `plugin_api.h`、`plugin_manager_vtable.cpp`、`agent_plugin_kit.h`、
  `agentxx_chatbot` 等调用点。
- `boundaries` 的接口表清单与版本。
- 中文文档、英文文档、`config-keys.md` 重新生成。
- 重新构建插件：`pwsh -NoProfile -File agent/script/build_plugins.ps1`。
- 验证：`boundaries`、`config_keys`、`plugin_broadcast`、`plugins`、
  `plugin_agent_runtime`、`plugin_example_runtime`。

## 5. 边界与兼容

- **旧提示**：历史消息里的 `ID 5` 按 `Session` / `Tool` 解析，迁移后的旧行也在
  `Tool`，内容仍可读。
- **旧库**：v3 → v4 迁移会把所有旧行放进 `Tool`；迁移前有备份，迁移失败回滚。
  迁移后旧版本程序不能直接打开新库（`kSchemaVersion` 更高会被拒绝）。
- **没有会话库**：`dataDir` 为空或 `enableSessionStore = false` 时，
  `Session` 作用域退回内存（与现在一致）；`Host` / `Agent` 作用域也退回内存，
  去掉时限后只保证进程内可见。
- **事件记录**：不再按时间删除；记录活到进程结束或被 `maxEvents` 淘汰。
  被淘汰记录里的内联小值随之丢失；大值仍在 store 中（但记录没了，回放不到）。
- **广播**：不转存。大事件值仍会整份镜像到广播频道，直到频道结束；
  这是本次明确保留的现状。
- **插件接口**：会话表换新 IID（`agent_session2`）并重置四件套，旧插件需要按新 IID
  重新编译；`boundaries` 与 `plugins.md` 同步。
- **FFI**：本次不动；以后新增共享存储 op 时一起改 `ffi_api.h`、`ffi.md`、
  `ffigen.yaml` 与示例。
- **wire 协议**：不改。后台任务的展示（Info 侧栏）仍只读状态与名称，
  结果正文不进 wire。

## 6. 验证

自动化：

- 构建：`agent/script/windows_debug_build.bat`（或对应平台脚本）。
- 全量：`./agent/build/windows-debug/exec/agentxx_test -f --log-level warn`。
- 重点模块：`session_schema`、`share_store`、`session_persistence`、
  `storage_consistency`、`async_work`、`async_tools`、`event_hub`、
  `event_tools`、`event_delivery`、`event_subagent`、`input_delivery`、
  `summarization`、`plugins`、`plugin_broadcast`、`plugin_agent_runtime`、
  `boundaries`、`config_keys`、`assembly_snapshot`、`benchmark`（逻辑内存）。
- 插件：`pwsh -NoProfile -File agent/script/build_plugins.ps1`。

手工检查：

1. 用旧版本生成一个带 share store 条目的会话库，升级后按旧提示里的数字 id
   仍能取回内容；
2. 后台任务结束后等待超过 5 分钟，`agentxx_async_query {id}` 与
   `agentxx_async_await` 仍能拿到 `resultRef` 并取回正文；
3. 发布一个超过阈值的事件值，确认记录里是引用与预览、`agentxx_share_store`
   能按 `event:<id>` 取回；
4. 连续跑多个大结果任务，确认内存不随正文增长（逻辑内存统计里
   `agent.middleware.share_store` 只统计最近条目）。

## 7. 风险与回滚

| 风险 | 影响 | 处理 |
|---|---|---|
| schema v4 迁移写坏旧库 | 旧会话打不开 | 迁移在事务内执行；迁移前备份 `session.db.bak.v3`；用 v3 样本库测试 |
| `EventRecord::history` 类型变化 | 事件相关测试与诊断输出要改 | 先改类型与渲染函数，再逐个改测试 |
| 事件值写库的频次 | 大事件值每次发布多一次 SQLite 写 | 只对达到阈值的值写库；小值内联 |
| 库一直增长 | 去掉时限且不删除已写入的值，会话库与 host 库随使用量增长 | 现在没有清理入口；先观察增长速度，需要时加按命名空间的数量或大小上限 |
| host 库多线程访问 | 数据竞争 | `ValueStore` 内部加锁；库操作走 `SqliteDb` |
| 任务条目只增不减 | 长时间运行内存缓慢增长 | 条目只有元信息（约几百字节）；后续可加条数上限（见第 8 节） |
| 插件接口换新 IID | 旧插件加载被拒 | 重新构建仓库内插件；文档写明新 IID |
| 提示格式变化 | 模型可能按旧格式调用 | 工具同时接受纯数字；`prompt.cpp` 写明新格式 |
| 8 KB 不进缓存 | 大值每次读都查库 | 大值本来读取次数少；库有索引 |

回滚：

- 代码回滚到本次改动之前即可恢复旧行为；会话库已经是 v4 时，旧程序会拒绝打开，
  需要用迁移前的 `session.db.bak.v3` 恢复（迁移逻辑已生成备份）。
- 插件接口回滚意味着重新构建旧版插件，二者必须成对切换。

## 8. 遗留事项

- 广播值转存：本次不做。以后如果广播也进 LLM 上下文，或者大载荷长期占用内存，
  可以在 `BroadcastRegistry` 上挂一个 `ValueStore` 钩子，把 `latest` 换成引用。
- 跨进程共享：`Host` 作用域现在是单进程库文件。以后需要多进程共读时，
  在 `StoreRegistry` 上加写租约与共享路径，接口不变。
- 任务条目条数上限：去掉时限后条目只增不减。可以先观察实际数量，
  需要时加 `async_work.max_entries`（按最旧的终态条目淘汰，不是时间限制）。
- 事件记录持久化：本次只去掉时限，记录仍然只在内存。要让事件跨重启回放，
  需要把记录元信息也写库，属于另一轮改动。
- 英文文档同步：中文改完后同步 `docs/en/design/` 对应章节。
