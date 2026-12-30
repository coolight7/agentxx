#include "agentxx/agent/session_list_db.h"

#include "agentxx/agent/session_db.h"
#include "agentxx/util/exception.h"
#include "utilxx_base/log.h"
#include <filesystem>

namespace agentxx {
namespace agent {

namespace {

/// 列表索引表结构 (幂等): 每个会话一行, 按最近活动时间与会话 id 排序
static constexpr const char* kListSchema = R"sql(
CREATE TABLE IF NOT EXISTS sessions (
    session_id     TEXT PRIMARY KEY,
    title          TEXT    NOT NULL DEFAULT '',
    title_source   TEXT    NOT NULL DEFAULT '',
    last_active_ms INTEGER NOT NULL DEFAULT 0,
    kind           TEXT    NOT NULL DEFAULT '',
    agent_type     TEXT    NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS idx_sessions_order ON sessions(last_active_ms DESC, session_id ASC);
)sql";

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
    db.open(path_);
    db.exec(kListSchema);
}

std::optional<std::vector<SessionListDb::Row>> SessionListDb::loadAll() const {
    if (!exists()) {
        return std::nullopt;
    }
    return agentxx::util::catchError<std::optional<std::vector<Row>>>(
        [&]() -> std::optional<std::vector<Row>> {
            agentxx::util::SqliteDb db;
            db.open(path_);
            std::vector<Row> rows;
            auto             stmt = db.prepare(
                "SELECT session_id, title, title_source, last_active_ms, kind, agent_type "
                "FROM sessions ORDER BY last_active_ms DESC, session_id ASC"
            );
            while (stmt.step()) {
                Row row;
                row.sessionId    = stmt.columnText(0);
                row.title        = stmt.columnText(1);
                row.titleSource  = stmt.columnText(2);
                row.lastActiveMs = stmt.columnInt64(3);
                row.kind         = stmt.columnText(4);
                row.agentType    = stmt.columnText(5);
                rows.push_back(std::move(row));
            }
            return rows;
        },
        [&](std::string errmsg) -> std::optional<std::vector<Row>> {
            XX_LOGW("SessionListDb: read {} failed: {}", path_, errmsg);
            return std::nullopt;
        }
    );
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
                "agent_type) VALUES (?, ?, ?, ?, ?, ?) "
                "ON CONFLICT(session_id) DO UPDATE SET title = excluded.title, "
                "title_source = excluded.title_source, last_active_ms = excluded.last_active_ms, "
                "kind = excluded.kind, agent_type = excluded.agent_type"
            );
            stmt.bindText(1, row.sessionId);
            stmt.bindText(2, row.title);
            stmt.bindText(3, row.titleSource);
            stmt.bindInt64(4, row.lastActiveMs);
            stmt.bindText(5, row.kind);
            stmt.bindText(6, row.agentType);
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
            auto stmt = sessionDb.prepare("SELECT key, value FROM meta WHERE key IN (?, ?, ?, ?, ?)"
            );
            stmt.bindText(1, std::string{kMetaTitle});
            stmt.bindText(2, std::string{kMetaTitleSource});
            stmt.bindText(3, std::string{kMetaLastActiveMs});
            stmt.bindText(4, std::string{kMetaAgentType});
            stmt.bindText(5, std::string{kMetaSessionKind});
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
    if (row.kind.empty() && !row.agentType.empty()) {
        row.kind = std::string{SessionListDb::kKindAgent};
    }
    listDb.upsert(row);
}

bool SessionListDb::replaceAll(const std::vector<Row>& rows) {
    if (rootDir_.empty()) {
        return false;
    }
    return agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            openOrCreate(db);
            SessionDb::runTransaction(db, [&] {
                db.exec("DELETE FROM sessions");
                auto stmt = db.prepare(
                    "INSERT INTO sessions(session_id, title, title_source, last_active_ms, "
                    "kind, agent_type) VALUES (?, ?, ?, ?, ?, ?)"
                );
                for (const auto& row : rows) {
                    if (row.sessionId.empty()) {
                        continue;
                    }
                    stmt.reset();
                    stmt.bindText(1, row.sessionId);
                    stmt.bindText(2, row.title);
                    stmt.bindText(3, row.titleSource);
                    stmt.bindInt64(4, row.lastActiveMs);
                    stmt.bindText(5, row.kind);
                    stmt.bindText(6, row.agentType);
                    stmt.step();
                }
            });
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGW("SessionListDb: rebuild {} failed: {}", path_, errmsg);
            return false;
        }
    );
}

} // namespace agent
} // namespace agentxx
