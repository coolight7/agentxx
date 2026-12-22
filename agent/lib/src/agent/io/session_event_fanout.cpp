#include "agentxx/agent/io/session_event_fanout.h"

#include "agentxx/agent/io/agent_io.h"
#include "utilxx_base/log.h"
#include <utility>

namespace agentxx {
namespace agent {

size_t SessionEventFanout::addObserver(SessionEventObserver observer) {
    if (!observer) {
        return 0;
    }
    const size_t id = nextObserverId_++;
    if (nextObserverId_ == 0) {
        nextObserverId_ = 1;
    }
    observers_.emplace(id, std::move(observer));
    return id;
}

void SessionEventFanout::removeObserver(size_t id) {
    if (id == 0) {
        return;
    }
    observers_.erase(id);
}

bool SessionEventFanout::sendToConnection(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    WireMessage                                  msg
) {
    if (!transport) {
        return false;
    }
    if (!transport->alive()) {
        XX_LOGD("[host_endpoint] drop message to disconnected connection");
        return false;
    }
    return transport->send(std::move(msg)) == TransportSendStatus::Sent;
}

void SessionEventFanout::replyOk(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    uint64_t                                     reqId,
    utilxx_base::Json                            data
) {
    WireReply reply;
    reply.reqId = reqId;
    reply.ok    = true;
    if (!data.is_null()) {
        reply.data = std::move(data);
    }
    sendToConnection(transport, WireMessage{std::move(reply)});
}

void SessionEventFanout::replyFail(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    uint64_t                                     reqId,
    std::string_view                             reason,
    std::string                                  error,
    utilxx_base::Json                            data
) {
    WireReply reply;
    reply.reqId  = reqId;
    reply.ok     = false;
    reply.reason = std::string{reason};
    reply.error  = std::move(error);
    if (!data.is_null()) {
        reply.data = std::move(data);
    }
    sendToConnection(transport, WireMessage{std::move(reply)});
}

bool SessionEventFanout::publishSession(
    const std::string& agentId,
    const std::string& sessionId,
    WireMessage        msg
) {
    // 会话事件观察者 (控制面事件流): 不经连接, 每条会话推送都能看到
    for (const auto& [id, observer] : observers_) {
        (void)id;
        if (observer) {
            observer(agentId, sessionId, msg);
        }
    }
    bool allAccepted = true;
    focuses_.forEachFocused(
        agentId,
        sessionId,
        [&](const std::shared_ptr<AgentIOTransportBase>& transport, const FocusState&) {
            // 未握手的连接不收会话推送: 握手前协议只收发 hello
            if (!transport || !transport->alive() || !connections_.isHandshaken(transport)) {
                return;
            }
            if (transport->send(msg) != TransportSendStatus::Sent) {
                allAccepted = false;
            }
        }
    );
    return allAccepted;
}

bool SessionEventFanout::publishAll(WireMessage msg) {
    bool allAccepted = true;
    for (const auto& [transport, state] : connections_.all()) {
        // 未握手的连接不收广播: 握手前协议只收发 hello
        if (!transport || !transport->alive() || !state.handshaken) {
            continue;
        }
        if (transport->send(msg) != TransportSendStatus::Sent) {
            allAccepted = false;
        }
    }
    return allAccepted;
}

} // namespace agent
} // namespace agentxx
