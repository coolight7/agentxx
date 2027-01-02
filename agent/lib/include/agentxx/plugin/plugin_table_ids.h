/// 主程序给插件框架通用表分发用的 IID 集合
///
/// 插件框架的 `queryGenericPluginInterface<InstanceT, ManagerT, TableIds>` 与
/// `PluginInterfaceCore::query<TableIds>` 按这里给出的字符串比较; 框架自己不再写死
/// 任何表 IID。agent 侧与 client 侧的管理器共用这一份 (两端通用表的 IID 相同)。
#ifndef AGENTXX_PLUGIN_PLUGIN_TABLE_IDS_H
#define AGENTXX_PLUGIN_PLUGIN_TABLE_IDS_H

#include "agentxx/plugin/api/agentxx_table_ids.h"

#include <string_view>

namespace agentxx {
namespace plugin {

/// 通用表与形态表的 IID (字段名是框架要求的 `TableIds` 成员名)
struct TableIds {
    static constexpr std::string_view log        = AGENTXX_INTERFACE_LOG;
    static constexpr std::string_view json       = AGENTXX_INTERFACE_JSON;
    static constexpr std::string_view config     = AGENTXX_INTERFACE_CONFIG;
    static constexpr std::string_view plugins    = AGENTXX_INTERFACE_PLUGINS;
    static constexpr std::string_view broadcasts = AGENTXX_INTERFACE_BROADCASTS;
    static constexpr std::string_view capabilities = AGENTXX_INTERFACE_CAPABILITIES;
    static constexpr std::string_view scheduler  = AGENTXX_INTERFACE_SCHEDULER;
    static constexpr std::string_view tasks      = AGENTXX_INTERFACE_TASKS;
    static constexpr std::string_view cancel     = AGENTXX_INTERFACE_CANCEL;
    static constexpr std::string_view kind       = AGENTXX_INTERFACE_KIND;
};

} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_PLUGIN_TABLE_IDS_H */
