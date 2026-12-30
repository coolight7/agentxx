#include "agentxx/middlewares/subagent_manager.h"

#include "agentxx/event/event_bus.h"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <memory>
#include <string>
#include <utility>

namespace agentxx {
namespace middleware {

SubagentManagerMiddlewareHandle::SubagentManagerMiddlewareHandle(
    std::weak_ptr<agentxx::agent::AgentContext> in_agentContext
) :
    BaseMiddlewareHandle<_SubagentManagerMiddlewareState>("subagent_manager", in_agentContext) {
    auto agentCtx = agentContext.lock();
    // 先创建实际 subagent 管理工具 (单实例; 事件总线服务与 toolcall 执行共用),
    // 再 applyConfig: applyConfig 按配置决定是否把 agent 会话工具注入 toolcalls,
    // 依赖 tool 已存在
    tool = std::make_shared<agentxx::tools::SubAgentManagerTool>("subagent_manager", agentContext);
    applyConfig(agentCtx->agentConfig);
    registerOnBus(agentCtx->bus);
}

SubagentManagerMiddlewareHandle::~SubagentManagerMiddlewareHandle() {
    unregisterFromBus();
}

void SubagentManagerMiddlewareHandle::applyConfig(
    const std::shared_ptr<agentxx::agent::AgentConfig>& config
) {
    if (!config || !tool) {
        return;
    }
    // 重复调用幂等: 先清空已注入项再按配置决定
    toolcalls.clear();
    if (config->enableSubagent) {
        // 启用: 注入 agent 会话三工具 (run / cancel / query), 模型可驱动 agent 会话
        toolcalls.push_back(std::make_unique<agentxx::tools::AgentRunTool>(
            "agent_run",
            agentContext
        ));
        toolcalls.push_back(std::make_unique<agentxx::tools::AgentCancelTool>(
            "agent_cancel",
            agentContext
        ));
        toolcalls.push_back(std::make_unique<agentxx::tools::AgentQueryTool>(
            "agent_query",
            agentContext
        ));
        XX_LOGD(
            "subagent manager: tools `agentxx_agent_run` / `agentxx_agent_cancel` / "
            "`agentxx_agent_query` injected (enableSubagent=true)"
        );
    }
}

void SubagentManagerMiddlewareHandle::registerOnBus(
    const std::shared_ptr<agentxx::events::EventBus>& bus
) {
    if (!bus) {
        return;
    }
    unregisterFromBus();
    registeredBus_ = bus;
    // 事件总线服务始终注册 (与 tool 是否注入无关):
    // summarization 压缩等非 toolcall 路径经 service.subagent.execute 委派
    if (tool) {
        tool->registerOnBus(bus);
    }
}

void SubagentManagerMiddlewareHandle::unregisterFromBus() {
    if (auto bus = registeredBus_.lock()) {
        if (tool) {
            tool->unregisterFromBus();
        }
    }
    registeredBus_.reset();
}

} // namespace middleware
} // namespace agentxx
