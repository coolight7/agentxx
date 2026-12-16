/// 插件清单的端声明 (plugin.yaml 的 `sides` 列表)
///
/// 插件在自己的清单里把支持的端逐个列出 (必须是列表):
/// - `[agent]`: 只有 agent 侧入口 (`agentxx_agent_plugin_*`), 只在 agent 侧加载
/// - `[client]`: 只有 client 侧入口 (`agentxx_client_plugin_*`), 只在 client 侧加载
/// - `[agent, client]`: 两端入口都有, 同一份动态库同时服务两端 (双端插件)
/// - 清单不写 `sides` (或列表里没有能认出的取值): 未声明, 加载时按导出的入口符号判断
///
/// 与配置 `plugin.list[].sides` 的分工: 清单说插件自己能服务哪一端, 配置说这一端
/// 要不要加载它; 两个条件都满足才加载。
#ifndef AGENTXX_PLUGIN_PLUGIN_SIDES_H
#define AGENTXX_PLUGIN_PLUGIN_SIDES_H

#include "pluginxx/host/manifest.h"

#include <string_view>

namespace agentxx {
namespace plugin {

/// 端声明的解释结果
struct PluginDeclaredSides {
    bool declared = false; ///< 清单写了可识别的 sides
    bool agent    = false; ///< 允许在 agent 侧加载
    bool client   = false; ///< 允许在 client 侧加载
};

/// 解释清单的 `sides` 列表
/// - 名字不区分大小写, 只认 `agent` 与 `client`; 不认识的取值记一条警告并忽略
/// - 一项都没认出来 (或列表为空) 时按未声明处理
///
/// - `args`:
///     - [sides] 清单解析出的 `sides` 原文
///     - [hint] 日志里指认插件用的名字 (目录或插件名)
///
/// - `return` 解释结果; `declared` 为真时 `agent` / `client` 至少一个为真
PluginDeclaredSides parsePluginDeclaredSides(
    const pluginxx::PluginManifestSides& sides,
    std::string_view                     hint
);

} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_PLUGIN_SIDES_H */
