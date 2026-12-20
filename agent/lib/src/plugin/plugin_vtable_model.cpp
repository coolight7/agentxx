/// 模型接口表 (agentxx.agent.model)
#include "plugin_vtable_common.h"

namespace agentxx {
namespace plugin {

static PluginxxOperatorHandle* PLUGINXX_CALL
    xx_model_get_config(const PluginxxHost*      host,
                        const PluginxxScopeRef*  agent,
                        PluginxxOperatorCallback cb,
                        void*                    ud,
                        PluginxxString*          error_out) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return asyncScopedTableCall</*AllowClosing=*/true>(
            host,
            agent,
            cb,
            ud,
            error_out,
            "model.get_config",
            [](PluginInstance*, PluginManager* mgr, const PluginxxScopeRef&) -> std::string {
                // 未加载模型时旧行为是返回空串, 这里空结果是正常情况, 不算失败
                return mgr->getModelConfigJson();
            }
        );
    });
}


static const AgentxxPluginModelIface g_ifaceModel = {
    /* version */ AGENTXX_PLUGIN_IFACE_AGENT_MODEL_VERSION,
    /* struct_size */ sizeof(AgentxxPluginModelIface),
    /* get_config */ xx_model_get_config,
};

const AgentxxPluginModelIface* vtableModelIface() {
    return &g_ifaceModel;
}

} // namespace plugin
} // namespace agentxx
