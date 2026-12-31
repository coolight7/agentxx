#pragma once

#include <cstdint>
#include <string_view>

namespace agentxx {
namespace base {

/// 会话种类
/// - `Agent`: 根会话 (主会话 / 插件根会话 / 代码建的根会话)
/// - `Subagent`: 派生会话 (agentxx_agent_run 建的会话与代码 / 插件建的派生会话)
/// - 取值文本与列表索引 (SessionListDb) 和会话库 meta `session_kind` 一致
enum class SessionKind : uint8_t { Agent = 0, Subagent = 1 };

/// 会话种类文本 (`agent` / `subagent`)
inline std::string_view sessionKindText(SessionKind kind) noexcept {
    return kind == SessionKind::Subagent ? std::string_view{"subagent"}
                                         : std::string_view{"agent"};
}

/// 文本 -> 会话种类; 认不出返回 false
inline bool parseSessionKind(std::string_view text, SessionKind* out) noexcept {
    if (out == nullptr) {
        return false;
    }
    if (text == "agent") {
        *out = SessionKind::Agent;
        return true;
    }
    if (text == "subagent") {
        *out = SessionKind::Subagent;
        return true;
    }
    return false;
}

} // namespace base

namespace agent {

using base::SessionKind;
using base::sessionKindText;
using base::parseSessionKind;

} // namespace agent
} // namespace agentxx
