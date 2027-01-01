/// 执行图接口表 (agentxx.agent.graph)
#include "plugin_vtable_common.h"

namespace agentxx {
namespace plugin {

// =====================================================================
// graph 接口表 (agentxx.agent.graph)
// =====================================================================

/// 节点类型声明的自持拷贝 (跨线程投递用)
struct GraphNodeTypeSpecKeep {
    AgentxxPluginGraphNodeTypeSpec spec{};
    std::string                    type;
    std::string                    configSchema;

    explicit GraphNodeTypeSpecKeep(const AgentxxPluginGraphNodeTypeSpec& src) :
        spec(src),
        type(svToStr(&src.type)),
        configSchema(svToStr(&src.config_schema_json)) {
        spec.type               = agentxx::plugin::PluginStringView::from(type);
        spec.config_schema_json = agentxx::plugin::PluginStringView::from(configSchema);
    }
};

static PluginxxOperatorHandle* PLUGINXX_CALL xx_register_node_type(
    const PluginxxHost*                   host,
    const PluginxxScopeRef*               agent,
    const AgentxxPluginGraphNodeTypeSpec* spec,
    PluginxxOperatorCallback              cb,
    void*                                 ud,
    PluginxxString*                       error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (spec == nullptr || agentxx::plugin::PluginStringView::empty(&spec->type)
            || !spec->run_start) {
            setTableOpError(error_out, "register_node_type: spec, type and run_start are required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        // 长度门槛: 0 = 基线布局, 低于基线一律拒绝 (见 plugin_spec.h)
        if (!specSizeOk<AgentxxPluginGraphNodeTypeSpec>(spec->struct_size)) {
            setTableOpError(error_out, "register_node_type: spec struct_size is too small");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto keep = std::make_shared<GraphNodeTypeSpecKeep>(*spec);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "graph.register_node_type",
            [keep](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                auto rc = mountCall(mgr, &ref, noAgent, [inst, keep](PluginMount& mount) {
                    return mount.registerGraphNodeType(inst, &keep->spec);
                });
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                return std::string{};
            }
        );
    });
}



static PluginxxOperatorHandle* PLUGINXX_CALL xx_get_graph_json(
    const PluginxxHost*      host,
    const PluginxxScopeRef*  agent,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return asyncQueryCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "graph.get_graph_json",
            [](PluginInstance*, PluginManager* mgr, const PluginxxScopeRef& ref) -> std::string {
                auto* mount = mountIn(mgr, &ref);
                return mount != nullptr ? mount->getGraphJson() : std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_get_graph_name(
    const PluginxxHost*      host,
    const PluginxxScopeRef*  agent,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return asyncQueryCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "graph.get_graph_name",
            [](PluginInstance*, PluginManager* mgr, const PluginxxScopeRef& ref) -> std::string {
                auto*       mount  = mountIn(mgr, &ref);
                auto        json   = mount != nullptr ? mount->getGraphJson() : std::string{};
                std::string result = "agentxx.default";
                if (!json.empty()) {
                    try {
                        auto j = utilxx_base::Json::parse(json);
                        if (j.is_object() && j.contains("name") && j["name"].is_string()) {
                            result = j["name"].get<std::string>();
                        }
                    } catch (...) {
                    }
                }
                return result;
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_unregister_node_type(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* type,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(type)) {
            setTableOpError(error_out, "unregister_node_type: type is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto typeKeep = svToStr(type);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "graph.unregister_node_type",
            [typeKeep](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                const PluginxxStringView view{
                    typeKeep.data(), static_cast<uint64_t>(typeKeep.size())
                };
                auto rc = mountCall(mgr, &ref, noAgent, [inst, view](PluginMount& mount) {
                    return mount.unregisterGraphNodeType(inst, view);
                });
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_set_graph_json(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* graph_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(graph_json)) {
            setTableOpError(error_out, "set_graph_json: graph_json is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto jsonKeep = svToStr(graph_json);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "graph.set_graph_json",
            [jsonKeep](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                const PluginxxStringView view{
                    jsonKeep.data(), static_cast<uint64_t>(jsonKeep.size())
                };
                auto rc = mountCall(mgr, &ref, noAgent, [inst, view](PluginMount& mount) {
                    return mount.setGraphJson(inst, view);
                });
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                return std::string{};
            }
        );
    });
}


static const AgentxxPluginGraphInterface g_interfaceGraph = {
    /* version */ AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH_VERSION,
    /* struct_size */ sizeof(AgentxxPluginGraphInterface),
    /* register_node_type */ xx_register_node_type,
    /* unregister_node_type */ xx_unregister_node_type,
    /* get_graph_json */ xx_get_graph_json,
    /* get_graph_name */ xx_get_graph_name,
    /* set_graph_json */ xx_set_graph_json,
};

const AgentxxPluginGraphInterface* vtableGraphInterface() {
    return &g_interfaceGraph;
}

} // namespace plugin
} // namespace agentxx
