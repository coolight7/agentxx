/// agent 侧 JS 桥: bridgeCall 的 magic 分派与路径权限批量查询
#include "js_engine_helpers.h"

namespace {

/// checkPaths / filterPaths 分批查询的共享状态
/// - 每批的完成回调持本对象的强引用; 本对象不存回调, 因此没有自引用环
/// - `sessionId` 按值持有: 后续批次在本函数返回之后才提交, 不能存视图
struct PathQueryState {
    const PluginxxHost*                 host   = nullptr;
    JsEngine*                           engine = nullptr;
    JSContext*                          ctx    = nullptr;
    const AgentxxPluginPermissionIface* iface  = nullptr;
    JsPluginCtx*                        pctx   = nullptr;
    std::string                         sessionId;
    int32_t                             scope       = 0;
    std::shared_ptr<std::vector<std::string>> paths;
    std::shared_ptr<std::vector<int32_t>>     decisions;
    bool                                      filterMode = false;
};

/// 提交一批路径权限判定; 前一批完成后才提交下一批, 末批结算成数组
JSValue runPathQueryStep(const std::shared_ptr<PathQueryState>& st, size_t start) {
    constexpr size_t kBatch = 512; ///< 单次提交上限 (与 kit 的 filterPathPermissions 一致)
    const size_t     count  = std::min<size_t>(kBatch, st->paths->size() - start);
    auto             views  = std::make_shared<std::vector<PluginxxStringView>>();
    views->reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const auto& p = (*st->paths)[start + i];
        views->push_back(agentxx::plugin::PluginStringView::from(p.data(), p.size()));
    }
    auto querySp         = std::make_shared<AgentxxPluginPermissionPathQuery>();
    querySp->struct_size = sizeof(AgentxxPluginPermissionPathQuery);
    querySp->scope       = st->scope;
    querySp->path_count  = static_cast<int32_t>(count);
    querySp->session_id
        = agentxx::plugin::PluginStringView::from(st->sessionId.data(), st->sessionId.size());
    querySp->paths = views->data();
    // start 在本调用内同步执行: 查询对象与路径视图活到接口返回
    return tableOpPromise(
        st->ctx,
        st->host,
        st->engine,
        [iface = st->iface, host = st->host, pctx = st->pctx, querySp](
            PluginxxOperatorCallback cb,
            void*                     ud,
            PluginxxString*           err
        ) {
            return iface->check_paths(host, pctx->scope(), querySp.get(), cb, ud, err);
        },
        [st, start, count](JSContext* c, const JsTableResult& r) -> JSValue {
            if (!r.ok()) {
                return JS_NULL; ///< 查询不可用: 调用方按"不过滤"处理
            }
            std::vector<int32_t> batch;
            try {
                auto arr = utilxx_base::Json::parse(std::string{r.text()});
                if (!arr.is_array()) {
                    return JS_NULL;
                }
                batch.reserve(arr.size());
                for (const auto& item : arr) {
                    batch.push_back(
                        item.is_number_integer()
                            ? item.get<int32_t>()
                            : AGENTXX_PLUGIN_PERMISSION_DECISION_ASK
                    );
                }
            } catch (const utilxx_base::Json::exception&) {
                return JS_NULL;
            }
            if (batch.size() != count) {
                return JS_NULL;
            }
            for (size_t i = 0; i < count; ++i) {
                (*st->decisions)[start + i] = batch[i];
            }
            if (start + count < st->paths->size()) {
                return runPathQueryStep(st, start + count);
            }
            JSValue  out = JS_NewArray(c);
            uint32_t n   = 0;
            for (size_t i = 0; i < st->paths->size(); ++i) {
                const bool allowed
                    = (*st->decisions)[i] == AGENTXX_PLUGIN_PERMISSION_DECISION_ALLOW;
                if (st->filterMode) {
                    if (allowed) {
                        const auto& p = (*st->paths)[i];
                        JS_SetPropertyUint32(
                            c,
                            out,
                            n++,
                            JS_NewStringLen(c, p.data(), p.size())
                        );
                    }
                    continue;
                }
                const char* name
                    = allowed
                          ? "allow"
                          : ((*st->decisions)[i] == AGENTXX_PLUGIN_PERMISSION_DECISION_DENY
                                 ? "deny"
                                 : "ask");
                JS_SetPropertyUint32(c, out, static_cast<uint32_t>(i), JS_NewString(c, name));
            }
            return out;
        }
    );
}

} // namespace

JSValue JsEngine::bridgeCall(
    JSContext*    ctx,
    JSValueConst  this_val,
    int           argc,
    JSValueConst* argv,
    int           magic
) {
    (void)this_val;
    auto* pctx = pluginCtxOf(ctx);
    if (!pctx || !pctx->host || !pctx->engine) {
        return JS_ThrowInternalError(ctx, "agentxx bridge: plugin context invalid");
    }
    auto* engine = pctx->engine;
    if (engine->isClientSide()) {
        // client 侧脚本: 只用 client 表 (agent 专有表在客户端不存在)
        return clientBridgeCall(ctx, argc, argv, magic, pctx);
    }
    const PluginxxHost* host = pctx->host;
    // COM 风格接口表查询 (进程级静态数据; 各能力经稳定 IID 分发)
    const agentxx::plugin::AgentIfaces iface  = agentxx::plugin::AgentIfaces::query(host);
    (void)engine;

    /// 会话消息只读成员 (get / count) 的 JS 桥
    /// - `asArray` = true 时把 `payload` 按 JSON 数组给出, 否则按整数给出
    /// - 参数不合法 / 主程序未实现该成员时返回空数组 / -1 (与旧行为一致)
    auto sessionMessageReadJs = [&](bool asArray, JSValueConst sessionArg, auto member) -> JSValue {
        if (!iface.session) {
            return asArray ? JS_NewArray(ctx) : JS_NewInt64(ctx, -1);
        }
        const auto fn = member(iface.session);
        if (!fn) {
            return asArray ? JS_NewArray(ctx) : JS_NewInt64(ctx, -1);
        }
        const std::string sessionId
            = JS_IsString(sessionArg) ? jsToCppString(ctx, sessionArg) : std::string{};
        if (sessionId.empty()) {
            return asArray ? JS_NewArray(ctx) : JS_NewInt64(ctx, -1);
        }
        return tableOpPromise(
            ctx,
            host,
            engine,
            [host, pctx, fn, sidSvText = std::string(sessionId)](
                PluginxxOperatorCallback cb,
                void*                     opUd,
                PluginxxString*           err
            ) {
                auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                return fn(host, pctx->scope(), &sidSv, cb, opUd, err); },
            [asArray](JSContext* c, const JsTableResult& r) -> JSValue {
                if (asArray) {
                    if (!r.ok()) {
                        return JS_NewArray(c);
                    }
                    JSValue arr = jsonTextToValue(c, r.payload, "<messages>");
                    if (!JS_IsArray(arr)) {
                        JS_FreeValue(c, arr);
                        return JS_NewArray(c);
                    }
                    return arr;
                }
                if (!r.ok()) {
                    return JS_NewInt64(c, -1);
                }
                int64_t count = -1;
                try {
                    count = std::stoll(std::string{r.text()});
                } catch (...) {
                    count = -1;
                }
                return JS_NewInt64(c, count);
            }
        );
    };

    /// 会话消息写入成员 (set / append / update) 的 JS 桥
    /// - 第二个参数可以是 JS 数组/对象, 也可以是 JSON 文本
    /// - 成功后 resolve 成解析后的 JSON (id 数组或 `{updated, missing}`), 失败给 null
    auto sessionMessageWriteJs
        = [&](JSValueConst sessionArg, JSValueConst messagesArg, auto member) -> JSValue {
        if (!iface.session) {
            return JS_NULL;
        }
        const auto fn = member(iface.session);
        if (!fn) {
            return JS_NULL;
        }
        const std::string sessionId
            = JS_IsString(sessionArg) ? jsToCppString(ctx, sessionArg) : std::string{};
        if (sessionId.empty()) {
            return JS_NULL;
        }
        std::string body
            = JS_IsUndefined(messagesArg) ? std::string{} : valueToJsonString(ctx, messagesArg);
        return tableOpPromise(
            ctx,
            host,
            engine,
            [host, pctx, fn, sidSvText = std::string(sessionId), bodySvText = std::string(body)](
                PluginxxOperatorCallback cb,
                void*                     opUd,
                PluginxxString*           err
            ) {
                auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                auto bodySv = agentxx::plugin::PluginStringView::from(bodySvText.data(), bodySvText.size());
                return fn(host, pctx->scope(), &sidSv, &bodySv, cb, opUd, err); },
            [](JSContext* c, const JsTableResult& r) -> JSValue {
                if (!r.ok() || r.payload.empty()) {
                    return JS_NULL;
                }
                JSValue out = JS_ParseJSON(c, r.payload.data(), r.payload.size(), "<messages>");
                if (JS_IsException(out)) {
                    JS_FreeValue(c, out);
                    return JS_NULL;
                }
                return out;
            }
        );
    };

    /// 订阅一个频道并把 (topic / handler / 主程序订阅句柄) 记进 agents 数组
    /// - [on_end] 为函数时走 `subscribe_broadcast_ex` (频道被结束时回调一次)
    /// - [optionsJson] 形如 `{"intervalMs":200,"mode":"delay"}` (空 = 不限频)
    /// - `return` Promise<token> (>= 0, 之后传给 unsubscribe / offHook); -1 = 主程序拒绝
    auto subscribeChannel = [&](const std::string& topic,
                                JSValueConst       fn,
                                JSValueConst       on_end,
                                const std::string& optionsJson) -> JSValue {
        if (!iface.broadcasts || !iface.broadcasts->subscribe_broadcast) {
            return JS_ThrowInternalError(ctx, "subscribe: host lacks broadcasts interface");
        }
        auto binding         = std::make_unique<JsHookBinding>();
        binding->engine      = engine;
        binding->instanceKey = pctx->instanceKey;
        binding->topic       = topic;
        const bool hasOptions = !optionsJson.empty();
        // 绑定对象先入表: 它的地址已交给主程序 (user_data), 必须活到实例销毁
        JsHookBinding* rawBinding = binding.get();
        pctx->hookBindings.push_back(std::move(binding));
        const bool   wantEnd  = JS_IsFunction(ctx, on_end);
        JSValue      fnKeep   = JS_DupValue(ctx, fn);
        JSValue      endKeep  = wantEnd ? JS_DupValue(ctx, on_end) : JS_UNDEFINED;
        return tableOpPromise(
            ctx,
            host,
            engine,
            [host, iface, pctx, topicSvText = std::string(topic), optSvText = std::string(optionsJson), hasOptions, rawBinding, wantEnd](
                PluginxxOperatorCallback cb,
                void*                     opUd,
                PluginxxString*           err
            ) {
                auto topicSv = agentxx::plugin::PluginStringView::from(topicSvText.data(), topicSvText.size());
                auto optSv = agentxx::plugin::PluginStringView::from(optSvText.data(), optSvText.size());
                const PluginxxStringView* optPtr = hasOptions ? &optSv : nullptr;
                if (wantEnd && iface.broadcasts->subscribe_broadcast_ex) {
                    return iface.broadcasts->subscribe_broadcast_ex(
                        host,
                        pctx->scope(),
                        &topicSv,
                        &JsEngine::eventFire,
                        &JsEngine::eventEndFire,
                        rawBinding,
                        optPtr,
                        cb,
                        opUd,
                        err
                    );
                }
                return iface.broadcasts->subscribe_broadcast(
                    host,
                    pctx->scope(),
                    &topicSv,
                    &JsEngine::eventFire,
                    rawBinding,
                    optPtr,
                    cb,
                    opUd,
                    err
                );
            },
            [host, iface, pctx, topic, fnKeep, endKeep, rawBinding, wantEnd](
                JSContext*           c,
                const JsTableResult& r
            ) -> JSValue {
                auto* sub = r.ok() ? pluginxx::pluginxxSubscriptionFromText(r.text()) : nullptr;
                if (sub == nullptr) {
                    JS_FreeValue(c, fnKeep);
                    if (wantEnd) {
                        JS_FreeValue(c, endKeep);
                    }
                    return JS_NewInt32(c, -1);
                }
                // token = agents 数组下标
                JSValue  lenVal = JS_GetPropertyStr(c, pctx->agents, "length");
                uint32_t len    = 0;
                JS_ToUint32(c, &len, lenVal);
                JS_FreeValue(c, lenVal);
                rawBinding->token = static_cast<int64_t>(len);
                JSValue entry     = JS_NewObject(c);
                JS_SetPropertyStr(c, entry, "topic", JS_NewString(c, topic.c_str()));
                JS_SetPropertyStr(c, entry, "handler", fnKeep);
                if (wantEnd) {
                    JS_SetPropertyStr(c, entry, "onEnd", endKeep);
                }
                JS_SetPropertyStr(
                    c,
                    entry,
                    "token",
                    JS_NewInt32(c, static_cast<int32_t>(len))
                );
                // 主程序订阅句柄: 拆高低 32 位存储 (JS number 为 double, 直接存指针
                // 会丢低位精度; BigInt 依赖 libbf 未裁剪)
                uint64_t subPtr = reinterpret_cast<uint64_t>(sub);
                JS_SetPropertyStr(
                    c,
                    entry,
                    "subPtrLo",
                    JS_NewInt32(c, static_cast<int32_t>(subPtr & 0xFFFFFFFFu))
                );
                JS_SetPropertyStr(
                    c,
                    entry,
                    "subPtrHi",
                    JS_NewInt32(c, static_cast<int32_t>(subPtr >> 32))
                );
                JS_SetPropertyUint32(c, pctx->agents, len, entry);
                pctx->rollbackActions.push_back([host, bc = iface.broadcasts, sub]() {
                    agentxx::plugin::unsubscribePluginBroadcastNoWait(host, bc, sub);
                });
                return JS_NewInt32(c, static_cast<int32_t>(len));
            }
        );
    };

    /// 退订一个 token (agents 数组下标); 已经是空的就什么也不做
    auto unsubscribeToken = [&](uint32_t token) {
        JSValue entry = JS_GetPropertyUint32(ctx, pctx->agents, token);
        if (JS_IsObject(entry)) {
            // 释放主程序订阅 (防频道继续投递到已退订的 JS 插件;
            // 退订后主程序不再回调, 插件卸载时也无残留)
            uint64_t subPtr = 0;
            JSValue  loV    = JS_GetPropertyStr(ctx, entry, "subPtrLo");
            JSValue  hiV    = JS_GetPropertyStr(ctx, entry, "subPtrHi");
            uint32_t lo = 0, hi = 0;
            JS_ToUint32(ctx, &lo, loV);
            JS_ToUint32(ctx, &hi, hiV);
            JS_FreeValue(ctx, loV);
            JS_FreeValue(ctx, hiV);
            subPtr = (static_cast<uint64_t>(hi) << 32) | lo;
            if (subPtr) {
                // 退订只要副作用: 提交即返回 (JS 线程上不得等表调用)
                agentxx::plugin::unsubscribePluginBroadcastNoWait(
                    host,
                    iface.broadcasts,
                    reinterpret_cast<PluginxxSubscription*>(subPtr)
                );
            }
            JS_SetPropertyUint32(ctx, pctx->agents, token, JS_UNDEFINED);
        }
        JS_FreeValue(ctx, entry);
    };

    /// 取消订阅某个频道的全部处理器
    auto unsubscribeTopic = [&](const std::string& topic) {
        JSValue  lenVal = JS_GetPropertyStr(ctx, pctx->agents, "length");
        uint32_t len    = 0;
        JS_ToUint32(ctx, &len, lenVal);
        JS_FreeValue(ctx, lenVal);
        for (uint32_t i = 0; i < len; ++i) {
            JSValue entry = JS_GetPropertyUint32(ctx, pctx->agents, i);
            if (!JS_IsObject(entry)) {
                JS_FreeValue(ctx, entry);
                continue;
            }
            JSValue     topicVal = JS_GetPropertyStr(ctx, entry, "topic");
            std::string entryTopic;
            if (JS_IsString(topicVal)) {
                entryTopic = jsToCppString(ctx, topicVal);
            }
            JS_FreeValue(ctx, topicVal);
            JS_FreeValue(ctx, entry);
            if (entryTopic == topic) {
                unsubscribeToken(i);
            }
        }
    };

    switch (magic) {
        case B_REGISTER_TOOL: {
            if (!iface.tools || !iface.tools->register_tool) {
                return JS_ThrowInternalError(ctx, "registerTool: host lacks tools interface");
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerTool: spec object required");
            }
            auto        specObj = argv[0];
            std::string name   = propString(ctx, specObj, "name");
            std::string desc   = propString(ctx, specObj, "description");
            JSValue     params = JS_GetPropertyStr(ctx, specObj, "parameters");
            std::string paramsJson = "{}";
            if (JS_IsObject(params)) {
                JSValue json = JS_JSONStringify(ctx, params, JS_UNDEFINED, JS_UNDEFINED);
                if (!JS_IsException(json)) {
                    const char* s = JS_ToCString(ctx, json);
                    if (s) {
                        paramsJson = s;
                        JS_FreeCString(ctx, s);
                    }
                    JS_FreeValue(ctx, json);
                } else {
                    JS_FreeValue(ctx, json);
                }
            }
            JS_FreeValue(ctx, params);
            JSValue execFn = JS_GetPropertyStr(ctx, specObj, "execute");
            if (name.empty() || !JS_IsFunction(ctx, execFn)) {
                JS_FreeValue(ctx, execFn);
                return JS_ThrowTypeError(ctx, "registerTool: name and execute function required");
            }

            // 工具绑定 (主程序 execute 回调 → 本插件)
            auto binding    = std::make_unique<JsToolBinding>();
            binding->engine = engine;
            binding->instanceKey = pctx->instanceKey;
            binding->name   = name;

            AgentxxPluginToolSpec spec{};
            spec.struct_size = sizeof(AgentxxPluginToolSpec);
            spec.name        = agentxx::plugin::PluginStringView::from(name.data(), name.size());
            spec.description = agentxx::plugin::PluginStringView::from(desc.data(), desc.size());
            spec.parameters_json
                = agentxx::plugin::PluginStringView::from(paramsJson.data(), paramsJson.size());
            // 与 C++ kit 的 tool 同一组可选项:
            // - timeoutMs: 本次调用的默认超时 (0 = 不限), 超时按普通失败结束
            // - autoSummary / parallelSafe / repeatCallCheck: 工具行为标志 (见 plugin_api.h)
            // - synchronousOnly / asynchronousOnly: 启动方式 (都未声明 = 直接调用与放后台都可以)
            spec.default_timeout_ms = propInt64(ctx, specObj, "timeoutMs", 0);
            int32_t flags           = AGENTXX_PLUGIN_TOOL_FLAG_NONE;
            if (propBool(ctx, specObj, "autoSummary", false)) {
                flags |= AGENTXX_PLUGIN_TOOL_FLAG_AUTO_SUMMARY;
            }
            if (propBool(ctx, specObj, "parallelSafe", false)) {
                flags |= AGENTXX_PLUGIN_TOOL_FLAG_PARALLEL_SAFE;
            }
            if (propBool(ctx, specObj, "repeatCallCheck", false)) {
                flags |= AGENTXX_PLUGIN_TOOL_FLAG_REPEAT_CALL_CHECK;
            }
            if (propBool(ctx, specObj, "synchronousOnly", false)) {
                flags |= AGENTXX_PLUGIN_TOOL_FLAG_SYNCHRONOUS_ONLY;
            }
            if (propBool(ctx, specObj, "asynchronousOnly", false)) {
                flags |= AGENTXX_PLUGIN_TOOL_FLAG_ASYNCHRONOUS_ONLY;
            }
            spec.flags = flags;
            // 统一异步操作模型: 异步桥 (JS 线程完成时经通知器上报)
            spec.execute_start  = &JsEngine::toolExecuteStart;
            spec.execute_cancel = &JsEngine::toolExecuteCancel;
            spec.user_data      = binding.get();
            // 工具登记: 登记成功后才能在 JS 侧工具表里出现 (供 callTool 内联执行)
            // 绑定对象先入表 (它的地址已交给 spec.user_data, 必须活到实例销毁)
            pctx->toolBindings.push_back(std::move(binding));
            return tableOpPromise(
                ctx,
                host,
                engine,
                [host, iface, pctx, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.tools->register_tool(host, pctx->scope(), &spec, cb, ud, err);
                },
                [host, iface, pctx, name, desc, execFn](
                    JSContext*           c,
                    const JsTableResult& r
                ) -> JSValue {
                    if (!r.ok()) {
                        XX_LOGW(
                            "interpreter.js: registerTool {} registration failed: {}",
                            name,
                            r.startError.empty() ? r.payload : r.startError
                        );
                        JS_FreeValue(c, execFn);
                        return JS_FALSE;
                    }
                    // JS 侧工具表登记 (供 JS 内 callTool 内联执行)
                    JSValue entry = JS_NewObject(c);
                    JS_SetPropertyStr(c, entry, "execute", JS_DupValue(c, execFn));
                    JS_SetPropertyStr(c, entry, "name", JS_NewString(c, name.c_str()));
                    JS_SetPropertyStr(c, entry, "description", JS_NewString(c, desc.c_str()));
                    JS_SetPropertyStr(c, pctx->tools, name.c_str(), entry);
                    JS_FreeValue(c, execFn);

                    // 脚本初始化事务: 注册成功登记撤销动作 (顶层失败/实例卸载时回滚)
                    pctx->rollbackActions.push_back(
                        [host, toolsIface = iface.tools, pctxRaw = pctx, name]() {
                            if (toolsIface == nullptr || toolsIface->unregister_tool == nullptr) {
                                return;
                            }
                            submitTableOpNoWait(
                                host,
                                [toolsIface, host, pctxRaw, nameSvText = std::string(name)](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                                    return toolsIface->unregister_tool(
                                        host,
                                        pctxRaw->scope(),
                                        &nameSv,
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

        case B_UNREGISTER_TOOL: {
            if (!iface.tools || !iface.tools->unregister_tool) {
                return JS_ThrowInternalError(ctx, "unregisterTool: host lacks tools interface");
            }
            std::string name = argc >= 1 ? jsToCppString(ctx, argv[0]) : "";
            if (name.empty()) {
                return JS_ThrowTypeError(ctx, "unregisterTool: name required");
            }
            JS_SetPropertyStr(ctx, pctx->tools, name.c_str(), JS_UNDEFINED);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [host, iface, pctx, nameSvText = std::string(name)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                    return iface.tools->unregister_tool(host, pctx->scope(), &nameSv, cb, ud, err);
                },
                [](JSContext*, const JsTableResult&) -> JSValue { return JS_UNDEFINED; }
            );
        }

        case B_CALL_TOOL: {
            if (argc < 1) {
                return JS_ThrowTypeError(ctx, "callTool: name required");
            }
            std::string name     = jsToCppString(ctx, argv[0]);
            std::string argsJson = "{}";
            if (argc >= 2) {
                if (JS_IsString(argv[1])) {
                    argsJson = jsToCppString(ctx, argv[1]);
                } else if (JS_IsObject(argv[1])) {
                    JSValue json = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
                    if (!JS_IsException(json)) {
                        argsJson = jsToCppString(ctx, json);
                        JS_FreeValue(ctx, json);
                    } else {
                        JS_FreeValue(ctx, json);
                    }
                }
            }
            std::string sessionId = argc >= 3 ? jsToCppString(ctx, argv[2]) : "";

            // callTool 始终返回 Promise, 完成事件回到 JS 线程 settle。
            // - 本引擎 JS 工具: 同线程执行并把结果/内部 Promise 链到外层 Promise
            //   (不阻塞等待, 内部 Promise 由外层驱动的 job/timer/队列泵推进)
            // - 主程序插件工具: call_tool + 完成回调投递回 JS 线程 (不再
            //   call_tool 的完成回调投递回 JS 线程, 消除 A/B 脚本互调自锁)
            JSValue resolving[2];
            JSValue promise = JS_NewPromiseCapability(ctx, resolving);
            if (JS_IsException(promise)) {
                return promise;
            }

            // 1) 本引擎 JS 工具: 同线程内联执行 (防自锁)
            JSValue entry = JS_GetPropertyStr(ctx, pctx->tools, name.c_str());
            if (JS_IsObject(entry)) {
                JSValue execFn = JS_GetPropertyStr(ctx, entry, "execute");
                JS_FreeValue(ctx, entry);
                if (JS_IsFunction(ctx, execFn)) {
                    JSValue argsObj
                        = JS_ParseJSON(ctx, argsJson.c_str(), argsJson.size(), "<args>");
                    if (JS_IsException(argsObj)) {
                        JS_FreeValue(ctx, argsObj);
                        argsObj = JS_NewObject(ctx);
                    }
                    JSValue ctxObj = JS_NewObject(ctx);
                    JS_SetPropertyStr(
                        ctx,
                        ctxObj,
                        "sessionId",
                        JS_NewString(ctx, sessionId.c_str())
                    );
                    JS_SetPropertyStr(ctx, ctxObj, "toolCallId", JS_NewString(ctx, "js_call"));
                    JSValue argv2[2] = {argsObj, ctxObj};
                    JSValue ret      = JS_Call(ctx, execFn, JS_UNDEFINED, 2, argv2);
                    JS_FreeValue(ctx, argsObj);
                    JS_FreeValue(ctx, ctxObj);
                    JsEngine::chainCallResult(ctx, ret, resolving[0], resolving[1]);
                    JS_FreeValue(ctx, ret);
                    JS_FreeValue(ctx, execFn);
                    return promise;
                }
                JS_FreeValue(ctx, execFn);
                JsEngine::rejectCallNow(
                    ctx,
                    resolving[0],
                    resolving[1],
                    fmt::format("callTool: execute not a function: {}", name)
                );
                return promise;
            }
            JS_FreeValue(ctx, entry);

            // 2) 主程序插件工具: 异步互调, 完成回调经 JS 线程 settle
            if (!iface.tools || !iface.tools->call_tool) {
                JsEngine::rejectCallNow(
                    ctx,
                    resolving[0],
                    resolving[1],
                    "callTool: host lacks tools interface"
                );
                return promise;
            }
            auto* bridge    = new JsCallBridge{};
            bridge->engine  = engine;
            bridge->ctx     = ctx;
            bridge->resolve = resolving[0];
            bridge->reject  = resolving[1];
            auto  nameSv = agentxx::plugin::PluginStringView::from(name.data(), name.size());
            auto argsSv = agentxx::plugin::PluginStringView::from(argsJson.data(), argsJson.size());
            auto sidSv
                = agentxx::plugin::PluginStringView::from(sessionId.data(), sessionId.size());
            PluginxxString err{nullptr, 0};
            auto*          handle = iface.tools->call_tool(
                host,
                pctx->scope(),
                &nameSv,
                &argsSv,
                &sidSv,
                &JsEngine::onCallToolDone,
                bridge,
                &err
            );
            if (!handle) {
                std::string errStr
                    = err.data ? std::string(err.data, err.size) : "call_tool failed";
                if (err.data) {
                    agentxx::plugin::PluginString::free(host, &err);
                }
                bridge->settled.store(true, std::memory_order_release);
                JsEngine::rejectCallNow(ctx, bridge->resolve, bridge->reject, errStr);
                delete bridge;
                return promise;
            }
            return promise;
        }

        case B_GET_SHARE_STORE: {
            if (!iface.session || !iface.session->get_share_store) {
                return JS_ThrowInternalError(ctx, "getShareStore: host lacks session interface");
            }
            std::string sessionId = argc >= 1 ? jsToCppString(ctx, argv[0]) : "";
            int64_t     id        = 0;
            if (argc >= 2) {
                JS_ToInt64(ctx, &id, argv[1]);
            }
            // 命名空间缺省 = tool
            std::string ns = argc >= 3 ? jsToCppString(ctx, argv[2]) : "";
            return tableOpPromise(
                ctx,
                host,
                engine,
                [host, iface, pctx, sidSvText = std::string(sessionId), nsSvText = std::string(ns), id](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                    auto nsSv = agentxx::plugin::PluginStringView::from(nsSvText.data(), nsSvText.size());
                    return iface.session->get_share_store(
                        host,
                        pctx->scope(),
                        &sidSv,
                        &nsSv,
                        id,
                        cb,
                        ud,
                        err
                    );
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    // 取不到 (未分配 / 不可读) 给 null, 与取到空文本区分开
                    if (!r.ok()) {
                        return JS_NULL;
                    }
                    return JS_NewStringLen(c, r.payload.data(), r.payload.size());
                }
            );
        }

        case B_LOG: {
            int level = 2;
            if (argc >= 1 && JS_IsNumber(argv[0])) {
                int32_t lv = 0;
                JS_ToInt32(ctx, &lv, argv[0]);
                level = lv;
            }
            std::string msg   = argc >= 2 ? jsToCppString(ctx, argv[1]) : "";
            auto        msgSv = agentxx::plugin::PluginStringView::from(msg.data(), msg.size());
            if (iface.log && iface.log->log) {
                iface.log->log(host, level, &msgSv);
            }
            return JS_UNDEFINED;
        }

        case B_REGISTER_HOOK: {
            // onHook(point, fn): 通知点已是"通知型功能埋点", 等价于订阅同名广播频道
            // (序号约定不变: 0 = 轮次开始 … 6 = 工具结束)
            if (argc < 2 || !JS_IsNumber(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "onHook: (point, fn) required");
            }
            int32_t point = 0;
            JS_ToInt32(ctx, &point, argv[0]);
            const auto pointId = hookPointIdOf(point);
            if (pointId.empty()) {
                return JS_ThrowTypeError(ctx, "onHook: point out of range");
            }
            const std::string topic{pointId};
            // 覆盖语义: 同一个点的旧处理器先退订 (每插件每个点至多一个)
            unsubscribeTopic(topic);
            return subscribeChannel(topic, argv[1], JS_UNDEFINED, std::string{});
        }

        case B_UNREGISTER_HOOK: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "offHook: point required");
            }
            int32_t point = 0;
            JS_ToInt32(ctx, &point, argv[0]);
            const auto pointId = hookPointIdOf(point);
            if (!pointId.empty()) {
                unsubscribeTopic(std::string{pointId});
            }
            return JS_UNDEFINED;
        }

        case B_SUBSCRIBE: {
            if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "subscribe: (topic, handler, options?) required");
            }
            const std::string topic = jsToCppString(ctx, argv[0]);
            // 可选第三参: {intervalMs, mode, onEnd} —— 与 C++ 侧
            // `subscribePluginBroadcast` + `subscribe_broadcast_ex` 同一套语义
            JSValue     onEnd = JS_UNDEFINED;
            std::string optionsJson;
            if (argc >= 3 && JS_IsObject(argv[2])) {
                optionsJson      = subscribeOptionsJsonOf(ctx, argv[2]);
                JSValue onEndVal = JS_GetPropertyStr(ctx, argv[2], "onEnd");
                if (JS_IsFunction(ctx, onEndVal)) {
                    onEnd = onEndVal; ///< 接管引用, 下面 Free
                } else {
                    JS_FreeValue(ctx, onEndVal);
                }
            }
            JSValue out = subscribeChannel(topic, argv[1], onEnd, optionsJson);
            JS_FreeValue(ctx, onEnd);
            return out;
        }

        case B_UNSUBSCRIBE: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "unsubscribe: token required");
            }
            uint32_t token = 0;
            JS_ToUint32(ctx, &token, argv[0]);
            unsubscribeToken(token);
            return JS_UNDEFINED;
        }

        case B_PUBLISH: {
            std::string topic   = argc >= 1 ? jsToCppString(ctx, argv[0]) : "";
            std::string payload = "{}";
            if (argc >= 2) {
                if (JS_IsString(argv[1])) {
                    payload = jsToCppString(ctx, argv[1]);
                } else if (JS_IsObject(argv[1])) {
                    JSValue json = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
                    if (!JS_IsException(json)) {
                        payload = jsToCppString(ctx, json);
                        JS_FreeValue(ctx, json);
                    } else {
                        JS_FreeValue(ctx, json);
                    }
                }
            }
            auto topicSv = agentxx::plugin::PluginStringView::from(topic.data(), topic.size());
            auto paySv   = agentxx::plugin::PluginStringView::from(payload.data(), payload.size());
            // 发一条状态: 只要副作用, 不等结果 (JS 线程上不得等表调用)
            agentxx::plugin::publishPluginBroadcastNoWait(
                host,
                iface.broadcasts,
                topicSv,
                paySv
            );
            return JS_UNDEFINED;
        }

        case B_SET_TIMEOUT: {
            if (argc < 2 || !JS_IsFunction(ctx, argv[0])) {
                return JS_ThrowTypeError(ctx, "setTimeout: (fn, ms) required");
            }
            double ms = 0;
            JS_ToFloat64(ctx, &ms, argv[1]);
            auto              id = ++engine->timerSeq_;
            JsEngine::JsTimer t;
            t.due = std::chrono::steady_clock::now()
                    + std::chrono::milliseconds(static_cast<int64_t>(ms < 0 ? 0 : ms));
            t.instanceKey       = pctx->instanceKey;
            t.owner             = pctx->self;
            t.fn                = JS_DupValue(ctx, argv[0]);
            engine->timers_[id] = std::move(t);
            ++engine->timerEpoch_; // 定时器集合变化: 唤醒等待中的 JS 线程重算
            engine->cv_.notify_all();
            return JS_NewInt32(ctx, static_cast<int32_t>(id));
        }

        case B_CLEAR_TIMEOUT: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "clearTimeout: id required");
            }
            int32_t id = 0;
            JS_ToInt32(ctx, &id, argv[0]);
            auto it = engine->timers_.find(static_cast<uint64_t>(id));
            if (it != engine->timers_.end()) {
                ++engine->timerEpoch_;
                JS_FreeValue(ctx, it->second.fn);
                engine->timers_.erase(it);
            }
            return JS_UNDEFINED;
        }

        case B_LIST_PLUGINS: {
            if (!iface.plugins || !iface.plugins->list_plugins) {
                return JS_ThrowInternalError(ctx, "listPlugins: host lacks plugins interface");
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.plugins->list_plugins(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NewArray(c);
                    }
                    JSValue out = JS_ParseJSON(c, r.payload.data(), r.payload.size(), "<plugins>");
                    if (JS_IsException(out)) {
                        JS_FreeValue(c, out);
                        out = JS_NewStringLen(c, r.payload.data(), r.payload.size());
                    }
                    return out;
                }
            );
        }

        case B_GET_PLUGIN: {
            if (!iface.plugins || !iface.plugins->get_plugin) {
                return JS_ThrowInternalError(ctx, "getPlugin: host lacks plugins interface");
            }
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "getPlugin: name required");
            }
            std::string name   = jsToCppString(ctx, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, nameSvText = std::string(name)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                    return iface.plugins->get_plugin(host, &nameSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL; // 未安装
                    }
                    JSValue out = JS_ParseJSON(c, r.payload.data(), r.payload.size(), "<plugin>");
                    if (JS_IsException(out)) {
                        JS_FreeValue(c, out);
                        out = JS_NewStringLen(c, r.payload.data(), r.payload.size());
                    }
                    return out;
                }
            );
        }

        // ---- 会话资源扩展 (v8): Skill/Memory/MCP 贡献 ----
        // - 注册失败 (与主配置 yaml/其他插件冲突或主程序不支持) 抛 JS 异常;
        //   注销失败 (不存在/不属于本插件) 返回 false
        case B_ADD_SKILL_DIR:
        case B_ADD_MEMORY_FILE: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "path string required");
            }
            std::string p = jsToCppString(ctx, argv[0]);
            const bool  isSkillDir = (magic == B_ADD_SKILL_DIR);
            if (!iface.resources
                || (isSkillDir ? iface.resources->register_skill_dir == nullptr
                               : iface.resources->register_memory_file == nullptr)) {
                return JS_ThrowInternalError(ctx, "addSkillDir/addMemoryFile: host lacks resources interface");
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, pSvText = std::string(p), isSkillDir](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto pSv = agentxx::plugin::PluginStringView::from(pSvText.data(), pSvText.size());
                    return isSkillDir
                               ? iface.resources->register_skill_dir(
                                     host,
                                     pctx->scope(),
                                     &pSv,
                                     cb,
                                     ud,
                                     err
                                 )
                               : iface.resources->register_memory_file(
                                     host,
                                     pctx->scope(),
                                     &pSv,
                                     cb,
                                     ud,
                                     err
                                 );
                },
                [host, iface, pctx, p, isSkillDir](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    if (!r.ok()) {
                        XX_LOGW(
                            "interpreter.js: resource registration failed (conflicts with another declaration of this plugin or the main config): {}",
                            p
                        );
                        return JS_FALSE;
                    }
                    pctx->rollbackActions.push_back(
                        [host, resIfaces = iface, pctxRaw = pctx, p, isSkillDir]() {
                            if (!resIfaces.resources) {
                                return;
                            }
                            if (isSkillDir && resIfaces.resources->unregister_skill_dir) {
                                submitTableOpNoWait(
                                    host,
                                    [resIfaces, host, pctxRaw, pathSvText = std::string(p)](
                                        PluginxxOperatorCallback cb,
                                        void*                     ud,
                                        PluginxxString*           err
                                    ) {
                                        auto pathSv = agentxx::plugin::PluginStringView::from(pathSvText.data(), pathSvText.size());
                                        return resIfaces.resources->unregister_skill_dir(
                                            host,
                                            pctxRaw->scope(),
                                            &pathSv,
                                            cb,
                                            ud,
                                            err
                                        );
                                    }
                                );
                            } else if (
                                !isSkillDir && resIfaces.resources->unregister_memory_file
                            ) {
                                submitTableOpNoWait(
                                    host,
                                    [resIfaces, host, pctxRaw, pathSvText = std::string(p)](
                                        PluginxxOperatorCallback cb,
                                        void*                     ud,
                                        PluginxxString*           err
                                    ) {
                                        auto pathSv = agentxx::plugin::PluginStringView::from(pathSvText.data(), pathSvText.size());
                                        return resIfaces.resources->unregister_memory_file(
                                            host,
                                            pctxRaw->scope(),
                                            &pathSv,
                                            cb,
                                            ud,
                                            err
                                        );
                                    }
                                );
                            }
                        }
                    );
                    (void)c;
                    return JS_TRUE;
                }
            );
        }

        case B_REMOVE_SKILL_DIR:
        case B_REMOVE_MEMORY_FILE: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "path string required");
            }
            std::string p = jsToCppString(ctx, argv[0]);
            const bool  isSkillDir = (magic == B_REMOVE_SKILL_DIR);
            if (!iface.resources
                || (isSkillDir ? iface.resources->unregister_skill_dir == nullptr
                               : iface.resources->unregister_memory_file == nullptr)) {
                return JS_ThrowInternalError(ctx, "removeSkillDir/removeMemoryFile: host lacks resources interface");
            }
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, pSvText = std::string(p), isSkillDir](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto pSv = agentxx::plugin::PluginStringView::from(pSvText.data(), pSvText.size());
                    return isSkillDir
                               ? iface.resources->unregister_skill_dir(
                                     host,
                                     pctx->scope(),
                                     &pSv,
                                     cb,
                                     ud,
                                     err
                                 )
                               : iface.resources->unregister_memory_file(
                                     host,
                                     pctx->scope(),
                                     &pSv,
                                     cb,
                                     ud,
                                     err
                                 );
                }
            );
        }

        case B_ADD_MCP_SERVER: {
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "addMcpServer: spec object required");
            }
            auto specObj = argv[0];
            // 命名空间: namespace 字段优先, 兼容 name 简写
            std::string ns = propString(ctx, specObj, "namespace");
            if (ns.empty()) {
                ns = propString(ctx, specObj, "name");
            }
            std::string url = propString(ctx, specObj, "url");
            if (ns.empty() || url.empty()) {
                return JS_ThrowTypeError(ctx, "addMcpServer: namespace/name and url required");
            }
            double timeoutSec = 120;
            {
                JSValue tv = JS_GetPropertyStr(ctx, specObj, "timeout");
                if (JS_IsNumber(tv)) {
                    JS_ToFloat64(ctx, &timeoutSec, tv);
                }
                JS_FreeValue(ctx, tv);
            }
            // spec JSON 拼接经主程序 json_escape (防注入/转义错误)
            if (!iface.json) {
                return JS_ThrowInternalError(ctx, "addMcpServer: json interface unavailable");
            }
            if (!iface.resources || !iface.resources->register_mcp_server) {
                return JS_ThrowInternalError(ctx, "addMcpServer: host lacks resources interface");
            }
            long long   t    = static_cast<long long>(timeoutSec < 0 ? 0 : timeoutSec);
            std::string spec = fmt::format(
                "{{\"namespace\":{},\"url\":{},\"timeout\":{}}}",
                agentxx::plugin::jsonEscape(host, iface.json, ns),
                agentxx::plugin::jsonEscape(host, iface.json, url),
                t
            );
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, specSvText = std::string(spec)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto specSv = agentxx::plugin::PluginStringView::from(specSvText.data(), specSvText.size());
                    return iface.resources->register_mcp_server(
                        host,
                        pctx->scope(),
                        &specSv,
                        cb,
                        ud,
                        err
                    );
                },
                [host, iface, pctx, ns](JSContext*, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        XX_LOGW("interpreter.js: addMcpServer {} registration failed: {}", ns, r.payload);
                        return JS_FALSE;
                    }
                    pctx->rollbackActions.push_back(
                        [host, resIfaces = iface, pctxRaw = pctx, ns]() {
                            if (!resIfaces.resources
                                || !resIfaces.resources->unregister_mcp_server) {
                                return;
                            }
                            submitTableOpNoWait(
                                host,
                                [resIfaces, host, pctxRaw, nsSvText = std::string(ns)](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    auto nsSv = agentxx::plugin::PluginStringView::from(nsSvText.data(), nsSvText.size());
                                    return resIfaces.resources->unregister_mcp_server(
                                        host,
                                        pctxRaw->scope(),
                                        &nsSv,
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

        case B_REMOVE_MCP_SERVER: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "removeMcpServer: namespace required");
            }
            if (!iface.resources || !iface.resources->unregister_mcp_server) {
                return JS_ThrowInternalError(ctx, "removeMcpServer: host lacks resources interface");
            }
            std::string ns   = jsToCppString(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, nsSvText = std::string(ns)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto nsSv = agentxx::plugin::PluginStringView::from(nsSvText.data(), nsSvText.size());
                    return iface.resources->unregister_mcp_server(
                        host,
                        pctx->scope(),
                        &nsSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        // ---- 与 C++ 插件 SDK 一致的查询/声明接口 ----
        case B_SCOPE: {
            // 本脚本实例所属的 agent 挂载 (与 C++ 侧的 PluginxxScopeRef 同义)
            JSValue out = JS_NewObject(ctx);
            JS_SetPropertyStr(
                ctx,
                out,
                "agentId",
                JS_NewStringLen(ctx, pctx->scopeAgentId.data(), pctx->scopeAgentId.size())
            );
            JS_SetPropertyStr(
                ctx,
                out,
                "mountSeq",
                JS_NewInt64(ctx, static_cast<int64_t>(pctx->scopeSeq))
            );
            return out;
        }

        case B_GET_CONFIG:
        case B_GET_PLUGIN_ARGS:
        case B_GET_LANGUAGE: {
            if (!iface.config
                || (magic == B_GET_CONFIG         ? !iface.config->get_config
                    : magic == B_GET_PLUGIN_ARGS ? !iface.config->get_plugin_args
                                                 : !iface.config->get_language)) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, magic](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    if (magic == B_GET_CONFIG) {
                        return iface.config->get_config(host, cb, ud, err);
                    }
                    if (magic == B_GET_PLUGIN_ARGS) {
                        return iface.config->get_plugin_args(host, cb, ud, err);
                    }
                    return iface.config->get_language(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    JSValue result = JS_ParseJSON(c, r.payload.data(), r.payload.size(), "<config>");
                    if (JS_IsException(result)) {
                        JS_FreeValue(c, result);
                        result = JS_NewStringLen(c, r.payload.data(), r.payload.size());
                    }
                    return result;
                }
            );
        }

        case B_SET_LANGUAGE: {
            if (!iface.config || !iface.config->set_language || argc < 1
                || !JS_IsString(argv[0])) {
                return JS_FALSE;
            }
            std::string lang   = jsToCppString(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, langSvText = std::string(lang)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto langSv = agentxx::plugin::PluginStringView::from(langSvText.data(), langSvText.size());
                    return iface.config->set_language(host, &langSv, cb, ud, err);
                }
            );
        }

        case B_REGISTER_TOOL_PERMISSION:
        case B_REGISTER_READ_PATH_PERMISSION:
        case B_REGISTER_WRITE_PATH_PERMISSION: {
            // C++ 侧同名便捷函数: 读/写路径权限 = (toolName, argName) 的简写
            if (!iface.permission || !iface.permission->register_tool_permission) {
                return JS_FALSE; // 主程序未加载权限中间件: 附加能力, 忽略
            }
            std::string toolName, targetArg, category;
            int32_t     scope  = AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
            int32_t     target = AGENTXX_PLUGIN_PERMISSION_TARGET_PATH;
            if (magic == B_REGISTER_TOOL_PERMISSION) {
                if (argc < 1 || !JS_IsObject(argv[0])) {
                    return JS_ThrowTypeError(
                        ctx,
                        "registerToolPermission: spec object required"
                    );
                }
                auto specObj  = argv[0];
                toolName      = propString(ctx, specObj, "toolName");
                targetArg     = propString(ctx, specObj, "targetArg");
                category      = propString(ctx, specObj, "category");
                std::string scopeText  = propString(ctx, specObj, "scope");
                std::string targetText = propString(ctx, specObj, "target");
                scope = scopeText == "write" ? AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE
                                             : AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
                if (targetText == "none") {
                    target = AGENTXX_PLUGIN_PERMISSION_TARGET_NONE;
                } else if (targetText == "text") {
                    target = AGENTXX_PLUGIN_PERMISSION_TARGET_TEXT;
                }
            } else {
                if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsString(argv[1])) {
                    return JS_ThrowTypeError(
                        ctx,
                        "registerReadPathPermission/registerWritePathPermission: "
                        "(toolName, argName) required"
                    );
                }
                toolName = jsToCppString(ctx, argv[0]);
                targetArg = jsToCppString(ctx, argv[1]);
                scope = magic == B_REGISTER_WRITE_PATH_PERMISSION
                            ? AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE
                            : AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
            }
            if (toolName.empty()) {
                return JS_ThrowTypeError(ctx, "registerToolPermission: toolName required");
            }
            AgentxxPluginToolPermissionSpec spec{};
            spec.struct_size = sizeof(AgentxxPluginToolPermissionSpec);
            spec.tool_name
                = agentxx::plugin::PluginStringView::from(toolName.data(), toolName.size());
            spec.scope       = scope;
            spec.target_kind = target;
            spec.target_arg
                = agentxx::plugin::PluginStringView::from(targetArg.data(), targetArg.size());
            spec.category
                = agentxx::plugin::PluginStringView::from(category.data(), category.size());
            // 表成员是异步约定: 登记结论经完成回调交回
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.permission->register_tool_permission(
                        host,
                        pctx->scope(),
                        &spec,
                        cb,
                        ud,
                        err
                    );
                },
                [host, iface, pctx, toolName](JSContext*, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_FALSE;
                    }
                    // 实例卸下时撤销声明 (主程序也会按挂载记录撤销, 这里保持两侧一致)
                    pctx->rollbackActions.push_back(
                        [host, permIface = iface.permission, pctxRaw = pctx, toolName]() {
                            if (!permIface || !permIface->unregister_tool_permission) {
                                return;
                            }
                            submitTableOpNoWait(
                                host,
                                [permIface, host, pctxRaw, nameSvText = std::string(toolName)](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                                    return permIface->unregister_tool_permission(
                                        host,
                                        pctxRaw->scope(),
                                        &nameSv,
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

        case B_UNREGISTER_TOOL_PERMISSION: {
            if (!iface.permission || !iface.permission->unregister_tool_permission) {
                return JS_FALSE;
            }
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "unregisterToolPermission: toolName required");
            }
            std::string toolName = jsToCppString(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, nameSvText = std::string(toolName)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                    return iface.permission->unregister_tool_permission(
                        host,
                        pctx->scope(),
                        &nameSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        // ---- 网络 (`agentxx.net`): agent 与 client 两侧同一份实现 ----
        case B_NET_CALL:
        case B_NET_CANCEL:
        case B_NET_FETCH:
        case B_NET_DOWNLOAD:
        case B_NET_WS_CONNECT:
        case B_NET_WS_SEND:
        case B_NET_WS_CLOSE:
        case B_NET_HTTP_SERVE:
        case B_NET_HTTP_RESPOND:
        case B_NET_INFO:
            return netBridgeCall(ctx, pctx, magic, argc, argv, iface.net);

        // ---- 后台任务 (`agentxx.agent.runtime` v2): 只能碰本实例提交的 ----
        case B_SUBMIT_ASYNC_WORK: {
            if (!iface.runtime || !iface.runtime->submit_async_work) {
                return JS_NewString(ctx, ""); // 主程序不支持: 空 id (与 C++ SDK 同义)
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "submitAsyncWork: options object required");
            }
            JSValueConst opt = argv[0];
            // kind: 字符串 `agent`/`tool` 或数字; 给了 toolName 即 `tool`
            int32_t kind = static_cast<int32_t>(propInt64(ctx, opt, "kind", 0));
            {
                JSValue kv = JS_GetPropertyStr(ctx, opt, "kind");
                if (JS_IsString(kv)) {
                    kind = jsToCppString(ctx, kv) == "tool" ? 1 : 0;
                }
                JS_FreeValue(ctx, kv);
            }
            const std::string toolName = propString(ctx, opt, "toolName");
            if (!toolName.empty()) {
                kind = 1;
            }
            // interruptPolicy: `bubble`/`deny`/`allow` 或数字; 缺省跟随创建者
            int32_t interruptPolicy = -1;
            {
                JSValue pv = JS_GetPropertyStr(ctx, opt, "interruptPolicy");
                if (JS_IsString(pv)) {
                    const std::string text = jsToCppString(ctx, pv);
                    interruptPolicy = text == "bubble" ? 0 : (text == "deny" ? 1 : (text == "allow" ? 2 : -1));
                } else if (JS_IsNumber(pv)) {
                    JS_ToInt32(ctx, &interruptPolicy, pv);
                }
                JS_FreeValue(ctx, pv);
            }
            const std::string name           = propString(ctx, opt, "name");
            const std::string systemPrompt   = propString(ctx, opt, "systemPrompt");
            const std::string message        = propString(ctx, opt, "message");
            const std::string model          = propString(ctx, opt, "model");
            const std::string sessionId      = propString(ctx, opt, "sessionId");
            const std::string queueKey       = propString(ctx, opt, "queueKey");
            const std::string workDir        = propString(ctx, opt, "workDir");
            const std::string language       = propString(ctx, opt, "language");
            const std::string notifyDelivery = propString(ctx, opt, "notifyDelivery");
            const std::string toolsJson      = propJson(ctx, opt, "tools");
            const std::string pluginsJson    = propJson(ctx, opt, "plugins");
            const std::string mcpJson        = propJson(ctx, opt, "mcpServers");
            const std::string skillsJson     = propJson(ctx, opt, "skills");
            const std::string memoryJson     = propJson(ctx, opt, "memoryFiles");
            const std::string ragJson        = propJson(ctx, opt, "ragDocs");
            const std::string allowJson      = propJson(ctx, opt, "permissionAllow");
            const std::string denyJson       = propJson(ctx, opt, "permissionDeny");
            const std::string toolArgsJson   = propJson(ctx, opt, "toolArgs");

            // 任务事件回调: 存本实例的回调表, 主程序事件投递回 JS 线程再调
            int64_t          callbackToken = 0;
            JsCallbackHook* hook          = nullptr;
            JSValue          eventFn       = JS_GetPropertyStr(ctx, opt, "onEvent");
            if (JS_IsFunction(ctx, eventFn)) {
                callbackToken = ++pctx->nextCallbackToken;
                pctx->asyncWorkCallbacks[callbackToken] = JS_DupValue(ctx, eventFn);
                hook = engine->registerCallbackHook(pctx->instanceKey, callbackToken);
            }
            JS_FreeValue(ctx, eventFn);

            auto sv = [](const std::string& s) {
                return agentxx::plugin::PluginStringView::from(s.data(), s.size());
            };
            AgentxxPluginAsyncWorkSpec spec{};
            spec.struct_size          = sizeof(AgentxxPluginAsyncWorkSpec);
            spec.kind                 = kind;
            spec.interrupt_policy     = interruptPolicy;
            spec.interrupt_timeout_ms = propInt64(ctx, opt, "interruptTimeoutMs", 0);
            spec.run_timeout_ms       = propInt64(ctx, opt, "runTimeoutMs", 0);
            spec.delay_ms             = propInt64(ctx, opt, "delayMs", 0);
            spec.queue_timeout_ms     = propInt64(ctx, opt, "queueTimeoutMs", 0);
            spec.session_id           = sv(sessionId);
            spec.queue_key            = sv(queueKey);
            spec.name                 = sv(name);
            spec.system_prompt        = sv(systemPrompt);
            spec.message              = sv(message);
            spec.model                = sv(model);
            spec.tools_json           = sv(toolsJson);
            spec.plugins_json         = sv(pluginsJson);
            spec.mcp_servers_json     = sv(mcpJson);
            spec.skills_json          = sv(skillsJson);
            spec.memory_files_json    = sv(memoryJson);
            spec.rag_docs_json        = sv(ragJson);
            spec.work_dir             = sv(workDir);
            spec.language             = sv(language);
            spec.permission_allow_json = sv(allowJson);
            spec.permission_deny_json  = sv(denyJson);
            spec.notify_delivery       = sv(notifyDelivery);
            spec.tool_name             = sv(toolName);
            spec.tool_args_json        = sv(toolArgsJson);
            spec.on_event              = hook ? &JsEngine::onAsyncWorkEvent : nullptr;
            spec.user_data             = hook;

            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->submit_async_work(host, &spec, cb, ud, err);
                },
                [engine, pctx, hook, callbackToken](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    if (!r.ok()) {
                        // 提交被拒: 回调不会再被调用, 当场释放登记与 JS 回调
                        if (hook) {
                            engine->releaseCallbackHook(hook);
                            auto it = pctx->asyncWorkCallbacks.find(callbackToken);
                            if (it != pctx->asyncWorkCallbacks.end()) {
                                JS_FreeValue(c, it->second);
                                pctx->asyncWorkCallbacks.erase(it);
                            }
                        }
                        return JS_NewString(c, "");
                    }
                    return JS_NewStringLen(c, r.payload.data(), r.payload.size());
                }
            );
        }

        case B_CANCEL_ASYNC_WORK: {
            if (!iface.runtime || !iface.runtime->cancel_async_work || argc < 1) {
                return JS_FALSE;
            }
            const std::string id   = jsToCppString(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    return iface.runtime->cancel_async_work(host, &idSv, cb, ud, err);
                }
            );
        }

        case B_GET_ASYNC_WORK: {
            if (!iface.runtime || !iface.runtime->get_async_work || argc < 1) {
                return JS_NULL;
            }
            const std::string id   = jsToCppString(ctx, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    return iface.runtime->get_async_work(host, &idSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    // 主程序对不存在的任务返回 `{}`; 这里给 null 更直观
                    if (!r.ok() || r.payload.empty() || r.payload == "{}") {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<async_work>");
                }
            );
        }

        case B_LIST_ASYNC_WORK: {
            if (!iface.runtime || !iface.runtime->list_async_work) {
                return JS_NewArray(ctx);
            }
            const std::string sessionId
                = argc >= 1 && JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0]) : std::string{};
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, sidSvText = std::string(sessionId)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                    return iface.runtime->list_async_work(host, &sidSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NewArray(c);
                    }
                    JSValue arr = jsonTextToValue(c, r.payload, "<async_works>");
                    if (!JS_IsArray(arr)) {
                        JS_FreeValue(c, arr);
                        return JS_NewArray(c);
                    }
                    return arr;
                }
            );
        }

        // ---- 提示词 / 会话 / 上下文 / 执行图 / 挂载查询 ----
        case B_GET_PROMPT: {
            if (!iface.prompt || !iface.prompt->get_prompt) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.prompt->get_prompt(host, pctx->scope(), cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<prompt>");
                }
            );
        }

        case B_SET_PROMPT: {
            if (!iface.prompt || !iface.prompt->set_prompt || argc < 1) {
                return JS_FALSE;
            }
            const std::string json = argsJsonText(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, jsonSvText = std::string(json)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto jsonSv = agentxx::plugin::PluginStringView::from(jsonSvText.data(), jsonSvText.size());
                    return iface.prompt->set_prompt(
                        host,
                        pctx->scope(),
                        &jsonSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        case B_GET_TOOL_PROMPT: {
            if (!iface.prompt || !iface.prompt->get_tool_prompt || argc < 1) {
                return JS_NULL;
            }
            const std::string tool = jsToCppString(ctx, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, toolSvText = std::string(tool)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto toolSv = agentxx::plugin::PluginStringView::from(toolSvText.data(), toolSvText.size());
                    return iface.prompt->get_tool_prompt(host, &toolSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<tool_prompt>");
                }
            );
        }

        case B_GET_SESSION_WORK_DIR: {
            if (!iface.session || !iface.session->get_session_work_dir) {
                return JS_NewString(ctx, "");
            }
            const std::string sessionId
                = argc >= 1 && JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0]) : std::string{};
            return tableTextPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, sidSvText = std::string(sessionId)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                    return iface.session->get_session_work_dir(
                        host,
                        pctx->scope(),
                        &sidSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        case B_IS_CANCELED: {
            if (!iface.session || !iface.session->is_canceled) {
                return JS_FALSE;
            }
            const std::string threadId
                = argc >= 1 && JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0]) : std::string{};
            auto tidSv = agentxx::plugin::PluginStringView::from(
                threadId.data(),
                threadId.size()
            );
            return iface.session->is_canceled(host, pctx->scope(), &tidSv) != 0 ? JS_TRUE
                                                                               : JS_FALSE;
        }

        case B_GET_VIEW_MESSAGES:
            return sessionMessageReadJs(
                /*asArray=*/true,
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->get_view_messages; }
            );

        case B_COUNT_VIEW_MESSAGES:
            return sessionMessageReadJs(
                /*asArray=*/false,
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->count_view_messages; }
            );

        case B_SET_VIEW_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->set_view_messages; }
            );

        case B_APPEND_VIEW_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->append_view_messages; }
            );

        case B_UPDATE_VIEW_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->update_view_messages; }
            );

        case B_GET_LLM_MESSAGES:
            return sessionMessageReadJs(
                /*asArray=*/true,
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->get_llm_messages; }
            );

        case B_COUNT_LLM_MESSAGES:
            return sessionMessageReadJs(
                /*asArray=*/false,
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->count_llm_messages; }
            );

        case B_SET_LLM_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->set_llm_messages; }
            );

        case B_APPEND_LLM_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->append_llm_messages; }
            );

        case B_UPDATE_LLM_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->update_llm_messages; }
            );

        case B_GET_GRAPH_JSON: {
            if (!iface.graph || !iface.graph->get_graph_json) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.graph->get_graph_json(host, pctx->scope(), cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<graph>");
                }
            );
        }

        case B_GET_GRAPH_NAME: {
            if (!iface.graph || !iface.graph->get_graph_name) {
                return JS_NewString(ctx, "");
            }
            return tableTextPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.graph->get_graph_name(host, pctx->scope(), cb, ud, err);
                }
            );
        }

        case B_SET_GRAPH_JSON: {
            if (!iface.graph || !iface.graph->set_graph_json || argc < 1) {
                return JS_FALSE;
            }
            const std::string json = argsJsonText(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, jsonSvText = std::string(json)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto jsonSv = agentxx::plugin::PluginStringView::from(jsonSvText.data(), jsonSvText.size());
                    return iface.graph->set_graph_json(
                        host,
                        pctx->scope(),
                        &jsonSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        // ---- 执行图节点类型: 脚本自定义节点 ----
        // 节点执行是异步操作约定 (run_start 返回 op 句柄, 结果经 notify->done 回来),
        // 所以脚本回调跑在 JS 线程, 不需要 io 线程同步等待; 图必须在登记之后才编译,
        // 因此脚本应在实例初始化 (脚本顶层) 阶段登记。
        case B_REGISTER_NODE_TYPE: {
            // registerNodeType({type, run, configSchema?}) -> true (失败抛异常)
            if (!iface.graph || !iface.graph->register_node_type) {
                return throwJsError(ctx, "registerNodeType: host lacks graph interface");
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerNodeType: options object required");
            }
            JSValueConst      opt      = argv[0];
            const std::string typeName = propString(ctx, opt, "type");
            JSValue           runVal   = JS_GetPropertyStr(ctx, opt, "run");
            if (typeName.empty() || !JS_IsFunction(ctx, runVal)) {
                JS_FreeValue(ctx, runVal);
                return JS_ThrowTypeError(ctx, "registerNodeType: {type, run} required");
            }
            JSValue out = engine->registerGraphNodeRow(
                ctx,
                pctx,
                iface.graph,
                typeName,
                runVal,
                propJson(ctx, opt, "configSchema")
            );
            JS_FreeValue(ctx, runVal);
            return out;
        }

        case B_UNREGISTER_NODE_TYPE: {
            if (!iface.graph || !iface.graph->unregister_node_type || argc < 1
                || !JS_IsString(argv[0])) {
                return JS_FALSE;
            }
            const std::string typeName = jsToCppString(ctx, argv[0]);
            if (typeName.empty()) {
                return JS_FALSE;
            }
            engine->unregisterGraphNodeRow(ctx, pctx, iface.graph, typeName);
            return JS_TRUE;
        }

        case B_LIST_MOUNTS: {
            if (!iface.mount || !iface.mount->list) {
                return JS_NewArray(ctx);
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.mount->list(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NewArray(c);
                    }
                    JSValue arr = jsonTextToValue(c, r.payload, "<mounts>");
                    if (!JS_IsArray(arr)) {
                        JS_FreeValue(c, arr);
                        return JS_NewArray(c);
                    }
                    return arr;
                }
            );
        }

        case B_GET_MOUNT: {
            if (!iface.mount || !iface.mount->get) {
                return JS_NULL;
            }
            // 缺省查询本实例所属的 agent
            const std::string agentId
                = argc >= 1 && JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0])
                                                    : pctx->scopeAgentId;
            if (agentId.empty()) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, agentSvText = std::string(agentId)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto agentSv = agentxx::plugin::PluginStringView::from(agentSvText.data(), agentSvText.size());
                    return iface.mount->get(host, &agentSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<mount>");
                }
            );
        }

        // ---- 会话运行时 (`agentxx.agent.runtime`): 自建根 / 会话通道 / 触发器 / 定时器 ----
        // 容器级接口: 不按 agent 挂载寻址, 句柄由主程序分配。
        // 注意: `mountRoot` 只能在容器级时机调用 (在 mount 回调里调会被拒),
        // 而脚本实例是每个 agent 各一份 —— 多挂载时同一段顶层代码会调多次。
        case B_MOUNT_ROOT: {
            if (!iface.runtime || !iface.runtime->mount_root) {
                return JS_NewString(ctx, "");
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "mountRoot: options object required");
            }
            JSValueConst  opt  = argv[0];
            const std::string name       = propString(ctx, opt, "name");
            const std::string configJson = propJson(ctx, opt, "config");
            const std::string mountJson  = propJson(ctx, opt, "mountPlugins");
            auto              sv         = [](const std::string& s) {
                return agentxx::plugin::PluginStringView::from(s.data(), s.size());
            };
            AgentxxPluginMountRootSpec spec{};
            spec.struct_size     = sizeof(AgentxxPluginMountRootSpec);
            spec.name            = sv(name);
            spec.config_json     = sv(configJson);
            spec.mount_plugins   = sv(mountJson);
            spec.include_creator = propBool(ctx, opt, "includeCreator", false) ? 1 : 0;
            return tableTextPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->mount_root(host, &spec, cb, ud, err);
                }
            );
        }

        case B_UNMOUNT_ROOT: {
            if (!iface.runtime || !iface.runtime->unmount_root || argc < 1) {
                return JS_FALSE;
            }
            const std::string rootId = jsToCppString(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(rootId)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    return iface.runtime->unmount_root(host, &idSv, cb, ud, err);
                }
            );
        }

        case B_OPEN_CHANNEL: {
            if (!iface.runtime || !iface.runtime->open_channel) {
                return JS_NewInt64(ctx, 0);
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "openChannel: options object required");
            }
            JSValueConst      opt = argv[0];
            const std::string rootId      = propString(ctx, opt, "rootId");
            const std::string sessionId   = propString(ctx, opt, "sessionId");
            const std::string title       = propString(ctx, opt, "title");
            const std::string model       = propString(ctx, opt, "model");
            auto              sv          = [](const std::string& s) {
                return agentxx::plugin::PluginStringView::from(s.data(), s.size());
            };
            // 事件回调: 没有就给一个空实现 (主程序要求非空)
            int64_t          callbackToken = 0;
            JsCallbackHook*  hook          = nullptr;
            JSValue          eventFn       = JS_GetPropertyStr(ctx, opt, "onEvent");
            if (JS_IsFunction(ctx, eventFn)) {
                callbackToken = ++pctx->nextCallbackToken;
                pctx->channelCallbacks[callbackToken] = JS_DupValue(ctx, eventFn);
                hook = engine->registerCallbackHook(pctx->instanceKey, callbackToken);
            }
            JS_FreeValue(ctx, eventFn);
            AgentxxPluginChannelSpec spec{};
            spec.struct_size          = sizeof(AgentxxPluginChannelSpec);
            spec.root_id              = sv(rootId);
            spec.session_id           = sv(sessionId);
            spec.title                = sv(title);
            spec.model                = sv(model);
            spec.max_queue            = static_cast<int32_t>(propInt64(ctx, opt, "maxQueue", 0));
            spec.interrupt_timeout_ms = propInt64(ctx, opt, "interruptTimeoutMs", 0);
            spec.on_event             = &JsEngine::onChannelEvent;
            spec.user_data            = hook;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->open_channel(host, &spec, cb, ud, err);
                },
                [engine, pctx, hook, callbackToken](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    int64_t channelId = 0;
                    if (r.ok()) {
                        try {
                            channelId = std::stoll(std::string{r.text()});
                        } catch (...) {
                            channelId = 0;
                        }
                    }
                    if (channelId <= 0) {
                        // 开通道被拒: 回调不会再被调用, 当场释放登记与 JS 回调
                        if (hook) {
                            engine->releaseCallbackHook(hook);
                            auto it = pctx->channelCallbacks.find(callbackToken);
                            if (it != pctx->channelCallbacks.end()) {
                                JS_FreeValue(c, it->second);
                                pctx->channelCallbacks.erase(it);
                            }
                        }
                        return JS_NewInt64(c, 0);
                    }
                    return JS_NewInt64(c, channelId);
                }
            );
        }

        case B_CLOSE_CHANNEL:
        case B_CANCEL_CHANNEL: {
            if (!iface.runtime || argc < 1) {
                return JS_FALSE;
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            if (channelId <= 0) {
                return JS_FALSE;
            }
            const bool close = magic == B_CLOSE_CHANNEL;
            if (close && !iface.runtime->close_channel) {
                return JS_FALSE;
            }
            if (!close && !iface.runtime->cancel) {
                return JS_FALSE;
            }
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId, close](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return close ? iface.runtime->close_channel(host, channelId, cb, ud, err)
                                 : iface.runtime->cancel(host, channelId, cb, ud, err);
                }
            );
        }

        case B_SEND_INPUT: {
            if (!iface.runtime || !iface.runtime->send_input || argc < 2) {
                return JS_FALSE;
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            // 第二个参数: 字符串 = 正文; 对象 = 完整输入 JSON ({text,attachments,...})
            const std::string input = argsJsonText(ctx, argv[1]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId, inSvText = std::string(input)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto inSv = agentxx::plugin::PluginStringView::from(inSvText.data(), inSvText.size());
                    return iface.runtime->send_input(host, channelId, &inSv, cb, ud, err);
                }
            );
        }

        case B_SELECT_MODEL: {
            if (!iface.runtime || !iface.runtime->select_model || argc < 2) {
                return JS_FALSE;
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            const std::string modelName = jsToCppString(ctx, argv[1]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId, modelSvText = std::string(modelName)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto modelSv = agentxx::plugin::PluginStringView::from(modelSvText.data(), modelSvText.size());
                    return iface.runtime->select_model(host, channelId, &modelSv, cb, ud, err);
                }
            );
        }

        case B_RESPOND_INTERRUPT: {
            if (!iface.runtime || !iface.runtime->respond_interrupt || argc < 3) {
                return JS_FALSE;
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            int64_t interruptId = 0;
            JS_ToInt64(ctx, &interruptId, argv[1]);
            // 第三个参数按 {values:{...}} 传 (对象或 JSON 文本)
            const std::string values = argsJsonText(ctx, argv[2]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId, interruptId, valSvText = std::string(values)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto valSv = agentxx::plugin::PluginStringView::from(valSvText.data(), valSvText.size());
                    return iface.runtime->respond_interrupt(
                        host,
                        channelId,
                        interruptId,
                        &valSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        case B_GET_CHANNEL_STATE: {
            if (!iface.runtime || !iface.runtime->get_channel_state || argc < 1) {
                return JS_NULL;
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->get_channel_state(host, channelId, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<channel_state>");
                }
            );
        }

        case B_GET_CHANNEL_MESSAGES: {
            if (!iface.runtime || !iface.runtime->get_context_messages || argc < 1) {
                return JS_NewArray(ctx);
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->get_context_messages(host, channelId, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NewArray(c);
                    }
                    JSValue arr = jsonTextToValue(c, r.payload, "<channel_messages>");
                    if (!JS_IsArray(arr)) {
                        JS_FreeValue(c, arr);
                        return JS_NewArray(c);
                    }
                    return arr;
                }
            );
        }

        case B_LIST_RUNTIME: {
            if (!iface.runtime || !iface.runtime->list_runtime) {
                return JS_NewArray(ctx);
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.runtime->list_runtime(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NewArray(c);
                    }
                    JSValue arr = jsonTextToValue(c, r.payload, "<runtime>");
                    if (JS_IsUndefined(arr)) {
                        return JS_NewArray(c);
                    }
                    return arr;
                }
            );
        }

        case B_REGISTER_TRIGGER: {
            if (!iface.runtime || !iface.runtime->register_trigger) {
                return JS_NewInt64(ctx, 0);
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerTrigger: options object required");
            }
            JSValueConst      opt = argv[0];
            const std::string topic    = propString(ctx, opt, "topic");
            const std::string delivery = propString(ctx, opt, "delivery");
            if (topic.empty()) {
                return JS_ThrowTypeError(ctx, "registerTrigger: topic required");
            }
            auto sv = [](const std::string& s) {
                return agentxx::plugin::PluginStringView::from(s.data(), s.size());
            };
            AgentxxPluginTriggerSpec spec{};
            spec.struct_size = sizeof(AgentxxPluginTriggerSpec);
            spec.policy      = static_cast<int32_t>(propInt64(ctx, opt, "policy", 0));
            spec.debounce_ms = static_cast<int32_t>(propInt64(ctx, opt, "debounceMs", 0));
            spec.max_queue   = static_cast<int32_t>(propInt64(ctx, opt, "maxQueue", 0));
            spec.topic       = sv(topic);
            spec.channel_id  = propInt64(ctx, opt, "channelId", 0);
            spec.delivery    = sv(delivery);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->register_trigger(host, &spec, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    int64_t id = 0;
                    if (r.ok()) {
                        try {
                            id = std::stoll(std::string{r.text()});
                        } catch (...) {
                            id = 0;
                        }
                    }
                    return JS_NewInt64(c, id);
                }
            );
        }

        case B_UNREGISTER_TRIGGER:
        case B_UNREGISTER_TIMER: {
            if (!iface.runtime || argc < 1) {
                return JS_FALSE;
            }
            int64_t id = 0;
            JS_ToInt64(ctx, &id, argv[0]);
            if (id <= 0) {
                return JS_FALSE;
            }
            const bool trigger = magic == B_UNREGISTER_TRIGGER;
            if (trigger ? (iface.runtime->unregister_trigger == nullptr)
                        : (iface.runtime->unregister_timer == nullptr)) {
                return JS_FALSE;
            }
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, id, trigger](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return trigger ? iface.runtime->unregister_trigger(host, id, cb, ud, err)
                                   : iface.runtime->unregister_timer(host, id, cb, ud, err);
                }
            );
        }

        case B_REGISTER_TIMER: {
            if (!iface.runtime || !iface.runtime->register_timer) {
                return JS_NewInt64(ctx, 0);
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerTimer: options object required");
            }
            JSValueConst      opt    = argv[0];
            const std::string input  = propJson(ctx, opt, "input");
            auto              inSv   = agentxx::plugin::PluginStringView::from(
                input.data(),
                input.size()
            );
            AgentxxPluginTimerSpec spec{};
            spec.struct_size    = sizeof(AgentxxPluginTimerSpec);
            spec.policy         = static_cast<int32_t>(propInt64(ctx, opt, "policy", 2));
            spec.channel_id     = propInt64(ctx, opt, "channelId", 0);
            spec.first_delay_ms = propInt64(ctx, opt, "firstDelayMs", 0);
            spec.interval_ms    = propInt64(ctx, opt, "intervalMs", 0);
            spec.input_json     = inSv;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->register_timer(host, &spec, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    int64_t id = 0;
                    if (r.ok()) {
                        try {
                            id = std::stoll(std::string{r.text()});
                        } catch (...) {
                            id = 0;
                        }
                    }
                    return JS_NewInt64(c, id);
                }
            );
        }

        case B_EMIT_EVENT: {
            if (!iface.runtime || !iface.runtime->emit_event || argc < 1) {
                return JS_FALSE;
            }
            const std::string topic   = jsToCppString(ctx, argv[0]);
            const std::string payload = argc >= 2 ? argsJsonText(ctx, argv[1]) : std::string{"{}"};
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, topicSvText = std::string(topic), paySvText = std::string(payload)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto topicSv = agentxx::plugin::PluginStringView::from(topicSvText.data(), topicSvText.size());
                    auto paySv = agentxx::plugin::PluginStringView::from(paySvText.data(), paySvText.size());
                    return iface.runtime->emit_event(host, &topicSv, &paySv, cb, ud, err);
                }
            );
        }

        // ---- 广播声明 / 读当前值 / 结束流 ----
        // `publish` / `subscribe` 已有; 这里补上写入方需要的声明与收尾
        case B_DECLARE_BROADCAST: {
            if (!iface.broadcasts || !iface.broadcasts->declare_broadcast || argc < 1) {
                return JS_FALSE;
            }
            const std::string decl = argsJsonText(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, declSvText = std::string(decl)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto declSv = agentxx::plugin::PluginStringView::from(declSvText.data(), declSvText.size());
                    return iface.broadcasts->declare_broadcast(host, &declSv, cb, ud, err);
                }
            );
        }

        case B_READ_BROADCAST: {
            if (!iface.broadcasts || !iface.broadcasts->read_broadcast || argc < 1) {
                return JS_NULL;
            }
            const std::string id   = jsToCppString(ctx, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    return iface.broadcasts->read_broadcast(host, &idSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    // 没声明 / 没当前值 / 已结束 都返回 null (调用方不需要区分)
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<broadcast>");
                }
            );
        }

        case B_END_BROADCAST: {
            if (!iface.broadcasts || !iface.broadcasts->end_broadcast || argc < 1) {
                return JS_FALSE;
            }
            const std::string id    = jsToCppString(ctx, argv[0]);
            const std::string reason = argc >= 2 ? argsJsonText(ctx, argv[1]) : std::string{};
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id), reaSvText = std::string(reason)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    auto reaSv = agentxx::plugin::PluginStringView::from(reaSvText.data(), reaSvText.size());
                    return iface.broadcasts->end_broadcast(host, &idSv, &reaSv, cb, ud, err);
                }
            );
        }

        // ---- 会话 share_store 写入 / 本插件资源 / 模型配置 ----
        case B_ADD_SHARE_STORE: {
            if (!iface.session || !iface.session->add_share_store || argc < 2) {
                return JS_NewInt64(ctx, -1);
            }
            const std::string sessionId = jsToCppString(ctx, argv[0]);
            const std::string content   = JS_IsString(argv[1]) ? jsToCppString(ctx, argv[1])
                                                             : valueToJsonString(ctx, argv[1]);
            // 命名空间缺省 = tool
            std::string ns = argc >= 3 ? jsToCppString(ctx, argv[2]) : "";
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, sidSvText = std::string(sessionId), nsSvText = std::string(ns), conSvText = std::string(content)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                    auto nsSv = agentxx::plugin::PluginStringView::from(nsSvText.data(), nsSvText.size());
                    auto conSv = agentxx::plugin::PluginStringView::from(conSvText.data(), conSvText.size());
                    return iface.session->add_share_store(
                        host,
                        pctx->scope(),
                        &sidSv,
                        &nsSv,
                        &conSv,
                        cb,
                        ud,
                        err
                    );
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    int64_t id = -1;
                    if (r.ok()) {
                        try {
                            id = std::stoll(std::string{r.text()});
                        } catch (...) {
                            id = -1;
                        }
                    }
                    return JS_NewInt64(c, id);
                }
            );
        }

        case B_GET_OWN_RESOURCES: {
            if (!iface.resources || !iface.resources->get_own_resources) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.resources->get_own_resources(host, pctx->scope(), cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<resources>");
                }
            );
        }

        case B_GET_MODEL_CONFIG: {
            if (!iface.model || !iface.model->get_config) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.model->get_config(host, pctx->scope(), cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<model_config>");
                }
            );
        }

        // ---- 本插件信息 / 配置文件路径 / 路径权限三态查询 ----
        case B_GET_OWN_INFO: {
            if (!iface.plugins || !iface.plugins->get_own_info) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.plugins->get_own_info(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<own_info>");
                }
            );
        }

        case B_GET_CONFIG_PATH: {
            // 未配置时主程序给空串 (与 C++ 侧语义一致)
            if (!iface.config || !iface.config->get_plugin_config_path) {
                return JS_NewString(ctx, "");
            }
            return tableTextPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.config->get_plugin_config_path(host, cb, ud, err);
                }
            );
        }

        case B_CHECK_PATHS:
        case B_FILTER_PATHS: {
            // checkPaths(paths, scope, sessionId?) -> ["allow"|"deny"|"ask"]
            // filterPaths(...) -> 允许的子集 (null = 主程序没有权限中间件, 不过滤)
            // 只做只读判定: 不发起询问、不弹界面 (与 kit 的 filterPathPermissions 同语义)
            if (!iface.permission || !iface.permission->check_paths) {
                return JS_NULL;
            }
            if (argc < 1 || !JS_IsArray(argv[0])) {
                return JS_ThrowTypeError(
                    ctx,
                    "checkPaths: (paths, scope?, sessionId?) required"
                );
            }
            const std::vector<std::string> paths = jsStringArray(ctx, argv[0]);
            if (paths.empty()) {
                return JS_NewArray(ctx);
            }
            auto state         = std::make_shared<PathQueryState>();
            state->host        = host;
            state->engine      = engine;
            state->ctx         = ctx;
            state->iface       = iface.permission;
            state->pctx        = pctx;
            state->scope       = permissionScopeOf(ctx, argc >= 2 ? argv[1] : JS_UNDEFINED);
            state->sessionId
                = argc >= 3 && JS_IsString(argv[2]) ? jsToCppString(ctx, argv[2])
                                                    : std::string{};
            state->paths     = std::make_shared<std::vector<std::string>>(paths);
            state->decisions = std::make_shared<std::vector<int32_t>>(
                paths.size(),
                AGENTXX_PLUGIN_PERMISSION_DECISION_ASK
            );
            state->filterMode = (magic == B_FILTER_PATHS);
            return runPathQueryStep(state, 0);
        }

        // ---- 能力表 (`agentxx.capabilities`): 登记脚本实现行 / 注销 / 自省 / 调用 ----
        // 实现放在 capability*Value (agent 与 client 两侧共用; client 侧登记的是进程级行)
        case B_PROVIDE_CAPABILITY:
            return capabilityProvideValue(
                ctx,
                pctx,
                iface.capabilities,
                argc,
                argv,
                false,
                "provideCapability"
            );

        case B_PROVIDE_POINT:
            return capabilityProvideValue(
                ctx,
                pctx,
                iface.capabilities,
                argc,
                argv,
                true,
                "providePoint"
            );

        case B_UNPROVIDE_CAPABILITY:
            return capabilityUnprovideValue(ctx, pctx, iface.capabilities, argc, argv);

        case B_LIST_CAPABILITIES:
            return capabilityListValue(ctx, pctx, iface.capabilities);

        case B_CAPABILITY_INFO:
            return capabilityInfoValue(ctx, pctx, iface.capabilities, argc, argv);

        case B_INVOKE_CAPABILITY:
            return capabilityInvokeValue(ctx, pctx, iface.capabilities, argc, argv);

        // ---- JSON 辅助 (`agentxx.json`): 转义 / 取顶层字符串字段 ----
        case B_JSON_ESCAPE:
            return jsonEscapeValue(ctx, pctx, iface.json, argc, argv);

        case B_JSON_GET_STRING:
            return jsonGetStringValue(ctx, pctx, iface.json, argc, argv);

        default:
            return JS_ThrowInternalError(ctx, "unknown bridge magic %d", magic);
    }
}
