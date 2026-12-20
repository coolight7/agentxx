#include "agentxx/nodes/agentcall.h"

#include "agentxx/agent/context.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/middlewares/middleware.h"
#include "utilxx_base/json.h"

namespace agentxx {
namespace nodes {

AgentStartCallWrapNode::AgentStartCallWrapNode(
    std::string_view                            name,
    std::weak_ptr<agentxx::agent::AgentContext> in_agentContext
) :
    WrapHandleBaseNode<agentxx::nodes::WrapBaseNodeInterface>(name, in_agentContext) {}

asio::awaitable<void> AgentStartCallWrapNode::onNodeStart(neograph::graph::NodeInput& in) {
    {
        // 创建单次执行的临时数据
        auto ptr = agentContext.lock();
        if (ptr) {
            if (ptr->middlewareHandleContext) {
                ptr->middlewareHandleContext->clearSessionGraphData(in.ctx.thread_id);
            }
            if (ptr->bus) {
                utilxx_base::Json j;
                j["sessionId"] = in.ctx.thread_id;
                co_await ptr->bus->publish(
                    agentxx::events::Topic::AgentRoundStart,
                    j.dump()
                );
            }
        }
    }
    co_return;
}

asio::awaitable<void> AgentStartCallWrapNode::onNodeEnd(
    const neograph::graph::NodeInput& in,
    neograph::graph::NodeOutput&      result
) {
    co_return;
}

asio::awaitable<void> AgentStartCallWrapNode::onHandleStart(
    agentxx::middleware::BaseMiddlewareHandleInterface& item,
    neograph::graph::NodeInput&                         in
) {
    co_await item.onAgentcallStartFunc(in);
}

asio::awaitable<void> AgentStartCallWrapNode::onHandleEnd(
    agentxx::middleware::BaseMiddlewareHandleInterface& item,
    const neograph::graph::NodeInput&                   in,
    neograph::graph::NodeOutput&                        result
) {
    co_return;
}

AgentEndCallWrapNode::AgentEndCallWrapNode(
    std::string_view                            name,
    std::weak_ptr<agentxx::agent::AgentContext> in_agentContext
) :
    WrapHandleBaseNode<agentxx::nodes::WrapBaseNodeInterface>(name, in_agentContext) {}

asio::awaitable<void> AgentEndCallWrapNode::onNodeStart(neograph::graph::NodeInput& in) {
    co_return;
}

asio::awaitable<void> AgentEndCallWrapNode::onNodeEnd(
    const neograph::graph::NodeInput& in,
    neograph::graph::NodeOutput&      result
) {
    co_return;
}

asio::awaitable<void> AgentEndCallWrapNode::onHandleStart(
    agentxx::middleware::BaseMiddlewareHandleInterface& item,
    neograph::graph::NodeInput&                         in
) {
    co_return;
}

asio::awaitable<void> AgentEndCallWrapNode::onHandleEnd(
    agentxx::middleware::BaseMiddlewareHandleInterface& item,
    const neograph::graph::NodeInput&                   in,
    neograph::graph::NodeOutput&                        result
) {
    co_await item.onAgentcallEndFunc(in, result);
}

void AgentEndCallWrapNode::onHandleEndError(
    bool /*errorRethrow*/,
    bool /*isCurrentError*/,
    std::string_view /*exceptionStr*/,
    agentxx::middleware::BaseMiddlewareHandleInterface& /*item*/,
    const neograph::graph::NodeInput& /*in*/,
    neograph::graph::NodeOutput& /*result*/
) noexcept {}

} // namespace nodes
} // namespace agentxx
