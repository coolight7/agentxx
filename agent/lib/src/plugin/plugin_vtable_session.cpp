/// 会话接口表 (agentxx.agent.session)
#include "plugin_vtable_common.h"

#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include <memory>

namespace agentxx {
namespace plugin {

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
                            payload = "plugin session operation failed unexpectedly";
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

static PluginxxOperatorHandle* PLUGINXX_CALL xx_get_share_store(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* ns,
    int64_t                   id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(session_id)) {
            setTableOpError(error_out, "get_share_store: session id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        // 入参视图只在本次调用有效: 投递到 IO 线程前先拷成自己的字符串
        auto sid    = svToStr(session_id);
        auto nsText = svToStr(ns);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.get_share_store",
            [sid, nsText, id](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                auto text = mountCall(
                    mgr,
                    &ref,
                    [] { return PluginxxString{}; },
                    [inst, &sid, &nsText, id](PluginMount& mount) {
                        return mount.getShareStore(
                            inst,
                            PluginxxStringView{sid.data(), sid.size()},
                            nsText,
                            id
                        );
                    }
                );
                auto out = takePluginString(text);
                if (out.empty()) {
                    throw TableOpError(fmt::format(
                        "share_store entry {}:{} not found",
                        nsText.empty() ? "tool" : nsText,
                        id
                    ));
                }
                return out;
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_add_share_store(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* ns,
    const PluginxxStringView* content,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (!content) {
            setTableOpError(error_out, "add_share_store: content is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto sid     = svToStr(session_id);
        auto nsText  = svToStr(ns);
        auto payload = svToStr(content);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.add_share_store",
            [sid, nsText, payload](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                const auto id = mountCall(
                    mgr,
                    &ref,
                    [] { return int64_t{-1}; },
                    [inst, &sid, &nsText, &payload](PluginMount& mount) {
                        return mount.addShareStore(
                            inst,
                            PluginxxStringView{sid.data(), sid.size()},
                            nsText,
                            PluginxxStringView{payload.data(), payload.size()}
                        );
                    }
                );
                if (id < 0) {
                    throw TableOpError("share_store entry could not be written");
                }
                return std::to_string(id);
            }
        );
    });
}

// =====================================================================
// 接口表: 会话访问的追加成员 (v3: 工作目录 / 取消查询)
// =====================================================================

/// `agentxx.agent.session.get_session_work_dir` (**异步**)
/// - `agent` 必须有效 (引用无效按 FAILED 交回并记一条警告)
/// - `session_id` 可为空: 空 = 取解析后的默认会话工作目录
static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_work_dir(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto sid = svToStr(session_id);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.get_session_work_dir",
            [sid](
                PluginInstance*,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                return mgr->sessionWorkDir(&ref, sid);
            }
        );
    });
}

/// `agentxx.agent.session.get_session_temp_dir` (**异步**; 会话临时目录)
/// - `agent` 必须有效 (引用无效按 FAILED 交回并记一条警告)
/// - `session_id` 可为空: 空 id 的目录段记为 `default`
/// - 只拼路径不建目录: 调用方自己建父目录
static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_temp_dir(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto sid = svToStr(session_id);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.get_session_temp_dir",
            [sid](
                PluginInstance*,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                return mgr->sessionTempDir(&ref, sid);
            }
        );
    });
}

/// `agentxx.agent.session.is_canceled`
/// - `agent` 必须有效: 引用无效返回 0 (未取消) 并记一条警告
/// - 只是主动查询: 权威的取消通知始终是取消回调
/// - **不阻塞调用线程**: 读主程序维护的取消快照 (`SessionCancelSnapshot`),
///   因此插件线程 / JS 线程可直接调用 (旧实现同步等一次 IO)
static int32_t PLUGINXX_CALL xx_session_Canceled(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* thread_id
) {
    return agentxx::plugin::guardVtableCall<int32_t>(0, [&]() -> int32_t {
        auto call = enterHost(host, /*allowClosing=*/true);
        auto mgr  = call.manager();
        auto inst = call.instance();
        if (!mgr || !inst || agentxx::plugin::PluginStringView::empty(thread_id)) {
            return 0;
        }
        const auto tid = svToStr(*thread_id);
        return mgr->isSessionCanceled(agent, tid) ? 1 : 0;
    });
}

// =====================================================================
// 接口表: 会话消息 (展示历史 / LLM 上下文; agentxx.agent.session v5)
//
// 十个成员分两组 (view / llm), 每组 get/count/set/append/update。工作体都在管理器
// 的 io 线程执行 (与会话的 assertIoThread 约束一致), 入参 JSON 先按值拷进来 ——
// 插件给的视图只在本次调用期间有效。
// =====================================================================


static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_get_view_messages(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(session_id)) {
            setTableOpError(error_out, "get_view_messages: session id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto sid = svToStr(session_id);
        return asyncQueryCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.get_view_messages",
            [sid](
                PluginInstance*,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                auto& mount = mountOfOrThrow(mgr, ref, "get_view_messages");
                auto  raw   = mount.getViewMessages(
                    PluginxxStringView{sid.data(), static_cast<uint64_t>(sid.size())}
                );
                return takePluginString(raw);
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_count_view_messages(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(session_id)) {
            setTableOpError(error_out, "count_view_messages: session id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto sid = svToStr(session_id);
        return asyncQueryCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.count_view_messages",
            [sid](
                PluginInstance*,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                auto& mount = mountOfOrThrow(mgr, ref, "count_view_messages");
                const auto count = mount.countViewMessages(
                    PluginxxStringView{sid.data(), static_cast<uint64_t>(sid.size())}
                );
                if (count < 0) {
                    throw TableOpError(fmt::format("count_view_messages: session '{}' not found", sid));
                }
                return std::to_string(count);
            }
        );
    });
}

/// set/append/update 三组的公共封装 (都带 messages_json)
template<typename Fn>
static PluginxxOperatorHandle* sessionMessageWriteCall(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* messages_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out,
    std::string               label,
    Fn&&                      work
) {
    if (agentxx::plugin::PluginStringView::empty(session_id)) {
        setTableOpError(error_out, label + ": session id is required");
        return static_cast<PluginxxOperatorHandle*>(nullptr);
    }
    if (agentxx::plugin::PluginStringView::empty(messages_json)) {
        setTableOpError(error_out, label + ": messages_json is required");
        return static_cast<PluginxxOperatorHandle*>(nullptr);
    }
    auto sid  = svToStr(session_id);
    auto body = svToStr(messages_json);
    return asyncScopedTableCall<false>(
        host,
        agent,
        cb,
        ud,
        error_out,
        std::move(label),
        [sid, body, work = std::forward<Fn>(work)](
            PluginInstance*,
            PluginManager*          mgr,
            const PluginxxScopeRef& ref
        ) -> std::string {
            return work(mountOfOrThrow(mgr, ref, "session message write"), sid, body);
        }
    );
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_set_view_messages(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* messages_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return sessionMessageWriteCall(
            host,
            agent,
            session_id,
            messages_json,
            cb,
            ud,
            error_out,
            "session.set_view_messages",
            [](PluginMount& mount, const std::string& sid, const std::string& body) {
                return mount.setViewMessages(
                    PluginxxStringView{sid.data(), static_cast<uint64_t>(sid.size())},
                    body
                );
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_append_view_messages(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* messages_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return sessionMessageWriteCall(
            host,
            agent,
            session_id,
            messages_json,
            cb,
            ud,
            error_out,
            "session.append_view_messages",
            [](PluginMount& mount, const std::string& sid, const std::string& body) {
                return mount.appendViewMessages(
                    PluginxxStringView{sid.data(), static_cast<uint64_t>(sid.size())},
                    body
                );
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_update_view_messages(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* messages_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return sessionMessageWriteCall(
            host,
            agent,
            session_id,
            messages_json,
            cb,
            ud,
            error_out,
            "session.update_view_messages",
            [](PluginMount& mount, const std::string& sid, const std::string& body) {
                return mount.updateViewMessages(
                    PluginxxStringView{sid.data(), static_cast<uint64_t>(sid.size())},
                    body
                );
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_get_llm_messages(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(session_id)) {
            setTableOpError(error_out, "get_llm_messages: session id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto sid = svToStr(session_id);
        return asyncQueryCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.get_llm_messages",
            [sid](
                PluginInstance*,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                auto& mount = mountOfOrThrow(mgr, ref, "get_llm_messages");
                auto  raw   = mount.getLlmMessages(
                    PluginxxStringView{sid.data(), static_cast<uint64_t>(sid.size())}
                );
                return takePluginString(raw);
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_count_llm_messages(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(session_id)) {
            setTableOpError(error_out, "count_llm_messages: session id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto sid = svToStr(session_id);
        return asyncQueryCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.count_llm_messages",
            [sid](
                PluginInstance*,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                auto& mount = mountOfOrThrow(mgr, ref, "count_llm_messages");
                const auto count = mount.countLlmMessages(
                    PluginxxStringView{sid.data(), static_cast<uint64_t>(sid.size())}
                );
                if (count < 0) {
                    throw TableOpError(fmt::format("count_llm_messages: session '{}' not found", sid));
                }
                return std::to_string(count);
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_set_llm_messages(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* messages_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return sessionMessageWriteCall(
            host,
            agent,
            session_id,
            messages_json,
            cb,
            ud,
            error_out,
            "session.set_llm_messages",
            [](PluginMount& mount, const std::string& sid, const std::string& body) {
                return mount.setLlmMessages(
                    PluginxxStringView{sid.data(), static_cast<uint64_t>(sid.size())},
                    body
                );
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_append_llm_messages(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* messages_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return sessionMessageWriteCall(
            host,
            agent,
            session_id,
            messages_json,
            cb,
            ud,
            error_out,
            "session.append_llm_messages",
            [](PluginMount& mount, const std::string& sid, const std::string& body) {
                return mount.appendLlmMessages(
                    PluginxxStringView{sid.data(), static_cast<uint64_t>(sid.size())},
                    body
                );
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_update_llm_messages(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* messages_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return sessionMessageWriteCall(
            host,
            agent,
            session_id,
            messages_json,
            cb,
            ud,
            error_out,
            "session.update_llm_messages",
            [](PluginMount& mount, const std::string& sid, const std::string& body) {
                return mount.updateLlmMessages(
                    PluginxxStringView{sid.data(), static_cast<uint64_t>(sid.size())},
                    body
                );
            }
        );
    });
}

// =====================================================================
// 接口表: 会话控制 (agentxx.agent.session v8 追加; 读取须用 interfaceHas)
// =====================================================================

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_list_sessions(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* params_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto params = svToStr(params_json);
        return deferredScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.list_sessions",
            [params = std::move(params)](
                PluginManager&          mgr,
                const PluginxxScopeRef& ref
            ) -> asio::awaitable<std::string> {
                co_return co_await mgr.sessionList(&ref, params);
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_focus_session(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(session_id)) {
            setTableOpError(error_out, "focus_session: session id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto sid = svToStr(session_id);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.focus_session",
            [sid](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                mgr->sessionFocus(inst, &ref, sid, /*focus=*/true);
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_unfocus_session(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(session_id)) {
            setTableOpError(error_out, "unfocus_session: session id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto sid = svToStr(session_id);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.unfocus_session",
            [sid](
                PluginInstance*         inst,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                mgr->sessionFocus(inst, &ref, sid, /*focus=*/false);
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_submit_input(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    const PluginxxStringView* input_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(session_id)) {
            setTableOpError(error_out, "submit_input: session id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        if (agentxx::plugin::PluginStringView::empty(input_json)) {
            setTableOpError(error_out, "submit_input: input_json is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto sid   = svToStr(session_id);
        auto input = svToStr(input_json);
        return deferredScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.submit_input",
            [sid, input = std::move(input)](
                PluginManager&          mgr,
                const PluginxxScopeRef& ref
            ) -> asio::awaitable<std::string> {
                co_return co_await mgr.sessionSubmitInput(&ref, sid, input);
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_cancel_session(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(session_id)) {
            setTableOpError(error_out, "cancel_session: session id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto sid = svToStr(session_id);
        return asyncScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.cancel_session",
            [sid](
                PluginInstance*,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string {
                mgr->sessionCancel(&ref, sid);
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_query_session(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* session_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(session_id)) {
            setTableOpError(error_out, "query_session: session id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto sid = svToStr(session_id);
        return asyncQueryCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.query_session",
            [sid](
                PluginInstance*,
                PluginManager*          mgr,
                const PluginxxScopeRef& ref
            ) -> std::string { return mgr->sessionQuery(&ref, sid); }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_session_run_agent_session(
    const PluginxxHost*       host,
    const PluginxxScopeRef*   agent,
    const PluginxxStringView* params_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto params = svToStr(params_json);
        return deferredScopedTableCall(
            host,
            agent,
            cb,
            ud,
            error_out,
            "session.run_agent_session",
            [params = std::move(params)](
                PluginManager&          mgr,
                const PluginxxScopeRef& ref
            ) -> asio::awaitable<std::string> {
                co_return co_await mgr.sessionRunAgent(&ref, params);
            }
        );
    });
}

static const AgentxxPluginSessionInterface g_interfaceSession = {
    /* version */ AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION_VERSION,
    /* struct_size */ sizeof(AgentxxPluginSessionInterface),
    /* get_share_store */ xx_get_share_store,
    /* add_share_store */ xx_add_share_store,
    /* get_session_work_dir */ xx_session_work_dir,
    /* is_canceled */ xx_session_Canceled,
    /* get_view_messages */ xx_session_get_view_messages,
    /* count_view_messages */ xx_session_count_view_messages,
    /* set_view_messages */ xx_session_set_view_messages,
    /* append_view_messages */ xx_session_append_view_messages,
    /* update_view_messages */ xx_session_update_view_messages,
    /* get_llm_messages */ xx_session_get_llm_messages,
    /* count_llm_messages */ xx_session_count_llm_messages,
    /* set_llm_messages */ xx_session_set_llm_messages,
    /* append_llm_messages */ xx_session_append_llm_messages,
    /* update_llm_messages */ xx_session_update_llm_messages,
    /* get_session_temp_dir */ xx_session_temp_dir,
    /* list_sessions */ xx_session_list_sessions,
    /* focus_session */ xx_session_focus_session,
    /* unfocus_session */ xx_session_unfocus_session,
    /* submit_input */ xx_session_submit_input,
    /* cancel_session */ xx_session_cancel_session,
    /* query_session */ xx_session_query_session,
    /* run_agent_session */ xx_session_run_agent_session,
};

const AgentxxPluginSessionInterface* vtableSessionInterface() {
    return &g_interfaceSession;
}

} // namespace plugin
} // namespace agentxx