#include "agentxx-test/fixtures/endpoint_fixture.h"

#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <chrono>
#include <utility>
#include <vector>

namespace agentxx {
namespace test {

namespace {

/// 当前线程正在生效的推进作用域 (没有则为空)
thread_local EndpointIoScope* g_currentEndpointIoScope = nullptr;

} // namespace

EndpointIoScope::EndpointIoScope() noexcept : previous_(g_currentEndpointIoScope) {
    g_currentEndpointIoScope = this;
}

EndpointIoScope::~EndpointIoScope() {
    g_currentEndpointIoScope = previous_;
}

void EndpointIoScope::add(const std::shared_ptr<asio::io_context>& ctx) {
    if (!ctx) {
        return;
    }
    for (const auto& weak : contexts_) {
        if (auto alive = weak.lock(); alive == ctx) {
            return;
        }
    }
    contexts_.push_back(ctx);
}

void EndpointIoScope::pump() {
    std::vector<std::shared_ptr<asio::io_context>> contexts;
    for (auto it = contexts_.begin(); it != contexts_.end();) {
        if (auto alive = it->lock()) {
            contexts.push_back(std::move(alive));
            ++it;
        } else {
            it = contexts_.erase(it);
        }
    }
    for (auto& ctx : contexts) {
        // 没有未完成工作的 io_context 会自动 stop(), 之后 run_for/poll_one 都直接
        // 返回 (不再执行任何处理); 推进前先 restart, 否则后续投递的处理全被遗弃
        if (ctx->stopped()) {
            ctx->restart();
        }
        ctx->run_for(std::chrono::milliseconds{1});
    }
}

void registerEndpointIo(const std::shared_ptr<asio::io_context>& ctx) {
    if (g_currentEndpointIoScope != nullptr) {
        g_currentEndpointIoScope->add(ctx);
    }
}

void pumpEndpointIos() {
    if (g_currentEndpointIoScope != nullptr) {
        g_currentEndpointIoScope->pump();
    }
}

std::shared_ptr<EndpointFixture> EndpointFixture::create(
    std::shared_ptr<agent::BaseAgent> agent,
    size_t                            deltaBufferCap,
    size_t                            initialSyncTailCount
) {
    auto self    = std::shared_ptr<EndpointFixture>(new EndpointFixture());
    self->owner_ = true;
    self->agent_ = std::move(agent);
    registerEndpointIo(self->agent_->ioCtx);

    agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = self->agent_->ioCtx;
    self->host_   = agent::AgentHost::create(std::move(hostCfg));
    self->host_->attachRoot(self->agent_);

    agent::EndpointConfig ep;
    ep.deltaBufferCap       = deltaBufferCap;
    ep.initialSyncTailCount = initialSyncTailCount;
    self->host_->setEndpointConfig(ep);
    self->endpoint_ = self->host_->endpoint();

    self->attachTransport(agent::ClientRole::Ui, deltaBufferCap);
    return self;
}

std::shared_ptr<EndpointFixture>
    EndpointFixture::addConnection(agent::ClientRole role) {
    auto peer       = std::shared_ptr<EndpointFixture>(new EndpointFixture());
    peer->agent_    = agent_;
    peer->host_     = host_;
    peer->endpoint_ = endpoint_;
    peer->attachTransport(role, 0);
    return peer;
}

EndpointFixture::~EndpointFixture() {
    if (owner_) {
        stopSessionsAndDrain();
    }
    close();
}

void EndpointFixture::stopSessionsAndDrain() {
    if (!host_ || !endpoint_ || !agent_ || !agent_->ioCtx) {
        return;
    }
    endpoint_->shutdownSessions();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    for (;;) {
        if (agent_->ioCtx->stopped()) {
            agent_->ioCtx->restart();
        }
        agent_->ioCtx->run_for(std::chrono::milliseconds{1});
        if (!endpoint_->hasRunningSessions()) {
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
    }
}

void EndpointFixture::close() {
    if (closed_) {
        return;
    }
    closed_ = true;
    if (client_) {
        client_->close();
    }
    // 关闭后把就绪的处理跑完: 对端接收协程挂在 agent io_context 上, 要跑完才能
    // 看到"通道已关闭"并摘掉连接 (用例随后会立刻看连接数)
    if (agent_ && agent_->ioCtx && agent_->ioCtx->stopped()) {
        agent_->ioCtx->restart();
    }
    while (agent_ && agent_->ioCtx && agent_->ioCtx->poll_one() > 0) {
    }
    // 关闭后推进一次 agent io_context: 对端接收协程挂在它上面, 要跑起来才能收到
    // "通道已关闭"并结束; 挂着的接收同时在用例 executor 上登记了未完成的异步操作,
    // 不收尾会让用例的 io_context 析构时一直等它 (进程退出卡住)
    pumpEndpointIos();
}

std::shared_ptr<agent::AgentIOTransportBase> EndpointFixture::client() const {
    return client_;
}

std::shared_ptr<agent::AgentHost> EndpointFixture::host() const {
    return host_;
}

std::shared_ptr<agent::HostEndpoint> EndpointFixture::endpoint() const {
    return endpoint_;
}

std::shared_ptr<agent::BaseAgent> EndpointFixture::agent() const {
    return agent_;
}

void EndpointFixture::startReceiver() {
    if (receiverStarted_) {
        return;
    }
    receiverStarted_ = true;
    auto self        = shared_from_this();
    asio::co_spawn(
        agent_->ioCtx->get_executor(),
        [self]() -> asio::awaitable<void> {
            for (;;) {
                auto msg = co_await self->client_->recv();
                if (!msg.has_value()) {
                    co_return;
                }
                {
                    std::lock_guard<std::mutex> lock(self->inboxMutex_);
                    self->inbox_.push_back(std::move(*msg));
                }
            }
        },
        asio::detached
    );
}

void EndpointFixture::send(agent::WireMessage msg) {
    startReceiver();
    client_->send(std::move(msg));
    // 把这一条触发的处理跑完 (例如 focus 之后立刻找会话运行时的用例):
    // 逐条取就绪的处理函数, 直到没有就绪的为止 (不用 run_for(1ms): 处理慢一点
    // 就会在下一个处理函数跑之前返回, 后面立刻查状态会扑空)
    if (agent_->ioCtx->stopped()) {
        agent_->ioCtx->restart();
    }
    while (agent_->ioCtx->poll_one() > 0) {
    }
}

uint64_t EndpointFixture::nextReqId() {
    return ++reqSeq_;
}

void EndpointFixture::hello() {
    agent::WireHello h;
    h.protocolVersion = agent::WireProtocol::kVersion;
    send(agent::WireMessage{std::move(h)});
}

uint64_t EndpointFixture::focus(
    const std::string& sessionId,
    int32_t            historyTail,
    std::string        language,
    uint64_t           lastSeq,
    uint64_t           afterViewSeq
) {
    agent::WireSessionFocus f;
    f.agentId      = "root";
    f.sessionId    = sessionId;
    f.requestId        = nextReqId();
    f.historyTail  = historyTail;
    f.language     = std::move(language);
    f.lastSeq      = lastSeq;
    f.afterViewSeq = afterViewSeq;
    const uint64_t requestId = f.requestId;
    send(agent::WireMessage{std::move(f)});
    return requestId;
}

uint64_t EndpointFixture::unfocus(const std::string& sessionId) {
    agent::WireSessionUnfocus u;
    u.agentId   = "root";
    u.sessionId = sessionId;
    u.requestId     = nextReqId();
    const uint64_t requestId = u.requestId;
    send(agent::WireMessage{std::move(u)});
    return requestId;
}

uint64_t EndpointFixture::sendInput(
    const std::string& sessionId,
    std::string        text,
    std::string        model
) {
    agent::WireUserInput in;
    in.agentId   = "root";
    in.sessionId = sessionId;
    in.text      = std::move(text);
    in.model     = std::move(model);
    in.requestId     = nextReqId();
    const uint64_t requestId = in.requestId;
    send(agent::WireMessage{std::move(in)});
    return requestId;
}

uint64_t EndpointFixture::cancel(const std::string& sessionId) {
    agent::WireCancel c;
    c.agentId   = "root";
    c.sessionId = sessionId;
    c.requestId     = nextReqId();
    const uint64_t requestId = c.requestId;
    send(agent::WireMessage{std::move(c)});
    return requestId;
}

std::optional<agent::WireMessage> EndpointFixture::take() {
    std::lock_guard<std::mutex> lock(inboxMutex_);
    if (inbox_.empty()) {
        return std::nullopt;
    }
    auto msg = std::move(inbox_.front());
    inbox_.pop_front();
    return msg;
}

void EndpointFixture::drain() {
    std::lock_guard<std::mutex> lock(inboxMutex_);
    inbox_.clear();
}

size_t EndpointFixture::inboxSize() {
    std::lock_guard<std::mutex> lock(inboxMutex_);
    return inbox_.size();
}

asio::awaitable<std::optional<agent::WireMessage>> EndpointFixture::waitForMsg(
    const std::function<bool(const agent::WireMessage&)>& pred,
    int64_t                                               timeoutMs
) {
    const auto deadline
        = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(inboxMutex_);
            for (size_t i = 0; i < inbox_.size(); ++i) {
                if (pred(inbox_[i])) {
                    auto msg = std::move(inbox_[i]);
                    inbox_.erase(inbox_.begin() + static_cast<std::ptrdiff_t>(i));
                    co_return msg;
                }
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            co_return std::nullopt;
        }
        co_await sleepFor(std::chrono::milliseconds{10});
    }
}

asio::awaitable<void> EndpointFixture::sleepFor(std::chrono::milliseconds ms) {
    const auto deadline = std::chrono::steady_clock::now() + ms;
    const auto ex       = co_await asio::this_coro::executor;
    for (;;) {
        pumpEndpointIos();
        // 每轮都先让用例自己的 executor 跑一次排队回调: pumpEndpointIos() 在
        // 系统定时器粒度下可能比这次等待还久, 如果在下面的期限判断直接返回,
        // 整个 sleepFor 就不会交还控制权, 投到用例 executor 上的回调 (例如
        // 插件运行时投回的完成动作) 会一直被压着不执行, 直到别处偶然让出
        co_await asio::post(ex, asio::use_awaitable);
        if (std::chrono::steady_clock::now() >= deadline) {
            co_return;
        }
        asio::steady_timer timer(ex);
        timer.expires_after(std::chrono::milliseconds{1});
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
}

asio::awaitable<bool> EndpointFixture::waitUntil(
    const std::function<bool()>& cond,
    int64_t                      timeoutMs
) {
    const auto deadline
        = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) {
            co_return true;
        }
        co_await sleepFor(std::chrono::milliseconds{10});
    }
    co_return cond();
}

void EndpointFixture::attachTransport(agent::ClientRole role, size_t deltaBufferCap) {
    const auto ex   = agent_->ioCtx->get_executor();
    auto       pair = agent::ChannelAgentIOTransport::makePair(ex, ex);
    client_         = std::move(pair.first);
    auto serverT    = std::shared_ptr<agent::AgentIOTransportBase>(std::move(pair.second));

    agent::HostEndpoint::ServeOptions options;
    options.role           = role;
    options.deltaBufferCap = deltaBufferCap;
    asio::co_spawn(
        ex,
        [endpoint = endpoint_, serverT, options]() -> asio::awaitable<void> {
            co_await endpoint->serveTransport(serverT, options);
        },
        asio::detached
    );
}

} // namespace test
} // namespace agentxx
