#pragma once

#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/io/wire_messages.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace agentxx {
namespace agent {

class Session;

/// 同步载荷里附带的队列快照 (来自 [SessionInbox])
struct SyncQueueSnapshot {
    std::vector<MessageQueueItem> items;
    SessionQueueState             state = SessionQueueState::Idle;
};

/// 构造会话同步载荷 (完整 / 尾窗 / 增量补拉)
///
/// 只读取会话的展示历史、deltaSeq、直播槽和传入的队列快照, 不修改任何状态。
/// 三种载荷都带 agentId / sessionId; 会话还没加载时 (空指针) 也照样回一份
/// 空历史的载荷 (带队列快照)。
namespace sync_builder {

/// 完整同步: fromIndex = 0, totalMessages == messages.size()
WireSyncPayload buildFullSync(
    const std::string&              agentId,
    const std::string&              sessionId,
    const std::shared_ptr<Session>& session,
    const SyncQueueSnapshot&        queue
);

/// 尾窗同步: 只取最后 tailCount 条 (tailCount == 0 时按完整同步处理)
WireSyncPayload buildTailSync(
    const std::string&              agentId,
    const std::string&              sessionId,
    const std::shared_ptr<Session>& session,
    const SyncQueueSnapshot&        queue,
    size_t                          tailCount
);

/// 增量补拉: rows 是 afterSeq 之后的展示历史行
/// - 任一行没有消息 id, 或会话此时不存在时, 回退完整同步
WireSyncPayload buildIncrementalSync(
    const std::string&                agentId,
    const std::string&                sessionId,
    const std::shared_ptr<Session>&   session,
    const SyncQueueSnapshot&          queue,
    std::vector<SequencedViewMessage> rows,
    uint64_t                          afterSeq
);

} // namespace sync_builder
} // namespace agent
} // namespace agentxx
