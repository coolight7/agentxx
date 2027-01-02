/// 插件主程序 vtable: 主程序表与接口表分发
///
/// 各接口表的实现按表拆在同目录的 `plugin_vtable_<表>.cpp`; 本文件只留下
/// `xx_alloc` / `xx_free`、`g_hostVtable` 与 `xx_query_interface` 的 IID 分发。
#include "plugin_vtable_common.h"
#include "agentxx/plugin/plugin_table_ids.h"

namespace agentxx {
namespace plugin {

const void* PLUGINXX_CALL xx_query_interface(const PluginxxHost*, const PluginxxStringView* iid);

namespace {

void* PLUGINXX_CALL xx_alloc(uint64_t size) {
    return agentxx::plugin::hostMemoryAlloc(size);
}

void PLUGINXX_CALL xx_free(void* ptr) {
    agentxx::plugin::hostMemoryFree(ptr);
}

const PluginxxHostVtable g_hostVtable = {
    /* struct_size */ sizeof(PluginxxHostVtable),
    /* version */ PLUGINXX_HOST_VTABLE_VERSION,
    /* alloc */ xx_alloc,
    /* free */ xx_free,
    /* query_interface */ xx_query_interface,
};

} // namespace

const PluginxxHostVtable* PluginManager::hostVtable() {
    return &g_hostVtable;
}

const void* PLUGINXX_CALL xx_query_interface(const PluginxxHost*, const PluginxxStringView* iid) {
    if (!iid || !iid->data) {
        return nullptr;
    }
    const std::string_view n{iid->data, static_cast<size_t>(iid->size)};
    if (n == "__vtable") {
        return &g_hostVtable;
    }
    // 通用表 (log/json/config/plugins/events/scheduler/tasks/
    // cancel/capabilities) 由 cxx_pluginxx 提供 (见 pluginxx/host/tables_impl.h),
    // 主程序侧的业务表在下面逐个分发。
    if (const void* generic = pluginxx::queryGenericPluginInterface<PluginInstance, PluginManager, TableIds>(n)) {
        return generic;
    }
    if (n == AGENTXX_INTERFACE_NET) {
        return vtableNetInterface();
    }
    if (n == AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS) {
        return vtableToolsInterface();
    }
    if (n == AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION) {
        return vtablePermissionInterface();
    }
    if (n == AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION) {
        return vtableSessionInterface();
    }
    if (n == AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT) {
        return vtablePromptInterface();
    }
    if (n == AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES) {
        return vtableResourcesInterface();
    }
    if (n == AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL) {
        return vtableModelInterface();
    }
    if (n == AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH) {
        return vtableGraphInterface();
    }
    if (n == AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE) {
        return vtableAgentTypeInterface();
    }
    if (n == AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT) {
        return vtableMountInterface();
    }
    if (n == AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME) {
        return vtableRuntimeInterface();
    }
    if (n == AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL) {
        return vtableControlInterface();
    }
    return nullptr;
}

} // namespace plugin
} // namespace agentxx
