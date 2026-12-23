/// agentxx_planning 插件 —— 插件上下文
#pragma once

#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "agentxx/plugin/api/plugin_guard.h"
#include <string>

namespace agentxx_planning_plugin {

/// 插件实例上下文 (agent 侧工具与事件共用; client 侧另有各自的实例上下文)
struct PluginCtx : public agentxx::plugin::PluginBase {
    /// 本插件的数据目录 (`{data_dir}/plugins/data/agentxx_planning/`)
    /// - 挂载事务里经 `dataDirAsync()` 读一次缓存; 之后工具/事件回调直接用它派生目录
    /// - 空串 = 主程序没配 data_dir (不写入磁盘)
    std::string dataDir;
};

} // namespace agentxx_planning_plugin
