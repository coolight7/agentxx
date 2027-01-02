#pragma once

/// 插件接口表实现的公共前置与跨文件辅助
///
/// `plugin_manager_vtable.cpp` 按接口表拆成多个文件后, 主程序控制块解析、作用域校验、
/// 异步表调用的公共封装与各接口表的取用函数都经这里共享。函数全部 `inline`,
/// 没有跨文件的静态状态。
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/plugin_framework.h"
#include "agentxx/plugin/plugin_interfaces.h"
#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace agentxx {
namespace plugin {
using HostCall = PluginHostCall<PluginInstance, PluginManager>;

/// 解析主程序控制块，并持有实例/管理器强引用与 admission lease。
///
/// - 实例已卸载/已关闭，或传入的 host 指针不是本主程序发放的视图 -> 返回空上下文
///   （实例与管理器均为 nullptr），入口按失败返回，不访问已释放对象，也不会把
///   调用转交给后来加载的同名实例；
/// - `allowClosing=true` 用于只读查询：关闭过程中仍允许执行（lease 保证卸载会
///   等它返回）。注册、投递新工作等入口必须用默认值，Closing/Disabled 后拒绝；
/// - 返回的上下文按值捕获进投递闭包后，卸载的 idle 等待会覆盖"已排队但尚未在
///   IO 线程执行"的阶段（租约随闭包活到操作结束，见 [pluginxx::startTableOp]）。
inline HostCall enterHost(const PluginxxHost* host, bool allowClosing = false) {
    return enterPluginHost<PluginInstance, PluginManager>(host, allowClosing);
}

/// 校验作用域引用 (agent 级接口的公共门槛)
/// - 引用为空 / 长度不足 / id 不匹配 / seq 不匹配 → false
/// - 本主程序当前是一份管理器服务一个 agent, 所以只有一份可命中的引用
/// - 失败记一条警告: 带插件给的 `agent_id` / `seq` 与本程序期望的值, 便于定位
///   "在 start 里注册"或"旧引用"这类错误
inline bool scopeOk(const PluginManager* mgr, const PluginxxScopeRef* agent) {
    if (mgr != nullptr && mgr->mountOf(agent) != nullptr) {
        return true;
    }
    std::string expected;
    if (mgr != nullptr) {
        for (const auto& mount : mgr->mounts()) {
            if (!mount) {
                continue;
            }
            if (!expected.empty()) {
                expected += ", ";
            }
            expected += mount->agentId() + "#" + std::to_string(mount->mountSeq());
        }
    }
    std::string gotId;
    uint64_t    gotSeq = 0;
    if (pluginxx_scope_ref_ok(agent) && agent != nullptr) {
        if (agent->id.data != nullptr && agent->id.size > 0) {
            gotId.assign(agent->id.data, static_cast<size_t>(agent->id.size));
        }
        gotSeq = agent->seq;
    }
    XX_LOGW(
        "invalid agent reference (got agent_id=`{}` seq={}; mounts of this program: {}); "
        "call agent-level interfaces inside the plugin's mount callback with the reference of that mount",
        gotId.empty() ? std::string{"<empty>"} : gotId,
        gotSeq,
        expected.empty() ? std::string{"<none>"} : expected
    );
    return false;
}

/// 把作用域引用解析成挂载 (须在 IO 线程调用: 挂载表只在主程序 IO 线程变动)
inline PluginMount* mountIn(const PluginManager* mgr, const PluginxxScopeRef* agent) {
    return mgr == nullptr ? nullptr : mgr->mountOf(agent);
}

/// 注册类入口解析失败时的统一返回值
inline int32_t noAgent() {
    return AGENTXX_RESULT_ERROR_NO_AGENT;
}

/// 解析挂载并执行; 解析失败时返回 `fail` 给出的失败值
/// - 注册类传 [noAgent] (`AGENTXX_RESULT_ERROR_NO_AGENT`)
/// - 读取类传 `-1` / 空串 / 空句柄 (与"引用无效"的既有约定一致)
template<typename Fail, typename Fn>
inline auto mountCall(const PluginManager* mgr, const PluginxxScopeRef* agent, Fail&& fail, Fn&& fn)
    -> decltype(fn(std::declval<PluginMount&>())) {
    auto* mount = mountIn(mgr, agent);
    if (mount == nullptr) {
        return fail();
    }
    return fn(*mount);
}

/// 异步表调用的公共封装 (约定见 pluginxx/host/table_op.h 与 plugin_api.h 文件头)
///
/// - 入口只做"解析上下文 + 交给 [startTableOp]": 参数与作用域校验由 `work` 自己做
///   (失败抛 [TableOpError], 经回调按 FAILED 交回);
/// - `allowClosing=true` 用于只读查询 (关闭中仍可查), 写入口用默认值;
/// - `work` 在自己的 IO 线程执行, 调用方本来就在 IO 线程时内联执行 —— 所以
///   "注册完立刻可见"的顺序与同步调用一致。
template<bool AllowClosing = false, typename Fn>
inline PluginxxOperatorHandle* asyncTableCall(
    const PluginxxHost*      host,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out,
    std::string              label,
    Fn&&                     work
) {
    auto call = enterHost(host, AllowClosing);
    if (!call.ok()) {
        setTableOpError(error_out, "plugin runtime is unavailable");
        return nullptr;
    }
    auto keep = call;
    return startTableOp(
        keep.manager(),
        cb,
        ud,
        error_out,
        std::move(label),
        [keep, work = std::forward<Fn>(work)]() mutable -> std::string {
            return work(keep.instance(), keep.manager());
        }
    );
}

/// 作用域引用的自持拷贝 (跨线程投递用)
///
/// 插件传来的 `PluginxxScopeRef` 中 `id` 是**借用视图**, 指向调用方的内存; 请求排到
/// 自己的 IO 线程之后那些内存可能已经不存在, 所以投递前先把 id 字节拷一份。
struct ScopeRefKeep {
    std::string id;
    uint64_t    seq   = 0;
    bool        valid = false;

    explicit ScopeRefKeep(const PluginxxScopeRef* ref) {
        if (!pluginxx_scope_ref_ok(ref)) {
            return;
        }
        valid = true;
        if (ref->id.data != nullptr && ref->id.size > 0) {
            id.assign(ref->id.data, static_cast<size_t>(ref->id.size));
        }
        seq = ref->seq;
    }

    /// 重建一份引用 (指向本对象内部, 只能在本次调用期间使用)
    PluginxxScopeRef ref() const {
        PluginxxScopeRef out{};
        out.struct_size = static_cast<uint32_t>(sizeof(PluginxxScopeRef));
        out.flags       = 0;
        out.id          = PluginxxStringView{id.data(), static_cast<uint64_t>(id.size())};
        out.seq         = seq;
        return out;
    }
};

/// 带作用域校验的异步表调用
///
/// - 引用的**形状**无效 (空指针 / `id` 为空 / `struct_size` 越界) 属于**未受理**:
///   只检查字段, 任意线程都能判, 所以同步返回 NULL + `error_out`;
/// - 引用指向的挂载是否存在、序号是否过期, 要读本管理器的挂载表, 只能在 IO 线程上判,
///   因此这两种情况按"受理后失败"交回 (`payload` 给原因), 调用方从 `status` 看结论。
template<bool AllowClosing = false, typename Fn>
inline PluginxxOperatorHandle* asyncScopedTableCall(
    const PluginxxHost*      host,
    const PluginxxScopeRef*  agent,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out,
    std::string              label,
    Fn&&                     work
) {
    ScopeRefKeep scope{agent};
    if (!scope.valid) {
        setTableOpError(error_out, "agent reference is invalid");
        return nullptr;
    }
    return asyncTableCall<AllowClosing>(
        host,
        cb,
        ud,
        error_out,
        std::move(label),
        [scope, work = std::forward<Fn>(work)](
            PluginInstance* inst,
            PluginManager*  mgr
        ) -> std::string {
            auto ref = scope.ref();
            if (!scopeOk(mgr, &ref)) {
                throw TableOpError("agent reference is invalid");
            }
            return work(inst, mgr, static_cast<const PluginxxScopeRef&>(ref));
        }
    );
}

/// 需要等协程结果的表操作
///
/// 与 [startTableOp] 是同一套完成通道 (`OpCore`), 差别只在工作体要挂起等协程:
/// - 受理阶段在调用线程做: 校验引用形状、取实例上下文、建 OpCore 并登记完成回调;
/// - 之后投递到主程序 IO 线程: 复核作用域引用并启动协程 `work`;
/// - 协程结束时用 `onDoneCore` 交回结果 (成功带 payload 文本, 异常按失败带原因)。
///
/// 引用指向的挂载是否存在、序号是否过期只能在 IO 线程判, 因此这两种情况按
/// "受理后失败" 交回 (与 [asyncScopedTableCall] 一致)。
///
/// 协程运行期间只强引用实例与管理器 (不放 admission lease): 卸载不必等一次长
/// 会话跑完; 完成回调仍由 `callbackOwner` 投回插件执行线程并取执行 lease。
template<typename Work>
PluginxxOperatorHandle* deferredScopedTableCall(
    const PluginxxHost*      host,
    const PluginxxScopeRef*  agent,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out,
    std::string              label,
    Work&&                   work
) {
    ScopeRefKeep scope{agent};
    if (!scope.valid) {
        setTableOpError(error_out, "agent reference is invalid");
        return nullptr;
    }
    auto call = enterHost(host);
    if (!call.ok()) {
        setTableOpError(error_out, "plugin runtime is unavailable");
        return nullptr;
    }
    auto ex = call.manager()->ioExecutor();
    if (!ex) {
        setTableOpError(error_out, "plugin runtime has no IO executor");
        return nullptr;
    }
    std::shared_ptr<OpCore> core;
    try {
        core = OpCore::createDetached(call.manager()->runtime(), label, call.inst);
        core->setCallback(cb, ud);
        core->accept();
    } catch (const std::exception& e) {
        setTableOpError(error_out, e.what());
        return nullptr;
    } catch (...) {
        setTableOpError(error_out, "plugin operation could not be accepted");
        return nullptr;
    }
    auto handle = core->handle();
    auto inst   = call.inst;
    auto mgr    = call.mgr;
    try {
        call.manager()->postToIo(
            [mgr, inst, core, scope, ex, work = std::forward<Work>(work)]() mutable {
                auto ref = scope.ref();
                if (!scopeOk(mgr.get(), &ref)) {
                    core->pluginFailure("agent reference is invalid");
                    return;
                }
                asio::co_spawn(
                    ex,
                    [mgr, inst, core, scope, work = std::move(work)]() mutable
                        -> asio::awaitable<void> {
                        int32_t     status = PLUGINXX_OPERATOR_OK;
                        std::string payload;
                        try {
                            auto ref = scope.ref();
                            payload  = co_await work(*mgr, ref);
                        } catch (const std::exception& e) {
                            status  = PLUGINXX_OPERATOR_FAILED;
                            payload = e.what();
                        } catch (...) {
                            status  = PLUGINXX_OPERATOR_FAILED;
                            payload = "plugin operation failed unexpectedly";
                        }
                        const PluginxxStringView view{
                            payload.data(),
                            static_cast<uint64_t>(payload.size())
                        };
                        OpCore::onDoneCore(core.get(), status, &view);
                        co_return;
                    },
                    [core](std::exception_ptr ep) {
                        if (!ep) {
                            return;
                        }
                        agentxx::util::catchError(
                            [&]() {
                                std::rethrow_exception(ep);
                            },
                            [&](std::string errmsg) {
                                core->pluginFailure(errmsg);
                            }
                        );
                    }
                );
            }
        );
    } catch (const std::exception& e) {
        core->reject();
        setTableOpError(error_out, e.what());
        return nullptr;
    } catch (...) {
        core->reject();
        setTableOpError(error_out, "plugin runtime IO executor is stopped");
        return nullptr;
    }
    return handle;
}

/// 只读查询类异步入口: 工作体返回文本, 作为 `payload` 交回
///
/// 旧版用"返回值 + 出参串"表达的两件事在这里统一: 空文本 = 没有结果,
/// 按失败交回 (与旧 `ERROR_NOT_FOUND` 一致)。查询允许实例关闭中调用 (收尾时工具仍可能在跑)。
template<typename Fn>
inline PluginxxOperatorHandle* asyncQueryCall(
    const PluginxxHost*      host,
    const PluginxxScopeRef*  agent,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out,
    std::string              label,
    Fn&&                     work
) {
    return asyncScopedTableCall</*AllowClosing=*/true>(
        host,
        agent,
        cb,
        ud,
        error_out,
        std::move(label),
        [work = std::forward<Fn>(work)](
            PluginInstance*         inst,
            PluginManager*          mgr,
            const PluginxxScopeRef& ref
        ) -> std::string {
            auto text = work(inst, mgr, ref);
            if (text.empty()) {
                throw TableOpError("no result");
            }
            return text;
        }
    );
}

/// 主程序堆字符串 → std::string (同时释放)
inline std::string takePluginString(PluginxxString& s) {
    std::string out;
    if (s.data != nullptr) {
        out.assign(s.data, static_cast<size_t>(s.size));
        hostMemoryFree(s.data);
        s = PluginxxString{};
    }
    return out;
}

/// 工作体里取挂载: 作用域校验已由 asyncScopedTableCall 完成, 这里只做防御
inline PluginMount& mountOfOrThrow(
    PluginManager*          mgr,
    const PluginxxScopeRef& ref,
    std::string_view        label
) {
    auto* mount = mountIn(mgr, &ref);
    if (mount == nullptr) {
        throw TableOpError(fmt::format("{}: agent reference is invalid", label));
    }
    return *mount;
}

// 各接口表 (定义在各表的实现文件); `xx_query_interface` 按 IID 取指针
const AgentxxPluginMountInterface*      vtableMountInterface();
const AgentxxPluginToolsInterface*      vtableToolsInterface();
const AgentxxPluginPermissionInterface* vtablePermissionInterface();
const AgentxxPluginSessionInterface*    vtableSessionInterface();
const AgentxxPluginPromptInterface*     vtablePromptInterface();
const AgentxxPluginResourcesInterface*  vtableResourcesInterface();
const AgentxxPluginModelInterface*      vtableModelInterface();
const AgentxxPluginGraphInterface*      vtableGraphInterface();
const AgentxxPluginRuntimeInterface*    vtableRuntimeInterface();
const AgentxxPluginAgentTypeInterface*  vtableAgentTypeInterface();
const PluginxxNetInterface*             vtableNetInterface();
const AgentxxPluginControlInterface*    vtableControlInterface();

} // namespace plugin
} // namespace agentxx
