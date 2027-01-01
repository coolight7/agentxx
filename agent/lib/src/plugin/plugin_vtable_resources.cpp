/// 声明式资源接口表 (agentxx.agent.resources)
#include "plugin_vtable_common.h"

namespace agentxx {
namespace plugin {

/// 资源登记类成员的公共实现 (单个字符串入参 + 一个挂载方法)
///
/// 六个成员只差"调哪个挂载方法", 复制六遍容易漏改一处, 因此收在这里:
/// 受理阶段先校验入参并拷成自己的字符串, 工作体在 IO 线程上执行。
template<typename Fn>
static PluginxxOperatorHandle* resourceOp(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* arg,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out,
    std::string               label,
    Fn&&                      call
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(arg)) {
            setTableOpError(error_out, label + ": argument is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto keep = svToStr(arg);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            std::move(label),
            [keep, call = std::forward<Fn>(call)](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                const PluginxxStringView view{
                    keep.data(), static_cast<uint64_t>(keep.size())
                };
                auto rc = mountCall(mgr, &ref, noAgent, [inst, view, &call](PluginMount& mount) {
                    return call(mount, inst, view);
                });
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_register_skill_dir(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* path,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return resourceOp(
        host,
        agent,
        path,
        cb,
        ud,
        error_out,
        "resources.register_skill_dir",
        [](PluginMount& mount, PluginInstance* inst, PluginxxStringView view) {
            return mount.registerSkillDir(inst, view);
        }
    );
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_unregister_skill_dir(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* path,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return resourceOp(
        host,
        agent,
        path,
        cb,
        ud,
        error_out,
        "resources.unregister_skill_dir",
        [](PluginMount& mount, PluginInstance* inst, PluginxxStringView view) {
            return mount.unregisterSkillDir(inst, view);
        }
    );
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_register_memory_file(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* path,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return resourceOp(
        host,
        agent,
        path,
        cb,
        ud,
        error_out,
        "resources.register_memory_file",
        [](PluginMount& mount, PluginInstance* inst, PluginxxStringView view) {
            return mount.registerMemoryFile(inst, view);
        }
    );
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_unregister_memory_file(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* path,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return resourceOp(
        host,
        agent,
        path,
        cb,
        ud,
        error_out,
        "resources.unregister_memory_file",
        [](PluginMount& mount, PluginInstance* inst, PluginxxStringView view) {
            return mount.unregisterMemoryFile(inst, view);
        }
    );
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_register_mcp_server(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* spec_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return resourceOp(
        host,
        agent,
        spec_json,
        cb,
        ud,
        error_out,
        "resources.register_mcp_server",
        [](PluginMount& mount, PluginInstance* inst, PluginxxStringView view) {
            return mount.registerMcpServer(inst, view);
        }
    );
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_unregister_mcp_server(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* name_space,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return resourceOp(
        host,
        agent,
        name_space,
        cb,
        ud,
        error_out,
        "resources.unregister_mcp_server",
        [](PluginMount& mount, PluginInstance* inst, PluginxxStringView view) {
            return mount.unregisterMcpServer(inst, view);
        }
    );
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_get_own_resources(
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
            "resources.get_own_resources",
            [](PluginInstance* inst, PluginManager* mgr, const PluginxxScopeRef& ref) -> std::string {
                auto* mount = mountIn(mgr, &ref);
                return mount != nullptr ? mount->ownResourcesJson(inst) : std::string{};
            }
        );
    });
}


static const AgentxxPluginResourcesInterface g_interfaceResources = {
    /* version */ AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES_VERSION,
    /* struct_size */ sizeof(AgentxxPluginResourcesInterface),
    /* register_skill_dir */ xx_register_skill_dir,
    /* unregister_skill_dir */ xx_unregister_skill_dir,
    /* register_memory_file */ xx_register_memory_file,
    /* unregister_memory_file */ xx_unregister_memory_file,
    /* register_mcp_server */ xx_register_mcp_server,
    /* unregister_mcp_server */ xx_unregister_mcp_server,
    /* get_own_resources */ xx_get_own_resources,
};

const AgentxxPluginResourcesInterface* vtableResourcesInterface() {
    return &g_interfaceResources;
}

} // namespace plugin
} // namespace agentxx
