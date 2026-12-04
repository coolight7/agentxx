#include "agentxx/control/request.h"

#include "agentxx/control/command.h"
#include "agentxx/control/deeplink.h"
#include "agentxx/control/json_util.h"
#include <vector>

namespace agentxx {
namespace control {

namespace {

/// argv 形态: 只认 `--cmd` / `--args` / `--session`
bool applyArgv(const utilxx_base::Json& wrapper, NormalizedRequest& out) {
    auto it = wrapper.find("argv");
    if (it == wrapper.end()) {
        return false;
    }
    if (!it->is_array()) {
        out.errorCode    = CommandError::InvalidArgs;
        out.errorMessage = "参数 argv 需要是字符串数组";
        return true;
    }
    std::vector<std::string> items;
    for (const auto& item : *it) {
        if (item.is_string()) {
            items.push_back(item.get<std::string>());
        }
    }
    for (size_t i = 0; i + 1 < items.size(); ++i) {
        if (items[i] == "--cmd") {
            out.cmd = items[i + 1];
        } else if (items[i] == "--args") {
            auto parsed = parseJsonSafe(items[i + 1]);
            if (parsed.is_object()) {
                out.args = std::move(parsed);
            }
        } else if (items[i] == "--session") {
            out.sessionId = items[i + 1];
        }
    }
    return true;
}

/// 链接形态: 解析链接, 并把 `wait` 传给 `input.send`
bool applyUri(const utilxx_base::Json& wrapper, NormalizedRequest& out) {
    auto it = wrapper.find("uri");
    if (it == wrapper.end()) {
        return false;
    }
    if (!it->is_string()) {
        out.errorCode    = CommandError::InvalidArgs;
        out.errorMessage = "参数 uri 需要是字符串";
        return true;
    }
    std::string linkError;
    auto        link = deeplink::parse(it->get<std::string>(), linkError);
    if (!link.has_value()) {
        out.errorCode    = CommandError::InvalidArgs;
        out.errorMessage = linkError;
        return true;
    }
    if (link->cmd.empty()) {
        out.errorCode    = CommandError::InvalidArgs;
        out.errorMessage = "链接里没有可执行的命令";
        return true;
    }
    out.cmd      = link->cmd;
    out.args     = link->args;
    out.deeplink = true;
    if (!link->sessionId.empty()) {
        out.sessionId = link->sessionId;
    }
    // 链接默认不等结果 (系统打开链接时没有窗口); 请求体里的 wait 覆盖链接里的值
    out.wait = link->wait;
    if (auto it = wrapper.find("wait"); it != wrapper.end() && it->is_boolean()) {
        out.wait = it->get<bool>();
    }
    if (out.cmd == "input.send") {
        out.args["wait"] = out.wait;
    }
    return true;
}

} // namespace

NormalizedRequest normalizeCommandRequest(const utilxx_base::Json& wrapper) {
    NormalizedRequest out;
    if (!wrapper.is_object()) {
        out.errorCode    = CommandError::InvalidArgs;
        out.errorMessage = "请求体需要 JSON 对象";
        return out;
    }
    if (auto it = wrapper.find("sessionId"); it != wrapper.end() && it->is_string()) {
        out.sessionId = it->get<std::string>();
    }

    if (wrapper.find("cmd") != wrapper.end()) {
        auto it = wrapper.find("cmd");
        if (!it->is_string()) {
            out.errorCode    = CommandError::InvalidArgs;
            out.errorMessage = "参数 cmd 需要是字符串";
            return out;
        }
        out.cmd = it->get<std::string>();
        if (auto args = wrapper.find("args"); args != wrapper.end()) {
            if (!args->is_object()) {
                out.errorCode    = CommandError::InvalidArgs;
                out.errorMessage = "参数 args 需要是对象";
                return out;
            }
            out.args = *args;
        }
        return out;
    }
    if (applyArgv(wrapper, out)) {
        return out;
    }
    if (applyUri(wrapper, out)) {
        return out;
    }
    out.errorCode    = CommandError::InvalidArgs;
    out.errorMessage = "请求体需要 cmd、argv 或 uri 之一";
    return out;
}

} // namespace control
} // namespace agentxx
