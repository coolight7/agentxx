#include "agentxx/agent/session_journal_db.h"

#include "agentxx/agent/session_catalog.h"
#include "agentxx/agent/session_db.h"
#include "agentxx/agent/session_tables.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <fmt/format.h>
#include <stdexcept>

namespace agentxx {
namespace agent {

namespace {

using session_store_detail::kMetaCommittedSeq;
using session_store_detail::kMetaLastActiveMs;
using session_store_detail::kMetaMsgIdCounter;
using session_store_detail::kMetaProjectionSeq;
using session_store_detail::kMetaSessionId;
using session_store_detail::kMetaTitle;
using session_store_detail::kMetaTitleSource;
using session_store_detail::kMetaViewSeqCounter;
using session_store_detail::kMetaWriterEpoch;

/// 持久化轻量化: 剥离附件的 dataUrl (Base64 数据), 仅保留文件路径与元数据
ViewMessage stripAttachmentDataUrl(const ViewMessage& msg) {
    if (msg.attachments.empty()) {
        return msg;
    }
    ViewMessage copy = msg;
    for (auto& att : copy.attachments) {
        att.dataUrl.clear();
    }
    return copy;
}

/// 事件种类编号是否在当前支持的范围里
bool eventKindKnown(uint32_t kind) noexcept {
    return kind >= static_cast<uint32_t>(SessionEventKind::ViewAppend)
           && kind <= static_cast<uint32_t>(SessionEventKind::Recovery);
}

/// 把日志里的一帧还原成事件; 种类未知或载荷不是 JSON 对象时抛出 (视为日志损坏)
SessionEvent eventFromFrame(const SessionJournalFrame& frame) {
    if (!eventKindKnown(frame.kind)) {
        throw std::runtime_error{fmt::format(
            "SessionStore: unknown session journal event kind {} at seq {}",
            frame.kind,
            frame.seq
        )};
    }
    SessionEvent event;
    event.kind    = static_cast<SessionEventKind>(frame.kind);
    event.payload = utilxx_base::Json::parse(frame.payload);
    if (!event.payload.is_object()) {
        throw std::runtime_error{
            fmt::format("SessionStore: session journal payload at seq {} is not an object",
                        frame.seq)
        };
    }
    return event;
}

/// 把序号 `(afterSeq, upToSeq]` 的日志帧逐条应用到投影表
/// - 调用方负责事务, 并且在重放前清空投影表 (或确认投影只落后一段连续的帧)
void replayIntoProjection(
    agentxx::util::SqliteDb& db,
    std::string_view         sessionId,
    uint64_t                 afterSeq,
    uint64_t                 upToSeq
) {
    for (const auto& frame : SessionJournalDb::readFrames(db, afterSeq, upToSeq)) {
        const auto event = eventFromFrame(frame);
        SessionJournalDb::applyProjection(db, sessionId, event);
    }
}

/// 重放时把一条用量记录累计到聚合里 (与 usage 表的 readSummary 用同样的规则)
void accumulateUsage(
    SessionStore::UsageSummary& sum,
    const utilxx_base::Json&    record
) {
    sum.calls += 1;
    if (!record.value("ok", true)) {
        sum.failedCalls += 1;
    }
    sum.promptTokens += record.value<int64_t>("promptTokens", 0);
    sum.completionTokens += record.value<int64_t>("completionTokens", 0);
    sum.totalTokens += record.value<int64_t>("totalTokens", 0);
    sum.cachedPromptTokens += record.value<int64_t>("cachedPromptTokens", 0);
    sum.cacheWritePromptTokens += record.value<int64_t>("cacheWritePromptTokens", 0);
    sum.reasoningTokens += record.value<int64_t>("reasoningTokens", 0);
}

/// 重放时的自动标题规则: 首条用户/事件消息的单行预览, 已有标题时不覆盖
/// (与 ViewMessageTable::applyAppend 里 `ON CONFLICT DO NOTHING` 的写入对应)
void applyReplayAutoTitle(SessionJournalDb::ReplayedSession& out, const ViewMessage& msg) {
    if ((msg.role != ViewMessage::Role::User && msg.role != ViewMessage::Role::Event)
        || msg.text.empty() || !out.title.empty()) {
        return;
    }
    auto title = sessionTitlePreview(msg.text, 60);
    if (!title.empty()) {
        out.title = std::move(title);
    }
}

} // namespace

// ---------------------------------------------------------------------------
// meta 里的进度计数与写入方代次
// ---------------------------------------------------------------------------

uint64_t SessionJournalDb::readMetaU64(agentxx::util::SqliteDb& db, std::string_view key) {
    auto stmt = db.prepare("SELECT value FROM meta WHERE key = ?");
    stmt.bindText(1, key);
    if (!stmt.step()) {
        return 0;
    }
    const auto value = stmt.columnInt64(0);
    return value > 0 ? static_cast<uint64_t>(value) : 0;
}

void SessionJournalDb::writeMetaU64(
    agentxx::util::SqliteDb& db,
    std::string_view         key,
    uint64_t                 value
) {
    auto stmt = db.prepare("INSERT INTO meta(key, value) VALUES (?, ?) "
                           "ON CONFLICT(key) DO UPDATE SET value = excluded.value");
    stmt.bindText(1, key);
    stmt.bindInt64(2, static_cast<int64_t>(value));
    stmt.step();
}

uint64_t SessionJournalDb::committedSeq(agentxx::util::SqliteDb& db) {
    return readMetaU64(db, kMetaCommittedSeq);
}

uint64_t SessionJournalDb::projectionSeq(agentxx::util::SqliteDb& db) {
    return readMetaU64(db, kMetaProjectionSeq);
}

void SessionJournalDb::writeProgress(
    agentxx::util::SqliteDb& db,
    uint64_t                 committed,
    uint64_t                 projection
) {
    writeMetaU64(db, kMetaCommittedSeq, committed);
    writeMetaU64(db, kMetaProjectionSeq, projection);
}

uint64_t SessionJournalDb::claimWriterEpoch(agentxx::util::SqliteDb& db) {
    uint64_t epoch = 0;
    SessionDb::runTransaction(db, [&]() {
        epoch = readMetaU64(db, kMetaWriterEpoch) + 1;
        writeMetaU64(db, kMetaWriterEpoch, epoch);
    });
    return epoch;
}

// ---------------------------------------------------------------------------
// 日志帧读写
// ---------------------------------------------------------------------------

uint64_t SessionJournalDb::appendEvent(agentxx::util::SqliteDb& db, const SessionEvent& event) {
    // 序号 = 已提交序号 + 1: 追加只能在提交前缀的末尾接上
    const uint64_t seq   = committedSeq(db) + 1;
    const auto     frame = makeSessionJournalFrame(event);
    auto           stmt  = db.prepare("INSERT INTO journal(seq, kind, payload, length, crc32) "
                                      "VALUES (?, ?, ?, ?, ?)");
    stmt.bindInt64(1, static_cast<int64_t>(seq));
    stmt.bindInt64(2, static_cast<int64_t>(frame.kind));
    stmt.bindText(3, frame.payload);
    stmt.bindInt64(4, static_cast<int64_t>(frame.length));
    stmt.bindInt64(5, static_cast<int64_t>(frame.crc32));
    stmt.step();
    return seq;
}

uint64_t SessionJournalDb::commitEvent(
    agentxx::util::SqliteDb& db,
    std::string_view         sessionId,
    const SessionEvent&      event
) {
    uint64_t seq = 0;
    SessionDb::runTransaction(db, [&]() {
        seq = appendEvent(db, event);
        applyProjection(db, sessionId, event);
        // 一条事件一条投影, 两者的进度一起前进 (同一事务里)
        writeProgress(db, seq, seq);
    });
    return seq;
}

std::vector<SessionJournalFrame>
    SessionJournalDb::readFrames(agentxx::util::SqliteDb& db, uint64_t afterSeq, uint64_t upToSeq) {
    std::vector<SessionJournalFrame> out;
    auto                             stmt = db.prepare(
        "SELECT seq, kind, payload, length, crc32 FROM journal "
        "WHERE seq > ? AND seq <= ? ORDER BY seq"
    );
    stmt.bindInt64(1, static_cast<int64_t>(afterSeq));
    stmt.bindInt64(2, static_cast<int64_t>(upToSeq));
    while (stmt.step()) {
        SessionJournalFrame frame;
        frame.seq     = static_cast<uint64_t>(stmt.columnInt64(0));
        frame.kind    = static_cast<uint32_t>(stmt.columnInt64(1));
        frame.payload = stmt.columnText(2);
        frame.length  = static_cast<uint64_t>(stmt.columnInt64(3));
        frame.crc32   = static_cast<uint32_t>(stmt.columnInt64(4));
        out.push_back(std::move(frame));
    }
    return out;
}

void SessionJournalDb::deleteFrom(agentxx::util::SqliteDb& db, uint64_t fromSeq) {
    auto stmt = db.prepare("DELETE FROM journal WHERE seq >= ?");
    stmt.bindInt64(1, static_cast<int64_t>(fromSeq));
    stmt.step();
}

SessionJournalDb::CheckResult SessionJournalDb::validate(
    agentxx::util::SqliteDb& db,
    uint64_t                 committed
) {
    CheckResult out;
    auto        stmt = db.prepare("SELECT seq, kind, payload, length, crc32 FROM journal "
                                  "WHERE seq <= ? ORDER BY seq");
    stmt.bindInt64(1, static_cast<int64_t>(committed));
    uint64_t expected = 1;
    uint64_t badSeq   = 0;
    bool     damaged  = false;
    while (stmt.step()) {
        const auto seq = static_cast<uint64_t>(stmt.columnInt64(0));
        if (damaged) {
            // 损坏的帧后面还有帧: 中间损坏, 不能自动裁掉
            out.status   = CheckStatus::Corrupted;
            out.badSeq   = badSeq;
            out.validSeq = badSeq - 1;
            return out;
        }
        if (seq != expected) {
            // 序号不连续: 中间缺帧
            out.status   = CheckStatus::Corrupted;
            out.badSeq   = expected;
            out.validSeq = expected - 1;
            return out;
        }
        SessionJournalFrame frame;
        frame.seq     = seq;
        frame.kind    = static_cast<uint32_t>(stmt.columnInt64(1));
        frame.payload = stmt.columnText(2);
        frame.length  = static_cast<uint64_t>(stmt.columnInt64(3));
        frame.crc32   = static_cast<uint32_t>(stmt.columnInt64(4));
        if (!sessionJournalFrameValid(frame)) {
            damaged = true;
            badSeq  = seq;
            continue;
        }
        out.frameCount += 1;
        ++expected;
    }
    if (damaged) {
        // 最后一帧坏了 (后面没有帧): 尾部不完整
        out.status   = CheckStatus::TornTail;
        out.badSeq   = badSeq;
        out.validSeq = badSeq - 1;
        return out;
    }
    if (expected <= committed) {
        // 已提交序号之后缺帧: 尾部不完整
        out.status   = CheckStatus::TornTail;
        out.badSeq   = expected;
        out.validSeq = expected - 1;
        return out;
    }
    out.status   = CheckStatus::Ok;
    out.validSeq = committed;
    out.badSeq   = 0;
    return out;
}

// ---------------------------------------------------------------------------
// 投影
// ---------------------------------------------------------------------------

void SessionJournalDb::applyProjection(
    agentxx::util::SqliteDb& db,
    std::string_view         sessionId,
    const SessionEvent&      event
) {
    const auto& p = event.payload;
    switch (event.kind) {
        case SessionEventKind::ViewAppend: {
            const auto msg = ViewMessage::fromJson(p.at("msg"));
            ViewMessageTable::applyAppend(
                db,
                sessionId,
                msg,
                p.value<uint64_t>("msgIdCounter", 0),
                p.value<uint64_t>("viewSeq", 0)
            );
            break;
        }
        case SessionEventKind::ViewUpdate: {
            ViewMessageTable::applyUpdate(db, ViewMessage::fromJson(p.at("msg")));
            break;
        }
        case SessionEventKind::ViewRewrite: {
            std::vector<ViewMessage> msgs;
            const auto&              arr = p.at("msgs");
            if (arr.is_array()) {
                msgs.reserve(arr.size());
                for (const auto& item : arr) {
                    msgs.push_back(ViewMessage::fromJson(item));
                }
            }
            ViewMessageTable::applyRewrite(
                db,
                sessionId,
                msgs,
                p.value<uint64_t>("msgIdCounter", 0),
                p.value<uint64_t>("viewSeqCounter", 0)
            );
            break;
        }
        case SessionEventKind::LlmContextSave: {
            LlmContextTable::applySave(db, p.value("json", std::string{}));
            break;
        }
        case SessionEventKind::InputAdd: {
            const auto&                    r = p.at("record");
            SessionStore::SessionInputRecord rec;
            rec.id          = r.value("id", std::string{});
            rec.payload     = r.value("payload", std::string{});
            rec.delivery    = r.value("delivery", std::string{});
            rec.status      = r.value("status", std::string{});
            rec.admittedSeq = r.value<int64_t>("admittedSeq", 0);
            rec.promotedSeq = r.value<int64_t>("promotedSeq", 0);
            rec.createdMs   = r.value<int64_t>("createdMs", 0);
            SessionInputTable::applyAdd(db, rec);
            break;
        }
        case SessionEventKind::InputPromote: {
            SessionInputTable::applyPromoted(
                db,
                p.value("id", std::string{}),
                static_cast<uint64_t>(p.value<int64_t>("promotedSeq", 0))
            );
            break;
        }
        case SessionEventKind::InputStatus: {
            SessionInputTable::applyStatus(
                db,
                p.value("id", std::string{}),
                p.value("status", std::string{})
            );
            break;
        }
        case SessionEventKind::UsageAdd: {
            const auto&              r = p.at("record");
            SessionStore::UsageRecord rec;
            rec.model                  = r.value("model", std::string{});
            rec.errorKind              = r.value("errorKind", std::string{});
            rec.timeMs                 = r.value<int64_t>("timeMs", 0);
            rec.promptTokens           = r.value<int64_t>("promptTokens", 0);
            rec.completionTokens       = r.value<int64_t>("completionTokens", 0);
            rec.totalTokens            = r.value<int64_t>("totalTokens", 0);
            rec.cachedPromptTokens     = r.value<int64_t>("cachedPromptTokens", 0);
            rec.cacheWritePromptTokens = r.value<int64_t>("cacheWritePromptTokens", 0);
            rec.reasoningTokens        = r.value<int64_t>("reasoningTokens", 0);
            rec.ok                     = r.value("ok", true);
            UsageTable::applyAdd(db, rec);
            break;
        }
        case SessionEventKind::TitleSet: {
            SessionCatalog::applyTitle(
                db,
                p.value("title", std::string{}),
                p.value("source", std::string{})
            );
            break;
        }
        case SessionEventKind::Recovery: {
            // 恢复事件只记在日志里, 不改投影
            break;
        }
    }
}

void SessionJournalDb::clearProjection(agentxx::util::SqliteDb& db) {
    db.exec("DELETE FROM view_message");
    db.exec("DELETE FROM llm_context");
    db.exec("DELETE FROM session_input");
    db.exec("DELETE FROM usage");
    for (const auto key :
         {kMetaMsgIdCounter,
          kMetaViewSeqCounter,
          kMetaTitle,
          kMetaTitleSource,
          kMetaLastActiveMs,
          kMetaSessionId}) {
        auto stmt = db.prepare("DELETE FROM meta WHERE key = ?");
        stmt.bindText(1, key);
        stmt.step();
    }
}

uint64_t SessionJournalDb::nextViewSeq(agentxx::util::SqliteDb& db) {
    auto stmt = db.prepare("SELECT COALESCE(MAX(seq), 0) + 1 FROM view_message");
    if (stmt.step()) {
        return static_cast<uint64_t>(stmt.columnInt64(0));
    }
    return 1;
}

SessionJournalDb::ReplayedSession SessionJournalDb::replay(
    agentxx::util::SqliteDb& db,
    uint64_t                 upToSeq
) {
    ReplayedSession out;
    for (const auto& frame : readFrames(db, 0, upToSeq)) {
        const auto  event = eventFromFrame(frame);
        const auto& p     = event.payload;
        switch (event.kind) {
            case SessionEventKind::ViewAppend: {
                out.viewMessages.push_back(ViewMessage::fromJson(p.at("msg")));
                out.viewSeqs.push_back(p.value<uint64_t>("viewSeq", 0));
                out.msgIdCounter
                    = std::max(out.msgIdCounter, p.value<uint64_t>("msgIdCounter", 0));
                out.lastViewSeq = std::max(out.lastViewSeq, p.value<uint64_t>("viewSeq", 0));
                applyReplayAutoTitle(out, out.viewMessages.back());
                break;
            }
            case SessionEventKind::ViewUpdate: {
                const auto msg = ViewMessage::fromJson(p.at("msg"));
                if (!msg.id.empty()) {
                    for (auto& row : out.viewMessages) {
                        if (row.id == msg.id) {
                            row = msg;
                            break;
                        }
                    }
                }
                break;
            }
            case SessionEventKind::ViewRewrite: {
                out.viewMessages.clear();
                out.viewSeqs.clear();
                const auto& arr = p.at("msgs");
                if (arr.is_array()) {
                    out.viewMessages.reserve(arr.size());
                    out.viewSeqs.reserve(arr.size());
                    for (const auto& item : arr) {
                        out.viewMessages.push_back(ViewMessage::fromJson(item));
                        // 重写的行序号从 1 开始（与 ViewMessageTable::applyRewrite 一致）
                        out.viewSeqs.push_back(out.viewSeqs.size() + 1);
                    }
                }
                out.msgIdCounter = p.value<uint64_t>("msgIdCounter", 0);
                out.lastViewSeq  = p.value<uint64_t>("viewSeqCounter", 0);
                break;
            }
            case SessionEventKind::LlmContextSave: {
                try {
                    out.llmMessages
                        = utilxx_base::Json::parse(p.value("json", std::string{}));
                } catch (...) {
                    // 与读取投影表一样: 上下文解析失败按空上下文处理
                    out.llmMessages = utilxx_base::Json::array();
                }
                break;
            }
            case SessionEventKind::InputAdd:
            case SessionEventKind::InputPromote:
            case SessionEventKind::InputStatus: {
                // 收件箱条目不影响会话加载结果
                break;
            }
            case SessionEventKind::UsageAdd: {
                accumulateUsage(out.usage, p.at("record"));
                break;
            }
            case SessionEventKind::TitleSet: {
                out.title = p.value("title", std::string{});
                break;
            }
            case SessionEventKind::Recovery: {
                break;
            }
        }
        out.appliedSeq = frame.seq;
    }
    return out;
}

void SessionJournalDb::recover(agentxx::util::SqliteDb& db, std::string_view sessionId) {
    const uint64_t committed  = committedSeq(db);
    const uint64_t projection = projectionSeq(db);
    const auto     check      = validate(db, committed);
    if (check.status == CheckStatus::Corrupted) {
        // 中间损坏: 不自动裁掉, 拒绝打开 (调用方关闭连接并记写失败原因)
        throw std::runtime_error{fmt::format(
            "SessionStore: session journal of {} is damaged at seq {} (committed {}, valid {}): "
            "refusing to open",
            sessionId,
            check.badSeq,
            committed,
            check.validSeq
        )};
    }
    if (check.status == CheckStatus::TornTail) {
        XX_LOGW(
            "SessionStore: session journal of {} has an incomplete tail at seq {} (committed "
            "{}); truncating to seq {} and rebuilding the projection",
            sessionId,
            check.badSeq,
            committed,
            check.validSeq
        );
        SessionDb::runTransaction(db, [&]() {
            deleteFrom(db, check.validSeq + 1);
            clearProjection(db);
            replayIntoProjection(db, sessionId, 0, check.validSeq);
            writeProgress(db, check.validSeq, check.validSeq);
            // 记一条恢复事件: 序号紧接最后一条完整帧, 不改投影
            const auto recovery
                = makeRecoveryEvent("incomplete tail truncated", check.validSeq, committed);
            const uint64_t seq = appendEvent(db, recovery);
            applyProjection(db, sessionId, recovery);
            writeProgress(db, seq, seq);
        });
        return;
    }
    if (projection == committed) {
        // 正常: 清掉已提交前缀之外的帧 (正常事务提交后不会有)
        deleteFrom(db, committed + 1);
        return;
    }
    if (projection < committed) {
        XX_LOGW(
            "SessionStore: projection of {} is behind the journal (projection {}, committed "
            "{}); replaying the missing events",
            sessionId,
            projection,
            committed
        );
        SessionDb::runTransaction(db, [&]() {
            replayIntoProjection(db, sessionId, projection, committed);
            writeProgress(db, committed, committed);
        });
        return;
    }
    // 投影跑到了日志前面: 进度计数不一致, 按日志整份重建
    XX_LOGW(
        "SessionStore: projection of {} is ahead of the journal (projection {}, committed {}); "
        "rebuilding the projection",
        sessionId,
        projection,
        committed
    );
    SessionDb::runTransaction(db, [&]() {
        clearProjection(db);
        replayIntoProjection(db, sessionId, 0, committed);
        writeProgress(db, committed, committed);
    });
}

// ---------------------------------------------------------------------------
// 事件载荷构造
// ---------------------------------------------------------------------------

SessionEvent SessionJournalDb::makeViewAppendEvent(
    const ViewMessage& msg,
    uint64_t           msgIdCounter,
    uint64_t           viewSeq
) {
    SessionEvent event;
    event.kind                    = SessionEventKind::ViewAppend;
    event.payload                 = utilxx_base::Json::object();
    event.payload["msg"]          = stripAttachmentDataUrl(msg).toJson();
    event.payload["msgIdCounter"] = msgIdCounter;
    event.payload["viewSeq"]      = viewSeq;
    return event;
}

SessionEvent SessionJournalDb::makeViewUpdateEvent(const ViewMessage& msg) {
    SessionEvent event;
    event.kind           = SessionEventKind::ViewUpdate;
    event.payload        = utilxx_base::Json::object();
    event.payload["msg"] = stripAttachmentDataUrl(msg).toJson();
    return event;
}

SessionEvent SessionJournalDb::makeViewRewriteEvent(
    const std::vector<ViewMessage>& msgs,
    uint64_t                        msgIdCounter,
    uint64_t                        viewSeqCounter
) {
    SessionEvent event;
    event.kind = SessionEventKind::ViewRewrite;
    event.payload = utilxx_base::Json::object();
    auto arr      = utilxx_base::Json::array();
    for (const auto& msg : msgs) {
        arr.push_back(stripAttachmentDataUrl(msg).toJson());
    }
    event.payload["msgs"]           = std::move(arr);
    event.payload["msgIdCounter"]   = msgIdCounter;
    event.payload["viewSeqCounter"] = viewSeqCounter;
    return event;
}

SessionEvent SessionJournalDb::makeLlmContextSaveEvent(std::string_view llmMessagesJson) {
    SessionEvent event;
    event.kind            = SessionEventKind::LlmContextSave;
    event.payload         = utilxx_base::Json::object();
    event.payload["json"] = std::string{llmMessagesJson};
    return event;
}

SessionEvent SessionJournalDb::makeInputAddEvent(const SessionStore::SessionInputRecord& record) {
    SessionEvent event;
    event.kind = SessionEventKind::InputAdd;
    event.payload = utilxx_base::Json::object();
    auto rec      = utilxx_base::Json::object();
    rec["id"]          = record.id;
    rec["payload"]     = record.payload;
    rec["delivery"]    = record.delivery;
    rec["status"]      = record.status;
    rec["admittedSeq"] = record.admittedSeq;
    rec["promotedSeq"] = record.promotedSeq;
    rec["createdMs"]   = record.createdMs;
    event.payload["record"] = std::move(rec);
    return event;
}

SessionEvent SessionJournalDb::makeInputPromoteEvent(std::string_view id, uint64_t promotedSeq) {
    SessionEvent event;
    event.kind                = SessionEventKind::InputPromote;
    event.payload             = utilxx_base::Json::object();
    event.payload["id"]       = std::string{id};
    event.payload["promotedSeq"] = static_cast<int64_t>(promotedSeq);
    return event;
}

SessionEvent SessionJournalDb::makeInputStatusEvent(std::string_view id, std::string_view status) {
    SessionEvent event;
    event.kind            = SessionEventKind::InputStatus;
    event.payload         = utilxx_base::Json::object();
    event.payload["id"]   = std::string{id};
    event.payload["status"] = std::string{status};
    return event;
}

SessionEvent SessionJournalDb::makeUsageAddEvent(const SessionStore::UsageRecord& record) {
    SessionEvent event;
    event.kind = SessionEventKind::UsageAdd;
    event.payload = utilxx_base::Json::object();
    auto rec      = utilxx_base::Json::object();
    rec["model"]                  = record.model;
    rec["errorKind"]              = record.errorKind;
    rec["timeMs"]                 = record.timeMs;
    rec["promptTokens"]           = record.promptTokens;
    rec["completionTokens"]       = record.completionTokens;
    rec["totalTokens"]            = record.totalTokens;
    rec["cachedPromptTokens"]     = record.cachedPromptTokens;
    rec["cacheWritePromptTokens"] = record.cacheWritePromptTokens;
    rec["reasoningTokens"]        = record.reasoningTokens;
    rec["ok"]                     = record.ok;
    event.payload["record"]       = std::move(rec);
    return event;
}

SessionEvent SessionJournalDb::makeTitleSetEvent(std::string_view title, std::string_view source) {
    SessionEvent event;
    event.kind             = SessionEventKind::TitleSet;
    event.payload          = utilxx_base::Json::object();
    event.payload["title"] = std::string{title};
    event.payload["source"] = std::string{source};
    return event;
}

SessionEvent SessionJournalDb::makeRecoveryEvent(
    std::string_view note,
    uint64_t         validSeq,
    uint64_t         previousCommitted
) {
    SessionEvent event;
    event.kind                    = SessionEventKind::Recovery;
    event.payload                 = utilxx_base::Json::object();
    event.payload["note"]         = std::string{note};
    event.payload["validSeq"]     = validSeq;
    event.payload["previousCommitted"] = previousCommitted;
    return event;
}

} // namespace agent
} // namespace agentxx
