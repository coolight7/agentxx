#include "agentxx/agent/session_tables.h"

#include "agentxx/util/exception.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <fmt/format.h>

namespace agentxx {
namespace agent {

namespace {

/// 修正从库里读回的展示消息
///
/// - 提示消息的"运行中"标记 (`running`) 清掉: 它表示界面在折叠标记处显示加载
///   动画 (如"正在压缩上下文")。发起方在结束时用同一条消息 (同一 id) 的更新
///   副本清除它; 但进程在结束前退出/被杀死时, 库里留下的是带 `running` 的
///   副本 —— 重启后没有任何工作在跑, 若照旧渲染, 加载动画会一直转
/// - 仍在等待操作的中断行改为已过期: 中断询问是进程内的活状态, 重启后没有
///   对应的等待, 留着 Waiting 会让界面显示一个永远交不了的表单
void normalizeLoadedViewMessage(ViewMessage& msg) {
    if (msg.tip) {
        msg.tip->running = false;
    }
    if (msg.interrupt
        && msg.interrupt->interruptStatus == ViewMessage::InterruptStatus::Waiting) {
        msg.interrupt->interruptStatus = ViewMessage::InterruptStatus::Expired;
        msg.collapsed                  = true;
    }
}

/// 持久化轻量化：剥离附件的 dataUrl (Base64 数据)，仅保留文件路径与元数据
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

/// 序列化 JSON 文本并保证其 UTF-8 合法 (入库前统一入口):
/// - Json::dump 对 >= 0x80 的字节原样转发 (仅转义控制字符/引号/反斜杠), 若字符串
///   内容含非法 UTF-8 (如工具输出的 GBK/二进制文本), 写入数据库文本即为非法 UTF-8 JSON;
///   读取端 (simdjson) 要求 UTF-8, 解析该行会抛异常 —— 表现为会话历史/上下文
///   部分乃至整体无法恢复 (数据丢失)
/// - 此处对非法序列按 U+FFFD 修复 (仅替换本就非法的字节, 合法文本原样保留),
///   保证写入数据库的内容始终可被解析
std::string dumpJsonUtf8(const utilxx_base::Json& j) {
    std::string text = j.dump();
    // allowBackstop = true: 这里只看"是不是合法 UTF-8", 文本里本来就有 U+FFFD 也算合法
    // (默认参数还会把 U+FFFD 当成"不可用", 对每段含占位符的文本都白跑一遍修复)
    if (!utilxx_base::utf8IsAvail(text, /*allowBackstop=*/true)) {
        // 返回值表示"是否真的发生过替换" (此处仅关心修复后的文本内容)
        (void)utilxx_base::utf8Repair(text);
    }
    return text;
}

} // namespace

// ---------------------------------------------------------------------------
// ViewMessageTable
// ---------------------------------------------------------------------------

void ViewMessageTable::append(
    std::string_view   sessionId,
    const ViewMessage& msg,
    uint64_t           msgIdCounter,
    uint64_t           seq
) {
    db_.writeOp(sessionId, "appendViewMessage", [&](agentxx::util::SqliteDb& db) {
        SessionDb::runTransaction(db, [&]() {
            // 显式序号: seq > 0 时按调用方给的展示历史序号写入
            // (会话内单调递增, 与内存中的 viewMessages 一一对应); seq == 0
            // (老调用方) 才用库内自增
            auto insert
                = seq > 0
                      ? db.prepare("INSERT INTO view_message(seq, json, msg_id) VALUES (?, ?, ?)")
                      : db.prepare("INSERT INTO view_message(json, msg_id) VALUES (?, ?)");
            if (seq > 0) {
                insert.bindInt64(1, static_cast<int64_t>(seq));
                insert.bindText(2, dumpJsonUtf8(stripAttachmentDataUrl(msg).toJson()));
                insert.bindText(3, msg.id);
            } else {
                insert.bindText(1, dumpJsonUtf8(stripAttachmentDataUrl(msg).toJson()));
                insert.bindText(2, msg.id);
            }
            insert.step();

            // UPSERT 计数: 新线程首条消息时 meta 不存在, 需 INSERT
            auto meta = db.prepare("INSERT INTO meta(key, value) VALUES (?, ?) "
                                   "ON CONFLICT(key) DO UPDATE SET value = excluded.value");
            meta.bindText(1, session_store_detail::kMetaMsgIdCounter);
            meta.bindInt64(2, static_cast<int64_t>(msgIdCounter));
            meta.step();

            // 展示历史序号计数 (供重启后继续编号与增量补拉)
            if (seq > 0) {
                meta.reset();
                meta.bindText(1, session_store_detail::kMetaViewSeqCounter);
                meta.bindInt64(2, static_cast<int64_t>(seq));
                meta.step();
            }

            // ---- 会话列表元数据 (供 listSessions 展示, 与消息同事务提交) ----
            // 原始 sessionId (目录名经清洗后可能失真)
            meta.reset();
            meta.bindText(1, session_store_detail::kMetaSessionId);
            meta.bindText(2, std::string{sessionId});
            meta.step();
            // 最近活动时间: 取消息开始时间戳 (毫秒)
            if (msg.startTimeMs > 0) {
                meta.reset();
                meta.bindText(1, session_store_detail::kMetaLastActiveMs);
                meta.bindInt64(2, msg.startTimeMs);
                meta.step();
            }
            // 会话名称: 首条输入消息的单行预览 (仅首次写入, 不覆盖)
            // - 事件投递的输入同样算 (否则事件开头的会话没有标题)
            if ((msg.role == ViewMessage::Role::User || msg.role == ViewMessage::Role::Event)
                && !msg.text.empty()) {
                auto title = sessionTitlePreview(msg.text, 60);
                if (!title.empty()) {
                    auto titleStmt = db.prepare("INSERT INTO meta(key, value) VALUES (?, ?) "
                                                "ON CONFLICT(key) DO NOTHING");
                    titleStmt.bindText(1, session_store_detail::kMetaTitle);
                    titleStmt.bindText(2, title);
                    titleStmt.step();
                    // 标题来源: 自动标题 (用户改名会覆盖为 "user")
                    titleStmt.reset();
                    titleStmt.bindText(1, session_store_detail::kMetaTitleSource);
                    titleStmt.bindText(2, "auto");
                    titleStmt.step();
                }
            }
        });
    });
}

void ViewMessageTable::update(std::string_view sessionId, const ViewMessage& msg) {
    if (msg.id.empty()) {
        XX_LOGD("SessionStore: updateViewMessage({}) skipped (empty msg id)", sessionId);
        return;
    }
    db_.writeOp(sessionId, "updateViewMessage", [&](agentxx::util::SqliteDb& db) {
        auto payload = dumpJsonUtf8(stripAttachmentDataUrl(msg).toJson());

        // 主路径: 按 msg_id 索引列定位 (idx_view_message_msg_id)
        int64_t affected = 0;
        {
            auto update = db.prepare("UPDATE view_message SET json = ? WHERE msg_id = ?");
            update.bindText(1, payload);
            update.bindText(2, msg.id);
            update.step();
            auto changed = db.prepare("SELECT changes()");
            if (changed.step()) {
                affected = changed.columnInt64(0);
            }
        }
        if (affected == 0) {
            // 回退: 历史行 msg_id 为空 (老库迁移前写入且 json 中无 id) ——
            // 用 json_extract 定位并顺带补齐 msg_id (下次即走索引)
            auto update = db.prepare("UPDATE view_message SET json = ?, msg_id = ? "
                                     "WHERE msg_id IS NULL AND json_extract(json, '$.id') = ?");
            update.bindText(1, payload);
            update.bindText(2, msg.id);
            update.bindText(3, msg.id);
            update.step();
        }
    });
}

bool ViewMessageTable::exists(std::string_view sessionId, std::string_view msgId) {
    if (msgId.empty()) {
        return false;
    }
    bool found = false;
    db_.readOp(sessionId, "viewMessageExists", [&](agentxx::util::SqliteDb& db) {
        auto select = db.prepare("SELECT 1 FROM view_message WHERE msg_id = ? LIMIT 1");
        select.bindText(1, std::string{msgId});
        found = select.step();
    });
    return found;
}

void ViewMessageTable::rewrite(
    std::string_view                sessionId,
    const std::vector<ViewMessage>& msgs,
    uint64_t                        msgIdCounter,
    uint64_t                        viewSeqCounter
) {
    db_.writeOp(sessionId, "rewriteViewMessages", [&](agentxx::util::SqliteDb& db) {
        SessionDb::runTransaction(db, [&]() {
            // 整段替换: 先清空旧行再按新顺序写回 (seq 从 1 开始, 与内存下标一致)
            db.exec("DELETE FROM view_message");
            auto insert = db.prepare(
                "INSERT INTO view_message(seq, json, msg_id) VALUES (?, ?, ?)"
            );
            int64_t  lastActiveMs = 0;
            uint64_t seq          = 0;
            for (const auto& msg : msgs) {
                ++seq;
                insert.reset();
                insert.bindInt64(1, static_cast<int64_t>(seq));
                insert.bindText(2, dumpJsonUtf8(stripAttachmentDataUrl(msg).toJson()));
                insert.bindText(3, msg.id);
                insert.step();
                if (msg.startTimeMs > lastActiveMs) {
                    lastActiveMs = msg.startTimeMs;
                }
            }

            auto meta = db.prepare("INSERT INTO meta(key, value) VALUES (?, ?) "
                                   "ON CONFLICT(key) DO UPDATE SET value = excluded.value");
            meta.bindText(1, session_store_detail::kMetaMsgIdCounter);
            meta.bindInt64(2, static_cast<int64_t>(msgIdCounter));
            meta.step();
            meta.reset();
            meta.bindText(1, session_store_detail::kMetaViewSeqCounter);
            meta.bindInt64(2, static_cast<int64_t>(viewSeqCounter));
            meta.step();
            meta.reset();
            meta.bindText(1, session_store_detail::kMetaSessionId);
            meta.bindText(2, std::string{sessionId});
            meta.step();
            if (lastActiveMs > 0) {
                meta.reset();
                meta.bindText(1, session_store_detail::kMetaLastActiveMs);
                meta.bindInt64(2, lastActiveMs);
                meta.step();
            }
        });
    });
}

std::vector<ViewMessage>
    ViewMessageTable::loadPage(std::string_view sessionId, uint64_t startIndex, uint32_t count) {
    std::vector<ViewMessage> out;
    if (count == 0) {
        return out;
    }
    const int64_t endSeq = static_cast<int64_t>(startIndex) + static_cast<int64_t>(count);
    db_.readOp(sessionId, "loadViewMessagesPage", [&](agentxx::util::SqliteDb& db) {
        auto stmt = db.prepare(
            "SELECT json FROM view_message WHERE seq > ? AND seq <= ? ORDER BY seq"
        );
        stmt.bindInt64(1, static_cast<int64_t>(startIndex));
        stmt.bindInt64(2, endSeq);
        while (stmt.step()) {
            const auto jsonText = stmt.columnText(0);
            agentxx::util::catchError<bool>(
                [&]() -> bool {
                    auto msg = ViewMessage::fromJson(utilxx_base::Json::parse(jsonText));
                    normalizeLoadedViewMessage(msg);
                    out.push_back(std::move(msg));
                    return true;
                },
                [&](std::string errmsg) -> bool {
                    // 单行解析失败只跳过该行: 返回的条数会少于请求 (调用方按短页处理)
                    XX_LOGW(
                        "SessionStore: loadViewMessagesPage({}) skipped unparsable message: {}",
                        sessionId,
                        errmsg
                    );
                    return false;
                }
            );
        }
    });
    return out;
}

std::vector<SequencedViewMessage> ViewMessageTable::loadAfter(
    std::string_view sessionId,
    uint64_t         afterSeq,
    size_t           limit
) {
    std::vector<SequencedViewMessage> out;
    db_.readOp(sessionId, "loadViewMessagesAfter", [&](agentxx::util::SqliteDb& db) {
        auto stmt = limit > 0
                        ? db.prepare("SELECT seq, json FROM view_message WHERE seq > ? "
                                     "ORDER BY seq LIMIT ?")
                        : db.prepare("SELECT seq, json FROM view_message WHERE seq > ? "
                                     "ORDER BY seq");
        stmt.bindInt64(1, static_cast<int64_t>(afterSeq));
        if (limit > 0) {
            stmt.bindInt64(2, static_cast<int64_t>(limit));
        }
        while (stmt.step()) {
            SequencedViewMessage row;
            row.seq = static_cast<uint64_t>(stmt.columnInt64(0));
            // 单行解析失败只跳过该行 (与 loadSession 同一容错策略)
            const auto jsonText = stmt.columnText(1);
            agentxx::util::catchError<bool>(
                [&]() -> bool {
                    row.message = ViewMessage::fromJson(utilxx_base::Json::parse(jsonText));
                    normalizeLoadedViewMessage(row.message);
                    // 不过滤视觉为空的行: 它同样占一个绝对下标 (见 loadSession)
                    out.push_back(std::move(row));
                    return true;
                },
                [&](std::string errmsg) -> bool {
                    XX_LOGW(
                        "SessionStore: loadViewMessagesAfter({}) skipped unparsable message "
                        "(seq={}): {}",
                        sessionId,
                        row.seq,
                        errmsg
                    );
                    return false;
                }
            );
        }
    });
    return out;
}

void ViewMessageTable::readWindow(
    agentxx::util::SqliteDb& db,
    std::string_view         sessionId,
    size_t                   tailCount,
    std::vector<ViewMessage>& out,
    uint64_t&                 viewWindowBase
) {
    // 展示历史: 全量按追加顺序读; tailCount > 0 时只取末尾 tailCount 条
    // (倒序 LIMIT 再反转, 只读尾部 N 行, 不扫全表也不解析整份历史)
    auto stmt = tailCount > 0
                    ? db.prepare("SELECT seq, json FROM view_message ORDER BY seq DESC LIMIT ?")
                    : db.prepare("SELECT seq, json FROM view_message ORDER BY seq");
    if (tailCount > 0) {
        stmt.bindInt64(1, static_cast<int64_t>(tailCount));
    }
    bool     sawRow = false;
    uint64_t minSeq = 0;
    while (stmt.step()) {
        const auto jsonText = stmt.columnText(1);
        const auto seq      = static_cast<uint64_t>(stmt.columnInt64(0));
        agentxx::util::catchError<bool>(
            [&]() -> bool {
                auto j   = utilxx_base::Json::parse(jsonText);
                auto msg = ViewMessage::fromJson(j);
                normalizeLoadedViewMessage(msg);
                // 每一行都保留 (含视觉为空的行): 它们同样占一个绝对下标,
                // 读取期过滤会让后续下标整体前移, 分页页长与请求就对不上
                // 窗口首条的绝对下标取自窗口内最小的 seq (倒序时在最后、
                // 全量顺序读时在第一行)
                minSeq = sawRow ? std::min(minSeq, seq) : seq;
                sawRow = true;
                out.push_back(std::move(msg));
                return true;
            },
            [&](std::string errmsg) -> bool {
                XX_LOGW(
                    "SessionStore: loadSession({}) skipped unparsable history message "
                    "(seq={}): {}",
                    sessionId,
                    seq,
                    errmsg
                );
                return false;
            }
        );
    }
    if (tailCount > 0) {
        // 倒序读取的结果反转为追加顺序 (窗口内下标连续)
        std::reverse(out.begin(), out.end());
    }
    // 窗口首条的绝对下标 = 窗口内最小 seq - 1 (全量加载时为 0)
    if (sawRow) {
        viewWindowBase = minSeq - 1;
    }
}

void ViewMessageTable::fillMissingCounters(
    agentxx::util::SqliteDb& db,
    uint64_t&                msgIdCounter,
    uint64_t&                lastViewSeq
) {
    // 必须走 SQL 统计, 不能用"解析行数": 只读尾窗时读到的行数不等于总行数
    // - 历史 append-only 且取显式 seq, `MAX(seq)` 就是总条数与最后分配的 id 序号
    auto stmt = db.prepare("SELECT COUNT(*), COALESCE(MAX(seq), 0) FROM view_message");
    if (stmt.step()) {
        const auto rowCount = static_cast<uint64_t>(stmt.columnInt64(0));
        const auto maxSeq   = static_cast<uint64_t>(stmt.columnInt64(1));
        if (lastViewSeq == 0) {
            lastViewSeq = maxSeq;
        }
        if (msgIdCounter == 0) {
            msgIdCounter = maxSeq > 0 ? maxSeq : rowCount;
        }
    }
}

// ---------------------------------------------------------------------------
// LlmContextTable
// ---------------------------------------------------------------------------

void LlmContextTable::save(std::string_view sessionId, std::string_view llmMessagesJson) {
    db_.writeOp(sessionId, "saveLlmMessages", [&](agentxx::util::SqliteDb& db) {
        SessionDb::runTransaction(db, [&]() {
            // 整表替换 (单行上下文)
            db.exec("DELETE FROM llm_context");
            auto insert = db.prepare("INSERT INTO llm_context(id, json) VALUES (1, ?)");
            // 直接绑定会话给出的文本 (与旧路径 dumpJsonUtf8(llmMessages) 等价:
            // 文本非法 UTF-8 时同样按 U+FFFD 修复, 保证库内可被 simdjson 解析)
            // allowBackstop = true: 含 U+FFFD 的文本仍是合法 UTF-8, 不需要修复
            if (utilxx_base::utf8IsAvail(llmMessagesJson, /*allowBackstop=*/true)) {
                insert.bindText(1, llmMessagesJson);
            } else {
                std::string repaired{llmMessagesJson};
                (void)utilxx_base::utf8Repair(repaired);
                insert.bindText(1, repaired);
            }
            insert.step();
        });
    });
}

void LlmContextTable::read(agentxx::util::SqliteDb& db, utilxx_base::Json& out) {
    auto stmt = db.prepare("SELECT json FROM llm_context WHERE id = 1");
    if (stmt.step()) {
        out = utilxx_base::Json::parse(stmt.columnText(0));
    }
}

// ---------------------------------------------------------------------------
// SessionInputTable
// ---------------------------------------------------------------------------

void SessionInputTable::add(
    std::string_view                       sessionId,
    const SessionStore::SessionInputRecord& record
) {
    if (record.id.empty()) {
        return;
    }
    db_.accessOp(sessionId, "addSessionInput", [&](agentxx::util::SqliteDb& db) {
        auto insert = db.prepare(
            "INSERT INTO session_input(id, payload, delivery, status, admitted_seq, "
            "promoted_seq, created_ms) VALUES (?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(id) DO UPDATE SET payload = excluded.payload, "
            "delivery = excluded.delivery, status = excluded.status"
        );
        insert.bindText(1, record.id);
        insert.bindText(2, record.payload);
        insert.bindText(3, record.delivery);
        insert.bindText(
            4,
            record.status.empty() ? std::string{SessionStore::SessionInputStatus::Admitted}
                                  : record.status
        );
        insert.bindInt64(5, record.admittedSeq);
        insert.bindInt64(6, record.promotedSeq);
        insert.bindInt64(7, record.createdMs);
        insert.step();
    });
}

void SessionInputTable::markPromoted(
    std::string_view sessionId,
    std::string_view id,
    uint64_t         promotedSeq
) {
    if (id.empty()) {
        return;
    }
    db_.accessOp(sessionId, "markSessionInputPromoted", [&](agentxx::util::SqliteDb& db) {
        auto update
            = db.prepare("UPDATE session_input SET status = ?, promoted_seq = ? WHERE id = ?");
        update.bindText(1, std::string{SessionStore::SessionInputStatus::Promoted});
        update.bindInt64(2, static_cast<int64_t>(promotedSeq));
        update.bindText(3, id);
        update.step();
    });
}

void SessionInputTable::setStatus(
    std::string_view sessionId,
    std::string_view id,
    std::string_view status
) {
    if (id.empty() || status.empty()) {
        return;
    }
    db_.accessOp(sessionId, "setSessionInputStatus", [&](agentxx::util::SqliteDb& db) {
        auto update = db.prepare("UPDATE session_input SET status = ? WHERE id = ?");
        update.bindText(1, status);
        update.bindText(2, id);
        update.step();
    });
}

std::vector<SessionStore::SessionInputRecord>
    SessionInputTable::list(std::string_view sessionId, std::string_view statusFilter) {
    std::vector<SessionStore::SessionInputRecord> out;
    // 只读路径经 existingOp: 目录不存在 = 从未写入过, 直接返回空 (不创建目录/空库)
    // - 端点启动时的收件箱恢复走本方法: 若在此建库, 仅连接、还没发过消息的会话
    //   也会在磁盘留下空会话, 会话列表里就多出一条无内容条目
    db_.existingOp(sessionId, "listSessionInputs", [&](agentxx::util::SqliteDb& db) {
        auto stmt
            = statusFilter.empty()
                  ? db.prepare(
                        "SELECT id, payload, delivery, status, admitted_seq, "
                        "promoted_seq, created_ms FROM session_input ORDER BY created_ms, id"
                    )
                  : db.prepare("SELECT id, payload, delivery, status, admitted_seq, "
                               "promoted_seq, created_ms FROM session_input WHERE status = ? "
                               "ORDER BY created_ms, id");
        if (!statusFilter.empty()) {
            stmt.bindText(1, statusFilter);
        }
        while (stmt.step()) {
            SessionStore::SessionInputRecord record;
            record.id          = stmt.columnText(0);
            record.payload     = stmt.columnText(1);
            record.delivery    = stmt.columnText(2);
            record.status      = stmt.columnText(3);
            record.admittedSeq = stmt.columnInt64(4);
            record.promotedSeq = stmt.columnInt64(5);
            record.createdMs   = stmt.columnInt64(6);
            out.push_back(std::move(record));
        }
    });
    return out;
}

// ---------------------------------------------------------------------------
// UsageTable
// ---------------------------------------------------------------------------

void UsageTable::add(std::string_view sessionId, const SessionStore::UsageRecord& record) {
    db_.accessOp(sessionId, "addUsage", [&](agentxx::util::SqliteDb& db) {
        auto insert
            = db.prepare("INSERT INTO usage(time_ms, model, prompt_tokens, completion_tokens, "
                         "total_tokens, cached_prompt_tokens, cache_write_prompt_tokens, "
                         "reasoning_tokens, ok, error_kind) "
                         "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        insert.bindInt64(1, record.timeMs);
        insert.bindText(2, record.model);
        insert.bindInt64(3, record.promptTokens);
        insert.bindInt64(4, record.completionTokens);
        insert.bindInt64(5, record.totalTokens);
        insert.bindInt64(6, record.cachedPromptTokens);
        insert.bindInt64(7, record.cacheWritePromptTokens);
        insert.bindInt64(8, record.reasoningTokens);
        insert.bindInt64(9, record.ok ? 1 : 0);
        insert.bindText(10, record.errorKind);
        insert.step();
    });
}

SessionStore::UsageSummary UsageTable::summary(std::string_view sessionId) {
    SessionStore::UsageSummary out;
    db_.existingOp(
        sessionId,
        "usageSummary",
        [&](agentxx::util::SqliteDb& db) { out = readSummary(db); }
    );
    return out;
}

std::vector<SessionStore::UsageRecord> UsageTable::recent(std::string_view sessionId, size_t limit) {
    std::vector<SessionStore::UsageRecord> out;
    if (limit == 0) {
        return out;
    }
    db_.existingOp(sessionId, "recentUsage", [&](agentxx::util::SqliteDb& db) {
        auto stmt = db.prepare(
            "SELECT time_ms, model, prompt_tokens, completion_tokens, total_tokens, "
            "cached_prompt_tokens, reasoning_tokens, ok, error_kind, "
            "cache_write_prompt_tokens FROM usage "
            "ORDER BY id DESC LIMIT ?"
        );
        stmt.bindInt64(1, static_cast<int64_t>(limit));
        while (stmt.step()) {
            SessionStore::UsageRecord rec;
            rec.timeMs                 = stmt.columnInt64(0);
            rec.model                  = stmt.columnText(1);
            rec.promptTokens           = stmt.columnInt64(2);
            rec.completionTokens       = stmt.columnInt64(3);
            rec.totalTokens            = stmt.columnInt64(4);
            rec.cachedPromptTokens     = stmt.columnInt64(5);
            rec.reasoningTokens        = stmt.columnInt64(6);
            rec.ok                     = stmt.columnInt64(7) != 0;
            rec.errorKind              = stmt.columnText(8);
            rec.cacheWritePromptTokens = stmt.columnInt64(9);
            out.push_back(std::move(rec));
        }
    });
    return out;
}

SessionStore::UsageSummary UsageTable::readSummary(agentxx::util::SqliteDb& db) {
    SessionStore::UsageSummary out;
    auto                       stmt
        = db.prepare("SELECT count(*), "
                     "COALESCE(sum(CASE WHEN ok = 0 THEN 1 ELSE 0 END), 0), "
                     "COALESCE(sum(prompt_tokens), 0), COALESCE(sum(completion_tokens), 0), "
                     "COALESCE(sum(total_tokens), 0), COALESCE(sum(cached_prompt_tokens), 0), "
                     "COALESCE(sum(reasoning_tokens), 0), "
                     "COALESCE(sum(cache_write_prompt_tokens), 0) FROM usage");
    if (stmt.step()) {
        out.calls                  = stmt.columnInt64(0);
        out.failedCalls            = stmt.columnInt64(1);
        out.promptTokens           = stmt.columnInt64(2);
        out.completionTokens       = stmt.columnInt64(3);
        out.totalTokens            = stmt.columnInt64(4);
        out.cachedPromptTokens     = stmt.columnInt64(5);
        out.reasoningTokens        = stmt.columnInt64(6);
        out.cacheWritePromptTokens = stmt.columnInt64(7);
    }
    return out;
}

// ---------------------------------------------------------------------------
// ShareStoreTable
// ---------------------------------------------------------------------------

std::optional<std::string>
    ShareStoreTable::get(std::string_view sessionId, std::string_view ns, size_t id) {
    std::optional<std::string> out;
    db_.existingOp(sessionId, "getShareStoreItem", [&](agentxx::util::SqliteDb& db) {
        auto stmt = db.prepare("SELECT value FROM store WHERE ns = ? AND id = ?");
        stmt.bindText(1, ns);
        stmt.bindInt64(2, static_cast<int64_t>(id));
        if (stmt.step()) {
            out = stmt.columnText(0);
        }
    });
    return out;
}

void ShareStoreTable::set(
    std::string_view sessionId,
    std::string_view ns,
    size_t           id,
    std::string_view value
) {
    db_.accessOp(sessionId, "setShareStoreItem", [&](agentxx::util::SqliteDb& db) {
        auto stmt = db.prepare("INSERT INTO store(ns, id, value) VALUES (?, ?, ?) "
                               "ON CONFLICT(ns, id) DO UPDATE SET value = excluded.value");
        stmt.bindText(1, ns);
        stmt.bindInt64(2, static_cast<int64_t>(id));
        stmt.bindText(3, value);
        stmt.step();
    });
}

std::optional<bool> ShareStoreTable::update(
    std::string_view sessionId,
    std::string_view ns,
    size_t           id,
    std::string_view value
) {
    std::optional<bool> out;
    db_.accessOp(sessionId, "updateShareStoreItem", [&](agentxx::util::SqliteDb& db) {
        auto stmt = db.prepare("UPDATE store SET value = ? WHERE ns = ? AND id = ?");
        stmt.bindText(1, value);
        stmt.bindText(2, ns);
        stmt.bindInt64(3, static_cast<int64_t>(id));
        stmt.step();
        // 影响行数为 0 = 这个 id 还没有条目; 单独查一次, 让调用方能区分
        // "条目不存在" 与 "写失败"
        auto changed = db.prepare("SELECT changes()");
        out          = changed.step() && changed.columnInt64(0) > 0;
    });
    return out;
}

size_t ShareStoreTable::add(
    std::string_view sessionId,
    std::string_view ns,
    std::string_view value
) {
    size_t out = 0;
    db_.accessOp(sessionId, "addShareStoreItem", [&](agentxx::util::SqliteDb& db) {
        // 自增 id: 取该命名空间现有最大 id + 1, 重启后延续 (与内存中记录的
        // 最大 id 一致, 见 `agentxx::store::ValueStore`)
        // - store 表的主键是 (ns, id), 所以不能拿 last_insert_rowid 当 id 用,
        //   先插入再按 rowid 取回刚分配的 id
        {
            auto stmt = db.prepare(
                "INSERT INTO store(ns, id, value) "
                "VALUES (?, (SELECT COALESCE(MAX(id), 0) + 1 FROM store WHERE ns = ?), ?)"
            );
            stmt.bindText(1, ns);
            stmt.bindText(2, ns);
            stmt.bindText(3, value);
            stmt.step();
        }
        auto stmt = db.prepare("SELECT id FROM store WHERE rowid = ?");
        stmt.bindInt64(1, db.lastInsertRowid());
        if (stmt.step()) {
            out = static_cast<size_t>(stmt.columnInt64(0));
        }
    });
    return out;
}

size_t ShareStoreTable::lastId(std::string_view sessionId, std::string_view ns) {
    size_t out = 0;
    db_.existingOp(sessionId, "shareStoreLastId", [&](agentxx::util::SqliteDb& db) {
        // 只取 id 的最大值, 不读取内容 (内容在取值时按 id 单独读取)
        auto stmt = db.prepare("SELECT COALESCE(MAX(id), 0) FROM store WHERE ns = ?");
        stmt.bindText(1, ns);
        if (stmt.step()) {
            const auto maxId = stmt.columnInt64(0);
            out              = (maxId > 0) ? static_cast<size_t>(maxId) : size_t{0};
        }
    });
    return out;
}

} // namespace agent
} // namespace agentxx
