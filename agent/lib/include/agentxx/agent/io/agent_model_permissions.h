#pragma once

#include "agentxx/agent/io/service_result.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/base/access_policy.h"
#include <cstddef>
#include <memory>
#include <optional>
#include <string>

namespace agentxx {

namespace events {
class EventBus;
}

namespace middleware {
class PermissionMiddlewareHandle;
}

namespace agent {

class AgentEndpoint;
class AgentIOTransportBase;
class ModelConfig;

/// 一个根的模型配置与权限状态
///
/// - 模型清单快照、模型增删 (写配置文件并更新运行中的注册表)、当前模型查询
/// - 权限中间件查询、最终授权状态快照与切换、权限变更事件的订阅与退订
/// - 推送经 [AgentEndpoint] 的连接表发出 (发全员或只发一条连接)
class AgentModelPermissions {
public:

    explicit AgentModelPermissions(AgentEndpoint& owner) : owner_(owner) {}

    /// 本根是否加载了权限中间件
    bool hasPermissionMiddleware() const;

    /// 权限状态快照
    WirePermissionState permissionStateSnapshot() const;

    /// 设置授权策略; 没有权限中间件时失败
    /// - `sessionId` 为空: 改根默认; 非空: 改该会话的覆盖 (`accessPolicy` 为空或
    ///   `inherit` 时清掉覆盖)
    ServiceResult setAccessPolicy(const std::string& accessPolicy, const std::string& sessionId);

    /// 会话自己的授权策略覆盖 (没有覆盖或没有权限中间件时返回 nullopt)
    std::optional<agentxx::base::AccessPolicy>
        sessionAccessPolicy(const std::string& sessionId) const;

    /// 会话的有效授权策略 (没有权限中间件时按 `ask` 回)
    agentxx::base::AccessPolicy effectiveAccessPolicy(const std::string& sessionId) const;

    /// 模型清单快照
    WireModelList modelListSnapshot() const;

    /// 会话当前模型名 (没有根或会话时为空)
    std::string currentModelOf(const std::string& sessionId) const;

    /// 模型清单快照 (transport 为空 = 广播给所有连接)
    void sendModelList(const std::shared_ptr<AgentIOTransportBase>& transport = nullptr);

    /// 一条连接关注了本根的一个会话: 补发 agent 级状态 (model_list / permission_state)
    void sendAgentState(const std::shared_ptr<AgentIOTransportBase>& transport);

    /// 新增模型配置: 校验、写入模型配置文件并注册; `sessionId` 非空时同时切到新模型
    ServiceResult addModel(const ModelConfig& mc, const std::string& sessionId);

    /// 删除模型配置: 写配置文件并注销; 正在使用的模型不允许删除
    ServiceResult removeModel(const std::string& name, const std::string& sessionId);

    /// 订阅权限变更事件 (受保护回调投递到端点 io 线程后广播新状态)
    void subscribePermissionEvents(
        const std::shared_ptr<AgentEndpoint>&  self,
        const std::shared_ptr<events::EventBus>& bus
    );

    /// 退订权限变更事件
    void unsubscribePermissionEvents(const std::shared_ptr<events::EventBus>& bus);

    /// 广播当前权限状态 (订阅回调在端点 io 线程上调用)
    void publishPermissionState(const std::string& accessPolicy);

private:

    middleware::PermissionMiddlewareHandle* permissionMiddleware() const;

    AgentEndpoint& owner_;
    size_t         fullAuthSubId_ = 0;
};

} // namespace agent
} // namespace agentxx
