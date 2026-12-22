#include "agentxx/agent/session_catalog.h"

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
using session_store_detail::kMetaSessionId;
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

/// file_clock 时间戳 → unix 毫秒
/// - 以"两时钟当前时刻差"运行期锚定一次换算偏移, 避免依赖 clock_cast
///   (部分 libstdc++ 版本未实现); 偏移在进程生命周期内恒定 (NTP 微调可忽略)
/// - 供文件修改时间与 meta 中存储的 unix 毫秒时间戳比较/展示使用同一套规则
int64_t fileTimeToUnixMs(fs::file_time_type tp) {
    static const int64_t anchorDelta = [] {
        const auto fNow = fs::file_time_type::clock::now().time_since_epoch();
        const auto sNow = std::chrono::system_clock::now().time_since_epoch();
        return std::chrono::duration_cast<std::chrono::milliseconds>(sNow).count()
               - std::chrono::duration_cast<std::chrono::milliseconds>(fNow).count();
    }();
    return std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count()
           + anchorDelta;
}

/// 目录最近写入时刻启发式 (unix 毫秒): max(session.db, session.db-wal) 的修改时间。
/// SQLite 为 WAL 模式 (见 [sqlite.h](/agent/lib/include/agentxx/util/sqlite.h)),
/// 最近提交可能仍在 -wal 文件中未合并回主库, 仅 stat 主库会低估活动时间;
/// 取两者最大值近似最近写入时刻。
/// - 两个文件都不存在/不可读时返回 0 (排序时自然落在最后)
int64_t sessionDirActivityHintMs(const fs::path& dir) {
    int64_t best = 0;
    for (const char* name : {"session.db", "session.db-wal"}) {
        std::error_code ec;
        const auto      t = fs::last_write_time(dir / name, ec);
        if (ec) {
            continue;
        }
        best = std::max(best, fileTimeToUnixMs(t));
    }
    return best;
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

/// 读取单个会话目录的 meta 摘要 (只读; 独立临时连接, 不复用写连接缓存, 也不创建目录):
/// sessionId 优先取 meta 中的原始值 (目录名经 sanitize 后可能失真),
/// 老数据无 meta.sessionId 时回退目录名
/// - info.sessionId 须已预填目录名作回退值; 打开/读取失败返回 false (info 保持回退值)
bool readSessionDirMeta(const fs::path& dir, SessionInfo& info) {
    return agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open((dir / "session.db").string());
            auto stmt = db.prepare("SELECT key, value FROM meta");
            while (stmt.step()) {
                const auto key = stmt.columnText(0);
                if (key == kMetaSessionId) {
                    const auto tid = stmt.columnText(1);
                    if (!tid.empty()) {
                        info.sessionId = tid;
                    }
                } else if (key == kMetaTitle) {
                    info.title = stmt.columnText(1);
                } else if (key == kMetaLastActiveMs) {
                    info.lastActiveMs = stmt.columnInt64(1);
                }
            }
            // 回退: 老数据无 lastActiveMs meta 时, 取最新一条
            // view_message 的开始时间戳 (json1 json_extract); 仍为 0
            // (历史消息均无时间戳) 时回退 session.db 文件修改时间,
            // 保证会话列表时间列不为空 (展示端对 0 显示 "-")
            if (info.lastActiveMs <= 0) {
                auto lastStmt = db.prepare(
                    "SELECT COALESCE(json_extract(json, '$.startTimeMs'), "
                    "json_extract(json, '$.start_time_ms')) FROM view_message "
                    "ORDER BY seq DESC LIMIT 1"
                );
                if (lastStmt.step() && !lastStmt.columnIsNull(0)) {
                    info.lastActiveMs = lastStmt.columnInt64(0);
                }
            }
            if (info.lastActiveMs <= 0) {
                info.lastActiveMs = sessionDirActivityHintMs(dir);
            }
            // 存储占用: 紧跟在 meta 读取后统计, 与列表其他字段同一次访问得到
            info.storeBytes = sessionDirBytes(dir);
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGD(
                "SessionStore: read session meta {} failed: {}",
                dir.filename().string(),
                errmsg
            );
            return false;
        }
    );
}

/// 取一份会话目录快照 (只读目录项, 不打开数据库; 不加锁)
std::vector<fs::path> snapshotSessionDirs(const SessionDb& db) {
    std::vector<fs::path> dirs;
    std::error_code       ec;
    fs::path              root{db.rootDir()};
    if (!fs::exists(root, ec)) {
        // 根目录不存在 = 从未持久化过任何会话
        return dirs;
    }
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            for (const auto& entry : fs::directory_iterator(root, ec)) {
                if (ec || !entry.is_directory(ec)) {
                    continue;
                }
                dirs.push_back(entry.path());
            }
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE("SessionStore: scan session directories failed: {}", errmsg);
            return false;
        }
    );
    return dirs;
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
    auto lower = [](std::string_view s) {
        std::string out{s};
        for (auto& c : out) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c + ('a' - 'A'));
            }
        }
        return out;
    };
    const auto loweredText = lower(text);
    const auto loweredKey  = lower(keyword);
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

std::vector<SessionInfo> SessionCatalog::listSessions() {
    std::vector<SessionInfo> out;
    for (const auto& dir : snapshotSessionDirs(db_)) {
        SessionInfo info;
        info.sessionId = dir.filename().string();
        readSessionDirMeta(dir, info);
        out.push_back(std::move(info));
    }
    std::sort(out.begin(), out.end(), sessionNewerFirst);
    return out;
}

SessionStore::SessionListPage
    SessionCatalog::listSessionsPage(int64_t beforeMs, std::string_view beforeId, uint32_t limit) {
    // limit == 0 全部返回: 直接走完整列表
    if (limit == 0) {
        SessionStore::SessionListPage page;
        page.sessions   = listSessions();
        page.totalCount = page.sessions.size();
        page.hasMore    = false;
        return page;
    }

    SessionStore::SessionListPage page;
    const auto                    dirPaths = snapshotSessionDirs(db_);

    // ---- 阶段 1: 仅 stat 各目录的有效修改时间 (不打开数据库) ----
    // 得到近似活动顺序与总会话数; mtime 与 lastActiveMs 强相关但不完全
    // 一致 (tool 结果写回等只更新文件不改 meta), 故仅作读取顺序启发,
    // 绝不据此跳过目录 (保证结果精确)
    struct DirHint {
        fs::path dir;
        int64_t  hintMs = 0;
    };
    std::vector<DirHint> dirs;
    dirs.reserve(dirPaths.size());
    for (const auto& dir : dirPaths) {
        dirs.push_back({dir, sessionDirActivityHintMs(dir)});
    }
    page.totalCount = dirs.size();
    std::sort(dirs.begin(), dirs.end(), [](const DirHint& a, const DirHint& b) {
        if (a.hintMs != b.hintMs) {
            return a.hintMs > b.hintMs;
        }
        return a.dir.filename().string() < b.dir.filename().string();
    });

    // 游标过滤: 排序位置严格位于游标之后 (与 sessionNewerFirst 的降序全序
    // 一致: lastActiveMs 更小, 或同毫秒时 sessionId 更大)
    auto qualifies = [beforeMs, &beforeId](int64_t la, std::string_view sid) {
        if (beforeMs <= 0) {
            return true;
        }
        if (la != beforeMs) {
            return la < beforeMs;
        }
        return sid > beforeId;
    };

    // ---- 阶段 2: 按 hint 顺序逐个读取精确 meta 并收集 ----
    bool stoppedEarly = false;
    // 是否有符合游标的条目因页满被挤出本页 (排名低于边界, 属于后续页)
    bool overflowed = false;
    for (const auto& d : dirs) {
        // 安全早停: 本页已收满且当前目录的有效 mtime 严格早于页边界。
        // 正确性: lastActiveMs 为消息开始时间戳, 写入提交时刻恒 ≥ 它, 即
        // 有效 mtime ≥ lastActiveMs; 故 mtime 更早的目录其会话必然排在
        // 边界之后, 不可能进入本页。相等时不早停: 同毫秒会话按 id 升序
        // 排序, id 更小者仍可能排进本页
        if (page.sessions.size() >= static_cast<size_t>(limit)
            && d.hintMs < page.sessions.back().lastActiveMs) {
            stoppedEarly = true;
            break;
        }
        SessionInfo info;
        info.sessionId = d.dir.filename().string();
        readSessionDirMeta(d.dir, info);
        if (!qualifies(info.lastActiveMs, info.sessionId)) {
            continue;
        }
        page.sessions.push_back(std::move(info));
        // 达到/超出页大小时排序维持边界不变量 (早停判断依赖 back() 为
        // 当前页最末名); 超出部分排名低于边界不会进本页, 但确实存在,
        // 置 overflowed 保证 hasMore 语义正确。少量 mtime 乱序由排序纠正
        const auto want = static_cast<size_t>(limit);
        if (page.sessions.size() >= want) {
            std::sort(page.sessions.begin(), page.sessions.end(), sessionNewerFirst);
            if (page.sessions.size() > want) {
                overflowed = true;
                page.sessions.resize(want);
            }
        }
    }
    std::sort(page.sessions.begin(), page.sessions.end(), sessionNewerFirst);
    // hasMore: 早停 = 边界之后还有未检查的目录; 溢出 = 检查过但有条目
    // 被挤出本页 (两者都意味着后续页非空)
    page.hasMore = stoppedEarly || overflowed;
    return page;
}

std::vector<SessionStore::SessionSearchHit>
    SessionCatalog::searchSessions(std::string_view keyword, size_t limit) {
    std::vector<SessionStore::SessionSearchHit> out;
    if (keyword.empty()) {
        return out;
    }
    const auto pattern = "%" + escapeLikeKeyword(keyword) + "%";
    if (limit == 0) {
        limit = SessionStore::kSearchDefaultLimit;
    }

    const auto dirs = snapshotSessionDirs(db_);
    for (const auto& dir : dirs) {
        SessionStore::SessionSearchHit hit;
        hit.info.sessionId = dir.filename().string();
        readSessionDirMeta(dir, hit.info);

        const auto dbFile = dir / "session.db";
        agentxx::util::catchError<bool>(
            [&]() -> bool {
                agentxx::util::SqliteDb db;
                db.open(dbFile.string());
                // 标题命中
                auto titleStmt = db.prepare(
                    "SELECT 1 FROM meta WHERE key = 'title' AND value LIKE ? ESCAPE '\\'"
                );
                titleStmt.bindText(1, pattern);
                if (titleStmt.step()) {
                    hit.titleMatch = true;
                    out.push_back(std::move(hit));
                    return true;
                }
                // 正文命中: 取最后一条命中的消息文本作为片段
                auto textStmt
                    = db.prepare("SELECT json_extract(json, '$.text') FROM view_message "
                                 "WHERE json_extract(json, '$.text') LIKE ? ESCAPE '\\' "
                                 "ORDER BY seq DESC LIMIT 1");
                textStmt.bindText(1, pattern);
                if (textStmt.step() && !textStmt.columnIsNull(0)) {
                    hit.snippet = makeSearchSnippet(textStmt.columnText(0), keyword);
                    out.push_back(std::move(hit));
                }
                return true;
            },
            [&](std::string errmsg) -> bool {
                XX_LOGD(
                    "SessionStore: searchSessions skip {} ({})",
                    dir.filename().string(),
                    errmsg
                );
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

bool SessionCatalog::setTitle(std::string_view sessionId, std::string_view title) {
    if (title.empty()) {
        return false;
    }
    return db_.accessOp(sessionId, "setSessionTitle", [&](agentxx::util::SqliteDb& db) {
        SessionDb::runTransaction(db, [&]() {
            // 标题与来源一起提交: 界面据此区分"自动标题/用户改名"
            auto stmt = db.prepare("INSERT INTO meta(key, value) VALUES (?, ?) "
                                   "ON CONFLICT(key) DO UPDATE SET value = excluded.value");
            stmt.bindText(1, kMetaTitle);
            stmt.bindText(2, title);
            stmt.step();
            stmt.reset();
            stmt.bindText(1, kMetaTitleSource);
            stmt.bindText(2, "user");
            stmt.step();
        });
    });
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
