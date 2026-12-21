#include "agentxx-client/util/util.h"

#include "agentxx/agent/config.h"
#include "utilxx_base/string_util.h"

namespace agentxx::client {

std::shared_ptr<agentxx::agent::AgentConfig> buildDefaultConfig() {
    auto config = std::make_shared<agentxx::agent::AgentConfig>();
    // 会话 SQLite 持久化: 消息上下文/展示历史/share store 写入数据库
    // {dataDir}/sqlite/sessions/{sessionId}/, 重启后恢复会话
    // (dataDir 默认 ~/.agentxx/, 可经 yaml data_dir 重定向)
    config->enableSessionStore = true;

    return config;
}

} // namespace agentxx::client
