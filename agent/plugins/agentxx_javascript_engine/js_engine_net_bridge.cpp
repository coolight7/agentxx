/// 网络桥: netBridgeCall (agent 与 client 共用)
#include "js_engine_helpers.h"

// =====================================================================
// 网络桥 (agent 与 client 两侧共用)
// =====================================================================

JSValue JsEngine::netBridgeCall(
    JSContext*              ctx,
    JsPluginCtx*            pctx,
    int                     magic,
    int                     argc,
    JSValueConst*           argv,
    const PluginxxNetInterface* net
) {
    auto*               engine = pctx ? pctx->engine : nullptr;
    const PluginxxHost* host   = pctx ? pctx->host : nullptr;
    if (!engine || !host) {
        return JS_ThrowInternalError(ctx, "agentxx net bridge: plugin context invalid");
    }

    /// 提交一次网络调用 (异步操作约定的唯一入口)
    /// - 网络服务自有线程 (提交即返回), 入口不占主程序 io 线程
    /// - 返回 true = 已受理 (`cb` 非空时结果经 [onNetCallDone] 回到 JS 线程);
    ///   false = 未受理, 原因写进 `error`
    auto netCallOp = [&](const std::string&        op,
                         const std::string&        argsJson,
                         PluginxxOperatorCallback  cb,
                         void*                     cbUd,
                         int64_t*                  requestId,
                         std::string&              error) -> bool {
        if (!net || !net->call) {
            error = "主程序没有提供网络能力";
            return false;
        }
        auto           opSv   = agentxx::plugin::PluginStringView::from(op.data(), op.size());
        auto           argsSv = agentxx::plugin::PluginStringView::from(argsJson.data(), argsJson.size());
        PluginxxString err{nullptr, 0};
        auto*          handle = net->call(host, &opSv, &argsSv, requestId, cb, cbUd, &err);
        if (err.data) {
            error.assign(err.data, static_cast<size_t>(err.size));
            agentxx::plugin::PluginString::free(host, &err);
        }
        return handle != nullptr;
    };

    /// 无结果动作 (ws.connect / ws.send / ws.close / http.respond): 提交完就返回
    /// - 返回 `{ok:true, requestId}` (已提交) 或 `{ok:false, error, message}` (未受理)
    /// - 业务结果靠广播事件 (`ws.open` / `ws.close` …), 不占住 JS 线程
    auto netSubmit = [&](const std::string& op, const std::string& argsJson) -> JSValue {
        std::string   error;
        int64_t       requestId = 0;
        const bool    accepted  = netCallOp(op, argsJson, nullptr, nullptr, &requestId, error);
        if (!accepted) {
            return netErrorObject(
                ctx,
                "failed",
                error.empty() ? std::string{"net: not accepted"} : error
            );
        }
        JSValue out = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, out, "ok", JS_TRUE);
        JS_SetPropertyStr(ctx, out, "requestId", JS_NewInt64(ctx, requestId));
        return out;
    };

    /// 要结果的网络调用 (Promise): 只受理, 结果经完成回调 settle
    /// - Promise 总是 resolve 成结果对象; 受理失败也是对象 (`ok:false`)
    auto netAsync = [&](const std::string& op, const std::string& argsJson) -> JSValue {
        JSValue resolving[2];
        JSValue promise = JS_NewPromiseCapability(ctx, resolving);
        if (JS_IsException(promise)) {
            return promise;
        }
        auto* bridge    = new JsNetBridge{};
        bridge->engine  = engine;
        bridge->ctx     = ctx;
        bridge->resolve = resolving[0];
        bridge->reject  = resolving[1];
        std::string   error;
        int64_t       requestId = 0;
        const bool    accepted  = netCallOp(
            op,
            argsJson,
            &JsEngine::onNetCallDone,
            bridge,
            &requestId,
            error
        );
        if (!accepted) {
            bool expected = false;
            if (bridge->settled.compare_exchange_strong(
                    expected,
                    true,
                    std::memory_order_acq_rel
                )) {
                bridge->engine->settleNetCall(
                    bridge,
                    PLUGINXX_OPERATOR_FAILED,
                    error.empty() ? fmt::format("net.{}: rejected", op) : std::move(error)
                );
            }
            return promise;
        }
        bridge->requestId.store(requestId, std::memory_order_release);
        return promise;
    };

    /// 网络参数 JSON: 第一个参数可以是 url 字符串或选项对象 (字段原样保留),
    /// 再叠加一个字符串字段 (文件名 / 不需要时传空)
    auto netArgs = [&](JSValueConst urlOrOptions,
                       const char*  extraKey,
                       const std::string& extraValue) -> std::string {
        utilxx_base::Json args = utilxx_base::Json::object();
        std::string       url;
        if (JS_IsString(urlOrOptions)) {
            url = jsToCppString(ctx, urlOrOptions);
        } else if (JS_IsObject(urlOrOptions) && !JS_IsFunction(ctx, urlOrOptions)) {
            try {
                auto doc = utilxx_base::Json::parse(valueToJsonString(ctx, urlOrOptions));
                if (doc.is_object()) {
                    args = std::move(doc);
                    url  = args.value("url", std::string{});
                }
            } catch (...) {
            }
        }
        if (!url.empty()) {
            args["url"] = url;
        }
        if (extraKey != nullptr && !extraValue.empty()) {
            args[extraKey] = extraValue;
        }
        return args.dump();
    };

    // 要结果的动作一律 Promise (不占住 JS 线程); 无结果动作提交即返回。
    // 注意: 同一引擎里的脚本共享一份网络资源 (归属是该插件实例), 连接 id 要自己带前缀。
    switch (magic) {
        case B_NET_CALL: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "netCall: op string required");
            }
            return netAsync(
                jsToCppString(ctx, argv[0]),
                argc >= 2 ? argsJsonText(ctx, argv[1]) : std::string{"{}"}
            );
        }

        case B_NET_FETCH:
        case B_NET_DOWNLOAD: {
            // netFetch(urlOrOptions) / netDownload(urlOrOptions, fileName?)
            // - 选项对象的字段原样交给网络侧 (`method` / `headers` / `timeoutMs` …)
            const char* op = magic == B_NET_DOWNLOAD ? pluginxx::net_op::httpDownload
                                                     : pluginxx::net_op::httpFetch;
            if (argc < 1) {
                return JS_ThrowTypeError(ctx, "netFetch/netDownload: url required");
            }
            std::string fileName;
            if (argc >= 2 && JS_IsString(argv[1])) {
                fileName = jsToCppString(ctx, argv[1]);
            }
            return netAsync(op, netArgs(argv[0], "fileName", fileName));
        }

        case B_NET_WS_CONNECT: {
            // netWsConnect(urlOrOptions): 提交完即返回, 握手结果看 `ws.open` 事件
            if (argc < 1) {
                return JS_ThrowTypeError(ctx, "netWsConnect: url required");
            }
            return netSubmit(pluginxx::net_op::wsConnect, netArgs(argv[0], nullptr, std::string{}));
        }

        case B_NET_WS_SEND: {
            if (argc < 2) {
                return JS_ThrowTypeError(ctx, "netWsSend: (id, text) required");
            }
            utilxx_base::Json args = utilxx_base::Json::object();
            args["id"]             = jsToCppString(ctx, argv[0]);
            args["text"]           = jsToCppString(ctx, argv[1]);
            return netSubmit(pluginxx::net_op::wsSend, args.dump());
        }

        case B_NET_WS_CLOSE: {
            if (argc < 1) {
                return JS_ThrowTypeError(ctx, "netWsClose: id required");
            }
            utilxx_base::Json args = utilxx_base::Json::object();
            args["id"]             = jsToCppString(ctx, argv[0]);
            int64_t closeCode      = 1000;
            if (argc >= 2 && JS_IsNumber(argv[1])) {
                JS_ToInt64(ctx, &closeCode, argv[1]);
            }
            args["code"] = closeCode;
            if (argc >= 3) {
                args["reason"] = jsToCppString(ctx, argv[2]);
            }
            return netSubmit(pluginxx::net_op::wsClose, args.dump());
        }

        case B_NET_HTTP_SERVE:
            // netHttpServe(options): 要拿到监听地址, 所以等结果
            return netAsync(
                pluginxx::net_op::httpServe,
                argc >= 1 ? argsJsonText(ctx, argv[0]) : std::string{"{}"}
            );

        case B_NET_HTTP_RESPOND:
            // netHttpRespond(options): 回字节到对端, 提交完就返回
            return netSubmit(
                pluginxx::net_op::httpRespond,
                argc >= 1 ? argsJsonText(ctx, argv[0]) : std::string{"{}"}
            );

        case B_NET_INFO:
            return netAsync(pluginxx::net_op::info, "{}");

        case B_NET_CANCEL: {
            int64_t requestId = 0;
            if (argc >= 1) {
                JS_ToInt64(ctx, &requestId, argv[0]);
            }
            if (!net || !net->cancel || requestId <= 0) {
                return netOutcomeToValue(ctx, PLUGINXX_RESULT_ERROR_ARG, std::string{});
            }
            PluginxxString out{nullptr, 0};
            const int32_t  code = net->cancel(host, requestId, &out);
            std::string    json;
            if (out.data) {
                json.assign(out.data, static_cast<size_t>(out.size));
                agentxx::plugin::PluginString::free(host, &out);
            }
            return netOutcomeToValue(ctx, code, json);
        }

        default:
            return JS_ThrowInternalError(ctx, "unknown net bridge magic %d", magic);
    }
}
