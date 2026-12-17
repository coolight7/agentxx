#include "agentxx/agent/io/wire_protocol.h"
#include "utilxx_base/json.h"
#include "utilxx_base/json_view.h"
#include <unordered_map>

namespace agentxx {
namespace agent {
namespace io {

// ---------------------------------------------------------------------------
// 对称 toJson 实现
// ---------------------------------------------------------------------------

utilxx_base::Json toJson(const WireHello& msg) {
    return makeHello(
        msg.sessionId,
        msg.token,
        msg.lastSeq,
        msg.historyTail,
        msg.language,
        msg.afterViewSeq,
        msg.protocolVersion,
        msg.capabilities
    );
}

utilxx_base::Json toJson(const WireHelloAck& msg) {
    return makeHelloAck(
        msg.ok,
        msg.sessionId,
        msg.models,
        msg.plugins,
        msg.deviceId,
        msg.workDir,
        msg.error,
        msg.protocolVersion,
        msg.capabilities
    );
}

utilxx_base::Json toJson(const WireUserInput& msg) {
    return makeUserInput(
        msg.sessionId,
        msg.text,
        msg.model,
        msg.attachments,
        msg.delivery,
        msg.requestId
    );
}

utilxx_base::Json toJson(const WireInputAck& msg) {
    return makeInputAck(msg);
}

utilxx_base::Json toJson(const WireCancel& msg) {
    return withReqId(makeCancel(msg.sessionId), msg);
}

utilxx_base::Json toJson(const WireSelectModel& msg) {
    return withReqId(makeSelectModel(msg.sessionId, msg.model), msg);
}

utilxx_base::Json toJson(const WireInterruptRequest& msg) {
    return makeInterruptRequest(msg.id, msg.sessionId, msg.node, msg.value, msg.argJson);
}

utilxx_base::Json toJson(const WireInterruptResponse& msg) {
    return withReqId(makeInterruptResponse(msg.id, msg.result), msg);
}

utilxx_base::Json toJson(const WireInterruptExpired& msg) {
    return makeInterruptExpired(msg.id, msg.sessionId);
}

utilxx_base::Json toJson(const WireDelta& msg) {
    return makeDeltaMsg(msg);
}

utilxx_base::Json toJson(const WireSyncPayload& msg) {
    return makeSyncMsg(msg);
}

utilxx_base::Json toJson(const WireTurnResult& msg) {
    return makeTurnResult(
        msg.sessionId,
        msg.hasError,
        msg.errorMessage,
        msg.interrupted,
        msg.startTimeMs,
        msg.durationMs
    );
}

utilxx_base::Json toJson(const WireContextStats& msg) {
    return makeContextStats(msg);
}

utilxx_base::Json toJson(const WireError& msg) {
    return makeError(msg.code, msg.message);
}

utilxx_base::Json toJson(const WireLog& msg) {
    return makeLog(msg.level, msg.message);
}

utilxx_base::Json toJson(const WireGetModel& msg) {
    return withReqId(makeGetModel(msg.sessionId), msg);
}

utilxx_base::Json toJson(const WireModelInfo& msg) {
    return withReqId(
        makeModelInfo(msg.currentModel, msg.models, msg.capabilities, msg.changed),
        msg
    );
}

utilxx_base::Json toJson(const WireGetAppendComponentInfo& msg) {
    return withReqId(makeGetAppendComponentInfo(msg.sessionId), msg);
}

utilxx_base::Json toJson(const WireAppendComponentInfo& msg) {
    return withReqId(makeAppendComponentInfo(msg.notifications), msg);
}

utilxx_base::Json toJson(const WireGetContext& msg) {
    return withReqId(makeGetContext(msg.sessionId, msg.tail), msg);
}

utilxx_base::Json toJson(const WireCompactContext& msg) {
    return withReqId(makeCompactContext(msg.sessionId), msg);
}

utilxx_base::Json toJson(const WireContextMessages& msg) {
    return withReqId(makeContextMessages(msg.messages), msg);
}

utilxx_base::Json toJson(const WireListSessions& msg) {
    return withReqId(
        makeListSessions(msg.beforeMs, msg.beforeId, msg.limit, msg.keyword),
        msg
    );
}

utilxx_base::Json toJson(const WireSessionList& msg) {
    return withReqId(
        makeSessionList(msg.sessions, msg.totalCount, msg.hasMore, msg.error, msg.totalBytes),
        msg
    );
}

utilxx_base::Json toJson(const WireSwitchSession& msg) {
    return withReqId(makeSwitchSession(msg.sessionId), msg);
}

utilxx_base::Json toJson(const WirePluginData& msg) {
    return makePluginData(msg);
}

utilxx_base::Json toJson(const WirePluginDataUp& msg) {
    return withReqId(makePluginDataUp(msg), msg);
}

utilxx_base::Json toJson(const WireBroadcastWatch& msg) {
    return makeBroadcastWatch(msg);
}

utilxx_base::Json toJson(const WireMessageQueueUpdate& msg) {
    return makeMessageQueueUpdate(msg.sessionId, msg.items, msg.state);
}

utilxx_base::Json toJson(const WireClearMessageQueue& msg) {
    return withReqId(makeClearMessageQueue(msg.sessionId), msg);
}

utilxx_base::Json toJson(const WireRemoveQueueItem& msg) {
    return withReqId(makeRemoveQueueItem(msg.sessionId, msg.itemId), msg);
}

utilxx_base::Json toJson(const WireInterruptAndRunNext& msg) {
    return withReqId(makeInterruptAndRunNext(msg.sessionId), msg);
}

utilxx_base::Json toJson(const WireGetViewMessages& msg) {
    return withReqId(makeGetViewMessages(msg.sessionId, msg.beforeIndex, msg.count), msg);
}

utilxx_base::Json toJson(const WireViewMessagesPage& msg) {
    return withReqId(
        makeViewMessagesPage(msg.sessionId, msg.startIndex, msg.totalCount, msg.messages),
        msg
    );
}

utilxx_base::Json toJson(const WireListDir& msg) {
    return makeListDir(msg.reqId, msg.path, msg.allowedExtensions);
}

utilxx_base::Json toJson(const WireListDirResult& msg) {
    return makeListDirResult(
        msg.reqId,
        msg.ok,
        msg.currentDir,
        msg.parentDir,
        msg.entries,
        msg.error
    );
}

utilxx_base::Json toJson(const WireGetPermissionState& msg) {
    return withReqId(makeGetPermissionState(), msg);
}

utilxx_base::Json toJson(const WireSetFullAuth& msg) {
    return withReqId(makeSetFullAuth(msg.fullAuth), msg);
}

utilxx_base::Json toJson(const WirePermissionState& msg) {
    return withReqId(makePermissionState(msg.fullAuth), msg);
}

utilxx_base::Json toJson(const WireAddModel& msg) {
    return withReqId(makeAddModelMsg(msg), msg);
}

utilxx_base::Json toJson(const WireAddModelResult& msg) {
    return withReqId(makeAddModelResultMsg(msg), msg);
}

utilxx_base::Json toJson(const WireRenameSession& msg) {
    return withReqId(makeRenameSession(msg.sessionId, msg.title), msg);
}

utilxx_base::Json toJson(const WireRenameSessionResult& msg) {
    return withReqId(makeRenameSessionResult(msg), msg);
}

utilxx_base::Json toJson(const WireRemoveModel& msg) {
    return withReqId(makeRemoveModelMsg(msg), msg);
}

utilxx_base::Json toJson(const WireRemoveModelResult& msg) {
    return withReqId(makeRemoveModelResultMsg(msg), msg);
}

utilxx_base::Json toJson(const WireHostToolRegister& msg) {
    return withReqId(makeHostToolRegisterMsg(msg), msg);
}

utilxx_base::Json toJson(const WireHostToolUnregister& msg) {
    return withReqId(makeHostToolUnregisterMsg(msg), msg);
}

utilxx_base::Json toJson(const WireHostToolCall& msg) {
    return makeHostToolCallMsg(msg);
}

utilxx_base::Json toJson(const WireHostToolResult& msg) {
    return withReqId(makeHostToolResultMsg(msg), msg);
}

utilxx_base::Json toJson(const WireAck& msg) {
    return makeAck(msg);
}

// ---------------------------------------------------------------------------
// 对称 fromJson 实现
// ---------------------------------------------------------------------------

WireHello helloFromJson(const utilxx_base::Json& j) {
    WireHello hello;
    hello.sessionId    = j.value("sessionId", std::string{});
    hello.token        = j.value("token", std::string{});
    hello.lastSeq      = j.value("lastSeq", uint64_t{0});
    hello.language     = j.value("language", std::string{});
    hello.afterViewSeq = j.value("afterViewSeq", uint64_t{0});
    // 展示历史尾窗声明: 缺字段 = -1 (用服务端默认值)
    hello.historyTail = static_cast<int32_t>(j.value("historyTail", int64_t{-1}));
    // 协议版本: 老客户端缺字段 → 0 (最低兼容版本, 服务端不拒绝)
    hello.protocolVersion = static_cast<int>(j.value("protocolVersion", int64_t{0}));
    hello.capabilities    = utilxx_base::jsonGetStringArray(j, "capabilities");
    return hello;
}

WireHelloAck helloAckFromJson(const utilxx_base::Json& j) {
    WireHelloAck ack;
    ack.ok        = j.value("ok", false);
    ack.sessionId = j.value("sessionId", std::string{});
    if (j.contains("models") && j["models"].is_array()) {
        for (const auto& m : j["models"]) {
            if (m.is_string()) {
                ack.models.push_back(m.get<std::string>());
            }
        }
    }
    if (j.contains("plugins") && j["plugins"].is_array()) {
        for (const auto& p : j["plugins"]) {
            if (!p.is_object() || !p.contains("name") || !p["name"].is_string()) {
                continue;
            }
            WireHelloAck::PluginInfo info{.name = p["name"].get<std::string>()};
            if (p.contains("version") && p["version"].is_string()) {
                info.version = p["version"].get<std::string>();
            }
            if (p.contains("interfaces") && p["interfaces"].is_array()) {
                for (const auto& n : p["interfaces"]) {
                    if (n.is_string()) {
                        info.interfaces.push_back(n.get<std::string>());
                    }
                }
            }
            ack.plugins.push_back(std::move(info));
        }
    }
    ack.deviceId = j.value("deviceId", std::string{});
    ack.workDir  = j.value("workDir", std::string{});
    ack.error    = j.value("error", std::string{});
    // 协议版本与能力声明: 老服务端缺字段 → 0 / 空列表,
    // 客户端按"对端未声明"处理 (保守降级)
    ack.protocolVersion = static_cast<int>(j.value("protocolVersion", int64_t{0}));
    ack.capabilities    = utilxx_base::jsonGetStringArray(j, "capabilities");
    return ack;
}

WireUserInput userInputFromJson(const utilxx_base::Json& j) {
    WireUserInput input;
    input.sessionId = j.value("sessionId", std::string{});
    input.text      = j.value("text", std::string{});
    input.model     = j.value("model", std::string{});
    input.delivery  = j.value("delivery", std::string{});
    input.requestId = j.value("requestId", uint64_t{0});
    if (j.contains("attachments") && j["attachments"].is_array()) {
        for (const auto& item : j["attachments"]) {
            input.attachments.push_back(MediaAttachment::fromJson(item));
        }
    }
    return input;
}

WireInputAck inputAckMsgFromJson(const utilxx_base::Json& j) {
    return inputAckFromJson(j);
}

WireCancel cancelFromJson(const utilxx_base::Json& j) {
    WireCancel cancel;
    cancel.sessionId = j.value("sessionId", std::string{});
    return cancel;
}

WireSelectModel selectModelFromJson(const utilxx_base::Json& j) {
    WireSelectModel sm;
    sm.sessionId = j.value("sessionId", std::string{});
    sm.model     = j.value("model", std::string{});
    return sm;
}

WireInterruptRequest interruptRequestFromJson(const utilxx_base::Json& j) {
    WireInterruptRequest req;
    req.id        = j.value("id", int64_t{0});
    req.sessionId = j.value("sessionId", std::string{});
    req.node      = j.value("node", std::string{});
    req.value     = j.value("value", std::string{});
    req.argJson   = j.value("argJson", std::string{});
    return req;
}

WireInterruptResponse interruptResponseFromJson(const utilxx_base::Json& j) {
    WireInterruptResponse resp;
    resp.id     = j.value("id", int64_t{0});
    resp.result = j.value("result", utilxx_base::Json{});
    return resp;
}

WireInterruptExpired interruptExpiredFromJson(const utilxx_base::Json& j) {
    WireInterruptExpired expired;
    expired.id        = j.value("id", int64_t{0});
    expired.sessionId = j.value("sessionId", std::string{});
    return expired;
}

WireTurnResult turnResultFromJson(const utilxx_base::Json& j) {
    WireTurnResult res;
    res.sessionId    = j.value("sessionId", std::string{});
    res.hasError     = j.value("hasError", false);
    res.errorMessage = j.value("errorMessage", std::string{});
    res.interrupted  = j.value("interrupted", false);
    res.startTimeMs  = j.value("startTimeMs", int64_t{0});
    res.durationMs   = j.value("durationMs", int64_t{0});
    return res;
}

WireContextStats contextStatsFromJson(const utilxx_base::Json& j) {
    WireContextStats stats;
    stats.contextTokens    = j.value("contextTokens", uint64_t{0});
    stats.maxContextTokens = j.value("maxContextTokens", uint64_t{0});
    stats.tps              = j.value("tps", 0.0);
    // 会话累计用量 (老对端不带这些字段时按 0, 界面显示为无数据)
    stats.promptTokens       = j.value("promptTokens", uint64_t{0});
    stats.completionTokens   = j.value("completionTokens", uint64_t{0});
    stats.totalTokens        = j.value("totalTokens", uint64_t{0});
    stats.cachedPromptTokens = j.value("cachedPromptTokens", uint64_t{0});
    // 会话标题: 老服务端不带该字段时为空串 (界面保留/不显示标题)
    stats.sessionTitle = j.value("sessionTitle", std::string{});
    // 后台任务 (老服务端不带该字段时为空数组, 界面显示"( 无 )")
    if (const auto it = j.find("asyncWorks"); it != j.end() && it->is_array()) {
        for (const auto& item : *it) {
            WireAsyncWorkItem work;
            work.id         = item.value("id", std::string{});
            work.kind       = item.value("kind", std::string{});
            work.name       = item.value("name", std::string{});
            work.state      = item.value("state", std::string{});
            work.elapsedMs  = item.value("elapsedMs", int64_t{0});
            work.queueAhead = static_cast<int32_t>(item.value("queueAhead", int64_t{0}));
            if (work.id.empty()) {
                continue;
            }
            stats.asyncWorks.push_back(std::move(work));
        }
    }
    return stats;
}

WireError errorFromJson(const utilxx_base::Json& j) {
    WireError err;
    err.code    = j.value("code", 0);
    err.message = j.value("message", std::string{});
    return err;
}

WireLog logFromJson(const utilxx_base::Json& j) {
    WireLog log;
    log.level   = j.value("level", 0);
    log.message = j.value("message", std::string{});
    return log;
}

WireGetModel getModelFromJson(const utilxx_base::Json& j) {
    WireGetModel req;
    req.sessionId = j.value("sessionId", std::string{});
    return req;
}

WireModelInfo modelInfoFromJson(const utilxx_base::Json& j) {
    WireModelInfo info;
    info.currentModel = j.value("currentModel", std::string{});
    info.changed      = j.value("changed", false);
    if (j.contains("models") && j["models"].is_array()) {
        for (const auto& m : j["models"]) {
            if (m.is_string()) {
                info.models.push_back(m.get<std::string>());
            }
        }
    }
    if (j.contains("capabilities") && j["capabilities"].is_array()) {
        for (const auto& c : j["capabilities"]) {
            ModelCapabilityInfo cap;
            cap.name       = c.value("name", std::string{});
            cap.imageInput = c.value("image_input", false);
            cap.audioInput = c.value("audio_input", false);
            cap.videoInput = c.value("video_input", false);
            info.capabilities.push_back(std::move(cap));
        }
    }
    return info;
}

WireGetAppendComponentInfo getAppendComponentInfoFromJson(const utilxx_base::Json& j) {
    WireGetAppendComponentInfo req;
    req.sessionId = j.value("sessionId", std::string{});
    return req;
}

WireAppendComponentInfo appendComponentInfoMessageFromJson(const utilxx_base::Json& j) {
    WireAppendComponentInfo info;
    info.notifications = appendComponentInfoFromJson(j);
    return info;
}

WireGetContext getContextFromJson(const utilxx_base::Json& j) {
    WireGetContext req;
    req.sessionId = j.value("sessionId", std::string{});
    // 可选 tail (只取最近 N 条上下文; 缺字段 = 整份)
    req.tail = static_cast<uint32_t>(j.value("tail", uint64_t{0}));
    return req;
}

WireCompactContext compactContextFromJson(const utilxx_base::Json& j) {
    WireCompactContext req;
    req.sessionId = j.value("sessionId", std::string{});
    return req;
}

WireContextMessages contextMessagesFromJson(const utilxx_base::Json& j) {
    WireContextMessages resp;
    resp.messages = j.value("messages", utilxx_base::Json::array());
    return resp;
}

WireRemoveModel removeModelMsgFromJson(const utilxx_base::Json& j) {
    return removeModelFromJson(j);
}

WireRemoveModelResult removeModelResultMsgFromJson(const utilxx_base::Json& j) {
    return removeModelResultFromJson(j);
}

WireHostToolRegister hostToolRegisterMsgFromJson(const utilxx_base::Json& j) {
    return hostToolRegisterFromJson(j);
}

WireHostToolUnregister hostToolUnregisterMsgFromJson(const utilxx_base::Json& j) {
    return hostToolUnregisterFromJson(j);
}

WireHostToolCall hostToolCallMsgFromJson(const utilxx_base::Json& j) {
    return hostToolCallFromJson(j);
}

WireHostToolResult hostToolResultMsgFromJson(const utilxx_base::Json& j) {
    return hostToolResultFromJson(j);
}

WireAck ackMsgFromJson(const utilxx_base::Json& j) {
    return ackFromJson(j);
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
             return helloFromJson(j);
         }},
        {MsgType::HelloAck,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return helloAckFromJson(j);
         }},
        {MsgType::UserInput,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return userInputFromJson(j);
         }},
        {MsgType::InputAck,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return inputAckMsgFromJson(j);
         }},
        {MsgType::Cancel,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return cancelFromJson(j);
         }},
        {MsgType::SelectModel,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return selectModelFromJson(j);
         }},
        {MsgType::InterruptRequest,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return interruptRequestFromJson(j);
         }},
        {MsgType::InterruptResponse,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return interruptResponseFromJson(j);
         }},
        {MsgType::InterruptExpired,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return interruptExpiredFromJson(j);
         }},
        {MsgType::DeltaMsg,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             auto d = deltaMsgFromJson(j);
             return d.has_value() ? std::optional<WireMessage>{std::move(d.value())} : std::nullopt;
         }},
        {MsgType::SyncMsg,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             auto s = syncMsgFromJson(j);
             return s.has_value() ? std::optional<WireMessage>{std::move(s.value())} : std::nullopt;
         }},
        {MsgType::TurnResult,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return turnResultFromJson(j);
         }},
        {MsgType::ContextStats,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return contextStatsFromJson(j);
         }},
        {MsgType::ErrorMsg,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return errorFromJson(j);
         }},
        {MsgType::LogMsg,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return logFromJson(j);
         }},
        {MsgType::GetModel,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return getModelFromJson(j);
         }},
        {MsgType::ModelInfo,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return modelInfoFromJson(j);
         }},
        {MsgType::GetAppendComponentInfo,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return getAppendComponentInfoFromJson(j);
         }},
        {MsgType::AppendComponentInfo,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return appendComponentInfoMessageFromJson(j);
         }},
        {MsgType::GetContext,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return getContextFromJson(j);
         }},
        {MsgType::CompactContext,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return compactContextFromJson(j);
         }},
        {MsgType::ContextMessages,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return contextMessagesFromJson(j);
         }},
        {MsgType::ListSessions,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return listSessionsFromJson(j);
         }},
        {MsgType::SessionList,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return sessionListFromJson(j);
         }},
        {MsgType::SwitchSession,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return switchSessionFromJson(j);
         }},
        {MsgType::PluginData,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return pluginDataFromJson(j);
         }},
        {MsgType::PluginDataUp,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return pluginDataUpFromJson(j);
         }},
        {MsgType::BroadcastWatch,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return broadcastWatchFromJson(j);
         }},
        {MsgType::MessageQueueUpdate,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return messageQueueUpdateFromJson(j);
         }},
        {MsgType::ClearMessageQueue,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return clearMessageQueueFromJson(j);
         }},
        {MsgType::RemoveQueueItem,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return removeQueueItemFromJson(j);
         }},
        {MsgType::InterruptAndRunNext,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return interruptAndRunNextFromJson(j);
         }},
        {MsgType::GetViewMessages,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return getViewMessagesFromJson(j);
         }},
        {MsgType::ViewMessagesPage,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             auto p = viewMessagesPageFromJson(j);
             return p.has_value() ? std::optional<WireMessage>{std::move(p.value())} : std::nullopt;
         }},
        {MsgType::ListDir,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return listDirFromJson(j);
         }},
        {MsgType::ListDirResult,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return listDirResultFromJson(j);
         }},
        {MsgType::GetPermissionState,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return getPermissionStateFromJson(j);
         }},
        {MsgType::SetFullAuth,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return setFullAuthFromJson(j);
         }},
        {MsgType::PermissionState,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return permissionStateFromJson(j);
         }},
        {MsgType::AddModel,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return addModelFromJson(j);
         }},
        {MsgType::AddModelResult,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return addModelResultFromJson(j);
         }},
        {MsgType::RenameSession,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return renameSessionFromJson(j);
         }},
        {MsgType::RenameSessionResult,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return renameSessionResultFromJson(j);
         }},
        {MsgType::RemoveModel,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return removeModelMsgFromJson(j);
         }},
        {MsgType::RemoveModelResult,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return removeModelResultMsgFromJson(j);
         }},
        {MsgType::HostToolRegister,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return hostToolRegisterMsgFromJson(j);
         }},
        {MsgType::HostToolUnregister,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return hostToolUnregisterMsgFromJson(j);
         }},
        {MsgType::HostToolCall,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return hostToolCallMsgFromJson(j);
         }},
        {MsgType::HostToolResult,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return hostToolResultMsgFromJson(j);
         }},
        {MsgType::Ack,
         [](const utilxx_base::Json& j) -> std::optional<WireMessage> {
             return ackMsgFromJson(j);
         }},
    };
    return s_map;
}

std::optional<WireMessage> deserialize(std::string_view jsonText) {
    // 高频路径: 先经 JsonView 零拷贝路由 type (§4.3), 未知类型直接丢弃不物化;
    // 命中后再完整解析一次走既有 fromJson (各消息体需完整 DOM, 物化一次不可避免)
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
            // 请求/应答相关性字段在入口统一写回: 各消息的 *FromJson 不必各自处理
            assignReqId(*msg, readReqId(j));
        }
        return msg;
    }
    return std::nullopt;
}

} // namespace io
} // namespace agent
} // namespace agentxx
