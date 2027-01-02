#pragma once

#include "agentxx/agent/config.h"
#include "utilxx_base/json.h"
#include <optional>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {

/// 把插件挂载策略文本 (`none` / `all` / `listed` / `list`) 转成枚举 (忽略大小写)
/// - 无法识别返回空
std::optional<PluginMountPolicy> pluginMountPolicyFromText(std::string_view text);

/// 解析 JSON 形态的插件挂载声明 (与 yaml `plugin.mount` 同义)
/// - `{"mode":"none|all|listed","list":[...],"exclude":[...],"args":{...}}`
/// - `strict = true`: `mode` 非法、`listed` 没有 `list`、`args` 不是对象时返回 false
///   并填 `error`
/// - `strict = false`: 宽松规则 (无法识别的模式按 none, 其余字段能读就读)
bool applyPluginMountJson(
    AgentConfig&             cfg,
    const utilxx_base::Json& mount,
    bool                     strict = true,
    std::string*             error  = nullptr
);

/// MCP 命名空间统一写成 `agentxx.<名字>`
/// - 已经带 `agentxx.` 前缀的原样返回, 其余补上前缀 (`my_mcp` → `agentxx.my_mcp`)
/// - 名字为空、`agentxx.` 后面没有名字, 或落在框架保留段 `agentxx.protect.*` 里时
///   返回空串, 原因写进 `err`
std::string normalizeMcpNamespace(std::string_view raw, std::string* err = nullptr);

/// 解析 MCP 服务器字符串条目: `namespace=url` 或纯 url (命名空间由 url 推导)
/// - 成功返回 true, 结果写入 `ns` (已规范化) 与 `server.url`; 非法条目返回 false
bool parseMcpServerEntry(std::string_view raw, std::string& ns, McpServerConfig& server);

} // namespace agent
} // namespace agentxx
