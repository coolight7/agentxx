#include "agentxx/agent/session_catalog.h"

#include "agentxx/agent/session_list_db.h"
#include "agentxx/util/exception.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fmt/format.h>

namespace agentxx {
namespace agent {

namespace fs = std::filesystem;

namespace {

using session_store_detail::kMetaLastActiveMs;
using session_store_detail::kMetaMsgIdCounter;
using session_store_detail::kMetaTitle;
using session_store_detail::kMetaTitleSource;
using session_store_detail::kMetaViewSeqCounter;

/// 会话列表排序: 按最近活动时间降序 (最新在前); 时间相同时按 sessionId 字典序
/// 保证稳定顺序 (listSessions/listSessionsPage 共用)
bool sessionNewerFirst(const SessionInfo& a, const SessionInfo& b) {
    if (a.lastActiveMs != b.lastActiveMs) {
        return a.lastActiveMs > b.lastActiveMs;
    }
    return a.sessionId < b.sessionId;
}

/// 列表行排序 (与 sessionNewerFirst 同一规则: 最近活动时间降序, 同时间按会话 id 升序)
bool rowNewerFirst(const SessionListDb::Row& a, const SessionListDb::Row& b) {
    if (a.lastActiveMs != b.lastActiveMs) {
        return a.lastActiveMs > b.lastActiveMs;
    }
    return a.sessionId < b.sessionId;
}

/// 会话种类过滤: 列表项是否属于请求的种类集合
/// - 空集合 = 默认只列根会话 (`agent`); 要列派生会话就在集合里带上 `subagent`
bool kindAllowed(std::string_view kind, const std::vector<std::string>& kinds) {
    if (kinds.empty()) {
        return kind == SessionListDb::kKindAgent;
    }
    for (const auto& wanted : kinds) {
        if (wanted == kind) {
            return true;
        }
    }
    return false;
}

/// ASCII 转小写 (关键词检索的大小写不敏感规则: 与 SQLite LIKE 一致, 只处理 ASCII)
std::string asciiLower(std::string_view text) {
    std::string out{text};
    for (auto& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + ('a' - 'A'));
        }
    }
    return out;
}

/// 会话目录占用的字节数 (目录下全部文件之和)
/// - 含 session.db / -wal / -shm 等全部文件; 读不了的条目跳过
/// - 会话列表展示存储占用用: 不计子目录以外的软链目标, 也不跟随符号链接
uint64_t sessionDirBytes(const fs::path& dir) {
    uint64_t        total = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         it != end;
         it.increment(ec)) {
        if (ec) {
            break;
        }
        std::error_code itemEc;
        if (!it->is_regular_file(itemEc)) {
            continue;
        }
        const auto size = it->file_size(itemEc);
        if (itemEc) {
            continue;
        }
        total += static_cast<uint64_t>(size);
    }
    return total;
}

/// 转义 LIKE 关键词中的通配符 (`\` `%` `_`), 使子串匹配语义严格
std::string escapeLikeKeyword(std::string_view keyword) {
    std::string out;
    out.reserve(keyword.size() + 8);
    for (const char c : keyword) {
        if (c == '\\' || c == '%' || c == '_') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    return out;
}

/// 从命中文本中截取关键词附近的片段 (用于检索结果展示)
/// - 关键词大小写不敏感定位 (ASCII); 找不到时取文本开头
/// - 片段长度上限约 120 字节, 两端被截断时加省略号
std::string makeSearchSnippet(std::string_view text, std::string_view keyword) {
    if (text.empty()) {
        return {};
    }
    const auto loweredText = asciiLower(text);
    const auto loweredKey  = asciiLower(keyword);
    size_t     pos         = loweredText.find(loweredKey);
    if (pos == std::string::npos) {
        pos = 0;
    }
    const size_t begin = (pos > 40) ? (pos - 40) : 0;
    const size_t end   = std::min(text.size(), begin + 120);
    std::string  snippet{text.substr(begin, end - begin)};
    // 片段内的换行折成空格, 避免列表里显示为多行
    for (auto& c : snippet) {
        if (c == '\n' || c == '\r' || c == '\t') {
            c = ' ';
        }
    }
    if (begin > 0) {
        snippet.insert(0, "...");
    }
    if (end < text.size()) {
        snippet += "...";
    }
    return snippet;
}

} // namespace

bool SessionCatalog::listRows(std::vector<SessionListDb::Row>& out, std::string& error) const {
    out.clear();
    const auto result = listDb_.loadAll();
    if (result.status == SessionListDb::LoadStatus::Ok) {
        out = result.rows;
        return true;
    }
    if (result.status == SessionListDb::LoadStatus::Missing) {
        // 索引还没建过 = 从未持久化过会话
        return true;
    }
    // 旧索引不兼容或读不了: 不扫描会话目录重建, 把原因交给调用方
    error = result.error;
    return false;
}

void SessionCatalog::fillStoreBytes(const SessionListDb::Row& row, SessionInfo& info) const {
    info.storeBytes = sessionDirBytes(
        fs::path{db_.rootDir()} / SessionDb::sanitizeSessionId(row.sessionId)
    );
}

void SessionCatalog::fillInfo(const SessionListDb::Row& row, SessionInfo& info) const {
    info.sessionId        = row.sessionId;
    info.title            = row.title;
    info.lastActiveMs     = row.lastActiveMs;
    info.kind             = row.kind;
    info.agentType        = row.agentType;
    info.creatorSessionId = row.creatorSessionId;
    fillStoreBytes(row, info);
}

std::vector<SessionInfo> SessionCatalog::listSessions(
    const std::vector<std::string>& kinds,
    std::string*                    error
) {
    std::vector<SessionInfo> out;
    std::vector<SessionListDb::Row> rows;
    std::string                     err;
    if (!listRows(rows, err)) {
        if (error) {
            *error = std::move(err);
        }
        return out;
    }
    for (const auto& row : rows) {
        if (!kindAllowed(row.kind, kinds)) {
            continue;
        }
        SessionInfo info;
        fillInfo(row, info);
        out.push_back(std::move(info));
    }
    std::sort(out.begin(), out.end(), sessionNewerFirst);
    return out;
}

SessionStore::SessionListPage SessionCatalog::listSessionsPage(
    int64_t                         beforeMs,
    std::string_view                beforeId,
    uint32_t                        limit,
    const std::vector<std::string>& kinds,
    std::string*                    error
) {
    // limit == 0 全部返回: 直接走完整列表
    if (limit == 0) {
        SessionStore::SessionListPage page;
        page.sessions   = listSessions(kinds, error);
        page.totalCount = page.sessions.size();
        page.hasMore    = false;
        return page;
    }

    SessionStore::SessionListPage page;
    std::vector<SessionListDb::Row> rows;
    std::string                     err;
    if (!listRows(rows, err)) {
        if (error) {
            *error = std::move(err);
        }
        return page;
    }
    std::vector<SessionListDb::Row> matched;
    for (auto& row : rows) {
        if (kindAllowed(row.kind, kinds)) {
            matched.push_back(std::move(row));
        }
    }
    std::sort(matched.begin(), matched.end(), rowNewerFirst);
    page.totalCount = matched.size();

    // 游标过滤: 排序位置严格位于游标之后 (与 sessionNewerFirst 的降序全序
    // 一致: lastActiveMs 更小, 或同毫秒时 sessionId 更大)
    const auto qualifies = [beforeMs, &beforeId](int64_t la, std::string_view sid) {
        if (beforeMs <= 0) {
            return true;
        }
        if (la != beforeMs) {
            return la < beforeMs;
        }
        return sid > beforeId;
    };
    for (const auto& row : matched) {
        if (!qualifies(row.lastActiveMs, row.sessionId)) {
            continue;
        }
        if (page.sessions.size() >= static_cast<size_t>(limit)) {
            // 还有排在后面的会话没放进本页
            page.hasMore = true;
            break;
        }
        SessionInfo info;
        fillInfo(row, info);
        page.sessions.push_back(std::move(info));
    }
    return page;
}

std::vector<SessionStore::SessionSearchHit> SessionCatalog::searchSessions(
    std::string_view                keyword,
    size_t                          limit,
    const std::vector<std::string>& kinds,
    std::string*                    error
) {
    std::vector<SessionStore::SessionSearchHit> out;
    if (keyword.empty()) {
        return out;
    }
    std::vector<SessionListDb::Row> rows;
    std::string                     err;
    if (!listRows(rows, err)) {
        if (error) {
            *error = std::move(err);
        }
        return out;
    }
    const auto pattern = "%" + escapeLikeKeyword(keyword) + "%";
    if (limit == 0) {
        limit = SessionStore::kSearchDefaultLimit;
    }
    const auto loweredKey = asciiLower(keyword);

    for (const auto& row : rows) {
        if (!kindAllowed(row.kind, kinds)) {
            continue;
        }
        SessionStore::SessionSearchHit hit;
        hit.info.sessionId        = row.sessionId;
        hit.info.title            = row.title;
        hit.info.lastActiveMs     = row.lastActiveMs;
        hit.info.kind             = row.kind;
        hit.info.agentType        = row.agentType;
        hit.info.creatorSessionId = row.creatorSessionId;

        // 标题命中: ASCII 大小写不敏感子串 (与 SQLite LIKE 一致)
        if (!row.title.empty() && asciiLower(row.title).find(loweredKey) != std::string::npos) {
            hit.titleMatch = true;
            fillStoreBytes(row, hit.info);
            out.push_back(std::move(hit));
            continue;
        }

        // 正文命中: 在该会话的会话库里找最后一条命中的展示消息
        const auto dbFile
            = fs::path{db_.rootDir()} / SessionDb::sanitizeSessionId(row.sessionId) / "session.db";
        agentxx::util::catchError<bool>(
            [&]() -> bool {
                agentxx::util::SqliteDb db;
                db.open(dbFile.string());
                auto textStmt
                    = db.prepare("SELECT json_extract(json, '$.text') FROM view_message "
                                 "WHERE json_extract(json, '$.text') LIKE ? ESCAPE '\\' "
                                 "ORDER BY seq DESC LIMIT 1");
                textStmt.bindText(1, pattern);
                if (textStmt.step() && !textStmt.columnIsNull(0)) {
                    hit.snippet = makeSearchSnippet(textStmt.columnText(0), keyword);
                    fillStoreBytes(row, hit.info);
                    out.push_back(std::move(hit));
                }
                return true;
            },
            [&](std::string errmsg) -> bool {
                XX_LOGD("SessionStore: searchSessions skip {} ({})", row.sessionId, errmsg);
                return false;
            }
        );
    }
    std::sort(
        out.begin(),
        out.end(),
        [](const SessionStore::SessionSearchHit& a, const SessionStore::SessionSearchHit& b) {
            return sessionNewerFirst(a.info, b.info);
        }
    );
    if (out.size() > limit) {
        out.resize(limit);
    }
    return out;
}

std::string SessionCatalog::readMetaValue(std::string_view sessionId, std::string_view key) {
    std::string out;
    db_.readOp(sessionId, "readMetaValue", [&](agentxx::util::SqliteDb& db) {
        auto stmt = db.prepare("SELECT value FROM meta WHERE key = ?");
        stmt.bindText(1, key);
        if (stmt.step()) {
            out = stmt.columnText(0);
        }
    });
    return out;
}

std::string SessionCatalog::title(std::string_view sessionId) {
    return readMetaValue(sessionId, kMetaTitle);
}

std::string SessionCatalog::titleSource(std::string_view sessionId) {
    return readMetaValue(sessionId, kMetaTitleSource);
}

void SessionCatalog::applyTitle(
    agentxx::util::SqliteDb& db,
    std::string_view         title,
    std::string_view         source
) {
    // 标题与来源一起提交: 界面据此区分"自动标题/用户改名"
    auto stmt = db.prepare("INSERT INTO meta(key, value) VALUES (?, ?) "
                           "ON CONFLICT(key) DO UPDATE SET value = excluded.value");
    stmt.bindText(1, kMetaTitle);
    stmt.bindText(2, title);
    stmt.step();
    stmt.reset();
    stmt.bindText(1, kMetaTitleSource);
    stmt.bindText(2, source);
    stmt.step();
}

void SessionCatalog::readLoadedMeta(
    agentxx::util::SqliteDb& db,
    SessionStore::LoadedSession& out
) {
    auto stmt = db.prepare("SELECT key, value FROM meta");
    while (stmt.step()) {
        if (stmt.columnText(0) == kMetaMsgIdCounter) {
            out.msgIdCounter = static_cast<uint64_t>(stmt.columnInt64(1));
        } else if (stmt.columnText(0) == kMetaViewSeqCounter) {
            out.lastViewSeq = static_cast<uint64_t>(stmt.columnInt64(1));
        } else if (stmt.columnText(0) == kMetaTitle) {
            // 会话标题 (界面显示用; 与历史同一次读取, 不额外开连接)
            out.title = stmt.columnText(1);
        }
    }
}

} // namespace agent
} // namespace agentxx
