/// 能力行 (脚本实现的接口表能力)、图节点与能力桥
#include "js_engine_helpers.h"

// =====================================================================
// 能力行: 脚本实现的接口表能力 (agent / client 两侧共用)
// =====================================================================

void JsEngine::finishCapCall(JsCapCall* call, int32_t status, const std::string& payload) {
    if (call == nullptr) {
        return;
    }
    std::shared_ptr<JsCapCall> keep;
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        auto                        it = capCalls_.find(call);
        if (it == capCalls_.end()) {
            return; ///< 已经收尾 (取消与正常完成同时发生)
        }
        keep = it->second;
        capCalls_.erase(it);
    }
    if (keep->settled.exchange(true)) {
        return;
    }
    if (keep->notify.done) {
        PluginxxStringView view{};
        view.data = payload.empty() ? nullptr : payload.data();
        view.size = payload.size();
        keep->notify.done(keep->notify.host_ud, status, &view);
    }
}

void JsEngine::doCapCall(JsCapCall* call) {
    std::shared_ptr<JsCapCall> keep;
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        auto                        it = capCalls_.find(call);
        if (it == capCalls_.end()) {
            return; ///< 已被取消
        }
        keep = it->second;
    }
    if (keep->settled.load()) {
        return;
    }
    auto pctx = findPlugin(keep->instanceKey);
    if (!pctx || pctx->deleted || !pctx->ctx) {
        finishCapCall(call, PLUGINXX_OPERATOR_FAILED, "plugin unloaded");
        return;
    }
    JsInflightGuard guard(pctx.get());

    auto fnIt = pctx->capCallbacks.find(keep->fnToken);
    if (fnIt == pctx->capCallbacks.end() || !JS_IsFunction(pctx->ctx, fnIt->second)) {
        finishCapCall(call, PLUGINXX_OPERATOR_FAILED, "capability handler is gone");
        return;
    }
    JSValue arg = JS_ParseJSON(
        pctx->ctx,
        keep->argsJson.empty() ? "{}" : keep->argsJson.c_str(),
        keep->argsJson.empty() ? 2 : keep->argsJson.size(),
        "<capability>"
    );
    if (JS_IsException(arg)) {
        JS_FreeValue(pctx->ctx, arg);
        arg = JS_NewStringLen(pctx->ctx, keep->argsJson.data(), keep->argsJson.size());
    }
    JSValue argv[1] = {arg};
    JSValue ret     = JS_Call(pctx->ctx, fnIt->second, JS_UNDEFINED, 1, argv);
    JS_FreeValue(pctx->ctx, arg);

    auto outcome = drivePromise(pctx->ctx, ret);
    JS_FreeValue(pctx->ctx, ret);
    switch (outcome.kind) {
        case PromiseOutcome::Kind::Value: {
            // 功能埋点形态按 `pointAnswer` 规范化 (`{"value": …}` / `{"disable": true}`),
            // 普通能力行原样给结果数据; `undefined` / `null` = 没意见 (空正文)
            std::string answer;
            if (!JS_IsUndefined(outcome.value) && !JS_IsNull(outcome.value)) {
                answer = valueToJsonString(pctx->ctx, outcome.value);
            }
            if (keep->graphNode) {
                // 执行图节点: 回答必须是节点输出对象 (`{writes, command, sends}`)
                // - 脚本没答 (undefined/null) = 这个节点什么也不写
                // - 给了别的类型就失败: 图引擎只接受对象, 与其在那边报"不是 JSON 对象",
                //   不如在这里点出是哪个节点、该返回什么
                if (answer.empty()) {
                    answer = "{}";
                } else {
                    bool isObject = false;
                    try {
                        isObject = utilxx_base::Json::parse(answer).is_object();
                    } catch (const utilxx_base::Json::exception&) {
                        isObject = false;
                    }
                    if (!isObject) {
                        finishCapCall(
                            call,
                            PLUGINXX_OPERATOR_FAILED,
                            fmt::format(
                                "graph node `{}` must return an object "
                                "({{writes, command, sends}})",
                                keep->capId
                            )
                        );
                        break;
                    }
                }
            }
            if (keep->pointMode && !answer.empty()) {
                bool raw = false;
                if (JS_IsObject(outcome.value)) {
                    JSValue valueV   = JS_GetPropertyStr(pctx->ctx, outcome.value, "value");
                    JSValue disableV = JS_GetPropertyStr(pctx->ctx, outcome.value, "disable");
                    raw              = !JS_IsUndefined(valueV) || !JS_IsUndefined(disableV);
                    JS_FreeValue(pctx->ctx, valueV);
                    JS_FreeValue(pctx->ctx, disableV);
                }
                if (!raw) {
                    answer = "{\"value\":" + answer + "}";
                }
            }
            finishCapCall(call, PLUGINXX_OPERATOR_OK, answer);
            break;
        }
        case PromiseOutcome::Kind::Rejected:
            finishCapCall(call, PLUGINXX_OPERATOR_FAILED, rejectedText(pctx->ctx, outcome));
            break;
        case PromiseOutcome::Kind::Timeout:
            finishCapCall(call, PLUGINXX_OPERATOR_FAILED, rejectedText(pctx->ctx, outcome));
            break;
        case PromiseOutcome::Kind::Canceled:
            finishCapCall(call, PLUGINXX_OPERATOR_CANCELED, std::string{});
            break;
    }
    JS_FreeValue(pctx->ctx, outcome.value);
}

void* PLUGINXX_CALL JsEngine::capImplStart(
    void*                         ctx,
    const PluginxxHost*           caller_host,
    const PluginxxStringView*     method,
    const PluginxxStringView*     args_json,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    (void)caller_host;
    (void)method;
    (void)error_out;
    auto* impl = static_cast<JsCapImpl*>(ctx);
    if (impl == nullptr || impl->engine == nullptr || !notify || !notify->done) {
        return nullptr;
    }
    auto*         engine = impl->engine;
    const int64_t token  = impl->fnToken.load(std::memory_order_acquire);
    if (impl->dead.load(std::memory_order_acquire) || token == 0) {
        return nullptr; ///< 行已注销: 主程序按"提供者不可用"跳过
    }
    std::string argsJson{
        args_json && args_json->data ? args_json->data : "",
        args_json ? static_cast<size_t>(args_json->size) : 0
    };
    return engine->startScriptCall(
        impl->instanceKey,
        impl->capId,
        token,
        std::move(argsJson),
        impl->pointMode,
        false,
        *notify
    );
}

void* JsEngine::startScriptCall(
    const std::string&            instanceKey,
    const std::string&            label,
    int64_t                       fnToken,
    std::string                   inputJson,
    bool                          pointMode,
    bool                          graphNode,
    const PluginxxOperatorNotify& notify
) {
    auto call         = std::make_shared<JsCapCall>();
    call->engine      = this;
    call->instanceKey = instanceKey;
    call->capId       = label;
    call->fnToken     = fnToken;
    call->pointMode   = pointMode;
    call->graphNode   = graphNode;
    call->argsJson    = std::move(inputJson);
    call->notify      = notify;
    JsCapCall* raw    = call.get();
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        capCalls_[raw] = call;
    }
    if (!post([this, raw]() {
            if (stopping()) {
                finishCapCall(raw, PLUGINXX_OPERATOR_CANCELED, std::string{});
                return;
            }
            doCapCall(raw);
        })) {
        // 引擎已停止: 不回调 notify (主程序按启动失败处理), 只丢掉这次调用
        std::lock_guard<std::mutex> lk(capMtx_);
        capCalls_.erase(raw);
        return nullptr;
    }
    return raw;
}

void PLUGINXX_CALL JsEngine::capImplCancel(void* ctx, void* op) {
    auto* impl = static_cast<JsCapImpl*>(ctx);
    if (impl == nullptr || impl->engine == nullptr || op == nullptr) {
        return;
    }
    impl->engine->finishCapCall(static_cast<JsCapCall*>(op), PLUGINXX_OPERATOR_CANCELED, std::string{});
}

void* PLUGINXX_CALL JsEngine::graphNodeStart(
    void*                         user_data,
    const PluginxxStringView*     node_name,
    const PluginxxStringView*     config_json,
    const PluginxxStringView*     state_json,
    const PluginxxStringView*     thread_id,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    auto* node   = static_cast<JsGraphNodeType*>(user_data);
    auto* engine = node != nullptr ? node->engine : nullptr;
    if (engine == nullptr || notify == nullptr || !notify->done) {
        return nullptr;
    }
    const int64_t token = node->fnToken.load(std::memory_order_acquire);
    if (node->dead.load(std::memory_order_acquire) || token == 0) {
        // 类型已注销: 主程序按"启动失败"收尾这次执行 (给一句能读懂的原因,
        // 否则框架只会报 protocol violation: null operation without done/error)
        if (error_out != nullptr && engine->engineHost_ != nullptr) {
            *error_out = agentxx::plugin::PluginString::fromCstr(
                engine->engineHost_,
                "script node type is no longer registered"
            );
        }
        return nullptr;
    }
    // 节点输入统一成一个对象: 名字 / 线程 id 是字符串, config 与 state 按原文解析。
    // 解析不了就原样当字符串交给脚本 —— 上游给的格式问题不该让节点直接失败。
    auto textOf = [](const PluginxxStringView* sv) {
        return std::string{
            sv != nullptr && sv->data != nullptr ? sv->data : "",
            sv != nullptr ? static_cast<size_t>(sv->size) : size_t{0}
        };
    };
    auto jsonOf = [](const std::string& text) -> utilxx_base::Json {
        if (text.empty()) {
            return utilxx_base::Json();
        }
        try {
            return utilxx_base::Json::parse(text);
        } catch (const utilxx_base::Json::exception&) {
            return utilxx_base::Json(text);
        }
    };
    utilxx_base::Json input = utilxx_base::Json::object();
    input["nodeName"]       = textOf(node_name);
    input["type"]           = node->typeName;
    input["config"]         = jsonOf(textOf(config_json));
    input["state"]          = jsonOf(textOf(state_json));
    input["threadId"]       = textOf(thread_id);
    void* op                = engine->startScriptCall(
        node->instanceKey,
        node->typeName,
        token,
        input.dump(),
        false,
        true,
        *notify
    );
    if (op == nullptr && error_out != nullptr && engine->engineHost_ != nullptr) {
        // 引擎正在停止: 这次执行没有开始, 由主程序按失败收尾
        *error_out = agentxx::plugin::PluginString::fromCstr(
            engine->engineHost_,
            "interpreter.js engine stopped"
        );
    }
    return op;
}

void PLUGINXX_CALL JsEngine::graphNodeCancel(void* user_data, void* op) {
    auto* node = static_cast<JsGraphNodeType*>(user_data);
    if (node == nullptr || node->engine == nullptr || op == nullptr) {
        return;
    }
    node->engine->finishCapCall(
        static_cast<JsCapCall*>(op),
        PLUGINXX_OPERATOR_CANCELED,
        std::string{}
    );
}

JSValue JsEngine::registerGraphNodeRow(
    JSContext*                     ctx,
    JsPluginCtx*                   pctx,
    const AgentxxPluginGraphInterface* graph,
    const std::string&             typeName,
    JSValueConst                   run,
    const std::string&             configSchema
) {
    if (graph == nullptr || graph->register_node_type == nullptr || pctx == nullptr) {
        return JS_Throw(ctx, JS_NewString(ctx, "registerNodeType: host lacks graph interface"));
    }
    if (typeName.empty() || !JS_IsFunction(ctx, run)) {
        return JS_ThrowTypeError(ctx, "registerNodeType: {type, run} required");
    }
    // 同一实例重复登记同名类型按覆盖处理: 先撤掉旧类型 (后登记者生效)
    unregisterGraphNodeRow(ctx, pctx, graph, typeName);

    auto node           = std::make_shared<JsGraphNodeType>();
    node->engine        = this;
    node->instanceKey   = pctx->instanceKey;
    node->typeName      = typeName;
    const int64_t token = ++pctx->nextCapToken;
    pctx->capCallbacks[token] = JS_DupValue(ctx, run);
    node->fnToken.store(token, std::memory_order_release);

    AgentxxPluginGraphNodeTypeSpec spec{};
    spec.struct_size = sizeof(AgentxxPluginGraphNodeTypeSpec);
    spec.type        = agentxx::plugin::PluginStringView::from(typeName.data(), typeName.size());
    // 节点执行也是异步操作约定 (run_start 返回 op 句柄, 结果经 notify->done 回来),
    // 所以脚本回调走与能力行同一套跨线程记账
    spec.run_start  = &JsEngine::graphNodeStart;
    spec.run_cancel = &JsEngine::graphNodeCancel;
    spec.user_data  = node.get();
    spec.config_schema_json = agentxx::plugin::PluginStringView::from(
        configSchema.data(),
        configSchema.size()
    );

    // 类型归属于**脚本实例**的插件 (pctx->host), 不是引擎实例
    const PluginxxHost* instanceHost = pctx->host != nullptr ? pctx->host : engineHost_;
    auto*               engine       = this;
    return tableOpPromise(
        ctx,
        instanceHost,
        engine,
        [graph, instanceHost, pctx, spec](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
            return graph->register_node_type(instanceHost, pctx->scope(), &spec, cb, ud, err);
        },
        [engine, graph, node, pctx, token, typeName](
            JSContext*           c,
            const JsTableResult& r
        ) -> JSValue {
            if (!r.ok()) {
                // 登记失败: 收回回调 token 与节点标记 (不留半截状态)
                node->dead.store(true);
                node->fnToken.store(0);
                auto it = pctx->capCallbacks.find(token);
                if (it != pctx->capCallbacks.end()) {
                    JS_FreeValue(c, it->second);
                    pctx->capCallbacks.erase(it);
                }
                XX_LOGW(
                    "interpreter.js: registerNodeType {} registration failed: {}",
                    typeName,
                    r.startError.empty() ? r.payload : r.startError
                );
                return JS_FALSE;
            }
            {
                std::lock_guard<std::mutex> lk(engine->capMtx_);
                engine->graphNodes_.push_back(node);
            }
            // 脚本卸载 / 顶层异常回滚: 撤销这个类型 (主程序通常已按挂载记录撤销, 幂等)
            // host 在登记时就捕获: 回滚发生在 pctx->host 被置空之后 (见 destroyInstanceOnJsThread),
            // 那时再读它拿到的是空指针, 注销请求会被拒, 主程序回的错误串也释放不了
            JsGraphNodeType*    rawNode = node.get();
            JsPluginCtx*        rawCtx  = pctx;
            const PluginxxHost* unregHost = pctx->host;
            pctx->rollbackActions.push_back(
                [graph, rawNode, rawCtx, unregHost, token, typeName]() {
                    rawNode->dead.store(true);
                    rawNode->fnToken.store(0);
                    if (rawCtx->ctx != nullptr) {
                        auto it = rawCtx->capCallbacks.find(token);
                        if (it != rawCtx->capCallbacks.end()) {
                            JS_FreeValue(rawCtx->ctx, it->second);
                            rawCtx->capCallbacks.erase(it);
                        }
                    }
                    if (graph->unregister_node_type == nullptr || unregHost == nullptr) {
                        return;
                    }
                    submitTableOpNoWait(
                        unregHost,
                        [graph, unregHost, rawCtx, typeSvText = std::string(typeName)](
                            PluginxxOperatorCallback cb,
                            void*                     ud,
                            PluginxxString*           err
                        ) {
                            auto typeSv = agentxx::plugin::PluginStringView::from(typeSvText.data(), typeSvText.size());
                            return graph->unregister_node_type(
                                unregHost,
                                rawCtx->scope(),
                                &typeSv,
                                cb,
                                ud,
                                err
                            );
                        }
                    );
                }
            );
            return JS_TRUE;
        }
    );
}

void JsEngine::unregisterGraphNodeRow(
    JSContext*                     ctx,
    JsPluginCtx*                   pctx,
    const AgentxxPluginGraphInterface* graph,
    const std::string&             typeName
) {
    if (pctx == nullptr) {
        return;
    }
    std::vector<std::shared_ptr<JsGraphNodeType>> matched;
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        for (auto& node : graphNodes_) {
            if (!node->dead.load() && node->instanceKey == pctx->instanceKey
                && node->typeName == typeName) {
                matched.push_back(node);
            }
        }
    }
    for (auto& node : matched) {
        node->dead.store(true);
        const int64_t token = node->fnToken.exchange(0);
        if (token != 0 && pctx->ctx != nullptr) {
            auto it = pctx->capCallbacks.find(token);
            if (it != pctx->capCallbacks.end()) {
                JS_FreeValue(ctx, it->second);
                pctx->capCallbacks.erase(it);
            }
        }
        if (graph != nullptr && graph->unregister_node_type != nullptr) {
            submitTableOpNoWait(
                pctx->host,
                [graph, pctx, typeSvText = std::string(typeName)](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    auto typeSv = agentxx::plugin::PluginStringView::from(typeSvText.data(), typeSvText.size());
                    return graph->unregister_node_type(
                        pctx->host,
                        pctx->scope(),
                        &typeSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }
    }
}

/// 能力表的一次阻塞调用 (定义在本文件后半; 这里先用)
void JsEngine::unprovideCapabilityRow(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesInterface* caps,
    const std::string&               id,
    const std::string&               ownerTag
) {
    if (caps == nullptr || caps->unregister_capability == nullptr || pctx == nullptr) {
        return;
    }
    std::vector<std::shared_ptr<JsCapImpl>> matched;
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        for (auto& impl : capImpls_) {
            if (!impl->dead.load() && impl->instanceKey == pctx->instanceKey
                && impl->capId == id && impl->ownerTag == ownerTag) {
                matched.push_back(impl);
            }
        }
    }
    for (auto& impl : matched) {
        impl->dead.store(true);
        const int64_t token = impl->fnToken.exchange(0);
        if (token != 0 && pctx->ctx != nullptr) {
            auto it = pctx->capCallbacks.find(token);
            if (it != pctx->capCallbacks.end()) {
                JS_FreeValue(ctx, it->second);
                pctx->capCallbacks.erase(it);
            }
        }
        // 用**脚本实例**的主程序句柄: 行归属于脚本所在插件 (不能落到引擎实例名下)
        // 撤销只需提交, 结论不影响脚本
        const PluginxxHost* hostForUnreg = pctx->host;
        submitTableOpNoWait(
            hostForUnreg,
            [caps, hostForUnreg, idSvText = std::string(id), tagSvText = std::string(ownerTag)](
                PluginxxOperatorCallback cb,
                void*                     ud,
                PluginxxString*           err
            ) {
                auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                auto tagSv = agentxx::plugin::PluginStringView::from(tagSvText.data(), tagSvText.size());
                return caps->unregister_capability(
                    hostForUnreg,
                    &idSv,
                    &tagSv,
                    cb,
                    ud,
                    err
                );
            }
        );
    }
}

JSValue JsEngine::provideCapabilityRow(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesInterface* caps,
    const std::string&               id,
    const std::string&               ownerTag,
    JSValueConst                     handler,
    bool                             pointMode,
    int32_t                          impls,
    int32_t                          merge,
    uint32_t                         phases,
    int32_t                          priority,
    int32_t                          timeoutMs
) {
    if (caps == nullptr || caps->register_capability == nullptr || pctx == nullptr) {
        return JS_Throw(ctx, JS_NewString(ctx, "host lacks capabilities interface"));
    }
    if (id.empty() || !JS_IsFunction(ctx, handler)) {
        return JS_ThrowTypeError(ctx, "capability id and handler function required");
    }
    // 同一写法的重复登记按覆盖处理: 先撤掉旧行 (后登记者生效)
    unprovideCapabilityRow(ctx, pctx, caps, id, ownerTag);

    auto impl             = std::make_shared<JsCapImpl>();
    impl->engine          = this;
    impl->instanceKey     = pctx->instanceKey;
    impl->capId           = id;
    impl->ownerTag        = ownerTag;
    impl->pointMode       = pointMode;
    const int64_t token   = ++pctx->nextCapToken;
    pctx->capCallbacks[token] = JS_DupValue(ctx, handler);
    impl->fnToken.store(token, std::memory_order_release);

    auto idSv  = agentxx::plugin::PluginStringView::from(id.data(), id.size());
    auto tagSv = agentxx::plugin::PluginStringView::from(ownerTag.data(), ownerTag.size());
    PluginxxCapabilitySpec spec{};
    spec.version     = PLUGINXX_API_VERSION;
    spec.struct_size = sizeof(PluginxxCapabilitySpec);
    spec.id          = idSv;
    spec.owner_tag   = tagSv;
    spec.impls       = impls;
    spec.merge       = merge;
    spec.phases      = phases;
    spec.phase       = PLUGINXX_CAPABILITY_PHASE_IMPLEMENTATION;
    spec.priority    = priority;
    // 脚本回调在 JS 线程执行: 登记成普通处理器, 由 capImplStart 稍后 notify->done
    spec.timeout_ms = timeoutMs;
    spec.run_start  = &JsEngine::capImplStart;
    spec.cancel     = &JsEngine::capImplCancel;
    spec.user_data  = impl.get();

    // 行归属于**脚本实例**的插件 (pctx->host), 不是引擎实例: 声明/注销/归属
    // 都跟着脚本所在插件的挂载走 (引擎自己只拥有 `interpreter.js` 能力行)
    const PluginxxHost* instanceHost = pctx->host != nullptr ? pctx->host : engineHost_;
    auto*               engine       = this;
    return tableOpPromise(
        ctx,
        instanceHost,
        engine,
        [caps, instanceHost, pctx, spec](
            PluginxxOperatorCallback cb,
            void*                     ud,
            PluginxxString*           err
        ) {
            return caps->register_capability(
                instanceHost,
                pctx->scope(),
                &spec,
                cb,
                ud,
                err
            );
        },
        [engine, caps, impl, pctx, token, id, ownerTag](JSContext* c, const JsTableResult& r)
            -> JSValue {
            if (!r.ok()) {
                // 登记失败: 收回回调 token 与行标记 (不留半截状态)
                impl->dead.store(true);
                impl->fnToken.store(0);
                auto it = pctx->capCallbacks.find(token);
                if (it != pctx->capCallbacks.end()) {
                    JS_FreeValue(c, it->second);
                    pctx->capCallbacks.erase(it);
                }
                XX_LOGW(
                    "interpreter.js: capability {} registration failed: {}",
                    id,
                    r.startError.empty() ? r.payload : r.startError
                );
                return JS_FALSE;
            }
            {
                std::lock_guard<std::mutex> lk(engine->capMtx_);
                engine->capImpls_.push_back(impl);
            }
            // 脚本卸载 / 顶层异常回滚: 撤销这一行 (主程序通常已按挂载记录撤销, 幂等)
            // host 在登记时就捕获 (同节点类型的回滚: 回滚时 pctx->host 已经被置空)
            JsCapImpl*          rawImpl   = impl.get();
            JsPluginCtx*        rawCtx    = pctx;
            const PluginxxHost* unregHost = pctx->host;
            pctx->rollbackActions.push_back(
                [caps, rawImpl, rawCtx, unregHost, token, id, ownerTag]() {
                    rawImpl->dead.store(true);
                    rawImpl->fnToken.store(0);
                    if (rawCtx->ctx != nullptr) {
                        auto it = rawCtx->capCallbacks.find(token);
                        if (it != rawCtx->capCallbacks.end()) {
                            JS_FreeValue(rawCtx->ctx, it->second);
                            rawCtx->capCallbacks.erase(it);
                        }
                    }
                    if (caps->unregister_capability == nullptr || unregHost == nullptr) {
                        return;
                    }
                    submitTableOpNoWait(
                        unregHost,
                        [caps, unregHost, idSv2Text = std::string(id), tagSv2Text = std::string(ownerTag)](
                            PluginxxOperatorCallback cb,
                            void*                     ud,
                            PluginxxString*           err
                        ) {
                            auto idSv2 = agentxx::plugin::PluginStringView::from(idSv2Text.data(), idSv2Text.size());
                            auto tagSv2 = agentxx::plugin::PluginStringView::from(tagSv2Text.data(), tagSv2Text.size());
                            return caps->unregister_capability(
                                unregHost,
                                &idSv2,
                                &tagSv2,
                                cb,
                                ud,
                                err
                            );
                        }
                    );
                }
            );
            return JS_TRUE;
        }
    );
}

void PLUGINXX_CALL JsEngine::capInvokeDone(
    void*                     ud,
    int32_t                   status,
    const PluginxxStringView* payload
) {
    auto* bridge = static_cast<JsCapInvokeBridge*>(ud);
    if (bridge == nullptr) {
        return;
    }
    std::string text   = copyPluginString(payload);
    auto*       engine = bridge->engine;
    (void)postBridgeSettle(bridge, [&] {
        return [engine, bridge, status, text = std::move(text)]() mutable {
            engine->settleCapInvoke(bridge, status, std::move(text));
        };
    });
}

void JsEngine::settleCapInvoke(JsCapInvokeBridge* bridge, int32_t status, std::string payload) {
    if (bridge == nullptr) {
        return;
    }
    std::shared_ptr<JsCapInvokeBridge> keep;
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        auto                        it = capInvokes_.find(bridge);
        if (it == capInvokes_.end()) {
            return; ///< 已结算 (引擎停止时已丢弃)
        }
        keep = it->second;
        capInvokes_.erase(it);
    }
    // 桥上的 resolve / reject 是 JS 线程所属的引用: 每个出口都要释放
    auto releaseRefs = [&keep]() {
        if (keep->ctx != nullptr) {
            JS_FreeValue(keep->ctx, keep->resolve);
            JS_FreeValue(keep->ctx, keep->reject);
        }
        keep->resolve = JS_UNDEFINED;
        keep->reject  = JS_UNDEFINED;
    };
    if (!keep->ctx) {
        releaseRefs();
        return;
    }
    JSContext* ctx = keep->ctx;
    JSValue    obj = JS_NewObject(ctx);
    const bool ok  = status == PLUGINXX_OPERATOR_OK;
    JS_SetPropertyStr(ctx, obj, "ok", ok ? JS_TRUE : JS_FALSE);
    JS_SetPropertyStr(
        ctx,
        obj,
        "status",
        JS_NewString(
            ctx,
            status == PLUGINXX_OPERATOR_OK         ? "ok"
                : status == PLUGINXX_OPERATOR_CANCELED ? "canceled"
                                                     : "failed"
        )
    );
    if (ok) {
        JS_SetPropertyStr(ctx, obj, "value", jsonTextToValue(ctx, payload, "<cap_value>"));
    } else if (!payload.empty()) {
        JS_SetPropertyStr(ctx, obj, "error", JS_NewStringLen(ctx, payload.data(), payload.size()));
    }
    JSValue rc = JS_Call(ctx, keep->resolve, JS_UNDEFINED, 1, &obj);
    JS_FreeValue(ctx, rc);
    JS_FreeValue(ctx, obj);
    releaseRefs();
}

// =====================================================================
// agentxx 桥实现 (C 函数, magic 分派)
// =====================================================================

/// 登记一条脚本能力实现行 (`provideCapability` / `providePoint` 共用)
///
/// - agent 侧与 client 侧共用: 行归属于脚本所在的插件实例 (`pctx->host`),
///   作用域取自 `pctx->scope()` (client 实例没有挂载作用域 → 进程级行)
/// - `pointMode` 时回答按功能埋点的 `pointAnswer` 规范化
JSValue JsEngine::capabilityProvideValue(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesInterface* caps,
    int                              argc,
    JSValueConst*                    argv,
    bool                             pointMode,
    const char*                      label
) {
    auto* engine = pctx->engine;
    if (pointMode) {
        // providePoint(pointId, handler, {priority?, timeoutMs?, ownerTag?})
        // 登记形状与 kit 的 providePoint 同一套: many + first + 只开 impl 阶段
        if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
            return JS_ThrowTypeError(
                ctx,
                "%s: (pointId, handler, options?) required",
                label
            );
        }
        const std::string pointId = jsToCppString(ctx, argv[0]);
        JSValueConst      opt = argc >= 3 && JS_IsObject(argv[2]) ? argv[2] : JS_UNDEFINED;
        return engine->provideCapabilityRow(
            ctx,
            pctx,
            caps,
            pointId,
            JS_IsObject(opt) ? propString(ctx, opt, "ownerTag") : std::string{},
            argv[1],
            true,
            PLUGINXX_CAPABILITY_IMPLEMENTATIONS_MANY,
            PLUGINXX_CAPABILITY_MERGE_FIRST,
            PLUGINXX_CAPABILITY_PHASE_MASK_IMPLEMENTATION,
            JS_IsObject(opt) ? static_cast<int32_t>(propInt64(ctx, opt, "priority", 0)) : 0,
            JS_IsObject(opt) ? static_cast<int32_t>(propInt64(ctx, opt, "timeoutMs", 0)) : 0
        );
    }

    if (argc < 1 || !JS_IsObject(argv[0])) {
        return JS_ThrowTypeError(ctx, "%s: options object required", label);
    }
    JSValueConst      opt = argv[0];
    const std::string id  = propString(ctx, opt, "id");
    JSValue           fnVal = JS_GetPropertyStr(ctx, opt, "handler");
    if (id.empty() || !JS_IsFunction(ctx, fnVal)) {
        JS_FreeValue(ctx, fnVal);
        return JS_ThrowTypeError(ctx, "%s: {id, handler} required", label);
    }
    JSValue out = engine->provideCapabilityRow(
        ctx,
        pctx,
        caps,
        id,
        propString(ctx, opt, "ownerTag"),
        fnVal,
        false,
        capabilityImplsOf(ctx, opt),
        capabilityMergeOf(ctx, opt),
        capabilityPhasesOf(ctx, opt),
        static_cast<int32_t>(propInt64(ctx, opt, "priority", 0)),
        static_cast<int32_t>(propInt64(ctx, opt, "timeoutMs", 0))
    );
    JS_FreeValue(ctx, fnVal);
    return out;
}

/// 撤销本实例的一条能力实现行 (`unprovideCapability`)
JSValue JsEngine::capabilityUnprovideValue(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesInterface* caps,
    int                              argc,
    JSValueConst*                    argv
) {
    if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(ctx, "unprovideCapability: (id, ownerTag?) required");
    }
    pctx->engine->unprovideCapabilityRow(
        ctx,
        pctx,
        caps,
        jsToCppString(ctx, argv[0]),
        argc >= 2 && JS_IsString(argv[1]) ? jsToCppString(ctx, argv[1]) : std::string{}
    );
    return JS_TRUE;
}

/// 能力清单 (`listCapabilities`; Promise<数组>)
JSValue JsEngine::capabilityListValue(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesInterface* caps
) {
    const PluginxxHost* host = pctx->host;
    if (caps == nullptr || caps->list_capabilities == nullptr) {
        return JS_NewArray(ctx);
    }
    auto* engine = pctx->engine;
    return tableOpPromise(
        ctx,
        host,
        engine,
        [caps, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
            return caps->list_capabilities(host, cb, ud, err);
        },
        [](JSContext* c, const JsTableResult& r) -> JSValue {
            if (!r.ok()) {
                return JS_NewArray(c);
            }
            return jsonTextToValue(c, std::string{r.text()}, "<capabilities>");
        }
    );
}

/// 一条能力的声明与实现行 (`capabilityInfo`; Promise<对象|null>)
JSValue JsEngine::capabilityInfoValue(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesInterface* caps,
    int                              argc,
    JSValueConst*                    argv
) {
    const PluginxxHost* host = pctx->host;
    if (caps == nullptr || caps->capability_info == nullptr || argc < 1
        || !JS_IsString(argv[0])) {
        return JS_NULL;
    }
    const std::string id   = jsToCppString(ctx, argv[0]);
    auto*             engine = pctx->engine;
    return tableOpPromise(
        ctx,
        host,
        engine,
        [caps, host, idSvText = std::string(id)](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
            auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
            return caps->capability_info(host, &idSv, cb, ud, err);
        },
        [](JSContext* c, const JsTableResult& r) -> JSValue {
            if (!r.ok()) {
                return JS_NULL; ///< 未声明 / 没有任何实现行
            }
            return jsonTextToValue(c, std::string{r.text()}, "<capability>");
        }
    );
}

/// 调用一条能力 (`invokeCapability`): 始终返回 Promise, 结算成 `{ok, status, value|error}`
///
/// 同步等待会让"同引擎里 A 脚本调 B 脚本"自锁, 因此完成回调只投递回 JS 线程结算。
JSValue JsEngine::capabilityInvokeValue(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesInterface* caps,
    int                              argc,
    JSValueConst*                    argv
) {
    if (caps == nullptr || caps->invoke_capability == nullptr) {
        return throwJsError(ctx, "invokeCapability: host lacks capabilities interface");
    }
    if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(ctx, "invokeCapability: (id, args?, options?) required");
    }
    auto*             engine   = pctx->engine;
    const PluginxxHost* host   = pctx->host;
    const std::string id       = jsToCppString(ctx, argv[0]);
    const std::string argsJson = argc >= 2 ? argsJsonText(ctx, argv[1]) : std::string{"{}"};
    int32_t           phase    = 0;
    int32_t           timeoutMs = -1; ///< -1 = 用声明里的超时
    if (argc >= 3 && JS_IsObject(argv[2])) {
        phase     = static_cast<int32_t>(propInt64(ctx, argv[2], "phase", 0));
        timeoutMs = static_cast<int32_t>(propInt64(ctx, argv[2], "timeoutMs", -1));
    }
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }
    auto bridge     = std::make_shared<JsCapInvokeBridge>();
    bridge->engine  = engine;
    bridge->ctx     = ctx;
    bridge->resolve = resolving[0];
    bridge->reject  = resolving[1];
    JsCapInvokeBridge* rawBridge = bridge.get();
    {
        std::lock_guard<std::mutex> lk(engine->capMtx_);
        engine->capInvokes_[rawBridge] = bridge;
    }
    auto idSv   = agentxx::plugin::PluginStringView::from(id.data(), id.size());
    auto argsSv = agentxx::plugin::PluginStringView::from(argsJson.data(), argsJson.size());
    PluginxxString          err{nullptr, 0};
    PluginxxOperatorHandle* handle = caps->invoke_capability(
        host,
        pctx->scope(),
        &idSv,
        &argsSv,
        phase,
        timeoutMs,
        &JsEngine::capInvokeDone,
        rawBridge,
        &err
    );
    if (handle == nullptr) {
        // 真正被拒 (能力未声明 / 没有实现行): 也走 resolve, 业务结论看 ok
        std::string message = "capability is not available";
        if (err.data) {
            message.assign(err.data, static_cast<size_t>(err.size));
            agentxx::plugin::PluginString::free(host, &err);
        }
        // 未受理: 没有完成回调, 当场按失败结算 (仍在 JS 线程)
        bridge->settled.store(true, std::memory_order_release);
        engine->settleCapInvoke(rawBridge, PLUGINXX_OPERATOR_FAILED, std::move(message));
    }
    return promise;
}

/// `jsonEscape(text)` → 转义成可直接放进 JSON 字符串的内容
JSValue JsEngine::jsonEscapeValue(
    JSContext*               ctx,
    JsPluginCtx*             pctx,
    const PluginxxJsonInterface* jsonInterface,
    int                      argc,
    JSValueConst*            argv
) {
    const PluginxxHost* host = pctx->host;
    if (jsonInterface == nullptr || jsonInterface->json_escape == nullptr || argc < 1) {
        return JS_NewString(ctx, "");
    }
    const std::string s  = jsToCppString(ctx, argv[0]);
    auto              sv = agentxx::plugin::PluginStringView::from(s.data(), s.size());
    PluginxxString    out{nullptr, 0};
    if (jsonInterface->json_escape(host, &sv, &out) != PLUGINXX_RESULT_OK || out.data == nullptr) {
        return JS_NewString(ctx, "");
    }
    JSValue escaped = JS_NewStringLen(ctx, out.data, static_cast<size_t>(out.size));
    agentxx::plugin::PluginString::free(host, &out);
    return escaped;
}

/// `jsonGetString(jsonText, key)` → 取顶层字符串字段 (不是字符串给空串)
JSValue JsEngine::jsonGetStringValue(
    JSContext*               ctx,
    JsPluginCtx*             pctx,
    const PluginxxJsonInterface* jsonInterface,
    int                      argc,
    JSValueConst*            argv
) {
    const PluginxxHost* host = pctx->host;
    if (jsonInterface == nullptr || jsonInterface->json_get_string == nullptr || argc < 2) {
        return JS_NewString(ctx, "");
    }
    const std::string jsonText
        = JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0]) : argsJsonText(ctx, argv[0]);
    const std::string key = jsToCppString(ctx, argv[1]);
    auto              jsonSv = agentxx::plugin::PluginStringView::from(
        jsonText.data(),
        jsonText.size()
    );
    auto keySv = agentxx::plugin::PluginStringView::from(key.data(), key.size());
    PluginxxString out{nullptr, 0};
    if (jsonInterface->json_get_string(host, &jsonSv, &keySv, &out) != PLUGINXX_RESULT_OK
        || out.data == nullptr) {
        return JS_NewString(ctx, "");
    }
    JSValue value = JS_NewStringLen(ctx, out.data, static_cast<size_t>(out.size));
    agentxx::plugin::PluginString::free(host, &out);
    return value;
}
