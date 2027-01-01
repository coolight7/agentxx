/// 命令接口表 (agentxx.agent.control)
///
/// 三个成员: 注册 / 注销 / 调用。本文件只做参数形状校验与异步操作的受理;
/// 命令表、命令条目的建立与调用全部经 [PluginCommandPort] 交给控制面实现
/// (插件模块不直接依赖控制面头文件)。
#include "plugin_vtable_common.h"

#include "agentxx/plugin/plugin_command_port.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include <memory>

namespace agentxx {
namespace plugin {

/// 注册内容的自持拷贝 (字符串视图只在调用期间有效)
struct CommandSpecKeep {
    AgentxxPluginCommandSpec spec{};
    std::string              name;
    std::string              summary;
    std::string              paramsJson;
    std::string              targetJson;

    explicit CommandSpecKeep(const AgentxxPluginCommandSpec& src) :
        spec(src),
        name(svToStr(src.name)),
        summary(svToStr(src.summary)),
        paramsJson(svToStr(src.params_json)),
        targetJson(svToStr(src.target_json)) {
        spec.name        = agentxx::plugin::PluginStringView::from(name);
        spec.summary     = agentxx::plugin::PluginStringView::from(summary);
        spec.params_json = agentxx::plugin::PluginStringView::from(paramsJson);
        spec.target_json = agentxx::plugin::PluginStringView::from(targetJson);
    }
};

static PluginxxOperatorHandle* PLUGINXX_CALL xx_control_register_command(
    const PluginxxHost*             host,
    const PluginxxScopeRef*         agent,
    const AgentxxPluginCommandSpec* spec,
    PluginxxOperatorCallback        cb,
    void*                           ud,
    PluginxxString*                 error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (spec == nullptr || agentxx::plugin::PluginStringView::empty(&spec->name)) {
            setTableOpError(error_out, "register_command: spec and name are required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        if (!specSizeOk<AgentxxPluginCommandSpec>(spec->struct_size)) {
            setTableOpError(error_out, "register_command: spec.struct_size is invalid");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto keep = std::make_shared<CommandSpecKeep>(*spec);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "control.register_command",
            [keep](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                auto& mount = mountOfOrThrow(mgr, ref, "control.register_command");
                auto  port  = mgr->commandPort();
                if (!port) {
                    throw TableOpError("本 agent 没有控制面: 无法注册命令");
                }
                auto error = port->registerCommand(mount, *inst, keep->spec);
                if (!error.empty()) {
                    throw TableOpError(error);
                }
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_control_unregister_command(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* name,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(name)) {
            setTableOpError(error_out, "unregister_command: name is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto wanted = svToStr(name);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "control.unregister_command",
            [wanted](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                auto& mount = mountOfOrThrow(mgr, ref, "control.unregister_command");
                auto  port  = mgr->commandPort();
                if (!port) {
                    throw TableOpError("本 agent 没有控制面: 无法注销命令");
                }
                auto error = port->unregisterCommand(mount, *inst, wanted);
                if (!error.empty()) {
                    throw TableOpError(error);
                }
                return std::string{};
            }
        );
    });
}

/// 调用一条命令: 自己建 `OpCore` 并在命令协程结束时完成它
///
/// 为什么不用 `startTableOp`: 那个入口只在工作体**返回**时完成一次, 而命令要等
/// 协程跑完 (可能很久, `input.send` 还要等一整轮)。这里用同一套 `OpCore` 完成通道:
/// 受理时先登记回调, 命令协程结束时 `onDoneCore` 把结果交回插件线程。
static PluginxxOperatorHandle* PLUGINXX_CALL xx_control_call_command(
    const PluginxxHost*                host,
    const PluginxxScopeRef*            agent,
    const AgentxxPluginCommandRequest* request,
    AgentxxPluginCommandCallback       cb,
    void*                              ud,
    PluginxxString*                    error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (request == nullptr) {
            setTableOpError(error_out, "call_command: request is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        ScopeRefKeep scope{agent};
        if (!scope.valid) {
            setTableOpError(error_out, "call_command: agent reference is invalid");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto call = enterHost(host);
        if (!call.ok()) {
            setTableOpError(error_out, "plugin runtime is unavailable");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        PluginCommandRequest req;
        req.cmd       = svToStr(request->cmd);
        req.argsJson  = svToStr(request->args_json);
        req.uri       = svToStr(request->uri);
        req.argvJson  = svToStr(request->argv_json);
        req.sessionId = svToStr(request->session_id);
        req.timeoutMs = request->timeout_ms;
        if (req.cmd.empty() && req.uri.empty() && req.argvJson.empty()) {
            setTableOpError(error_out, "call_command: cmd / uri / argv_json 需要一个");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto&                   runtime = call.manager()->runtime();
        std::shared_ptr<OpCore> core;
        try {
            core = OpCore::createDetached(runtime, "control.call_command");
            core->accept();
        } catch (const std::exception& e) {
            setTableOpError(error_out, e.what());
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        // 完成回调: 命令协程结束时由 `onDoneCore` 经这条处理器交回插件线程
        // - 捕获上下文对象: 其中的实例/管理器强引用与 admission lease 覆盖排队到
        //   IO 线程执行前的这段, 卸载会等这条调用结束
        auto keep = call;
        core->setCompletionHandler([cb, ud](int32_t status, std::string_view payload, std::string_view) {
            if (cb == nullptr) {
                return;
            }
            const PluginxxStringView view{payload.data(), static_cast<uint64_t>(payload.size())};
            cb(ud, status, &view);
        });

        auto handle = core->handle();
        auto mgr    = keep.mgr;
        auto ex     = mgr ? mgr->ioExecutor() : asio::any_io_executor{};
        if (!ex) {
            setTableOpError(error_out, "call_command: plugin runtime has no IO executor");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        asio::post(
            ex,
            [core, keep, scope, ex, req = std::move(req)]() mutable {
                auto mgr  = keep.mgr.get();
                auto inst = keep.inst.get();
                if (!mgr || !inst) {
                    core->pluginFailure("call_command: plugin runtime is unavailable");
                    return;
                }
                auto ref = scope.ref();
                if (!scopeOk(mgr, &ref)) {
                    core->pluginFailure("call_command: agent reference is invalid");
                    return;
                }
                PluginMount* mount = nullptr;
                try {
                    mount = &mountOfOrThrow(mgr, ref, "control.call_command");
                } catch (const std::exception& e) {
                    core->pluginFailure(e.what());
                    return;
                }
                auto port = mgr->commandPort();
                if (!port) {
                    core->pluginFailure("本 agent 没有控制面: 无法调用命令");
                    return;
                }
                auto started = port->callCommand(*mount, *inst, *mgr, req);
                if (started.kind == PluginCommandCallStart::Kind::Failed) {
                    core->pluginFailure(started.text);
                    return;
                }
                if (started.kind == PluginCommandCallStart::Kind::InvalidRequest) {
                    PluginxxStringView view{started.text.data(),
                                            static_cast<uint64_t>(started.text.size())};
                    core->onDoneCore(core.get(), PLUGINXX_OPERATOR_FAILED, &view);
                    return;
                }
                auto done = [core](std::string text) mutable {
                    if (text.empty()) {
                        core->onDoneCore(core.get(), PLUGINXX_OPERATOR_OK, nullptr);
                        return;
                    }
                    PluginxxStringView view{text.data(), static_cast<uint64_t>(text.size())};
                    core->onDoneCore(core.get(), PLUGINXX_OPERATOR_OK, &view);
                };
                auto run = std::move(started.run);
                asio::co_spawn(
                    ex,
                    [run = std::move(run), done = std::move(done)]() mutable
                        -> asio::awaitable<void> {
                        auto envelope = co_await run();
                        done(std::move(envelope));
                    },
                    asio::detached
                );
            }
        );
        return handle;
    });
}

static const AgentxxPluginControlInterface g_interfaceControl = {
    /* version */ AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL_VERSION,
    /* struct_size */ sizeof(AgentxxPluginControlInterface),
    /* register_command */ xx_control_register_command,
    /* unregister_command */ xx_control_unregister_command,
    /* call_command */ xx_control_call_command,
};

const AgentxxPluginControlInterface* vtableControlInterface() {
    return &g_interfaceControl;
}

} // namespace plugin
} // namespace agentxx
