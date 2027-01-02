/// 工具权限查询接口表 (agentxx.agent.permission)
#include "plugin_vtable_common.h"

namespace agentxx {
namespace plugin {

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
static PluginxxOperatorHandle* PLUGINXX_CALL xx_ask_paths(
    const PluginxxHost*                         host,
    const PluginxxScopeRef*                     agent,
    const AgentxxPluginPermissionAskPathsQuery* query,
    PluginxxOperatorCallback                    cb,
    void*                                       ud,
    PluginxxString*                             error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (query == nullptr || query->paths == nullptr || query->path_count <= 0) {
            setTableOpError(error_out, "ask_paths: query and paths are required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        if (query->path_count > kPermissionCheckPathsMax) {
            setTableOpError(error_out, "ask_paths: too many paths in one call");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        // 长度门槛: 0 = 基线布局, 低于基线一律拒绝 (见 plugin_spec.h)
        if (!agentxx::plugin::specSizeOk<AgentxxPluginPermissionAskPathsQuery>(query->struct_size)) {
            setTableOpError(error_out, "ask_paths: query struct_size is too small");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        // 入参按值复制后交给 io 线程执行 (跨边界视图只在本次调用期间有效)
        auto paths = std::make_shared<std::vector<std::string>>();
        paths->reserve(static_cast<size_t>(query->path_count));
        for (int32_t i = 0; i < query->path_count; ++i) {
            const auto& item = query->paths[i];
            paths->emplace_back(item.data ? item.data : "", static_cast<size_t>(item.size));
        }
        auto          sessionId     = std::make_shared<std::string>(svToStr(&query->session_id));
        auto          toolName      = std::make_shared<std::string>(svToStr(&query->tool_name));
        auto          argumentsJson = std::make_shared<std::string>(svToStr(&query->arguments_json));
        const int32_t scope         = query->scope;
        // 可能等用户回答权限卡片, 所以用能挂起等协程的完成通道 (同会话接口表的异步成员)
        return deferredScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "permission.ask_paths",
            [paths, sessionId, toolName, argumentsJson, scope](
                PluginManager&          mgr,
                const PluginxxScopeRef& ref
            ) -> asio::awaitable<std::string> {
                auto& mount = mountOfOrThrow(&mgr, ref, "permission.ask_paths");
                std::vector<int32_t> decisions;
                auto                 rc = co_await mount.askPermissionPaths(
                    scope,
                    *sessionId,
                    *toolName,
                    *argumentsJson,
                    *paths,
                    decisions
                );
                if (rc != AGENTXX_RESULT_OK) {
                    throw TableOpError(std::string(agentxx::plugin::resultName(rc)));
                }
                if (decisions.size() != paths->size()) {
                    throw TableOpError("ask_paths: decision count mismatch");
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
                co_return out;
            }
        );
    });
}


static const AgentxxPluginPermissionInterface g_interfacePermission = {
    /* version */ AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_VERSION,
    /* struct_size */ sizeof(AgentxxPluginPermissionInterface),
    /* check_paths */ xx_check_paths,
    /* ask_paths */ xx_ask_paths,
};

const AgentxxPluginPermissionInterface* vtablePermissionInterface() {
    return &g_interfacePermission;
}

} // namespace plugin
} // namespace agentxx
