#include "agentxx/agent/io/broadcast_watch_table.h"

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

BroadcastWatchState&
    BroadcastWatchTable::stateOf(const std::shared_ptr<AgentIOTransportBase>& transport) {
    return watches_[transport];
}

void BroadcastWatchTable::sendValue(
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
    host_.sendToConnection(transport, WireMessage{std::move(value)});
}

void BroadcastWatchTable::handleWatch(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const WireBroadcastWatch&                    req
) {
    auto host       = host_.host();
    auto pluginHost = host ? host->pluginHost() : nullptr;
    if (!pluginHost) {
        XX_LOGD("[host_endpoint] broadcast_watch ignored: no plugin manager");
        host_.replyOk(transport, req.reqId);
        return;
    }
    auto registry = pluginHost->broadcasts();
    if (!registry) {
        host_.replyOk(transport, req.reqId);
        return;
    }
    if (!transport || !host_.connections_.contains(transport)) {
        return;
    }
    auto& state = stateOf(transport);

    for (const auto& id : req.unwatch) {
        state.pending.erase(id);
        const auto tok = state.tokens.find(id);
        if (tok != state.tokens.end()) {
            registry->unsubscribe(id, tok->second);
            state.tokens.erase(tok);
        }
    }

    std::weak_ptr<HostEndpoint> weakSelf = host_.weak_from_this();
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
                    if (!transport) {
                        return;
                    }
                    WireBroadcastValue msg;
                    msg.topic = id;
                    msg.data  = value;
                    sp->sendToConnection(transport, WireMessage{std::move(msg)});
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
            sendValue(transport, id, value);
        }
    }
    host_.replyOk(transport, req.reqId);
}

void BroadcastWatchTable::handleDeclared(std::string_view id) {
    auto host       = host_.host();
    auto pluginHost = host ? host->pluginHost() : nullptr;
    if (!pluginHost) {
        return;
    }
    auto registry = pluginHost->broadcasts();
    if (!registry) {
        return;
    }
    std::weak_ptr<HostEndpoint> weakSelf = host_.weak_from_this();
    const std::string           name{id};
    for (auto& [transport, state] : watches_) {
        const auto pending = state.pending.find(name);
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
                    if (!transport) {
                        return;
                    }
                    WireBroadcastValue msg;
                    msg.topic = name;
                    msg.data  = value;
                    sp->sendToConnection(transport, WireMessage{std::move(msg)});
                });
            }
        );
        if (token == 0) {
            continue;
        }
        state.tokens.emplace(name, token);
        std::string value;
        if (registry->read(name, &value)) {
            sendValue(transport, name, value);
        }
    }
}

void BroadcastWatchTable::dropConnection(const std::shared_ptr<AgentIOTransportBase>& transport) {
    auto it = watches_.find(transport);
    if (it == watches_.end()) {
        return;
    }
    auto& state = it->second;
    auto  host  = host_.host();
    if (auto pluginHost = host ? host->pluginHost() : nullptr) {
        if (auto registry = pluginHost->broadcasts()) {
            for (const auto& [id, token] : state.tokens) {
                registry->unsubscribe(id, token);
            }
        }
    }
    watches_.erase(it);
}

} // namespace agent
} // namespace agentxx
