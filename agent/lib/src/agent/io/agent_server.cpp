#include "agentxx/agent/io/agent_server.h"

#include "agentxx/agent/io/ws_io_transport.h"
#include "agentxx/control/identity.h"
#include "agentxx/control/net_peer.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/this_coro.hpp"
#include "utilxx/ws_client.h"
#include "utilxx_base/log.h"
#include <random>

namespace agentxx {
namespace agent {
namespace io {

/// 将服务端日志经 transport 转发给远程客户端的 LogSink
/// 继承 ThreadedLogSink: 后台线程串行处理, send 无需额外加锁
class TransportLogSink : public utilxx_base::ThreadedLogSink {
public:

    explicit TransportLogSink(std::shared_ptr<AgentIOTransportBase> transport) :
        transport_(std::move(transport)) {}

    void onLog(const utilxx_base::LogEntry& entry) override {
        if (auto t = transport_.lock()) {
            t->send(WireLog{static_cast<int>(entry.level), entry.message});
        }
    }

private:

    std::weak_ptr<AgentIOTransportBase> transport_;
};

AgentServer::AgentServer(std::shared_ptr<AgentHost> host, Config config) :
    host_(std::move(host)),
    config_(std::move(config)) {
    if (host_) {
        ex_ = host_->ioCtx()->get_executor();
    }
    if (config_.http.address.empty()) {
        config_.http.address = "0.0.0.0";
    }
    if (config_.password.empty() && config_.autoGenerateToken) {
        config_.password = generateToken();
    }
    // 端点配置: 本服务给的连接默认值
    if (host_) {
        EndpointConfig ep;
        ep.interruptTimeout               = config_.interruptTimeout;
        ep.stopWhenAllClientsDisconnected = config_.stopWhenAllClientsDisconnected;
        ep.gracePeriod                    = config_.gracePeriod;
        ep.deltaBufferCap                 = config_.deltaBufferCap;
        ep.initialSyncTailCount           = config_.initialSyncTailCount;
        host_->setEndpointConfig(ep);
    }
}

AgentServer::~AgentServer() {
    if (isIoThread()) {
        stop();
    } else {
        if (http_) {
            http_->stop();
        }
    }
}

void AgentServer::bindIoThread() const noexcept {
    ioThreadId_.store(std::this_thread::get_id(), std::memory_order_relaxed);
}

void AgentServer::bindIoThreadIfUnset() const noexcept {
    std::thread::id expected{};
    ioThreadId_
        .compare_exchange_strong(expected, std::this_thread::get_id(), std::memory_order_relaxed);
}

bool AgentServer::isIoThread() const noexcept {
    auto bound = ioThreadId_.load(std::memory_order_relaxed);
    return bound == std::thread::id{} || bound == std::this_thread::get_id();
}

void AgentServer::assertIoThread() const {
    auto bound = ioThreadId_.load(std::memory_order_relaxed);
    if (bound == std::thread::id{} || bound == std::this_thread::get_id()) {
        return;
    }
#ifndef NDEBUG
    assert(
        false && "AgentServer: all operations must only be performed on the bound agent io thread"
    );
#else
    XX_LOGE(
        "AgentServer: method called off io thread; callers must post to the host executor"
    );
#endif
}

std::string AgentServer::generateToken(size_t bytes) {
    static const char* hex = "0123456789abcdef";
    std::random_device rd;
    std::string        token;
    token.reserve(bytes * 2);
    for (size_t i = 0; i < bytes; ++i) {
        unsigned r = rd();
        token.push_back(hex[(r >> 4) & 0xFu]);
        token.push_back(hex[r & 0xFu]);
    }
    return token;
}

void AgentServer::start(asio::any_io_executor ex) {
    ex_ = ex;
    bindIoThread();
    http_ = std::make_unique<utilxx::HttpServer>(config_.http);
    http_->enableWebSocket(config_.defaultBasePath, [this](utilxx::HttpServer::WsStream& ws) {
        return handleWs(ws);
    });
    http_->startAsync(ex);
    XX_OUT(
        "[agent_server] agent WS service on {}:{}{} (password={}, public={})",
        config_.http.address,
        port(),
        config_.defaultBasePath,
        config_.password,
        config_.agentServerPublic
    );
    syncRuntimeEndpoint();
}

void AgentServer::syncRuntimeEndpoint() {
    if (!host_) {
        return;
    }
    auto registry = host_->rootAgent() ? host_->rootAgent()->agentContext : nullptr;
    if (!registry || !registry->runtimeRegistry) {
        return;
    }
    registry->runtimeRegistry->setHttpEndpoint(config_.http.address, port());
}

void AgentServer::stop() {
    assertIoThread();
    if (http_) {
        http_->stop();
    }
}

uint16_t AgentServer::port() const {
    return http_ ? http_->port() : 0;
}

asio::awaitable<void> AgentServer::handleWs(utilxx::HttpServer::WsStream& ws) {
    bindIoThreadIfUnset();
    auto ex = co_await asio::this_coro::executor;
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
    auto client = utilxx::wrapAcceptedWs(ex, std::move(ws));
    auto transport
        = std::make_shared<WsAgentIOTransport>(ex, std::move(client), WsAgentIOTransport::Config{});
    co_await serveTransport(std::move(transport), std::move(peer));
}

asio::awaitable<void> AgentServer::serveTransport(
    std::shared_ptr<AgentIOTransportBase> transport,
    std::string                           peer
) {
    bindIoThreadIfUnset();
    assertIoThread();
    if (!ex_) {
        ex_ = co_await asio::this_coro::executor;
    }
    if (!host_ || !transport) {
        co_return;
    }

    // 服务端模式初始化: 启动读写循环, 不发送 hello
    WireHello dummyHello;
    bool      initOk = co_await transport->connect(dummyHello);
    if (!initOk) {
        co_return;
    }

    // 等待客户端 hello (鉴权要用它的 token; 之后由 host 端点接管这条连接)
    auto msg = co_await transport->recv();
    if (!msg) {
        co_return;
    }
    auto* hello = std::get_if<WireHello>(&*msg);
    if (!hello) {
        co_return;
    }

    // 鉴权 (顺序: 本机免密 → 非本机看 public → 再比密码)
    // - 进程内通道没有对端地址, 按本机处理
    if (!peer.empty() && !control::isLocalPeer(peer)) {
        if (!config_.agentServerPublic) {
            XX_LOGW("[agent_server] reject non-local connection from {} (not public)", peer);
            transport->send(WireHelloAck{
                .ok              = false,
                .error           = "not_public: /agent only accepts local connections "
                                   "(set server.agentServer.public: true to allow remote)",
                .protocolVersion = WireProtocol::kVersion,
            });
            co_return;
        }
        if (!config_.password.empty() && hello->token != config_.password) {
            XX_LOGW("[agent_server] reject non-local connection from {} (bad password)", peer);
            transport->send(WireHelloAck{
                .ok              = false,
                .error           = "not_authorized: wrong password",
                .protocolVersion = WireProtocol::kVersion,
            });
            co_return;
        }
    }

    // 注册日志转发 sink: 将服务端日志经 transport 推送给远程客户端
    auto logSink = std::make_shared<TransportLogSink>(transport);
    utilxx_base::LogDispatcher::instance().addSink(logSink);

    // 连接交给 host 端点: 首条 hello 已经读过, 原样交给它处理
    HostEndpoint::ServeOptions options;
    options.role             = ClientRole::Ui;
    options.interruptTimeout = config_.interruptTimeout;
    options.deltaBufferCap   = config_.deltaBufferCap;
    options.firstMessage     = std::move(*msg);
    co_await host_->endpoint()->serveTransport(transport, options);

    utilxx_base::LogDispatcher::instance().removeSink(logSink);
}

} // namespace io
} // namespace agent
} // namespace agentxx
