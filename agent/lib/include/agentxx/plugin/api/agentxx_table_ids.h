/// agentxx 通用表 IID (主程序定义; 插件与主程序读同一份)
///
/// 插件框架不再定义表 IID, 只给表结构体、版本号与基线。主程序在这里给出通用表的
/// IID 字符串 (9 张), 并把它作为 `TableIds` 类型交给框架的通用表分发
/// (见 `agentxx/plugin/plugin_table_ids.h` 与 `pluginxx/host/tables_impl.h`)。
///
/// 命名规则: 表 IID 一律点分。通用表与共享表是 `<应用名>.<表名>`,
/// agent 业务表是 `agentxx.agent.<名>`, client 业务表是 `agentxx.client.<名>`。
/// 共享表 (网络 / 形态 / 声明式界面) 的 IID 在 `agentxx_shared_table_ids.h`。
#ifndef AGENTXX_PLUGIN_API_AGENTXX_TABLE_IDS_H
#define AGENTXX_PLUGIN_API_AGENTXX_TABLE_IDS_H

#include "agentxx/plugin/api/agentxx_shared_table_ids.h"

/* ==================== 通用表 (插件框架实现, 两端各一份) ==================== */

#define AGENTXX_INTERFACE_LOG        "agentxx.log"
#define AGENTXX_INTERFACE_JSON       "agentxx.json"
#define AGENTXX_INTERFACE_CONFIG     "agentxx.config"
#define AGENTXX_INTERFACE_PLUGINS    "agentxx.plugins"
#define AGENTXX_INTERFACE_BROADCASTS "agentxx.broadcasts"
#define AGENTXX_INTERFACE_CAPABILITIES "agentxx.capabilities"
#define AGENTXX_INTERFACE_SCHEDULER  "agentxx.scheduler"
#define AGENTXX_INTERFACE_TASKS      "agentxx.tasks"
#define AGENTXX_INTERFACE_CANCEL     "agentxx.cancel"

#endif /* AGENTXX_PLUGIN_API_AGENTXX_TABLE_IDS_H */
