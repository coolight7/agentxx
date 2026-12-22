#include "agentxx/agent/session_db.h"

#include "agentxx/agent/config_static.h"
#include "agentxx/util/exception.h"
#include "utilxx_base/container_util.h"
#include "utilxx_base/hash.h"
#include "utilxx_base/log.h"
#include "utilxx_base/path_sanitize.h"
#include "utilxx_base/string_util.h"
#include <cstdlib>
#include <filesystem>
#include <fmt/format.h>
#include <stdexcept>

namespace agentxx {
namespace agent {

namespace fs = std::filesystem;

namespace {

/// 单个 sessionId 目录段最大长度 (截断后含分隔符与 hash 尾缀)
/// - Windows 默认 MAX_PATH=260, 需控制单段长度
static constexpr size_t kMaxSessionDataDirLen = 96;

/// 会话完整状态 SQL (session.db: view_message/llm_context/meta/store/usage 单库)
/// 表结构 (幂等)
/// - view_message: seq 自增主键 + json; msg_id 为消息 id 的独立列 (带索引),
///   供 updateViewMessage 走索引定位
/// - 老库 (无 msg_id 列) 由 [SessionDb::ensureViewMessageMsgIdColumn] 迁移补齐
/// - usage: 每次模型调用的用量记录 (成功/失败各一行), 供界面与诊断聚合
static constexpr const char* kSessionSchema = R"sql(
CREATE TABLE IF NOT EXISTS view_message (
    seq    INTEGER PRIMARY KEY AUTOINCREMENT,
    json   TEXT NOT NULL,
    msg_id TEXT
);
CREATE TABLE IF NOT EXISTS llm_context (
    id   INTEGER PRIMARY KEY CHECK (id = 1),
    json TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS store (
    ns    TEXT    NOT NULL,
    id    INTEGER NOT NULL,
    value TEXT    NOT NULL,
    PRIMARY KEY (ns, id)
);
CREATE TABLE IF NOT EXISTS usage (
    id                   INTEGER PRIMARY KEY AUTOINCREMENT,
    time_ms              INTEGER NOT NULL,
    model                TEXT NOT NULL,
    prompt_tokens        INTEGER NOT NULL DEFAULT 0,
    completion_tokens    INTEGER NOT NULL DEFAULT 0,
    total_tokens         INTEGER NOT NULL DEFAULT 0,
    cached_prompt_tokens INTEGER NOT NULL DEFAULT 0,
    cache_write_prompt_tokens INTEGER NOT NULL DEFAULT 0,
    reasoning_tokens     INTEGER NOT NULL DEFAULT 0,
    ok                   INTEGER NOT NULL DEFAULT 1,
    error_kind           TEXT NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS idx_usage_time ON usage(time_ms);
CREATE TABLE IF NOT EXISTS session_input (
    id           TEXT PRIMARY KEY,
    payload      TEXT NOT NULL,
    delivery     TEXT NOT NULL DEFAULT '',
    status       TEXT NOT NULL DEFAULT 'admitted',
    admitted_seq INTEGER NOT NULL DEFAULT 0,
    promoted_seq INTEGER NOT NULL DEFAULT 0,
    created_ms   INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_session_input_status ON session_input(status);
)sql";

using session_store_detail::kMetaSchemaVersion;

/// 默认数据根目录: {dataDir}/sqlite/sessions/
/// - dataDir 为空时回退 ~/.agentxx/ (取不到用户主目录时回退系统临时目录)
std::string defaultRootDir() {
    return agentxx::agent::AgentConfigStatic::getSessionsDir("");
}

/// FNV-1a 64 位哈希 (截断用低 32 位 hex 输出)
/// - 统一使用 utilxx_base::hash::fnv1a64 算法
using utilxx_base::hash::fnv1a64;

} // namespace

SessionDb::SessionDb(std::string rootDir, bool enableWriterLease) :
    rootDir_(rootDir.empty() ? defaultRootDir() : std::move(rootDir)),
    enableWriterLease_(enableWriterLease) {}

std::string SessionDb::sanitizeSessionId(std::string_view sessionId) {
    if (sessionId.empty()) {
        return "default";
    }
    auto seg = utilxx_base::sanitizeFsSegment(sessionId);
    // 空串 / "." / ".." 不能作为目录名 (路径穿越/上级目录)
    if (seg.empty() || seg == "." || seg == "..") {
        seg = "session";
    }
    // 是否发生过改写 (需要附加哈希尾缀保证不同 sessionId 不会落到同一目录)
    bool changed = (seg != sessionId);
#if XX_IS_WIN_D
    if (utilxx_base::isWindowsReservedName(seg)) {
        seg     = "t_" + seg;
        changed = true;
    }
#endif
    // 超长截断: 保留前部可读信息, 最终由下方统一附加 8 位 hex hash 尾缀防碰撞
    // (尾缀占 9 字符 "_" + 8 hex, 故此处先让出; 哈希取自原始 sessionId,
    //  与截断/清洗结果无关, 保证同一会话稳定映射到同一目录)
    if (seg.size() > kMaxSessionDataDirLen) {
        seg     = utilxx_base::truncateFsSegment(seg, kMaxSessionDataDirLen - 9);
        changed = true;
    }
    if (changed) {
        seg += fmt::format("_{:08x}", static_cast<uint32_t>(fnv1a64(sessionId) & 0xffffffffu));
    }
    return seg;
}

bool SessionDb::sessionDataDirExists(std::string_view sessionId) const {
    std::error_code ec;
    return fs::exists(fs::path{rootDir_} / sanitizeSessionId(sessionId), ec);
}

std::optional<agentxx::util::SqliteDb>
    SessionDb::openRead(std::string_view sessionId, std::string_view opName) const {
    const auto dbFile = (fs::path{rootDir_} / sanitizeSessionId(sessionId) / "session.db").string();
    std::error_code ec;
    if (!fs::exists(dbFile, ec)) {
        return std::nullopt;
    }
    std::optional<agentxx::util::SqliteDb> out;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            if (const int version = readSchemaVersion(db); version > kSchemaVersion) {
                // 高版本库 (由更新的程序写入) 拒绝读取: 新结构可能已改变表/列语义
                XX_LOGE(
                    "SessionStore: {}({}) refused: session db schema version {} is newer than "
                    "supported {} ({})",
                    opName,
                    sessionId,
                    version,
                    kSchemaVersion,
                    dbFile
                );
                return true;
            }
            out.emplace(std::move(db));
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE(
                "SessionStore: {}({}) open {} failed: {}",
                opName,
                sessionId,
                dbFile,
                errmsg
            );
            return false;
        }
    );
    return out;
}

bool SessionDb::readOp(
    std::string_view                                      sessionId,
    std::string_view                                      opName,
    const std::function<void(agentxx::util::SqliteDb&)>& fn
) const {
    auto db = openRead(sessionId, opName);
    if (!db) {
        return false;
    }
    return agentxx::util::catchError<bool>(
        [&]() -> bool {
            fn(*db);
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE("SessionStore: {}({}) failed: {}", opName, sessionId, errmsg);
            return false;
        }
    );
}

bool SessionDb::writeOp(
    std::string_view                                      sessionId,
    std::string_view                                      opName,
    const std::function<void(agentxx::util::SqliteDb&)>& fn
) {
    std::lock_guard<std::mutex> lock(mutex_);
    return agentxx::util::catchError<bool>(
        [&]() -> bool {
            auto& conn = dbs(sessionId);
            fn(conn.sessionDb);
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE("SessionStore: {}({}) failed: {}", opName, sessionId, errmsg);
            noteWriteError(sessionId, errmsg);
            return false;
        }
    );
}

bool SessionDb::accessOp(
    std::string_view                                      sessionId,
    std::string_view                                      opName,
    const std::function<void(agentxx::util::SqliteDb&)>& fn
) {
    std::lock_guard<std::mutex> lock(mutex_);
    return agentxx::util::catchError<bool>(
        [&]() -> bool {
            auto& conn = dbs(sessionId);
            fn(conn.sessionDb);
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE("SessionStore: {}({}) failed: {}", opName, sessionId, errmsg);
            return false;
        }
    );
}

bool SessionDb::existingOp(
    std::string_view                                      sessionId,
    std::string_view                                      opName,
    const std::function<void(agentxx::util::SqliteDb&)>& fn
) {
    std::lock_guard<std::mutex> lock(mutex_);
    // 目录不存在 = 从未写入过: 直接返回, 不创建目录/空库
    if (!sessionDataDirExists(sessionId)) {
        return false;
    }
    return agentxx::util::catchError<bool>(
        [&]() -> bool {
            auto& conn = dbs(sessionId);
            fn(conn.sessionDb);
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE("SessionStore: {}({}) failed: {}", opName, sessionId, errmsg);
            return false;
        }
    );
}

void SessionDb::runTransaction(agentxx::util::SqliteDb& db, const std::function<void()>& body) {
    db.beginImmediate();
    bool committed = false;
    try {
        body();
        db.commit();
        committed = true;
    } catch (...) {
        if (!committed) {
            (void)agentxx::util::catchError<bool>(
                [&]() -> bool {
                    db.rollback();
                    return true;
                },
                [](std::string) -> bool {
                    return false;
                }
            );
        }
        throw;
    }
}

SessionDb::SessionConnection& SessionDb::dbs(std::string_view sessionId) {
    // 目录: {root}/{sanitizedSessionId}/
    auto            dir = fs::path(rootDir_) / sanitizeSessionId(sessionId);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        auto reason     = fmt::format("create dir {} failed: {}", dir.string(), ec.message());
        noteWriteError(sessionId, reason);
        throw std::runtime_error{"SessionStore: " + reason};
    }

    auto it = dbs_.find(sessionId);
    if (it != dbs_.end()) {
        it->second.lastUseSeq = ++dbsUseSeq_; // 刷新 LRU 位置
        return *it->second.conn;
    }
    auto entry = DbsEntry{};
    entry.conn = std::make_shared<SessionConnection>();
    // 跨进程写租约: 同一会话目录同时只允许一个进程写入 (读操作不经本函数)
    // - 租约被其它进程持有时抛异常 → 写操作明确失败并给出原因, 不覆盖对方数据
    // - 同一进程内可重入 (引用计数), 便于多实例/测试共用同一目录
    if (enableWriterLease_) {
        std::string leaseErr;
        entry.conn->writerLease = SessionWriterLease::acquire(dir, &leaseErr);
        if (!entry.conn->writerLease) {
            auto reason     = fmt::format("session dir is busy: {}", leaseErr);
            noteWriteError(sessionId, reason);
            XX_LOGE("SessionStore: {} ({})", reason, sessionId);
            throw std::runtime_error{"SessionStore: " + reason};
        }
    }
    // 打开失败 (权限/磁盘) 抛异常, 由上层 catchError 记录日志
    const auto dbFile = (dir / "session.db").string();
    entry.conn->sessionDb.open(dbFile);
    try {
        ensureSchema(entry.conn->sessionDb, dbFile);
    } catch (...) {
        // 迁移失败/库版本过高: 释放已获取的连接与租约, 记录原因
        noteWriteError(sessionId, fmt::format("open session db {} failed (see log)", dbFile));
        entry.conn->sessionDb.close();
        entry.conn->writerLease.reset();
        throw;
    }
    lastWriteError_.clear();
    sessionWriteErrors_.erase(std::string{sessionId});
    entry.lastUseSeq = ++dbsUseSeq_;
    auto [insertIt, _]
        = utilxx_base::insertHeterogeneous(dbs_, std::string{sessionId}, std::move(entry));
    // 连接数上限 (LRU 淘汰; 刚插入的条目为最新, 不会被淘汰)
    evictLruDbs();
    return *insertIt->second.conn;
}

void SessionDb::noteWriteError(std::string_view sessionId, std::string error) {
    lastWriteError_ = error;
    if (!sessionId.empty()) {
        sessionWriteErrors_[std::string{sessionId}] = std::move(error);
    }
}

std::string SessionDb::lastWriteError(std::string_view sessionId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sessionId.empty()) {
        return lastWriteError_;
    }
    auto it = sessionWriteErrors_.find(std::string{sessionId});
    return it == sessionWriteErrors_.end() ? std::string{} : it->second;
}

void SessionDb::evictLruDbs() {
    while (dbs_.size() > kMaxOpenSessionDbs) {
        auto lru = dbs_.begin();
        for (auto it = dbs_.begin(); it != dbs_.end(); ++it) {
            if (it->second.lastUseSeq < lru->second.lastUseSeq) {
                lru = it;
            }
        }
        XX_LOGD(
            "SessionStore: closing least-recently-used session db '{}' (open={} > max={})",
            lru->first,
            dbs_.size(),
            kMaxOpenSessionDbs
        );
        // 显式 close (WAL 自动 checkpoint), 再从缓存移除
        // (移除条目同时释放写租约: 租约随对象析构回收)
        lru->second.conn->sessionDb.close();
        lru->second.conn->writerLease.reset();
        dbs_.erase(lru);
    }
}

int SessionDb::readSchemaVersion(agentxx::util::SqliteDb& sessionDb) {
    // meta 表可能尚未建立 (全新库/极老库): 读失败按版本 0 处理
    return agentxx::util::catchError<int>(
        [&]() -> int {
            auto stmt = sessionDb.prepare("SELECT value FROM meta WHERE key = ?");
            stmt.bindText(1, kMetaSchemaVersion);
            if (!stmt.step()) {
                return 0;
            }
            return static_cast<int>(stmt.columnInt64(0));
        },
        [&](std::string) -> int {
            return 0;
        }
    );
}

void SessionDb::writeSchemaVersion(agentxx::util::SqliteDb& sessionDb, int version) {
    auto stmt = sessionDb.prepare("INSERT INTO meta(key, value) VALUES(?, ?) "
                                  "ON CONFLICT(key) DO UPDATE SET value = excluded.value");
    stmt.bindText(1, kMetaSchemaVersion);
    stmt.bindInt64(2, version);
    stmt.step();
}

void SessionDb::backupDbFile(
    agentxx::util::SqliteDb& sessionDb,
    const std::string&       dbFilePath,
    int                      fromVersion
) {
    if (dbFilePath.empty()) {
        return;
    }
    // 全新库 (没有任何表) 无需备份, 避免产生无意义的文件
    bool hasTable = false;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            auto stmt
                = sessionDb.prepare("SELECT count(*) FROM sqlite_master WHERE type = 'table'");
            if (stmt.step()) {
                hasTable = stmt.columnInt64(0) > 0;
            }
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGW("SessionStore: inspect schema before migration failed: {}", errmsg);
            return false;
        }
    );
    if (!hasTable) {
        return;
    }
    // 备份前把 WAL 内容合并回主库, 否则复制出的文件缺最近提交
    (void)agentxx::util::catchError<bool>(
        [&]() -> bool {
            sessionDb.exec("PRAGMA wal_checkpoint(FULL)");
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGW("SessionStore: wal_checkpoint before backup failed: {}", errmsg);
            return false;
        }
    );
    const auto      src = fs::path{dbFilePath};
    const auto      dst = fs::path{dbFilePath + fmt::format(".bak.v{}", fromVersion)};
    std::error_code ec;
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        // 备份失败不阻断迁移: 记录后继续 (迁移本身每步独立事务, 幂等)
        XX_LOGW(
            "SessionStore: backup {} -> {} failed: {}",
            src.string(),
            dst.string(),
            ec.message()
        );
        return;
    }
    XX_LOGI(
        "SessionStore: schema migration backup written: {} (from version {})",
        dst.string(),
        fromVersion
    );
}

void SessionDb::ensureSchema(agentxx::util::SqliteDb& sessionDb, const std::string& dbFilePath) {
    const int current = readSchemaVersion(sessionDb);
    if (current > kSchemaVersion) {
        // 高版本库 (由更新的程序写入) 拒绝打开: 旧程序不认识新结构, 继续写会毁数据
        throw std::runtime_error{fmt::format(
            "SessionStore: session db schema version {} is newer than supported {} ({}); "
            "open it with a newer agentxx build",
            current,
            kSchemaVersion,
            dbFilePath
        )};
    }
    if (current == kSchemaVersion) {
        return;
    }
    // 迁移前备份 (老库才有内容; 全新库直接建表)
    backupDbFile(sessionDb, dbFilePath, current);
    for (int step = current + 1; step <= kSchemaVersion; ++step) {
        // 每一步独立事务: 中途失败已提交的步骤保持有效, 下次打开从该版本续做
        runTransaction(sessionDb, [&]() {
            applyMigrationStep(sessionDb, step);
            writeSchemaVersion(sessionDb, step);
        });
        XX_LOGI("SessionStore: schema migrated to version {} ({})", step, dbFilePath);
    }
}

void SessionDb::applyMigrationStep(agentxx::util::SqliteDb& sessionDb, int step) {
    switch (step) {
        case 1:
            // v1: 基线结构 (四张老表 + msg_id 列/索引 + 用量记录表)
            // - 老库 (无 schema_version 记录) 走这一步补齐缺失的表与列
            // - 建表全部 IF NOT EXISTS, 重复执行安全
            sessionDb.exec(kSessionSchema);
            ensureViewMessageMsgIdColumn(sessionDb);
            break;
        case 2:
            // v2: 输入收件箱 (session_input 表)
            // - 老库补表; 新库建表时已含 (IF NOT EXISTS 幂等)
            // - 无需数据写回: 老库中的输入要么已经执行完 (不在库内), 要么随进程
            //   退出丢失 (老版本不持久化输入)
            sessionDb.exec("CREATE TABLE IF NOT EXISTS session_input ("
                           "    id           TEXT PRIMARY KEY,"
                           "    payload      TEXT NOT NULL,"
                           "    delivery     TEXT NOT NULL DEFAULT '',"
                           "    status       TEXT NOT NULL DEFAULT 'admitted',"
                           "    admitted_seq INTEGER NOT NULL DEFAULT 0,"
                           "    promoted_seq INTEGER NOT NULL DEFAULT 0,"
                           "    created_ms   INTEGER NOT NULL DEFAULT 0"
                           ")");
            sessionDb.exec(
                "CREATE INDEX IF NOT EXISTS idx_session_input_status ON session_input(status)"
            );
            break;
        case 3:
            // v3: 用量记录补"缓存写入量"列 (cache_write_prompt_tokens)
            // - Anthropic 的 cache_creation_input_tokens (写入 prompt 缓存的量) 与
            //   cached_prompt_tokens (命中缓存的读取量) 分开记账, 便于评估
            //   `cache_control` 断点的收益
            // - 老库补列 (默认 0); 新库建表时已含该列 (幂等)
            ensureUsageCacheWriteColumn(sessionDb);
            break;
        case 4:
            // v4: share store 表增加命名空间列 (ns, id) 主键
            // - 各命名空间各自从 1 开始编号, 同一会话里工具输出/用户输入/事件值互不干扰
            // - 老表 (id INTEGER PRIMARY KEY) 的全部行落到 `tool` 命名空间:
            //   历史消息里的纯数字提示指向的就是这些行, 迁移后仍可读
            ensureShareStoreNamespace(sessionDb);
            break;
        default:
            throw std::runtime_error{
                fmt::format("SessionStore: unknown schema migration step {}", step)
            };
    }
}

/// 迁移: 保证 view_message 有 msg_id 列与索引 (幂等)
/// - 新库: CREATE TABLE 已含该列, 此处只补索引
/// - 老库 (无该列): ALTER 增加列 → 从 json 补齐 → 建索引; 已有数据不受影响
///   (补齐只补 msg_id, 不触碰 json 内容)
void SessionDb::ensureViewMessageMsgIdColumn(agentxx::util::SqliteDb& sessionDb) {
    bool hasMsgId = false;
    {
        auto stmt = sessionDb.prepare("PRAGMA table_info(view_message)");
        while (stmt.step()) {
            // 列信息: cid, name, type, notnull, dflt_value, pk
            if (stmt.columnText(1) == "msg_id") {
                hasMsgId = true;
                break;
            }
        }
    }
    if (false == hasMsgId) {
        sessionDb.exec("ALTER TABLE view_message ADD COLUMN msg_id TEXT");
        XX_LOGI("SessionStore: view_message migrated (added msg_id column), backfilling ...");
        sessionDb.exec(
            "UPDATE view_message SET msg_id = json_extract(json, '$.id') WHERE msg_id IS NULL"
        );
    }
    sessionDb.exec("CREATE INDEX IF NOT EXISTS idx_view_message_msg_id ON view_message(msg_id)");
}

/// 迁移: 保证 usage 有 cache_write_prompt_tokens 列 (幂等)
/// - 新库: CREATE TABLE 已含该列, 此处什么都不用做
/// - 老库 (无该列): ALTER 增加列并默认 0 (历史记录没有缓存写入量, 不猜测写回)
void SessionDb::ensureUsageCacheWriteColumn(agentxx::util::SqliteDb& sessionDb) {
    bool hasColumn = false;
    {
        auto stmt = sessionDb.prepare("PRAGMA table_info(usage)");
        while (stmt.step()) {
            // 列信息: cid, name, type, notnull, dflt_value, pk
            if (stmt.columnText(1) == "cache_write_prompt_tokens") {
                hasColumn = true;
                break;
            }
        }
    }
    if (false == hasColumn) {
        sessionDb.exec(
            "ALTER TABLE usage ADD COLUMN cache_write_prompt_tokens INTEGER NOT NULL DEFAULT 0"
        );
        XX_LOGI("SessionStore: usage table migrated (added cache_write_prompt_tokens column)");
    }
}

/// 迁移: 保证 share store 表带命名空间列 (幂等)
/// - 新库: CREATE TABLE 已含该列, 此处什么都不用做
/// - 老库 (id INTEGER PRIMARY KEY): 新建带 (ns, id) 主键的表, 把旧行整份搬进
///   `tool` 命名空间, 再换名回 store
/// - 迁移在 [applyMigrationStep] 的外层事务里执行: 中途失败回滚到迁移前状态
void SessionDb::ensureShareStoreNamespace(agentxx::util::SqliteDb& sessionDb) {
    bool hasNs = false;
    {
        auto stmt = sessionDb.prepare("PRAGMA table_info(store)");
        while (stmt.step()) {
            // 列信息: cid, name, type, notnull, dflt_value, pk
            if (stmt.columnText(1) == "ns") {
                hasNs = true;
                break;
            }
        }
    }
    if (hasNs) {
        return;
    }
    sessionDb.exec("DROP TABLE IF EXISTS store_migrate_v4");
    sessionDb.exec("CREATE TABLE store_migrate_v4 ("
                   "    ns    TEXT    NOT NULL,"
                   "    id    INTEGER NOT NULL,"
                   "    value TEXT    NOT NULL,"
                   "    PRIMARY KEY (ns, id)"
                   ")");
    sessionDb.exec("INSERT INTO store_migrate_v4(ns, id, value) "
                   "SELECT 'tool', id, value FROM store");
    sessionDb.exec("DROP TABLE store");
    sessionDb.exec("ALTER TABLE store_migrate_v4 RENAME TO store");
    XX_LOGI("SessionStore: share store table migrated (added namespace column)");
}

} // namespace agent
} // namespace agentxx
