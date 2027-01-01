#pragma once

/// 测试用的 host 端点夹具 (HostEndpoint + AgentEndpoint + SessionRuntime)
///
/// - 建一个 AgentHost, 把 agent 挂成内置根 `root`
/// - 在一条进程内 channel 上服务一个连接, 客户端一侧由测试直接读写
/// - hello / session_focus 由测试显式发 (与真实客户端一致)
/// - 后台接收协程把收到的消息放进收件箱, 测试用 take / waitFor 取
///
/// 实现位于 `agent/test/fixtures/endpoint_fixture.cpp`。
#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/io/transport.h"
#include "agentxx/agent/io/channel_io_transport.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "asio/awaitable.hpp"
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

/// 一次模块运行的 io_context 推进作用域
///
/// - 在模块函数栈上建一个: 期间 [registerEndpointIo] 登记的 io_context 由
///   [pumpEndpointIos] 推进; 作用域析构后清单随之丢弃, 不带出到下一个模块
/// - 同一线程上嵌套时内层暂时接替, 析构后恢复外层
/// - 只存 weak_ptr: 夹具销毁后自动摘掉
class EndpointIoScope {
public:

    EndpointIoScope() noexcept;
    ~EndpointIoScope();
    EndpointIoScope(const EndpointIoScope&)            = delete;
    EndpointIoScope& operator=(const EndpointIoScope&) = delete;

    /// 登记一个要由用例推进的 io_context (重复登记无害)
    void add(const std::shared_ptr<asio::io_context>& ctx);

    /// 推进已登记且仍存活的 io_context 一小会儿 (每个最多 1 ms)
    void pump();

private:

    std::vector<std::weak_ptr<asio::io_context>> contexts_;
    EndpointIoScope*                             previous_ = nullptr;
};

/// 把 io_context 登记到当前线程生效的作用域 (没有作用域时不登记)
/// - 端点、会话运行时、传输接收循环都投递在 agent 的 io_context 上
/// - 用例线程上没有别人跑它 (主程序形态另有线程), 所以用例的等待循环要调
///   [pumpEndpointIos] 推进它; 用例线程因此就是会话绑定的 io 线程
void registerEndpointIo(const std::shared_ptr<asio::io_context>& ctx);

/// 推进当前作用域登记的全部 agent io_context 一小会儿 (每个最多 1 ms)
/// - 没有生效的作用域时不做事
void pumpEndpointIos();

class EndpointFixture : public std::enable_shared_from_this<EndpointFixture> {
public:

    /// 建 host + 端点 + 一条连接 (不自动发 hello / session_focus)
    /// - `deltaBufferCap` / `initialSyncTailCount` 写进端点配置
    static std::shared_ptr<EndpointFixture> create(
        std::shared_ptr<agent::BaseAgent> agent,
        size_t                            deltaBufferCap       = 0,
        size_t                            initialSyncTailCount = 0
    );

    /// 在同一个端点上再开一条连接 (自己的传输与收件箱; 用于多连接用例)
    std::shared_ptr<EndpointFixture>
        addConnection(agent::ClientRole role = agent::ClientRole::Ui);

    ~EndpointFixture();

    /// 停掉本夹具创建的全部会话运行时, 并推进 agent io_context 直到驱动循环退出
    /// - 夹具销毁时调用: 否则遗留的会话运行时仍挂在 wake channel 上, 之后每轮
    ///   pumpEndpointIos() 都要为它空等一个时间片, 同进程后续用例越来越慢
    void stopSessionsAndDrain();

    EndpointFixture(const EndpointFixture&)            = delete;
    EndpointFixture& operator=(const EndpointFixture&) = delete;

    void close();

    std::shared_ptr<agent::AgentIOTransportBase> client() const;

    std::shared_ptr<agent::AgentHost> host() const;

    std::shared_ptr<agent::HostEndpoint> endpoint() const;

    std::shared_ptr<agent::BaseAgent> agent() const;

    /// 启动后台接收协程 (把 client 收到的消息放进收件箱; 幂等)
    void startReceiver();

    void send(agent::WireMessage msg);

    /// 分配一个请求序号 (与真实客户端一样从 1 递增)
    uint64_t nextReqId();

    /// 发 hello (握手; 协议版本取当前版本)
    void hello();

    /// 发 session_focus (关注一个会话); 返回请求的 requestId
    /// - `lastSeq` / `afterViewSeq` > 0 时声明客户端已持有的序号 (增量重放/补拉)
    uint64_t focus(
        const std::string& sessionId,
        int32_t            historyTail  = 0,
        std::string        language     = "en",
        uint64_t           lastSeq      = 0,
        uint64_t           afterViewSeq = 0
    );

    /// 发 session_unfocus
    uint64_t unfocus(const std::string& sessionId);

    /// 发一条用户输入; 返回请求的 requestId
    uint64_t sendInput(const std::string& sessionId, std::string text, std::string model = {});

    /// 发 cancel (取消当前轮次); 返回请求的 requestId
    uint64_t cancel(const std::string& sessionId);

    /// 取一条已收到的消息 (没有则空)
    std::optional<agent::WireMessage> take();

    /// 丢掉已收到的全部消息
    void drain();

    /// 已收到但还没取走的条数
    size_t inboxSize();

    /// 等一条满足条件的消息 (不符合的留在收件箱里; 超时返回空)
    asio::awaitable<std::optional<agent::WireMessage>> waitForMsg(
        const std::function<bool(const agent::WireMessage&)>& pred,
        int64_t                                               timeoutMs = 8000
    );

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
    asio::awaitable<void> sleepFor(std::chrono::milliseconds ms);

    /// 等条件成立 (轮询)
    asio::awaitable<bool> waitUntil(
        const std::function<bool()>& cond,
        int64_t                      timeoutMs = 8000
    );

private:

    EndpointFixture() = default;

    /// 建一条连接并在端点上服务它 (收包循环在后台协程里跑)
    void attachTransport(agent::ClientRole role, size_t deltaBufferCap);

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
