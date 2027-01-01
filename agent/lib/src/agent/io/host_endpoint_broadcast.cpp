#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/io/agent_io.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/plugin/plugin_manager.h"
#include "asio/post.hpp"
#include "utilxx_base/log.h"

namespace agentxx {
namespace agent {

namespace {

/// 单条连接的广播订阅项数上限
constexpr size_t kMaxWatchPerConnection = 256;

} // namespace

void HostEndpoint::sendBroadcastValue(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           id,
    std::string_view                             payload
) {
    if (!transport) {
        return;
    }
    WireBroadcastValue value;
    value.topic = id;
    value.data  = std::string{payload};
    sendOnConnection(transport, WireMessage{std::move(value)});
}

void HostEndpoint::handleBroadcastWatch(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const WireBroadcastWatch&                    req
) {
    auto hostPtr    = host();
    auto pluginHost = hostPtr ? hostPtr->pluginHost() : nullptr;
    if (!pluginHost) {
        XX_LOGD("[host_endpoint] broadcast_watch ignored: no plugin manager");
        replyOk(transport, req.requestId);
        return;
    }
    auto registry = pluginHost->broadcasts();
    if (!registry) {
        replyOk(transport, req.requestId);
        return;
    }
    auto* watch = connections_.findBroadcasts(transport);
    if (watch == nullptr) {
        return;
    }
    auto& state = *watch;

    for (const auto& id : req.unwatch) {
        state.pending.erase(id);
        const auto tok = state.tokens.find(id);
        if (tok != state.tokens.end()) {
            registry->unsubscribe(id, tok->second);
            state.tokens.erase(tok);
        }
    }

    std::weak_ptr<HostEndpoint> weakSelf = weak_from_this();
    for (const auto& id : req.watch) {
        if (id.empty() || state.tokens.contains(id) || state.pending.contains(id)) {
            continue;
        }
        if (state.tokens.size() + state.pending.size() >= kMaxWatchPerConnection) {
            XX_LOGW(
                "[host_endpoint] broadcast_watch limit reached ({}), ignoring `{}`",
                kMaxWatchPerConnection,
                id
            );
            break;
        }
        if (const auto* decl = registry->declOf(id)) {
            if (decl->scope == pluginxx::BroadcastScope_e::System) {
                XX_LOGD("[host_endpoint] broadcast_watch skipped system broadcast `{}`", id);
                continue;
            }
        } else {
            state.pending.insert(id);
            continue;
        }
        const uint64_t token = registry->subscribe(
            id,
            "client",
            [weakSelf, transport, id](std::string_view payload) {
                auto sp = weakSelf.lock();
                if (!sp) {
                    return;
                }
                const std::string value{payload};
                asio::post(sp->executor(), [sp, transport, id, value]() {
                    sp->sendBroadcastValue(transport, id, value);
                });
            }
        );
        if (token == 0) {
            XX_LOGD("[host_endpoint] broadcast_watch could not subscribe `{}`", id);
            continue;
        }
        state.tokens.emplace(id, token);
        std::string value;
        if (registry->read(id, &value)) {
            sendBroadcastValue(transport, id, value);
        }
    }
    replyOk(transport, req.requestId);
}

void HostEndpoint::onBroadcastDeclared(std::string_view id) {
    auto hostPtr    = host();
    auto pluginHost = hostPtr ? hostPtr->pluginHost() : nullptr;
    if (!pluginHost) {
        return;
    }
    auto registry = pluginHost->broadcasts();
    if (!registry) {
        return;
    }
    std::weak_ptr<HostEndpoint> weakSelf = weak_from_this();
    const std::string           name{id};
    for (auto& [transport, connection] : connections_.all()) {
        auto& state   = connection.broadcasts;
        auto  pending = state.pending.find(name);
        if (pending == state.pending.end()) {
            continue;
        }
        state.pending.erase(pending);
        if (state.tokens.contains(name)) {
            continue;
        }
        const uint64_t token = registry->subscribe(
            name,
            "client",
            [weakSelf, transport, name](std::string_view payload) {
                auto sp = weakSelf.lock();
                if (!sp) {
                    return;
                }
                const std::string value{payload};
                asio::post(sp->executor(), [sp, transport, name, value]() {
                    sp->sendBroadcastValue(transport, name, value);
                });
            }
        );
        if (token == 0) {
            continue;
        }
        state.tokens.emplace(name, token);
        std::string value;
        if (registry->read(name, &value)) {
            sendBroadcastValue(transport, name, value);
        }
    }
}

void HostEndpoint::unsubscribeBroadcasts(ConnectionState& state) {
    if (state.broadcasts.tokens.empty()) {
        return;
    }
    auto hostPtr    = host();
    auto pluginHost = hostPtr ? hostPtr->pluginHost() : nullptr;
    auto registry   = pluginHost ? pluginHost->broadcasts() : nullptr;
    if (!registry) {
        return;
    }
    for (const auto& [id, token] : state.broadcasts.tokens) {
        registry->unsubscribe(id, token);
    }
}

} // namespace agent
} // namespace agentxx
