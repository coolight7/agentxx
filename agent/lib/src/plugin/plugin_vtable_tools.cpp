/// 工具接口表 (agentxx.agent.tools) 与工具调用入口
#include "plugin_vtable_common.h"

namespace agentxx {
namespace plugin {

/// 工具注册声明的自持拷贝 (跨线程投递用)
///
/// `spec` 里的三个字符串视图只在本次调用期间有效; 投递前把内容拷成自有字符串,
/// 再把视图指回这些字符串。闭包按 `shared_ptr` 持有本对象, 所以视图始终有效。
struct ToolSpecKeep {
    AgentxxPluginToolSpec spec{};
    std::string           name;
    std::string           description;
    std::string           parameters;

    explicit ToolSpecKeep(const AgentxxPluginToolSpec& src) :
        spec(src),
        name(svToStr(&src.name)),
        description(svToStr(&src.description)),
        parameters(svToStr(&src.parameters_json)) {
        spec.name            = agentxx::plugin::PluginStringView::from(name);
        spec.description     = agentxx::plugin::PluginStringView::from(description);
        spec.parameters_json = agentxx::plugin::PluginStringView::from(parameters);
    }
};

static PluginxxOperatorHandle* PLUGINXX_CALL xx_register_tool(
    const PluginxxHost*          host,
    const PluginxxScopeRef*      agent,
    const AgentxxPluginToolSpec* spec,
    PluginxxOperatorCallback     cb,
    void*                        ud,
    PluginxxString*              error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (spec == nullptr || agentxx::plugin::PluginStringView::empty(spec->name)) {
            setTableOpError(error_out, "register_tool: spec and tool name are required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        // 长度门槛: 0 = 基线布局, 低于基线一律拒绝 (见 plugin_spec.h)
        if (!specSizeOk<AgentxxPluginToolSpec>(spec->struct_size)) {
            setTableOpError(error_out, "register_tool: spec struct_size is too small");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto keep = std::make_shared<ToolSpecKeep>(*spec);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "tools.register_tool",
            [keep](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                auto rc = mountCall(mgr, &ref, noAgent, [inst, keep](PluginMount& mount) {
                    return mount.registerTool(inst, &keep->spec);
                });
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_unregister_tool(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* name,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(*name)) {
            setTableOpError(error_out, "unregister_tool: tool name is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto nameKeep = svToStr(name);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "tools.unregister_tool",
            [nameKeep](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                const PluginxxStringView view{
                    nameKeep.data(), static_cast<uint64_t>(nameKeep.size())
                };
                auto rc = mountCall(mgr, &ref, noAgent, [inst, view](PluginMount& mount) {
                    return mount.unregisterTool(inst, view);
                });
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                return std::string{};
            }
        );
    });
}


static ::PluginxxOperatorHandle* PLUGINXX_CALL xx_call_tool(
    const PluginxxHost*        host,
    const PluginxxScopeRef*    agent,
    const PluginxxStringView*  name,
    const PluginxxStringView*  args_json,
    const PluginxxStringView*  session_id,
    AgentxxPluginToolCallback  cb,
    void*                      ud,
    PluginxxString*            error_out
) {
    return guardVtableCall<::PluginxxOperatorHandle*>(nullptr, [&]() {
        auto  call = enterHost(host);
        auto* inst = call.instance();
        auto* mgr  = call.manager();
        if (!mgr || !inst || !name) {
            hostMemorySetString(error_out, "call_tool: plugin runtime unavailable");
            return static_cast<::PluginxxOperatorHandle*>(nullptr);
        }
        if (!scopeOk(mgr, agent)) {
            hostMemorySetString(error_out, "call_tool: agent reference is invalid");
            return static_cast<::PluginxxOperatorHandle*>(nullptr);
        }
        auto* mount = mountIn(mgr, agent);
        if (mount == nullptr) {
            hostMemorySetString(error_out, "call_tool: agent reference is invalid");
            return static_cast<::PluginxxOperatorHandle*>(nullptr);
        }
        return mount->callToolAsync(
            inst,
            *name,
            args_json ? *args_json : PluginxxStringView{},
            session_id ? *session_id : PluginxxStringView{},
            cb,
            ud,
            error_out
        );
    });
}


static const AgentxxPluginToolsInterface g_interfaceTools = {
    /* version */ AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_VERSION,
    /* struct_size */ sizeof(AgentxxPluginToolsInterface),
    /* register_tool */ xx_register_tool,
    /* unregister_tool */ xx_unregister_tool,
    /* call_tool */ xx_call_tool,
};

const AgentxxPluginToolsInterface* vtableToolsInterface() {
    return &g_interfaceTools;
}

} // namespace plugin
} // namespace agentxx
