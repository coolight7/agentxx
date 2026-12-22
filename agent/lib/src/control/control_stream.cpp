#include "agentxx/control/control_stream.h"

#include "agentxx/control/constants.h"
#include "agentxx/util/exception.h"
#include "control_http_util.h"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include <chrono>
#include <optional>
#include <vector>

namespace agentxx {
namespace control {

namespace {

namespace http = boost::beast::http;

} // namespace

size_t ControlEventStream::subscribe(
    std::string            sessionId,
    std::set<std::string>  types,
    std::shared_ptr<Queue> queue
) {
    if (!queue) {
        return 0;
    }
    size_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        id = nextId_++;
        subscribers_.emplace(
            id,
            Subscriber{std::move(sessionId), std::move(types), std::move(queue)}
        );
        subscriberCount_.store(subscribers_.size(), std::memory_order_relaxed);
    }
    return id;
}

void ControlEventStream::unsubscribe(size_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    subscribers_.erase(id);
    subscriberCount_.store(subscribers_.size(), std::memory_order_relaxed);
}

void ControlEventStream::publish(
    std::string_view event,
    std::string      data,
    std::string_view session
) {
    if (!hasSubscriber()) {
        return;
    }
    // 先在锁内筛出要收的队列, 发送放到锁外: try_send 线程安全, 也不会卡住订阅/退订
    std::vector<std::shared_ptr<Queue>> targets;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [id, subscriber] : subscribers_) {
            (void)id;
            if (!subscriber.session.empty() && !session.empty()
                && subscriber.session != session) {
                continue;
            }
            if (!subscriber.types.empty() && !subscriber.types.contains(std::string{event})) {
                continue;
            }
            if (subscriber.queue) {
                targets.push_back(subscriber.queue);
            }
        }
    }
    for (auto& queue : targets) {
        queue->try_send(
            utilxx_base::AsioErrorCode{},
            std::pair<std::string, std::string>{std::string{event}, data}
        );
    }
}

asio::awaitable<void> ControlEventStream::serve(
    utilxx::HttpServer::Request&                   req,
    std::shared_ptr<utilxx::HttpServer::SseWriter> writer,
    ControlAuth&                                   auth,
    std::string                                    runtimeId
) {
    if (!writer) {
        co_return;
    }
    // SSE 路由拿不到对端地址, 因此这里必须凭据有效 (本机命令行从注册文件带令牌)
    const auto  peerAuth = parsePeerAuth(req, {});
    AuthRequest authRequest;
    authRequest.local      = peerAuth.local;
    authRequest.credential = peerAuth.credential;
    authRequest.allowAsk   = false;
    const auto authResult = auth.authorize(authRequest);
    if (!authResult.ok) {
        utilxx_base::Json body = utilxx_base::Json::object();
        body["ok"]             = false;
        body["error"]          = utilxx_base::Json::object();
        body["error"]["code"]  = "need_token";
        body["error"]["message"] = "事件流必须带凭据";
        co_await writer->writeResponse(
            http::status::unauthorized,
            "application/json; charset=utf-8",
            body.dump()
        );
        co_return;
    }

    std::set<std::string> types;
    if (auto typesText = queryParam(req.target(), "types"); !typesText.empty()) {
        size_t pos = 0;
        while (pos <= typesText.size()) {
            auto comma = typesText.find(',', pos);
            auto item  = typesText.substr(
                pos,
                comma == std::string::npos ? std::string::npos : comma - pos
            );
            if (!item.empty()) {
                types.insert(item);
            }
            if (comma == std::string::npos) {
                break;
            }
            pos = comma + 1;
        }
    }
    const auto sessionFilter = queryParam(req.target(), "session");
    const auto until         = queryParam(req.target(), "until");
    int64_t    maxMs         = 0;
    if (auto timeoutText = queryParam(req.target(), "timeoutMs"); !timeoutText.empty()) {
        try {
            maxMs = std::stoll(timeoutText);
        } catch (...) {
            maxMs = 0;
        }
    }

    auto queue = std::make_shared<Queue>(co_await asio::this_coro::executor, 1024);
    const size_t subscription = subscribe(sessionFilter, types, queue);
    if (subscription == 0) {
        co_await writer->close();
        co_return;
    }

    utilxx_base::Json ready = utilxx_base::Json::object();
    ready["runtimeId"]      = runtimeId;
    ready["session"]        = sessionFilter;
    ready["seq"]            = 0;
    if (!co_await writer->writeEvent("ready", ready.dump())) {
        unsubscribe(subscription);
        co_return;
    }

    const auto startMs = std::chrono::steady_clock::now();
    auto       ex      = co_await asio::this_coro::executor;
    bool       closing = false;
    while (!closing) {
        auto received = co_await agentxx::util::catchErrorAsync<
            std::optional<std::pair<std::string, std::string>>>(
            [&]() -> asio::awaitable<std::optional<std::pair<std::string, std::string>>> {
                asio::steady_timer timer(ex);
                timer.expires_after(std::chrono::milliseconds{kStreamHeartbeatMs});
                timer.async_wait([queue](const utilxx_base::AsioErrorCode& ec) {
                    if (ec) {
                        return;
                    }
                    queue->try_send(
                        utilxx_base::AsioErrorCode{},
                        std::pair<std::string, std::string>{"heartbeat", "{}"}
                    );
                });
                auto value = co_await queue->async_receive(asio::use_awaitable);
                timer.cancel();
                co_return value;
            },
            [&](std::string) -> asio::awaitable<
                std::optional<std::pair<std::string, std::string>>> {
                co_return std::nullopt;
            }
        );
        if (!received.has_value()) {
            break;
        }
        const auto& [event, data] = *received;
        if (!co_await writer->writeEvent(event, data)) {
            break;
        }
        if (until == "turn_end" && event == "turn_result") {
            break;
        }
        if (event == "heartbeat") {
            if (maxMs > 0) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - startMs
                )
                                         .count();
                if (elapsed >= maxMs) {
                    break;
                }
            }
        }
    }
    unsubscribe(subscription);
    co_await writer->close();
    co_return;
}

} // namespace control
} // namespace agentxx
