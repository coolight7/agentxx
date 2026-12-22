#pragma once

#include <memory>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {
class AgentContext;
} // namespace agent
} // namespace agentxx

namespace agentxx {
namespace events {

/// EventBridge 的总线事件发布器: 把 token / 错误发布成强类型总线事件
/// - 字段 (agentName / sessionId / ctx) 在构造时固定
/// - 无订阅者时跳过 (避免每个 token 创建一次无处理者的协程)
/// - 发布协程经创建者的 taskScope 登记 (关闭阶段统一取消并等待结束)
class EventBridgePublisher {
public:
    EventBridgePublisher(
        std::string                                  agentName,
        std::string                                  sessionId,
        std::weak_ptr<agentxx::agent::AgentContext>  ctx
    );

    /// 发布 LLM_TOKEN -> EventModelToken
    void publishModelToken(const std::string& token, std::string_view kind) const;

    /// 发布 ERROR -> EventError
    void publishError(std::string message, std::string where) const;

private:
    std::string                                  agentName_;
    std::string                                  sessionId_;
    std::weak_ptr<agentxx::agent::AgentContext>  ctx_;
};

} // namespace events
} // namespace agentxx
