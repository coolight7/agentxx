#pragma once

/// 测试用的 host 端点夹具 (HostEndpoint + AgentEndpoint + SessionRuntime)
///
/// - 建一个 AgentHost, 把 agent 挂成内置根 `root`
/// - 在一条进程内 channel 上服务一个连接, 客户端一侧由测试直接读写
/// - hello / session_focus 由测试显式发 (与真实客户端一致)
/// - 后台接收协程把收到的消息放进收件箱, 测试用 take / waitFor 取
#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/io/agent_io_transport.h"
#include "agentxx/agent/io/channel_io_transport.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/asio_error.h"
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace agentxx {
namespace test {

/// 夹具建的 agent io_context 清单
/// - 端点、会话运行时、传输接收循环都投递在 agent 的 io_context 上
/// - 用例线程上没有别人跑它 (主程序形态另有线程), 所以用例的等待循环要调
///   [pumpEndpointIos] 推进它; 用例线程因此就是会话绑定的 io 线程
/// - 只存 weak_ptr: 夹具销毁后自动摘掉
inline std::vector<std::weak_ptr<asio::io_context>>& endpointIoRegistry() {
    static std::vector<std::weak_ptr<asio::io_context>> registry;
    return registry;
}

inline std::mutex& endpointIoRegistryMutex() {
    static std::mutex mutex;
    return mutex;
}

/// 登记一个要由用例推进的 agent io_context (重复登记无害)
inline void registerEndpointIo(const std::shared_ptr<asio::io_context>& ctx) {
    if (!ctx) {
        return;
    }
    std::lock_guard<std::mutex> lock(endpointIoRegistryMutex());
    auto&                       list = endpointIoRegistry();
    for (const auto& weak : list) {
        if (auto alive = weak.lock(); alive == ctx) {
            return;
        }
    }
    list.push_back(ctx);
}

/// 推进所有夹具 agent 的 io_context 一小会儿 (每个最多 1 ms)
inline void pumpEndpointIos() {
    std::vector<std::shared_ptr<asio::io_context>> contexts;
    {
        std::lock_guard<std::mutex> lock(endpointIoRegistryMutex());
        auto&                       list = endpointIoRegistry();
        for (auto it = list.begin(); it != list.end();) {
            if (auto alive = it->lock()) {
                contexts.push_back(std::move(alive));
                ++it;
            } else {
                it = list.erase(it);
            }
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

class EndpointFixture : public std::enable_shared_from_this<EndpointFixture> {
public:

    /// 建 host + 端点 + 一条连接 (不自动发 hello / session_focus)
    /// - `deltaBufferCap` / `initialSyncTailCount` 写进端点配置
    static std::shared_ptr<EndpointFixture> create(
        std::shared_ptr<agent::BaseAgent> agent,
        size_t                            deltaBufferCap       = 0,
        size_t                            initialSyncTailCount = 0
    ) {
        auto self = std::shared_ptr<EndpointFixture>(new EndpointFixture());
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

    /// 在同一个端点上再开一条连接 (自己的传输与收件箱; 用于多连接用例)
    std::shared_ptr<EndpointFixture>
        addConnection(agent::ClientRole role = agent::ClientRole::Ui) {
        auto peer       = std::shared_ptr<EndpointFixture>(new EndpointFixture());
        peer->agent_    = agent_;
        peer->host_     = host_;
        peer->endpoint_ = endpoint_;
        peer->attachTransport(role, 0);
        return peer;
    }

    ~EndpointFixture() {
        if (owner_) {
            stopSessionsAndDrain();
        }
        close();
    }

    /// 停掉本夹具创建的全部会话运行时, 并推进 agent io_context 直到驱动循环退出
    /// - 夹具销毁时调用: 否则遗留的会话运行时仍挂在 wake channel 上, 之后每轮
    ///   pumpEndpointIos() 都要为它空等一个时间片, 同进程后续用例越来越慢
    void stopSessionsAndDrain() {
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

    EndpointFixture(const EndpointFixture&)            = delete;
    EndpointFixture& operator=(const EndpointFixture&) = delete;

    void close() {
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

    std::shared_ptr<agent::AgentIOTransportBase> client() const {
        return client_;
    }

    std::shared_ptr<agent::AgentHost> host() const {
        return host_;
    }

    std::shared_ptr<agent::HostEndpoint> endpoint() const {
        return endpoint_;
    }

    std::shared_ptr<agent::BaseAgent> agent() const {
        return agent_;
    }

    /// 启动后台接收协程 (把 client 收到的消息放进收件箱; 幂等)
    void startReceiver() {
        if (receiverStarted_) {
            return;
        }
        receiverStarted_ = true;
        auto self = shared_from_this();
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

    void send(agent::WireMessage msg) {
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

    /// 分配一个请求序号 (与真实客户端一样从 1 递增)
    uint64_t nextReqId() {
        return ++reqSeq_;
    }

    /// 发 hello (握手; 协议版本取当前版本)
    void hello() {
        agent::WireHello h;
        h.protocolVersion = agent::WireProtocol::kVersion;
        send(agent::WireMessage{std::move(h)});
    }

    /// 发 session_focus (关注一个会话); 返回请求的 reqId
    /// - `lastSeq` / `afterViewSeq` > 0 时声明客户端已持有的序号 (增量重放/补拉)
    uint64_t focus(
        const std::string& sessionId,
        int32_t            historyTail = 0,
        std::string        language    = "en",
        uint64_t           lastSeq     = 0,
        uint64_t           afterViewSeq = 0
    ) {
        agent::WireSessionFocus f;
        f.agentId      = "root";
        f.sessionId    = sessionId;
        f.reqId        = nextReqId();
        f.historyTail  = historyTail;
        f.language     = std::move(language);
        f.lastSeq      = lastSeq;
        f.afterViewSeq = afterViewSeq;
        const uint64_t reqId = f.reqId;
        send(agent::WireMessage{std::move(f)});
        return reqId;
    }

    /// 发 session_unfocus
    uint64_t unfocus(const std::string& sessionId) {
        agent::WireSessionUnfocus u;
        u.agentId   = "root";
        u.sessionId = sessionId;
        u.reqId     = nextReqId();
        const uint64_t reqId = u.reqId;
        send(agent::WireMessage{std::move(u)});
        return reqId;
    }

    /// 发一条用户输入; 返回请求的 reqId
    uint64_t sendInput(const std::string& sessionId, std::string text, std::string model = {}) {
        agent::WireUserInput in;
        in.agentId   = "root";
        in.sessionId = sessionId;
        in.text      = std::move(text);
        in.model     = std::move(model);
        in.reqId     = nextReqId();
        const uint64_t reqId = in.reqId;
        send(agent::WireMessage{std::move(in)});
        return reqId;
    }

    /// 发 cancel (取消当前轮次); 返回请求的 reqId
    uint64_t cancel(const std::string& sessionId) {
        agent::WireCancel c;
        c.agentId   = "root";
        c.sessionId = sessionId;
        c.reqId     = nextReqId();
        const uint64_t reqId = c.reqId;
        send(agent::WireMessage{std::move(c)});
        return reqId;
    }

    /// 取一条已收到的消息 (没有则空)
    std::optional<agent::WireMessage> take() {
        std::lock_guard<std::mutex> lock(inboxMutex_);
        if (inbox_.empty()) {
            return std::nullopt;
        }
        auto msg = std::move(inbox_.front());
        inbox_.pop_front();
        return msg;
    }

    /// 丢掉已收到的全部消息
    void drain() {
        std::lock_guard<std::mutex> lock(inboxMutex_);
        inbox_.clear();
    }

    /// 已收到但还没取走的条数
    size_t inboxSize() {
        std::lock_guard<std::mutex> lock(inboxMutex_);
        return inbox_.size();
    }

    /// 等一条满足条件的消息 (不符合的留在收件箱里; 超时返回空)
    asio::awaitable<std::optional<agent::WireMessage>> waitForMsg(
        const std::function<bool(const agent::WireMessage&)>& pred,
        int64_t                                               timeoutMs = 8000
    ) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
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

    /// 等一条指定类型的消息 (其它类型的消息留在收件箱)
    template<typename T>
    asio::awaitable<std::optional<T>> waitFor(int64_t timeoutMs = 8000) {
        auto msg = co_await waitForMsg(
            [](const agent::WireMessage& m) {
                return std::holds_alternative<T>(m);
            },
            timeoutMs
        );
        if (!msg.has_value()) {
            co_return std::nullopt;
        }
        co_return std::get<T>(*msg);
    }

    /// 等一条指定类型且满足条件的消息
    template<typename T>
    asio::awaitable<std::optional<T>> waitFor(
        const std::function<bool(const T&)>& pred,
        int64_t                              timeoutMs = 8000
    ) {
        auto msg = co_await waitForMsg(
            [&pred](const agent::WireMessage& m) {
                if (const auto* p = std::get_if<T>(&m)) {
                    return pred(*p);
                }
                return false;
            },
            timeoutMs
        );
        if (!msg.has_value()) {
            co_return std::nullopt;
        }
        co_return std::get<T>(*msg);
    }

    /// 等指定类型的消息到达的条数 (收件箱里已有的也算)
    template<typename T>
    size_t countOf() {
        std::lock_guard<std::mutex> lock(inboxMutex_);
        size_t                      n = 0;
        for (const auto& m : inbox_) {
            if (std::holds_alternative<T>(m)) {
                ++n;
            }
        }
        return n;
    }

    /// 是否已经收到过指定类型的消息
    template<typename T>
    bool has() {
        return countOf<T>() > 0;
    }

    /// 等一段跑在 agent io_context 上的协程结束 (等待期间推进 io_context)
    /// - 用例正文直接 co_await 运行时上的异步方法时用它: 否则 io_context 停着不动
    template<typename T>
    asio::awaitable<T> awaitPumping(std::function<asio::awaitable<T>()> fn) {
        struct State {
            std::optional<T> value;
            bool             done = false;
        };
        auto       state = std::make_shared<State>();
        const auto ex    = co_await asio::this_coro::executor;
        asio::co_spawn(
            ex,
            [fn = std::move(fn), state]() -> asio::awaitable<void> {
                state->value = co_await fn();
                state->done  = true;
            },
            asio::detached
        );
        while (!state->done) {
            pumpEndpointIos();
            co_await asio::post(ex, asio::use_awaitable);
        }
        co_return std::move(*state->value);
    }

    /// 等一段时间, 期间持续推进 agent 的 io_context
    asio::awaitable<void> sleepFor(std::chrono::milliseconds ms) {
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

    /// 等条件成立 (轮询)
    asio::awaitable<bool> waitUntil(
        const std::function<bool()>& cond,
        int64_t                      timeoutMs = 8000
    ) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
        while (std::chrono::steady_clock::now() < deadline) {
            if (cond()) {
                co_return true;
            }
            co_await sleepFor(std::chrono::milliseconds{10});
        }
        co_return cond();
    }

private:

    EndpointFixture() = default;

    /// 建一条连接并在端点上服务它 (收包循环在后台协程里跑)
    void attachTransport(agent::ClientRole role, size_t deltaBufferCap) {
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

    std::shared_ptr<agent::BaseAgent>            agent_;
    std::shared_ptr<agent::AgentHost>            host_;
    std::shared_ptr<agent::HostEndpoint>         endpoint_;
    std::shared_ptr<agent::AgentIOTransportBase> client_;
    std::mutex                                   inboxMutex_;
    std::deque<agent::WireMessage>               inbox_;
    uint64_t                                     reqSeq_          = 0;
    bool                                         receiverStarted_ = false;
    bool                                         owner_           = false;
    bool                                         closed_          = false;
};

} // namespace test
} // namespace agentxx
