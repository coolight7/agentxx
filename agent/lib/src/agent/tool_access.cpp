/// 动态工具表的两项访问 (节点用): 工具注册表留在插件模块, 节点只经这个小入口调用
#include "agentxx/agent/tool_access.h"

#include "agentxx/agent/context.h"
#include "agentxx/plugin/tool_registry.h"

namespace agentxx {
namespace agent {

void appendDynamicToolDefinitions(const AgentContext& ctx, std::vector<neograph::ChatTool>& defs) {
    if (!ctx.toolRegistry) {
        return;
    }
    ctx.toolRegistry->appendDefinitions(defs);
}

std::shared_ptr<tools::XXToolBase> findDynamicTool(const AgentContext& ctx, std::string_view name) {
    if (!ctx.toolRegistry) {
        return nullptr;
    }
    return ctx.toolRegistry->find(name);
}

} // namespace agent
} // namespace agentxx
