#include "agentxx/agent/io/channel_io_transport.h"

#include "agentxx/util/exception.h"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/log.h"

namespace agentxx {
namespace agent {

ChannelAgentIOTransport::ChannelAgentIOTransport(
    std::shared_ptr<Chan> outgoing,
    std::shared_ptr<Chan> incoming
) :
    outgoing_(std::move(outgoing)),
    incoming_(std::move(incoming)) {}

ChannelAgentIOTransport::~ChannelAgentIOTransport() {
    // 见头文件注释: 关闭 channel 使挂起的 async_receive 完成, 防止协程帧挂起持有本对象
    close();
}

std::pair<std::unique_ptr<ChannelAgentIOTransport>, std::unique_ptr<ChannelAgentIOTransport>>
    ChannelAgentIOTransport::makePair(
        asio::any_io_executor clientEx,
        asio::any_io_executor serverEx,
        size_t                cap
    ) {
    auto clientToServer = std::make_shared<Chan>(clientEx, cap);
    auto serverToClient = std::make_shared<Chan>(serverEx, cap);

    auto clientEnd = std::make_unique<ChannelAgentIOTransport>(clientToServer, serverToClient);
    auto serverEnd = std::make_unique<ChannelAgentIOTransport>(serverToClient, clientToServer);

    return {std::move(clientEnd), std::move(serverEnd)};
}

TransportSendStatus ChannelAgentIOTransport::send(WireMessage msg) {
    if (closed_.load(std::memory_order_acquire)) {
        return TransportSendStatus::Closed;
    }
    if (!outgoing_->try_send(utilxx_base::AsioErrorCode{}, std::move(msg))) {
        // channel 满或已关闭: 消息未发送, 记计数并限频报警, 同时把结果交给调用方
        const auto dropped = sendDropCount_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (dropped == 1 || dropped % 256 == 0) {
            XX_LOGW(
                "[channel_transport] send channel unavailable, dropped {} message(s)",
                dropped
            );
        }
        return TransportSendStatus::QueueFull;
    }
    return TransportSendStatus::Sent;
}

asio::awaitable<std::optional<WireMessage>> ChannelAgentIOTransport::recv() {
    // channel 关闭时 async_receive 抛 system_error, 按"无消息"处理返回 nullopt;
    // 取消类异常 (CanceledException/NodeInterrupt) 由 catchErrorAsync 原样抛出
    co_return co_await agentxx::util::catchErrorAsync<std::optional<WireMessage>>(
        [&]() -> asio::awaitable<std::optional<WireMessage>> {
            auto msg = co_await incoming_->async_receive(asio::use_awaitable);
            co_return std::move(msg);
        },
        [](std::string) -> asio::awaitable<std::optional<WireMessage>> {
            co_return std::nullopt;
        }
    );
}

void ChannelAgentIOTransport::close() {
    if (closed_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    outgoing_->close();
    incoming_->close();
}

bool ChannelAgentIOTransport::alive() const noexcept {
    return !closed_.load(std::memory_order_acquire);
}

} // namespace agent
} // namespace agentxx
