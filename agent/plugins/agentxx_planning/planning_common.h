/// agentxx_planning —— 双端共用的常量与规划持久化接口
///
/// - 规划内容持久化到 `<插件数据目录>/plans/{thread_id 清洗后}.json`, 供 read 模式跨轮次读取;
/// - 保存成功后发布频道 `plugin.agentxx_planning.planning` (载荷为完整规划 JSON), client 侧
///   插件订阅该频道并渲染 Info 栏段落;
/// - 订阅主程序约定事件 `agentxx.agent.host.client_attached`, 客户端接入/重连时重发当前会话
///   已保存规划 (状态快照自愈, 见 plugins.md 7.3.1)。
#pragma once

#include "agentxx_planning_plugin.h"
#include <string>
#include <string_view>

namespace agentxx_planning_plugin {

/// 工具名 (= 插件名): agent 侧工具注册与 client 侧工具行登记共用
inline constexpr std::string_view kNamePlanning = "agentxx_planning";

/// 保存规划 JSON 到 `<插件数据目录>/plans/` (返回 false = 目录不可用/写失败)
bool savePlanningFile(const PluginCtx& ctx, const std::string& tid, const std::string& planJson);

/// 读取已保存规划 JSON (不存在/读失败返回空串)
std::string loadPlanningFile(const PluginCtx& ctx, const std::string& tid);

/// 发布规划频道 `plugin.agentxx_planning.planning` (载荷为完整规划 JSON)
void publishPlanningEvent(PluginCtx& ctx, const std::string& planJson);

} // namespace agentxx_planning_plugin
