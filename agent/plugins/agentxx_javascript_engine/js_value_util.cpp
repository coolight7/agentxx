/// JS 值 / 引用辅助实现 (声明见 js_value_util.h)
#include "js_value_util.h"

namespace agentxx_js_detail {


std::string extractException(JSContext* ctx, JSValue exc) {
    (void)exc;
    JSValue     e = JS_GetException(ctx);
    std::string s = valueToJsonString(ctx, e);
    JS_FreeValue(ctx, e);
    return s;
}

/// 界面内容载荷: `{"json": <界面文档>}` (脚本给 `{json, data}` 形态时原样用)
///
/// - 对象 / 数组: 当成界面文档, 外面补一层 `json`
/// - 字符串: 是 JSON 就当文档, 否则当成一段文字 (内容约定允许脚本只给一行字)
/// - 其它形态: 空串 (= 本次没有内容)
std::string contentPayloadText(JSContext* ctx, JSValueConst value) {
    auto wrap = [](const std::string& docText) {
        return std::string{"{\"json\":"} + docText + "}";
    };
    if (JS_IsString(value)) {
        const std::string text = jsToCppString(ctx, value);
        if (text.empty()) {
            return {};
        }
        bool parsedOk = false;
        try {
            (void)utilxx_base::Json::parse(text);
            parsedOk = true;
        } catch (...) {
        }
        if (parsedOk) {
            return wrap(text);
        }
        utilxx_base::Json line = utilxx_base::Json::object();
        line["kind"]           = "Text";
        line["text"]           = text;
        utilxx_base::Json doc  = utilxx_base::Json::object();
        doc["blocks"]          = utilxx_base::Json::array({line});
        return wrap(doc.dump());
    }
    if (JS_IsObject(value) && !JS_IsFunction(ctx, value)) {
        JSValue    jv      = JS_GetPropertyStr(ctx, value, "json");
        const bool hasJson = !JS_IsUndefined(jv) && !JS_IsNull(jv);
        JS_FreeValue(ctx, jv);
        const std::string text = valueToJsonString(ctx, value);
        return hasJson ? text : wrap(text);
    }
    return {};
}


/// 值 → 字符串 (对象 JSON 序列化; 字符串原样; 其他 String() 转换)
std::string valueToJsonString(JSContext* ctx, JSValueConst v) {
    if (JS_IsString(v) || JS_IsUndefined(v) || JS_IsNull(v) || JS_IsBool(v) || JS_IsNumber(v)) {
        const char* s   = JS_ToCString(ctx, v);
        std::string out = s ? s : "";
        JS_FreeCString(ctx, s);
        return out;
    }
    JSValue json = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
    if (JS_IsException(json)) {
        JS_FreeValue(ctx, json);
        const char* s   = JS_ToCString(ctx, v);
        std::string out = s ? s : "";
        JS_FreeCString(ctx, s);
        return out;
    }
    const char* s   = JS_ToCString(ctx, json);
    std::string out = s ? s : "";
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, json);
    return out;
}

std::string jsToCppString(JSContext* ctx, JSValueConst v) {
    const char* s   = JS_ToCString(ctx, v);
    std::string out = s ? s : "";
    JS_FreeCString(ctx, s);
    return out;
}

/// 读对象属性为字符串 (属性不存在 / 非字符串时返回空)
std::string propString(JSContext* ctx, JSValueConst obj, const char* key) {
    JSValue     v = JS_GetPropertyStr(ctx, obj, key);
    std::string out;
    if (JS_IsString(v)) {
        out = jsToCppString(ctx, v);
    }
    JS_FreeValue(ctx, v);
    return out;
}

/// 往本实例订阅表追加一条处理器, 返回下标 token
///
/// - client 侧订阅没有 `agents` 之外的登记表 (句柄在 `clientSubs`), 但回调派发
///   同样经 `doEventFire`, 所以也要在这里存一份处理器
int64_t appendSubEntry(
    JSContext*         ctx,
    JsPluginCtx*       pctx,
    const std::string& topic,
    JSValueConst       handler,
    JSValueConst       on_end
) {
    JSValue  lenVal = JS_GetPropertyStr(ctx, pctx->agents, "length");
    uint32_t len    = 0;
    JS_ToUint32(ctx, &len, lenVal);
    JS_FreeValue(ctx, lenVal);
    JSValue entry = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, entry, "topic", JS_NewStringLen(ctx, topic.data(), topic.size()));
    JS_SetPropertyStr(ctx, entry, "handler", JS_DupValue(ctx, handler));
    if (JS_IsFunction(ctx, on_end)) {
        JS_SetPropertyStr(ctx, entry, "onEnd", JS_DupValue(ctx, on_end));
    }
    JS_SetPropertyStr(ctx, entry, "token", JS_NewInt32(ctx, static_cast<int32_t>(len)));
    JS_SetPropertyUint32(ctx, pctx->agents, len, entry);
    return static_cast<int64_t>(len);
}

/// 读对象属性为 64 位整数 (不存在 / 非数字时返回默认值; 布尔按 1/0)
int64_t propInt64(JSContext* ctx, JSValueConst obj, const char* key, int64_t def) {
    JSValue v   = JS_GetPropertyStr(ctx, obj, key);
    int64_t out = def;
    if (JS_IsNumber(v)) {
        JS_ToInt64(ctx, &out, v);
    } else if (JS_IsBool(v)) {
        out = JS_ToBool(ctx, v) != 0 ? 1 : 0;
    }
    JS_FreeValue(ctx, v);
    return out;
}

/// 读对象属性为布尔 (不存在时返回默认值; 数字非 0 也算真)
bool propBool(JSContext* ctx, JSValueConst obj, const char* key, bool def) {
    JSValue v   = JS_GetPropertyStr(ctx, obj, key);
    bool    out = def;
    if (JS_IsBool(v) || JS_IsNumber(v)) {
        out = JS_ToBool(ctx, v) != 0;
    }
    JS_FreeValue(ctx, v);
    return out;
}

/// 读对象属性为 JSON 文本 (对象/数组序列化, 字符串原样, 其它返回空)
/// - 用于把 JS 对象原样交给主程序的 JSON 参数 (工具策略 / 插件挂载 / 名称列表)
std::string propJson(JSContext* ctx, JSValueConst obj, const char* key) {
    JSValue     v = JS_GetPropertyStr(ctx, obj, key);
    std::string out;
    if (JS_IsString(v)) {
        out = jsToCppString(ctx, v);
    } else if (JS_IsObject(v) && !JS_IsFunction(ctx, v)) {
        out = valueToJsonString(ctx, v);
    }
    JS_FreeValue(ctx, v);
    return out;
}

/// 参数 JSON 文本: 字符串按原样 (已是 JSON 文本), 对象/数组序列化, 缺省 `{}`
std::string argsJsonText(JSContext* ctx, JSValueConst v) {
    if (JS_IsUndefined(v) || JS_IsNull(v)) {
        return "{}";
    }
    std::string text
        = JS_IsString(v) ? jsToCppString(ctx, v) : valueToJsonString(ctx, v);
    return text.empty() ? std::string{"{}"} : text;
}

/// `subscribe(topic, handler, options)` 的 options → 主程序的 options_json
///
/// 只带认识的字段 (`intervalMs` = 通知间隔毫秒; `mode` = `delay` / `drop`),
/// 其它字段忽略; 一个都没给时返回空串, 主程序按"不限频"处理。
/// `onEnd` 不在这里 —— 它决定订阅用哪个表成员 (`subscribe_broadcast_ex`)。
std::string subscribeOptionsJsonOf(JSContext* ctx, JSValueConst opt) {
    if (!JS_IsObject(opt)) {
        return {};
    }
    const int64_t     interval = propInt64(ctx, opt, "intervalMs", 0);
    const std::string mode     = propString(ctx, opt, "mode");
    const bool        modeOk   = mode == "delay" || mode == "drop";
    std::string       out      = "{";
    if (interval > 0) {
        out += fmt::format("\"intervalMs\":{}", interval);
    }
    if (modeOk) {
        if (out.size() > 1) {
            out += ",";
        }
        out += fmt::format("\"mode\":\"{}\"", mode);
    }
    out += "}";
    return out.size() > 2 ? out : std::string{};
}

/// 读 JS 数组里的字符串项 (非数组 / 非字符串项跳过)
std::vector<std::string> jsStringArray(JSContext* ctx, JSValueConst arr) {
    std::vector<std::string> out;
    if (!JS_IsArray(arr)) {
        return out;
    }
    JSValue lenVal = JS_GetPropertyStr(ctx, arr, "length");
    uint32_t len   = 0;
    JS_ToUint32(ctx, &len, lenVal);
    JS_FreeValue(ctx, lenVal);
    for (uint32_t i = 0; i < len; ++i) {
        JSValue item = JS_GetPropertyUint32(ctx, arr, i);
        if (JS_IsString(item)) {
            out.push_back(jsToCppString(ctx, item));
        }
        JS_FreeValue(ctx, item);
    }
    return out;
}

/// 权限作用域参数 → `AGENTXX_PLUGIN_PERMISSION_SCOPE_*`
/// - 接受 `"read"` / `"write"` 或数字; 其它按读处理
int32_t permissionScopeOf(JSContext* ctx, JSValueConst v) {
    if (JS_IsString(v)) {
        const std::string text = jsToCppString(ctx, v);
        if (text == "write") {
            return AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE;
        }
        return AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
    }
    int32_t num = 0;
    if (JS_IsNumber(v) && JS_ToInt32(ctx, &num, v) == 0
        && num == AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE) {
        return AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE;
    }
    return AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
}

/// 能力登记的 `impls` 取值 ("one" | "many", 缺省 many)
int32_t capabilityImplsOf(JSContext* ctx, JSValueConst opt) {
    return propString(ctx, opt, "impls") == "one" ? PLUGINXX_CAPABILITY_IMPLEMENTATIONS_ONE
                                                   : PLUGINXX_CAPABILITY_IMPLEMENTATIONS_MANY;
}

/// 能力登记的 `merge` 取值 ("none" | "first" | "veto", 缺省 first)
int32_t capabilityMergeOf(JSContext* ctx, JSValueConst opt) {
    const std::string text = propString(ctx, opt, "merge");
    if (text == "none") {
        return PLUGINXX_CAPABILITY_MERGE_NONE;
    }
    if (text == "veto") {
        return PLUGINXX_CAPABILITY_MERGE_VETO;
    }
    return PLUGINXX_CAPABILITY_MERGE_FIRST;
}

/// 能力登记的 `phases` 取值 (数组: impl / before / after, 缺省只开 impl)
uint32_t capabilityPhasesOf(JSContext* ctx, JSValueConst opt) {
    JSValue phasesVal = JS_GetPropertyStr(ctx, opt, "phases");
    uint32_t mask     = 0;
    for (const auto& name : jsStringArray(ctx, phasesVal)) {
        if (name == "impl") {
            mask |= PLUGINXX_CAPABILITY_PHASE_MASK_IMPLEMENTATION;
        } else if (name == "before") {
            mask |= PLUGINXX_CAPABILITY_PHASE_MASK_BEFORE;
        } else if (name == "after") {
            mask |= PLUGINXX_CAPABILITY_PHASE_MASK_AFTER;
        }
    }
    JS_FreeValue(ctx, phasesVal);
    return mask == 0 ? PLUGINXX_CAPABILITY_PHASE_MASK_IMPLEMENTATION : mask;
}

/// 生成上下文：把广播 id 作键的上下文换成脚本写的名字，`args` / `values` / `data` 原样保留
///
/// 主程序只知道广播 id，框架的 `deps_json` 只收 id；脚本用 `{"名字": "广播 id"}`
/// 写 `broadcasts`，所以这里按名字表换一次键。
std::string mapContentCtxJson(
    const std::string& broadcastsJson,
    const std::string& ctxJson
) {
    if (broadcastsJson.empty() || ctxJson.empty()) {
        return ctxJson;
    }
    try {
        const auto table = utilxx_base::Json::parse(broadcastsJson);
        if (!table.is_object()) {
            return ctxJson;
        }
        const auto raw = utilxx_base::Json::parse(ctxJson);
        if (!raw.is_object()) {
            return ctxJson;
        }
        utilxx_base::Json out = utilxx_base::Json::object();
        for (const auto& [name, id] : table.items()) {
            (void)name;
            if (id.is_string()) {
                const auto it = raw.find(id.get<std::string>());
                out[name]     = it != raw.end() ? *it : utilxx_base::Json{};
            }
        }
        // 作用域三段原样带过去，文档与生成函数用的是同一份
        for (const char* key : {"args", "values", "data"}) {
            if (const auto it = raw.find(key); it != raw.end()) {
                out[key] = *it;
            }
        }
        return out.dump();
    } catch (...) {
        return ctxJson;
    }
}

/// JSON 文本 → JS 值 (不是合法 JSON 时按字符串返回; 空文本返回 null)
JSValue jsonTextToValue(JSContext* ctx, const std::string& text, const char* tag) {
    if (text.empty()) {
        return JS_NULL;
    }
    JSValue out = JS_ParseJSON(ctx, text.c_str(), text.size(), tag);
    if (JS_IsException(out)) {
        JS_FreeValue(ctx, out);
        out = JS_NewStringLen(ctx, text.data(), text.size());
    }
    return out;
}

/// 失败结果对象 `{ok:false, error, message}` (网络与后台任务共用同一种形状)
JSValue netErrorObject(
    JSContext*         ctx,
    const std::string& error,
    const std::string& message
) {
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "ok", JS_FALSE);
    JS_SetPropertyStr(ctx, obj, "error", JS_NewStringLen(ctx, error.data(), error.size()));
    if (!message.empty()) {
        JS_SetPropertyStr(
            ctx,
            obj,
            "message",
            JS_NewStringLen(ctx, message.data(), message.size())
        );
    }
    return obj;
}

/// 网络结果 JSON → JS 值
/// - 结果 JSON 一律是对象 (`{ok:...}`); 解析不出来时按失败兜底
JSValue netResultValue(JSContext* ctx, const std::string& json) {
    if (json.empty()) {
        JSValue obj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, obj, "ok", JS_TRUE);
        return obj;
    }
    JSValue out = JS_ParseJSON(ctx, json.c_str(), json.size(), "<net>");
    if (!JS_IsException(out) && JS_IsObject(out)) {
        return out;
    }
    JS_FreeValue(ctx, out);
    return netErrorObject(ctx, "invalid_result", json);
}

/// 网络表入口的结果码 + 结果 JSON → JS 值
/// - 入口失败与业务失败同一种形状: 调用方只看 `ok`
JSValue netOutcomeToValue(JSContext* ctx, int32_t code, const std::string& json) {
    if (code == PLUGINXX_RESULT_OK) {
        return netResultValue(ctx, json);
    }
    const char* name = pluginxx::result::nameOf(code);
    return netErrorObject(ctx, name ? name : "unknown", json);
}

/// 后台任务事件阶段 → JS 侧名字
const char* asyncWorkPhaseName(int32_t phase) {
    switch (phase) {
        case AGENTXX_PLUGIN_ASYNC_WORK_EVENT_QUEUED:
            return "queued";
        case AGENTXX_PLUGIN_ASYNC_WORK_EVENT_STARTED:
            return "started";
        case AGENTXX_PLUGIN_ASYNC_WORK_EVENT_FINISHED:
            return "finished";
        case AGENTXX_PLUGIN_ASYNC_WORK_EVENT_CANCELED:
            return "canceled";
        default:
            return "unknown";
    }
}

/// 会话通道事件类型 → JS 侧名字
const char* channelEventName(int32_t kind) {
    switch (kind) {
        case AGENTXX_PLUGIN_CHANNEL_EVENT_READY:
            return "ready";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_START:
            return "turn_start";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_DELTA_TEXT:
            return "delta_text";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_DELTA_THINKING:
            return "delta_thinking";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_TOOL_START:
            return "tool_start";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_TOOL_END:
            return "tool_end";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_GENERATION_STATUS:
            return "gen_status";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END:
            return "turn_end";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_CONTEXT_STATISTICS:
            return "context_stats";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_INPUT_ACK:
            return "input_ack";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_QUEUE_STATE:
            return "queue_state";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_INTERRUPT:
            return "interrupt";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_INTERRUPT_EXPIRED:
            return "interrupt_expired";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_TIP:
            return "tip";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_ERROR:
            return "error";
        case AGENTXX_PLUGIN_CHANNEL_EVENT_CLOSED:
            return "closed";
        default:
            return "unknown";
    }
}

/// 工具 execute 的正常返回 -> 结果正文 / 元数据 / 终态
///
/// 三种写法都支持:
/// - 普通值 / 字符串: 状态 `ok`, 正文按 [valueToJsonString] 转换 (与旧行为一致);
/// - 对象且带 `status` 字符串字段: 按工具结果处理 —— `text` 字段作正文
///   (缺省用整份 JSON), `status` 取 `ok`/`failed`/`interrupted`/`canceled`
///   (未知取值按 `ok`; 插件面没有中断态, `interrupted` 记失败);
/// - 对象带 `attachments` 数组: 附件作为第二段元数据上报 (正文不动),
///   因此脚本要同时给 `text` 说明读到了什么, 附件才不会在正文里重复出现
///
/// - `args`:
///     - [ctx] JS 上下文
///     - [v]   execute 的返回值
///     - [req] 写入 result / payload / status
void applyValueOutcome(JSContext* ctx, JSValueConst v, ToolExecReq& req) {
    if (JS_IsObject(v)) {
        applyAttachmentsPayload(ctx, v, req);
        JSValue statusVal = JS_GetPropertyStr(ctx, v, "status");
        if (JS_IsString(statusVal)) {
            const auto status  = jsToCppString(ctx, statusVal);
            JS_FreeValue(ctx, statusVal);
            JSValue textVal = JS_GetPropertyStr(ctx, v, "text");
            if (JS_IsString(textVal)) {
                req.result = jsToCppString(ctx, textVal);
            } else {
                // `text` 不是字符串 (可能是数字/对象): 走统一转换
                req.result = valueToJsonString(ctx, textVal);
            }
            JS_FreeValue(ctx, textVal);
            if (status == "failed" || status == "interrupted") {
                req.status = PLUGINXX_OPERATOR_FAILED;
            } else if (status == "canceled") {
                req.status = PLUGINXX_OPERATOR_CANCELED;
            } else {
                req.status = PLUGINXX_OPERATOR_OK;
            }
            return;
        }
        JS_FreeValue(ctx, statusVal);
    }
    req.result = valueToJsonString(ctx, v);
    req.status = PLUGINXX_OPERATOR_OK;
}

/// 把返回值上的 `attachments` 数组转成元数据 JSON (`{"attachments":[…]}`)
/// - 只认数组; 缺失/不是数组/序列化失败都当作没有元数据 (清空)
/// - `args`:
///     - [ctx] JS 上下文
///     - [v]   execute 的返回值 (非对象直接忽略)
///     - [req] 写入 payload
void applyAttachmentsPayload(JSContext* ctx, JSValueConst v, ToolExecReq& req) {
    req.payload.clear();
    if (!JS_IsObject(v)) {
        return;
    }
    JSValue atts = JS_GetPropertyStr(ctx, v, "attachments");
    if (!JS_IsArray(atts)) {
        JS_FreeValue(ctx, atts);
        return;
    }
    JSValue json = JS_JSONStringify(ctx, atts, JS_UNDEFINED, JS_UNDEFINED);
    JS_FreeValue(ctx, atts);
    if (!JS_IsString(json)) {
        JS_FreeValue(ctx, json);
        return;
    }
    // 元数据形态与 `ToolResult::metadataPayloadJson` 一致: {"attachments":[…]}
    req.payload = "{\"attachments\":" + jsToCppString(ctx, json) + "}";
    JS_FreeValue(ctx, json);
}

} // namespace agentxx_js_detail
