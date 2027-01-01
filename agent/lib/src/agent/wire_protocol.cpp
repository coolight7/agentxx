#include "agentxx/agent/io/wire_protocol.h"
#include "utilxx_base/json.h"
#include "utilxx_base/json_view.h"
#include <unordered_map>

namespace agentxx {
namespace agent {
namespace io {

namespace {

/// 读字符串数组字段 (缺失/非数组 → 空)
std::vector<WireAgentInfo> agentsFromJsonArray(const utilxx_base::Json& j, std::string_view key) {
    std::vector<WireAgentInfo> out;
    if (j.contains(key) && j[key].is_array()) {
        for (const auto& item : j[key]) {
            out.push_back(wireAgentInfoFromJson(item));
        }
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// 连接级消息
// ---------------------------------------------------------------------------

utilxx_base::Json toJson(const WireHello& msg) {
    utilxx_base::Json j = {
        {"type",              MsgType::Hello},
        {"protocolVersion",   msg.protocolVersion},
    };
    if (!msg.token.empty()) {
        j["token"] = msg.token;
    }
    if (!msg.capabilities.empty()) {
        j["capabilities"] = msg.capabilities;
    }
    return j;
}

WireHello helloFromJson(const utilxx_base::Json& j) {
    WireHello hello;
    hello.token = j.value("token", std::string{});
    // 协议版本: 缺字段 → 0 (低于最低版本, 服务端会明确拒绝)
    hello.protocolVersion = static_cast<int>(j.value("protocolVersion", int64_t{0}));
    hello.capabilities    = utilxx_base::jsonGetStringArray(j, "capabilities");
    return hello;
}

utilxx_base::Json toJson(const WireHelloAck& msg) {
    utilxx_base::Json j = {
        {"type",            MsgType::HelloAck},
        {"ok",              msg.ok            },
        {"protocolVersion", msg.protocolVersion},
        {"capabilities",    msg.capabilities  },
    };
    if (!msg.ok && !msg.error.empty()) {
        j["error"] = msg.error;
    }
    if (!msg.deviceId.empty()) {
        j["deviceId"] = msg.deviceId;
    }
    if (!msg.plugins.empty()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& p : msg.plugins) {
            arr.push_back(wirePluginInfoToJson(p));
        }
        j["plugins"] = std::move(arr);
    }
    if (!msg.agents.empty()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& a : msg.agents) {
            arr.push_back(wireAgentInfoToJson(a));
        }
        j["agents"] = std::move(arr);
    }
    return j;
}

WireHelloAck helloAckFromJson(const utilxx_base::Json& j) {
    WireHelloAck ack;
    ack.ok     = j.value("ok", false);
    ack.error  = j.value("error", std::string{});
    ack.deviceId = j.value("deviceId", std::string{});
    ack.protocolVersion = static_cast<int>(j.value("protocolVersion", int64_t{0}));
    ack.capabilities    = utilxx_base::jsonGetStringArray(j, "capabilities");
    if (j.contains("plugins") && j["plugins"].is_array()) {
        for (const auto& p : j["plugins"]) {
            ack.plugins.push_back(wirePluginInfoFromJson(p));
        }
    }
    ack.agents = agentsFromJsonArray(j, "agents");
    return ack;
}

utilxx_base::Json toJson(const WireReply& msg) {
    utilxx_base::Json j = {
        {"type",  MsgType::Reply},
        {"requestId", msg.requestId     },
        {"ok",    msg.ok        },
    };
    if (!msg.ok) {
        j["reason"] = msg.reason.empty() ? std::string{WireReplyReason::Internal} : msg.reason;
        if (!msg.error.empty()) {
            j["error"] = msg.error;
        }
    }
    if (!msg.data.is_null()) {
        j["data"] = msg.data;
    }
    return j;
}

WireReply replyFromJson(const utilxx_base::Json& j) {
    WireReply reply;
    reply.requestId  = readReqId(j);
    reply.ok     = j.value("ok", false);
    reply.reason = j.value("reason", std::string{});
    reply.error  = j.value("error", std::string{});
    if (j.contains("data") && !j["data"].is_null()) {
        reply.data = j["data"];
    }
    return reply;
}

utilxx_base::Json toJson(const WireError& msg) {
    return utilxx_base::Json{
        {"type",    MsgType::ErrorMsg},
        {"code",    msg.code         },
        {"message", msg.message      },
    };
}

WireError errorFromJson(const utilxx_base::Json& j) {
    WireError err;
    err.code    = j.value("code", std::string{});
    err.message = j.value("message", std::string{});
    return err;
}

utilxx_base::Json toJson(const WireLog& msg) {
    return utilxx_base::Json{
        {"type",    MsgType::LogMsg},
        {"level",   msg.level      },
        {"message", msg.message    },
    };
}

WireLog logFromJson(const utilxx_base::Json& j) {
    WireLog log;
    log.level   = j.value("level", 0);
    log.message = j.value("message", std::string{});
    return log;
}

utilxx_base::Json toJson(const WireBroadcastWatch& msg) {
    utilxx_base::Json j = {{"type", MsgType::BroadcastWatch}};
    if (!msg.watch.empty()) {
        j["watch"] = msg.watch;
    }
    if (!msg.unwatch.empty()) {
        j["unwatch"] = msg.unwatch;
    }
    return withReqId(std::move(j), msg);
}

WireBroadcastWatch broadcastWatchFromJson(const utilxx_base::Json& j) {
    WireBroadcastWatch w;
    w.watch   = utilxx_base::jsonGetStringArray(j, "watch");
    w.unwatch = utilxx_base::jsonGetStringArray(j, "unwatch");
    return w;
}

utilxx_base::Json toJson(const WireBroadcastValue& msg) {
    return utilxx_base::Json{
        {"type",  MsgType::BroadcastValue},
        {"topic", msg.topic              },
        {"data",  msg.data               },
    };
}

WireBroadcastValue broadcastValueFromJson(const utilxx_base::Json& j) {
    WireBroadcastValue v;
    v.topic = j.value("topic", std::string{});
    v.data  = j.value("data", std::string{});
    return v;
}

utilxx_base::Json toJson(const WireAgentList& msg) {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& a : msg.agents) {
        arr.push_back(wireAgentInfoToJson(a));
    }
    return utilxx_base::Json{{"type", MsgType::AgentList}, {"agents", std::move(arr)}};
}

WireAgentList agentListFromJson(const utilxx_base::Json& j) {
    WireAgentList list;
    list.agents = agentsFromJsonArray(j, "agents");
    return list;
}

// ---------------------------------------------------------------------------
// 关注
// ---------------------------------------------------------------------------

utilxx_base::Json toJson(const WireSessionFocus& msg) {
    utilxx_base::Json j = {{"type", MsgType::SessionFocus}};
    putAddr(j, msg.agentId, msg.sessionId);
    if (msg.lastSeq > 0) {
        j["lastSeq"] = msg.lastSeq;
    }
    if (msg.afterViewSeq > 0) {
        j["afterViewSeq"] = msg.afterViewSeq;
    }
    if (msg.historyTail >= 0) {
        j["historyTail"] = msg.historyTail;
    }
    if (!msg.language.empty()) {
        j["language"] = msg.language;
    }
    return withReqId(std::move(j), msg);
}

WireSessionFocus sessionFocusFromJson(const utilxx_base::Json& j) {
    WireSessionFocus f;
    f.agentId      = readAgentId(j);
    f.sessionId    = readSessionId(j);
    f.lastSeq      = j.value("lastSeq", uint64_t{0});
    f.afterViewSeq = j.value("afterViewSeq", uint64_t{0});
    f.historyTail  = static_cast<int32_t>(j.value("historyTail", int64_t{-1}));
    f.language     = j.value("language", std::string{});
    return f;
}

utilxx_base::Json toJson(const WireSessionUnfocus& msg) {
    utilxx_base::Json j = {{"type", MsgType::SessionUnfocus}};
    putAddr(j, msg.agentId, msg.sessionId);
    return withReqId(std::move(j), msg);
}

WireSessionUnfocus sessionUnfocusFromJson(const utilxx_base::Json& j) {
    WireSessionUnfocus f;
    f.agentId   = readAgentId(j);
    f.sessionId = readSessionId(j);
    return f;
}

// ---------------------------------------------------------------------------
// agent 级
// ---------------------------------------------------------------------------

utilxx_base::Json toJson(const WireListSessions& msg) {
    utilxx_base::Json j = {{"type", MsgType::ListSessions}};
    putAddr(j, msg.agentId, {});
    if (msg.beforeMs > 0) {
        j["beforeMs"] = msg.beforeMs;
    }
    if (!msg.beforeId.empty()) {
        j["beforeId"] = msg.beforeId;
    }
    if (msg.limit != 0) {
        j["limit"] = msg.limit;
    }
    if (!msg.keyword.empty()) {
        j["keyword"] = msg.keyword;
    }
    if (!msg.kinds.empty()) {
        j["kinds"] = msg.kinds;
    }
    return withReqId(std::move(j), msg);
}

WireListSessions listSessionsFromJson(const utilxx_base::Json& j) {
    WireListSessions req;
    req.agentId  = readAgentId(j);
    req.beforeMs = j.value("beforeMs", int64_t{0});
    req.beforeId = j.value("beforeId", std::string{});
    req.limit    = static_cast<uint32_t>(j.value("limit", uint64_t{0}));
    req.keyword  = j.value("keyword", std::string{});
    if (j.contains("kinds") && j["kinds"].is_array()) {
        for (const auto& item : j["kinds"]) {
            if (item.is_string()) {
                req.kinds.push_back(item.get<std::string>());
            }
        }
    }
    return req;
}

utilxx_base::Json toJson(const WireRenameSession& msg) {
    utilxx_base::Json j = {{"type", MsgType::RenameSession}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["title"] = msg.title;
    return withReqId(std::move(j), msg);
}

WireRenameSession renameSessionFromJson(const utilxx_base::Json& j) {
    WireRenameSession req;
    req.agentId   = readAgentId(j);
    req.sessionId = readSessionId(j);
    req.title     = j.value("title", std::string{});
    return req;
}

utilxx_base::Json toJson(const WireModelAdd& msg) {
    utilxx_base::Json j = {{"type", MsgType::ModelAdd}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["name"] = msg.name;
    if (!msg.modelType.empty()) {
        j["modelType"] = msg.modelType;
    }
    if (!msg.baseUrl.empty()) {
        j["baseUrl"] = msg.baseUrl;
    }
    if (!msg.apiPath.empty()) {
        j["apiPath"] = msg.apiPath;
    }
    if (!msg.apiKey.empty()) {
        j["apiKey"] = msg.apiKey;
    }
    if (!msg.modelName.empty()) {
        j["modelName"] = msg.modelName;
    }
    if (msg.modelContextMaxToken != 0) {
        j["modelContextMaxToken"] = msg.modelContextMaxToken;
    }
    j["maxConcurrentConnections"] = msg.maxConcurrentConnections;
    j["connectTimeoutSeconds"]    = msg.connectTimeoutSeconds;
    j["readChunkTimeoutSeconds"]  = msg.readChunkTimeoutSeconds;
    if (msg.sslVerify >= 0) {
        j["sslVerify"] = msg.sslVerify;
    }
    j["sendThinking"]            = msg.sendThinking;
    j["requestReasoningSummary"] = msg.requestReasoningSummary;
    j["imageInput"]              = msg.imageInput;
    j["audioInput"]              = msg.audioInput;
    j["videoInput"]              = msg.videoInput;
    if (msg.extraApiConfig.is_object() && !msg.extraApiConfig.empty()) {
        j["extraApiConfig"] = msg.extraApiConfig;
    }
    if (msg.extraHeaders.is_object() && !msg.extraHeaders.empty()) {
        j["extraHeaders"] = msg.extraHeaders;
    }
    return withReqId(std::move(j), msg);
}

WireModelAdd modelAddFromJson(const utilxx_base::Json& j) {
    WireModelAdd m;
    m.agentId   = readAgentId(j);
    m.sessionId = readSessionId(j);
    m.name      = j.value("name", std::string{});
    m.modelType = j.value("modelType", std::string{});
    m.baseUrl   = j.value("baseUrl", std::string{});
    m.apiPath   = j.value("apiPath", std::string{});
    m.apiKey    = j.value("apiKey", std::string{});
    m.modelName = j.value("modelName", std::string{});
    m.modelContextMaxToken
        = static_cast<uint64_t>(j.value("modelContextMaxToken", uint64_t{0}));
    m.maxConcurrentConnections
        = static_cast<uint64_t>(j.value("maxConcurrentConnections", uint64_t{5}));
    m.connectTimeoutSeconds
        = static_cast<int32_t>(j.value("connectTimeoutSeconds", int64_t{16}));
    m.readChunkTimeoutSeconds
        = static_cast<int32_t>(j.value("readChunkTimeoutSeconds", int64_t{60}));
    m.sslVerify = static_cast<int8_t>(j.value("sslVerify", int64_t{-1}));
    m.sendThinking            = j.value("sendThinking", false);
    m.requestReasoningSummary = j.value("requestReasoningSummary", true);
    m.imageInput              = j.value("imageInput", false);
    m.audioInput              = j.value("audioInput", false);
    m.videoInput              = j.value("videoInput", false);
    if (j.contains("extraApiConfig") && j["extraApiConfig"].is_object()) {
        m.extraApiConfig = j["extraApiConfig"];
    }
    if (j.contains("extraHeaders") && j["extraHeaders"].is_object()) {
        m.extraHeaders = j["extraHeaders"];
    }
    return m;
}

utilxx_base::Json toJson(const WireModelRemove& msg) {
    utilxx_base::Json j = {{"type", MsgType::ModelRemove}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["name"] = msg.name;
    return withReqId(std::move(j), msg);
}

WireModelRemove modelRemoveFromJson(const utilxx_base::Json& j) {
    WireModelRemove m;
    m.agentId   = readAgentId(j);
    m.sessionId = readSessionId(j);
    m.name      = j.value("name", std::string{});
    return m;
}

utilxx_base::Json toJson(const WireSetAccessPolicy& msg) {
    utilxx_base::Json j = {{"type", MsgType::PermissionSet}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["accessPolicy"] = msg.accessPolicy;
    return withReqId(std::move(j), msg);
}

WireSetAccessPolicy accessPolicySetFromJson(const utilxx_base::Json& j) {
    WireSetAccessPolicy p;
    p.agentId      = readAgentId(j);
    p.sessionId    = readSessionId(j);
    p.accessPolicy = j.value("accessPolicy", std::string{"ask"});
    return p;
}

utilxx_base::Json toJson(const WireHostToolRegister& msg) {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& t : msg.tools) {
        arr.push_back(hostToolInfoToJson(t));
    }
    utilxx_base::Json j = {{"type", MsgType::HostToolRegister}};
    putAddr(j, msg.agentId, {});
    j["tools"] = std::move(arr);
    return withReqId(std::move(j), msg);
}

WireHostToolRegister hostToolRegisterFromJson(const utilxx_base::Json& j) {
    WireHostToolRegister req;
    req.agentId = readAgentId(j);
    if (j.contains("tools") && j["tools"].is_array()) {
        for (const auto& t : j["tools"]) {
            req.tools.push_back(hostToolInfoFromJson(t));
        }
    }
    return req;
}

utilxx_base::Json toJson(const WireHostToolUnregister& msg) {
    utilxx_base::Json j = {{"type", MsgType::HostToolUnregister}};
    putAddr(j, msg.agentId, {});
    j["names"] = msg.names;
    return withReqId(std::move(j), msg);
}

WireHostToolUnregister hostToolUnregisterFromJson(const utilxx_base::Json& j) {
    WireHostToolUnregister req;
    req.agentId = readAgentId(j);
    req.names   = utilxx_base::jsonGetStringArray(j, "names");
    return req;
}

utilxx_base::Json toJson(const WireHostToolCall& msg) {
    utilxx_base::Json j = {{"type", MsgType::HostToolCall}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["name"]     = msg.name;
    j["argsJson"] = msg.argsJson;
    if (msg.timeoutSec != 0) {
        j["timeoutSec"] = msg.timeoutSec;
    }
    return withReqId(std::move(j), msg);
}

WireHostToolCall hostToolCallFromJson(const utilxx_base::Json& j) {
    WireHostToolCall call;
    call.agentId    = readAgentId(j);
    call.sessionId  = readSessionId(j);
    call.name       = j.value("name", std::string{});
    call.argsJson   = j.value("argsJson", std::string{});
    call.timeoutSec = static_cast<uint32_t>(j.value("timeoutSec", uint64_t{0}));
    return call;
}

utilxx_base::Json toJson(const WirePluginDataUp& msg) {
    utilxx_base::Json j = {{"type", MsgType::PluginDataUp}};
    putAddr(j, msg.agentId, {});
    j["topic"] = msg.topic;
    j["data"]  = msg.data;
    return withReqId(std::move(j), msg);
}

WirePluginDataUp pluginDataUpFromJson(const utilxx_base::Json& j) {
    WirePluginDataUp p;
    p.agentId = readAgentId(j);
    p.topic   = j.value("topic", std::string{});
    p.data    = j.value("data", std::string{});
    return p;
}

utilxx_base::Json toJson(const WireGetAppendComponentInfo& msg) {
    utilxx_base::Json j = {{"type", MsgType::GetAppendComponentInfo}};
    putAddr(j, msg.agentId, {});
    return withReqId(std::move(j), msg);
}

WireGetAppendComponentInfo getAppendComponentInfoFromJson(const utilxx_base::Json& j) {
    WireGetAppendComponentInfo req;
    req.agentId = readAgentId(j);
    return req;
}

utilxx_base::Json toJson(const WireModelList& msg) {
    utilxx_base::Json caps = utilxx_base::Json::array();
    for (const auto& c : msg.capabilities) {
        caps.push_back(modelCapabilityInfoToJson(c));
    }
    utilxx_base::Json j = {{"type", MsgType::ModelList}};
    putAddr(j, msg.agentId, {});
    j["models"]       = msg.models;
    j["capabilities"] = std::move(caps);
    return j;
}

WireModelList modelListFromJson(const utilxx_base::Json& j) {
    WireModelList list;
    list.agentId = readAgentId(j);
    list.models  = utilxx_base::jsonGetStringArray(j, "models");
    if (j.contains("capabilities") && j["capabilities"].is_array()) {
        for (const auto& c : j["capabilities"]) {
            list.capabilities.push_back(modelCapabilityInfoFromJson(c));
        }
    }
    return list;
}

utilxx_base::Json toJson(const WirePermissionState& msg) {
    utilxx_base::Json j = {{"type", MsgType::PermissionState}};
    putAddr(j, msg.agentId, {});
    j["accessPolicy"] = msg.accessPolicy;
    return j;
}

WirePermissionState permissionStateFromJson(const utilxx_base::Json& j) {
    WirePermissionState state;
    state.agentId      = readAgentId(j);
    state.accessPolicy = j.value("accessPolicy", std::string{"ask"});
    return state;
}

utilxx_base::Json toJson(const WirePluginData& msg) {
    utilxx_base::Json j = {{"type", MsgType::PluginData}};
    putAddr(j, msg.agentId, {});
    j["topic"] = msg.topic;
    j["data"]  = msg.data;
    return j;
}

WirePluginData pluginDataFromJson(const utilxx_base::Json& j) {
    WirePluginData p;
    p.agentId = readAgentId(j);
    p.topic   = j.value("topic", std::string{});
    p.data    = j.value("data", std::string{});
    return p;
}

// ---------------------------------------------------------------------------
// 会话级
// ---------------------------------------------------------------------------

utilxx_base::Json toJson(const WireUserInput& msg) {
    utilxx_base::Json j = {{"type", MsgType::UserInput}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["text"] = msg.text;
    if (!msg.model.empty()) {
        j["model"] = msg.model;
    }
    if (!msg.delivery.empty()) {
        j["delivery"] = msg.delivery;
    }
    if (!msg.attachments.empty()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& att : msg.attachments) {
            arr.push_back(att.toJson());
        }
        j["attachments"] = std::move(arr);
    }
    return withReqId(std::move(j), msg);
}

WireUserInput userInputFromJson(const utilxx_base::Json& j) {
    WireUserInput input;
    input.agentId   = readAgentId(j);
    input.sessionId = readSessionId(j);
    input.text      = j.value("text", std::string{});
    input.model     = j.value("model", std::string{});
    input.delivery  = j.value("delivery", std::string{});
    if (j.contains("attachments") && j["attachments"].is_array()) {
        for (const auto& item : j["attachments"]) {
            input.attachments.push_back(MediaAttachment::fromJson(item));
        }
    }
    return input;
}

utilxx_base::Json toJson(const WireCancel& msg) {
    utilxx_base::Json j = {{"type", MsgType::Cancel}};
    putAddr(j, msg.agentId, msg.sessionId);
    return withReqId(std::move(j), msg);
}

WireCancel cancelFromJson(const utilxx_base::Json& j) {
    WireCancel cancel;
    cancel.agentId   = readAgentId(j);
    cancel.sessionId = readSessionId(j);
    return cancel;
}

utilxx_base::Json toJson(const WireSelectModel& msg) {
    utilxx_base::Json j = {{"type", MsgType::SelectModel}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["model"] = msg.model;
    return withReqId(std::move(j), msg);
}

WireSelectModel selectModelFromJson(const utilxx_base::Json& j) {
    WireSelectModel sm;
    sm.agentId   = readAgentId(j);
    sm.sessionId = readSessionId(j);
    sm.model     = j.value("model", std::string{});
    return sm;
}

utilxx_base::Json toJson(const WirePendingInterrupts& msg) {
    utilxx_base::Json j = {{"type", MsgType::PendingInterrupts}};
    j["revision"]       = msg.revision;
    utilxx_base::Json items = utilxx_base::Json::array();
    for (const auto& item : msg.items) {
        utilxx_base::Json one = utilxx_base::Json::object();
        putAddr(one, item.agentId, item.sessionId);
        one["interruptId"]  = item.interruptId;
        one["agentType"]    = item.agentType;
        one["sessionTitle"] = item.sessionTitle;
        one["node"]         = item.node;
        one["handle"]       = item.handle;
        one["argJson"]      = item.argJson;
        one["createdAtMs"]  = item.createdAtMs;
        one["deadlineMs"]   = item.deadlineMs;
        items.push_back(std::move(one));
    }
    j["items"] = std::move(items);
    return j;
}

WirePendingInterrupts pendingInterruptsFromJson(const utilxx_base::Json& j) {
    WirePendingInterrupts out;
    out.revision = j.value("revision", uint64_t{0});
    if (j.contains("items") && j["items"].is_array()) {
        for (const auto& one : j["items"]) {
            WirePendingInterrupt item;
            item.agentId      = readAgentId(one);
            item.sessionId    = readSessionId(one);
            item.interruptId  = one.value("interruptId", int64_t{0});
            item.agentType    = one.value("agentType", std::string{});
            item.sessionTitle = one.value("sessionTitle", std::string{});
            item.node         = one.value("node", std::string{});
            item.handle       = one.value("handle", std::string{});
            item.argJson      = one.value("argJson", std::string{});
            item.createdAtMs  = one.value("createdAtMs", int64_t{0});
            item.deadlineMs   = one.value("deadlineMs", int64_t{0});
            out.items.push_back(std::move(item));
        }
    }
    return out;
}

utilxx_base::Json toJson(const WireInterruptResponse& msg) {
    utilxx_base::Json j = {{"type", MsgType::InterruptResponse}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["interruptId"] = msg.interruptId;
    if (!msg.result.is_null()) {
        j["result"] = msg.result;
    }
    if (msg.canceled) {
        j["canceled"] = true;
    }
    return withReqId(std::move(j), msg);
}

WireInterruptResponse interruptResponseFromJson(const utilxx_base::Json& j) {
    WireInterruptResponse resp;
    resp.agentId     = readAgentId(j);
    resp.sessionId   = readSessionId(j);
    resp.interruptId = j.value("interruptId", int64_t{0});
    if (j.contains("result")) {
        resp.result = j["result"];
    }
    resp.canceled = j.value("canceled", false);
    return resp;
}

utilxx_base::Json toJson(const WireDelta& msg) {
    utilxx_base::Json j = deltaToJson(msg);
    // 复用 deltaToJson 的字段, 但信封 type 固定为 "delta" (增量的 op 放在 kind)
    j["type"] = MsgType::DeltaMsg;
    j["kind"] = std::string(deltaTypeToString(msg.type));
    return j;
}

std::optional<WireDelta> deltaMsgFromJson(const utilxx_base::Json& j) {
    if (!j.is_object()) {
        return std::nullopt;
    }
    auto patched    = j;
    patched["type"] = j.value("kind", std::string{});
    return deltaFromJson(patched);
}

utilxx_base::Json toJson(const WireSyncPayload& msg) {
    utilxx_base::Json j = syncToJson(msg);
    j["type"]            = MsgType::SyncMsg;
    return j;
}

std::optional<WireSyncPayload> syncMsgFromJson(const utilxx_base::Json& j) {
    return syncFromJson(j);
}

utilxx_base::Json toJson(const WireTurnResult& msg) {
    utilxx_base::Json j = {{"type", MsgType::TurnResult}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["hasError"]     = msg.hasError;
    j["interrupted"]  = msg.interrupted;
    j["startTimeMs"]  = msg.startTimeMs;
    j["durationMs"]   = msg.durationMs;
    j["errorMessage"] = msg.errorMessage;
    return j;
}

WireTurnResult turnResultFromJson(const utilxx_base::Json& j) {
    WireTurnResult res;
    res.agentId      = readAgentId(j);
    res.sessionId    = readSessionId(j);
    res.hasError     = j.value("hasError", false);
    res.errorMessage = j.value("errorMessage", std::string{});
    res.interrupted  = j.value("interrupted", false);
    res.startTimeMs  = j.value("startTimeMs", int64_t{0});
    res.durationMs   = j.value("durationMs", int64_t{0});
    return res;
}

utilxx_base::Json toJson(const WireContextStats& msg) {
    utilxx_base::Json j = {{"type", MsgType::ContextStats}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["contextTokens"]      = msg.contextTokens;
    j["maxContextTokens"]   = msg.maxContextTokens;
    j["tps"]                = msg.tps;
    j["promptTokens"]       = msg.promptTokens;
    j["completionTokens"]   = msg.completionTokens;
    j["totalTokens"]        = msg.totalTokens;
    j["cachedPromptTokens"] = msg.cachedPromptTokens;
    return j;
}

WireContextStats contextStatsFromJson(const utilxx_base::Json& j) {
    WireContextStats stats;
    stats.agentId            = readAgentId(j);
    stats.sessionId          = readSessionId(j);
    stats.contextTokens      = j.value("contextTokens", uint64_t{0});
    stats.maxContextTokens   = j.value("maxContextTokens", uint64_t{0});
    stats.tps                = j.value("tps", 0.0);
    stats.promptTokens       = j.value("promptTokens", uint64_t{0});
    stats.completionTokens   = j.value("completionTokens", uint64_t{0});
    stats.totalTokens        = j.value("totalTokens", uint64_t{0});
    stats.cachedPromptTokens = j.value("cachedPromptTokens", uint64_t{0});
    return stats;
}

utilxx_base::Json toJson(const WireModelInfo& msg) {
    utilxx_base::Json j = {{"type", MsgType::ModelInfo}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["currentModel"] = msg.currentModel;
    return j;
}

WireModelInfo modelInfoFromJson(const utilxx_base::Json& j) {
    WireModelInfo info;
    info.agentId      = readAgentId(j);
    info.sessionId    = readSessionId(j);
    info.currentModel = j.value("currentModel", std::string{});
    return info;
}

utilxx_base::Json toJson(const WireMessageQueueUpdate& msg) {
    utilxx_base::Json items = utilxx_base::Json::array();
    for (const auto& item : msg.items) {
        items.push_back(messageQueueItemToJson(item));
    }
    utilxx_base::Json j = {{"type", MsgType::MessageQueueUpdate}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["items"] = std::move(items);
    j["state"] = msg.state;
    return j;
}

WireMessageQueueUpdate messageQueueUpdateFromJson(const utilxx_base::Json& j) {
    WireMessageQueueUpdate msg;
    msg.agentId   = readAgentId(j);
    msg.sessionId = readSessionId(j);
    if (j.contains("items") && j["items"].is_array()) {
        for (const auto& item : j["items"]) {
            msg.items.push_back(messageQueueItemFromJson(item));
        }
    }
    msg.state = j.value("state", std::string{});
    return msg;
}

utilxx_base::Json toJson(const WireSessionTitle& msg) {
    utilxx_base::Json j = {{"type", MsgType::SessionTitle}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["title"] = msg.title;
    return j;
}

WireSessionTitle sessionTitleFromJson(const utilxx_base::Json& j) {
    WireSessionTitle t;
    t.agentId   = readAgentId(j);
    t.sessionId = readSessionId(j);
    t.title     = j.value("title", std::string{});
    return t;
}

utilxx_base::Json toJson(const WireAsyncWorks& msg) {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& item : msg.items) {
        arr.push_back(asyncWorkItemToJson(item));
    }
    utilxx_base::Json j = {{"type", MsgType::AsyncWorks}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["items"] = std::move(arr);
    return j;
}

WireAsyncWorks asyncWorksFromJson(const utilxx_base::Json& j) {
    WireAsyncWorks works;
    works.agentId   = readAgentId(j);
    works.sessionId = readSessionId(j);
    if (j.contains("items") && j["items"].is_array()) {
        for (const auto& item : j["items"]) {
            works.items.push_back(asyncWorkItemFromJson(item));
        }
    }
    return works;
}

utilxx_base::Json toJson(const WireCompactContext& msg) {
    utilxx_base::Json j = {{"type", MsgType::CompactContext}};
    putAddr(j, msg.agentId, msg.sessionId);
    return withReqId(std::move(j), msg);
}

WireCompactContext compactContextFromJson(const utilxx_base::Json& j) {
    WireCompactContext req;
    req.agentId   = readAgentId(j);
    req.sessionId = readSessionId(j);
    return req;
}

utilxx_base::Json toJson(const WireGetContext& msg) {
    utilxx_base::Json j = {{"type", MsgType::GetContext}};
    putAddr(j, msg.agentId, msg.sessionId);
    if (msg.tail != 0) {
        j["tail"] = msg.tail;
    }
    return withReqId(std::move(j), msg);
}

WireGetContext getContextFromJson(const utilxx_base::Json& j) {
    WireGetContext req;
    req.agentId   = readAgentId(j);
    req.sessionId = readSessionId(j);
    req.tail      = static_cast<uint32_t>(j.value("tail", uint64_t{0}));
    return req;
}

utilxx_base::Json toJson(const WireClearMessageQueue& msg) {
    utilxx_base::Json j = {{"type", MsgType::ClearMessageQueue}};
    putAddr(j, msg.agentId, msg.sessionId);
    return withReqId(std::move(j), msg);
}

WireClearMessageQueue clearMessageQueueFromJson(const utilxx_base::Json& j) {
    WireClearMessageQueue req;
    req.agentId   = readAgentId(j);
    req.sessionId = readSessionId(j);
    return req;
}

utilxx_base::Json toJson(const WireRemoveQueueItem& msg) {
    utilxx_base::Json j = {{"type", MsgType::RemoveQueueItem}};
    putAddr(j, msg.agentId, msg.sessionId);
    j["itemId"] = msg.itemId;
    return withReqId(std::move(j), msg);
}

WireRemoveQueueItem removeQueueItemFromJson(const utilxx_base::Json& j) {
    WireRemoveQueueItem req;
    req.agentId   = readAgentId(j);
    req.sessionId = readSessionId(j);
    req.itemId    = j.value("itemId", std::string{});
    return req;
}

utilxx_base::Json toJson(const WireInterruptAndRunNext& msg) {
    utilxx_base::Json j = {{"type", MsgType::InterruptAndRunNext}};
    putAddr(j, msg.agentId, msg.sessionId);
    return withReqId(std::move(j), msg);
}

WireInterruptAndRunNext interruptAndRunNextFromJson(const utilxx_base::Json& j) {
    WireInterruptAndRunNext req;
    req.agentId   = readAgentId(j);
    req.sessionId = readSessionId(j);
    return req;
}

utilxx_base::Json toJson(const WireGetViewMessages& msg) {
    utilxx_base::Json j = {{"type", MsgType::GetViewMessages}};
    putAddr(j, msg.agentId, msg.sessionId);
    if (msg.beforeIndex != 0) {
        j["beforeIndex"] = msg.beforeIndex;
    }
    if (msg.count != 0) {
        j["count"] = msg.count;
    }
    return withReqId(std::move(j), msg);
}

WireGetViewMessages getViewMessagesFromJson(const utilxx_base::Json& j) {
    WireGetViewMessages req;
    req.agentId     = readAgentId(j);
    req.sessionId   = readSessionId(j);
    req.beforeIndex = j.value("beforeIndex", uint64_t{0});
    req.count       = static_cast<uint32_t>(j.value("count", uint64_t{0}));
    return req;
}

utilxx_base::Json toJson(const WireListDir& msg) {
    utilxx_base::Json j = {{"type", MsgType::ListDir}};
    putAddr(j, msg.agentId, msg.sessionId);
    if (!msg.path.empty()) {
        j["path"] = msg.path;
    }
    if (!msg.allowedExtensions.empty()) {
        j["allowedExtensions"] = msg.allowedExtensions;
    }
    return withReqId(std::move(j), msg);
}

WireListDir listDirFromJson(const utilxx_base::Json& j) {
    WireListDir req;
    req.agentId           = readAgentId(j);
    req.sessionId         = readSessionId(j);
    req.path              = j.value("path", std::string{});
    req.allowedExtensions = utilxx_base::jsonGetStringArray(j, "allowedExtensions");
    return req;
}

// ---------------------------------------------------------------------------
// 顶层序列化与反序列化
// ---------------------------------------------------------------------------

std::string serialize(const WireMessage& msg) {
    return std::visit(
        [](const auto& m) -> std::string {
            return toJson(m).dump();
        },
        msg
    );
}

using DeserializerFn = std::optional<WireMessage> (*)(const utilxx_base::Json&);

static const std::unordered_map<std::string_view, DeserializerFn>& getDeserializerMap() {
    static const std::unordered_map<std::string_view, DeserializerFn> s_map = {
        {MsgType::Hello,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{helloFromJson(j)};
         }},
        {MsgType::HelloAck,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{helloAckFromJson(j)};
         }},
        {MsgType::Reply,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{replyFromJson(j)};
         }},
        {MsgType::ErrorMsg,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{errorFromJson(j)};
         }},
        {MsgType::LogMsg,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{logFromJson(j)};
         }},
        {MsgType::BroadcastWatch,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{broadcastWatchFromJson(j)};
         }},
        {MsgType::BroadcastValue,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{broadcastValueFromJson(j)};
         }},
        {MsgType::AgentList,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{agentListFromJson(j)};
         }},
        {MsgType::SessionFocus,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{sessionFocusFromJson(j)};
         }},
        {MsgType::SessionUnfocus,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{sessionUnfocusFromJson(j)};
         }},
        {MsgType::ListSessions,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{listSessionsFromJson(j)};
         }},
        {MsgType::RenameSession,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{renameSessionFromJson(j)};
         }},
        {MsgType::ModelAdd,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{modelAddFromJson(j)};
         }},
        {MsgType::ModelRemove,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{modelRemoveFromJson(j)};
         }},
        {MsgType::PermissionSet,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{accessPolicySetFromJson(j)};
         }},
        {MsgType::HostToolRegister,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{hostToolRegisterFromJson(j)};
         }},
        {MsgType::HostToolUnregister,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{hostToolUnregisterFromJson(j)};
         }},
        {MsgType::HostToolCall,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{hostToolCallFromJson(j)};
         }},
        {MsgType::PluginDataUp,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{pluginDataUpFromJson(j)};
         }},
        {MsgType::GetAppendComponentInfo,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{getAppendComponentInfoFromJson(j)};
         }},
        {MsgType::ModelList,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{modelListFromJson(j)};
         }},
        {MsgType::PermissionState,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{permissionStateFromJson(j)};
         }},
        {MsgType::PluginData,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{pluginDataFromJson(j)};
         }},
        {MsgType::UserInput,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{userInputFromJson(j)};
         }},
        {MsgType::Cancel,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{cancelFromJson(j)};
         }},
        {MsgType::SelectModel,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{selectModelFromJson(j)};
         }},
        {MsgType::PendingInterrupts,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{pendingInterruptsFromJson(j)};
         }},
        {MsgType::InterruptResponse,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{interruptResponseFromJson(j)};
         }},
        {MsgType::DeltaMsg,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             auto d = deltaMsgFromJson(j);
             return d.has_value() ? std::optional<WireMessage>{WireMessage{std::move(d.value())}}
                                  : std::nullopt;
         }},
        {MsgType::SyncMsg,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             auto s = syncMsgFromJson(j);
             return s.has_value() ? std::optional<WireMessage>{WireMessage{std::move(s.value())}}
                                  : std::nullopt;
         }},
        {MsgType::TurnResult,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{turnResultFromJson(j)};
         }},
        {MsgType::ContextStats,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{contextStatsFromJson(j)};
         }},
        {MsgType::ModelInfo,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{modelInfoFromJson(j)};
         }},
        {MsgType::MessageQueueUpdate,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{messageQueueUpdateFromJson(j)};
         }},
        {MsgType::SessionTitle,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{sessionTitleFromJson(j)};
         }},
        {MsgType::AsyncWorks,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{asyncWorksFromJson(j)};
         }},
        {MsgType::CompactContext,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{compactContextFromJson(j)};
         }},
        {MsgType::GetContext,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{getContextFromJson(j)};
         }},
        {MsgType::ClearMessageQueue,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{clearMessageQueueFromJson(j)};
         }},
        {MsgType::RemoveQueueItem,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{removeQueueItemFromJson(j)};
         }},
        {MsgType::InterruptAndRunNext,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{interruptAndRunNextFromJson(j)};
         }},
        {MsgType::GetViewMessages,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{getViewMessagesFromJson(j)};
         }},
        {MsgType::ListDir,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return WireMessage{listDirFromJson(j)};
         }},
    };
    return s_map;
}

std::optional<WireMessage> deserialize(std::string_view jsonText) {
    // 高频路径: 先经 JsonView 零拷贝路由 type, 未知类型直接丢弃不物化;
    // 命中后再完整解析一次走各消息的 fromJson
    utilxx_base::JsonView jv;
    try {
        jv = utilxx_base::JsonView::parse(jsonText);
    } catch (...) {
        return std::nullopt;
    }
    if (!jv.is_object()) {
        return std::nullopt;
    }
    std::string t = msgTypeView(jv);
    if (t.empty()) {
        return std::nullopt;
    }
    const auto& mapProbe = getDeserializerMap();
    if (mapProbe.find(t) == mapProbe.end()) {
        return std::nullopt;
    }
    utilxx_base::Json j;
    try {
        j = jv.to_json();
    } catch (...) {
        return std::nullopt;
    }
    const auto& map = getDeserializerMap();
    auto        it  = map.find(t);
    if (it != map.end()) {
        auto msg = it->second(j);
        if (msg.has_value()) {
            // 请求/应答相关性字段在入口统一写回
            assignReqId(*msg, readReqId(j));
        }
        return msg;
    }
    return std::nullopt;
}

} // namespace io
} // namespace agent
} // namespace agentxx
