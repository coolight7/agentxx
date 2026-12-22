/// 命令实现共用的定位逻辑: 根与会话的默认值、按命令地址取到会话运行时
#include "command_handlers.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/control/identity.h"
#include "utilxx_base/log.h"

namespace agentxx {
namespace control {

ControlCommands::ControlCommands(ControlPlane& plane) : plane_(plane) {}

std::shared_ptr<agent::HostEndpoint> ControlCommands::hostEndpoint() const {
    auto host = plane_.host();
    return host ? host->endpoint() : nullptr;
}

std::string ControlCommands::effectiveAgentId(const CommandCall& call) const {
    if (!call.agentId.empty()) {
        return call.agentId;
    }
    // 默认根: host 端点里 primary 的那一个; 还没挂根时用内置根 id `root`
    if (auto endpoint = hostEndpoint()) {
        for (const auto& info : endpoint->agentInfos()) {
            if (info.primary && !info.agentId.empty()) {
                return info.agentId;
            }
        }
    }
    return "root";
}

std::string ControlCommands::effectiveSessionId(const CommandCall& call) const {
    if (!call.sessionId.empty()) {
        return call.sessionId;
    }
    return plane_.defaultSessionId();
}

std::shared_ptr<agent::AgentEndpoint>
    ControlCommands::resolveAgentEndpoint(const CommandCall& call) const {
    auto endpoint = hostEndpoint();
    if (!endpoint) {
        return nullptr;
    }
    return endpoint->findAgentEndpoint(effectiveAgentId(call));
}

std::optional<ControlCommands::SessionTarget>
    ControlCommands::resolveSessionIfAny(const CommandCall& call) const {
    auto ep = resolveAgentEndpoint(call);
    if (!ep) {
        return std::nullopt;
    }
    const auto sessionId = effectiveSessionId(call);
    if (sessionId.empty()) {
        return SessionTarget{effectiveAgentId(call), {}, std::move(ep), nullptr};
    }
    auto session = ep->getOrCreateSession(sessionId);
    if (!session) {
        return std::nullopt;
    }
    return SessionTarget{effectiveAgentId(call), sessionId, std::move(ep), std::move(session)};
}

std::optional<ControlCommands::SessionTarget>
    ControlCommands::resolveSession(const CommandCall& call) const {
    auto target = resolveSessionIfAny(call);
    if (!target || target->session == nullptr) {
        return std::nullopt;
    }
    return target;
}

std::optional<ControlCommands::SessionTarget>
    ControlCommands::resolveOrCreateSession(const CommandCall& call) const {
    if (effectiveSessionId(call).empty()) {
        // 还没有选中的会话 (刚启动的 `server` 就是这样): 第一次发输入时建一个,
        // 与 `session.new` 同一套规则 —— 只生成 id, 第一次输入才写会话库
        const auto sessionId = "sess-" + generateHexToken(8);
        plane_.setDefaultSessionId(sessionId);
        XX_LOGI("[control] no session selected yet; using new session {}", sessionId);
    }
    return resolveSession(call);
}

} // namespace control
} // namespace agentxx
