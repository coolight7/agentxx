/// agent 类型模板接口表 (agentxx.agent.agent_type)
#include "plugin_vtable_common.h"

namespace agentxx {
namespace plugin {

/// 模板登记规格的自持拷贝 (跨线程投递用)
struct AgentTypeSpecKeep {
    AgentxxPluginAgentTypeSpec spec{};
    std::string                name;
    std::string                depict;
    std::string                systemPrompt;

    explicit AgentTypeSpecKeep(const AgentxxPluginAgentTypeSpec& src) :
        spec(src),
        name(svToStr(&src.name)),
        depict(svToStr(&src.depict)),
        systemPrompt(svToStr(&src.system_prompt)) {
        spec.name          = agentxx::plugin::PluginStringView::from(name);
        spec.depict        = agentxx::plugin::PluginStringView::from(depict);
        spec.system_prompt = agentxx::plugin::PluginStringView::from(systemPrompt);
    }
};

static PluginxxOperatorHandle* PLUGINXX_CALL xx_register_agent_type(
    const PluginxxHost*               host,
    const PluginxxScopeRef*           agent,
    const AgentxxPluginAgentTypeSpec* spec,
    PluginxxOperatorCallback          cb,
    void*                             ud,
    PluginxxString*                   error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (spec == nullptr || agentxx::plugin::PluginStringView::empty(&spec->name)) {
            setTableOpError(error_out, "register_agent_type: spec and name are required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        // 长度门槛: 0 = 基线布局, 低于基线一律拒绝 (见 plugin_spec.h)
        if (!specSizeOk<AgentxxPluginAgentTypeSpec>(spec->struct_size)) {
            setTableOpError(error_out, "register_agent_type: spec struct_size is too small");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto keep = std::make_shared<AgentTypeSpecKeep>(*spec);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "agent_type.register_agent_type",
            [keep](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                auto rc = mountCall(mgr, &ref, noAgent, [inst, keep](PluginMount& mount) {
                    return mount.registerAgentType(inst, &keep->spec);
                });
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_unregister_agent_type(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* name,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(name)) {
            setTableOpError(error_out, "unregister_agent_type: name is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto nameKeep = svToStr(name);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "agent_type.unregister_agent_type",
            [nameKeep](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                const PluginxxStringView view{
                    nameKeep.data(), static_cast<uint64_t>(nameKeep.size())
                };
                auto rc = mountCall(mgr, &ref, noAgent, [inst, view](PluginMount& mount) {
                    return mount.unregisterAgentType(inst, view);
                });
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                return std::string{};
            }
        );
    });
}

static const AgentxxPluginAgentTypeInterface g_interfaceAgentType = {
    /* version */ AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE_VERSION,
    /* struct_size */ sizeof(AgentxxPluginAgentTypeInterface),
    /* register_agent_type */ xx_register_agent_type,
    /* unregister_agent_type */ xx_unregister_agent_type,
};

const AgentxxPluginAgentTypeInterface* vtableAgentTypeInterface() {
    return &g_interfaceAgentType;
}

} // namespace plugin
} // namespace agentxx
