#include "agentxx/agent/session_db.h"

#include "agentxx/agent/config_static.h"
#include "agentxx/agent/session_journal_db.h"
#include "agentxx/agent/session_list_db.h"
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

/// 会话完整状态 SQL (session.db: view_message/llm_context/meta/store/usage/journal 单库)
/// 表结构 (幂等)
/// - 会话日志 `journal` 是权威记录: 每行一帧事件（序号、种类、载荷文本、长度、CRC32）
/// - view_message / llm_context / session_input / usage / meta 是日志的投影表
/// - 旧版本会话库不再支持（见 [SessionDb::ensureSchema]）
static constexpr const char* kSessionSchema = R"sql(
CREATE TABLE IF NOT EXISTS journal (
    seq     INTEGER PRIMARY KEY,
    kind    INTEGER NOT NULL,
    payload TEXT    NOT NULL,
    length  INTEGER NOT NULL,
    crc32   INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS view_message (
    seq    INTEGER PRIMARY KEY AUTOINCREMENT,
    json   TEXT NOT NULL,
    msg_id TEXT
);
CREATE INDEX IF NOT EXISTS idx_view_message_msg_id ON view_message(msg_id);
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

using session_store_detail::kFormatVersion;
using session_store_detail::kMetaFormatVersion;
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

namespace {

/// 读会话库的 meta 整数项 (缺该键或读不了按 0 处理)
int readMetaInt(agentxx::util::SqliteDb& sessionDb, std::string_view key) {
    return agentxx::util::catchError<int>(
        [&]() -> int {
            auto stmt = sessionDb.prepare("SELECT value FROM meta WHERE key = ?");
            stmt.bindText(1, key);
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

} // namespace

std::string SessionDb::sessionFormatError(std::string_view sessionId) const {
    const auto      dbFile = (fs::path{rootDir_} / sanitizeSessionId(sessionId) / "session.db").string();
    std::error_code ec;
    if (!fs::exists(dbFile, ec)) {
        return {};
    }
    std::string reason;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            const int schema = readMetaInt(db, kMetaSchemaVersion);
            const int format = readMetaInt(db, kMetaFormatVersion);
            if (schema != kSchemaVersion || format != kFormatVersion) {
                reason = fmt::format(
                    "session data from an older version is not compatible "
                    "(session db schema version {}, data format {}; need {} / {}; remove the old "
                    "session directory)",
                    schema,
                    format,
                    kSchemaVersion,
                    kFormatVersion
                );
            }
            return true;
        },
        [&](std::string errmsg) -> bool {
            reason = fmt::format("session db {} cannot be read: {}", dbFile, errmsg);
            return false;
        }
    );
    return reason;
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
            if (const int version = readSchemaVersion(db); version != kSchemaVersion) {
                // 不是当前版本的库 (旧库或更新的程序写的) 拒绝读取:
                // 旧会话库不再支持（由用户自行清理），新版本结构仍可能不同
                XX_LOGE(
                    "SessionStore: {}({}) refused: session db schema version {} is not the "
                    "current {} (session data from an older version is not compatible; remove "
                    "the old session directory) ({})",
                    opName,
                    sessionId,
                    version,
                    kSchemaVersion,
                    dbFile
                );
                return true;
            }
            if (const int format = readMetaInt(db, kMetaFormatVersion); format != kFormatVersion) {
                // 数据格式版本对不上 (旧程序写的会话): 不迁移、不读旧数据
                XX_LOGE(
                    "SessionStore: {}({}) refused: session data format version {} is not the "
                    "current {} (session data from an older version is not compatible; remove "
                    "the old session directory) ({})",
                    opName,
                    sessionId,
                    format,
                    kFormatVersion,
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
        // 会话日志校验与投影修复（尾部不完整的帧裁掉并重放；中间损坏拒绝打开）
        SessionJournalDb::recover(entry.conn->sessionDb, sessionId);
        // 每次打开写连接领取一个新的写入方代次
        entry.conn->writerEpoch = SessionJournalDb::claimWriterEpoch(entry.conn->sessionDb);
        // 列表索引按会话库 meta 对齐: 恢复/重放改过标题或最近活动时间时也能跟上
        SessionListDb listDb{rootDir_};
        syncSessionListRow(listDb, sessionId, entry.conn->sessionDb);
    } catch (...) {
        // 迁移失败/库版本不支持/日志损坏: 释放已获取的连接与租约, 记录原因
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

namespace {

/// 库里是否已经有表（全新库为 0）
bool sessionDbHasTables(agentxx::util::SqliteDb& sessionDb) {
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
        [&](std::string) -> bool {
            return false;
        }
    );
    return hasTable;
}

} // namespace

void SessionDb::ensureSchema(agentxx::util::SqliteDb& sessionDb, const std::string& dbFilePath) {
    const int current = readSchemaVersion(sessionDb);
    if (current == kSchemaVersion) {
        // 旧程序写的当前结构库 (缺数据格式版本或版本不同) 不再支持: 不迁移
        const int format = readMetaInt(sessionDb, kMetaFormatVersion);
        if (format != kFormatVersion) {
            throw std::runtime_error{fmt::format(
                "SessionStore: session data format version {} is not the current {} ({}); "
                "session data from an older version is not compatible and must be removed",
                format,
                kFormatVersion,
                dbFilePath
            )};
        }
        // 已是当前版本: 建表语句是幂等的, 再执行一次补齐可能缺的索引
        sessionDb.exec(kSessionSchema);
        return;
    }
    if (current == 0 && !sessionDbHasTables(sessionDb)) {
        // 全新库: 建表并写 schema 版本与初始计数
        runTransaction(sessionDb, [&]() {
            sessionDb.exec(kSessionSchema);
            writeSchemaVersion(sessionDb, kSchemaVersion);
            const auto putMeta = [&](std::string_view key, int64_t value) {
                auto stmt = sessionDb.prepare(
                    "INSERT INTO meta(key, value) VALUES (?, ?) "
                    "ON CONFLICT(key) DO UPDATE SET value = excluded.value"
                );
                stmt.bindText(1, key);
                stmt.bindInt64(2, value);
                stmt.step();
            };
            putMeta(session_store_detail::kMetaCommittedSeq, 0);
            putMeta(session_store_detail::kMetaProjectionSeq, 0);
            putMeta(session_store_detail::kMetaGeneration, 1);
            putMeta(session_store_detail::kMetaWriterEpoch, 0);
            putMeta(session_store_detail::kMetaFormatVersion, kFormatVersion);
        });
        XX_LOGI(
            "SessionStore: new session db schema v{} created ({})",
            kSchemaVersion,
            dbFilePath
        );
        return;
    }
    // 旧版本的库 (或未记录版本的旧库) 不再支持: 不做迁移也不读旧数据
    throw std::runtime_error{fmt::format(
        "SessionStore: session db schema version {} is not the current {} ({}); "
        "session data from an older version is not compatible and must be removed",
        current,
        kSchemaVersion,
        dbFilePath
    )};
}
} // namespace agent
} // namespace agentxx
