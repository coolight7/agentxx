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
    const uint64_t requestId = nextReqId();
    sendToPeer(WireCancel{.agentId = agentId_, .sessionId = std::move(sessionId), .requestId = requestId});
    return requestId;
}

uint64_t ClientAgentIOBase::requestSessionFocus(
    std::string sessionId,
    int32_t     historyTail,
    std::string language,
    uint64_t    lastSeq,
    uint64_t    afterViewSeq
) {
    const uint64_t requestId = nextReqId();
    const std::string usedLanguage = language.empty() ? std::string{"en"} : std::move(language);
    // 记下这次的关注参数: 传输层重连后再收到 hello_ack 时按它重新关注
    if (!sessionId.empty()) {
        focusRequests_[sessionId] = FocusRequest{historyTail, usedLanguage};
    }
    sendToPeer(WireSessionFocus{
        .agentId      = agentId_,
        .sessionId    = std::move(sessionId),
        .requestId        = requestId,
        .lastSeq      = lastSeq,
        .afterViewSeq = afterViewSeq,
        .historyTail  = historyTail,
        .language     = usedLanguage,
    });
    return requestId;
}

uint64_t ClientAgentIOBase::requestSessionUnfocus(std::string sessionId) {
    const uint64_t requestId = nextReqId();
    focusRequests_.erase(sessionId);
    sendToPeer(WireSessionUnfocus{
        .agentId   = agentId_,
        .sessionId = std::move(sessionId),
        .requestId     = requestId,
    });
    return requestId;
}

uint64_t ClientAgentIOBase::requestSelectModel(std::string sessionId, std::string model) {
    const uint64_t requestId = nextReqId();
    sendToPeer(WireSelectModel{
        .agentId   = agentId_,
        .sessionId = std::move(sessionId),
        .model     = std::move(model),
        .requestId     = requestId,
    });
    return requestId;
}

uint64_t ClientAgentIOBase::requestAppendComponentInfo(std::string /*sessionId*/) {
    const uint64_t requestId = nextReqId();
    sendToPeer(WireGetAppendComponentInfo{.agentId = agentId_, .requestId = requestId});
    return requestId;
}

uint64_t ClientAgentIOBase::requestViewMessagesPage(
    std::string sessionId,
    uint64_t    beforeIndex,
    uint32_t    count
) {
    const uint64_t requestId = nextReqId();
    sendToPeer(WireGetViewMessages{
        .agentId     = agentId_,
        .sessionId   = std::move(sessionId),
        .beforeIndex = beforeIndex,
        .count       = count,
        .requestId       = requestId,
    });
    return requestId;
}

uint64_t ClientAgentIOBase::requestSessionListPage(
    int64_t                         beforeMs,
    std::string                     beforeId,
    uint32_t                        count,
    std::string                     keyword,
    const std::vector<std::string>& kinds
) {
    const uint64_t requestId = nextReqId();
    sendToPeer(WireListSessions{
        .agentId  = agentId_,
        .beforeMs = beforeMs,
        .beforeId = std::move(beforeId),
        .limit    = count,
        .keyword  = std::move(keyword),
        .kinds    = kinds,
        .requestId    = requestId,
    });
    return requestId;
}

uint64_t ClientAgentIOBase::requestRenameSession(std::string sessionId, std::string title) {
    const uint64_t requestId = nextReqId();
    sendToPeer(WireRenameSession{
        .agentId   = agentId_,
        .sessionId = std::move(sessionId),
        .title     = std::move(title),
        .requestId     = requestId,
    });
    return requestId;
}

uint64_t ClientAgentIOBase::requestPluginDataUp(std::string topic, std::string data) {
    const uint64_t requestId = nextReqId();
    sendToPeer(WirePluginDataUp{
        .agentId = agentId_,
        .topic   = std::move(topic),
        .data    = std::move(data),
        .requestId   = requestId,
    });
    return requestId;
}

uint64_t ClientAgentIOBase::sendUserInput(std::string sessionId, std::string text) {
    // 通知事件接收器 (client 插件系统订阅用户输入事件)
    emitEventSink([&](ClientEventSink& sink) {
        sink.onUserInput(sessionId, text);
    });
    const uint64_t requestId = nextReqId();
    sendToPeer(WireUserInput{
        .agentId   = agentId_,
        .sessionId = std::move(sessionId),
        .text      = std::move(text),
        .requestId     = requestId,
    });
    return requestId;
}

void ClientAgentIOBase::onServerReady() {
    // 基类默认实现通知事件接收器 (client 插件系统据此开始注册 UI/订阅事件)
    emitEventSink([&](ClientEventSink& sink) {
        sink.onReady();
    });
}

// ---------------------------------------------------------------------------
// 握手与待处理中断
// ---------------------------------------------------------------------------

void ClientAgentIOBase::handleHelloAck(const WireHelloAck& ack) {
    if (!ack.ok) {
        return;
    }
    // 首次握手: 关注由调用方发起 (本地模式运行壳 / 远程模式连接协程), 这里只记下
    if (!helloAckSeen_) {
        helloAckSeen_ = true;
        return;
    }
    // 传输层重连后再收到 hello_ack: 新连接在服务端眼里是新的, 旧连接的关注
    // 已随断开清掉, 按上次的关注参数重新关注 (带上次收到的序号续传)
    if (!transport_ || focusRequests_.empty()) {
        return;
    }
    const uint64_t lastSeq      = transport_->lastDeltaSeq();
    const uint64_t afterViewSeq = transport_->lastViewSeq();
    for (const auto& [sessionId, record] : focusRequests_) {
        XX_LOGI(
            "[io] hello ack after reconnect: refocus session {} (lastSeq={}, afterViewSeq={})",
            sessionId,
            lastSeq,
            afterViewSeq
        );
        (void)requestSessionFocus(
            sessionId,
            record.historyTail,
            record.language,
            lastSeq,
            afterViewSeq
        );
    }
}

void ClientAgentIOBase::handlePendingInterrupts(const WirePendingInterrupts& list) {
    std::map<int64_t, WirePendingInterrupt> now;
    for (const auto& item : list.items) {
        now[item.interruptId] = item;
    }
    // 新出现的先报: 子类据此开始问用户 (或发询问事件)
    for (const auto& [id, item] : now) {
        if (pendingInterrupts_.find(id) == pendingInterrupts_.end()) {
            onInterruptAppeared(item);
        }
    }
    // 再报消失的: 子类据此结束问答 / 发过期事件
    for (const auto& [id, item] : pendingInterrupts_) {
        if (now.find(id) == now.end()) {
            onInterruptDisappeared(item);
        }
    }
    pendingInterrupts_ = std::move(now);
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
                // 订阅 EVENT_PLUGIN_DATA 的插件回调)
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
