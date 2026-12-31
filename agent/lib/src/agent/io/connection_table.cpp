#include "agentxx/agent/io/connection_table.h"

#include "agentxx/agent/io/agent_io.h"
#include <algorithm>

namespace agentxx {
namespace agent {

void ConnectionTable::add(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    ClientRole                                   role,
    std::chrono::milliseconds                    interruptTimeout,
    size_t                                       deltaBufferCap
) {
    ConnectionState state;
    state.transport        = transport;
    state.role             = role;
    state.interruptTimeout = interruptTimeout;
    state.deltaBufferCap   = deltaBufferCap;
    connections_.emplace(transport, std::move(state));
}

void ConnectionTable::remove(const std::shared_ptr<AgentIOTransportBase>& transport) {
    connections_.erase(transport);
}

ConnectionState* ConnectionTable::find(const std::shared_ptr<AgentIOTransportBase>& transport) {
    auto it = connections_.find(transport);
    return it == connections_.end() ? nullptr : &it->second;
}

const ConnectionState*
    ConnectionTable::find(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    auto it = connections_.find(transport);
    return it == connections_.end() ? nullptr : &it->second;
}

bool ConnectionTable::contains(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    return connections_.find(transport) != connections_.end();
}

bool ConnectionTable::hasAliveUiConnection() const noexcept {
    for (const auto& [transport, state] : connections_) {
        if (state.role == ClientRole::Control) {
            continue;
        }
        if (transport && transport->alive()) {
            return true;
        }
    }
    return false;
}

std::chrono::milliseconds ConnectionTable::interruptTimeoutOf(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    std::chrono::milliseconds                    fallback
) const {
    if (transport) {
        if (const auto* state = find(transport); state && state->interruptTimeout.count() >= 0) {
            return state->interruptTimeout;
        }
    }
    return fallback;
}

size_t ConnectionTable::deltaBufferCapOf(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    size_t                                       fallback
) const {
    if (transport) {
        if (const auto* state = find(transport); state && state->deltaBufferCap > 0) {
            return state->deltaBufferCap;
        }
    }
    return fallback;
}

bool ConnectionTable::isControl(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    if (!transport) {
        return false;
    }
    const auto* state = find(transport);
    return state != nullptr && state->role == ClientRole::Control;
}

std::vector<std::string>
    ConnectionTable::capabilitiesOf(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    if (transport) {
        if (const auto* state = find(transport)) {
            return state->capabilities;
        }
    }
    return {};
}

bool ConnectionTable::isHandshaken(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    const auto* state = find(transport);
    return state != nullptr && state->handshaken;
}

ConnectionState& ConnectionTable::stateFor(const std::shared_ptr<AgentIOTransportBase>& transport) {
    auto& state = connections_[transport];
    if (!state.transport) {
        state.transport = transport;
    }
    return state;
}

std::vector<std::string>& ConnectionTable::hostToolsOf(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId
) {
    return stateFor(transport).hostTools[agentId];
}

std::vector<std::string>* ConnectionTable::findHostTools(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId
) {
    auto* state = find(transport);
    if (state == nullptr) {
        return nullptr;
    }
    auto it = state->hostTools.find(agentId);
    return it == state->hostTools.end() ? nullptr : &it->second;
}

std::shared_ptr<AgentIOTransportBase>
    ConnectionTable::findHostToolTransport(const std::string& agentId, std::string_view name) const {
    for (const auto& [transport, state] : connections_) {
        if (!transport || !transport->alive()) {
            continue;
        }
        auto it = state.hostTools.find(agentId);
        if (it == state.hostTools.end()) {
            continue;
        }
        if (std::find(it->second.begin(), it->second.end(), name) != it->second.end()) {
            return transport;
        }
    }
    return nullptr;
}

void ConnectionTable::eraseHostTools(const std::string& agentId) {
    for (auto& [transport, state] : connections_) {
        (void)transport;
        state.hostTools.erase(agentId);
    }
}

void ConnectionTable::setFocus(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId,
    const std::string&                           sessionId,
    int32_t                                      historyTail
) {
    if (!transport) {
        return;
    }
    stateFor(transport).focuses[SessionKey{agentId, sessionId}] = FocusState{historyTail};
}

void ConnectionTable::eraseFocus(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId,
    const std::string&                           sessionId
) {
    if (!transport) {
        return;
    }
    auto* state = find(transport);
    if (state == nullptr) {
        return;
    }
    state->focuses.erase(SessionKey{agentId, sessionId});
}

bool ConnectionTable::isFocused(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId,
    const std::string&                           sessionId
) const {
    if (!transport) {
        return false;
    }
    const auto* state = find(transport);
    if (state == nullptr) {
        return false;
    }
    return state->focuses.find(SessionKey{agentId, sessionId}) != state->focuses.end();
}

bool ConnectionTable::focusesAnyOf(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId
) const {
    if (!transport) {
        return false;
    }
    const auto* state = find(transport);
    if (state == nullptr) {
        return false;
    }
    for (const auto& [key, focus] : state->focuses) {
        (void)focus;
        if (key.agentId == agentId) {
            return true;
        }
    }
    return false;
}

void ConnectionTable::eraseFocusAgent(const std::string& agentId) {
    for (auto& [transport, state] : connections_) {
        (void)transport;
        for (auto it = state.focuses.begin(); it != state.focuses.end();) {
            if (it->first.agentId == agentId) {
                it = state.focuses.erase(it);
            } else {
                ++it;
            }
        }
    }
}

BroadcastWatchState*
    ConnectionTable::findBroadcasts(const std::shared_ptr<AgentIOTransportBase>& transport) {
    auto* state = find(transport);
    return state == nullptr ? nullptr : &state->broadcasts;
}

} // namespace agent
} // namespace agentxx
