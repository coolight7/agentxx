#include "agentxx/agent/session_db.h"
#include "agentxx/agent/session_list_db.h"
#include "agentxx/util/exception.h"
#include "utilxx_base/log.h"
#include <filesystem>
#include <fmt/format.h>
#include <stdexcept>

namespace agentxx {
namespace agent {

namespace {

/// 列表索引表结构 (幂等): 每个会话一行, 按最近活动时间与会话 id 排序
static constexpr const char* kListSchema = R"sql(
CREATE TABLE IF NOT EXISTS sessions (
    session_id         TEXT PRIMARY KEY,
    title              TEXT    NOT NULL DEFAULT '',
    title_source       TEXT    NOT NULL DEFAULT '',
    last_active_ms     INTEGER NOT NULL DEFAULT 0,
    kind               TEXT    NOT NULL DEFAULT '',
    agent_type         TEXT    NOT NULL DEFAULT '',
    creator_session_id TEXT    NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS idx_sessions_order ON sessions(last_active_ms DESC, session_id ASC);
)sql";

/// 读索引格式版本 (PRAGMA user_version; 读不了按 0 处理)
int readIndexVersion(agentxx::util::SqliteDb& db) {
    int version = 0;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            auto stmt = db.prepare("PRAGMA user_version");
            if (stmt.step()) {
                version = static_cast<int>(stmt.columnInt64(0));
            }
            return true;
        },
        [&](std::string) -> bool {
            return false;
        }
    );
    return version;
}

} // namespace

SessionListDb::SessionListDb(std::string rootDir) :
    rootDir_(std::move(rootDir)),
    path_((std::filesystem::path{rootDir_} / "list.db").string()) {}

bool SessionListDb::exists() const {
    if (rootDir_.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::exists(path_, ec);
}

void SessionListDb::openOrCreate(agentxx::util::SqliteDb& db) const {
    const bool existed = exists();
    db.open(path_);
    if (!existed) {
        // 新索引: 建表并写格式版本
        db.exec(kListSchema);
        db.exec("PRAGMA user_version = 1");
        return;
    }
    // 已有索引: 版本对不上就不碰它 (旧索引不升级、不重建)
    const int version = readIndexVersion(db);
    if (version != kIndexVersion) {
        throw std::runtime_error{fmt::format(
            "session list index {} has format version {} (need {}); old index is not compatible "
            "and must be removed",
            path_,
            version,
            kIndexVersion
        )};
    }
    db.exec(kListSchema);
}

SessionListDb::LoadResult SessionListDb::loadAll() const {
    LoadResult out;
    if (!exists()) {
        out.status = LoadStatus::Missing;
        return out;
    }
    const bool ok = agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(path_);
            const int version = readIndexVersion(db);
            if (version != kIndexVersion) {
                out.status = LoadStatus::Incompatible;
                out.error  = fmt::format(
                    "session list index {} has format version {} (need {}); old index is not "
                    "compatible and must be removed",
                    path_,
                    version,
                    kIndexVersion
                );
                return false;
            }
            auto stmt = db.prepare(
                "SELECT session_id, title, title_source, last_active_ms, kind, agent_type, "
                "creator_session_id FROM sessions ORDER BY last_active_ms DESC, session_id ASC"
            );
            while (stmt.step()) {
                Row row;
                row.sessionId        = stmt.columnText(0);
                row.title            = stmt.columnText(1);
                row.titleSource      = stmt.columnText(2);
                row.lastActiveMs     = stmt.columnInt64(3);
                row.kind             = stmt.columnText(4);
                row.agentType        = stmt.columnText(5);
                row.creatorSessionId = stmt.columnText(6);
                out.rows.push_back(std::move(row));
            }
            out.status = LoadStatus::Ok;
            return true;
        },
        [&](std::string errmsg) -> bool {
            out.status = LoadStatus::Incompatible;
            out.error  = fmt::format("session list index {} cannot be read: {}", path_, errmsg);
            XX_LOGW("SessionListDb: read {} failed: {}", path_, errmsg);
            return false;
        }
    );
    if (!ok) {
        out.rows.clear();
    }
    return out;
}

bool SessionListDb::upsert(const Row& row) {
    if (rootDir_.empty() || row.sessionId.empty()) {
        return false;
    }
    return agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            openOrCreate(db);
            auto stmt = db.prepare(
                "INSERT INTO sessions(session_id, title, title_source, last_active_ms, kind, "
                "agent_type, creator_session_id) VALUES (?, ?, ?, ?, ?, ?, ?) "
                "ON CONFLICT(session_id) DO UPDATE SET title = excluded.title, "
                "title_source = excluded.title_source, last_active_ms = excluded.last_active_ms, "
                "kind = excluded.kind, agent_type = excluded.agent_type, "
                "creator_session_id = excluded.creator_session_id"
            );
            stmt.bindText(1, row.sessionId);
            stmt.bindText(2, row.title);
            stmt.bindText(3, row.titleSource);
            stmt.bindInt64(4, row.lastActiveMs);
            stmt.bindText(5, row.kind);
            stmt.bindText(6, row.agentType);
            stmt.bindText(7, row.creatorSessionId);
            stmt.step();
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGW("SessionListDb: upsert {} ({}) failed: {}", row.sessionId, path_, errmsg);
            return false;
        }
    );
}

void syncSessionListRow(
    SessionListDb&           listDb,
    std::string_view         sessionId,
    agentxx::util::SqliteDb& sessionDb
) {
    using namespace session_store_detail;
    SessionListDb::Row row;
    row.sessionId = std::string{sessionId};
    const bool filled = agentxx::util::catchError<bool>(
        [&]() -> bool {
            auto stmt = sessionDb.prepare(
                "SELECT key, value FROM meta WHERE key IN (?, ?, ?, ?, ?, ?)"
            );
            stmt.bindText(1, std::string{kMetaTitle});
            stmt.bindText(2, std::string{kMetaTitleSource});
            stmt.bindText(3, std::string{kMetaLastActiveMs});
            stmt.bindText(4, std::string{kMetaAgentType});
            stmt.bindText(5, std::string{kMetaSessionKind});
            stmt.bindText(6, std::string{kMetaCreatorSessionId});
            while (stmt.step()) {
                const auto key = stmt.columnText(0);
                if (key == kMetaTitle) {
                    row.title = stmt.columnText(1);
                } else if (key == kMetaTitleSource) {
                    row.titleSource = stmt.columnText(1);
                } else if (key == kMetaLastActiveMs) {
                    row.lastActiveMs = stmt.columnInt64(1);
                } else if (key == kMetaAgentType) {
                    row.agentType = stmt.columnText(1);
                } else if (key == kMetaSessionKind) {
                    row.kind = stmt.columnText(1);
                } else if (key == kMetaCreatorSessionId) {
                    row.creatorSessionId = stmt.columnText(1);
                }
            }
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGW("SessionListDb: sync {} failed: {}", sessionId, errmsg);
            return false;
        }
    );
    if (!filled) {
        return;
    }
    listDb.upsert(row);
}

} // namespace agent
} // namespace agentxx
