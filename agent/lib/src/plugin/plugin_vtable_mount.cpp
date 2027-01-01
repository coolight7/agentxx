/// 挂载表接口表 (agentxx.agent.mount)
#include "plugin_vtable_common.h"

namespace agentxx {
namespace plugin {

/// 挂载表: 全部挂载的摘要数组 (`list`)
///
/// 定位在主程序业务表的开头, 因为 `query_interface` 在这个文件的后半段引用它。
static PluginxxOperatorHandle* PLUGINXX_CALL xx_mount_list(
    const PluginxxHost*      host,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return asyncTableCall</*AllowClosing=*/true>(
            host,
            cb,
            ud,
            error_out,
            "mount.list",
            [](PluginInstance*, PluginManager* mgr) -> std::string {
                auto text = mgr->listMountsJson();
                if (text.empty()) {
                    throw TableOpError("no mount information");
                }
                return text;
            }
        );
    });
}

/// 挂载表: 按 agentId 查一个挂载的摘要 (`get`)
static PluginxxOperatorHandle* PLUGINXX_CALL xx_mount_get(
    const PluginxxHost*       host,
    const PluginxxStringView* agent_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(agent_id)) {
            setTableOpError(error_out, "mount.get: agent id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto idStr = svToStr(agent_id);
        return asyncTableCall</*AllowClosing=*/true>(
            host,
            cb,
            ud,
            error_out,
            "mount.get",
            [idStr](PluginInstance*, PluginManager* mgr) -> std::string {
                auto text = mgr->mountInfoJson(idStr);
                if (text.empty()) {
                    throw TableOpError("no such mount");
                }
                return text;
            }
        );
    });
}

static const AgentxxPluginMountInterface g_interfaceMount = {
    /* version */ AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT_VERSION,
    /* struct_size */ sizeof(AgentxxPluginMountInterface),
    /* list */ xx_mount_list,
    /* get */ xx_mount_get,
};

const AgentxxPluginMountInterface* vtableMountInterface() {
    return &g_interfaceMount;
}

} // namespace plugin
} // namespace agentxx
