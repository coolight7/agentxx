#include "agentxx/agent/io/focus_table.h"

namespace agentxx {
namespace agent {

void FocusTable::set(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId,
    const std::string&                           sessionId,
    int32_t                                      historyTail
) {
    if (!transport) {
        return;
    }
    focuses_[transport][SessionKey{agentId, sessionId}] = FocusState{historyTail};
}

void FocusTable::erase(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId,
    const std::string&                           sessionId
) {
    if (!transport) {
        return;
    }
    auto it = focuses_.find(transport);
    if (it == focuses_.end()) {
        return;
    }
    it->second.erase(SessionKey{agentId, sessionId});
    if (it->second.empty()) {
        focuses_.erase(it);
    }
}

void FocusTable::eraseConnection(const std::shared_ptr<AgentIOTransportBase>& transport) {
    if (!transport) {
        return;
    }
    focuses_.erase(transport);
}

void FocusTable::eraseAgent(const std::string& agentId) {
    for (auto it = focuses_.begin(); it != focuses_.end();) {
        auto& bySession = it->second;
        for (auto sessionIt = bySession.begin(); sessionIt != bySession.end();) {
            if (sessionIt->first.agentId == agentId) {
                sessionIt = bySession.erase(sessionIt);
            } else {
                ++sessionIt;
            }
        }
        if (bySession.empty()) {
            it = focuses_.erase(it);
        } else {
            ++it;
        }
    }
}

bool FocusTable::isFocused(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId,
    const std::string&                           sessionId
) const {
    if (!transport) {
        return false;
    }
    auto it = focuses_.find(transport);
    if (it == focuses_.end()) {
        return false;
    }
    return it->second.find(SessionKey{agentId, sessionId}) != it->second.end();
}

bool FocusTable::focusesAnyOf(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId
) const {
    if (!transport) {
        return false;
    }
    auto it = focuses_.find(transport);
    if (it == focuses_.end()) {
        return false;
    }
    for (const auto& [key, focus] : it->second) {
        (void)focus;
        if (key.agentId == agentId) {
            return true;
        }
    }
    return false;
}

} // namespace agent
} // namespace agentxx
