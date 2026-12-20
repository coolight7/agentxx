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
    return std::vector<MessageQueueItem>(items_.begin(), items_.end());
}

std::vector<std::string> SessionInbox::itemIds() const {
    std::vector<std::string> ids;
    ids.reserve(items_.size());
    for (const auto& item : items_) {
        ids.push_back(item.id);
    }
    return ids;
}

bool SessionInbox::hasResumeRequested() const noexcept {
    return std::any_of(
        items_.begin(),
        items_.end(),
        [](const MessageQueueItem& item) {
            return item.resumeRequested;
        }
    );
}

bool SessionInbox::setState(SessionQueueState state, std::string_view reason) {
    if (state_ == state) {
        return false;
    }
    XX_LOGD(
        "[session] queue state {} -> {} ({}; session={})",
        sessionQueueStateText(state_),
        sessionQueueStateText(state),
        reason,
        sessionId_
    );
    state_ = state;
    return true;
}

bool SessionInbox::takePendingInsert() noexcept {
    const bool pending = pendingInsert_;
    pendingInsert_     = false;
    return pending;
}

std::string SessionInbox::allocatePendingInputId() {
    return fmt::format("i-{}", nextInboxId_++);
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
    const auto nowMs = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::system_clock::now().time_since_epoch()
    )
                                                .count());
    MessageQueueItem item;
    item.id              = fmt::format("q-{}", nextQueueItemId_++);
    item.text            = std::move(text);
    item.model           = std::move(model);
    item.attachments     = std::move(attachments);
    item.createdAtMs     = nowMs;
    item.delivery        = std::move(delivery);
    item.recovered       = recovered;
    item.source          = std::move(source);
    item.resumeRequested = resumeIfPaused;

    const bool isIdle    = !host_.isTurnActive();
    const bool wasEmpty  = items_.empty();
    const bool wasHalted = isHalted();

    const std::string itemId = item.id;
    items_.push_back(std::move(item));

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
    items_.push_back(std::move(item));
}

MessageQueueItem SessionInbox::popFront() {
    MessageQueueItem item = std::move(items_.front());
    items_.pop_front();
    return item;
}

bool SessionInbox::removeItem(std::string_view itemId) {
    auto it = std::find_if(
        items_.begin(),
        items_.end(),
        [&](const MessageQueueItem& item) {
            return item.id == itemId;
        }
    );
    if (it == items_.end()) {
        return false;
    }
    host_.persistInputDropped(it->id);
    items_.erase(it);
    host_.notifyQueueChanged();
    return true;
}

void SessionInbox::clearAll() {
    for (const auto& item : items_) {
        host_.persistInputDropped(item.id);
    }
    // 待合并的 collect 输入一并丢弃: 必须应答, 否则对应客户端会一直等受理结果
    auto pending = std::move(collectPending_);
    collectPending_.clear();
    for (auto& entry : pending) {
        host_.replyUserInput(
            entry.sender,
            entry.reqId,
            InputDelivery::Collect,
            InputStatus::Rejected,
            InputRejectReason::QueueCleared,
            "message queue cleared before the input was submitted",
            {}
        );
    }
    items_.clear();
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
    const bool        turnActive     = host_.isTurnActive();
    const bool        startsNow      = !turnActive && items_.empty();
    const std::string mergedTextCopy = mergedText;

    const auto itemId = pushMessageQueueItem(
        std::move(mergedText),
        std::move(mergedModel),
        std::move(mergedAttachments),
        std::string{InputDelivery::NextTurn}
    );
    host_.persistInputAdmitted(
        MessageQueueItem{
            .id          = itemId,
            .text        = mergedTextCopy,
            .model       = {},
            .attachments = {},
            .createdAtMs = 0,
            .delivery    = std::string{InputDelivery::NextTurn},
            .recovered   = false,
        },
        pending.empty() ? 0 : pending.front().reqId
    );

    for (auto& entry : pending) {
        host_.replyUserInput(
            entry.sender,
            entry.reqId,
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

// ---------------------------------------------------------------------------
// PendingInputQueue
// ---------------------------------------------------------------------------

void PendingInputQueue::enqueue(SessionPendingInput input) {
    if (input.delivery.empty()) {
        input.delivery = std::string{InputDelivery::NextTurn};
    }
    inputs_.push_back(std::move(input));
}

std::vector<SessionPendingInput> PendingInputQueue::take(std::string_view delivery) {
    std::vector<SessionPendingInput> out;
    auto                             it = inputs_.begin();
    while (it != inputs_.end()) {
        if (it->delivery == delivery) {
            out.push_back(std::move(*it));
            it = inputs_.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

size_t PendingInputQueue::count(std::string_view sourcePrefix) const {
    if (sourcePrefix.empty()) {
        return inputs_.size();
    }
    return static_cast<size_t>(std::count_if(
        inputs_.begin(),
        inputs_.end(),
        [&](const SessionPendingInput& input) {
            return std::string_view{input.source}.starts_with(sourcePrefix);
        }
    ));
}

} // namespace agent
} // namespace agentxx
