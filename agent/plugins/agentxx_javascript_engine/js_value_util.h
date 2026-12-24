#pragma once

/// JS 值 / 引用辅助 (从 JsEngine 拆出的静态 helper)
///
/// - 这些函数不读写引擎成员: JS 值与 C++ 值的转换、属性读取、结果值与参数校验;
///   需要实例/引擎时参数传入 pctx 或 ToolExecReq。
/// - 声明在本头文件, 实现见 js_value_util.cpp。
#include "js_engine_shared.h"

namespace agentxx_js_detail {

std::string extractException(JSContext* ctx, JSValue exc);
std::string contentPayloadText(JSContext* ctx, JSValueConst value);
std::string valueToJsonString(JSContext* ctx, JSValueConst v);
std::string jsToCppString(JSContext* ctx, JSValueConst v);
std::string propString(JSContext* ctx, JSValueConst obj, const char* key);
int64_t appendSubEntry(
    JSContext*         ctx,
    JsPluginCtx*       pctx,
    const std::string& topic,
    JSValueConst       handler,
    JSValueConst       on_end
);
int64_t propInt64(JSContext* ctx, JSValueConst obj, const char* key, int64_t def);
bool propBool(JSContext* ctx, JSValueConst obj, const char* key, bool def);
std::string propJson(JSContext* ctx, JSValueConst obj, const char* key);
std::string argsJsonText(JSContext* ctx, JSValueConst v);
std::string subscribeOptionsJsonOf(JSContext* ctx, JSValueConst opt);
std::vector<std::string> jsStringArray(JSContext* ctx, JSValueConst arr);
int32_t permissionScopeOf(JSContext* ctx, JSValueConst v);
int32_t capabilityImplsOf(JSContext* ctx, JSValueConst opt);
int32_t capabilityMergeOf(JSContext* ctx, JSValueConst opt);
uint32_t capabilityPhasesOf(JSContext* ctx, JSValueConst opt);
std::string mapContentCtxJson(
    const std::string& broadcastsJson,
    const std::string& ctxJson
);
JSValue jsonTextToValue(JSContext* ctx, const std::string& text, const char* tag);
JSValue netErrorObject(
    JSContext*         ctx,
    const std::string& error,
    const std::string& message
);
JSValue netResultValue(JSContext* ctx, const std::string& json);
JSValue netOutcomeToValue(JSContext* ctx, int32_t code, const std::string& json);
const char* asyncWorkPhaseName(int32_t phase);
const char* channelEventName(int32_t kind);
void applyValueOutcome(JSContext* ctx, JSValueConst v, ToolExecReq& req);
void applyAttachmentsPayload(JSContext* ctx, JSValueConst v, ToolExecReq& req);

} // namespace agentxx_js_detail
