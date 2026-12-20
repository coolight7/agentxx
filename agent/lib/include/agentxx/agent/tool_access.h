#pragma once

#include <memory>
#include <neograph/tool.h>
#include <string_view>
#include <vector>

namespace agentxx {
namespace tools {
class XXToolBase;
} // namespace tools
namespace agent {

class AgentContext;

/// 把动态注册的工具 (插件 / 动态注册) 的定义追加到 [defs] (模型请求里的工具清单)
/// - 工具表在 AgentContext::toolRegistry; 节点只调这个入口, 不直接包含插件工具注册表的头
void appendDynamicToolDefinitions(const AgentContext& ctx, std::vector<neograph::ChatTool>& defs);

/// 在动态工具表里按名字找工具 (未命中返回空)
/// - 返回 shared_ptr: 调用期间保活, 插件卸载会等它归零再释放代码
std::shared_ptr<tools::XXToolBase> findDynamicTool(const AgentContext& ctx, std::string_view name);

} // namespace agent
} // namespace agentxx
