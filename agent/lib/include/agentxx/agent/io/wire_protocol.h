#pragma once

#include "agentxx/agent/config.h"
#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/io/agent_io_transport.h"
#include "utilxx_base/json.h"
#include "utilxx_base/json_view.h"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {
namespace io {

/// 双向 WS JSON 消息类型常量 (协议 v6)
/// - 约定: `{"type": "<msgType>", "reqId"?, "agentId"?, "sessionId"?, ...payload}`
/// - 请求必带 `reqId`, 必回一条 `reply`; 推送不带 `reqId`
struct MsgType {
    // ===== 连接级 (不带地址) =====
    inline static constexpr std::string_view Hello      = "hello";
    inline static constexpr std::string_view HelloAck   = "hello_ack";
    inline static constexpr std::string_view Reply      = "reply";
    inline static constexpr std::string_view ErrorMsg   = "error";
    inline static constexpr std::string_view LogMsg     = "log";
    /// 进程级广播订阅 (请求)
    inline static constexpr std::string_view BroadcastWatch = "broadcast_watch";
    /// 进程级广播值 (推送; 替换原先借用 plugin_data 的做法)
    inline static constexpr std::string_view BroadcastValue = "broadcast_value";
    /// 根清单变化 (推送)
    inline static constexpr std::string_view AgentList = "agent_list";
    /// 心跳 (WS 传输内部用, 不进入端点分发)
    inline static constexpr std::string_view Ping = "ping";
    inline static constexpr std::string_view Pong = "pong";

    // ===== 关注 (地址 agentId + sessionId) =====
    inline static constexpr std::string_view SessionFocus   = "session_focus";
    inline static constexpr std::string_view SessionUnfocus = "session_unfocus";

    // ===== agent 级 (地址 agentId) =====
    inline static constexpr std::string_view ListSessions           = "list_sessions";
    inline static constexpr std::string_view RenameSession          = "rename_session";
    inline static constexpr std::string_view ModelAdd               = "model_add";
    inline static constexpr std::string_view ModelRemove            = "model_remove";
    inline static constexpr std::string_view PermissionSet          = "permission_set";
    inline static constexpr std::string_view HostToolRegister       = "host_tool_register";
    inline static constexpr std::string_view HostToolUnregister     = "host_tool_unregister";
    inline static constexpr std::string_view PluginDataUp           = "plugin_data_up";
    inline static constexpr std::string_view GetAppendComponentInfo = "get_append_component_info";
    /// 模型清单 (推送)
    inline static constexpr std::string_view ModelList = "model_list";
    /// 权限状态 (推送)
    inline static constexpr std::string_view PermissionState = "permission_state";
    /// 根总线事件转发 (推送)
    inline static constexpr std::string_view PluginData = "plugin_data";

    // ===== 会话级 (地址 agentId + sessionId) =====
    inline static constexpr std::string_view UserInput            = "user_input";
    inline static constexpr std::string_view Cancel               = "cancel";
    inline static constexpr std::string_view SelectModel          = "select_model";
    inline static constexpr std::string_view InterruptResponse    = "interrupt_response";
    inline static constexpr std::string_view InterruptAndRunNext  = "interrupt_and_run_next";
    inline static constexpr std::string_view ClearMessageQueue    = "clear_message_queue";
    inline static constexpr std::string_view RemoveQueueItem      = "remove_queue_item";
    inline static constexpr std::string_view GetContext           = "get_context";
    inline static constexpr std::string_view CompactContext       = "compact_context";
    inline static constexpr std::string_view GetViewMessages      = "get_view_messages";
    inline static constexpr std::string_view ListDir              = "list_dir";
    inline static constexpr std::string_view DeltaMsg             = "delta";
    inline static constexpr std::string_view SyncMsg              = "sync";
    inline static constexpr std::string_view TurnResult           = "turn_result";
    inline static constexpr std::string_view ContextStats         = "context_stats";
    inline static constexpr std::string_view ModelInfo            = "model_info";
    inline static constexpr std::string_view MessageQueueUpdate   = "queue_update";
    inline static constexpr std::string_view InterruptRequest     = "interrupt_request";
    inline static constexpr std::string_view InterruptExpired     = "interrupt_expired";
    inline static constexpr std::string_view SessionTitle         = "session_title";
    inline static constexpr std::string_view AsyncWorks           = "async_works";

    // ===== 服务端发起的请求 =====
    inline static constexpr std::string_view HostToolCall = "host_tool_call";
};

/// 中断/取消原因 (供 BaseAgent 区分中断来源)
struct CloseReason {
    inline static constexpr std::string_view UserCancel         = "user_cancel";
    inline static constexpr std::string_view ClientDisconnected = "client_disconnected";
    inline static constexpr std::string_view Timeout            = "timeout";
};

// ---------------------------------------------------------------------------
// 请求/应答相关性 (reqId) 与地址字段
// ---------------------------------------------------------------------------

/// 写入请求/应答相关性字段: `reqId == 0` 时不写 (只有推送没有 reqId)
inline void putReqId(utilxx_base::Json& j, uint64_t reqId) {
    if (reqId != 0) {
        j["reqId"] = reqId;
    }
}

/// 读取请求/应答相关性字段 (缺字段 = 0)
inline uint64_t readReqId(const utilxx_base::Json& j) {
    return j.value("reqId", uint64_t{0});
}

/// 给已拼接好的 JSON 补上请求/应答相关性字段
/// - 只对带 `reqId` 成员的消息生效, 其余类型原样返回 (模板内 `if constexpr` 判断)
template <typename T>
inline utilxx_base::Json withReqId(utilxx_base::Json j, const T& msg) {
    if constexpr (requires { msg.reqId; }) {
        putReqId(j, static_cast<uint64_t>(msg.reqId));
    }
    return j;
}

/// 把 JSON 里的请求/应答相关性字段写回已解析的消息
/// - 只对带 `reqId` 成员的消息类型生效 (其余消息忽略)
inline void assignReqId(WireMessage& msg, uint64_t reqId) {
    if (reqId == 0) {
        return;
    }
    std::visit(
        [reqId](auto& m) {
            if constexpr (requires { m.reqId; }) {
                m.reqId = reqId;
            }
        },
        msg
    );
}

/// 写入地址字段 (空串不写; host 级消息两个都是空)
inline void
    putAddr(utilxx_base::Json& j, std::string_view agentId, std::string_view sessionId) {
    if (!agentId.empty()) {
        j["agentId"] = std::string{agentId};
    }
    if (!sessionId.empty()) {
        j["sessionId"] = std::string{sessionId};
    }
}

inline std::string readAgentId(const utilxx_base::Json& j) {
    return j.value("agentId", std::string{});
}

inline std::string readSessionId(const utilxx_base::Json& j) {
    return j.value("sessionId", std::string{});
}

// ---------------------------------------------------------------------------
// WireDelta <-> json
// ---------------------------------------------------------------------------

inline std::string_view deltaTypeToString(WireDelta::Type t) noexcept {
    using T = WireDelta::Type;
    switch (t) {
        case T::StreamBegin:
            return "stream_begin";
        case T::TextToken:
            return "text_token";
        case T::ThinkToken:
            return "thinking_token";
        case T::InsertMessage:
            return "insert_message";
        case T::UpdateMessage:
            return "update_message";
        case T::StreamEnd:
            return "stream_end";
        case T::TurnStart:
            return "turn_start";
        case T::TurnEnd:
            return "turn_end";
        case T::NodeStart:
            return "node_start";
        case T::NodeEnd:
            return "node_end";
        case T::MessageUITip:
            return "message_tip";
        case T::GenStatus:
            return "gen_status";
    }
    return "text_token";
}

/// 生成阶段 (GenStatus 的 genPhase 字段) <-> 字符串
inline std::string_view genPhaseToString(WireDelta::GenPhase p) noexcept {
    using P = WireDelta::GenPhase;
    switch (p) {
        case P::Waiting:
            return "waiting";
        case P::ToolCall:
            return "tool_call";
        case P::Done:
            return "done";
    }
    return "done";
}

inline WireDelta::GenPhase genPhaseFromString(std::string_view s) noexcept {
    using P = WireDelta::GenPhase;
    if (s == "waiting") {
        return P::Waiting;
    }
    if (s == "tool_call") {
        return P::ToolCall;
    }
    return P::Done;
}

inline std::optional<WireDelta::Type> deltaTypeFromString(std::string_view s) noexcept {
    using T = WireDelta::Type;
    if (s == "stream_begin") {
        return T::StreamBegin;
    }
    if (s == "text_token") {
        return T::TextToken;
    }
    if (s == "thinking_token") {
        return T::ThinkToken;
    }
    if (s == "insert_message") {
        return T::InsertMessage;
    }
    if (s == "update_message") {
        return T::UpdateMessage;
    }
    if (s == "stream_end") {
        return T::StreamEnd;
    }
    if (s == "turn_start") {
        return T::TurnStart;
    }
    if (s == "turn_end") {
        return T::TurnEnd;
    }
    if (s == "node_start") {
        return T::NodeStart;
    }
    if (s == "node_end") {
        return T::NodeEnd;
    }
    if (s == "message_tip") {
        return T::MessageUITip;
    }
    if (s == "gen_status") {
        return T::GenStatus;
    }
    return std::nullopt;
}

inline utilxx_base::Json deltaToJson(const WireDelta& d) {
    utilxx_base::Json j = utilxx_base::Json::object();
    j["type"]           = std::string(deltaTypeToString(d.type));
    putAddr(j, d.agentId, d.sessionId);
    j["seq"] = d.seq;
    if (!d.text.empty()) {
        j["text"] = d.text;
    }
    if (!d.msgId.empty()) {
        j["msgId"] = d.msgId;
    }
    // GenStatus 专用: ToolCall 阶段已解析出的工具名
    if (!d.toolName.empty()) {
        j["tool_name"] = d.toolName;
    }
    // GenStatus: 生成阶段 (占位提示)
    if (d.type == WireDelta::Type::GenStatus) {
        j["genPhase"] = std::string(genPhaseToString(d.genPhase));
    }
    // 运行时统计字段 (TurnStart/TurnEnd/StreamBegin 使用)
    if (d.startTimeMs > 0) {
        j["startTimeMs"] = d.startTimeMs;
    }
    if (d.durationMs > 0) {
        j["durationMs"] = d.durationMs;
    }
    if (d.tps > 0.0) {
        j["tps"] = d.tps;
    }
    if (!d.nodeName.empty()) {
        j["nodeName"] = d.nodeName;
    }
    // StreamBegin: 段角色与思考元数据
    if (d.type == WireDelta::Type::StreamBegin) {
        j["streamRole"] = std::string(viewMessageRoleToString(d.streamRole));
    }
    if (d.think) {
        utilxx_base::Json th = utilxx_base::Json::object();
        if (d.think->reasoningTokens > 0) {
            th["reasoning_tokens"] = d.think->reasoningTokens;
        }
        if (d.think->isEncrypted) {
            th["is_encrypted"] = true;
        }
        if (!th.empty()) {
            j["think"] = std::move(th);
        }
    }
    if (d.message) {
        j["message"] = d.message->toJson();
    }
    // MessageUITip: 提示级别
    if (d.type == WireDelta::Type::MessageUITip) {
        switch (d.tipType) {
            case WireDelta::TipType::Warning:
                j["tipType"] = "warning";
                break;
            case WireDelta::TipType::Error:
                j["tipType"] = "error";
                break;
            default:
                j["tipType"] = "info";
                break;
        }
    }
    return j;
}

inline std::optional<WireDelta> deltaFromJson(const utilxx_base::Json& j) {
    if (!j.is_object()) {
        return std::nullopt;
    }
    auto typeOpt = deltaTypeFromString(j.value("type", std::string{}));
    if (!typeOpt.has_value()) {
        return std::nullopt;
    }
    WireDelta d;
    d.type        = typeOpt.value();
    d.agentId     = readAgentId(j);
    d.sessionId   = readSessionId(j);
    d.seq         = j.value("seq", uint64_t{0});
    d.text        = j.value("text", std::string{});
    d.msgId       = j.value("msgId", std::string{});
    d.toolName    = j.value("tool_name", std::string{});
    d.startTimeMs = j.value("startTimeMs", int64_t{0});
    d.durationMs  = j.value("durationMs", int64_t{0});
    d.tps         = j.value("tps", 0.0);
    d.nodeName    = j.value("nodeName", std::string{});
    if (j.contains("think") && j["think"].is_object()) {
        ViewMessage::ThinkData th;
        th.reasoningTokens = j["think"].value("reasoning_tokens", 0);
        th.isEncrypted     = j["think"].value("is_encrypted", false);
        d.think            = std::move(th);
    }
    if (j.contains("message") && j["message"].is_object()) {
        d.message = std::make_shared<ViewMessage>(ViewMessage::fromJson(j["message"]));
    }
    if (d.type == WireDelta::Type::MessageUITip) {
        const auto tip = j.value("tipType", std::string{"info"});
        if (tip == "warning") {
            d.tipType = WireDelta::TipType::Warning;
        } else if (tip == "error") {
            d.tipType = WireDelta::TipType::Error;
        } else {
            d.tipType = WireDelta::TipType::Info;
        }
    }
    if (d.type == WireDelta::Type::GenStatus) {
        d.genPhase = genPhaseFromString(j.value("genPhase", std::string{"done"}));
    }
    if (d.type == WireDelta::Type::StreamBegin) {
        if (auto role = viewMessageRoleFromString(j.value("streamRole", std::string{}))) {
            d.streamRole = *role;
        }
    }
    return d;
}

// ---------------------------------------------------------------------------
// WireSyncPayload <-> json
// ---------------------------------------------------------------------------

inline utilxx_base::Json messageQueueItemToJson(const MessageQueueItem& item) {
    utilxx_base::Json j = {
        {"id",          item.id         },
        {"text",        item.text       },
        {"createdAtMs", item.createdAtMs},
    };
    if (!item.model.empty()) {
        j["model"] = item.model;
    }
    if (!item.delivery.empty()) {
        j["delivery"] = item.delivery;
    }
    if (item.recovered) {
        j["recovered"] = true;
    }
    if (!item.attachments.empty()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& att : item.attachments) {
            arr.push_back(att.toJson());
        }
        j["attachments"] = std::move(arr);
    }
    return j;
}

inline MessageQueueItem messageQueueItemFromJson(const utilxx_base::Json& j) {
    MessageQueueItem item;
    item.id          = j.value("id", std::string{});
    item.text        = j.value("text", std::string{});
    item.model       = j.value("model", std::string{});
    item.createdAtMs = j.value("createdAtMs", int64_t{0});
    item.delivery    = j.value("delivery", std::string{});
    item.recovered   = j.value("recovered", false);
    if (j.contains("attachments") && j["attachments"].is_array()) {
        for (const auto& att : j["attachments"]) {
            item.attachments.push_back(MediaAttachment::fromJson(att));
        }
    }
    return item;
}

inline utilxx_base::Json syncToJson(const WireSyncPayload& p) {
    utilxx_base::Json j = utilxx_base::Json::object();
    j["fromIndex"]      = p.fromIndex;
    putAddr(j, p.agentId, p.sessionId);
    // 快照对应的服务端增量序号 (0 = 未提供): 客户端据此重置去重用的序号
    j["deltaSeq"] = p.deltaSeq;
    // 历史分页元数据 (尾窗同步时 fromIndex>0 / totalMessages>0)
    j["totalMessages"] = p.totalMessages;
    // 展示历史序号: lastViewSeq = 本快照最后一条消息的持久化序号,
    // 客户端记录后在 session_focus 里回传 (afterViewSeq) 请求增量补拉
    j["lastViewSeq"] = p.lastViewSeq;
    if (p.incremental) {
        j["incremental"] = true;
    }
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& vm : p.messages) {
        arr.push_back(vm.toJson());
    }
    j["messages"] = std::move(arr);
    if (!p.messageQueue.empty()) {
        utilxx_base::Json qArr = utilxx_base::Json::array();
        for (const auto& item : p.messageQueue) {
            qArr.push_back(messageQueueItemToJson(item));
        }
        j["message_queue"] = std::move(qArr);
    }
    if (!p.queueState.empty()) {
        j["queue_state"] = p.queueState;
    }
    // 进行中的流式消息 (直播槽): 只供中途接入/重连的客户端补齐半截内容
    if (p.streaming.has_value()) {
        j["streaming"] = p.streaming->toJson();
    }
    return j;
}

inline std::optional<WireSyncPayload> syncFromJson(const utilxx_base::Json& j) {
    if (!j.is_object()) {
        return std::nullopt;
    }
    WireSyncPayload p;
    p.fromIndex     = j.value("fromIndex", uint64_t{0});
    p.totalMessages = j.value("totalMessages", uint64_t{0});
    p.deltaSeq      = j.value("deltaSeq", uint64_t{0});
    p.lastViewSeq   = j.value("lastViewSeq", uint64_t{0});
    p.agentId       = readAgentId(j);
    p.sessionId     = readSessionId(j);
    p.incremental   = j.value("incremental", false);
    auto msgs       = j.value("messages", utilxx_base::Json::array());
    if (msgs.is_array()) {
        for (const auto& m : msgs) {
            p.messages.push_back(ViewMessage::fromJson(m));
        }
    }
    if (j.contains("message_queue") && j["message_queue"].is_array()) {
        for (const auto& qm : j["message_queue"]) {
            p.messageQueue.push_back(messageQueueItemFromJson(qm));
        }
    }
    p.queueState = j.value("queue_state", std::string{});
    if (j.contains("streaming") && j["streaming"].is_object()) {
        auto streaming = ViewMessage::fromJson(j["streaming"]);
        if (!streaming.id.empty()) {
            p.streaming = std::move(streaming);
        }
    }
    return p;
}

// ---------------------------------------------------------------------------
// 其它值类型 <-> json
// ---------------------------------------------------------------------------

inline utilxx_base::Json appendComponentNotificationToJson(const AppendComponentNotification& n) {
    const char* type = "mcp";
    switch (n.type) {
        case AppendComponentNotification::Type::Skill:
            type = "skill";
            break;
        case AppendComponentNotification::Type::Memory:
            type = "memory";
            break;
        case AppendComponentNotification::Type::Plugin:
            type = "plugin";
            break;
        case AppendComponentNotification::Type::Mcp:
        default:
            break;
    }
    utilxx_base::Json j = {
        {"type",    type      },
        {"name",    n.name    },
        {"success", n.success },
    };
    if (!n.errorMessage.empty()) {
        j["error"] = n.errorMessage;
    }
    return j;
}

inline AppendComponentNotification appendComponentNotificationFromJson(const utilxx_base::Json& j) {
    AppendComponentNotification n;
    n.name = j.value("name", std::string{});
    const auto t = j.value("type", std::string{"mcp"});
    if (t == "skill") {
        n.type = AppendComponentNotification::Type::Skill;
    } else if (t == "memory") {
        n.type = AppendComponentNotification::Type::Memory;
    } else if (t == "plugin") {
        n.type = AppendComponentNotification::Type::Plugin;
    } else {
        n.type = AppendComponentNotification::Type::Mcp;
    }
    n.success      = j.value("success", true);
    n.errorMessage = j.value("error", std::string{});
    return n;
}

inline utilxx_base::Json sessionInfoToJson(const SessionInfo& s) {
    utilxx_base::Json j = {
        {"sessionId",    s.sessionId   },
        {"title",        s.title       },
        {"lastActiveMs", s.lastActiveMs},
    };
    if (s.storeBytes > 0) {
        j["storeBytes"] = s.storeBytes;
    }
    if (!s.snippet.empty()) {
        j["snippet"] = s.snippet;
    }
    return j;
}

inline SessionInfo sessionInfoFromJson(const utilxx_base::Json& j) {
    SessionInfo s;
    s.sessionId    = j.value("sessionId", std::string{});
    s.title        = j.value("title", std::string{});
    s.lastActiveMs = j.value("lastActiveMs", int64_t{0});
    s.storeBytes   = j.value("storeBytes", uint64_t{0});
    s.snippet      = j.value("snippet", std::string{});
    return s;
}

inline utilxx_base::Json wireDirEntryToJson(const WireDirEntry& e) {
    const char* media = "image";
    switch (e.mediaType) {
        case MediaType::Audio:
            media = "audio";
            break;
        case MediaType::Video:
            media = "video";
            break;
        default:
            break;
    }
    return utilxx_base::Json{
        {"name",      e.name     },
        {"fullPath",  e.fullPath },
        {"sizeBytes", e.sizeBytes},
        {"isDir",     e.isDir    },
        {"supported", e.supported},
        {"mediaType", media      },
    };
}

inline WireDirEntry wireDirEntryFromJson(const utilxx_base::Json& j) {
    WireDirEntry e;
    e.name      = j.value("name", std::string{});
    e.fullPath  = j.value("fullPath", std::string{});
    e.sizeBytes = j.value("sizeBytes", uint64_t{0});
    e.isDir     = j.value("isDir", false);
    e.supported = j.value("supported", true);
    const auto media = j.value("mediaType", std::string{"image"});
    if (media == "audio") {
        e.mediaType = MediaType::Audio;
    } else if (media == "video") {
        e.mediaType = MediaType::Video;
    } else {
        e.mediaType = MediaType::Image;
    }
    return e;
}

inline utilxx_base::Json hostToolInfoToJson(const WireHostToolInfo& t) {
    utilxx_base::Json j = {
        {"name",        t.name       },
        {"description", t.description},
    };
    if (t.inputSchema.is_object() && !t.inputSchema.empty()) {
        j["inputSchema"] = t.inputSchema;
    }
    if (t.timeoutSec != 0) {
        j["timeoutSec"] = t.timeoutSec;
    }
    if (t.maxConcurrent != 0) {
        j["maxConcurrent"] = t.maxConcurrent;
    }
    return j;
}

inline WireHostToolInfo hostToolInfoFromJson(const utilxx_base::Json& j) {
    WireHostToolInfo t;
    t.name        = j.value("name", std::string{});
    t.description = j.value("description", std::string{});
    if (j.contains("inputSchema")) {
        t.inputSchema = j["inputSchema"];
    }
    t.timeoutSec    = static_cast<uint32_t>(j.value("timeoutSec", uint64_t{0}));
    t.maxConcurrent = static_cast<uint32_t>(j.value("maxConcurrent", uint64_t{0}));
    return t;
}

inline utilxx_base::Json modelCapabilityInfoToJson(const ModelCapabilityInfo& c) {
    return utilxx_base::Json{
        {"name",        c.name      },
        {"image_input", c.imageInput},
        {"audio_input", c.audioInput},
        {"video_input", c.videoInput},
    };
}

inline ModelCapabilityInfo modelCapabilityInfoFromJson(const utilxx_base::Json& j) {
    ModelCapabilityInfo c;
    c.name       = j.value("name", std::string{});
    c.imageInput = j.value("image_input", false);
    c.audioInput = j.value("audio_input", false);
    c.videoInput = j.value("video_input", false);
    return c;
}

inline utilxx_base::Json asyncWorkItemToJson(const WireAsyncWorkItem& w) {
    return utilxx_base::Json{
        {"id",         w.id        },
        {"kind",       w.kind      },
        {"name",       w.name      },
        {"state",      w.state     },
        {"elapsedMs",  w.elapsedMs },
        {"queueAhead", w.queueAhead},
    };
}

inline WireAsyncWorkItem asyncWorkItemFromJson(const utilxx_base::Json& j) {
    WireAsyncWorkItem w;
    w.id         = j.value("id", std::string{});
    w.kind       = j.value("kind", std::string{});
    w.name       = j.value("name", std::string{});
    w.state      = j.value("state", std::string{});
    w.elapsedMs  = j.value("elapsedMs", int64_t{0});
    w.queueAhead = static_cast<int32_t>(j.value("queueAhead", int64_t{0}));
    return w;
}

inline utilxx_base::Json wireAgentInfoToJson(const WireAgentInfo& a) {
    utilxx_base::Json j = {
        {"agentId", a.agentId},
        {"name",    a.name   },
        {"primary", a.primary},
    };
    if (!a.owner.empty()) {
        j["owner"] = a.owner;
    }
    return j;
}

inline WireAgentInfo wireAgentInfoFromJson(const utilxx_base::Json& j) {
    WireAgentInfo a;
    a.agentId = j.value("agentId", std::string{});
    a.name    = j.value("name", std::string{});
    a.owner   = j.value("owner", std::string{});
    a.primary = j.value("primary", false);
    return a;
}

inline utilxx_base::Json wirePluginInfoToJson(const WirePluginInfo& p) {
    utilxx_base::Json j = {
        {"name",    p.name   },
        {"version", p.version},
    };
    if (!p.interfaces.empty()) {
        j["interfaces"] = p.interfaces;
    }
    return j;
}

inline WirePluginInfo wirePluginInfoFromJson(const utilxx_base::Json& j) {
    WirePluginInfo p;
    p.name       = j.value("name", std::string{});
    p.version    = j.value("version", std::string{});
    p.interfaces = utilxx_base::jsonGetStringArray(j, "interfaces");
    return p;
}

// ---------------------------------------------------------------------------
// 应答数据 (WireReply.data) <-> json
// ---------------------------------------------------------------------------

inline utilxx_base::Json replyDataFocusToJson(const WireDataFocus& d) {
    utilxx_base::Json j = utilxx_base::Json::object();
    if (!d.workDir.empty()) {
        j["workDir"] = d.workDir;
    }
    j["title"] = d.title;
    return j;
}

inline WireDataFocus replyDataFocusFromJson(const utilxx_base::Json& j) {
    WireDataFocus d;
    d.workDir = j.value("workDir", std::string{});
    d.title   = j.value("title", std::string{});
    return d;
}

inline utilxx_base::Json replyDataUserInputToJson(const WireDataUserInput& d) {
    utilxx_base::Json j = {
        {"status",   d.status  },
        {"delivery", d.delivery},
    };
    if (!d.itemId.empty()) {
        j["itemId"] = d.itemId;
    }
    if (!d.reason.empty()) {
        j["reason"] = d.reason;
    }
    if (!d.detail.empty()) {
        j["detail"] = d.detail;
    }
    return j;
}

inline WireDataUserInput replyDataUserInputFromJson(const utilxx_base::Json& j) {
    WireDataUserInput d;
    d.status   = j.value("status", std::string{});
    d.delivery = j.value("delivery", std::string{});
    d.itemId   = j.value("itemId", std::string{});
    d.reason   = j.value("reason", std::string{});
    d.detail   = j.value("detail", std::string{});
    return d;
}

inline utilxx_base::Json replyDataModelToJson(const WireDataModel& d) {
    return utilxx_base::Json{{"model", d.model}};
}

inline WireDataModel replyDataModelFromJson(const utilxx_base::Json& j) {
    return WireDataModel{j.value("model", std::string{})};
}

inline utilxx_base::Json replyDataTitleToJson(const WireDataTitle& d) {
    return utilxx_base::Json{{"title", d.title}};
}

inline WireDataTitle replyDataTitleFromJson(const utilxx_base::Json& j) {
    return WireDataTitle{j.value("title", std::string{})};
}

inline utilxx_base::Json replyDataNameToJson(const WireDataName& d) {
    return utilxx_base::Json{{"name", d.name}};
}

inline WireDataName replyDataNameFromJson(const utilxx_base::Json& j) {
    return WireDataName{j.value("name", std::string{})};
}

inline utilxx_base::Json replyDataPermissionToJson(const WireDataPermission& d) {
    return utilxx_base::Json{{"fullAuth", d.fullAuth}};
}

inline WireDataPermission replyDataPermissionFromJson(const utilxx_base::Json& j) {
    return WireDataPermission{j.value("fullAuth", false)};
}

inline utilxx_base::Json replyDataSessionListToJson(const WireDataSessionList& d) {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& s : d.sessions) {
        arr.push_back(sessionInfoToJson(s));
    }
    return utilxx_base::Json{
        {"sessions",   std::move(arr)},
        {"totalCount", d.totalCount  },
        {"hasMore",    d.hasMore     },
        {"totalBytes", d.totalBytes  },
    };
}

inline WireDataSessionList replyDataSessionListFromJson(const utilxx_base::Json& j) {
    WireDataSessionList d;
    if (j.contains("sessions") && j["sessions"].is_array()) {
        for (const auto& s : j["sessions"]) {
            d.sessions.push_back(sessionInfoFromJson(s));
        }
    }
    d.totalCount = j.value("totalCount", uint64_t{0});
    d.hasMore    = j.value("hasMore", false);
    d.totalBytes = j.value("totalBytes", uint64_t{0});
    return d;
}

inline utilxx_base::Json replyDataHostToolRegisterToJson(const WireDataHostToolRegister& d) {
    utilxx_base::Json failed = utilxx_base::Json::array();
    for (const auto& f : d.failed) {
        failed.push_back(utilxx_base::Json{{"name", f.name}, {"error", f.error}});
    }
    return utilxx_base::Json{
        {"registered", d.registered},
        {"failed",     std::move(failed)},
    };
}

inline WireDataHostToolRegister replyDataHostToolRegisterFromJson(const utilxx_base::Json& j) {
    WireDataHostToolRegister d;
    if (j.contains("registered") && j["registered"].is_array()) {
        for (const auto& n : j["registered"]) {
            if (n.is_string()) {
                d.registered.push_back(n.get<std::string>());
            }
        }
    }
    if (j.contains("failed") && j["failed"].is_array()) {
        for (const auto& f : j["failed"]) {
            WireDataHostToolRegister::Failed item;
            item.name  = f.value("name", std::string{});
            item.error = f.value("error", std::string{});
            d.failed.push_back(std::move(item));
        }
    }
    return d;
}

inline utilxx_base::Json replyDataHostToolUnregisterToJson(const WireDataHostToolUnregister& d) {
    return utilxx_base::Json{{"removed", d.removed}};
}

inline WireDataHostToolUnregister replyDataHostToolUnregisterFromJson(const utilxx_base::Json& j) {
    WireDataHostToolUnregister d;
    if (j.contains("removed") && j["removed"].is_array()) {
        for (const auto& n : j["removed"]) {
            if (n.is_string()) {
                d.removed.push_back(n.get<std::string>());
            }
        }
    }
    return d;
}

inline utilxx_base::Json replyDataAppendComponentsToJson(const WireDataAppendComponents& d) {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& n : d.notifications) {
        arr.push_back(appendComponentNotificationToJson(n));
    }
    return utilxx_base::Json{{"notifications", std::move(arr)}};
}

inline WireDataAppendComponents replyDataAppendComponentsFromJson(const utilxx_base::Json& j) {
    WireDataAppendComponents d;
    if (j.contains("notifications") && j["notifications"].is_array()) {
        for (const auto& n : j["notifications"]) {
            d.notifications.push_back(appendComponentNotificationFromJson(n));
        }
    }
    return d;
}

inline utilxx_base::Json replyDataContextMessagesToJson(const WireDataContextMessages& d) {
    utilxx_base::Json j = utilxx_base::Json::object();
    j["messages"]       = d.messages.is_null() ? utilxx_base::Json::array() : d.messages;
    return j;
}

inline WireDataContextMessages replyDataContextMessagesFromJson(const utilxx_base::Json& j) {
    WireDataContextMessages d;
    d.messages = j.value("messages", utilxx_base::Json::array());
    return d;
}

inline utilxx_base::Json replyDataViewMessagesToJson(const WireDataViewMessages& d) {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& m : d.messages) {
        arr.push_back(m.toJson());
    }
    return utilxx_base::Json{
        {"startIndex", d.startIndex},
        {"totalCount", d.totalCount},
        {"messages",   std::move(arr)},
    };
}

inline WireDataViewMessages replyDataViewMessagesFromJson(const utilxx_base::Json& j) {
    WireDataViewMessages d;
    d.startIndex = j.value("startIndex", uint64_t{0});
    d.totalCount = j.value("totalCount", uint64_t{0});
    if (j.contains("messages") && j["messages"].is_array()) {
        for (const auto& m : j["messages"]) {
            d.messages.push_back(ViewMessage::fromJson(m));
        }
    }
    return d;
}

inline utilxx_base::Json replyDataListDirToJson(const WireDataListDir& d) {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& e : d.entries) {
        arr.push_back(wireDirEntryToJson(e));
    }
    return utilxx_base::Json{
        {"currentDir", d.currentDir},
        {"parentDir",  d.parentDir },
        {"entries",    std::move(arr)},
    };
}

inline WireDataListDir replyDataListDirFromJson(const utilxx_base::Json& j) {
    WireDataListDir d;
    d.currentDir = j.value("currentDir", std::string{});
    d.parentDir  = j.value("parentDir", std::string{});
    if (j.contains("entries") && j["entries"].is_array()) {
        for (const auto& e : j["entries"]) {
            d.entries.push_back(wireDirEntryFromJson(e));
        }
    }
    return d;
}

inline utilxx_base::Json replyDataHostToolResultToJson(const WireDataHostToolResult& d) {
    utilxx_base::Json j = utilxx_base::Json::object();
    j["result"]         = d.result.is_null() ? utilxx_base::Json::object() : d.result;
    return j;
}

inline WireDataHostToolResult replyDataHostToolResultFromJson(const utilxx_base::Json& j) {
    WireDataHostToolResult d;
    if (j.contains("result")) {
        d.result = j["result"];
    }
    return d;
}

// ---------------------------------------------------------------------------
// 模型配置 <-> 新增模型请求 (`model_add`)
// ---------------------------------------------------------------------------

/// 模型配置 + 会话地址 → 线消息 `model_add` (客户端表单取值)
inline WireModelAdd
    modelAddOfConfig(std::string_view agentId, std::string_view sessionId, const ModelConfig& mc) {
    WireModelAdd m;
    m.agentId                  = std::string{agentId};
    m.sessionId                = std::string{sessionId};
    m.name                     = mc.name;
    m.modelType                = mc.type;
    m.baseUrl                  = mc.baseUrl;
    m.apiPath                  = mc.apiPath;
    m.apiKey                   = mc.apiKey;
    m.modelName                = mc.modelName;
    m.modelContextMaxToken     = mc.modelContextMaxToken;
    m.maxConcurrentConnections = mc.maxConcurrentConnections;
    m.connectTimeoutSeconds    = mc.connectTimeoutSeconds;
    m.readChunkTimeoutSeconds  = mc.readChunkTimeoutSeconds;
    m.sslVerify = mc.sslVerify.has_value() ? (*mc.sslVerify ? int8_t{1} : int8_t{0}) : int8_t{-1};
    m.sendThinking            = mc.sendThinking;
    m.requestReasoningSummary = mc.requestReasoningSummary;
    m.imageInput              = mc.imageInput;
    m.audioInput              = mc.audioInput;
    m.videoInput              = mc.videoInput;
    m.extraApiConfig          = mc.extraConfig;
    if (!mc.extraHeaders.empty()) {
        utilxx_base::Json headers = utilxx_base::Json::object();
        for (const auto& [k, v] : mc.extraHeaders) {
            headers[k] = v;
        }
        m.extraHeaders = std::move(headers);
    }
    return m;
}

/// FFI 参数对象 → 新增模型请求 (`model_add`)
/// - 地址与 reqId 由调用方补 (本函数不填)
WireModelAdd modelAddFromJson(const utilxx_base::Json& j);

/// 线消息 → 模型配置 (服务端校验/注册/写盘前的取值; 空值按默认值补齐)
inline ModelConfig modelConfigOfModelAdd(const WireModelAdd& m) {
    ModelConfig mc;
    mc.name                     = m.name;
    mc.type                     = m.modelType.empty() ? std::string{"openai"} : m.modelType;
    mc.baseUrl                  = m.baseUrl;
    mc.apiPath                  = m.apiPath;
    mc.apiKey                   = m.apiKey.empty() ? std::string{"EMPTY"} : m.apiKey;
    mc.modelName                = m.modelName;
    mc.modelContextMaxToken     = static_cast<size_t>(m.modelContextMaxToken);
    mc.maxConcurrentConnections = static_cast<size_t>(m.maxConcurrentConnections);
    mc.connectTimeoutSeconds    = m.connectTimeoutSeconds;
    mc.readChunkTimeoutSeconds  = m.readChunkTimeoutSeconds;
    if (m.sslVerify == 0 || m.sslVerify == 1) {
        mc.sslVerify = (m.sslVerify == 1);
    }
    mc.sendThinking            = m.sendThinking;
    mc.requestReasoningSummary = m.requestReasoningSummary;
    mc.imageInput              = m.imageInput;
    mc.audioInput              = m.audioInput;
    mc.videoInput              = m.videoInput;
    mc.extraConfig             = m.extraApiConfig;
    if (m.extraHeaders.is_object()) {
        for (const auto& [k, v] : m.extraHeaders.items()) {
            if (v.is_string()) {
                mc.extraHeaders[k] = v.get<std::string>();
            }
        }
    }
    return mc;
}

// ---------------------------------------------------------------------------
// 统一的 toJson / fromJson 声明 (实现在 wire_protocol.cpp)
// ---------------------------------------------------------------------------

utilxx_base::Json toJson(const WireHello& msg);
WireHello         helloFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireHelloAck& msg);
WireHelloAck      helloAckFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireReply& msg);
WireReply         replyFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireError& msg);
WireError         errorFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireLog& msg);
WireLog           logFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireBroadcastWatch& msg);
WireBroadcastWatch broadcastWatchFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireBroadcastValue& msg);
WireBroadcastValue broadcastValueFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireAgentList& msg);
WireAgentList     agentListFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireSessionFocus& msg);
WireSessionFocus  sessionFocusFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireSessionUnfocus& msg);
WireSessionUnfocus sessionUnfocusFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireListSessions& msg);
WireListSessions  listSessionsFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireRenameSession& msg);
WireRenameSession renameSessionFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireModelAdd& msg);
WireModelAdd      modelAddFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireModelRemove& msg);
WireModelRemove   modelRemoveFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WirePermissionSet& msg);
WirePermissionSet permissionSetFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireHostToolRegister& msg);
WireHostToolRegister hostToolRegisterFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireHostToolUnregister& msg);
WireHostToolUnregister hostToolUnregisterFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireHostToolCall& msg);
WireHostToolCall  hostToolCallFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WirePluginDataUp& msg);
WirePluginDataUp  pluginDataUpFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireGetAppendComponentInfo& msg);
WireGetAppendComponentInfo getAppendComponentInfoFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireModelList& msg);
WireModelList     modelListFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WirePermissionState& msg);
WirePermissionState permissionStateFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WirePluginData& msg);
WirePluginData    pluginDataFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireUserInput& msg);
WireUserInput     userInputFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireCancel& msg);
WireCancel        cancelFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireSelectModel& msg);
WireSelectModel   selectModelFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireInterruptRequest& msg);
WireInterruptRequest interruptRequestFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireInterruptResponse& msg);
WireInterruptResponse interruptResponseFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireInterruptExpired& msg);
WireInterruptExpired interruptExpiredFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireDelta& msg);
std::optional<WireDelta> deltaMsgFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireSyncPayload& msg);
std::optional<WireSyncPayload> syncMsgFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireTurnResult& msg);
WireTurnResult    turnResultFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireContextStats& msg);
WireContextStats  contextStatsFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireModelInfo& msg);
WireModelInfo     modelInfoFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireMessageQueueUpdate& msg);
WireMessageQueueUpdate messageQueueUpdateFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireSessionTitle& msg);
WireSessionTitle  sessionTitleFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireAsyncWorks& msg);
WireAsyncWorks    asyncWorksFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireCompactContext& msg);
WireCompactContext compactContextFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireGetContext& msg);
WireGetContext    getContextFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireClearMessageQueue& msg);
WireClearMessageQueue clearMessageQueueFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireRemoveQueueItem& msg);
WireRemoveQueueItem removeQueueItemFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireInterruptAndRunNext& msg);
WireInterruptAndRunNext interruptAndRunNextFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireGetViewMessages& msg);
WireGetViewMessages getViewMessagesFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireListDir& msg);
WireListDir       listDirFromJson(const utilxx_base::Json& j);

/// 心跳请求 (WS 传输内部用, 不进端点分发)
inline utilxx_base::Json makePing(int64_t t) {
    return utilxx_base::Json{
        {"type", MsgType::Ping},
        {"t",    t            },
    };
}

/// 心跳应答 (对端回给 ping 的那一条)
inline utilxx_base::Json makePong(int64_t t) {
    return utilxx_base::Json{
        {"type", MsgType::Pong},
        {"t",    t            },
    };
}

/// 取 JSON 帧的 type 字段 (缺失/非法返回空串)
inline std::string msgType(const utilxx_base::Json& j) {
    return j.value("type", std::string{});
}

/// 高频路由: JsonView 零拷贝提取 type (ws_io_transport 收包路径先命中再物化)
inline std::string msgTypeView(const utilxx_base::JsonView& jv) {
    if (!jv.is_object()) {
        return {};
    }
    auto v = jv["type"];
    if (!v.valid() || !v.is_string()) {
        return {};
    }
    try {
        return std::string(v.get_string_view());
    } catch (...) {
        return {};
    }
}

/// 统一序列化为 JSON 字符串
std::string serialize(const WireMessage& msg);

/// 统一从 JSON 字符串反序列化为 WireMessage
std::optional<WireMessage> deserialize(std::string_view jsonText);

} // namespace io
} // namespace agent
} // namespace agentxx
