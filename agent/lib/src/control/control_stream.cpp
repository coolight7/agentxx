#include "agentxx/control/control_stream.h"

#include "agentxx/control/constants.h"
#include "agentxx/util/exception.h"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx/http_client.h"
#include <chrono>
#include <optional>
#include <vector>

namespace agentxx {
namespace control {

namespace {

namespace http = boost::beast::http;

/// 从请求目标 (路径 + 查询串) 里取一个参数 (百分号解码; `+` **不**当空格)
std::string queryParamOf(std::string_view target, std::string_view name) {
    const auto q = target.find('?');
    if (q == std::string_view::npos) {
        return {};
    }
    auto   query = target.substr(q + 1);
    size_t pos   = 0;
    while (pos <= query.size()) {
        auto amp = query.find('&', pos);
        auto kv  = query.substr(
            pos,
            amp == std::string_view::npos ? std::string_view::npos : amp - pos
        );
        auto eq = kv.find('=');
        if (eq != std::string_view::npos && kv.substr(0, eq) == name) {
            return utilxx::HttpClient::urlDecode(kv.substr(eq + 1));
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return {};
}

std::string_view headerOf(const http::request<http::string_body>& req, std::string_view name) {
    auto it = req.find(name);
    if (it == req.end()) {
        return {};
    }
    return {it->value().data(), it->value().size()};
}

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
    AuthRequest authRequest;
    authRequest.local      = false;
    authRequest.credential = queryParamOf(req.target(), "password");
    if (authRequest.credential.empty()) {
        authRequest.credential = queryParamOf(req.target(), "token");
    }
    if (authRequest.credential.empty()) {
        const auto authorization = headerOf(req, "Authorization");
        constexpr std::string_view kBearer = "Bearer ";
        if (authorization.size() > kBearer.size() && authorization.starts_with(kBearer)) {
            authRequest.credential = std::string{authorization.substr(kBearer.size())};
        }
    }
    if (authRequest.credential.empty()) {
        authRequest.credential = std::string{headerOf(req, "X-Agentxx-Password")};
    }
    // 与路由层同一套凭据位置: X-Agentxx-Token / Token 也要认
    if (authRequest.credential.empty()) {
        authRequest.credential = std::string{headerOf(req, "X-Agentxx-Token")};
    }
    if (authRequest.credential.empty()) {
        authRequest.credential = std::string{headerOf(req, "Token")};
    }
    authRequest.allowAsk = false;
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
    if (auto typesText = queryParamOf(req.target(), "types"); !typesText.empty()) {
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
    const auto sessionFilter = queryParamOf(req.target(), "session");
    const auto until         = queryParamOf(req.target(), "until");
    int64_t    maxMs         = 0;
    if (auto timeoutText = queryParamOf(req.target(), "timeoutMs"); !timeoutText.empty()) {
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
