/// 工具权限接口表 (agentxx.agent.permission)
#include "plugin_vtable_common.h"

namespace agentxx {
namespace plugin {

/// 工具权限声明的自持拷贝 (跨线程投递用)
///
/// 三个字符串视图都是借用视图: 投递前拷成自有字符串并把视图指回它们。
struct ToolPermissionSpecKeep {
    AgentxxPluginToolPermissionSpec spec{};
    std::string                     toolName;
    std::string                     targetArg;
    std::string                     category;

    explicit ToolPermissionSpecKeep(const AgentxxPluginToolPermissionSpec& src) :
        spec(src),
        toolName(svToStr(&src.tool_name)),
        targetArg(svToStr(&src.target_arg)),
        category(svToStr(&src.category)) {
        spec.tool_name  = agentxx::plugin::PluginStringView::from(toolName);
        spec.target_arg = agentxx::plugin::PluginStringView::from(targetArg);
        spec.category   = agentxx::plugin::PluginStringView::from(category);
    }
};

static PluginxxOperatorHandle* PLUGINXX_CALL xx_register_tool_permission(
    const PluginxxHost*                    host,
    const PluginxxScopeRef*                agent,
    const AgentxxPluginToolPermissionSpec* spec,
    PluginxxOperatorCallback               cb,
    void*                                  ud,
    PluginxxString*                        error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (spec == nullptr || agentxx::plugin::PluginStringView::empty(&spec->tool_name)) {
            setTableOpError(error_out, "register_tool_permission: spec and tool name are required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        if (!specSizeOk<AgentxxPluginToolPermissionSpec>(spec->struct_size)) {
            setTableOpError(
                error_out,
                "register_tool_permission: spec struct_size is too small"
            );
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto keep = std::make_shared<ToolPermissionSpecKeep>(*spec);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "permission.register_tool_permission",
            [keep](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                auto rc = mountCall(mgr, &ref, noAgent, [inst, keep](PluginMount& mount) {
                    return mount.registerToolPermission(inst, &keep->spec);
                });
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_unregister_tool_permission(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* tool_name,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(tool_name)) {
            setTableOpError(error_out, "unregister_tool_permission: tool name is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto nameKeep = svToStr(tool_name);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "permission.unregister_tool_permission",
            [nameKeep](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                const PluginxxStringView view{
                    nameKeep.data(), static_cast<uint64_t>(nameKeep.size())
                };
                auto rc = mountCall(mgr, &ref, noAgent, [inst, view](PluginMount& mount) {
                    return mount.unregisterToolPermission(inst, view);
                });
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                return std::string{};
            }
        );
    });
}

/// check_paths 单次批量上限: 判定在主程序 io 线程执行, 限制单次规模避免长时间占用
/// (插件侧建议按 512 项分批; 上限仅作为异常调用的保护)
static constexpr int32_t kPermissionCheckPathsMax = 16384;

static PluginxxOperatorHandle* PLUGINXX_CALL xx_check_paths(
    const PluginxxHost*                     host,
    const PluginxxScopeRef*                 agent,
    const AgentxxPluginPermissionPathQuery* query,
    PluginxxOperatorCallback                cb,
    void*                                   ud,
    PluginxxString*                         error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (query == nullptr || query->paths == nullptr || query->path_count <= 0) {
            setTableOpError(error_out, "check_paths: query and paths are required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        if (query->path_count > kPermissionCheckPathsMax) {
            setTableOpError(error_out, "check_paths: too many paths in one call");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        // 长度门槛: 0 = 基线布局, 低于基线一律拒绝 (见 plugin_spec.h)
        if (!agentxx::plugin::specSizeOk<AgentxxPluginPermissionPathQuery>(query->struct_size)) {
            setTableOpError(error_out, "check_paths: query struct_size is too small");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        // 入参按值复制后交给 io 线程执行 (跨边界视图只在本次调用期间有效)
        auto paths = std::make_shared<std::vector<std::string>>();
        paths->reserve(static_cast<size_t>(query->path_count));
        for (int32_t i = 0; i < query->path_count; ++i) {
            const auto& item = query->paths[i];
            paths->emplace_back(item.data ? item.data : "", static_cast<size_t>(item.size));
        }
        auto          sessionId = std::make_shared<std::string>(svToStr(&query->session_id));
        const int32_t scope     = query->scope;
        // 只读查询: 允许关闭中调用 (实例收尾时其工具仍可能在执行)
        return asyncScopedTableCall</*AllowClosing=*/true>(
            host,
            agent,
            cb,
            ud,
            error_out,
            "permission.check_paths",
            [paths, sessionId, scope](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                std::vector<int32_t> decisions;
                auto                 rc = mountCall(
                    mgr,
                    &ref,
                    noAgent,
                    [&](PluginMount& mount) {
                        return mount.checkPermissionPaths(
                            inst,
                            scope,
                            *sessionId,
                            *paths,
                            decisions
                        );
                    }
                );
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                if (decisions.size() != paths->size()) {
                    throw TableOpError("check_paths: decision count mismatch");
                }
                // 判定数组按 JSON 数组文本交回 (与入参 paths 等长、顺序一致)
                std::string out;
                out.reserve(decisions.size() * 2 + 2);
                out.push_back('[');
                for (size_t i = 0; i < decisions.size(); ++i) {
                    if (i > 0) {
                        out.push_back(',');
                    }
                    out += std::to_string(decisions[i]);
                }
                out.push_back(']');
                return out;
            }
        );
    });
}


static const AgentxxPluginPermissionInterface g_interfacePermission = {
    /* version */ AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_VERSION,
    /* struct_size */ sizeof(AgentxxPluginPermissionInterface),
    /* register_tool_permission */ xx_register_tool_permission,
    /* unregister_tool_permission */ xx_unregister_tool_permission,
    /* check_paths */ xx_check_paths,
};

const AgentxxPluginPermissionInterface* vtablePermissionInterface() {
    return &g_interfacePermission;
}

} // namespace plugin
} // namespace agentxx
