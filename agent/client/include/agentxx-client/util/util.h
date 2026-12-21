#pragma once
#include "agentxx/agent/config.h"
#include <memory>
#include <string>

namespace agentxx::client {

// ======================== 共享配置构建 ========================
std::shared_ptr<agentxx::agent::AgentConfig> buildDefaultConfig();

} // namespace agentxx::client
