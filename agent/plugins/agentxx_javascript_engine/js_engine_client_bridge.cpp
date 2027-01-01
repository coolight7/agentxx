/// client 侧 JS 桥: clientBridgeCall 的 magic 分派
#include "js_engine_helpers.h"

// =====================================================================
// client 侧桥实现 (脚本作为 client 插件运行)
// =====================================================================

JSValue JsEngine::clientBridgeCall(
    JSContext*    ctx,
    int           argc,
    JSValueConst* argv,
    int           magic,
    JsPluginCtx*  pctx
) {
    auto*               engine = pctx->engine;
    const PluginxxHost* host   = pctx->host;
    if (!engine || !host || !host->vtable) {
        return JS_ThrowInternalError(ctx, "agentxx bridge: plugin context invalid");
    }
    // COM 风格接口表查询 (client 侧的通用表同样由主程序提供)
    const agentxx::plugin::ClientInterfaces iface = agentxx::plugin::ClientInterfaces::query(host);

    /// 标记"JS 线程正在调用主程序": client io 线程的同步渲染回调据此直接失败
    /// (两边互等: io 线程等 JS 线程, JS 线程等 io 线程处理它的表调用)
    struct HostCallGuard {
        std::atomic<int>& depth;

        explicit HostCallGuard(std::atomic<int>& d) :
            depth(d) {
            depth.fetch_add(1, std::memory_order_acq_rel);
        }

        ~HostCallGuard() {
            depth.fetch_sub(1, std::memory_order_acq_rel);
        }
    } hostCallGuard(engine->jsHostCallDepth_);

    /// 取对象里的文本字段 (非字符串时转成文本; 缺失/不可转给空串)
    auto strField = [&](JSValueConst obj, const char* key) -> std::string {
        if (!JS_IsObject(obj)) {
            return {};
        }
        JSValue     v = JS_GetPropertyStr(ctx, obj, key);
        std::string out;
        if (JS_IsString(v)) {
            out = jsToCppString(ctx, v);
        } else if (!JS_IsUndefined(v) && !JS_IsNull(v) && !JS_IsFunction(ctx, v)) {
            out = valueToJsonString(ctx, v);
        }
        JS_FreeValue(ctx, v);
        return out;
    };

    /// 取对象里的 JSON 字段: 字符串按原样 (已是 JSON 文本), 对象/数组序列化
    auto jsonField = [&](JSValueConst obj, const char* key) -> std::string {
        if (!JS_IsObject(obj)) {
            return {};
        }
        JSValue     v = JS_GetPropertyStr(ctx, obj, key);
        std::string out;
        if (JS_IsString(v)) {
            out = jsToCppString(ctx, v);
        } else if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
            out = valueToJsonString(ctx, v);
        }
        JS_FreeValue(ctx, v);
        return out;
    };

    /// `{"名字": "广播 id"}` → id 数组文本 (框架的 `deps_json` 只收 id)
    auto depsJsonOfBroadcasts = [](const std::string& tableText) -> std::string {
        if (tableText.empty()) {
            return "[]";
        }
        try {
            const auto table = utilxx_base::Json::parse(tableText);
            if (!table.is_object()) {
                return "[]";
            }
            utilxx_base::Json ids = utilxx_base::Json::array();
            for (const auto& [name, id] : table.items()) {
                (void)name;
                if (id.is_string() && !id.get<std::string>().empty()) {
                    ids.push_back(id.get<std::string>());
                }
            }
            return ids.dump();
        } catch (...) {
            return "[]";
        }
    };

    /// 主程序堆字符串 → JS 值 (JSON 优先, 失败退回原文; 释放主程序字符串)
    auto takeHostJson = [&](PluginxxString& s, const char* tag) -> JSValue {
        if (!s.data) {
            return JS_NULL;
        }
        std::string text(s.data, static_cast<size_t>(s.size));
        agentxx::plugin::PluginString::free(host, &s);
        return jsonTextToValue(ctx, text, tag);
    };

    /// 主程序堆字符串 → JS 字符串 (释放主程序字符串)
    auto takeHostText = [&](PluginxxString& s) -> JSValue {
        if (!s.data) {
            return JS_NewString(ctx, "");
        }
        JSValue out = JS_NewStringLen(ctx, s.data, static_cast<size_t>(s.size));
        agentxx::plugin::PluginString::free(host, &s);
        return out;
    };

    switch (magic) {
        // ---- 能力行: 与 agent 侧同一套实现 (client 实例没有挂载作用域 → 进程级行) ----
        // 功能埋点 (providePoint) 是 agent 侧概念, client 侧不提供
        case B_PROVIDE_CAPABILITY:
            return JsEngine::capabilityProvideValue(
                ctx,
                pctx,
                agentxx::plugin::queryInterface<PluginxxCapabilitiesInterface>(
                    host,
                    PLUGINXX_INTERFACE_CAPABILITIES
                ),
                argc,
                argv,
                false,
                "provideCapability"
            );

        case B_UNPROVIDE_CAPABILITY:
            return JsEngine::capabilityUnprovideValue(
                ctx,
                pctx,
                agentxx::plugin::queryInterface<PluginxxCapabilitiesInterface>(
                    host,
                    PLUGINXX_INTERFACE_CAPABILITIES
                ),
                argc,
                argv
            );

        case B_LIST_CAPABILITIES:
            return JsEngine::capabilityListValue(
                ctx,
                pctx,
                agentxx::plugin::queryInterface<PluginxxCapabilitiesInterface>(
                    host,
                    PLUGINXX_INTERFACE_CAPABILITIES
                )
            );

        case B_CAPABILITY_INFO:
            return JsEngine::capabilityInfoValue(
                ctx,
                pctx,
                agentxx::plugin::queryInterface<PluginxxCapabilitiesInterface>(
                    host,
                    PLUGINXX_INTERFACE_CAPABILITIES
                ),
                argc,
                argv
            );

        case B_INVOKE_CAPABILITY:
            return JsEngine::capabilityInvokeValue(
                ctx,
                pctx,
                agentxx::plugin::queryInterface<PluginxxCapabilitiesInterface>(
                    host,
                    PLUGINXX_INTERFACE_CAPABILITIES
                ),
                argc,
                argv
            );

        // ---- JSON 辅助 (`agentxx.json`): 两侧同一套实现 ----
        case B_JSON_ESCAPE:
            return JsEngine::jsonEscapeValue(ctx, pctx, iface.json, argc, argv);

        case B_JSON_GET_STRING:
            return JsEngine::jsonGetStringValue(ctx, pctx, iface.json, argc, argv);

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

        case B_CLIENT_GET_OWN_INFO: {
            if (!iface.self || !iface.self->get_own_info) {
                return JS_NULL;
            }
            return tableJsonPromise(
                ctx,
                host,
                engine,
                "<own_info>",
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.self->get_own_info(host, cb, ud, err);
                }
            );
        }

        case B_GET_PLUGIN_ARGS: { // 与 agent 侧同名: client 侧走 self 表
            if (!iface.self || !iface.self->get_plugin_args) {
                return JS_NULL;
            }
            return tableJsonPromise(
                ctx,
                host,
                engine,
                "<plugin_args>",
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.self->get_plugin_args(host, cb, ud, err);
                }
            );
        }

        case B_CLIENT_GET_CONFIG_PATH: {
            if (!iface.self || !iface.self->get_plugin_config_path) {
                return JS_NewString(ctx, "");
            }
            return tableTextPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.self->get_plugin_config_path(host, cb, ud, err);
                }
            );
        }

        case B_GET_LANGUAGE: {
            if (!iface.self || !iface.self->get_language) {
                return JS_NewString(ctx, "en");
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.self->get_language(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NewString(c, "en");
                    }
                    return JS_NewStringLen(c, r.payload.data(), r.payload.size());
                }
            );
        }

        case B_SET_LANGUAGE: {
            if (!iface.self || !iface.self->set_language || argc < 1 || !JS_IsString(argv[0])) {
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
                    return iface.self->set_language(host, &langSv, cb, ud, err);
                }
            );
        }

        case B_CLIENT_GET_STATE: {
            if (!iface.session || !iface.session->get_client_state) {
                return JS_NULL;
            }
            return tableJsonPromise(
                ctx,
                host,
                engine,
                "<client_state>",
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.session->get_client_state(host, cb, ud, err);
                }
            );
        }

        case B_CLIENT_SEND_INPUT: {
            if (!iface.session || !iface.session->send_user_input || argc < 2) {
                return JS_ThrowTypeError(ctx, "sendUserInput: (sessionId, text) required");
            }
            std::string sid  = jsToCppString(ctx, argv[0]);
            std::string text = jsToCppString(ctx, argv[1]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, sidSvText = std::string(sid), textSvText = std::string(text)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                    auto textSv = agentxx::plugin::PluginStringView::from(textSvText.data(), textSvText.size());
                    return iface.session->send_user_input(host, &sidSv, &textSv, cb, ud, err);
                }
            );
        }

        case B_CLIENT_REQUEST_CANCEL: {
            if (!iface.session || !iface.session->request_cancel) {
                return JS_UNDEFINED;
            }
            std::string sid   = argc >= 1 ? jsToCppString(ctx, argv[0]) : std::string{};
            auto        sidSv = agentxx::plugin::PluginStringView::from(sid.data(), sid.size());
            // 不关心结果: 只提交 (cb = NULL)
            iface.session->request_cancel(host, &sidSv, nullptr, nullptr, nullptr);
            return JS_UNDEFINED;
        }

        case B_CLIENT_SEND_PLUGIN_DATA: {
            if (!iface.wire || !iface.wire->send_plugin_data || argc < 2) {
                return JS_FALSE;
            }
            std::string topic = jsToCppString(ctx, argv[0]);
            std::string payload
                = JS_IsString(argv[1]) ? jsToCppString(ctx, argv[1])
                                       : valueToJsonString(ctx, argv[1]);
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
                    return iface.wire->send_plugin_data(host, &topicSv, &paySv, cb, ud, err);
                }
            );
        }

        case B_CLIENT_SHOW_TOAST: {
            if (!iface.clientUi || !iface.clientUi->show_toast || argc < 1) {
                return JS_UNDEFINED;
            }
            std::string text  = jsToCppString(ctx, argv[0]);
            int32_t     level = 0;
            if (argc >= 2 && JS_IsNumber(argv[1])) {
                JS_ToInt32(ctx, &level, argv[1]);
            }
            auto textSv = agentxx::plugin::PluginStringView::from(text.data(), text.size());
            iface.clientUi->show_toast(host, &textSv, level, nullptr, nullptr, nullptr);
            return JS_UNDEFINED;
        }

        case B_CLIENT_UPDATE_TOOL_DECOR: {
            if (!iface.clientUi || !iface.clientUi->update_tool_decor || argc < 2) {
                return JS_FALSE;
            }
            std::string tcid  = jsToCppString(ctx, argv[0]);
            std::string decor
                = JS_IsString(argv[1]) ? jsToCppString(ctx, argv[1])
                                       : valueToJsonString(ctx, argv[1]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, tcidSvText = std::string(tcid), decorSvText = std::string(decor)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto tcidSv = agentxx::plugin::PluginStringView::from(tcidSvText.data(), tcidSvText.size());
                    auto decorSv = agentxx::plugin::PluginStringView::from(decorSvText.data(), decorSvText.size());
                    return iface.clientUi->update_tool_decor(host, &tcidSv, &decorSv, cb, ud, err);
                }
            );
        }

        case B_CLIENT_OPEN_OVERLAY: {
            if (!iface.clientUi || !iface.clientUi->open_overlay) {
                return JS_FALSE;
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "openOverlay: spec object required");
            }
            const JSValueConst specObj = argv[0];
            // 类型: 取 `kind`, 旧写法 `type` 仍能读; 数字直接用; 字符串按名字
            // (`mermaid` / `text` / `diff` / `custom`)
            int32_t kind = AGENTXX_OVERLAY_TEXT;
            {
                JSValue tv = JS_GetPropertyStr(ctx, specObj, "kind");
                if (JS_IsUndefined(tv) || JS_IsNull(tv)) {
                    JS_FreeValue(ctx, tv);
                    tv = JS_GetPropertyStr(ctx, specObj, "type");
                }
                if (JS_IsNumber(tv)) {
                    JS_ToInt32(ctx, &kind, tv);
                } else if (JS_IsString(tv)) {
                    const std::string name = jsToCppString(ctx, tv);
                    if (name == "mermaid") {
                        kind = AGENTXX_OVERLAY_MERMAID;
                    } else if (name == "diff") {
                        kind = AGENTXX_OVERLAY_DIFF;
                    } else if (name == "custom") {
                        kind = AGENTXX_OVERLAY_CUSTOM;
                    } else {
                        kind = AGENTXX_OVERLAY_TEXT;
                    }
                }
                JS_FreeValue(ctx, tv);
            }
            std::string title      = strField(specObj, "title");
            std::string payload    = strField(specObj, "payload");
            std::string optionsJson  = jsonField(specObj, "options");
            AgentxxOverlaySpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(AgentxxOverlaySpec);
            spec.kind        = kind;
            spec.title       = agentxx::plugin::PluginStringView::from(title.data(), title.size());
            spec.payload = agentxx::plugin::PluginStringView::from(payload.data(), payload.size());
            spec.options_json
                = agentxx::plugin::PluginStringView::from(optionsJson.data(), optionsJson.size());
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.clientUi->open_overlay(host, &spec, cb, ud, err);
                }
            );
        }

        case B_CLIENT_CLOSE_OVERLAY: {
            if (iface.clientUi && iface.clientUi->close_overlay) {
                iface.clientUi->close_overlay(host, nullptr, nullptr, nullptr);
            }
            return JS_UNDEFINED;
        }

        // ---- 声明式界面: 声明项 / 内容 / 插件自建插槽 ----
        // 与 C++ 插件用同一批表: 声明项只说"有这个位置", 画什么由内容给出。
        // 内容生成函数按 token 存在实例的 clientCallbacks 里, 由 contentGenerate 调用。
        case B_CLIENT_REGISTER_UI_ITEM: {
            if (!iface.ui || !iface.ui->register_entry) {
                return JS_FALSE; ///< 主程序不支持声明式界面: 附加能力, 忽略
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerUiItem: spec object required");
            }
            const JSValueConst specObj = argv[0];
            const std::string  id      = strField(specObj, "id");
            const std::string  slot    = strField(specObj, "slot");
            if (id.empty() || slot.empty()) {
                return JS_ThrowTypeError(ctx, "registerUiItem: id and slot required");
            }
            std::string data = jsonField(specObj, "data");
            if (data.empty()) {
                data = "{}";
            }
            int32_t order = 0;
            {
                JSValue ov = JS_GetPropertyStr(ctx, specObj, "order");
                if (JS_IsNumber(ov)) {
                    JS_ToInt32(ctx, &order, ov);
                }
                JS_FreeValue(ctx, ov);
            }
            PluginxxUiEntrySpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(PluginxxUiEntrySpec);
            spec.item_id     = agentxx::plugin::PluginStringView::from(id.data(), id.size());
            spec.type        = agentxx::plugin::PluginStringView::from(slot.data(), slot.size());
            spec.data_json   = agentxx::plugin::PluginStringView::from(data.data(), data.size());
            spec.order       = order;
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) { return iface.ui->register_entry(host, &spec, cb, ud, err); }
            );
        }

        case B_CLIENT_UNREGISTER_UI_ITEM: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "unregisterUiItem: id required");
            }
            const std::string id = jsToCppString(ctx, argv[0]);
            if (id.empty() || !iface.ui || !iface.ui->unregister_entry) {
                return JS_FALSE;
            }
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
                    return iface.ui->unregister_entry(host, &idSv, cb, ud, err); }
            );
        }

        case B_CLIENT_REGISTER_UI_CONTENT: {
            if (!iface.ui || !iface.ui->register_content) {
                return JS_FALSE;
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerUiContent: spec object required");
            }
            const JSValueConst specObj = argv[0];
            const std::string  id      = strField(specObj, "id");
            const std::string  slot    = strField(specObj, "slot");
            if (id.empty() || slot.empty()) {
                return JS_ThrowTypeError(ctx, "registerUiContent: slot and id required");
            }
            JSValue gen = JS_GetPropertyStr(ctx, specObj, "generate");
            if (!JS_IsFunction(ctx, gen)) {
                JS_FreeValue(ctx, gen);
                return JS_ThrowTypeError(ctx, "registerUiContent: generate function required");
            }
            auto reg         = std::make_shared<JsContentReg>();
            reg->engine      = engine;
            reg->instanceKey = pctx->instanceKey;
            reg->slot        = slot;
            reg->id          = id;
            const int64_t token = ++pctx->nextCallbackToken;
            reg->fnToken.store(token, std::memory_order_release);
            // 接管 JS_GetPropertyStr 给出的引用 (不再 Dup / Free, 随实例释放)
            pctx->clientCallbacks[token] = gen;

            const std::string title  = strField(specObj, "title");
            const std::string depict = strField(specObj, "depict");
            // 生成时要读的广播 (`{"名字": "广播 id"}`)，框架只收 id 数组
            const std::string broadcastsJson = jsonField(specObj, "broadcasts");
            std::string       deps           = depsJsonOfBroadcasts(broadcastsJson);
            if (deps.empty()) {
                deps = "[]";
            }
            reg->broadcastsJson = broadcastsJson.empty() ? std::string{"{}"} : broadcastsJson;
            std::string routes = jsonField(specObj, "routes");
            int32_t     order  = 0;
            {
                JSValue ov = JS_GetPropertyStr(ctx, specObj, "order");
                if (JS_IsNumber(ov)) {
                    JS_ToInt32(ctx, &order, ov);
                }
                JS_FreeValue(ctx, ov);
            }
            PluginxxUiContentSpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(PluginxxUiContentSpec);
            spec.id          = agentxx::plugin::PluginStringView::from(id.data(), id.size());
            spec.slot        = agentxx::plugin::PluginStringView::from(slot.data(), slot.size());
            spec.title       = agentxx::plugin::PluginStringView::from(title.data(), title.size());
            spec.depict      = agentxx::plugin::PluginStringView::from(depict.data(), depict.size());
            spec.routes_json = agentxx::plugin::PluginStringView::from(routes.data(), routes.size());
            spec.deps_json   = agentxx::plugin::PluginStringView::from(deps.data(), deps.size());
            spec.order       = order;
            spec.generate    = &JsEngine::contentGenerate;
            spec.user_data   = reg.get();
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) { return iface.ui->register_content(host, &spec, cb, ud, err); },
                [engine, iface, host, pctx, reg, slot, id](JSContext*, const JsTableResult& r)
                    -> JSValue {
                    if (!r.ok()) {
                        // 主程序拒绝 (参数非法 / 插槽不存在): 不留下无人用的脚本函数
                        dropContentCallbackOnJsThread(pctx, reg.get());
                        return JS_FALSE;
                    }
                    {
                        const std::string           key = slot + '\x1f' + id;
                        std::lock_guard<std::mutex> lk(engine->contentMtx_);
                        auto                        old = engine->contents_.find(key);
                        if (old != engine->contents_.end()) {
                            // 旧注册项不能就地释放: user_data 可能还有调用在用
                            old->second->dead.store(true, std::memory_order_release);
                            engine->retiredContents_.push_back(old->second);
                            engine->contents_.erase(old);
                        }
                        engine->contents_[key] = reg;
                    }
                    // 脚本先卸载时也要撤销 (主程序在插件实例卸载时同样会移除)
                    pctx->rollbackActions.push_back(
                        [engine, ui = iface.ui, host, instanceKey = pctx->instanceKey, slot, id]() {
                            engine->retireContentOnJsThread(instanceKey, slot, id);
                            if (ui && ui->unregister_content) {
                                auto idSv = agentxx::plugin::PluginStringView::from(
                                    id.data(),
                                    id.size()
                                );
                                ui->unregister_content(host, &idSv, nullptr, nullptr, nullptr);
                            }
                        }
                    );
                    return JS_TRUE;
                }
            );
        }

        case B_CLIENT_UNREGISTER_UI_CONTENT: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "unregisterUiContent: id required");
            }
            const std::string id = jsToCppString(ctx, argv[0]);
            if (id.empty() || !iface.ui || !iface.ui->unregister_content) {
                return JS_FALSE;
            }
            engine->retireContentOnJsThread(pctx->instanceKey, std::string{}, id);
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
                    return iface.ui->unregister_content(host, &idSv, cb, ud, err); }
            );
        }

        case B_CLIENT_PUSH_UI_CONTENT: {
            if (argc < 2 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "pushUiContent: id and content required");
            }
            if (!iface.ui || !iface.ui->push_content) {
                return JS_FALSE;
            }
            const std::string id      = jsToCppString(ctx, argv[0]);
            const std::string payload = contentPayloadText(ctx, argv[1]);
            if (id.empty() || payload.empty()) {
                return JS_FALSE;
            }
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id), payloadSvText = std::string(payload)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    auto payloadSv = agentxx::plugin::PluginStringView::from(payloadSvText.data(), payloadSvText.size());
                    return iface.ui->push_content(host, &idSv, &payloadSv, cb, ud, err); }
            );
        }

        case B_CLIENT_UPDATE_UI_SLOT: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "updateUiSlot: slot required");
            }
            if (!iface.ui || !iface.ui->update_slot) {
                return JS_FALSE;
            }
            const std::string slot = jsToCppString(ctx, argv[0]);
            if (slot.empty()) {
                return JS_FALSE;
            }
            std::string ids = "[]";
            if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
                ids = JS_IsString(argv[1]) ? jsToCppString(ctx, argv[1])
                                           : valueToJsonString(ctx, argv[1]);
            }
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, slotSvText = std::string(slot), idsSvText = std::string(ids)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto slotSv = agentxx::plugin::PluginStringView::from(slotSvText.data(), slotSvText.size());
                    auto idsSv = agentxx::plugin::PluginStringView::from(idsSvText.data(), idsSvText.size());
                    return iface.ui->update_slot(host, &slotSv, &idsSv, cb, ud, err); }
            );
        }

        // ---- 斜杠命令 (execute 同步返回动作 JSON) ----
        case B_CLIENT_REGISTER_COMMAND: {
            if (!iface.clientUi || !iface.clientUi->register_command) {
                return JS_FALSE; ///< 主程序不支持命令: 附加能力, 忽略
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerCommand: spec object required");
            }
            const JSValueConst specObj = argv[0];
            const std::string  name    = strField(specObj, "name");
            const std::string  desc    = strField(specObj, "description");
            JSValue            execFn  = JS_GetPropertyStr(ctx, specObj, "execute");
            if (name.empty() || !JS_IsFunction(ctx, execFn)) {
                JS_FreeValue(ctx, execFn);
                return JS_ThrowTypeError(ctx, "registerCommand: (name, execute) required");
            }
            JsClientCallback* cb = engine->newClientCallbackOnJsThread(pctx, execFn);
            JS_FreeValue(ctx, execFn);
            if (!cb) {
                return JS_FALSE;
            }
            cb->label = name;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, nameSvText = std::string(name), descSvText = std::string(desc), cb](
                    PluginxxOperatorCallback doneCb,
                    void*                     doneUd,
                    PluginxxString*           err
                ) {
                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                    auto descSv = agentxx::plugin::PluginStringView::from(descSvText.data(), descSvText.size());
                    return iface.clientUi->register_command(
                        host,
                        &nameSv,
                        &descSv,
                        &JsEngine::commandExecute,
                        cb,
                        doneCb,
                        doneUd,
                        err
                    );
                },
                [engine, iface, host, name, pctx, cb](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    if (!r.ok()) {
                        // 名字冲突 / 参数非法: 回调不会再被调用, 当场释放登记
                        engine->dropClientCallbackOnJsThread(pctx, cb);
                        engine->releaseClientCallback(cb);
                        return JS_FALSE;
                    }
                    pctx->clientCbByKey[fmt::format("cmd:{}", name)] = cb;
                    pctx->rollbackActions.push_back(
                        [engine, ui = iface.clientUi, host, name, pctx]() {
                            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                                pctx,
                                fmt::format("cmd:{}", name)
                            );
                            if (retired == nullptr || ui == nullptr
                                || ui->unregister_command == nullptr) {
                                return;
                            }
                            engine->releaseClientCallbackAfterCall(
                                engine,
                                host,
                                retired,
                                [ui, host, nameSvText = std::string(name)](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    auto nv = agentxx::plugin::PluginStringView::from(
                                        nameSvText.data(),
                                        nameSvText.size()
                                    );
                                    return ui->unregister_command(host, &nv, cb, ud, err);
                                }
                            );
                        }
                    );
                    (void)c;
                    return JS_TRUE;
                }
            );
        }

        case B_CLIENT_UNREGISTER_COMMAND: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "unregisterCommand: name required");
            }
            const std::string name = jsToCppString(ctx, argv[0]);
            if (name.empty()) {
                return JS_FALSE;
            }
            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                pctx,
                fmt::format("cmd:{}", name)
            );
            if (!iface.clientUi || !iface.clientUi->unregister_command) {
                return JS_FALSE;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, nvText = std::string(name)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto nv = agentxx::plugin::PluginStringView::from(nvText.data(), nvText.size());
                    return iface.clientUi->unregister_command(host, &nv, cb, ud, err);
                },
                [engine, retired](JSContext*, const JsTableResult& r) -> JSValue {
                    if (r.startError.empty()) {
                        engine->releaseClientCallback(retired);
                    }
                    return r.ok() ? JS_TRUE : JS_FALSE;
                }
            );
        }

        // ---- 按钮动作绑定 (fire-and-forget) ----
        case B_CLIENT_BIND_ACTION: {
            if (!iface.clientUi || !iface.clientUi->bind_action_handler) {
                return JS_FALSE;
            }
            if (argc < 2 || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "bindAction: (targetId, handler) required");
            }
            const std::string target = JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0])
                                                            : std::string{};
            JsClientCallback* cb = engine->newClientCallbackOnJsThread(pctx, argv[1]);
            if (!cb) {
                return JS_FALSE;
            }
            cb->label  = target;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, tgtSvText = std::string(target), cb](
                    PluginxxOperatorCallback doneCb,
                    void*                     doneUd,
                    PluginxxString*           err
                ) {
                    auto tgtSv = agentxx::plugin::PluginStringView::from(tgtSvText.data(), tgtSvText.size());
                    return iface.clientUi->bind_action_handler(
                        host,
                        &tgtSv,
                        &JsEngine::uiActionFire,
                        cb,
                        doneCb,
                        doneUd,
                        err
                    );
                },
                [engine, iface, host, target, pctx, cb](JSContext*, const JsTableResult& r)
                    -> JSValue {
                    if (!r.ok()) {
                        engine->dropClientCallbackOnJsThread(pctx, cb);
                        engine->releaseClientCallback(cb);
                        return JS_FALSE;
                    }
                    const std::string key = fmt::format("act:{}", target);
                    if (auto old = pctx->clientCbByKey.find(key);
                        old != pctx->clientCbByKey.end()) {
                        // 新绑定已在主程序生效: 旧处理器的早先派发都已跑完
                        engine->dropClientCallbackOnJsThread(pctx, old->second);
                        engine->releaseClientCallback(old->second);
                    }
                    pctx->clientCbByKey[key] = cb;
                    pctx->rollbackActions.push_back(
                        [engine, ui = iface.clientUi, host, target, pctx]() {
                            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                                pctx,
                                fmt::format("act:{}", target)
                            );
                            if (retired == nullptr || ui == nullptr
                                || ui->unbind_action_handler == nullptr) {
                                return;
                            }
                            engine->releaseClientCallbackAfterCall(
                                engine,
                                host,
                                retired,
                                [ui, host, tvText = std::string(target)](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    auto tv = agentxx::plugin::PluginStringView::from(
                                        tvText.data(),
                                        tvText.size()
                                    );
                                    return ui->unbind_action_handler(host, &tv, cb, ud, err);
                                }
                            );
                        }
                    );
                    return JS_TRUE;
                }
            );
        }

        case B_CLIENT_UNBIND_ACTION: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "unbindAction: targetId required");
            }
            const std::string target = jsToCppString(ctx, argv[0]);
            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                pctx,
                fmt::format("act:{}", target)
            );
            if (!iface.clientUi || !iface.clientUi->unbind_action_handler) {
                return JS_FALSE;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, tvText = std::string(target)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto tv = agentxx::plugin::PluginStringView::from(tvText.data(), tvText.size());
                    return iface.clientUi->unbind_action_handler(host, &tv, cb, ud, err);
                },
                [engine, retired](JSContext*, const JsTableResult& r) -> JSValue {
                    if (r.startError.empty()) {
                        engine->releaseClientCallback(retired);
                    }
                    return r.ok() ? JS_TRUE : JS_FALSE;
                }
            );
        }

        // ---- 定时器 (主程序驱动) ----
        case B_CLIENT_SET_TIMER: {
            if (!iface.timer || !iface.timer->set_timer) {
                return JS_NewInt64(ctx, 0); ///< 主程序不支持定时器 / 动画关闭
            }
            if (argc < 2 || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "setClientTimer: (spec, fn) required");
            }
            const JSValueConst specObj  = argc >= 1 && JS_IsObject(argv[0]) ? argv[0] : JS_UNDEFINED;
            const int32_t      interval = [&]() {
                JSValue v   = JS_GetPropertyStr(ctx, specObj, "intervalMs");
                int32_t out = 100;
                if (JS_IsNumber(v)) {
                    JS_ToInt32(ctx, &out, v);
                }
                JS_FreeValue(ctx, v);
                return out;
            }();
            const int32_t repeat = [&]() {
                JSValue v   = JS_GetPropertyStr(ctx, specObj, "repeat");
                int32_t out = 0;
                if (JS_IsNumber(v)) {
                    JS_ToInt32(ctx, &out, v);
                }
                JS_FreeValue(ctx, v);
                return out;
            }();
            const std::string ownerId = strField(specObj, "ownerId");
            const bool        pauseWhenHidden = [&]() {
                JSValue v = JS_GetPropertyStr(ctx, specObj, "pauseWhenHidden");
                const bool out = JS_ToBool(ctx, v) == 1;
                JS_FreeValue(ctx, v);
                return out;
            }();
            JsClientCallback* cb = engine->newClientCallbackOnJsThread(pctx, argv[1]);
            if (!cb) {
                return JS_NewInt64(ctx, 0);
            }
            auto ownerSv = agentxx::plugin::PluginStringView::from(ownerId.data(), ownerId.size());
            AgentxxTimerSpec spec{};
            spec.struct_size      = sizeof(AgentxxTimerSpec);
            spec.version          = 1;
            spec.interval_ms      = interval;
            spec.repeat           = repeat;
            spec.pause_when_hidden = pauseWhenHidden ? 1 : 0;
            spec.owner_id         = ownerSv;
            spec.on_timer         = &JsEngine::timerFire;
            spec.user_data        = cb;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback doneCb,
                    void*                     doneUd,
                    PluginxxString*           err
                ) {
                    return iface.timer->set_timer(host, &spec, doneCb, doneUd, err);
                },
                [engine, iface, host, pctx, cb, ownerId](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    auto* handle
                        = r.ok() ? agentxx::plugin::clientHandleFromText<AgentxxTimer>(r.text())
                                 : nullptr;
                    if (handle == nullptr) {
                        engine->dropClientCallbackOnJsThread(pctx, cb);
                        engine->releaseClientCallback(cb);
                        return JS_NewInt64(c, 0);
                    }
                    const int64_t token = ++pctx->nextCallbackToken;
                    cb->label           = fmt::format("timer:{}", token);
                    pctx->clientHandles[token] = JsPluginCtx::ClientHandle{
                        static_cast<int32_t>(ClientHandleKind::Timer),
                        handle,
                        ownerId
                    };
                    pctx->clientCbByKey[cb->label] = cb;
                    pctx->rollbackActions.push_back(
                        [engine, tm = iface.timer, host, pctx, token, key = cb->label]() {
                            auto live = pctx->clientHandles.find(token);
                            if (live == pctx->clientHandles.end()) {
                                return; ///< 脚本已取消: 回调也随取消释放了
                            }
                            auto* handle = static_cast<AgentxxTimer*>(live->second.handle);
                            pctx->clientHandles.erase(live);
                            JsClientCallback* retired
                                = engine->retireClientCallbackByKeyOnJsThread(pctx, key);
                            if (retired == nullptr || tm == nullptr
                                || tm->cancel_timer == nullptr) {
                                return;
                            }
                            engine->releaseClientCallbackAfterCall(
                                engine,
                                host,
                                retired,
                                [tm, host, handle](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    return tm->cancel_timer(
                                        host,
                                        static_cast<AgentxxTimer*>(handle),
                                        cb,
                                        ud,
                                        err
                                    );
                                }
                            );
                        }
                    );
                    return JS_NewInt64(c, token);
                }
            );
        }

        case B_CLIENT_CANCEL_TIMER: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "cancelClientTimer: handle required");
            }
            int64_t token = 0;
            JS_ToInt64(ctx, &token, argv[0]);
            auto it = pctx->clientHandles.find(token);
            if (it == pctx->clientHandles.end()
                || it->second.kind != static_cast<int32_t>(ClientHandleKind::Timer)) {
                return JS_FALSE;
            }
            void* handle = it->second.handle;
            pctx->clientHandles.erase(it);
            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                pctx,
                fmt::format("timer:{}", token)
            );
            if (iface.timer && iface.timer->cancel_timer) {
                engine->releaseClientCallbackAfterCall(
                    engine,
                    host,
                    retired,
                    [iface, host, handle](
                        PluginxxOperatorCallback cb,
                        void*                     ud,
                        PluginxxString*           err
                    ) {
                        return iface.timer->cancel_timer(
                            host,
                            static_cast<AgentxxTimer*>(handle),
                            cb,
                            ud,
                            err
                        );
                    }
                );
            }
            return JS_TRUE;
        }

        case B_CLIENT_IS_REGION_VISIBLE: {
            if (!iface.timer || !iface.timer->is_visible) {
                return JS_FALSE;
            }
            const std::string ownerId = JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0])
                                                              : std::string{};
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, ownerSvText = std::string(ownerId)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto ownerSv = agentxx::plugin::PluginStringView::from(ownerSvText.data(), ownerSvText.size());
                    return iface.timer->is_visible(host, &ownerSv, cb, ud, err);
                },
                [](JSContext*, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_FALSE;
                    }
                    // 正文是 `1`/`0` 文本
                    const auto text = r.text();
                    const bool visible = !text.empty() && text != "0" && text != "false";
                    return visible ? JS_TRUE : JS_FALSE;
                }
            );
        }

        // ---- 全局快捷键 ----
        case B_CLIENT_REGISTER_KEYBIND: {
            if (!iface.keybind || !iface.keybind->register_keybind) {
                return JS_NewInt64(ctx, 0);
            }
            if (argc < 2 || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "registerKeybind: (spec, fn) required");
            }
            const JSValueConst specObj = argc >= 1 && JS_IsObject(argv[0]) ? argv[0] : JS_UNDEFINED;
            const std::string  keys    = strField(specObj, "keys");
            const std::string  desc    = strField(specObj, "description");
            if (keys.empty()) {
                return JS_NewInt64(ctx, 0);
            }
            JsClientCallback* cb = engine->newClientCallbackOnJsThread(pctx, argv[1]);
            if (!cb) {
                return JS_NewInt64(ctx, 0);
            }
            cb->label    = keys;
            auto keysSv  = agentxx::plugin::PluginStringView::from(keys.data(), keys.size());
            auto descSv  = agentxx::plugin::PluginStringView::from(desc.data(), desc.size());
            AgentxxKeybindSpec spec{};
            spec.struct_size = sizeof(AgentxxKeybindSpec);
            spec.version     = 1;
            spec.keys        = keysSv;
            spec.description = descSv;
            spec.on_keybind  = &JsEngine::keybindFire;
            spec.user_data   = cb;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback doneCb,
                    void*                     doneUd,
                    PluginxxString*           err
                ) {
                    return iface.keybind->register_keybind(host, &spec, doneCb, doneUd, err);
                },
                [engine, iface, host, pctx, cb, keys](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    auto* handle
                        = r.ok() ? agentxx::plugin::clientHandleFromText<AgentxxKeybind>(r.text())
                                 : nullptr;
                    if (handle == nullptr) {
                        // 键位非法 / 已被占用 / 数量超限
                        engine->dropClientCallbackOnJsThread(pctx, cb);
                        engine->releaseClientCallback(cb);
                        return JS_NewInt64(c, 0);
                    }
                    const int64_t token = ++pctx->nextCallbackToken;
                    pctx->clientHandles[token] = JsPluginCtx::ClientHandle{
                        static_cast<int32_t>(ClientHandleKind::Keybind),
                        handle,
                        keys
                    };
                    pctx->clientCbByKey[fmt::format("keybind:{}", token)] = cb;
                    pctx->rollbackActions.push_back(
                        [engine,
                         kb = iface.keybind,
                         host,
                         pctx,
                         token,
                         key = fmt::format("keybind:{}", token)]() {
                            auto live = pctx->clientHandles.find(token);
                            if (live == pctx->clientHandles.end()) {
                                return; ///< 脚本已注销: 回调也随注销释放了
                            }
                            auto* handle = static_cast<AgentxxKeybind*>(live->second.handle);
                            pctx->clientHandles.erase(live);
                            JsClientCallback* retired
                                = engine->retireClientCallbackByKeyOnJsThread(pctx, key);
                            if (retired == nullptr || kb == nullptr
                                || kb->unregister_keybind == nullptr) {
                                return;
                            }
                            engine->releaseClientCallbackAfterCall(
                                engine,
                                host,
                                retired,
                                [kb, host, handle](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    return kb->unregister_keybind(
                                        host,
                                        static_cast<AgentxxKeybind*>(handle),
                                        cb,
                                        ud,
                                        err
                                    );
                                }
                            );
                        }
                    );
                    return JS_NewInt64(c, token);
                }
            );
        }

        case B_CLIENT_UNREGISTER_KEYBIND: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "unregisterKeybind: handle required");
            }
            int64_t token = 0;
            JS_ToInt64(ctx, &token, argv[0]);
            auto it = pctx->clientHandles.find(token);
            if (it == pctx->clientHandles.end()
                || it->second.kind != static_cast<int32_t>(ClientHandleKind::Keybind)) {
                return JS_FALSE;
            }
            void* handle = it->second.handle;
            pctx->clientHandles.erase(it);
            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                pctx,
                fmt::format("keybind:{}", token)
            );
            if (iface.keybind && iface.keybind->unregister_keybind) {
                engine->releaseClientCallbackAfterCall(
                    engine,
                    host,
                    retired,
                    [iface, host, handle](
                        PluginxxOperatorCallback cb,
                        void*                     ud,
                        PluginxxString*           err
                    ) {
                        return iface.keybind->unregister_keybind(
                            host,
                            static_cast<AgentxxKeybind*>(handle),
                            cb,
                            ud,
                            err
                        );
                    }
                );
            }
            return JS_TRUE;
        }

        case B_CLIENT_LIST_KEYBINDS: {
            if (!iface.keybind || !iface.keybind->list_keybinds) {
                return JS_NewArray(ctx);
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.keybind->list_keybinds(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NewArray(c);
                    }
                    JSValue out = JS_ParseJSON(c, r.payload.data(), r.payload.size(), "<keybinds>");
                    if (JS_IsException(out)) {
                        JS_FreeValue(c, out);
                        return JS_NewArray(c);
                    }
                    return out;
                }
            );
        }

        // ---- 网络 (`agentxx.net`: client 插件与 agent 插件同一张表) ----
        // 要结果的动作返回 Promise, 无结果动作提交即返回 (表入口本身是异步操作约定)。
        // 网络服务自有线程, 不经 client io 线程 —— 同步回调里调也不会与界面互等。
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

        // ---- 其余通用表 (与 agent 侧同名同义, 只是数据来自客户端) ----
        case B_GET_CONFIG: {
            // 本插件的配置段 (yaml `plugin.list` 条目 config + args 的内容)
            if (!iface.config || !iface.config->get_config) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.config->get_config(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<config>");
                }
            );
        }

        case B_LIST_PLUGINS: {
            // 本主程序已加载的插件清单 (两侧各自的清单)
            if (!iface.plugins || !iface.plugins->list_plugins) {
                return JS_NewArray(ctx);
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
                    return jsonTextToValue(c, r.payload, "<plugins>");
                }
            );
        }

        case B_GET_PLUGIN: {
            if (!iface.plugins || !iface.plugins->get_plugin || argc < 1
                || !JS_IsString(argv[0])) {
                return JS_NULL;
            }
            const std::string name = jsToCppString(ctx, argv[0]);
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
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<plugin>");
                }
            );
        }

        case B_DECLARE_BROADCAST: {
            if (!iface.broadcasts || !iface.broadcasts->declare_broadcast || argc < 1) {
                return JS_FALSE;
            }
            const std::string decl   = argsJsonText(ctx, argv[0]);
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
                    // 没声明 / 没当前值 / 已结束 都返回 null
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
            const std::string id     = jsToCppString(ctx, argv[0]);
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

        case B_SUBSCRIBE: {
            if (!iface.broadcasts || !iface.broadcasts->subscribe_broadcast || argc < 2
                || !JS_IsString(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "subscribe: (topic, handler, options?) required");
            }
            const std::string topic = jsToCppString(ctx, argv[0]);
            // 可选第三参 {intervalMs, mode, onEnd}: 与 agent 侧同一套语义
            JSValue     onEnd = JS_UNDEFINED;
            std::string optionsJson;
            if (argc >= 3 && JS_IsObject(argv[2])) {
                optionsJson      = subscribeOptionsJsonOf(ctx, argv[2]);
                JSValue onEndVal = JS_GetPropertyStr(ctx, argv[2], "onEnd");
                if (JS_IsFunction(ctx, onEndVal)) {
                    onEnd = onEndVal; ///< 接管引用, 分支结束时 Free
                } else {
                    JS_FreeValue(ctx, onEndVal);
                }
            }
            auto binding    = std::make_unique<JsHookBinding>();
            binding->engine = engine;
            binding->instanceKey = pctx->instanceKey;
            binding->topic  = topic;
            const bool hasOptions = !optionsJson.empty();
            // client 侧没有 agent 作用域: 传 nullptr = 订阅主程序总线
            // 绑定对象先入表: 它的地址已交给主程序 (user_data), 必须活到实例销毁
            JsHookBinding* rawBinding = binding.get();
            pctx->hookBindings.push_back(std::move(binding));
            const bool  wantEnd = JS_IsFunction(ctx, onEnd);
            JSValue     fnKeep  = JS_DupValue(ctx, argv[1]);
            JSValue     endKeep = wantEnd ? JS_DupValue(ctx, onEnd) : JS_UNDEFINED;
            JS_FreeValue(ctx, onEnd);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, topicSvText = std::string(topic), optSvText = std::string(optionsJson), hasOptions, rawBinding, wantEnd](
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
                            nullptr,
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
                        nullptr,
                        &topicSv,
                        &JsEngine::eventFire,
                        rawBinding,
                        optPtr,
                        cb,
                        opUd,
                        err
                    );
                },
                [host, iface, pctx, topic, fnKeep, endKeep, wantEnd, rawBinding](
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
                    const int64_t token = ++pctx->nextCallbackToken;
                    // 处理器同时进实例订阅表: 派发 (`doEventFire`) 按它找回调
                    // (appendSubEntry 内部会 Dup, 这里放掉自己的两份引用)
                    const int64_t entryIdx = appendSubEntry(c, pctx, topic, fnKeep, endKeep);
                    JS_FreeValue(c, fnKeep);
                    if (wantEnd) {
                        JS_FreeValue(c, endKeep);
                    }
                    rawBinding->token      = entryIdx;
                    pctx->clientSubs[token] = JsPluginCtx::ClientSub{sub, entryIdx};
                    pctx->rollbackActions.push_back([host, bc = iface.broadcasts, sub]() {
                        agentxx::plugin::unsubscribePluginBroadcastNoWait(host, bc, sub);
                    });
                    return JS_NewInt64(c, token);
                }
            );
        }

        case B_UNSUBSCRIBE: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "unsubscribe: token required");
            }
            int64_t token = 0;
            JS_ToInt64(ctx, &token, argv[0]);
            auto it = pctx->clientSubs.find(token);
            if (it != pctx->clientSubs.end()) {
                if (it->second.sub != nullptr) {
                    agentxx::plugin::unsubscribePluginBroadcastNoWait(
                        host,
                        iface.broadcasts,
                        it->second.sub
                    );
                }
                // 订阅表里的处理器一并置空 (JSValue 只在 JS 线程释放)
                if (it->second.entry >= 0) {
                    JS_SetPropertyUint32(
                        ctx,
                        pctx->agents,
                        static_cast<uint32_t>(it->second.entry),
                        JS_UNDEFINED
                    );
                }
                pctx->clientSubs.erase(it);
            }
            return JS_UNDEFINED;
        }

        case B_PUBLISH: {
            std::string topic = argc >= 1 ? jsToCppString(ctx, argv[0]) : std::string{};
            std::string payload = "{}";
            if (argc >= 2) {
                if (JS_IsString(argv[1])) {
                    payload = jsToCppString(ctx, argv[1]);
                } else if (JS_IsObject(argv[1])) {
                    const std::string text = valueToJsonString(ctx, argv[1]);
                    if (!text.empty()) {
                        payload = text;
                    }
                }
            }
            auto topicSv = agentxx::plugin::PluginStringView::from(topic.data(), topic.size());
            auto paySv = agentxx::plugin::PluginStringView::from(payload.data(), payload.size());
            agentxx::plugin::publishPluginBroadcastNoWait(host, iface.broadcasts, topicSv, paySv);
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

        default:
            return JS_ThrowInternalError(
                ctx,
                "bridge method not available on client side (magic %d)",
                magic
            );
    }
}
