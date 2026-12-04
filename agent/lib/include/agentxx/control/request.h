/// 请求体归一: 三种写法都变成一次命令调用
///
/// HTTP `/cli`、插件接口 `agentxx.agent.control` 的 `call_command`、以及后续新增的出口
/// 共用这一份解析, 避免各自实现一遍 `--cmd` / `--args` 的解析规则。
/// MCP 的 `tools/call` 直接给命令名与参数, 不需要这一步。
#pragma once

#include "utilxx_base/json.h"
#include <string>

namespace agentxx {
namespace control {

/// 一次调用的归一化结果
struct NormalizedRequest {
    std::string       cmd;
    utilxx_base::Json args = utilxx_base::Json::object();
    std::string       sessionId;
    /// 链接里写了 `wait=true`; 请求体的 `wait` 覆盖链接里的值
    bool wait = false;
    /// 由 `uri` 形态而来: 只允许 `remote_safe` 命令
    bool deeplink = false;
    /// 非空表示请求不合法, 调用方按 `invalid_args` 回复
    std::string errorCode;
    std::string errorMessage;
};

/// 三种写法 (按顺序匹配):
/// 1. `{"cmd":"<命令名>","args":{...},"sessionId":"...","wait":true}`
/// 2. `{"argv":["--cmd","<命令名>","--args","{...}","--session","..."]}`
/// 3. `{"uri":"agentxx://..."}`
///
/// 三种都带 `sessionId` 时以各自形态解析出的为准; `uri` 形态另外置 `deeplink`。
NormalizedRequest normalizeCommandRequest(const utilxx_base::Json& wrapper);

} // namespace control
} // namespace agentxx
