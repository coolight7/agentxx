# 实施计划: 共享存储支持多进程访问

## 1. 现状调查

### 1.1 库文件与路径

- `agent/lib/src/store/value_store.cpp:170` — 主程序作用域：`{dataDir}/sqlite/store/host.db`。
- `agent/lib/src/store/value_store.cpp:186` — agent 作用域：
  `{dataDir}/sqlite/store/agent/{清洗后的 agentId}.db`。
- `agent/lib/src/store/value_store.cpp:45` — 两个库都用同一张表：
  `store(ns TEXT, id INTEGER, value TEXT, PRIMARY KEY(ns,id))`。
- 会话作用域仍写会话库 `{dataDir}/sqlite/sessions/{sessionId}/session.db` 的 `store` 表。

### 1.2 谁持有这些库

- `StoreRegistry`（`value_store.h:68`）：进程内按 `dataDir` 只建一份，`AgentHost`
  用 `storeRegistries_` 缓存（`agent/lib/src/agent/agent_host.cpp:391`），
  同进程的多个根 agent / 子代理拿到的 `SqliteStore` 是同一个对象。
- `ValueStore`（每 agent 一个）：由 `BaseAgent::init` 的 `value_store` 步骤创建
  （`agent/lib/src/agent/base_agent.cpp:477`），`sessionStore` 与 `agentId` 一起注入。
- `SqliteStore` 懒打开（`ensureOpenLocked`），持有 `std::mutex` 保护一个连接；
  打开失败后 `openTried_ = true`，本进程不再重试。
- `SqliteDb`（`agent/lib/include/agentxx/util/sqlite.h`）打开时设置 WAL +
  `busy_timeout(5s)` + `synchronous=NORMAL`；SQLite 版本 3.53.2
  （`agent/CMakeLists.txt:1179`），`RETURNING` / `UPSERT` 都可用。

### 1.3 id 怎么分配

- `ValueStore::put`（`value_store.cpp:363` 起）：取内存里的 `state.lastId + 1` 当新 id，
  再调 `writeBackend` 写入。
- `NamespaceState.lastId`（`value_store.h:94`）在第一次访问该 (作用域, 命名空间) 时
  从库读出：会话作用域走 `SessionStore::shareStoreLastId`（`MAX(id)`），
  库文件走 `SqliteStore::lastId`（`MAX(id)`），之后不再回库确认。
- 写入用 `ON CONFLICT(ns,id) DO UPDATE`（`value_store.cpp:117` 的 `SqliteStore::put`，
  `SessionStore::setShareStoreItem` 同理），所以**重复 id 会静默覆盖**，不报错。
- 会话库另有一条库内取号路径 `SessionStore::addShareStoreItem`
  （`agent/lib/src/agent/session_store.cpp` 的 share store 段）：
  `INSERT ... VALUES(?, (SELECT COALESCE(MAX(id),0)+1 FROM store WHERE ns=?))`
  再按 rowid 读回 id。这条路径目前只有测试在用。

### 1.4 已有的跨进程设施

- `SessionWriterLease`（`agent/lib/include/agentxx/agent/writer_lease.h`）：
  会话目录的写租约，锁文件 `.writer.lock`，POSIX 用 `flock(LOCK_EX|LOCK_NB)`，
  Windows 用 `CreateFileW(..., dwShareMode=0, ...)`；进程内按目录引用计数可重入，
  被别的进程持有时 `acquire` 返回空并给出原因，调用方把写操作当明确错误上报。
  会话库写连接取它，读连接不取（`SessionStore` 构造函数 `enableWriterLease`）。
- `agentxx::util::SettingsDb`（`agent/lib/src/util/settings_db.cpp`）：
  TUI 与 agent 进程共用 `sqlite/global.db`，没有额外的锁，直接依赖
  WAL + `busy_timeout`。这是本仓库已有的"多进程共用一个 SQLite 文件"的先例。

### 1.5 agent 身份

- `AgentContext::agentId` 默认 `root`，子代理 `sub:<n>`，外部挂载 `ext:<owner>:<n>`
  （`context.h:1047`、`agent_host.cpp:686`）。这些名字**在每个进程里都会重复**，
  所以 `store/agent/root.db` 在两个进程里指的是不同的逻辑 agent，却落到了同一个文件。

## 2. 问题清单

按严重程度排列，前三条会直接丢数据：

1. **跨进程重复 id 覆盖**：两个进程各自从 `MAX(id)` 起算，各写各的 `id`，
   `ON CONFLICT ... DO UPDATE` 让后写的覆盖先写的。同进程里两个 `ValueStore`
   （例如两个根 agent 共用 `dataDir`）也会这样。
2. **跨进程 `lastId` 过期**：`checkIdLocked` 用内存里的 `lastId` 判断"这个 id 是否分配过"，
   另一个进程分配的新 id 在本进程看来"越界"，`get` / `replace` 直接抛参数错误。
3. **读缓存没有跨进程失效**：`NamespaceState.recent` 命中后不再回库，
   别的进程 `replace` 过的新内容会一直读到旧值。
4. **打开失败一次就永久降级**：`openTried_ = true` 之后不再重试；
   如果第一次打开撞上另一个进程的迁移或 Windows 上的文件占用，本进程此后全部走内存。
5. **`memoryOnly` 语义在多进程下变得隐蔽**：写库失败的内容只有本进程能读，
   但没有任何提示告诉调用方"别的进程看不到这条"。现在只有一条 `XX_LOGW`。
6. **没有 schema 版本**：`store` 表以后要改结构（加列、加索引、换表）时，
   老库没法判断能不能动；会话库有 `meta.schema_version` 与迁移框架，这两个库没有。
7. **agent 作用域文件名碰撞**：见 1.5，需要决定默认隔离还是默认共享。
8. **没有维护协调**：迁移、`wal_checkpoint`、将来的清理都没有跨进程互斥，
   两个进程同时迁移会互相打断。
9. **`busy_timeout` 之外没有重试**：`SQLITE_BUSY` 直接按写失败处理，
   内容进 `memoryOnly`，日志里只有一条警告。
10. **诊断看不到共享库状态**：`--dump-diagnostics` 只有会话库与内存统计，
    没有共享库路径、schema 版本、条目数、重试次数。

## 3. 设计: 语义与库布局

### 3.1 作用域语义

| 作用域 | 语义（新） | 落到哪里 |
|---|---|---|
| `Session` | 一个会话 | 会话库 `store` 表（不变） |
| `Agent` | 一个 agent 实例（默认本进程内），可配置为按 agent 名跨进程共享 | `store/agent/...`（见 3.2） |
| `Host` | **整个数据目录**（同一 `data_dir` 的所有进程） | `store/host.db` |

`Host` 从"进程"改成"数据目录"是本设计的核心：事件值与后台任务结果写在
`Host` 的 `event` 命名空间，目的就是让**别的会话、别的 agent** 按 `event:<id>` 取回；
多个进程共用一份 `data_dir` 时，这个诉求自然扩展到进程之间。
单进程、单数据目录的行为不变（库文件路径不变）。

### 3.2 agent 作用域的命名

默认隔离（推荐）：

```
{dataDir}/sqlite/store/
  host.db                 主程序作用域（跨进程共享）
  agent/
    {instanceId}/         进程实例目录（每个进程一个）
      root.db
      sub_1.db
```

- `instanceId`：进程启动时生成并写进 `{dataDir}/sqlite/store/instances/{instanceId}.json`
  （`pid`、启动时间、程序版本、可选备注），格式 `p{pid}-{启动毫秒}-{4 位随机}`，可用
  `AGENTXX_INSTANCE_ID` 覆盖（嵌入方自己管进程身份时用）。同一 `dataDir` 下不同进程
  必然不同名，只是为了让目录不重名，不做锁。
- 旧的 `store/agent/{agentId}.db` 继续可读：`agentStore` 先查 `agent/{instanceId}/{id}.db`，
  不存在且旧文件存在时读旧文件（写则写新路径）。旧文件只在第一次读取时被读到，
  迁移不是必须；是否合并到新路径由第 8 节的维护命令决定（可选）。
- 需要跨进程共享 agent 数据时：配置 `share_store.agent_scope: shared`
  （默认 `instance`），文件名回到 `store/agent/{agentId}.db`，并发安全由第 6 节同一套
  机制保证；两个进程都写 `root` 时它们共享同一份 id 空间，这是显式选择的结果。
- 插件接口不变：插件传的 `scope=agent` 与 `agent_id` 语义不变，变的只是底层文件位置。

### 3.3 会话作用域

不换库、不换路径，只把取号改成库内原子分配（第 5 节），与库文件共用一套实现。
会话库已有写租约，跨进程只有一个写者；取号走库内分配后，`SessionStore::addShareStoreItem`
与 `ValueStore::put` 只剩一条实现。

### 3.4 考虑过但不采用的方案

| 方案 | 为什么不采用 |
|---|---|
| 每进程一个库（`host.{instance}.db`） | 没有跨进程可见性，违背“另一个进程能按 `event:<id>` 取回”的诉求 |
| 单库 + 进程列（所有进程写同一张表、按 `owner` 区分） | 仍然要解决跨进程取号与锁；查询要过滤；清理与迁移更复杂；大值混在一起更容易互相阻塞 |
| 一个条目一个文件 | 目录项开销大、无法按 id 枚举、清理与迁移代价高、崩溃时更难判断完整 |
| 外部 broker / 队列（redis 等） | 新增外部依赖，与“只依赖基本系统库”的约束冲突 |
| 写操作全部串行化（库级写租约） | 第二个进程完全不能写，任务结果与事件值会丢；只能用作维护操作的锁（第 8 节） |

## 4. 设计: 表结构与版本

每个共享库新增两张小表（会话库同样加，保持三处结构一致）：

```sql
CREATE TABLE IF NOT EXISTS store_seq (
    ns      TEXT    PRIMARY KEY,
    last_id INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS store_meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);
```

- `store_seq`：每个命名空间已分配的最大 id（初始化时按
  `INSERT OR IGNORE INTO store_seq(ns,last_id) SELECT ns, MAX(id) FROM store GROUP BY ns` 建）。
- `store_meta`：`schema_version`、`created_by`（程序版本）、`last_checkpoint_ms`。
- 建表与初始化都在 `BEGIN IMMEDIATE` 里做，幂等；老库第一次被新版本打开时自动补齐。

## 5. 设计: id 分配（库内原子）

`ValueStore::put` 不再用内存 `lastId`，改为一次事务内取号 + 写入：

```sql
BEGIN IMMEDIATE;
INSERT INTO store_seq(ns, last_id) VALUES (?, 1)
    ON CONFLICT(ns) DO UPDATE SET last_id = last_id + 1
    RETURNING last_id;                    -- 新 id
INSERT INTO store(ns, id, value) VALUES (?, ?, ?);
COMMIT;
```

- 一次事务只有两条写语句，没有额外读；单进程每次 `put` 比以前多一条
  `store_seq` 的 UPSERT，开销在微秒级。
- `RETURNING` 需要 SQLite ≥ 3.35，本项目是 3.53.2（`agent/CMakeLists.txt:1179`）；
  嵌入方若换版本，`SqliteDb` 打开时用 `sqlite3_libversion_number()` 校验一次，
  低于 3.35 用 "UPDATE + SELECT" 的两条语句版本（同一个事务内，等价）。
- 冲突保底：`INSERT INTO store` 撞主键（只有手工改库或两代程序混跑才会发生）时，
  重新取号重试一次，仍失败按写失败处理并记错误日志（不再静默覆盖）。
- `replace`（`update`）不再需要 `lastId` 校验：`UPDATE store ... WHERE ns=? AND id=?`，
  影响行数为 0 时按“条目不存在”报错。这样跨进程刚分配的 id 不会被误判越界。
- `get` 同理：读不到就返回空，工具按“条目不存在”报错，不再做“id 越界”判断。
  `lastId()` 只留给诊断与插件查询（读 `store_seq`，不缓存）。
- 会话作用域共用这套语句，`SessionStore::addShareStoreItem` 改为转调，
  或直接删除（测试改用 `ValueStore`）。

## 6. 设计: 缓存与跨进程可见性

缓存按作用域分三档，避免"为了正确性把缓存全关掉"：

| 作用域 | `recent` 条目缓存 | `lastId` | 失效方式 |
|---|---|---|---|
| `Session` | 保留（3 条，≤8 KB） | 读 `store_seq`（不缓存） | 本进程独占写（写租约），不需要跨进程失效 |
| `Host` | 保留 | 读 `store_seq` | `PRAGMA data_version` 变化时清空该库的 `recent` |
| `Agent`（默认隔离） | 保留 | 读 `store_seq` | 同 `Host`（虽然单写者，但重启后旧实例目录不再写，读到即可） |
| `Agent`（`shared`） | 保留 | 读 `store_seq` | 同 `Host` |

- `PRAGMA data_version`：连接级计数器，**别的连接提交**时才会变，查询开销是微秒级；
  每个 `SqliteStore` 在每个读事务前读一次，与上次值不同就清空该库的 `recent` 缓存。
  同一进程里多个 `SqliteStore` 共用同一个连接（`StoreRegistry` 一份），所以
  进程内多 agent 之间也走同一条失效路径。
- 写入后本进程主动 `recent.put`，不需要等 `data_version`。
- `memoryOnly`（写库失败或无后端）只在本地可见：日志从 `XX_LOGW` 改成
  每 (作用域, 命名空间) 每 30 秒最多一条，并在诊断里给出条数；有后端恢复后
  下次写同一条目时自然改写库，不额外做重放队列。**注意**：这种情况下事件值/
  任务结果里的 `event:<id>` 只在本进程内存里存在，别的进程与重启后都读不到，
  文档与提示文本要写清。
- 条目内容不可变（追加）是常态，`replace` 是少数，所以"命中缓存 + 偶发失效"
  的命中率不会明显下降。

## 7. 设计: 并发、重试与打开失败

- 写事务统一 `BEGIN IMMEDIATE`：在 WAL 下直接拿写锁，避免"先读后升级写"
  引发的 `SQLITE_BUSY_SNAPSHOT`。
- 重试策略集中在一处（`SqliteStore` 内部）：`SQLITE_BUSY` / `SQLITE_LOCKED` /
  `SQLITE_BUSY_SNAPSHOT` 按 10 → 20 → 40 → 80 → 160 ms 退避（带 ±30% 抖动）重试，
  总预算 1.5 秒（`busy_timeout` 仍是 5 秒的连接级等待，重试预算覆盖它之外的
  死锁类错误）；其余错误立即失败。每次重试计数进统计（第 11 节）。
- 打开失败分级：
  - 目录不可建、文件权限不足、库文件损坏（`SQLITE_NOTADB` / `SQLITE_CORRUPT`）→ 永久降级到内存，
    记一次错误日志，后续同一路径不再重试（保持现有行为）。
  - 文件被占用、`SQLITE_BUSY`、另一个进程正在迁移（见第 8 节）→ 暂时失败，
    `openTried_` 不置位，下一次访问重试，最多连续 3 次，之后降级并记警告。
- 大值写入（≤ `valueHardBytes` 1 MB）是一条 INSERT，事务里只有取号与写入两条语句，
  不持锁做格式转换；序列化先做完再进事务。
- WAL 保持默认自动 checkpoint；关闭时（`StoreRegistry` 析构）对每个打开过的库
  执行一次 `PRAGMA wal_checkpoint(TRUNCATE)`，失败只记日志。多进程同时打开时
  checkpoint 由 SQLite 自己协调，不需要额外锁。

## 8. 设计: 版本、迁移与维护租约

- 打开库时读 `store_meta.schema_version`（没有就按 0 处理并在事务里补齐到当前版本）：
  - 等于当前版本：正常读写。
  - 低于当前版本：在 `BEGIN IMMEDIATE` 内按步骤迁移，迁移前把库文件复制成
    `xxx.db.bak.v{n}`（与 `SessionStore` 的迁移备份命名一致）；每步独立事务、幂等。
  - 高于当前版本：**只读降级** —— 连接上执行 `PRAGMA query_only=1`，读操作照常，
    写操作返回明确错误（“库由更新版本的程序创建，本进程只读”），不下调去写，
    也不像会话库那样拒绝打开（共享库被别的进程写过很常见，读得到比打不开更有用）。
- 维护租约：迁移、备份、`wal_checkpoint(TRUNCATE)`、将来的清理命令，
  在库旁边取一个 `xxx.db.maintenance.lock`，实现复用 `SessionWriterLease`
  （给它加一个按显式锁文件路径获取的重载，默认文件名仍是 `.writer.lock`），
  拿不到就跳过本次维护并记日志。
  **常规读写不取这个租约**，否则多进程就退化成单写进程。
- 第一个打开新库的进程负责建表与初始化 `store_seq`，全部在 `BEGIN IMMEDIATE` 里，
  另一个进程同时打开会等锁，拿到锁后发现已初始化就跳过。

## 9. 设计: 性能

- 写：每条 `put` 一条 `store_seq` UPSERT + 一条 `store` INSERT（同一事务），
  与现在的"内存取号 + 一条 INSERT"相比多一次索引写，实测预期在 5~15 µs 量级；
  写入频次本来就低（只有超过阈值的值才写），不做批量化。
- 读：共享作用域每次读多一次 `PRAGMA data_version`（微秒级）+ 未命中时一次主键查询；
  命中缓存时只多这一个 PRAGMA。若压测显示它成为热点，退化为按 100 ms 缓存
  `data_version` 的值（窗口内的跨进程更新最多晚 100 ms 可见，写入方自己不受影响）。
- 不引入“每条读都 `MAX(id)`”：`store_seq` 是一行主键读，代价固定且很小；
  `lastId()` 只给诊断与插件查询用，不在热路径上。
- 不在事务里做 JSON 序列化、日志格式化、utf8 截断（这些在事务外先算好）。
- 事件值/任务结果写入本来就是低频路径；真正高频的是工具输出卸载，走会话作用域
  （单写者），新设计对它只有取号方式的变化。
- 性能验证：`agentxx_benchmark` 增加共享存储场景（单进程 put/get 吞吐、
  单进程有缓存读、两进程并发写同一 host 库的吞吐与重试次数），记录基线数字。

## 10. 兼容性

| 对象 | 兼容策略 |
|---|---|
| 会话库 | schema v4 → v5（只新增 `store_seq` / `store_meta` 两张表），备份后增量迁移 |
| 旧 `store/host.db` | 路径不变，直接打开；自动补 `store_seq`（按现有 `MAX(id)` 初始化） |
| 旧 `store/agent/{id}.db` | 新路径优先，旧文件存在时作为只读回退；`share_store.agent_scope: shared` 时直接用旧路径 |
| 插件接口 | `agentxx_agent_session2` 的 `get_share_store` / `add_share_store` 参数与语义不变 |
| 工具与句柄 | `[作用域/]命名空间:id` 不变；`event:<id>` 跨进程可读（语义扩展，不改格式） |
| 配置 | 新增 `share_store.agent_scope`（`instance` / `shared`）、`share_store.instance_id`（默认空 = 自动生成）、`share_store.busy_retry_ms`（默认 1500）、`share_store.cache_data_version_ms`（默认 0 = 每次查询）；同步 `config-keys.md` 与 `config_keys` 模块 |
| FFI / wire | 不改 |
| 网络盘 | 文档写明不支持：SQLite 的 WAL 与文件锁在 SMB/NFS 上不可靠；打开时若 `PRAGMA journal_mode` 返回非 `wal`，记一次警告并提示把 `data_dir` 放本地盘 |

## 11. 诊断

`--dump-diagnostics` 增加 `## share store` 段（每个打开的库一行 + 每个命名空间一行）：

- 库路径、`schema_version`、`journal_mode`、库文件字节数、WAL 字节数；
- 每个命名空间：条目数、已分配最大 id、`recent` 缓存条数与字节数、`memoryOnly` 条数；
- 本次进程的统计：`open_retries`、`busy_retries`、`busy_failures`、`data_version_reloads`、
  `readonly_degraded`（版本过新导致）、`wal_checkpoint_failures`。
- 统计放在 `StoreRegistry`（进程级），不按 agent 重复计数；`diagnostics.cpp` 只负责取数打印。

## 12. 分步实施

### 第一步：库内取号（不改语义，先把正确性拿到）

- `SqliteStore`：新增 `allocateId(ns)`（事务 + `store_seq` UPSERT + `RETURNING`），
  新增 `store_seq` / `store_meta` 建表与初始化；`put` 改为先取号再写，
  撞主键重试一次；新增 `withWriteTransaction(fn)` 小工具（`BEGIN IMMEDIATE` /
  `COMMIT` / 异常回滚），避免每个调用点自己拼事务。
- `ValueStore::put` 删除内存取号；`get` / `replace` 改用"条目是否存在"判断，
  `lastId()` 改读 `store_seq`（会话作用域走 `SessionStore` 的同名查询）。
- `SessionStore`：加 `store_seq` / `store_meta` 建表（schema v5，增量迁移），
  `addShareStoreItem` 改为同一条实现或删除。
- 需要同步调整的断言：`update` 一个从未分配的 id，错误文本从
  "id 越界" 变成 "条目不存在"；`test_share_store` / `test_session_persistence`
  里按旧文本断言的地方一并改。
- 验证：`session_persistence`、`storage_consistency`、`share_store`、`event_hub`、
  `async_work`；新增"两个 `ValueStore` 实例并发取号不重复"的单进程用例。

### 第二步：跨进程缓存失效与重试

- `SqliteStore`：`data_version` 查询与 `recent` 失效；busy 分类与退避重试；
  打开失败分级（暂时 / 永久）。
- `ValueStore`：共享作用域不缓存 `lastId`；`memoryOnly` 日志限频。
- 验证：新增模块 `store_multiprocess`（见第 13 节）的第一个用例；
  现有单进程测试的缓存断言调整（只对会话作用域断言缓存命中）。

### 第三步：agent 作用域实例隔离

- 进程实例标识（`AGENTXX_INSTANCE_ID` 或自动生成）+ `instances/{id}.json`；
  `StoreRegistry::agentStore` 按 `share_store.agent_scope` 选路径，旧路径回退读。
- 配置项、`config_keys` 与 `config-keys.md` 同步。
- 验证：`share_store`、`session_persistence`（agent/host 库路径断言）、
  多进程用例"两个进程各自的 root 不互相覆盖"。

### 第四步：版本、迁移与维护租约

- `store_meta.schema_version`、迁移框架、备份、只读降级；
  `SessionWriterLease` 泛化后用于 `*.db.maintenance.lock`。
- 验证：构造 v0 老库（无 `store_seq`）升级；构造高版本库读写行为；
  两个进程同时打开的迁移竞争用例（一方等锁、最终一致）。

### 第五步：诊断、文档与收尾

- `--dump-diagnostics` 的 `## share store` 段；`docs/zh-cn/design/index.md`
  （共享存储与句柄一节改"主程序作用域 = 数据目录级"、库布局、只读降级）、
  `events.md`（跨进程可见性）、`plugins.md`（`Host` 语义与配置）；
  `config-keys.md` 重新生成。
- 性能基线数字写进 `work.md` 与 `docs/zh-cn/design/benchmark.md`。

## 13. 测试

新增测试模块 `store_multiprocess`（放进 `agent/test/core/`，注册到 `test.cpp`）：

1. **并发取号**：两个子进程各对同一 `host.db` 写 200 条，父进程读全部：
   id 无重复、无丢失、条数 = 400。
2. **跨进程可见性**：进程 A 写、进程 B 读；A `update` 后 B 在
   `cache_data_version_ms` 窗口内读到新值。
3. **busy 重试**：A 持写事务 300 ms，B 的 `put` 在预算内成功；A 持 3 秒时
   B 按失败返回并写入 `memoryOnly`，诊断计数 +1。
4. **同名 agent**：两个进程都写 `agent` 作用域的 `root`；默认隔离下互不影响；
   `agent_scope: shared` 下 id 不重复、内容都在。
5. **版本**：v0 老库（只有 `store` 表）升级后 `store_seq` 正确；
   高版本库只读降级（读成功、写报错）。
6. **崩溃恢复**：子进程写完立即 `TerminateProcess`，父进程打开后 WAL 恢复、
   无残留锁阻塞、`store_seq` 与实际最大 id 一致。
7. **迁移竞争**：两个子进程同时打开一个待迁移的库，只有一个做迁移，另一个等锁后正常读写。

单进程回归：现有 `share_store`、`session_persistence`、`storage_consistency`、
`async_work`、`event_hub`、`plugins`、`benchmark` 场景全部保持通过。

## 14. 风险与回滚

| 风险 | 影响 | 处理 |
|---|---|---|
| `store_seq` 与实际 id 不一致（手工改库、旧程序写入） | 取号重复 | 取号后 `INSERT` 撞主键就重取一次并记警告；启动维护时按 `MAX(id)` 修正 `store_seq` |
| 共享 `host.db` 热写竞争 | 写延迟抖动 | busy 重试 + 诊断计数；写入频次本身低 |
| `data_version` 查询成为热点 | 读延迟 | 配置项 `cache_data_version_ms` 降频；默认 0 先按正确性优先 |
| 实例目录使旧 agent 数据"看不到" | 升级后读不到旧内容 | 旧路径回退读；`agent_scope: shared` 可回到旧路径 |
| 只读降级掩盖配置错误 | 用户以为写入成功 | 写操作返回明确错误文本 + 诊断段标记 `readonly_degraded` |
| 迁移写坏库 | 共享库打不开 | 迁移前 `.bak.v{n}` 备份；迁移在事务内；维护租约避免两进程同时迁移 |
| 网络盘 | 锁不可靠、库损坏 | 文档与启动日志明确提示；不作支持承诺 |

回滚：

- 代码回滚到本次改动之前即可；旧代码能直接打开新库（`store` 表结构不变），
  只是不认识 `store_seq` / `store_meta`（忽略即可）；不需要回滚数据文件。
- 若已启用 `agent_scope: instance` 并想退回旧路径，把配置改回 `shared` 即可。

## 15. 待确认

1. `Host` 作用域按"数据目录级共享"实现（推荐），还是保持"进程内"并给每个进程一个独立文件？
2. `Agent` 作用域默认按进程实例隔离（推荐），还是沿用"按 agent 名共享"？
3. 库版本高于本程序时只读降级（推荐），还是像会话库那样拒绝打开？
4. 是否接受新增 4 个 `share_store.*` 配置键（也可以固定成常量不对外暴露，减少配置面）。
