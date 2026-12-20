/// 控制面事件流: `/cli/stream` 的订阅表与出口
///
/// - 订阅表会被 HTTP 工作线程 (订阅/退订) 与 agent io 线程 (发布) 同时访问,
///   读写都经互斥量; `hasSubscriber` 走原子计数, 没有订阅者时发布方不必做 JSON 转换
/// - 每条订阅按可选会话 id 与事件名集合过滤; 队列满时丢弃 (SSE 客户端跟不上时
///   不让发布方等待)
#pragma once

#include "agentxx/control/control_auth.h"
#include "utilxx_base/asio_error.h"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "utilxx/http_server.h"
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace agentxx {
namespace control {

/// 控制面事件流
class ControlEventStream {
public:

    /// 订阅方接收队列: (事件名, JSON 文本)
    using Queue = asio::experimental::concurrent_channel<
        void(utilxx_base::AsioErrorCode, std::pair<std::string, std::string>)>;

    /// 订阅事件
    /// - `sessionId` 非空时只看该会话; `types` 非空时只转发这些事件名
    /// - `return` 订阅编号 (0 = 失败)
    size_t subscribe(
        std::string           sessionId,
        std::set<std::string> types,
        std::shared_ptr<Queue> queue
    );

    /// 取消订阅
    void unsubscribe(size_t id);

    /// 是否有订阅者
    bool hasSubscriber() const noexcept {
        return subscriberCount_.load(std::memory_order_relaxed) > 0;
    }

    /// 把一条事件推给订阅者 (`session` 空 = 不按会话过滤)
    void publish(std::string_view event, std::string data, std::string_view session);

    /// 处理一次事件流请求 (GET `/cli/stream`, SSE)
    /// - 凭据从查询串或请求头取, 必须有效
    asio::awaitable<void> serve(
        utilxx::HttpServer::Request&                   req,
        std::shared_ptr<utilxx::HttpServer::SseWriter> writer,
        ControlAuth&                                   auth,
        std::string                                    runtimeId
    );

private:

    struct Subscriber {
        std::string            session;
        std::set<std::string>  types;
        std::shared_ptr<Queue> queue;
    };

    std::map<size_t, Subscriber> subscribers_;
    mutable std::mutex           mutex_;
    std::atomic<size_t>          subscriberCount_{0};
    size_t                       nextId_ = 1;
};

} // namespace control
} // namespace agentxx
