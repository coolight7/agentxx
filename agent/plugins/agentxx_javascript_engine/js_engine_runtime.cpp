/// JS 引擎运行时回调与实例上下文释放
/// JS 引擎运行时回调: 工具执行异步桥、事件/通知回调与实例上下文释放
#include "js_engine_helpers.h"

/// 工具 execute 异步桥 (统一异步操作模型):
/// - start: io 线程调用 —— 打包请求入队 JS 线程, 立即返回 op 句柄
///   (execute_poll 留 NULL, 主程序只等完成通知)
/// - JS 线程执行完毕后经 notifier 上报结果 (线程安全; payload host->alloc)
void* JsEngine::toolExecuteStart(
    void*                          ud,
    const PluginxxStringView*      args_json,
    const PluginxxStringView*      thread_id,
    const PluginxxStringView*      tool_call_id,
    const AgentxxPluginToolNotify* notify,
    PluginxxString*                error_out
) {
    // C ABI 回调异常守卫: start 由主程序 io 线程调用 (请求打包/入队含分配),
    // 异常经通知器上报 OP_FAILED, 不外泄
    auto* binding = static_cast<JsToolBinding*>(ud);
    auto* engine = binding ? binding->engine : nullptr; ///< 提升至 try 外 (catch 日志闭包使用)
    try {
        if (!engine || !notify) {
            return nullptr;
        }
        auto req  = std::make_shared<ToolExecReq>();
        req->args = std::string{
            args_json && args_json->data ? args_json->data : "{}",
            args_json ? static_cast<size_t>(args_json->size) : 0
        };
        req->tid = std::string{
            thread_id && thread_id->data ? thread_id->data : "",
            thread_id ? static_cast<size_t>(thread_id->size) : 0
        };
        req->tcid = std::string{
            tool_call_id && tool_call_id->data ? tool_call_id->data : "",
            tool_call_id ? static_cast<size_t>(tool_call_id->size) : 0
        };

        // 取消状态: 进在飞表 (op 句柄 = id 编码的指针, 只作查找键), 执行结束从表里移除
        // - 主程序的取消可能落在"JS 已 done、完成包还没提交"的窗口里, 因此取消路径
        //   只查表、不解引用句柄 (查不到 = 这次执行已结束)
        auto opState = std::make_shared<JsToolOp>();
        int64_t opId = 0;
        {
            std::lock_guard<std::mutex> lk(engine->toolOpMtx_);
            opId                    = ++engine->nextToolOpId_;
            engine->toolOps_[opId]  = opState;
        }
        req->op   = opState;
        req->opId = opId;
        void* rawOp = reinterpret_cast<void*>(static_cast<intptr_t>(opId));

        AgentxxPluginToolNotify ntfCopy = *notify;
        if (!engine->post([engine, binding, req, ntfCopy, opId]() {
                // ---- JS 线程: 执行并上报 (离开作用域时从在飞表移除) ----
                struct OpReleaser {
                    JsEngine* engine;
                    int64_t   id;

                    ~OpReleaser() {
                        std::lock_guard<std::mutex> lk(engine->toolOpMtx_);
                        engine->toolOps_.erase(id);
                    }
                } releaser{engine, opId};
                // 上报两段 (正文 + 元数据): 空结果也要给非空指针的视图
                auto report = [&ntfCopy, &req](int32_t status) {
                    auto resSv = agentxx::plugin::PluginStringView::from(
                        req->result.data(),
                        req->result.size()
                    );
                    auto metaSv = agentxx::plugin::PluginStringView::from(
                        req->payload.data(),
                        req->payload.size()
                    );
                    ntfCopy.done(ntfCopy.host_ud, status, &resSv, &metaSv);
                };
                if (engine->stopping()) {
                    // 停止中: 不再执行插件 JS 代码, 但已接受的 op 必须终结
                    req->result.clear();
                    req->payload.clear();
                    req->error = "interpreter.js engine stopped";
                    auto errSv = agentxx::plugin::PluginStringView::from(
                        req->error.data(),
                        req->error.size()
                    );
                    auto emptySv = agentxx::plugin::PluginStringView::from(nullptr, 0);
                    ntfCopy.done(ntfCopy.host_ud, PLUGINXX_OPERATOR_CANCELED, &errSv, &emptySv);
                    return;
                }
                engine->doToolExecute(binding, *req);
                const bool canceled = req->Canceled
                    || (req->op != nullptr
                        && req->op->canceled.load(std::memory_order_acquire));
                if (canceled) {
                    // 引擎停止/主程序取消: 终态为 Canceled, 不是普通失败
                    req->payload.clear();
                    req->result = req->error;
                    report(PLUGINXX_OPERATOR_CANCELED);
                } else if (!req->error.empty()) {
                    req->payload.clear();
                    req->result = req->error;
                    report(PLUGINXX_OPERATOR_FAILED);
                } else if (req->status != PLUGINXX_OPERATOR_OK) {
                    // 插件返回 `{status, text}`: 终态照搬, 正文就是给主程序读的结果
                    report(req->status);
                } else {
                    report(PLUGINXX_OPERATOR_OK);
                }
            })) {
            // 引擎已停止: 启动失败 (未入队 → 在飞表里的登记要退回)
            {
                std::lock_guard<std::mutex> lk(engine->toolOpMtx_);
                engine->toolOps_.erase(opId);
            }
            if (error_out && engine->engineHost_) {
                *error_out = agentxx::plugin::PluginString::fromCstr(
                    engine->engineHost_,
                    "interpreter.js engine stopped"
                );
            }
            return nullptr;
        }
        return rawOp;
    } catch (...) {
        // 异常分类上报 + 经通知器上报失败 (主程序 io 线程等通知, 必须终结)
        ::agentxx::plugin::reportCurrentException([engine](const char* m) noexcept {
            engine->guardLog(m);
        });
        if (error_out) {
            error_out->data = nullptr;
            error_out->size = 0;
        }
        if (notify && notify->done) {
            auto errSv = agentxx::plugin::PluginStringView::from(nullptr, 0);
            auto emptySv = agentxx::plugin::PluginStringView::from(nullptr, 0);
            notify->done(notify->host_ud, PLUGINXX_OPERATOR_FAILED, &errSv, &emptySv);
        }
        return nullptr;
    }
}


/// 协作式取消: 主程序请求取消一次工具执行
/// - 只置标记, 不打断 JS (脚本在回调里轮询 `ctx.isCanceled()` 才看得到)
/// - `op` 是 id 编码的句柄, 只作查找键: 查不到说明这次执行已结束, 什么也不做
void PLUGINXX_CALL JsEngine::toolExecuteCancel(void* user_data, void* op) {
    auto* binding = static_cast<JsToolBinding*>(user_data);
    auto* engine  = binding != nullptr ? binding->engine : nullptr;
    if (engine == nullptr || op == nullptr) {
        return;
    }
    const int64_t id = static_cast<int64_t>(reinterpret_cast<intptr_t>(op));
    std::shared_ptr<JsToolOp> state;
    {
        std::lock_guard<std::mutex> lk(engine->toolOpMtx_);
        auto                        it = engine->toolOps_.find(id);
        if (it == engine->toolOps_.end()) {
            return;
        }
        state = it->second;
    }
    state->canceled.store(true, std::memory_order_release);
}

JSValue JsEngine::toolIsCanceledFn(
    JSContext*    ctx,
    JSValueConst  this_val,
    int           argc,
    JSValueConst* argv,
    int           magic,
    JSValueConst* func_data
) {
    (void)this_val;
    (void)argc;
    (void)argv;
    (void)magic;
    int64_t id = 0;
    if (func_data == nullptr || JS_ToInt64(ctx, &id, func_data[0]) != 0 || id <= 0) {
        return JS_FALSE;
    }
    auto* pctx = static_cast<JsPluginCtx*>(JS_GetContextOpaque(ctx));
    if (pctx == nullptr || pctx->engine == nullptr) {
        return JS_FALSE;
    }
    auto*       engine = pctx->engine;
    std::lock_guard<std::mutex> lk(engine->toolOpMtx_);
    auto                        it = engine->toolOps_.find(id);
    if (it == engine->toolOps_.end()) {
        return JS_TRUE; ///< 执行已结束: 按"可以停下"回答, 避免脚本继续做无用功
    }
    return it->second->canceled.load(std::memory_order_acquire) ? JS_TRUE : JS_FALSE;
}

void JsEngine::eventFire(const PluginxxStringView* event_json, void* ud) {
    auto* binding = static_cast<JsHookBinding*>(ud);
    auto* engine  = binding ? binding->engine : nullptr;
    // C ABI 回调异常守卫: 事件分发由主程序 io 线程调用, 异常不外溢
    agentxx::plugin::guardCallVoid(
        [engine](const char* m) noexcept {
            if (engine) {
                engine->guardLog(m);
            }
        },
        [&] {
            if (!engine) {
                return;
            }
            std::string payload{
                event_json && event_json->data ? event_json->data : "",
                event_json ? static_cast<size_t>(event_json->size) : 0
            };
            engine->post([engine, binding, payload]() {
                if (engine->stopping()) {
                    return; ///< 事件为 fire-and-forget: 停止中不再执行插件 JS
                }
                engine->doEventFire(binding, payload);
            });
        }
    );
}

void JsEngine::eventEndFire(const PluginxxStringView* reason_json, void* ud) {
    auto* binding = static_cast<JsHookBinding*>(ud);
    auto* engine  = binding ? binding->engine : nullptr;
    agentxx::plugin::guardCallVoid(
        [engine](const char* m) noexcept {
            if (engine) {
                engine->guardLog(m);
            }
        },
        [&] {
            if (!engine) {
                return;
            }
            std::string reason{
                reason_json && reason_json->data ? reason_json->data : "",
                reason_json ? static_cast<size_t>(reason_json->size) : 0
            };
            engine->post([engine, binding, reason]() {
                if (engine->stopping()) {
                    return; ///< 通知为 fire-and-forget: 停止中不再执行插件 JS
                }
                engine->doEventEndFire(binding, reason);
            });
        }
    );
}

namespace agentxx_js_detail {

JsPluginCtx::~JsPluginCtx() {
    releaseJs();
}

void JsPluginCtx::releaseJs() {
    if (!ctx) {
        return;
    }
    if (!JS_IsUndefined(tools)) {
        JS_FreeValue(ctx, tools);
        tools = JS_UNDEFINED;
    }
    if (!JS_IsUndefined(agents)) {
        JS_FreeValue(ctx, agents);
        agents = JS_UNDEFINED;
    }
    for (auto& [token, fn] : asyncWorkCallbacks) {
        (void)token;
        JS_FreeValue(ctx, fn);
    }
    asyncWorkCallbacks.clear();
    for (auto& [token, fn] : channelCallbacks) {
        (void)token;
        JS_FreeValue(ctx, fn);
    }
    channelCallbacks.clear();
    for (auto& [token, fn] : capCallbacks) {
        (void)token;
        JS_FreeValue(ctx, fn);
    }
    capCallbacks.clear();
    for (auto& [token, fn] : clientCallbacks) {
        (void)token;
        JS_FreeValue(ctx, fn);
    }
    clientCallbacks.clear();
    clientHandles.clear(); ///< 句柄由主程序回收 (实例卸载时统一移除), 这里只丢记录
    clientSubs.clear();    ///< 同上
    // 延迟释放: 队列里可能还有指向本上下文的 promise 续体
    // (直接 JS_FreeContext 后它们在 JS 线程恢复就是 use-after-free),
    // 统一交给 JS 线程在安全点放 (见 JsEngine::freeRetiredContexts)
    // - 引擎已停止 (runtime 已释放) 时不处理: 上下文内存随 runtime 一起回收了,
    //   再 JS_FreeContext 会碰到已释放的 runtime
    if (engine != nullptr) {
        engine->retireContext(ctx);
    }
    ctx = nullptr;
}

} // namespace agentxx_js_detail
