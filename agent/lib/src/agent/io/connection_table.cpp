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

std::vector<std::string>& ConnectionTable::hostToolsOf(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId
) {
    auto& state = connections_[transport];
    if (!state.transport) {
        state.transport = transport;
    }
    return state.hostTools[agentId];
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

} // namespace agent
} // namespace agentxx
