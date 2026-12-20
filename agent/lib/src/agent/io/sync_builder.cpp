#include "agentxx/agent/io/sync_builder.h"

#include "agentxx/agent/context.h"
#include "utilxx_base/log.h"

namespace agentxx {
namespace agent {
namespace sync_builder {

namespace {

/// 填上两者都带的字段: 地址、队列快照与队列状态
void fillCommon(
    WireSyncPayload&         payload,
    const std::string&       agentId,
    const std::string&       sessionId,
    const SyncQueueSnapshot& queue
) {
    payload.agentId      = agentId;
    payload.sessionId    = sessionId;
    payload.messageQueue = queue.items;
    payload.queueState   = std::string{sessionQueueStateText(queue.state)};
}

} // namespace

WireSyncPayload buildFullSync(
    const std::string&              agentId,
    const std::string&              sessionId,
    const std::shared_ptr<Session>& session,
    const SyncQueueSnapshot&        queue
) {
    WireSyncPayload p;
    fillCommon(p, agentId, sessionId, queue);
    p.fromIndex = 0;
    if (session) {
        const auto total = static_cast<uint64_t>(session->viewMessageCount());
        p.totalMessages  = total;
        if (total > 0) {
            (void)session->collectViewRange(0, total, p.messages);
        }
        p.deltaSeq    = session->meta().deltaSeq;
        p.lastViewSeq = session->lastViewSeq();
        p.streaming   = session->viewHistory().streamingView;
    }
    return p;
}

WireSyncPayload buildTailSync(
    const std::string&              agentId,
    const std::string&              sessionId,
    const std::shared_ptr<Session>& session,
    const SyncQueueSnapshot&        queue,
    size_t                          tailCount
) {
    if (tailCount == 0) {
        return buildFullSync(agentId, sessionId, session, queue);
    }
    WireSyncPayload p;
    fillCommon(p, agentId, sessionId, queue);
    if (!session) {
        return p;
    }
    const uint64_t total = session->viewMessageCount();
    const uint64_t start = (total > tailCount) ? (total - tailCount) : 0;
    p.fromIndex          = start;
    p.totalMessages      = total;
    if (total > start) {
        if (!session->collectViewRange(start, total, p.messages)) {
            p.messages.clear();
        }
    }
    p.deltaSeq    = session->meta().deltaSeq;
    p.lastViewSeq = session->lastViewSeq();
    p.streaming   = session->viewHistory().streamingView;
    return p;
}

WireSyncPayload buildIncrementalSync(
    const std::string&                agentId,
    const std::string&                sessionId,
    const std::shared_ptr<Session>&   session,
    const SyncQueueSnapshot&          queue,
    std::vector<SequencedViewMessage> rows,
    uint64_t                          afterSeq
) {
    if (!session) {
        return buildFullSync(agentId, sessionId, session, queue);
    }
    for (const auto& row : rows) {
        if (row.message.id.empty()) {
            XX_LOGD(
                "[session] incremental replay unavailable: message without id (seq={}, session={})",
                row.seq,
                sessionId
            );
            return buildFullSync(agentId, sessionId, session, queue);
        }
    }
    WireSyncPayload p;
    p.incremental = true;
    fillCommon(p, agentId, sessionId, queue);
    const uint64_t total = session->viewMessageCount();
    p.fromIndex          = rows.empty() ? total : (rows.front().seq - 1);
    p.messages.reserve(rows.size());
    for (auto& row : rows) {
        p.messages.push_back(std::move(row.message));
    }
    p.totalMessages = total;
    p.deltaSeq      = session->meta().deltaSeq;
    p.lastViewSeq   = session->lastViewSeq();
    XX_LOGD(
        "[session] incremental replay {} message(s) after seq {} (fromIndex={}, session={})",
        p.messages.size(),
        afterSeq,
        p.fromIndex,
        sessionId
    );
    return p;
}

} // namespace sync_builder
} // namespace agent
} // namespace agentxx
