/// 内置命令共用的小工具: 参数读取与失败结果转换
#pragma once

#include "agentxx/agent/io/service_result.h"
#include "agentxx/agent/io/wire_messages.h"
#include "agentxx/control/command.h"
#include "utilxx_base/json.h"
#include <string>
#include <string_view>

namespace agentxx {
namespace control {
namespace detail {

/// 命令里的可选字符串参数
inline std::string argString(const utilxx_base::Json& args, std::string_view key) {
    auto it = args.is_object() ? args.find(std::string{key}) : args.end();
    if (it == args.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

/// 命令里的可选整数参数 (整数类型, 不接受浮点数)
inline int64_t argInt(const utilxx_base::Json& args, std::string_view key, int64_t fallback = 0) {
    auto it = args.is_object() ? args.find(std::string{key}) : args.end();
    if (it == args.end() || !it->is_number_integer()) {
        return fallback;
    }
    return it->get<int64_t>();
}

/// 命令里的可选布尔参数
inline bool argBool(const utilxx_base::Json& args, std::string_view key, bool fallback = false) {
    auto it = args.is_object() ? args.find(std::string{key}) : args.end();
    if (it == args.end() || !it->is_boolean()) {
        return fallback;
    }
    return it->get<bool>();
}

/// 服务结果里的失败原因 -> 命令错误码 (与 Wire 应答的失败分类一致)
inline std::string commandErrorOf(std::string_view reason) {
    if (reason == agent::WireReplyReason::InvalidArgs) {
        return std::string{CommandError::InvalidArgs};
    }
    if (reason == agent::WireReplyReason::AgentNotFound) {
        return std::string{CommandError::SessionNotFound};
    }
    if (reason == agent::WireReplyReason::Unsupported) {
        return std::string{CommandError::Unsupported};
    }
    if (reason == agent::WireReplyReason::InvalidState) {
        return std::string{CommandError::NotReady};
    }
    return std::string{CommandError::Internal};
}

/// 把直接服务调用的失败结果变成命令失败
inline CommandOutcome failureOf(const agent::ServiceResult& result, std::string_view fallback) {
    std::string text = !result.error.empty()
                           ? result.error
                           : (!result.reason.empty() ? result.reason : std::string{fallback});
    return CommandOutcome::failure(commandErrorOf(result.reason), std::move(text));
}

} // namespace detail
} // namespace control
} // namespace agentxx
