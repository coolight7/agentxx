#pragma once

/// 插件命令接口表 (`agentxx.agent.control`) 的端口实现
///
/// 控制面创建时造一份端口装到插件管理器上 (`PluginManager::setCommandPort`),
/// 停止/析构时摘掉。端口实现按调用时的 agent 上下文取控制面, 与插件模块
/// 不直接 include 控制面头文件的分工对应。
#include "agentxx/plugin/plugin_command_port.h"
#include <memory>

namespace agentxx {
namespace control {

/// 创建插件命令端口 (无状态; 装到插件管理器)
std::shared_ptr<plugin::PluginCommandPort> createPluginControlPort();

} // namespace control
} // namespace agentxx
