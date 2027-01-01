/// client 侧内容生成、回答凭据与脚本回调 (命令 / 动作 / 定时器 / 快捷键)
#include "js_engine_helpers.h"

// =====================================================================
// client 侧工具特化渲染: io 线程 → JS 线程 (结果经完成通知交回)
// =====================================================================

namespace {

/// 完成通知里的快照: 渲染回调与命令 execute 共用一套 "值 → 正文" 规则
std::unique_ptr<JsReply> takeReply(const PluginxxOperatorNotify* notify) {
    if (!notify || !notify->done) {
        return nullptr;
    }
    auto reply      = std::make_unique<JsReply>();
    reply->notify   = *notify;
    return reply;
}

} // namespace

void PLUGINXX_CALL JsEngine::contentGenerate(
    const PluginxxHost*           host,
    const PluginxxStringView*     ctx_json,
    void*                         user_data,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    (void)host;
    if (user_data == nullptr || notify == nullptr) {
        agentxx::plugin::PluginString::set(
            host,
            error_out,
            "content generate needs input and notify"
        );
        return;
    }
    auto* reg    = static_cast<JsContentReg*>(user_data);
    auto* engine = reg->engine;
    if (!engine || reg->dead.load(std::memory_order_acquire)
        || reg->fnToken.load(std::memory_order_acquire) == 0) {
        agentxx::plugin::PluginString::set(
            host,
            error_out,
            "content registration is gone"
        );
        return;
    }
    auto reply = takeReply(notify);
    if (!reply) {
        return;
    }
    reply->content = true;
    try {
        auto call     = std::make_unique<JsContentCall>();
        call->slot    = reg->slot;
        call->id      = reg->id;
        call->ctxJson = (ctx_json != nullptr && ctx_json->data != nullptr)
                            ? std::string{ctx_json->data, static_cast<size_t>(ctx_json->size)}
                            : std::string{"{}"};
        JsReply* raw  = reply.release();
        if (!engine->postContentCall(reg, std::move(call), raw)) {
            // 引擎已停止: 按"本次没有内容"收尾
            failReply(raw, "js engine stopped");
        }
        return;
    } catch (...) {
        failReply(reply.release(), "content generate failed");
    }
}

bool JsEngine::postContentCall(
    JsContentReg*                  reg,
    std::unique_ptr<JsContentCall> call,
    JsReply*                       reply
) {
    if (!reg || !call || !reply) {
        return false;
    }
    // 任务自己持有输入与凭据 (堆上), 不引用调用方栈
    auto* raw = call.release();
    return post([this, reg, raw, reply]() {
        std::unique_ptr<JsContentCall> own(raw);
        runContentCallOnJsThread(reg, raw, reply);
    });
}

void JsEngine::runContentCallOnJsThread(
    JsContentReg*  reg,
    JsContentCall* call,
    JsReply*       reply
) noexcept {
    if (!reg || !call || !reply) {
        failReply(reply, "bad content call");
        return;
    }
    try {
        JSContext* ctx     = nullptr;
        JSValue    ret     = JS_UNDEFINED;
        const auto outcome = invokeClientCallbackOnJsThread(
            reg->instanceKey,
            reg->fnToken.load(std::memory_order_acquire),
            reg->dead.load(std::memory_order_acquire),
            "ui content generate",
            mapContentCtxJson(reg->broadcastsJson, call->ctxJson),
            "<ui_content_ctx>",
            &ctx,
            &ret
        );
        if (outcome == ClientCallbackOutcome::Ok) {
            finishJsReply(ctx, reply, ret);
            return;
        }
        const char* reason = outcome == ClientCallbackOutcome::Threw
                                 ? "threw"
                                 : (outcome == ClientCallbackOutcome::Retired ? "retired" : "gone");
        failReply(reply, fmt::format("ui content generate {}", reason));
    } catch (...) {
        failReply(reply, "ui content generate failed");
    }
}

// =====================================================================
// 完成通知: 值 → 正文, 以及 Promise 的后续交回
// =====================================================================

std::string JsEngine::replyText(JSContext* ctx, const JsReply& reply, JSValueConst value) {
    if (JS_IsNull(value) || JS_IsUndefined(value)) {
        return {};
    }
    if (reply.content) {
        // 内容约定: `{"json": <界面文档>}` (字符串 / 对象 / 数组都接受)
        return contentPayloadText(ctx, value);
    }
    if (JS_IsString(value)) {
        return jsToCppString(ctx, value);
    }
    if (reply.collapsed) {
        // 折叠内容只要一行文本: 对象允许用 {text: "..."} 形态 (方便顺带返回其它字段)
        if (JS_IsObject(value) && !JS_IsFunction(ctx, value)) {
            JSValue tv = JS_GetPropertyStr(ctx, value, "text");
            if (JS_IsString(tv)) {
                std::string text = jsToCppString(ctx, tv);
                JS_FreeValue(ctx, tv);
                return text;
            }
            JS_FreeValue(ctx, tv);
        }
        return {}; ///< 数组/数字/其它形态: 按"没有自定义内容"处理
    }
    // 展开内容 / 命令动作: 数组与对象都序列化成 JSON 文本
    return valueToJsonString(ctx, value);
}

void JsEngine::deliverReply(JsReply* reply, const std::string& text) {
    if (!reply) {
        return;
    }
    const PluginxxStringView view{text.data(), static_cast<uint64_t>(text.size())};
    if (reply->notify.done) {
        reply->notify.done(reply->notify.host_ud, PLUGINXX_OPERATOR_OK, &view);
    }
    delete reply;
}

void JsEngine::failReply(JsReply* reply, std::string_view reason) {
    if (!reply) {
        return;
    }
    XX_LOGD("js reply failed: {}", reason);
    const PluginxxStringView view{reason.data(), static_cast<uint64_t>(reason.size())};
    if (reply->notify.done) {
        reply->notify.done(reply->notify.host_ud, PLUGINXX_OPERATOR_FAILED, &view);
    }
    delete reply;
}

int64_t JsEngine::retainReply(JsReply* reply, std::string_view instanceKey) {
    if (reply == nullptr) {
        return 0;
    }
    const int64_t token = nextReplyToken_++;
    pendingReplies_.emplace(token, PendingReply{reply, std::string{instanceKey}});
    return token;
}

JsReply* JsEngine::takePendingReply(int64_t token) {
    auto it = pendingReplies_.find(token);
    if (it == pendingReplies_.end()) {
        return nullptr; ///< 已结算 (thenable 重复调用 resolve / reject)
    }
    JsReply* reply = it->second.reply;
    pendingReplies_.erase(it);
    return reply;
}

void JsEngine::failPendingReplies(std::string_view instanceKey, std::string_view reason) {
    std::vector<JsReply*> dropped;
    for (auto it = pendingReplies_.begin(); it != pendingReplies_.end();) {
        if (it->second.instanceKey == instanceKey) {
            dropped.push_back(it->second.reply);
            it = pendingReplies_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto* reply : dropped) {
        failReply(reply, reason);
    }
}

void JsEngine::failAllPendingReplies(std::string_view reason) {
    std::vector<JsReply*> dropped;
    dropped.reserve(pendingReplies_.size());
    for (auto& [token, pending] : pendingReplies_) {
        (void)token;
        dropped.push_back(pending.reply);
    }
    pendingReplies_.clear();
    for (auto* reply : dropped) {
        failReply(reply, reason);
    }
}

void JsEngine::finishJsReply(JSContext* ctx, JsReply* reply, JSValue ret) {
    if (!reply) {
        JS_FreeValue(ctx, ret);
        return;
    }
    // thenable: 挂 then/catch, resolve 后再交回 (回调本身立即返回)
    if (JS_IsObject(ret) && !JS_IsFunction(ctx, ret)) {
        JSValue thenFn = JS_GetPropertyStr(ctx, ret, "then");
        if (JS_IsFunction(ctx, thenFn)) {
            auto* pctx   = pluginCtxOf(ctx);
            auto* engine = pctx != nullptr ? pctx->engine : nullptr;
            if (engine == nullptr) {
                JS_FreeValue(ctx, thenFn);
                JS_FreeValue(ctx, ret);
                failReply(reply, "reply engine gone");
                return;
            }
            // 凭据进引擎的 token 表: onOk / onErr 共用同一个 token, 先到先得;
            // 不把指针放进 JS 数字, 重复结算时查不到凭据直接忽略
            const int64_t token = engine->retainReply(reply, pctx->instanceKey);
            JSValue       data[2] = {
                JS_NewInt64(ctx, token),
                JS_NewInt64(ctx, static_cast<int64_t>(reinterpret_cast<intptr_t>(engine)))
            };
            JSValue onOk = JS_NewCFunctionData(ctx, &JsEngine::jsReplySettled, 1, 0, 2, data);
            JSValue onErr = JS_NewCFunctionData(ctx, &JsEngine::jsReplySettled, 1, 1, 2, data);
            JS_FreeValue(ctx, data[0]);
            JS_FreeValue(ctx, data[1]);
            JSValue argv[2] = {onOk, onErr};
            JSValue called  = JS_Call(ctx, thenFn, ret, 2, argv);
            if (JS_IsException(called)) {
                JSValue exc = JS_GetException(ctx);
                XX_LOGW(
                    "interpreter.js: thenable rejected: {}",
                    valueToJsonString(ctx, exc)
                );
                JS_FreeValue(ctx, exc);
                // then() 失败: thenable 不会再来结算, 把凭据取回并按失败交回
                if (JsReply* pending = engine->takePendingReply(token)) {
                    failReply(pending, "thenable rejected");
                }
            }
            JS_FreeValue(ctx, called);
            JS_FreeValue(ctx, thenFn);
            JS_FreeValue(ctx, onOk);
            JS_FreeValue(ctx, onErr);
            JS_FreeValue(ctx, ret);
            return;
        }
        JS_FreeValue(ctx, thenFn);
    }
    const std::string text = replyText(ctx, *reply, ret);
    JS_FreeValue(ctx, ret);
    deliverReply(reply, text);
}

JSValue JsEngine::jsReplySettled(
    JSContext*    ctx,
    JSValueConst  this_val,
    int           argc,
    JSValueConst* argv,
    int           magic,
    JSValueConst* func_data
) {
    (void)this_val;
    int64_t token     = 0;
    int64_t rawEngine = 0;
    if (!func_data || JS_ToInt64Ext(ctx, &token, func_data[0]) != 0
        || JS_ToInt64Ext(ctx, &rawEngine, func_data[1]) != 0) {
        return JS_UNDEFINED;
    }
    auto* engine = reinterpret_cast<JsEngine*>(static_cast<intptr_t>(rawEngine));
    if (engine == nullptr) {
        return JS_UNDEFINED;
    }
    JsReply* reply = engine->takePendingReply(token);
    if (!reply) {
        return JS_UNDEFINED; ///< 已结算 (thenable 重复调用 resolve / reject)
    }
    if (magic != 0) {
        std::string reason = argc >= 1 ? valueToJsonString(ctx, argv[0]) : std::string{};
        XX_LOGW("interpreter.js: client reply rejected: {}", reason);
        failReply(reply, "script rejected");
        return JS_UNDEFINED;
    }
    const JSValue value = argc >= 1 ? argv[0] : JS_UNDEFINED;
    const std::string text = replyText(ctx, *reply, value);
    deliverReply(reply, text);
    return JS_UNDEFINED;
}

void JsEngine::retireContentOnJsThread(
    const std::string& instanceKey,
    const std::string& slot,
    const std::string& id
) {
    std::vector<std::shared_ptr<JsContentReg>> dropped;
    {
        std::lock_guard<std::mutex> lk(contentMtx_);
        for (auto it = contents_.begin(); it != contents_.end();) {
            const auto& reg = it->second;
            // 空 instanceKey = 任意实例 (脚本卸载回滚时只按插槽与 id 找)
            if ((!instanceKey.empty() && reg->instanceKey != instanceKey)
                || (!slot.empty() && reg->slot != slot) || (!id.empty() && reg->id != id)) {
                ++it;
                continue;
            }
            reg->dead.store(true, std::memory_order_release);
            dropped.push_back(reg);
            // 注册项不就地释放: user_data 可能还有调用在用, 留到引擎析构
            retiredContents_.push_back(reg);
            it = contents_.erase(it);
        }
    }
    if (dropped.empty()) {
        return;
    }
    for (const auto& reg : dropped) {
        if (auto pctx = findPlugin(reg->instanceKey)) {
            dropContentCallbackOnJsThread(pctx.get(), reg.get());
        }
    }
}

void JsEngine::dropContentCallbackOnJsThread(JsPluginCtx* pctx, JsContentReg* reg) {
    if (!pctx || !pctx->ctx || !reg) {
        return;
    }
    const int64_t token = reg->fnToken.exchange(0, std::memory_order_acq_rel);
    if (token == 0) {
        return;
    }
    auto it = pctx->clientCallbacks.find(token);
    if (it != pctx->clientCallbacks.end()) {
        JS_FreeValue(pctx->ctx, it->second);
        pctx->clientCallbacks.erase(it);
    }
}

// =====================================================================
// client 侧脚本回调: 命令 execute (同步) 与动作/定时器/快捷键 (投递)
// =====================================================================

JsClientCallback* JsEngine::newClientCallbackOnJsThread(JsPluginCtx* pctx, JSValueConst fn) {
    if (!pctx || !pctx->ctx || !JS_IsFunction(pctx->ctx, fn)) {
        return nullptr;
    }
    auto cb         = std::make_unique<JsClientCallback>();
    cb->engine      = this;
    cb->instanceKey = pctx->instanceKey;
    const int64_t token = ++pctx->nextCallbackToken;
    cb->fnToken.store(token, std::memory_order_release);
    pctx->clientCallbacks[token] = JS_DupValue(pctx->ctx, fn);
    auto* raw                    = cb.get();
    {
        std::lock_guard<std::mutex> lk(clientCbMtx_);
        clientCbs_.push_back(std::move(cb));
    }
    return raw;
}

void JsEngine::dropClientCallbackOnJsThread(JsPluginCtx* pctx, JsClientCallback* cb) {
    if (!cb) {
        return;
    }
    cb->dead.store(true, std::memory_order_release);
    const int64_t token = cb->fnToken.exchange(0, std::memory_order_acq_rel);
    if (!pctx || !pctx->ctx || token == 0) {
        return;
    }
    auto it = pctx->clientCallbacks.find(token);
    if (it != pctx->clientCallbacks.end()) {
        JS_FreeValue(pctx->ctx, it->second);
        pctx->clientCallbacks.erase(it);
    }
}

JsClientCallback* JsEngine::retireClientCallbackByKeyOnJsThread(
    JsPluginCtx*       pctx,
    const std::string& key
) {
    if (!pctx) {
        return nullptr;
    }
    auto it = pctx->clientCbByKey.find(key);
    if (it == pctx->clientCbByKey.end()) {
        return nullptr;
    }
    JsClientCallback* cb = it->second;
    pctx->clientCbByKey.erase(it);
    dropClientCallbackOnJsThread(pctx, cb);
    return cb;
}

void JsEngine::releaseClientCallback(JsClientCallback* cb) noexcept {
    if (cb == nullptr) {
        return;
    }
    std::unique_ptr<JsClientCallback> dead;
    {
        std::lock_guard<std::mutex> lk(clientCbMtx_);
        auto it = std::find_if(
            clientCbs_.begin(),
            clientCbs_.end(),
            [cb](const std::unique_ptr<JsClientCallback>& item) { return item.get() == cb; }
        );
        if (it == clientCbs_.end()) {
            return;
        }
        dead = std::move(*it);
        clientCbs_.erase(it);
    }
}

bool JsEngine::postCommandReply(
    JsClientCallback* cb,
    std::string       argsJson,
    JsReply*          reply
) {
    if (!cb || !reply || cb->dead.load(std::memory_order_acquire)
        || cb->fnToken.load(std::memory_order_acquire) == 0) {
        return false;
    }
    return post([this, cb, argsJson = std::move(argsJson), reply]() mutable {
        runClientCallbackOnJsThread(cb, std::move(argsJson), reply, "command callback");
    });
}

void JsEngine::postCallback(JsClientCallback* cb, const std::string& argsJson) {
    if (!cb || cb->dead.load(std::memory_order_acquire)) {
        return;
    }
    post([this, cb, argsJson]() {
        runClientCallbackOnJsThread(cb, argsJson, nullptr, "client callback");
    });
}

JsEngine::ClientCallbackOutcome JsEngine::invokeClientCallbackOnJsThread(
    const std::string& instanceKey,
    int64_t            token,
    bool               retired,
    const std::string& label,
    const std::string& argsJson,
    const char*        argsTag,
    JSContext**        outCtx,
    JSValue*           outRet
) noexcept {
    if (!outCtx || !outRet) {
        return ClientCallbackOutcome::Retired;
    }
    *outCtx = nullptr;
    *outRet = JS_UNDEFINED;
    if (retired || token == 0 || stopping()) {
        return ClientCallbackOutcome::Retired;
    }
    auto pctx = findPlugin(instanceKey);
    if (!pctx || pctx->deleted || !pctx->ctx) {
        return ClientCallbackOutcome::Gone;
    }
    auto fit = pctx->clientCallbacks.find(token);
    if (fit == pctx->clientCallbacks.end()) {
        return ClientCallbackOutcome::Gone;
    }
    JSContext*      ctx = pctx->ctx;
    JsInflightGuard guard(pctx.get());

    JSValue arg = jsonTextToValue(ctx, argsJson, argsTag);
    JSValue ret = JS_Call(ctx, fit->second, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx, arg);
    *outCtx = ctx;
    if (JS_IsException(ret)) {
        JSValue exc = JS_GetException(ctx);
        logAt(
            3,
            fmt::format(
                "interpreter.js: client callback `{}` threw: {}",
                label,
                valueToJsonString(ctx, exc)
            )
                .c_str()
        );
        JS_FreeValue(ctx, exc);
        JS_FreeValue(ctx, ret);
        return ClientCallbackOutcome::Threw;
    }
    *outRet = ret;
    return ClientCallbackOutcome::Ok;
}

void JsEngine::runClientCallbackOnJsThread(
    JsClientCallback*  cb,
    const std::string& argsJson,
    JsReply*           reply,
    std::string_view   failLabel
) noexcept {
    try {
        JSContext* ctx     = nullptr;
        JSValue    ret     = JS_UNDEFINED;
        const auto outcome = invokeClientCallbackOnJsThread(cb, argsJson, &ctx, &ret);
        if (outcome == ClientCallbackOutcome::Ok) {
            if (reply != nullptr) {
                finishJsReply(ctx, reply, ret);
            } else {
                JS_FreeValue(ctx, ret);
            }
            return;
        }
        if (reply == nullptr) {
            return;
        }
        const char* reason = outcome == ClientCallbackOutcome::Threw
                                 ? "threw"
                                 : (outcome == ClientCallbackOutcome::Retired ? "retired" : "gone");
        failReply(reply, fmt::format("{} {}", failLabel, reason));
    } catch (...) {
        if (reply != nullptr) {
            failReply(reply, fmt::format("{} failed", failLabel));
        }
    }
}

int32_t PLUGINXX_CALL JsEngine::commandExecute(
    void*                         ud,
    const PluginxxStringView*     args_json,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    (void)error_out;
    auto* cb = static_cast<JsClientCallback*>(ud);
    if (!cb || !cb->engine) {
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto*               engine = cb->engine;
    if (!engine->host()) {
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto reply = takeReply(notify);
    if (!reply) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    reply->command   = true;
    reply->collapsed = false; ///< 命令动作是 JSON 文本, 不能按折叠文本取值
    try {
        std::string args
            = (args_json && args_json->data)
                  ? std::string(args_json->data, static_cast<size_t>(args_json->size))
                  : std::string{"{}"};
        JsReply* raw = reply.release();
        if (!engine->postCommandReply(cb, std::move(args), raw)) {
            // 引擎已停止 / 回调已注销: 本次命令什么也不做
            failReply(raw, "command callback unavailable");
        }
        return 0;
    } catch (...) {
        failReply(reply.release(), "command callback failed");
        return AGENTXX_RESULT_ERROR_INTERNAL;
    }
}

void PLUGINXX_CALL JsEngine::uiActionFire(const AgentxxUiActionContext* ctx, void* ud) {
    auto* cb = static_cast<JsClientCallback*>(ud);
    if (!cb || !cb->engine || !ctx) {
        return;
    }
    auto*               engine = cb->engine;
    const PluginxxHost* host   = engine->host();
    if (!host) {
        return;
    }
    try {
        const auto* jsonInterface
            = pluginxx::queryInterface<PluginxxJsonInterface>(host, PLUGINXX_INTERFACE_JSON);
        const std::string owner{agentxx::plugin::PluginStringView::str(ctx->owner_id)};
        const std::string action{agentxx::plugin::PluginStringView::str(ctx->action_id)};
        std::string       args{agentxx::plugin::PluginStringView::str(ctx->action_args)};
        if (args.empty()) {
            args = "{}";
        }
        const std::string payload = fmt::format(
            "{{\"ownerId\":{},\"actionId\":{},\"args\":{}}}",
            agentxx::plugin::jsonEscape(host, jsonInterface, owner),
            agentxx::plugin::jsonEscape(host, jsonInterface, action),
            args
        );
        engine->postCallback(cb, payload);
    } catch (...) {
    }
}

void PLUGINXX_CALL JsEngine::timerFire(void* ud) {
    auto* cb = static_cast<JsClientCallback*>(ud);
    if (!cb || !cb->engine) {
        return;
    }
    cb->engine->postCallback(cb, "{}");
}

void PLUGINXX_CALL JsEngine::keybindFire(void* ud) {
    auto* cb = static_cast<JsClientCallback*>(ud);
    if (!cb || !cb->engine) {
        return;
    }
    auto*               engine = cb->engine;
    const PluginxxHost* host   = engine->host();
    if (!host) {
        return;
    }
    try {
        const auto* jsonInterface
            = pluginxx::queryInterface<PluginxxJsonInterface>(host, PLUGINXX_INTERFACE_JSON);
        const std::string payload = fmt::format(
            "{{\"keys\":{}}}",
            agentxx::plugin::jsonEscape(host, jsonInterface, cb->label)
        );
        engine->postCallback(cb, payload);
    } catch (...) {
    }
}
