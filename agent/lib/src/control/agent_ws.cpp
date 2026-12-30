#include "agentxx/control/agent_ws.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/io/ws_io_transport.h"
#include "agentxx/control/constants.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/control/net_peer.h"
#include "asio/this_coro.hpp"
#include "utilxx/ws_client.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/log.h"
#include <variant>

namespace agentxx {
namespace control {

namespace {

/// 把服务端日志经 transport 转发给远程客户端的 LogSink
/// 继承 ThreadedLogSink: 后台线程串行处理, send 无需额外加锁
class TransportLogSink : public utilxx_base::ThreadedLogSink {
public:

    explicit TransportLogSink(std::shared_ptr<agent::AgentIOTransportBase> transport) :
        transport_(std::move(transport)) {}

    void onLog(const utilxx_base::LogEntry& entry) override {
        if (auto t = transport_.lock()) {
            t->send(agent::WireLog{static_cast<int>(entry.level), entry.message});
        }
    }

private:

    std::weak_ptr<agent::AgentIOTransportBase> transport_;
};

} // namespace

void installAgentWsRoute(ControlPlane& plane, utilxx::HttpServer& server) {
    auto self = plane.weak_from_this();
    server.enableWebSocket(
        std::string{kRouteAgent},
        [self](utilxx::HttpServer::WsStream& ws) -> asio::awaitable<void> {
            auto sp = self.lock();
            if (!sp) {
                co_return;
            }
            auto ex = co_await asio::this_coro::executor;
            // 对端地址用于来源检查; 取不到时按进程内来源处理 (不做密码检查)
            std::string peer;
            {
                utilxx_base::AsioErrorCode ec;
                auto endpoint = ws.next_layer().socket().remote_endpoint(ec);
                if (!ec) {
                    peer = endpoint.address().to_string();
                    peer += ":";
                    peer += std::to_string(endpoint.port());
                }
            }
            auto client    = utilxx::wrapAcceptedWs(ex, std::move(ws));
            auto transport = std::make_shared<agent::WsAgentIOTransport>(
                ex,
                std::move(client),
                agent::WsAgentIOTransport::Config{}
            );
            co_await serveAgentWsConnection(*sp, std::move(transport), peer);
        }
    );
}

asio::awaitable<void> serveAgentWsConnection(
    ControlPlane&                                plane,
    std::shared_ptr<agent::AgentIOTransportBase> transport,
    std::string_view                             peer
) {
    if (!transport) {
        co_return;
    }

    // 服务端模式初始化: 启动读写循环, 不发送 hello
    agent::WireHello dummyHello;
    if (!(co_await transport->connect(dummyHello))) {
        co_return;
    }

    // 等客户端 hello: 鉴权要用它的 token, 之后由 host 端点接管这条连接
    auto msg = co_await transport->recv();
    if (!msg) {
        co_return;
    }
    auto* hello = std::get_if<agent::WireHello>(&*msg);
    if (!hello) {
        co_return;
    }

    // 鉴权 (顺序: 本机免密 -> 非本机看 public -> 再比密码)
    // - 进程内通道没有对端地址, 按本机处理
    if (!peer.empty() && !isLocalPeer(peer)) {
        if (!plane.config().agentServerPublic) {
            XX_LOGW("[control] reject non-local /agent connection from {} (not public)", peer);
            transport->send(agent::WireHelloAck{
                .ok              = false,
                .error           = "not_public: /agent only accepts local connections "
                                   "(set server.agentServer.public: true to allow remote)",
                .protocolVersion = agent::WireProtocol::kVersion,
            });
            co_return;
        }
        // 打开 public 但没配密码时同样拒绝: 不允许任意来源的连接直接进来
        if (plane.config().password.empty() || hello->token != plane.config().password) {
            XX_LOGW("[control] reject non-local /agent connection from {} (bad password)", peer);
            transport->send(agent::WireHelloAck{
                .ok              = false,
                .error           = "not_authorized: wrong password",
                .protocolVersion = agent::WireProtocol::kVersion,
            });
            co_return;
        }
    }

    auto host = plane.host();
    if (!host) {
        co_return;
    }

    // 注册日志转发 sink: 将服务端日志经 transport 推送给远程客户端
    auto logSink = std::make_shared<TransportLogSink>(transport);
    utilxx_base::LogDispatcher::instance().addSink(logSink);

    // 连接交给 host 端点: 首条 hello 已经读过, 原样交给它处理
    agent::HostEndpoint::ServeOptions options;
    options.role         = agent::ClientRole::Ui;
    options.firstMessage = std::move(*msg);
    co_await host->endpoint()->serveTransport(transport, options);

    utilxx_base::LogDispatcher::instance().removeSink(logSink);
}

} // namespace control
} // namespace agentxx
