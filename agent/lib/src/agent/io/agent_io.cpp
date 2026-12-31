#include "agentxx/agent/io/agent_io.h"

#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"

namespace agentxx {
namespace agent {

AgentIOBase::~AgentIOBase() = default;

bool AgentIOBase::sendOnConnection(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    WireMessage                                  msg
) {
    if (!transport) {
        return false;
    }
    if (!transport->alive()) {
        XX_LOGD("[io] drop message to disconnected connection");
        return false;
    }
    return transport->send(std::move(msg)) == TransportSendStatus::Sent;
}

asio::awaitable<void> AgentIOBase::serveConnection(std::shared_ptr<AgentIOTransportBase> transport) {
    if (!transport) {
        co_return;
    }
    const auto ex = co_await asio::this_coro::executor;
    while (transport->alive()) {
        auto msg = co_await transport->recv();
        if (!msg.has_value()) {
            if (!transport->alive() || !transport->inputEnded()) {
                break;
            }
            // 输入结束但传输还能发送 (如 JSONL 的 stdin EOF): 连接继续留在连接表里,
            // 会话的推送照常写出去; 等传输真正关闭后再退出
            asio::steady_timer timer(ex);
            timer.expires_after(std::chrono::milliseconds{50});
            utilxx_base::AsioErrorCode ec;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
            continue;
        }
        onConnectionMessage(transport, std::move(msg.value()));
    }
    onConnectionClosed(transport);
    co_return;
}

} // namespace agent
} // namespace agentxx
