#include "agentxx/agent/io/agent_io.h"

#include "utilxx_base/json.h"

namespace agentxx {
namespace agent {

ClientAgentIOBase::~ClientAgentIOBase() = default;

// ---------------------------------------------------------------------------
// Transport 管理
// ---------------------------------------------------------------------------

void ClientAgentIOBase::setTransport(std::shared_ptr<AgentIOTransportBase> transport) {
    transport_ = std::move(transport);
}

std::shared_ptr<AgentIOTransportBase> ClientAgentIOBase::transport() const noexcept {
    return transport_;
}

void ClientAgentIOBase::setEventSink(std::shared_ptr<ClientEventSink> sink) {
    eventSink_ = std::move(sink);
}

asio::awaitable<void> ClientAgentIOBase::runTransportLoop() {
    // 捕获局部 transport 引用: 服务端同一 sessionId 的新连接替换旧连接
    // (控制面 `/agent` 接入后端点做 setTransport 时), 本协程应继续处理旧
    // transport 直至其关闭自然退出, 而不是跟随成员 transport_ 切换到新
    // transport 上发起第二个接收循环 (消息被两个循环瓜分 / 协程泄漏)
    auto transport = transport_;
    if (!transport) {
        co_return;
    }
    co_await serveConnection(transport);
}

bool ClientAgentIOBase::sendToPeer(WireMessage msg) {
    if (!transport_) {
        // 端点间通信强制要求 transport; 走到这里说明加载遗漏 (如未 setTransport),
        // 记录错误便于定位, 避免静默丢消息
        XX_LOGE(
            "[io] sendToPeer without transport, message dropped (variant index {})",
            msg.index()
        );
        return false;
    }
    return sendOnConnection(transport_, std::move(msg));
}

void ClientAgentIOBase::onConnectionMessage(
    const std::shared_ptr<AgentIOTransportBase>& /*from*/,
    WireMessage                                  msg
) {
    onPeerMessage(std::move(msg));
}

// ---------------------------------------------------------------------------
// 默认命令实现 (经 transport 发送)
// ---------------------------------------------------------------------------

void ClientAgentIOBase::setAgentId(std::string agentId) {
    if (!agentId.empty()) {
        agentId_ = std::move(agentId);
    }
}

uint64_t ClientAgentIOBase::requestCancel(std::string sessionId) {
    const uint64_t reqId = nextReqId();
    sendToPeer(WireCancel{.agentId = agentId_, .sessionId = std::move(sessionId), .reqId = reqId});
    return reqId;
}

uint64_t ClientAgentIOBase::requestSessionFocus(
    std::string sessionId,
    int32_t     historyTail,
    std::string language,
    uint64_t    lastSeq,
    uint64_t    afterViewSeq
) {
    const uint64_t reqId = nextReqId();
    sendToPeer(WireSessionFocus{
        .agentId      = agentId_,
        .sessionId    = std::move(sessionId),
        .reqId        = reqId,
        .lastSeq      = lastSeq,
        .afterViewSeq = afterViewSeq,
        .historyTail  = historyTail,
        .language     = language.empty() ? std::string{"en"} : std::move(language),
    });
    return reqId;
}

uint64_t ClientAgentIOBase::requestSessionUnfocus(std::string sessionId) {
    const uint64_t reqId = nextReqId();
    sendToPeer(WireSessionUnfocus{
        .agentId   = agentId_,
        .sessionId = std::move(sessionId),
        .reqId     = reqId,
    });
    return reqId;
}

uint64_t ClientAgentIOBase::requestSelectModel(std::string sessionId, std::string model) {
    const uint64_t reqId = nextReqId();
    sendToPeer(WireSelectModel{
        .agentId   = agentId_,
        .sessionId = std::move(sessionId),
        .model     = std::move(model),
        .reqId     = reqId,
    });
    return reqId;
}

uint64_t ClientAgentIOBase::requestAppendComponentInfo(std::string /*sessionId*/) {
    const uint64_t reqId = nextReqId();
    sendToPeer(WireGetAppendComponentInfo{.agentId = agentId_, .reqId = reqId});
    return reqId;
}

uint64_t ClientAgentIOBase::requestViewMessagesPage(
    std::string sessionId,
    uint64_t    beforeIndex,
    uint32_t    count
) {
    const uint64_t reqId = nextReqId();
    sendToPeer(WireGetViewMessages{
        .agentId     = agentId_,
        .sessionId   = std::move(sessionId),
        .beforeIndex = beforeIndex,
        .count       = count,
        .reqId       = reqId,
    });
    return reqId;
}

uint64_t ClientAgentIOBase::requestSessionListPage(
    int64_t     beforeMs,
    std::string beforeId,
    uint32_t    count,
    std::string keyword
) {
    const uint64_t reqId = nextReqId();
    sendToPeer(WireListSessions{
        .agentId  = agentId_,
        .beforeMs = beforeMs,
        .beforeId = std::move(beforeId),
        .limit    = count,
        .keyword  = std::move(keyword),
        .reqId    = reqId,
    });
    return reqId;
}

uint64_t ClientAgentIOBase::requestRenameSession(std::string sessionId, std::string title) {
    const uint64_t reqId = nextReqId();
    sendToPeer(WireRenameSession{
        .agentId   = agentId_,
        .sessionId = std::move(sessionId),
        .title     = std::move(title),
        .reqId     = reqId,
    });
    return reqId;
}

uint64_t ClientAgentIOBase::requestPluginDataUp(std::string topic, std::string data) {
    const uint64_t reqId = nextReqId();
    sendToPeer(WirePluginDataUp{
        .agentId = agentId_,
        .topic   = std::move(topic),
        .data    = std::move(data),
        .reqId   = reqId,
    });
    return reqId;
}

uint64_t ClientAgentIOBase::sendUserInput(std::string sessionId, std::string text) {
    // 通知事件接收器 (client 插件系统订阅用户输入事件)
    emitEventSink([&](ClientEventSink& sink) {
        sink.onUserInput(sessionId, text);
    });
    const uint64_t reqId = nextReqId();
    sendToPeer(WireUserInput{
        .agentId   = agentId_,
        .sessionId = std::move(sessionId),
        .text      = std::move(text),
        .reqId     = reqId,
    });
    return reqId;
}

void ClientAgentIOBase::onServerReady() {
    // 基类默认实现通知事件接收器 (client 插件系统据此开始注册 UI/订阅事件)
    emitEventSink([&](ClientEventSink& sink) {
        sink.onReady();
    });
}

// ---------------------------------------------------------------------------
// 默认消息分发 (子类覆写以扩展)
// ---------------------------------------------------------------------------

void ClientAgentIOBase::onPeerMessage(WireMessage msg) {
    std::visit(
        [this](auto&& m) {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, WireDelta>) {
                emitEventSink([&](ClientEventSink& sink) {
                    sink.onDelta(m);
                });
                onDelta(m);
            } else if constexpr (std::is_same_v<T, WireSyncPayload>) {
                onSync(m);
            } else if constexpr (std::is_same_v<T, WireTurnResult>) {
                emitEventSink([&](ClientEventSink& sink) {
                    sink.onTurnResult(m);
                });
                onTurnResult(m);
            } else if constexpr (std::is_same_v<T, WireContextStats>) {
                onContextStats(m);
            } else if constexpr (std::is_same_v<T, WirePluginData>) {
                // 插件事件转发: 通知事件接收器 (client 插件系统据此分发到
                // 订阅 EVT_PLUGIN_DATA 的插件回调)
                emitEventSink([&](ClientEventSink& sink) {
                    sink.onPluginData(m);
                });
            }
        },
        std::move(msg)
    );
}

} // namespace agent
} // namespace agentxx
