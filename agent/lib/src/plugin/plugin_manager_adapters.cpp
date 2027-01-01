#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/extension_lease.h"
#include "agentxx/plugin/tool_result_frame.h"
#include "agentxx/util/cancel_adapter.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "agentxx/util/tool_result.h"

#include "agentxx/agent/agent_type.h"
#include "agentxx/agent/resource_applier.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/hub.h"
#include "agentxx/feature/registry.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/plugin/plugin_graph_node.h"
#include "asio/this_coro.hpp"
#include "fmt/format.h"
#include "neograph/graph/registry.h"
#include "pluginxx/runtime/op_driver.h"
#include "utilxx/async_offload.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"

#include <algorithm>

namespace agentxx {
namespace plugin {

namespace {

/// 插件 Operation 终态 -> 工具结果
/// - `OK` / `FAILED` / `CANCELED` 分别对应 `Ok` / `Failed` / `Canceled`
/// - 结果的两段来自完成包里的帧 (见 `tool_result_frame.h`): 正文是插件给的**原样字节**,
///   元数据是 JSON; `FAILED` 的正文就是插件给的**错误内容**, 不加任何方括号前缀
///   (给模型看的 `[Error: ...]` 由执行层统一加)
/// - 正文在这里做一次无损编码校正: 插件交上来的文本可能仍是本地代码页,
///   而这一步之前它没有进过 JSON, 字节没被破坏 (见 `plugin_api.h` 的两段说明)
agentxx::util::ToolResult mapPluginOpResult(pluginxx::PluginOpResult result) {
    const auto parts = agentxx::plugin::decodeToolResultFrame(result.payload);

    auto toolResult = agentxx::util::ToolResult::fromParts(
        std::string{parts.result},
        ToolStatus::Ok,
        parts.metadata
    );
    switch (result.status) {
        case PLUGINXX_OPERATOR_OK:
            break;
        case PLUGINXX_OPERATOR_CANCELED:
            toolResult.status = ToolStatus::Canceled;
            break;
        default:
            toolResult.status = ToolStatus::Failed;
            break;
    }
    // 插件交上来的正文可能仍是本地代码页: 先自动识别转换, 猜不出时把非法字节
    // 换成 U+FFFD (保留能读懂的部分, 不整段丢掉); 模型请求里不能出现非法 UTF-8
    (void)utilxx_base::autoConvertToUtf8WithFix(toolResult.text);
    return toolResult;
}

/// 插件工具 flags 里的启动方式位 → `XXToolBase` 的启动方式
/// - 两个位都没置位 = `Both` (插件不改代码即保持直接调用与放后台都可以)
/// - 同时置位时按 `SynchronousOnly` 处理 (保守: 不把工具放到后台)
agentxx::tools::LaunchMode pluginToolLaunchMode(int32_t flags) {
    if ((flags & AGENTXX_PLUGIN_TOOL_FLAG_SYNCHRONOUS_ONLY) != 0) {
        return agentxx::tools::LaunchMode::SynchronousOnly;
    }
    if ((flags & AGENTXX_PLUGIN_TOOL_FLAG_ASYNCHRONOUS_ONLY) != 0) {
        return agentxx::tools::LaunchMode::AsynchronousOnly;
    }
    return agentxx::tools::LaunchMode::Both;
}

} // namespace

// =====================================================================
// PluginTool
// =====================================================================

PluginTool::PluginTool(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext,
    std::shared_ptr<PluginInstance>             instance,
    AgentxxPluginToolSpec                       spec,
    std::string                                 agentId,
    uint64_t                                    mountSeq,
    uint64_t                                    extensionRecordId
) :
    XXToolBase(
        std::string{spec.name.data ? spec.name.data : "", spec.name.size},
        std::move(agentContext),
        (spec.flags & AGENTXX_PLUGIN_TOOL_FLAG_AUTO_SUMMARY) != 0,
        false,
        0,
        (spec.flags & AGENTXX_PLUGIN_TOOL_FLAG_REPEAT_CALL_CHECK) != 0,
        (spec.flags & AGENTXX_PLUGIN_TOOL_FLAG_PARALLEL_SAFE) != 0,
        pluginToolLaunchMode(spec.flags)
    ),
    name_{spec.name.data ? spec.name.data : "", spec.name.size},
    description_{spec.description.data ? spec.description.data : "", spec.description.size},
    parametersJson_{
        spec.parameters_json.data ? spec.parameters_json.data : "",
        spec.parameters_json.size
    },
    parameters_(utilxx_base::Json::object()),
    instance_(std::move(instance)),
    agentId_(std::move(agentId)),
    mountSeq_(mountSeq),
    extensionRecordId_(extensionRecordId) {
    spec_      = spec;
    spec_.name = agentxx::plugin::PluginStringView::from(name_.data(), name_.size());
    spec_.description
        = agentxx::plugin::PluginStringView::from(description_.data(), description_.size());
    spec_.parameters_json
        = agentxx::plugin::PluginStringView::from(parametersJson_.data(), parametersJson_.size());

    if (!parametersJson_.empty()) {
        try {
            auto params = utilxx_base::Json::parse(parametersJson_);
            if (params.is_object()) {
                parameters_ = std::move(params);
            }
        } catch (const std::exception& e) {
            XX_LOGW("PluginTool `{}`: invalid parameters_json: {}", name_, e.what());
        }
    }
}

neograph::ChatTool PluginTool::get_definition() const {
    neograph::ChatTool def;
    def.name        = name_;
    def.description = description_;
    def.parameters  = agentxx::util::toNeographJson(parameters_);
    return def;
}

std::string PluginTool::workDirForSession(std::string_view sessionId) const {
    auto inst = instance_.lock();
    if (!inst) {
        return {};
    }
    auto mgr = inst->manager.lock();
    if (!mgr) {
        return {};
    }
    PluginxxScopeRef scopeRaw{};
    scopeRaw.struct_size = static_cast<uint32_t>(sizeof(PluginxxScopeRef));
    scopeRaw.id          = PluginxxStringView{agentId_.data(), agentId_.size()};
    scopeRaw.seq         = mountSeq_;
    return mgr->sessionWorkDir(&scopeRaw, sessionId);
}

std::string PluginTool::pluginArgsJson() const {
    auto inst = instance_.lock();
    if (!inst) {
        return "{}";
    }
    auto mgr = inst->manager.lock();
    if (!mgr) {
        return "{}";
    }
    return mgr->getPluginArgsJson(inst.get());
}

asio::awaitable<agentxx::util::ToolResult> PluginTool::execute_async(const utilxx_base::Json& arguments) {
    auto inst = instance_.lock();
    if (!inst) {
        throw std::runtime_error("plugin instance released");
    }
    if (!inst->enabled) {
        throw std::runtime_error("plugin disabled");
    }
    if (!spec_.execute_start && !spec_.execute_start_invoke) {
        throw std::runtime_error("plugin tool has null execute_start callback");
    }
    // 受检扩展模块（verify::ExtensionModule）：这次调用算一个租约（插件代码执行中）；
    // 结束（含取消、异常）时归还。租约记不上不阻止调用
    ExtensionLease extensionLease(inst->manager, extensionRecordId_, inst->name);

    std::string argsJson   = arguments.dump();
    std::string sessionId  = arguments.value("sessionId", std::string{});
    std::string toolCallId = arguments.value("tool_call_id", std::string{});

    auto agentCtx = agentContext.lock();
    // 会话工作目录与插件参数随调用带入 (见 `AgentxxPluginToolInvoke`): 插件不必
    // 再为它们各做一次表调用 —— 那会占住插件执行线程
    const std::string workDir    = workDirForSession(sessionId);
    const std::string pluginArgs = pluginArgsJson();
    // 图引擎取消令牌 -> utilxx::CancelToken (统一取消抽象), 供 pluginxx 运行时使用
    utilxx::CancelTokenPtr cancelToken;
    if (agentCtx) {
        cancelToken = agentxx::util::adaptCancelToken(
            agentxx::tools::getSessionCancelToken(agentCtx, arguments)
        );
    }

    auto       ex       = co_await asio::this_coro::executor;
    const auto spec     = spec_;
    auto       instKeep = inst;

    plugin::OpDrive drive;
    drive.start = [spec, instKeep, argsJson, sessionId, toolCallId, workDir, pluginArgs](
                      const PluginxxOperatorNotify* notify,
                      PluginxxString*               err
                  ) -> void* {
        auto toolNotify = agentxx::plugin::makeToolNotify(
            notify ? *notify : PluginxxOperatorNotify{nullptr, nullptr}
        );
        auto argsSv = agentxx::plugin::PluginStringView::from(argsJson.data(), argsJson.size());
        auto sidSv  = agentxx::plugin::PluginStringView::from(sessionId.data(), sessionId.size());
        auto tcidSv = agentxx::plugin::PluginStringView::from(toolCallId.data(), toolCallId.size());
        if (spec.execute_start_invoke) {
            auto wdSv = agentxx::plugin::PluginStringView::from(workDir.data(), workDir.size());
            auto paSv = agentxx::plugin::PluginStringView::from(
                pluginArgs.data(),
                pluginArgs.size()
            );
            AgentxxPluginToolInvoke invoke{};
            invoke.struct_size   = sizeof(AgentxxPluginToolInvoke);
            invoke.args_json     = &argsSv;
            invoke.session_id    = &sidSv;
            invoke.tool_call_id  = &tcidSv;
            invoke.work_dir      = &wdSv;
            invoke.plugin_args   = &paSv;
            invoke.notify        = &toolNotify;
            return spec.execute_start_invoke(spec.user_data, &invoke, err);
        }
        return spec.execute_start(spec.user_data, &argsSv, &sidSv, &tcidSv, &toolNotify, err);
    };
    drive.cancel = [spec, instKeep](void* op) {
        if (spec.execute_cancel) {
            spec.execute_cancel(spec.user_data, op);
        }
    };

    auto awaitArgs = plugin::PluginOpAwaitArgs{
        .inst        = std::move(inst),
        .label       = name_,
        .ex          = ex,
        .cancelToken = std::move(cancelToken),
        .drive       = std::move(drive),
    };

    if (spec_.default_timeout_ms > 0) {
        auto timeout = std::chrono::milliseconds{spec_.default_timeout_ms};
        // 超时是普通失败: 文本只写原因, 不带方括号标记 (执行层会加 `[Error: ...]`)
        const auto timeoutText = fmt::format(
            "timed out after {} seconds",
            static_cast<double>(spec_.default_timeout_ms) / 1000.0
        );
        co_return co_await utilxx::asyncWithTimeout<agentxx::util::ToolResult>(
            [a = std::move(awaitArgs)]() mutable -> asio::awaitable<agentxx::util::ToolResult> {
                co_return mapPluginOpResult(
                    co_await agentxx::util::awaitHostPluginOpResult(std::move(a))
                );
            },
            timeout,
            [timeoutText]() -> agentxx::util::ToolResult {
                return agentxx::util::ToolResult::fail(timeoutText);
            }
        );
    }
    co_return mapPluginOpResult(co_await agentxx::util::awaitHostPluginOpResult(std::move(awaitArgs)));
}

// =====================================================================
// 注册与事件方法
// =====================================================================

int PluginMount::registerTool(PluginInstance* inst, const AgentxxPluginToolSpec* spec) {
    if (!inst || !spec || agentxx::plugin::PluginStringView::empty(spec->name)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    // 执行期复查：请求可能排在 IO 队列里，等执行时实例已进入 Closing/Disabled。
    if (!acceptsRegistration(inst)) {
        XX_LOGW(
            "Plugin `{}` registerTool rejected: instance is closing or disabled "
            "(enabled={}, state={})",
            inst->name,
            inst->enabled.load(),
            inst->lifetime ? pluginxx::pluginInstanceStateName(inst->lifetime->state())
                           : "no-lifetime"
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    std::string toolName{spec->name.data, spec->name.size};

    if (toolRegistry()->contains(toolName)) {
        XX_LOGW("ToolRegistry: tool `{}` conflicts with built-in tool", toolName);
        return AGENTXX_RESULT_ERROR_CONFLICT;
    }

    auto shared = inst->self.lock();
    if (!shared) {
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto tool = std::make_shared<PluginTool>(
        agent_,
        shared,
        *spec,
        agentId(),
        mountSeq(),
        entryOf(inst).mount.extensionRecordId
    );
    if (!toolRegistry()->registerTool(toolName, tool)) {
        return AGENTXX_RESULT_ERROR_CONFLICT;
    }
    entryOf(inst).tools.names.push_back(toolName);
    entryOf(inst).tools.objects.push_back(tool);
    XX_LOGI("Plugin `{}` registered tool `{}`", inst->name, toolName);
    extensionNoteRegistration(inst);
    return AGENTXX_RESULT_OK;
}

int PluginMount::unregisterTool(PluginInstance* inst, PluginxxStringView name) {
    if (!inst || agentxx::plugin::PluginStringView::empty(name)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    std::string toolName = svToStr(name);
    auto        it = std::find(entryOf(inst).tools.names.begin(), entryOf(inst).tools.names.end(), toolName);
    if (it == entryOf(inst).tools.names.end()) {
        XX_LOGW("Plugin `{}` unregister tool `{}` not owned by this plugin", inst->name, toolName);
        return AGENTXX_RESULT_ERROR_NOT_OWNER;
    }
    entryOf(inst).tools.names.erase(it);
    toolRegistry()->unregisterTool(toolName);
    // 工具注销后其权限声明一并撤销: 避免残留声明影响后续同名工具
    unregisterToolPermission(inst, toolName);
    entryOf(inst).tools.objects.erase(
        std::remove_if(
            entryOf(inst).tools.objects.begin(),
            entryOf(inst).tools.objects.end(),
            [&toolName](const std::shared_ptr<PluginTool>& t) {
                return t->get_definition().name == toolName;
            }
        ),
        entryOf(inst).tools.objects.end()
    );
    XX_LOGI("Plugin `{}` unregistered tool `{}`", inst->name, toolName);
    return AGENTXX_RESULT_OK;
}

int PluginMount::registerToolPermission(
    PluginInstance*                        inst,
    const AgentxxPluginToolPermissionSpec* spec
) {
    if (!inst || !spec || agentxx::plugin::PluginStringView::empty(spec->tool_name)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    // 长度门槛: 0 = 基线布局, 低于基线一律拒绝 (见 plugin_spec.h)
    if (!agentxx::plugin::specSizeOk<AgentxxPluginToolPermissionSpec>(spec->struct_size)) {
        XX_LOGW(
            "Plugin `{}` register tool permission: stale spec struct_size {}",
            inst->name,
            static_cast<int>(spec->struct_size)
        );
        return AGENTXX_RESULT_ERROR_ARG;
    }
    // 执行期复查: 请求可能排在 IO 队列里, 等执行时实例已进入 Closing/Disabled。
    if (!acceptsRegistration(inst)) {
        XX_LOGW(
            "Plugin `{}` register tool permission rejected: instance is closing or disabled",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    std::string toolName{spec->tool_name.data, spec->tool_name.size};
    // 只接受本实例注册过的工具: 防止插件为其他插件/内置工具声明权限
    if (std::find(entryOf(inst).tools.names.begin(), entryOf(inst).tools.names.end(), toolName)
        == entryOf(inst).tools.names.end()) {
        XX_LOGW(
            "Plugin `{}` register tool permission rejected: tool `{}` not owned by this plugin",
            inst->name,
            toolName
        );
        return AGENTXX_RESULT_ERROR_NOT_OWNER;
    }
    auto* permission = permissionMiddleware();
    if (!permission) {
        XX_LOGW(
            "Plugin `{}` register tool permission `{}`: permission middleware not assembled",
            inst->name,
            toolName
        );
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }

    // C ABI 声明 -> 中间件声明 (枚举值非法时拒绝, 避免插件笔误静默生效)
    agentxx::middleware::ToolPermissionSpec decl;
    switch (spec->scope) {
        case AGENTXX_PLUGIN_PERMISSION_SCOPE_READ:
            decl.scope = agentxx::middleware::PermissionMiddlewareHandle::FilesystemPermissionREAD;
            break;
        case AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE:
            decl.scope = agentxx::middleware::PermissionMiddlewareHandle::FilesystemPermissionWRITE;
            break;
        default:
            XX_LOGW(
                "Plugin `{}` register tool permission `{}`: invalid scope {}",
                inst->name,
                toolName,
                static_cast<int>(spec->scope)
            );
            return AGENTXX_RESULT_ERROR_ARG;
    }
    switch (spec->target_kind) {
        case AGENTXX_PLUGIN_PERMISSION_TARGET_NONE:
            decl.targetKind = agentxx::middleware::ToolPermissionTargetKind::None;
            break;
        case AGENTXX_PLUGIN_PERMISSION_TARGET_PATH:
            decl.targetKind = agentxx::middleware::ToolPermissionTargetKind::Path;
            break;
        case AGENTXX_PLUGIN_PERMISSION_TARGET_TEXT:
            decl.targetKind = agentxx::middleware::ToolPermissionTargetKind::Text;
            break;
        default:
            XX_LOGW(
                "Plugin `{}` register tool permission `{}`: invalid target kind {}",
                inst->name,
                toolName,
                static_cast<int>(spec->target_kind)
            );
            return AGENTXX_RESULT_ERROR_ARG;
    }
    if (!agentxx::plugin::PluginStringView::empty(spec->target_arg)) {
        decl.targetArgs.emplace_back(spec->target_arg.data, spec->target_arg.size);
    }
    if (!agentxx::plugin::PluginStringView::empty(spec->category)) {
        decl.category.assign(spec->category.data, spec->category.size);
    }
    permission->registerToolPermission(toolName, std::move(decl));
    if (std::find(
            entryOf(inst).permissions.tools.begin(),
            entryOf(inst).permissions.tools.end(),
            toolName
        )
        == entryOf(inst).permissions.tools.end()) {
        entryOf(inst).permissions.tools.push_back(toolName);
    }
    XX_LOGI("Plugin `{}` registered tool permission for `{}`", inst->name, toolName);
    extensionNoteRegistration(inst);
    return AGENTXX_RESULT_OK;
}

int PluginMount::unregisterToolPermission(PluginInstance* inst, PluginxxStringView toolName) {
    if (!inst || agentxx::plugin::PluginStringView::empty(toolName)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    std::string name = svToStr(toolName);
    auto        it   = std::find(
        entryOf(inst).permissions.tools.begin(),
        entryOf(inst).permissions.tools.end(),
        name
    );
    if (it == entryOf(inst).permissions.tools.end()) {
        return AGENTXX_RESULT_ERROR_NOT_FOUND;
    }
    entryOf(inst).permissions.tools.erase(it);
    // 中间件未加载时无声明可撤销 (禁用/卸载阶段始终调用本函数做收尾)
    if (auto* permission = permissionMiddleware()) {
        permission->unregisterToolPermission(name);
    }
    XX_LOGI("Plugin `{}` unregistered tool permission for `{}`", inst->name, name);
    return AGENTXX_RESULT_OK;
}

int PluginMount::checkPermissionPaths(
    PluginInstance*                 inst,
    int32_t                         scope,
    std::string_view                sessionId,
    const std::vector<std::string>& paths,
    std::vector<int32_t>&           outDecisions
) {
    if (!inst || paths.empty()) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    size_t permissionScope = 0;
    switch (scope) {
        case AGENTXX_PLUGIN_PERMISSION_SCOPE_READ:
            permissionScope
                = agentxx::middleware::PermissionMiddlewareHandle::FilesystemPermissionREAD;
            break;
        case AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE:
            permissionScope
                = agentxx::middleware::PermissionMiddlewareHandle::FilesystemPermissionWRITE;
            break;
        default:
            XX_LOGW(
                "Plugin `{}` check_paths: invalid scope {}",
                inst->name,
                static_cast<int>(scope)
            );
            return AGENTXX_RESULT_ERROR_ARG;
    }
    // 权限中间件未加载: 无规则可判定, 返回失败让调用方跳过过滤 (按原行为处理)
    auto* permission = permissionMiddleware();
    if (!permission) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    auto decisions = permission->decidePaths(paths, permissionScope, sessionId);
    outDecisions.clear();
    outDecisions.reserve(decisions.size());
    for (auto decision : decisions) {
        switch (decision) {
            case agentxx::middleware::PathDecision::Deny:
                outDecisions.push_back(AGENTXX_PLUGIN_PERMISSION_DECISION_DENY);
                break;
            case agentxx::middleware::PathDecision::Allow:
                outDecisions.push_back(AGENTXX_PLUGIN_PERMISSION_DECISION_ALLOW);
                break;
            case agentxx::middleware::PathDecision::Ask:
                outDecisions.push_back(AGENTXX_PLUGIN_PERMISSION_DECISION_ASK);
                break;
        }
    }
    return AGENTXX_RESULT_OK;
}

// =====================================================================
// 执行图节点类型注册 + 图定义读写 (插件 graph 接口表)
// =====================================================================

int PluginMount::registerGraphNodeType(
    PluginInstance*                       inst,
    const AgentxxPluginGraphNodeTypeSpec* spec
) {
    if (!inst || !spec || agentxx::plugin::PluginStringView::empty(spec->type)
        || !spec->run_start) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (!acceptsRegistration(inst)) {
        XX_LOGW(
            "Plugin `{}` registerGraphNodeType rejected: instance is closing or disabled",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto ctx = agent_.lock();
    if (!ctx || !ctx->graphRegistry) {
        XX_LOGW("Plugin `{}` register graph node type: graphRegistry not ready", inst->name);
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    std::string type{spec->type.data, spec->type.size};
    auto        shared = inst->self.lock();
    if (!shared) {
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto slotIt = graphTypeSlots_.find(type);
    if (slotIt == graphTypeSlots_.end()) {
        if (ctx->graphRegistry->contains_type(type)) {
            XX_LOGW(
                "Plugin `{}` graph node type `{}` conflicts with existing type",
                inst->name,
                type
            );
            return AGENTXX_RESULT_ERROR_CONFLICT;
        }
        slotIt = graphTypeSlots_.emplace(type, std::make_shared<GraphTypeSlot>()).first;
    }
    auto slot = slotIt->second;
    // GraphRegistry 不提供删除类型，slot 是同名类型的唯一间接层。
    // 活跃 slot 仍由另一实例占用时不能覆盖它，否则旧图节点和新插件会
    // 在同一个类型名下交叉运行。只有失效 slot 才允许被重载复用。
    const auto slotSnapshot = slot->snapshot();
    if (slotSnapshot.active && slotSnapshot.instance
        && slotSnapshot.instance.get() != shared.get()) {
        XX_LOGW(
            "Plugin `{}` graph node type `{}` is already active in another plugin",
            inst->name,
            type
        );
        return AGENTXX_RESULT_ERROR_NOT_OWNER;
    }
    // 记录注册 (卸载/禁用时清理; 注册表本身无法删除类型, 清理仅移出实例表,
    // 已编译 engine 不受影响 —— 节点工厂持有 weak_ptr, 实例释放后创建即失败)
    entryOf(inst).graph.nodes.erase(
        std::remove_if(
            entryOf(inst).graph.nodes.begin(),
            entryOf(inst).graph.nodes.end(),
            [&type](const Entry::GraphRecords::NodeRegistration& r) {
                return r.type == type;
            }
        ),
        entryOf(inst).graph.nodes.end()
    );
    entryOf(inst).graph.nodes.push_back(Entry::GraphRecords::NodeRegistration{
        type,
        spec->run_start,
        spec->run_cancel,
        spec->user_data,
        spec->config_schema_json.data
            ? std::string{spec->config_schema_json.data, spec->config_schema_json.size}
            : std::string{},
        slot,
    });
    auto&                          registration = entryOf(inst).graph.nodes.back();
    AgentxxPluginGraphNodeTypeSpec slotSpec{};
    slotSpec.type = agentxx::plugin::PluginStringView::from(
        registration.type.data(),
        registration.type.size()
    );
    slotSpec.run_start          = registration.run_start;
    slotSpec.run_cancel         = registration.run_cancel;
    slotSpec.user_data          = registration.user_data;
    slotSpec.config_schema_json = agentxx::plugin::PluginStringView::from(
        registration.config_schema_json.data(),
        registration.config_schema_json.size()
    );
    slot->activate(
        shared,
        slotSpec,
        inst->lifetime ? inst->lifetime->generation() : 0,
        entryOf(inst).mount.extensionRecordId
    );

    // 注册到 per-agent GraphRegistry: 工厂经 weak_ptr 保活, 实例释放后
    // create 抛错 (引擎不会在卸载后重新编译图, 防御性处理)
    if (!ctx->graphRegistry->contains_type(type)) {
        ctx->graphRegistry->register_type(
            type,
            [slot, type](
                const std::string& name,
                const neograph::json& config,
                const neograph::graph::NodeContext&
            ) {
                auto snapshot = slot->snapshot();
                if (!snapshot.active || !snapshot.instance || !snapshot.instance->enabled
                    || !snapshot.spec.run_start) {
                    throw std::runtime_error(
                        fmt::format("graph node type `{}`: plugin instance is unavailable", type)
                    );
                }
                return std::make_unique<PluginGraphNode>(
                    name,
                    config.dump(),
                    snapshot.instance,
                    snapshot.spec,
                    slot,
                    snapshot.generation
                );
            }
        );
    }
    XX_LOGI("Plugin `{}` registered graph node type `{}`", inst->name, type);
    extensionNoteRegistration(inst);
    return AGENTXX_RESULT_OK;
}

int PluginMount::unregisterGraphNodeType(PluginInstance* inst, PluginxxStringView type) {
    if (!inst || agentxx::plugin::PluginStringView::empty(type)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    std::string typeStr = svToStr(type);
    auto        it      = std::find_if(
        entryOf(inst).graph.nodes.begin(),
        entryOf(inst).graph.nodes.end(),
        [&typeStr](const Entry::GraphRecords::NodeRegistration& r) {
            return r.type == typeStr;
        }
    );
    if (it == entryOf(inst).graph.nodes.end()) {
        XX_LOGW(
            "Plugin `{}` unregister graph node type `{}` not owned by this plugin",
            inst->name,
            typeStr
        );
        return AGENTXX_RESULT_ERROR_NOT_OWNER;
    }
    if (it->slot) {
        it->slot->invalidate(inst);
    }
    entryOf(inst).graph.nodes.erase(it);
    // GraphRegistry 无删除 API: 仅移出实例注册表; 若引擎尚未编译 (插件加载
    // 阶段) 而类型已被替换/删除, 图编译引用该类型将失败 → 主程序回退默认图
    XX_LOGI("Plugin `{}` unregistered graph node type `{}`", inst->name, typeStr);
    return AGENTXX_RESULT_OK;
}

// =====================================================================
// agent 类型模板注册 (插件 agent_type 接口表)
// =====================================================================

int PluginMount::registerAgentType(PluginInstance* inst, const AgentxxPluginAgentTypeSpec* spec) {
    if (!inst || !spec || agentxx::plugin::PluginStringView::empty(&spec->name)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (!acceptsRegistration(inst)) {
        XX_LOGW(
            "Plugin `{}` registerAgentType rejected: instance is closing or disabled",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto ctx = agent_.lock();
    if (!ctx || !ctx->agentTypes) {
        XX_LOGW("Plugin `{}` register agent type: agent type registry not ready", inst->name);
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    agentxx::agent::AgentTypeSpec type;
    type.name = svToStr(&spec->name);
    if (!agentxx::agent::validateAgentTypeName(type.name, true)) {
        XX_LOGW(
            "Plugin `{}` register agent type `{}` rejected: name must be "
            "`plugin.<plugin name>.<name>`",
            inst->name,
            type.name
        );
        return AGENTXX_RESULT_ERROR_ARG;
    }
    type.depict       = svToStr(&spec->depict);
    type.systemPrompt = svToStr(&spec->system_prompt);
    type.owner        = inst->name;
    std::string err;
    if (!ctx->agentTypes->registerType(std::move(type), &err)) {
        XX_LOGW(
            "Plugin `{}` register agent type `{}` rejected: {}",
            inst->name,
            svToStr(&spec->name),
            err
        );
        return AGENTXX_RESULT_ERROR_CONFLICT;
    }
    auto& names = entryOf(inst).agentTypes.names;
    names.erase(std::remove(names.begin(), names.end(), svToStr(&spec->name)), names.end());
    names.push_back(svToStr(&spec->name));
    XX_LOGI("Plugin `{}` registered agent type `{}`", inst->name, names.back());
    extensionNoteRegistration(inst);
    return AGENTXX_RESULT_OK;
}

int PluginMount::unregisterAgentType(PluginInstance* inst, PluginxxStringView name) {
    if (!inst || agentxx::plugin::PluginStringView::empty(name)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    std::string nameStr = svToStr(&name);
    auto&       names   = entryOf(inst).agentTypes.names;
    auto        it      = std::find(names.begin(), names.end(), nameStr);
    if (it == names.end()) {
        XX_LOGW(
            "Plugin `{}` unregister agent type `{}` not owned by this plugin",
            inst->name,
            nameStr
        );
        return AGENTXX_RESULT_ERROR_NOT_OWNER;
    }
    if (auto ctx = agent_.lock(); ctx && ctx->agentTypes) {
        ctx->agentTypes->unregisterType(nameStr, inst->name);
    }
    names.erase(it);
    XX_LOGI("Plugin `{}` unregistered agent type `{}`", inst->name, nameStr);
    return AGENTXX_RESULT_OK;
}

std::string PluginMount::getGraphJson() {
    auto ctx = agent_.lock();
    if (!ctx) {
        return {};
    }
    return ctx->graphDefinitionJson.dump();
}

int PluginMount::setGraphJson(PluginInstance* inst, PluginxxStringView graph_json) {
    if (!inst || agentxx::plugin::PluginStringView::empty(graph_json)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    auto ctx = agent_.lock();
    if (!ctx) {
        return AGENTXX_RESULT_ERROR_STATE;
    }
    // 独占 slot: 图定义同时只允许一个插件实例占用。
    // 两个插件交替覆盖时, 任何一方卸载都无法判断该恢复成哪一份定义;
    // 因此先占用者继续修改, 后到者明确被拒绝 (而不是静默覆盖)。
    if (!graphDefinitionOwner_.empty() && graphDefinitionOwner_ != inst->name) {
        XX_LOGW(
            "Plugin `{}` set_graph_json rejected: graph definition is owned by plugin `{}` "
            "(unload/disable it first, or use hooks/tools instead of replacing the whole graph)",
            inst->name,
            graphDefinitionOwner_
        );
        return AGENTXX_RESULT_ERROR_NOT_OWNER;
    }
    try {
        auto j = utilxx_base::Json::parse(std::string_view{graph_json.data, graph_json.size});
        if (!j.is_object()) {
            XX_LOGW("Plugin `{}` set_graph_json: not a JSON object", inst->name);
            return AGENTXX_RESULT_ERROR_JSON;
        }
        if (graphDefinitionOwner_.empty()) {
            // 首次占用: 记住当前定义 (内置图或主程序/前一个占用者留下的定义),
            // 释放时恢复它 = "回到内置"
            graphDefinitionBase_              = ctx->graphDefinitionJson.dump();
            graphDefinitionBaseCaptured_      = true;
            graphDefinitionOwner_             = inst->name;
            entryOf(inst).graph.ownsDefinition = true;
        }
        ctx->graphDefinitionJson = agentxx::util::toNeographJson(j);
        XX_LOGI(
            "Plugin `{}` modified graph definition (slot owner: {})",
            inst->name,
            graphDefinitionOwner_
        );
        extensionNoteRegistration(inst);
        return AGENTXX_RESULT_OK;
    } catch (const std::exception& e) {
        XX_LOGW("Plugin `{}` set_graph_json parse failed: {}", inst->name, e.what());
        return AGENTXX_RESULT_ERROR_JSON;
    }
}

void PluginMount::releaseGraphDefinitionSlot(PluginInstance* inst) {
    if (!inst || graphDefinitionOwner_ != inst->name) {
        return;
    }
    auto ctx = agent_.lock();
    if (ctx && graphDefinitionBaseCaptured_) {
        try {
            auto base                = utilxx_base::Json::parse(graphDefinitionBase_);
            ctx->graphDefinitionJson = agentxx::util::toNeographJson(base);
            XX_LOGI(
                "Plugin `{}` released graph definition slot; restored the previous definition",
                inst->name
            );
        } catch (const std::exception& e) {
            XX_LOGW("Plugin `{}` restore graph definition failed: {}", inst->name, e.what());
        }
    }
    graphDefinitionOwner_.clear();
    if (auto* entry = findEntry(inst); entry != nullptr) {
        entry->graph.ownsDefinition = false;
    }
    graphDefinitionBase_.clear();
    graphDefinitionBaseCaptured_ = false;
}

PluginMount::RegistrationInventory PluginMount::registrationInventory(const PluginInstance& inst
) const {
    // 只统计"当前生效"的注册 (禁用/卸载后实例仍保留注册记录, 但那些记录不在
    // 主程序侧生效: 工具已被摘出注册表、广播订阅已退订、图节点 slot 已失效)。
    // 因此每一项都按"生效事实"取数, 而不是按记录条数。
    RegistrationInventory out;
    const auto*           entry = findEntry(&inst);
    if (entry == nullptr) {
        return out;
    }
    for (const auto& name : entry->tools.names) {
        if (toolRegistry() && toolRegistry()->contains(name)) {
            ++out.tools;
        }
    }
    out.permissionTools    = entry->permissions.tools.size();
    out.eventSubscriptions = inst.subscriptions.size();

    for (const auto& graph : entry->graph.nodes) {
        if (graph.slot && graph.slot->snapshot().active) {
            ++out.graphNodeTypes;
        }
    }
    if (auto ctx = agent_.lock(); ctx && ctx->agentTypes) {
        for (const auto& name : entry->agentTypes.names) {
            const auto* typeSpec = ctx->agentTypes->find(name);
            if (typeSpec != nullptr && typeSpec->owner == inst.name) {
                ++out.agentTypes;
            }
        }
    }
    for (const auto& cap : inst.capabilityRegistrations) {
        auto host = host_.lock();
        if (host && host->hasCapability(cap.name) > 0) {
            ++out.capabilities;
        }
    }
    // 提示词键: 只数"该 owner 有存活贡献"的键 (禁用/卸载时贡献已被删除)
    for (const auto& [key, state] : promptKeys_) {
        (void)key;
        if (state.contributions.find(inst.name) != state.contributions.end()) {
            ++out.promptKeys;
        }
    }
    // 清单/运行时资源: 应用器在禁用时摘生效、保留记录, 因此只在启用状态下计数
    if (inst.enabled) {
        if (auto ctx = agent_.lock()) {
            if (ctx->resourceApplier) {
                const auto owned  = ctx->resourceApplier->ownedBy(inst.name);
                out.skillDirs     = owned.skillDirs.size();
                out.memoryFiles   = owned.memoryFiles.size();
                out.mcpNamespaces = owned.mcpNamespaces.size();
            }
        }
    }
    out.ownsGraphDefinition
        = (!graphDefinitionOwner_.empty() && graphDefinitionOwner_ == inst.name);

    return out;
}

} // namespace plugin
} // namespace agentxx
