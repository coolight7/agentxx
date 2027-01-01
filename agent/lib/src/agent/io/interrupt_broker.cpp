#include "agentxx/agent/io/interrupt_broker.h"

#include <algorithm>

namespace agentxx {
namespace agent {

void InterruptBroker::addCompactAck(
    uint64_t                                     requestId,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    pendingCompactAcks_.push_back(PendingCompactAck{requestId, sender});
}

std::optional<InterruptBroker::PendingCompactAck> InterruptBroker::popCompactAck() {
    if (pendingCompactAcks_.empty()) {
        return std::nullopt;
    }
    auto front = std::move(pendingCompactAcks_.front());
    pendingCompactAcks_.pop_front();
    return front;
}

std::optional<InterruptBroker::PendingCompactAck> InterruptBroker::takeCompactAck(uint64_t requestId) {
    auto it = std::find_if(
        pendingCompactAcks_.begin(),
        pendingCompactAcks_.end(),
        [requestId](const PendingCompactAck& ack) {
            return ack.requestId == requestId;
        }
    );
    if (it == pendingCompactAcks_.end()) {
        return std::nullopt;
    }
    auto ack = std::move(*it);
    pendingCompactAcks_.erase(it);
    return ack;
}

std::deque<InterruptBroker::PendingCompactAck> InterruptBroker::takeAllCompactAcks() {
    auto out = std::move(pendingCompactAcks_);
    pendingCompactAcks_.clear();
    return out;
}

} // namespace agent
} // namespace agentxx
