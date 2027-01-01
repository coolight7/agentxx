#include "agentxx/agent/io/session_inbox.h"

#include "agentxx/agent/io/wire_messages.h"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <chrono>

namespace agentxx {
namespace agent {

SessionInbox::SessionInbox(
    std::string               sessionId,
    std::chrono::milliseconds collectWindow,
    SessionInboxHost&         host
) :
    sessionId_(std::move(sessionId)),
    collectWindow_(collectWindow),
    host_(host) {}

SessionInbox::~SessionInbox() = default;

std::vector<MessageQueueItem> SessionInbox::itemsSnapshot() const {
    return host_.inboxQueue().snapshot();
}

std::vector<std::string> SessionInbox::itemIds() const {
    return host_.inboxQueue().itemIds();
}

bool SessionInbox::empty() const noexcept {
    return host_.inboxQueue().empty();
}

size_t SessionInbox::size() const noexcept {
    return host_.inboxQueue().size();
}

const std::deque<MessageQueueItem>& SessionInbox::items() const noexcept {
    return host_.inboxQueue().items();
}

bool SessionInbox::hasResumeRequested() const noexcept {
    return host_.inboxQueue().hasResumeRequested();
}

SessionQueueState SessionInbox::state() const noexcept {
    return host_.inboxQueue().state();
}

bool SessionInbox::isHalted() const noexcept {
    return host_.inboxQueue().isHalted();
}

bool SessionInbox::setState(SessionQueueState state, std::string_view reason) {
    auto& q      = host_.inboxQueue();
    const auto prev = q.state();
    if (!q.setState(state)) {
        return false;
    }
    XX_LOGD(
        "[session] queue state {} -> {} ({}; session={})",
        sessionQueueStateText(prev),
        sessionQueueStateText(state),
        reason,
        sessionId_
    );
    return true;
}

bool SessionInbox::takePendingInsert() noexcept {
    return host_.inboxQueue().takePendingInsert();
}

void SessionInbox::requestPendingInsert() noexcept {
    host_.inboxQueue().requestPendingInsert();
}

std::string SessionInbox::allocatePendingInputId() {
    return host_.inboxQueue().allocatePendingInputId();
}

std::string SessionInbox::pushMessageQueueItem(
    std::string                  text,
    std::string                  model,
    std::vector<MediaAttachment> attachments,
    std::string                  delivery,
    bool                         recovered,
    std::string                  source,
    bool                         unpauseHalted,
    bool                         resumeIfPaused
) {
    if (text.empty() && attachments.empty()) {
        return {};
    }
    auto& queue = host_.inboxQueue();
    const auto nowMs = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::system_clock::now().time_since_epoch()
    )
                                                .count());
    MessageQueueItem item;
    item.id              = queue.allocateItemId();
    item.text            = std::move(text);
    item.model           = std::move(model);
    item.attachments     = std::move(attachments);
    item.createdAtMs     = nowMs;
    item.delivery        = std::move(delivery);
    item.recovered       = recovered;
    item.source          = std::move(source);
    item.resumeRequested = resumeIfPaused;

    const bool isIdle    = !host_.isTurnActive();
    const bool wasEmpty  = queue.empty();
    const bool wasHalted = queue.isHalted();

    const std::string itemId = item.id;
    queue.push(std::move(item));

    if (isIdle) {
        if (wasHalted && unpauseHalted) {
            setState(
                wasEmpty ? SessionQueueState::Idle : SessionQueueState::Draining,
                "user input"
            );
        }
        host_.wakeDriver();
        if (!wasEmpty) {
            host_.notifyQueueChanged();
        }
    } else {
        host_.notifyQueueChanged();
    }
    return itemId;
}

void SessionInbox::appendRecovered(MessageQueueItem item) {
    host_.inboxQueue().push(std::move(item));
}

MessageQueueItem SessionInbox::popFront() {
    return host_.inboxQueue().popFront();
}

bool SessionInbox::removeItem(std::string_view itemId) {
    auto& queue = host_.inboxQueue();
    if (!queue.remove(itemId)) {
        return false;
    }
    host_.persistInputDropped(itemId);
    host_.notifyQueueChanged();
    return true;
}

void SessionInbox::clearAll() {
    auto& queue = host_.inboxQueue();
    for (const auto& item : queue.items()) {
        host_.persistInputDropped(item.id);
    }
    // 待合并的 collect 输入一并丢弃: 必须应答, 否则对应客户端会一直等受理结果
    auto pending = std::move(collectPending_);
    collectPending_.clear();
    for (auto& entry : pending) {
        host_.replyUserInput(
            entry.sender,
            entry.requestId,
            InputDelivery::Collect,
            InputStatus::Rejected,
            InputRejectReason::QueueCleared,
            "message queue cleared before the input was submitted",
            {}
        );
    }
    queue.clear();
    host_.notifyQueueChanged();
}

void SessionInbox::addCollectEntry(CollectEntry entry) {
    collectPending_.push_back(std::move(entry));
}

void SessionInbox::flushCollectWindow() {
    if (collectPending_.empty()) {
        return;
    }
    auto pending = std::move(collectPending_);
    collectPending_.clear();

    std::string                  mergedText;
    std::string                  mergedModel;
    std::vector<MediaAttachment> mergedAttachments;
    for (auto& entry : pending) {
        if (!mergedText.empty()) {
            mergedText += "\n";
        }
        mergedText += entry.text;
        if (!entry.model.empty()) {
            mergedModel = entry.model;
        }
        for (auto& att : entry.attachments) {
            mergedAttachments.push_back(std::move(att));
        }
    }
    const bool turnActive = host_.isTurnActive();
    const bool startsNow  = !turnActive && host_.inboxQueue().empty();

    const auto itemId = pushMessageQueueItem(
        std::move(mergedText),
        std::move(mergedModel),
        std::move(mergedAttachments),
        std::string{InputDelivery::NextTurn}
    );
    auto& queue = host_.inboxQueue();
    if (!itemId.empty() && !queue.empty() && queue.back().id == itemId) {
        // 写数据库用刚入队的完整条目: 合并时选定的模型与附件要跟队列项一致,
        // 否则重启恢复后的待确认输入会丢模型选择与附件
        host_.persistInputAdmitted(
            queue.back(),
            pending.empty() ? 0 : pending.front().requestId
        );
    }

    for (auto& entry : pending) {
        host_.replyUserInput(
            entry.sender,
            entry.requestId,
            InputDelivery::Collect,
            startsNow ? InputStatus::Started : InputStatus::Queued,
            {},
            fmt::format("merged with {} other collected input(s)", pending.size() - 1),
            itemId
        );
    }
    XX_LOGI(
        "[session] collected {} input(s) merged into one turn (session={})",
        pending.size(),
        sessionId_
    );
}

} // namespace agent
} // namespace agentxx
