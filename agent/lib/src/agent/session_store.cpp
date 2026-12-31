#include "agentxx/agent/session_store.h"

#include "agentxx/agent/session_catalog.h"
#include "agentxx/agent/session_db.h"
#include "agentxx/agent/session_journal_db.h"
#include "agentxx/agent/session_list_db.h"
#include "agentxx/agent/session_tables.h"
#include "agentxx/util/exception.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <cstddef>
#include <fmt/format.h>

namespace agentxx {
namespace agent {

namespace {

/// 会话名称预览: 取首行并截断到 max 个 UTF-8 字符 (避免弹窗展示过宽)
///
/// - 自动标题 (会话写入磁盘时取首条用户消息的预览) 与界面显示当前会话标题共用同一规则
///   (对内实现; 对外声明见 session_store.h)
/// - 只取首行并去掉行尾回车/空格; 超过 max 个字符时截断并追加 "..."
std::string previewOfTitle(std::string_view s, size_t max) {
    const auto  nl = s.find('\n');
    std::string line{(nl == std::string_view::npos) ? s : s.substr(0, nl)};
    // 去除行尾回车 (Windows 换行符 \r\n)
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
    }
    // 按 UTF-8 字符数截断 (中文字符为多字节, 不能按字节切)
    size_t count = 0;
    size_t i     = 0;
    while (i < line.size() && count < max) {
        const auto c    = static_cast<unsigned char>(line[i]);
        size_t     step = 1;
        if (c >= 0xf0) {
            step = 4;
        } else if (c >= 0xe0) {
            step = 3;
        } else if (c >= 0xc0) {
            step = 2;
        }
        if (i + step > line.size()) {
            break;
        }
        i += step;
        ++count;
    }
    if (i < line.size()) {
        line.resize(i);
        line += "...";
    }
    return line;
}

} // namespace

/// SessionStore 的实现组成: 连接与恢复 (SessionDb) + 各表读写对象 + 目录检索
///
/// 写入都经日志事件 (SessionJournalDb::commitEvent): 日志帧、投影与进度同一事务;
/// 各表对象只保留读取与投影应用方法。
struct SessionStore::Impl {
    SessionDb         db;
    SessionListDb     listDb;
    ViewMessageTable  viewMessages;
    SessionInputTable sessionInputs;
    UsageTable        usage;
    ShareStoreTable   shareStore;
    SessionCatalog    catalog;

    Impl(std::string rootDir, bool enableWriterLease) :
        db(std::move(rootDir), enableWriterLease),
        listDb(db.rootDir()),
        viewMessages(db),
        sessionInputs(db),
        usage(db),
        shareStore(db),
        catalog(db) {}
};

static_assert(
    SessionStore::kSchemaVersion == SessionDb::kSchemaVersion,
    "SessionStore::kSchemaVersion must match SessionDb::kSchemaVersion"
);

std::string sessionTitlePreview(std::string_view text, size_t max) {
    return previewOfTitle(text, max);
}

SessionStore::SessionStore(std::string rootDir, bool enableWriterLease) :
    impl_(std::make_unique<Impl>(std::move(rootDir), enableWriterLease)) {}

SessionStore::~SessionStore() = default;

const std::string& SessionStore::rootDir() const noexcept {
    return impl_->db.rootDir();
}

bool SessionStore::writerLeaseEnabled() const noexcept {
    return impl_->db.writerLeaseEnabled();
}

std::string SessionStore::sanitizeSessionId(std::string_view sessionId) {
    return SessionDb::sanitizeSessionId(sessionId);
}

bool SessionStore::sessionDataDirExists(std::string_view sessionId) const {
    return impl_->db.sessionDataDirExists(sessionId);
}

std::string SessionStore::lastWriteError(std::string_view sessionId) const {
    return impl_->db.lastWriteError(sessionId);
}

std::string SessionStore::sessionFormatError(std::string_view sessionId) {
    return impl_->db.sessionFormatError(sessionId);
}

SessionStore::LoadedSession SessionStore::loadSession(std::string_view sessionId, size_t tailCount) {
    LoadedSession out;
    // 只读路径: 用临时连接直接读文件, 不获取写租约
    // - 另一进程正在写该会话 (持有写租约) 时, 本进程仍可读取历史, 不会因
    //   读操作而互相阻塞; 写操作才需要租约
    // - 文件不存在 = 从未写入过, 直接返回空 (避免只读访问创建目录/空文件)
    // - 库版本不是当前版本时拒绝读取
    auto db = impl_->db.openRead(sessionId, "loadSession");
    if (!db) {
        return out;
    }
    // 会话日志校验: 日志是会话的权威记录
    // - 中间损坏: 拒绝打开 (记日志并按空结构返回)
    // - 尾部不完整或投影表落后: 按完整帧在内存里重放, 得到与投影一致的会话状态
    //   (库内修复在下次打开写连接时做, 见 SessionJournalDb::recover)
    // - 日志完整且投影跟上: 直接读投影表 (与原来同一条路径)
    uint64_t committed  = 0;
    uint64_t projection = 0;
    auto     check      = SessionJournalDb::CheckResult{};
    const bool journalRead = agentxx::util::catchError<bool>(
        [&]() -> bool {
            committed  = SessionJournalDb::committedSeq(*db);
            projection = SessionJournalDb::projectionSeq(*db);
            check      = SessionJournalDb::validate(*db, committed);
            // 写入方代次: 受检会话模块打开时从它起算
            out.writerEpoch
                = SessionJournalDb::readMetaU64(*db, session_store_detail::kMetaWriterEpoch);
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE(
                "SessionStore: loadSession({}) failed to check the session journal: {}",
                sessionId,
                errmsg
            );
            return false;
        }
    );
    if (!journalRead) {
        return out;
    }
    if (check.status == SessionJournalDb::CheckStatus::Corrupted) {
        XX_LOGE(
            "SessionStore: loadSession({}) refused: the session journal is damaged at seq {} "
            "(committed {}, valid {})",
            sessionId,
            check.badSeq,
            committed,
            check.validSeq
        );
        return out;
    }
    if (check.status == SessionJournalDb::CheckStatus::TornTail || projection != committed) {
        const uint64_t upToSeq = check.status == SessionJournalDb::CheckStatus::TornTail
                                     ? check.validSeq
                                     : committed;
        XX_LOGW(
            "SessionStore: loadSession({}) replays the session journal (committed {}, "
            "projection {}, valid {}, torn tail {})",
            sessionId,
            committed,
            projection,
            check.validSeq,
            check.status == SessionJournalDb::CheckStatus::TornTail
        );
        const bool replayed = agentxx::util::catchError<bool>(
            [&]() -> bool {
                const auto state = SessionJournalDb::replay(*db, upToSeq);
                const auto total = state.viewMessages.size();
                size_t     begin = 0;
                if (tailCount > 0 && total > tailCount) {
                    begin = total - tailCount;
                }
                out.viewMessages.assign(
                    state.viewMessages.begin() + static_cast<std::ptrdiff_t>(begin),
                    state.viewMessages.end()
                );
                for (auto& msg : out.viewMessages) {
                    normalizeLoadedViewMessage(msg);
                }
                // 窗口首条的绝对下标 = 首条消息的 seq - 1 (与 readWindow 用同一规则)
                if (begin < state.viewSeqs.size() && state.viewSeqs[begin] > 0) {
                    out.viewWindowBase = state.viewSeqs[begin] - 1;
                }
                out.llmMessages  = state.llmMessages;
                out.msgIdCounter = state.msgIdCounter;
                out.lastViewSeq  = state.lastViewSeq;
                out.usage        = state.usage;
                out.title        = state.title;
                out.journalSeq   = upToSeq;
                return true;
            },
            [&](std::string errmsg) -> bool {
                XX_LOGE("SessionStore: loadSession({}) replay failed: {}", sessionId, errmsg);
                return false;
            }
        );
        return replayed ? out : LoadedSession{};
    }
    // 分区恢复 (崩溃/断电后尽量少丢数据):
    // - 单行 JSON 解析失败 (历史遗留脏数据/编码异常) 只跳过该行, 不再整体丢弃
    // - 展示历史 / LLM 上下文 / meta 三段各自独立捕获, 一段失败不影响其余
    //   (三段共用上面打开的只读连接 [db])
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            ViewMessageTable::readWindow(
                *db,
                sessionId,
                tailCount,
                out.viewMessages,
                out.viewWindowBase
            );
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE(
                "SessionStore: loadSession({}) failed to read view history (keeping the part "
                "already restored): {}",
                sessionId,
                errmsg
            );
            return false;
        }
    );
    // meta: msgIdCounter / viewSeqCounter / 标题 (失败时按历史条数推算, 不丢弃历史)
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            SessionCatalog::readLoadedMeta(*db, out);
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE("SessionStore: loadSession({}) failed to read meta: {}", sessionId, errmsg);
            return false;
        }
    );
    // 会话累计用量 (usage 表聚合): 与历史一起读出, 供界面显示"本会话已消耗多少
    // token" (输入/输出/缓存命中); 用同一只读连接读取, 不取写租约
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            out.usage = UsageTable::readSummary(*db);
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE(
                "SessionStore: loadSession({}) failed to read usage totals: {}",
                sessionId,
                errmsg
            );
            return false;
        }
    );
    // 回退: 老数据没有 msgIdCounter / viewSeqCounter 记录时按库内行数恢复
    // - 必须走 SQL 统计, 不能用"解析行数": 只读尾窗时读到的行数不等于总行数
    if (out.msgIdCounter == 0 || out.lastViewSeq == 0) {
        agentxx::util::catchError<bool>(
            [&]() -> bool {
                ViewMessageTable::fillMissingCounters(*db, out.msgIdCounter, out.lastViewSeq);
                return true;
            },
            [&](std::string) -> bool {
                return false;
            }
        );
    }
    // LLM 上下文 (单行; 解析失败时保留空上下文, 展示历史不受影响)
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            LlmContextTable::read(*db, out.llmMessages);
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE(
                "SessionStore: loadSession({}) failed to read the LLM context (recovering with "
                "an empty context): {}",
                sessionId,
                errmsg
            );
            out.llmMessages = utilxx_base::Json::array();
            return false;
        }
    );
    out.journalSeq = committed;
    return out;
}

std::vector<SequencedViewMessage>
    SessionStore::loadViewMessagesAfter(std::string_view sessionId, uint64_t afterSeq, size_t limit) {
    return impl_->viewMessages.loadAfter(sessionId, afterSeq, limit);
}

std::vector<ViewMessage> SessionStore::loadViewMessagesPage(
    std::string_view sessionId,
    uint64_t         startIndex,
    uint32_t         count
) {
    return impl_->viewMessages.loadPage(sessionId, startIndex, count);
}

std::vector<SessionInfo> SessionStore::listSessions(
    const std::vector<std::string>& kinds,
    std::string*                    error
) {
    return impl_->catalog.listSessions(kinds, error);
}

SessionStore::SessionListPage SessionStore::listSessionsPage(
    int64_t                         beforeMs,
    std::string_view                beforeId,
    uint32_t                        limit,
    const std::vector<std::string>& kinds,
    std::string*                    error
) {
    return impl_->catalog.listSessionsPage(beforeMs, beforeId, limit, kinds, error);
}

bool SessionStore::appendViewMessage(
    std::string_view   sessionId,
    const ViewMessage& msg,
    uint64_t           msgIdCounter,
    uint64_t           seq
) {
    return impl_->db.writeOp(sessionId, "appendViewMessage", [&](agentxx::util::SqliteDb& db) {
        // seq == 0 的老调用方: 序号接着投影表里最大的序号往后排
        const uint64_t viewSeq = seq > 0 ? seq : SessionJournalDb::nextViewSeq(db);
        SessionJournalDb::commitEvent(
            db,
            sessionId,
            SessionJournalDb::makeViewAppendEvent(msg, msgIdCounter, viewSeq)
        );
        syncSessionListRow(impl_->listDb, sessionId, db);
    });
}

bool SessionStore::updateViewMessage(std::string_view sessionId, const ViewMessage& msg) {
    if (msg.id.empty()) {
        XX_LOGD("SessionStore: updateViewMessage({}) skipped (empty msg id)", sessionId);
        return false;
    }
    return impl_->db.writeOp(sessionId, "updateViewMessage", [&](agentxx::util::SqliteDb& db) {
        SessionJournalDb::commitEvent(
            db,
            sessionId,
            SessionJournalDb::makeViewUpdateEvent(msg)
        );
    });
}

bool SessionStore::viewMessageExists(std::string_view sessionId, std::string_view msgId) {
    return impl_->viewMessages.exists(sessionId, msgId);
}

bool SessionStore::rewriteViewMessages(
    std::string_view                sessionId,
    const std::vector<ViewMessage>& msgs,
    uint64_t                        msgIdCounter,
    uint64_t                        viewSeqCounter
) {
    return impl_->db.writeOp(sessionId, "rewriteViewMessages", [&](agentxx::util::SqliteDb& db) {
        SessionJournalDb::commitEvent(
            db,
            sessionId,
            SessionJournalDb::makeViewRewriteEvent(msgs, msgIdCounter, viewSeqCounter)
        );
        syncSessionListRow(impl_->listDb, sessionId, db);
    });
}

bool SessionStore::saveLlmMessages(std::string_view sessionId, std::string_view llmMessagesJson) {
    return impl_->db.writeOp(sessionId, "saveLlmMessages", [&](agentxx::util::SqliteDb& db) {
        SessionJournalDb::commitEvent(
            db,
            sessionId,
            SessionJournalDb::makeLlmContextSaveEvent(llmMessagesJson)
        );
    });
}

bool SessionStore::addSessionInput(
    std::string_view                        sessionId,
    const SessionStore::SessionInputRecord& record
) {
    if (record.id.empty()) {
        return false;
    }
    return impl_->db.writeOp(sessionId, "addSessionInput", [&](agentxx::util::SqliteDb& db) {
        SessionJournalDb::commitEvent(
            db,
            sessionId,
            SessionJournalDb::makeInputAddEvent(record)
        );
    });
}

bool SessionStore::markSessionInputPromoted(
    std::string_view sessionId,
    std::string_view id,
    uint64_t         promotedSeq
) {
    if (id.empty()) {
        return false;
    }
    return impl_->db.writeOp(
        sessionId,
        "markSessionInputPromoted",
        [&](agentxx::util::SqliteDb& db) {
            SessionJournalDb::commitEvent(
                db,
                sessionId,
                SessionJournalDb::makeInputPromoteEvent(id, promotedSeq)
            );
        }
    );
}

bool SessionStore::setSessionInputStatus(
    std::string_view sessionId,
    std::string_view id,
    std::string_view status
) {
    if (id.empty() || status.empty()) {
        return false;
    }
    return impl_->db.writeOp(sessionId, "setSessionInputStatus", [&](agentxx::util::SqliteDb& db) {
        SessionJournalDb::commitEvent(
            db,
            sessionId,
            SessionJournalDb::makeInputStatusEvent(id, status)
        );
    });
}

std::vector<SessionStore::SessionInputRecord>
    SessionStore::listSessionInputs(std::string_view sessionId, std::string_view statusFilter) {
    return impl_->sessionInputs.list(sessionId, statusFilter);
}

bool SessionStore::addUsage(std::string_view sessionId, const UsageRecord& record) {
    return impl_->db.writeOp(sessionId, "addUsage", [&](agentxx::util::SqliteDb& db) {
        SessionJournalDb::commitEvent(
            db,
            sessionId,
            SessionJournalDb::makeUsageAddEvent(record)
        );
    });
}

SessionStore::UsageSummary SessionStore::usageSummary(std::string_view sessionId) {
    return impl_->usage.summary(sessionId);
}

std::vector<SessionStore::UsageRecord>
    SessionStore::recentUsage(std::string_view sessionId, size_t limit) {
    return impl_->usage.recent(sessionId, limit);
}

std::string SessionStore::sessionTitle(std::string_view sessionId) {
    return impl_->catalog.title(sessionId);
}

std::string SessionStore::sessionTitleSource(std::string_view sessionId) {
    return impl_->catalog.titleSource(sessionId);
}

std::string SessionStore::metaText(std::string_view sessionId, std::string_view key) {
    std::string out;
    if (sessionId.empty() || key.empty()) {
        return out;
    }
    impl_->db.readOp(sessionId, "metaText", [&](agentxx::util::SqliteDb& db) {
        auto stmt = db.prepare("SELECT value FROM meta WHERE key = ?");
        stmt.bindText(1, key);
        if (stmt.step()) {
            out = stmt.columnText(0);
        }
    });
    return out;
}

bool SessionStore::setMetaText(
    std::string_view sessionId,
    std::string_view key,
    std::string_view value
) {
    if (sessionId.empty() || key.empty()) {
        return false;
    }
    return impl_->db.writeOp(sessionId, "setMetaText", [&](agentxx::util::SqliteDb& db) {
        if (value.empty()) {
            auto stmt = db.prepare("DELETE FROM meta WHERE key = ?");
            stmt.bindText(1, key);
            while (stmt.step()) {
            }
        } else {
            auto stmt = db.prepare(
                "INSERT INTO meta(key, value) VALUES(?, ?) "
                "ON CONFLICT(key) DO UPDATE SET value = excluded.value"
            );
            stmt.bindText(1, key);
            stmt.bindText(2, value);
            while (stmt.step()) {
            }
        }
        // 种类 / agent 类型 / 创建者会话决定会话列表的分类与字段, 写后同步索引行
        if (key == session_store_detail::kMetaAgentType
            || key == session_store_detail::kMetaSessionKind
            || key == session_store_detail::kMetaCreatorSessionId) {
            syncSessionListRow(impl_->listDb, sessionId, db);
        }
    });
}

bool SessionStore::setSessionTitle(std::string_view sessionId, std::string_view title) {
    if (title.empty()) {
        return false;
    }
    return impl_->db.writeOp(sessionId, "setSessionTitle", [&](agentxx::util::SqliteDb& db) {
        SessionJournalDb::commitEvent(
            db,
            sessionId,
            SessionJournalDb::makeTitleSetEvent(title, "user")
        );
        syncSessionListRow(impl_->listDb, sessionId, db);
    });
}

void SessionStore::noteWriterEpoch(std::string_view sessionId, uint64_t epoch) {
    if (sessionId.empty() || epoch == 0) {
        return;
    }
    impl_->db.writeOp(sessionId, "noteWriterEpoch", [&](agentxx::util::SqliteDb& db) {
        const uint64_t current
            = SessionJournalDb::readMetaU64(db, session_store_detail::kMetaWriterEpoch);
        if (epoch > current) {
            SessionJournalDb::writeMetaU64(db, session_store_detail::kMetaWriterEpoch, epoch);
        }
    });
}

std::vector<SessionStore::SessionSearchHit>
    SessionStore::searchSessions(
        std::string_view                keyword,
        size_t                          limit,
        const std::vector<std::string>& kinds,
        std::string*                    error
    ) {
    return impl_->catalog.searchSessions(keyword, limit, kinds, error);
}

std::optional<std::string>
    SessionStore::getShareStoreItem(std::string_view sessionId, std::string_view ns, size_t id) {
    return impl_->shareStore.get(sessionId, ns, id);
}

void SessionStore::setShareStoreItem(
    std::string_view sessionId,
    std::string_view ns,
    size_t           id,
    std::string_view value
) {
    impl_->shareStore.set(sessionId, ns, id, value);
}

std::optional<bool> SessionStore::updateShareStoreItem(
    std::string_view sessionId,
    std::string_view ns,
    size_t           id,
    std::string_view value
) {
    return impl_->shareStore.update(sessionId, ns, id, value);
}

size_t SessionStore::addShareStoreItem(
    std::string_view sessionId,
    std::string_view ns,
    std::string_view value
) {
    return impl_->shareStore.add(sessionId, ns, value);
}

size_t SessionStore::shareStoreLastId(std::string_view sessionId, std::string_view ns) {
    return impl_->shareStore.lastId(sessionId, ns);
}

} // namespace agent
} // namespace agentxx
