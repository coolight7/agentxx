#include "agentxx/agent/stream/event_bridge_publisher.h"
#include "agentxx/agent/context.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/util/task_scope.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include <utility>

namespace agentxx {
namespace events {

EventBridgePublisher::EventBridgePublisher(
    std::string                                 agentName,
    std::string                                 sessionId,
    std::weak_ptr<agentxx::agent::AgentContext> ctx
) :
    agentName_(std::move(agentName)),
    sessionId_(std::move(sessionId)),
    ctx_(std::move(ctx)) {}

void EventBridgePublisher::publishModelToken(const std::string& token, std::string_view kind) const {
    auto ctxPtr = ctx_.lock();
    if (!ctxPtr || !ctxPtr->bus) {
        return; // 无 bus, 跳过
    }
    auto  busPtr = ctxPtr->bus;
    auto& bus    = *busPtr;
    // 无订阅者时跳过: 避免每个 token 创建一次无处理者的协程
    // (ModelToken topic 当前无生产订阅者, 该检查使热路径零开销)
    if (false
        == bus.hasListeners<agentxx::events::EventModelToken>(agentxx::events::Topic::ModelToken)) {
        return;
    }
    auto task = [busPtr,
                 agentName = agentName_,
                 sessionId = sessionId_,
                 token, // 捕获副本, 协程生命周期独立于调用方
                 kind = std::string{kind}]() -> asio::awaitable<void> {
        co_await busPtr->publish<agentxx::events::EventModelToken>(
            agentxx::events::Topic::ModelToken,
            agentxx::events::EventModelToken{
                .agentName = agentName,
                .sessionId = sessionId,
                .token     = token,
                .kind      = kind,
            }
        );
    };
    // 后台任务登记: 有登记表时由它统一在关闭阶段取消并等待结束
    if (ctxPtr->taskScope) {
        ctxPtr->taskScope->spawn("event-publish", std::move(task));
        return;
    }
    asio::co_spawn(bus.executor(), std::move(task), asio::detached);
}

void EventBridgePublisher::publishError(std::string message, std::string where) const {
    auto ctxPtr = ctx_.lock();
    if (!ctxPtr || !ctxPtr->bus) {
        return; // 无 bus, 跳过
    }
    auto  busPtr = ctxPtr->bus;
    auto& bus    = *busPtr;
    // 无订阅者时跳过 (与 ModelToken 一致, 避免无效协程创建)
    if (false == bus.hasListeners<agentxx::events::EventError>(agentxx::events::Topic::Error)) {
        return;
    }
    auto task = [busPtr,
                 agentName = agentName_,
                 sessionId = sessionId_,
                 message   = std::move(message),
                 where     = std::move(where)]() -> asio::awaitable<void> {
        co_await busPtr->publish<agentxx::events::EventError>(
            agentxx::events::Topic::Error,
            agentxx::events::EventError{
                .agentName = agentName,
                .sessionId = sessionId,
                .message   = message,
                .where     = where,
            }
        );
    };
    if (ctxPtr->taskScope) {
        ctxPtr->taskScope->spawn("event-publish", std::move(task));
        return;
    }
    asio::co_spawn(bus.executor(), std::move(task), asio::detached);
}

} // namespace events
} // namespace agentxx
