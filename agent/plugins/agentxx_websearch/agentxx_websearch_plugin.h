/// agentxx_websearch 插件 —— 共享头
///
/// 搜索配置全部来自插件自己的 `args` (yaml `plugin.list[].args`), 主程序不再代为保存:
/// ```yaml
/// plugin:
///   list:
///     - path: builtin://agentxx_websearch
///       args:
///         api_url: "https://duckduckgo.com/html/?q={}"   # 传统搜索接口, `{}` 处填关键词
///         convert_html2markdown: true                    # 接口返回 HTML 时转 Markdown
///         model:                                         # 配置了就用模型搜索代替 api_url
///           base_url: https://api.example.com/v1
///           api_key: ${WEBSEARCH_API_KEY}
///           model_name: speaker-1
///           read_chunk_timeout: 100
/// ```
/// - `api_url` 与 `model` 都为空时不注册搜索工具 (只留 `agentxx_web_fetch`)
#pragma once

#include "agentxx/plugin/api/plugin_api.h"
#include "agentxx/plugin/api/plugin_guard.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "utilxx_base/json.h"
#include <fmt/format.h>
#include <memory>
#include <string>

namespace agentxx_websearch_plugin {

/// 公共助手统一由插件 SDK 提供 (实现见 plugin_kit.h)
using agentxx::plugin::ctxGuardLogger;
using agentxx::plugin::pluginLog;
using agentxx::plugin::pluginStrdup;

} // namespace agentxx_websearch_plugin
