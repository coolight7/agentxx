#pragma once

#include "agentxx-client/config_loader.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/config.h"
#include <memory>
#include <string>
#include <vector>

namespace agentxx {

namespace agent {
class AgentHost;
} // namespace agent

namespace client {

/// 生成尽量唯一的会话 sessionId:
/// 高精度时间戳 + 进程 PID + 随机数 + 自增序号 (见
/// [mode_runners.cpp](/agent/client/src/mode_runners.cpp) 实现注释)
std::string generateUniqueSessionId();

/// client 侧插件配置列表 (yaml `plugins` 段; sides 过滤在 ClientPluginManager
/// 内完成; 传入空列表 = 不加载 client 插件)
using ClientPluginConfigs = std::vector<agent::PluginConfig>;

/// 本地直连 (同一进程内 client + agent)
/// - `host`: 进程的 agent 节点容器 (控制面与端点都挂在它上面; 由调用方先建好)
void runLocalStdioUnified(
    std::shared_ptr<agent::CodeAgent>  agent,
    std::shared_ptr<agent::AgentHost>  host,
    ClientPluginConfigs                plugins = {}
);

void runLocalTuiUnified(
    std::shared_ptr<agent::CodeAgent>  agent,
    std::shared_ptr<agent::AgentHost>  host,
    ClientPluginConfigs                plugins = {}
);

void runRemoteStdio(
    std::string_view    url,
    std::string_view    token,
    std::string_view    model,
    ClientPluginConfigs plugins       = {},
    size_t              workerThreads = 0,
    std::string         dataDir       = {},
    std::string         language      = {}
);

void runRemoteTui(
    std::string_view    url,
    std::string_view    token,
    std::string_view    model,
    ClientPluginConfigs plugins       = {},
    size_t              workerThreads = 0,
    std::string         dataDir       = {}
);

} // namespace client
} // namespace agentxx
