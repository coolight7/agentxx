#pragma once

/// 桥调用辅助: 表调用 → Promise 模板、上下文取值与 client 回调释放
#include "js_engine.h"

namespace agentxx_js_detail {

inline JsPluginCtx* pluginCtxOf(JSContext* ctx) {
    return static_cast<JsPluginCtx*>(JS_GetContextOpaque(ctx));
}

/// 抛 JS 异常 (字符串消息)
inline JSValue throwJsError(JSContext* ctx, const std::string& msg) {
    return JS_Throw(ctx, JS_NewString(ctx, msg.c_str()));
}

/// 表调用 → Promise (脚本侧统一形态)
///
/// - 提交后立即返回 Promise; 完成回调在插件执行线程, 结果复制后由 JS 线程结算;
/// - **永不 reject**: 未受理 / 执行期失败 / 取消也 resolve, 值由 `transform` 决定
///   (通常 `null` / `false` / 空串), 这样忘记 await 也不会产生未处理的拒绝;
/// - 参数错误仍由调用方同步 `JS_ThrowTypeError` (那是脚本写错了, 不是调用失败)。
///
/// - `args`:
///     - [engine] 结算任务投递到它的 JS 线程
///     - [transform] 在 JS 线程把结果变成 resolve 值
///     - [start] 提交调用: 返回主程序给的 op 句柄 (空 = 未受理)
/// - `start` 在本调用内同步执行：它捕获的字符串视图只需活到接口调用返回
///   (接口调用当场复制输入字符串)
template<typename StartFn, typename Transform>
static JSValue tableOpPromise(
    JSContext*          ctx,
    const PluginxxHost* host,
    JsEngine*           engine,
    StartFn&&           start,
    Transform&&         transform
) {
    auto bridge      = std::make_shared<JsTableBridge>();
    bridge->engine   = engine;
    bridge->ctx      = ctx;
    bridge->transform = std::forward<Transform>(transform);
    if (auto* pctx = pluginCtxOf(ctx)) {
        bridge->owner = pctx->self.lock();
    }
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }
    bridge->resolve = resolving[0];
    bridge->reject  = resolving[1];
    engine->addTableBridge(bridge);
    auto* token = new JsBridgeToken{engine, bridge->id};
    PluginxxString err{nullptr, 0};
    auto*          handle = start(&JsEngine::onTableOpDone, token, &err);
    if (handle == nullptr) {
        // 未受理: 没有完成回调, 当场按失败结算 (仍在 JS 线程, resolve 是同步的)
        delete token;
        engine->removeTableBridge(bridge->id);
        bridge->settled.store(true, std::memory_order_release);
        JsTableResult r;
        if (err.data != nullptr) {
            r.startError.assign(err.data, static_cast<size_t>(err.size));
            agentxx::plugin::PluginString::free(host, &err);
        }
        if (r.startError.empty()) {
            r.startError = "plugin table call was not accepted";
        }
        engine->settleTableOp(bridge.get(), std::move(r));
        engine->retireTableBridge(bridge); ///< 实引用留到安全点
    }
    return promise;
}

/// 表调用 → Promise<string> (失败 / 未受理 / 空结果都给空串)
template<typename StartFn>
static JSValue tableTextPromise(
    JSContext*          ctx,
    const PluginxxHost* host,
    JsEngine*           engine,
    StartFn&&           start
) {
    return tableOpPromise(
        ctx,
        host,
        engine,
        std::forward<StartFn>(start),
        [](JSContext* c, const JsTableResult& r) -> JSValue {
            if (!r.ok()) {
                return JS_NewString(c, "");
            }
            return JS_NewStringLen(c, r.payload.data(), r.payload.size());
        }
    );
}

/// 表调用 → Promise<bool> (只看成败)
template<typename StartFn>
static JSValue tableOkPromise(
    JSContext*          ctx,
    const PluginxxHost* host,
    JsEngine*           engine,
    StartFn&&           start
) {
    return tableOpPromise(
        ctx,
        host,
        engine,
        std::forward<StartFn>(start),
        [](JSContext*, const JsTableResult& r) -> JSValue { return r.ok() ? JS_TRUE : JS_FALSE; }
    );
}

/// 表调用 → Promise<解析后的 JSON | null> (空结果 / 非法 JSON 都给 null)
template<typename StartFn>
static JSValue tableJsonPromise(
    JSContext*          ctx,
    const PluginxxHost* host,
    JsEngine*           engine,
    const char*         tag,
    StartFn&&           start
) {
    return tableOpPromise(
        ctx,
        host,
        engine,
        std::forward<StartFn>(start),
        [tag](JSContext* c, const JsTableResult& r) -> JSValue {
            if (!r.ok() || r.payload.empty()) {
                return JS_NULL;
            }
            JSValue out = JS_ParseJSON(c, r.payload.data(), r.payload.size(), tag);
            if (JS_IsException(out)) {
                JS_FreeValue(c, out);
                return JS_NULL;
            }
            return out;
        }
    );
}

/// 提交一次表调用并丢掉结果 (撤销 / 回滚 / 注销类: 结论不影响脚本)
///
/// `done` 是完成通知 (任意线程调用一次, 含未受理的情况); 不给时只释放记录。
/// `start` 在本调用内同步执行 (同 [tableOpPromise])。
template<typename StartFn, typename DoneFn>
static void submitTableOpNoWait(const PluginxxHost* host, StartFn&& start, DoneFn&& done) {
    struct HostRef {
        const PluginxxHost* host = nullptr;
    };
    try {
        pluginxx::tableOpCallback(
            HostRef{host},
            std::forward<StartFn>(start),
            std::forward<DoneFn>(done)
        );
    } catch (...) {
    }
}

template<typename StartFn>
static void submitTableOpNoWait(const PluginxxHost* host, StartFn&& start) {
    submitTableOpNoWait(
        host,
        std::forward<StartFn>(start),
        [](const pluginxx::detail::TableOpResult&) {}
    );
}

} // namespace agentxx_js_detail

template<typename StartFn>
void JsEngine::releaseClientCallbackAfterCall(
    JsEngine*           engine,
    const PluginxxHost* host,
    JsClientCallback*   cb,
    StartFn&&           start
) {
    if (engine == nullptr || cb == nullptr) {
        return;
    }
    submitTableOpNoWait(
        host,
        std::forward<StartFn>(start),
        [engine, cb](const pluginxx::detail::TableOpResult& r) {
            if (r.accepted()) {
                engine->releaseClientCallback(cb);
            }
        }
    );
}
