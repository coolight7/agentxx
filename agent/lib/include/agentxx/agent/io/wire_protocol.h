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

/// 双向 WS JSON 消息类型常量
/// - 约定: {"type": "<msgType>", "id": <opt requestId>, "sessionId": <sessionId>, ...payload}
struct MsgType { // ===== Client -> Server =====
    inline static constexpr std::string_view Hello                  = "hello";
    inline static constexpr std::string_view UserInput              = "user_input";
    inline static constexpr std::string_view InterruptResponse      = "interrupt_response";
    inline static constexpr std::string_view Cancel                 = "cancel";
    inline static constexpr std::string_view SelectModel            = "select_model";
    inline static constexpr std::string_view GetModel               = "get_model";
    inline static constexpr std::string_view GetAppendComponentInfo = "get_append_component_info";
    inline static constexpr std::string_view Ping                   = "ping";
    /// 客户端要 / 不要 agent 端广播的当前值与后续更新 (按需代理)
    inline static constexpr std::string_view BroadcastWatch = "broadcast_watch";
    /// 客户端请求压缩当前会话上下文
    inline static constexpr std::string_view CompactContext = "compact_context";
    /// 客户端请求持久化会话列表 (会话选择弹窗数据源)
    inline static constexpr std::string_view ListSessions = "list_sessions";
    /// 客户端请求切换当前连接的会话 (重新绑定 sessionId 并回推历史)
    inline static constexpr std::string_view SwitchSession = "switch_session";
    /// 客户端请求清空消息队列
    inline static constexpr std::string_view ClearMessageQueue = "clear_message_queue";
    /// 客户端请求删除单条排队消息
    inline static constexpr std::string_view RemoveQueueItem = "remove_queue_item";
    /// 客户端请求打断当前会话并立即执行队列首条 (insert 按钮)
    inline static constexpr std::string_view InterruptAndRunNext = "interrupt_and_run_next";
    /// 客户端请求 viewMessages 历史分页 (恢复长会话时初始仅同步末尾窗口,
    /// 用户向上滚动时按页拉取更早历史; 见 WireGetViewMessages)
    inline static constexpr std::string_view GetViewMessages = "get_view_messages";
    /// 客户端请求列举服务端目录 (用于跨设备附件选择)
    inline static constexpr std::string_view ListDir = "list_dir";
    /// 客户端查询当前权限状态 (完全授权 / 询问) —— 界面提示用
    inline static constexpr std::string_view GetPermissionState = "get_permission_state";
    /// 客户端切换"完全授权所有权限"状态
    inline static constexpr std::string_view SetFullAuth = "set_full_auth";
    /// 客户端新增模型配置 (TUI 选择模型弹窗的"添加模型配置")
    inline static constexpr std::string_view AddModel = "add_model";

    /// 客户端重命名会话 (会话标题 + 检索入口)
    inline static constexpr std::string_view RenameSession = "rename_session";
    /// 客户端查询当前会话上下文 (服务端回 ContextMessages)
    inline static constexpr std::string_view GetContext = "get_context";
    /// 客户端请求删除模型配置 (服务端回 RemoveModelResult)
    inline static constexpr std::string_view RemoveModel = "remove_model";

    // ===== Server -> Client =====
    inline static constexpr std::string_view HelloAck         = "hello_ack";
    inline static constexpr std::string_view DeltaMsg         = "delta";
    inline static constexpr std::string_view SyncMsg          = "sync";
    inline static constexpr std::string_view InterruptRequest = "interrupt_request";
    /// 服务端通知中断已过期 (超时/会话取消): 客户端应将对应未操作的中断消息标记为过期
    inline static constexpr std::string_view InterruptExpired    = "interrupt_expired";
    inline static constexpr std::string_view TurnResult          = "turn_result";
    inline static constexpr std::string_view ContextStats        = "context_stats";
    inline static constexpr std::string_view ErrorMsg            = "error";
    inline static constexpr std::string_view LogMsg              = "log";
    inline static constexpr std::string_view ModelInfo           = "model_info";
    inline static constexpr std::string_view AppendComponentInfo = "append_component_info";
    inline static constexpr std::string_view ContextMessages     = "context_messages";
    /// 服务端持久化会话列表响应 (ListSessions 的结果)
    inline static constexpr std::string_view SessionList = "session_list";
    inline static constexpr std::string_view Pong        = "pong";
    /// 服务端插件事件转发 (WirePluginData: 总线主题 + JSON 载荷)
    inline static constexpr std::string_view PluginData = "plugin_data";
    /// client 插件事件上行 (WirePluginDataUp: 总线主题 + JSON 载荷;
    /// 服务端把同一个主题发布到 agent 事件总线)
    inline static constexpr std::string_view PluginDataUp = "plugin_data_up";
    /// 服务端消息队列同步 (WireMessageQueueUpdate: 会话 ID + 排队消息列表)
    inline static constexpr std::string_view MessageQueueUpdate = "message_queue_update";
    /// 服务端 viewMessages 历史分页响应 (WireViewMessagesPage)
    inline static constexpr std::string_view ViewMessagesPage = "view_messages_page";
    /// 服务端列举目录响应
    inline static constexpr std::string_view ListDirResult = "list_dir_result";
    /// 服务端权限状态 (查询响应 / 切换后广播)
    inline static constexpr std::string_view PermissionState = "permission_state";
    /// 服务端新增模型配置的结果 (AddModel 应答; 失败时 error 为给用户看的原因)
    inline static constexpr std::string_view AddModelResult = "add_model_result";
    /// 服务端输入受理应答 (仅当 user_input 携带 requestId > 0 时回复)
    inline static constexpr std::string_view InputAck = "input_ack";
    /// 服务端会话重命名结果 (RenameSession 应答)
    inline static constexpr std::string_view RenameSessionResult = "rename_session_result";
    /// 服务端删除模型配置的结果 (RemoveModel 应答)
    inline static constexpr std::string_view RemoveModelResult = "remove_model_result";
    /// 客户端注册 host tool
    inline static constexpr std::string_view HostToolRegister = "host_tool_register";
    /// 客户端注销 host tool
    inline static constexpr std::string_view HostToolUnregister = "host_tool_unregister";
    /// 服务端调用 host tool
    inline static constexpr std::string_view HostToolCall = "host_tool_call";
    /// 客户端返回 host tool 执行结果
    inline static constexpr std::string_view HostToolResult = "host_tool_result";
    /// 服务端命令类请求的通用应答 ([WireAck])
    inline static constexpr std::string_view Ack = "ack";
};

/// 中断/取消原因 (供 BaseAgent 区分中断来源)
struct CloseReason {
    inline static constexpr std::string_view UserCancel         = "user_cancel";
    inline static constexpr std::string_view ClientDisconnected = "client_disconnected";
    inline static constexpr std::string_view Timeout            = "timeout";
};

// ---------------------------------------------------------------------------
// 请求/应答相关性 (reqId)
// ---------------------------------------------------------------------------

/// 写入请求/应答相关性字段: `reqId == 0` 时不写
/// - 不写字段 = 旧对端行为 (不认识该字段的对端与不认识新消息类型的解码器都不受影响)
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
/// - 送入时按值接受 JSON, 调用处写成 `return withReqId(makeXxx(...), msg);` 即可
///   (move 进参数, 不额外拷贝)
template <typename T>
inline utilxx_base::Json withReqId(utilxx_base::Json j, const T& msg) {
    if constexpr (requires { msg.reqId; }) {
        putReqId(j, static_cast<uint64_t>(msg.reqId));
    }
    return j;
}

/// 把 JSON 里的请求/应答相关性字段写回已解析的消息
/// - 只对带 `reqId` 成员的消息类型生效 (其余类型忽略)
/// - 反序列化入口统一调用一次, 因此各消息的 `*FromJson` 不必各自处理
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

/// 命令类请求的通用应答 (Server -> Client)
///
/// `ok == false` 时 `reason` 必填 (机器可读), `error` 可选 (给人看); `data` 无数据时不写。
inline utilxx_base::Json makeAck(const WireAck& ack) {
    utilxx_base::Json j = {
        {"type", MsgType::Ack},
        {"ok",   ack.ok      },
    };
    if (ack.reqId != 0) {
        j["reqId"] = ack.reqId;
    }
    if (ack.ok) {
        if (!ack.data.is_null()) {
            j["data"] = ack.data;
        }
    } else {
        j["reason"] = ack.reason.empty() ? std::string{"rejected"} : ack.reason;
        if (!ack.error.empty()) {
            j["error"] = ack.error;
        }
    }
    return j;
}

inline WireAck ackFromJson(const utilxx_base::Json& j) {
    WireAck ack;
    ack.reqId  = readReqId(j);
    ack.ok     = j.value("ok", false);
    ack.reason = j.value("reason", std::string{});
    ack.error  = j.value("error", std::string{});
    if (j.contains("data") && !j["data"].is_null()) {
        ack.data = j["data"];
    }
    return ack;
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
    j["seq"]            = d.seq;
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
    if (!p.sessionId.empty()) {
        j["sessionId"] = p.sessionId;
    }
    // 快照对应的服务端增量序号 (0 = 未提供): 客户端据此重置去重用的序号,
    // 避免服务端 seq 重新计数后客户端旧序号把新增量全部判为重复 (见结构体注释)
    j["deltaSeq"] = p.deltaSeq;
    // 历史分页元数据 (尾窗同步时 fromIndex>0 / totalMessages>0; 完整同步
    // 时 totalMessages == messages.size(), 字段冗余但便于客户端统一判断)
    j["totalMessages"] = p.totalMessages;
    // 展示历史序号: lastViewSeq = 本快照最后一条消息的持久化序号,
    // 客户端记录后在重连 hello 里回传 (afterViewSeq) 请求增量补拉;
    // incremental = true 表示本批消息是"追加到已有历史尾部"的增量补拉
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
    // 进行中的流式消息 (直播槽): 只供中途接入/重连的客户端补齐半截内容,
    // 不在 messages 里, 也不计入 fromIndex/totalMessages/lastViewSeq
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
    p.sessionId     = j.value("sessionId", std::string{});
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
        auto streaming   = ViewMessage::fromJson(j["streaming"]);
        if (!streaming.id.empty()) {
            p.streaming = std::move(streaming);
        }
    }
    return p;
}

// ---------------------------------------------------------------------------
// 消息构造 (Client -> Server)
// ---------------------------------------------------------------------------

inline utilxx_base::Json makeHello(
    std::string_view                sessionId,
    std::string_view                token,
    uint64_t                        lastSeq         = 0,
    int32_t                         historyTail     = -1,
    std::string_view                language        = "",
    uint64_t                        afterViewSeq    = 0,
    int                             protocolVersion = WireProtocol::kVersion,
    const std::vector<std::string>& capabilities    = {}
) {
    utilxx_base::Json j = {
        {"type",      MsgType::Hello},
        {"sessionId", sessionId     },
        {"token",     token         },
    };
    if (lastSeq > 0) {
        j["lastSeq"] = lastSeq;
    }
    // 展示历史尾窗声明 (见 WireHello::historyTail); -1 = 未声明, 不携带字段
    if (historyTail >= 0) {
        j["historyTail"] = historyTail;
    }
    if (!language.empty()) {
        j["language"] = language;
    }
    // 已持有的展示历史序号: 请求"该序号之后的展示消息"增量补拉
    if (afterViewSeq > 0) {
        j["afterViewSeq"] = afterViewSeq;
    }
    // 协议版本与能力声明: 总是携带版本号 (老服务端忽略未知字段);
    // 能力列表为空时不携带 (服务端按"未声明"处理, 走最保守路径)
    j["protocolVersion"] = protocolVersion;
    if (!capabilities.empty()) {
        j["capabilities"] = capabilities;
    }
    return j;
}

inline utilxx_base::Json makeUserInput(
    std::string_view                    sessionId,
    std::string_view                    text,
    std::string_view                    model       = "",
    const std::vector<MediaAttachment>& attachments = {},
    std::string_view                    delivery    = "",
    uint64_t                            requestId   = 0
) {
    utilxx_base::Json j = {
        {"type",      MsgType::UserInput},
        {"sessionId", sessionId         },
        {"text",      text              },
    };
    if (!model.empty()) {
        j["model"] = model;
    }
    if (!delivery.empty()) {
        j["delivery"] = delivery;
    }
    if (requestId != 0) {
        j["requestId"] = requestId;
    }
    if (!attachments.empty()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& att : attachments) {
            arr.push_back(att.toJson());
        }
        j["attachments"] = std::move(arr);
    }
    return j;
}

/// 输入受理应答 (Server -> Client): 状态与拒绝原因均为字符串常量 (见
/// [InputStatus] / [InputRejectReason]); 空字段不写入, 保证往返一致
inline utilxx_base::Json makeInputAck(const WireInputAck& ack) {
    utilxx_base::Json j = {
        {"type",   MsgType::InputAck},
        {"status", ack.status       },
    };
    if (ack.requestId != 0) {
        j["requestId"] = ack.requestId;
    }
    if (!ack.sessionId.empty()) {
        j["sessionId"] = ack.sessionId;
    }
    if (!ack.delivery.empty()) {
        j["delivery"] = ack.delivery;
    }
    if (!ack.reason.empty()) {
        j["reason"] = ack.reason;
    }
    if (!ack.detail.empty()) {
        j["detail"] = ack.detail;
    }
    if (!ack.itemId.empty()) {
        j["itemId"] = ack.itemId;
    }
    return j;
}

inline WireInputAck inputAckFromJson(const utilxx_base::Json& j) {
    WireInputAck ack;
    ack.requestId = j.value("requestId", uint64_t{0});
    ack.sessionId = j.value("sessionId", std::string{});
    ack.delivery  = j.value("delivery", std::string{});
    ack.status    = j.value("status", std::string{});
    ack.reason    = j.value("reason", std::string{});
    ack.detail    = j.value("detail", std::string{});
    ack.itemId    = j.value("itemId", std::string{});
    return ack;
}

inline utilxx_base::Json makeInterruptResponse(int64_t id, const utilxx_base::Json& result) {
    return utilxx_base::Json{
        {"type",   MsgType::InterruptResponse},
        {"id",     id                        },
        {"result", result                    },
    };
}

inline utilxx_base::Json makeCancel(std::string_view sessionId) {
    return utilxx_base::Json{
        {"type",      MsgType::Cancel},
        {"sessionId", sessionId      },
    };
}

inline utilxx_base::Json makeSelectModel(std::string_view sessionId, std::string_view model) {
    return utilxx_base::Json{
        {"type",      MsgType::SelectModel},
        {"sessionId", sessionId           },
        {"model",     model               },
    };
}

inline utilxx_base::Json makePing(int64_t t) {
    return utilxx_base::Json{
        {"type", MsgType::Ping},
        {"t",    t            },
    };
}

// ---------------------------------------------------------------------------
// 消息构造 (Server -> Client)
// ---------------------------------------------------------------------------

inline utilxx_base::Json makeHelloAck(
    bool                                         ok,
    std::string_view                             sessionId,
    const std::vector<std::string>&              models,
    const std::vector<WireHelloAck::PluginInfo>& plugins         = {},
    std::string_view                             deviceId        = "",
    std::string_view                             workDir         = "",
    std::string_view                             error           = "",
    int                                          protocolVersion = WireProtocol::kVersion,
    const std::vector<std::string>&              capabilities    = {}
) {
    utilxx_base::Json j = {
        {"type",      MsgType::HelloAck},
        {"ok",        ok               },
        {"sessionId", sessionId        },
    };
    if (!models.empty()) {
        j["models"] = models;
    }
    // 拒绝原因 (协议版本/能力不匹配时给客户端可读说明)
    if (!error.empty()) {
        j["error"] = error;
    }
    // 协议版本与能力声明 (服务端侧; 老客户端忽略未知字段)
    j["protocolVersion"] = protocolVersion;
    if (!capabilities.empty()) {
        j["capabilities"] = capabilities;
    }
    if (!deviceId.empty()) {
        j["deviceId"] = deviceId;
    }
    if (!workDir.empty()) {
        j["workDir"] = workDir;
    }
    // 服务端已加载插件结构化列表 (名字+版本+声明接口, client 插件据此判断
    // 对端可用性与能力); 空时不携带 (缺字段按"服务端未提供"处理)
    if (!plugins.empty()) {
        auto arr = utilxx_base::Json::array();
        for (const auto& p : plugins) {
            arr.push_back({
                {"name",       p.name      },
                {"version",    p.version   },
                {"interfaces", p.interfaces}
            });
        }
        j["plugins"] = std::move(arr);
    }
    return j;
}

inline utilxx_base::Json makeDeltaMsg(const WireDelta& d) {
    utilxx_base::Json j = deltaToJson(d);
    // 复用 deltaToJson 的字段, 但信封 type 固定为 "delta"
    j["type"] = MsgType::DeltaMsg;
    j["kind"] = std::string(deltaTypeToString(d.type));
    return j;
}

/// 从 "delta" 信封还原 WireDelta (type 字段取自 "kind")
inline std::optional<WireDelta> deltaMsgFromJson(const utilxx_base::Json& j) {
    if (!j.is_object()) {
        return std::nullopt;
    }
    auto patched    = j;
    patched["type"] = j.value("kind", std::string{});
    return deltaFromJson(patched);
}

inline utilxx_base::Json makeSyncMsg(const WireSyncPayload& p, uint64_t deltaSeq = 0) {
    utilxx_base::Json j = syncToJson(p);
    j["type"]           = MsgType::SyncMsg;
    if (deltaSeq > 0) {
        j["deltaSeq"] = deltaSeq;
    }
    return j;
}

inline std::optional<WireSyncPayload> syncMsgFromJson(const utilxx_base::Json& j) {
    return syncFromJson(j);
}

inline utilxx_base::Json makeInterruptRequest(
    int64_t          id,
    std::string_view sessionId,
    std::string_view node,
    std::string_view value,
    std::string_view argJson
) {
    return utilxx_base::Json{
        {"type",      MsgType::InterruptRequest},
        {"id",        id                       },
        {"sessionId", sessionId                },
        {"node",      node                     },
        {"value",     value                    },
        {"argJson",   argJson                  },
    };
}

/// 服务端通知中断已过期 (超时/取消): 对应 WireInterruptRequest 的 id
inline utilxx_base::Json makeInterruptExpired(int64_t id, std::string_view sessionId) {
    return utilxx_base::Json{
        {"type",      MsgType::InterruptExpired},
        {"id",        id                       },
        {"sessionId", sessionId                },
    };
}

inline utilxx_base::Json makeTurnResult(
    std::string_view sessionId,
    bool             hasError,
    std::string_view errorMessage,
    bool             interrupted,
    int64_t          startTimeMs = 0,
    int64_t          durationMs  = 0
) {
    utilxx_base::Json j = {
        {"type",        MsgType::TurnResult},
        {"sessionId",   sessionId          },
        {"hasError",    hasError           },
        {"interrupted", interrupted        },
    };
    if (!errorMessage.empty()) {
        j["errorMessage"] = errorMessage;
    }
    if (startTimeMs > 0) {
        j["startTimeMs"] = startTimeMs;
    }
    if (durationMs > 0) {
        j["durationMs"] = durationMs;
    }
    return j;
}

inline utilxx_base::Json makeContextStats(const WireContextStats& msg) {
    utilxx_base::Json j = {
        {"type",             MsgType::ContextStats},
        {"contextTokens",    msg.contextTokens    },
        {"maxContextTokens", msg.maxContextTokens },
    };
    if (msg.tps > 0.0) {
        j["tps"] = msg.tps;
    }
    // 会话累计用量 (界面显示已消耗/输入/输出/缓存 token 与缓存命中率):
    // 与上下文占用同一条消息下发, 每次推送都带当前累计值, 客户端直接覆盖显示
    j["promptTokens"]       = msg.promptTokens;
    j["completionTokens"]   = msg.completionTokens;
    j["totalTokens"]        = msg.totalTokens;
    j["cachedPromptTokens"] = msg.cachedPromptTokens;
    // 会话标题: 空串不发, 对端保持原有显示 (老服务端同样不发该字段)
    if (!msg.sessionTitle.empty()) {
        j["sessionTitle"] = msg.sessionTitle;
    }
    // 本会话创建的后台任务 (信息侧边栏「后台任务」段): 空数组不发, 对端显示"( 无 )"
    if (!msg.asyncWorks.empty()) {
        auto arr = utilxx_base::Json::array();
        for (const auto& work : msg.asyncWorks) {
            utilxx_base::Json item = {
                {"id",         work.id        },
                {"kind",       work.kind      },
                {"name",       work.name      },
                {"state",      work.state     },
                {"elapsedMs",  work.elapsedMs },
                {"queueAhead", work.queueAhead},
            };
            arr.push_back(std::move(item));
        }
        j["asyncWorks"] = std::move(arr);
    }
    return j;
}

inline utilxx_base::Json makeError(int code, std::string_view message) {
    return utilxx_base::Json{
        {"type",    MsgType::ErrorMsg},
        {"code",    code             },
        {"message", message          },
    };
}

inline utilxx_base::Json makeGetModel(std::string_view sessionId) {
    return utilxx_base::Json{
        {"type",      MsgType::GetModel},
        {"sessionId", sessionId        },
    };
}

inline utilxx_base::Json makeModelInfo(
    std::string_view                        currentModel,
    const std::vector<std::string>&         models,
    const std::vector<ModelCapabilityInfo>& capabilities = {},
    bool                                    changed      = false
) {
    utilxx_base::Json j = {
        {"type",         MsgType::ModelInfo},
        {"currentModel", currentModel      },
    };
    if (changed) {
        j["changed"] = true;
    }
    if (!models.empty()) {
        j["models"] = models;
    }
    if (!capabilities.empty()) {
        utilxx_base::Json caps = utilxx_base::Json::array();
        for (const auto& cap : capabilities) {
            caps.push_back({
                {"name",        cap.name      },
                {"image_input", cap.imageInput},
                {"audio_input", cap.audioInput},
                {"video_input", cap.videoInput},
            });
        }
        j["capabilities"] = std::move(caps);
    }
    return j;
}

// ---------------------------------------------------------------------------
// AppendComponentNotification <-> json (客户端拉取 MCP/Skill/Memory 启动信息)
// ---------------------------------------------------------------------------

inline utilxx_base::Json appendComponentNotificationToJson(const AppendComponentNotification& n) {
    return utilxx_base::Json{
        {"type",         static_cast<int>(n.type)},
        {"name",         n.name                  },
        {"success",      n.success               },
        {"errorMessage", n.errorMessage          },
    };
}

inline AppendComponentNotification appendComponentNotificationFromJson(const utilxx_base::Json& j) {
    AppendComponentNotification n;
    n.type         = static_cast<AppendComponentNotification::Type>(j.value("type", 0));
    n.name         = j.value("name", std::string{});
    n.success      = j.value("success", true);
    n.errorMessage = j.value("errorMessage", std::string{});
    return n;
}

inline utilxx_base::Json makeGetAppendComponentInfo(std::string_view sessionId) {
    return utilxx_base::Json{
        {"type",      MsgType::GetAppendComponentInfo},
        {"sessionId", sessionId                      },
    };
}

inline utilxx_base::Json
    makeAppendComponentInfo(const std::vector<AppendComponentNotification>& notifications) {
    utilxx_base::Json j = {
        {"type", MsgType::AppendComponentInfo}
    };
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& n : notifications) {
        arr.push_back(appendComponentNotificationToJson(n));
    }
    j["notifications"] = std::move(arr);
    return j;
}

inline std::vector<AppendComponentNotification>
    appendComponentInfoFromJson(const utilxx_base::Json& j) {
    std::vector<AppendComponentNotification> out;
    auto arr = j.value("notifications", utilxx_base::Json::array());
    if (arr.is_array()) {
        for (const auto& item : arr) {
            out.push_back(appendComponentNotificationFromJson(item));
        }
    }
    return out;
}

inline utilxx_base::Json makePong(int64_t t) {
    return utilxx_base::Json{
        {"type", MsgType::Pong},
        {"t",    t            },
    };
}

inline utilxx_base::Json makeGetContext(std::string_view sessionId, uint32_t tail = 0) {
    utilxx_base::Json j = {
        {"type",      MsgType::GetContext},
        {"sessionId", sessionId          },
    };
    if (tail > 0) {
        j["tail"] = tail;
    }
    return j;
}

inline utilxx_base::Json makeCompactContext(std::string_view sessionId) {
    return utilxx_base::Json{
        {"type",      MsgType::CompactContext},
        {"sessionId", sessionId              },
    };
}

inline utilxx_base::Json makeContextMessages(const utilxx_base::Json& messages) {
    return utilxx_base::Json{
        {"type",     MsgType::ContextMessages},
        {"messages", messages                },
    };
}

// ---------------------------------------------------------------------------
// 会话列表 / 会话切换 (TUI 会话选择弹窗)
// ---------------------------------------------------------------------------

/// 客户端请求持久化会话列表 (无载荷; 列举全部持久化会话)
/// - 分页字段可选: beforeMs/beforeId/limit 均缺省时为旧行为 (全部列举),
///   与旧版服务端互通
/// - keyword 非空时按关键词检索 (标题或展示历史正文的子串):
///   服务端忽略分页字段, 按最近活动降序返回命中项 (数量上限见服务端)
inline utilxx_base::Json makeListSessions(
    int64_t          beforeMs = 0,
    std::string_view beforeId = "",
    uint32_t         limit    = 0,
    std::string_view keyword  = {}
) {
    utilxx_base::Json j = {
        {"type", MsgType::ListSessions},
    };
    if (beforeMs > 0) {
        j["beforeMs"] = beforeMs;
    }
    if (!beforeId.empty()) {
        j["beforeId"] = beforeId;
    }
    if (limit > 0) {
        j["limit"] = limit;
    }
    if (!keyword.empty()) {
        j["keyword"] = std::string{keyword};
    }
    return j;
}

inline WireListSessions listSessionsFromJson(const utilxx_base::Json& j) {
    WireListSessions m;
    m.beforeMs = j.value("beforeMs", int64_t{0});
    m.beforeId = j.value("beforeId", std::string{});
    m.limit    = j.value("limit", uint32_t{0});
    m.keyword  = j.value("keyword", std::string{});
    return m;
}

/// 客户端重命名会话 (空标题由服务端拒绝)
inline utilxx_base::Json makeRenameSession(std::string_view sessionId, std::string_view title) {
    return utilxx_base::Json{
        {"type",      MsgType::RenameSession},
        {"sessionId", std::string{sessionId}},
        {"title",     std::string{title}    },
    };
}

inline WireRenameSession renameSessionFromJson(const utilxx_base::Json& j) {
    WireRenameSession m;
    m.sessionId = j.value("sessionId", std::string{});
    m.title     = j.value("title", std::string{});
    return m;
}

/// 服务端重命名结果 (失败时 error 为给用户看的原因)
inline utilxx_base::Json makeRenameSessionResult(const WireRenameSessionResult& m) {
    utilxx_base::Json j = {
        {"type", MsgType::RenameSessionResult},
        {"ok",   m.ok                        },
    };
    if (!m.sessionId.empty()) {
        j["sessionId"] = m.sessionId;
    }
    if (!m.title.empty()) {
        j["title"] = m.title;
    }
    if (!m.error.empty()) {
        j["error"] = m.error;
    }
    return j;
}

inline WireRenameSessionResult renameSessionResultFromJson(const utilxx_base::Json& j) {
    WireRenameSessionResult m;
    m.sessionId = j.value("sessionId", std::string{});
    m.title     = j.value("title", std::string{});
    m.error     = j.value("error", std::string{});
    m.ok        = j.value("ok", false);
    return m;
}

inline utilxx_base::Json sessionInfoToJson(const SessionInfo& s) {
    utilxx_base::Json j = {
        {"sessionId",    s.sessionId   },
        {"lastActiveMs", s.lastActiveMs},
        {"storeBytes",   s.storeBytes  },
    };
    if (!s.title.empty()) {
        j["title"] = s.title;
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
    s.storeBytes   = static_cast<uint64_t>(std::max<int64_t>(0, j.value("storeBytes", int64_t{0})));
    s.snippet      = j.value("snippet", std::string{});
    return s;
}

inline utilxx_base::Json makeSessionList(
    const std::vector<SessionInfo>& sessions,
    uint64_t                        totalCount = 0,
    bool                            hasMore    = false,
    std::string_view                error      = {},
    uint64_t                        totalBytes = 0
) {
    utilxx_base::Json j = {
        {"type", MsgType::SessionList}
    };
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& s : sessions) {
        arr.push_back(sessionInfoToJson(s));
    }
    j["sessions"] = std::move(arr);
    // 分页元数据 (可选携带; 缺省时旧版客户端按完整列表处理)
    if (totalCount > 0) {
        j["totalCount"] = totalCount;
    }
    if (hasMore) {
        j["hasMore"] = true;
    }
    // 全部持久化会话的占用字节数 (用于界面显示存储占用与清理决策)
    if (totalBytes > 0) {
        j["totalBytes"] = totalBytes;
    }
    // 取数失败的原因 (可选; 缺省时旧版客户端按空列表处理)
    if (!error.empty()) {
        j["error"] = error;
    }
    return j;
}

inline WireSessionList sessionListFromJson(const utilxx_base::Json& j) {
    WireSessionList out;
    auto            arr = j.value("sessions", utilxx_base::Json::array());
    if (arr.is_array()) {
        for (const auto& item : arr) {
            out.sessions.push_back(sessionInfoFromJson(item));
        }
    }
    // 分页元数据 (旧版服务端不携带 → 0/false, 客户端按完整响应处理)
    out.totalCount = j.value("totalCount", uint64_t{0});
    out.hasMore    = j.value("hasMore", false);
    out.totalBytes = j.value("totalBytes", uint64_t{0});
    // 取数失败原因 (旧版服务端不携带 → 空, 按可用处理)
    out.error = j.value("error", std::string{});
    return out;
}

/// 客户端请求切换当前连接的会话
inline utilxx_base::Json makeSwitchSession(std::string_view sessionId) {
    return utilxx_base::Json{
        {"type",      MsgType::SwitchSession},
        {"sessionId", sessionId             },
    };
}

inline WireSwitchSession switchSessionFromJson(const utilxx_base::Json& j) {
    WireSwitchSession m;
    m.sessionId = j.value("sessionId", std::string{});
    return m;
}

// ---------------------------------------------------------------------------
// 插件事件转发 (Server -> Client): 插件经事件总线发布的事件原样转发
// - data 为 JSON 载荷字符串 (语义由插件定义); 频率由插件自身控制
// ---------------------------------------------------------------------------

/// 插件事件转发 (Server -> Client): 插件经事件总线发布的事件原样转发
/// - `topic` 与总线主题一模一样 (插件 `plugin.<插件名>.<事件>`; 主程序约定事件
///   `agentxx.agent.host.<事件>`); `data` 为 JSON 载荷字符串
/// - 客户端按主题全名/前缀过滤, 与 agent 端共用同一套命名约定
inline utilxx_base::Json makePluginData(const WirePluginData& p) {
    utilxx_base::Json j = {
        {"type", MsgType::PluginData},
        {"topic", p.topic           },
        {"data",  p.data            },
    };
    return j;
}

inline WirePluginData pluginDataFromJson(const utilxx_base::Json& j) {
    WirePluginData p;
    p.topic = j.value("topic", std::string{});
    p.data  = j.value("data", std::string{});
    return p;
}

// ---------------------------------------------------------------------------
// 广播按需代理 (Client -> Server): 客户端只说"我要哪些", 服务端读初值 + 订阅
// ---------------------------------------------------------------------------

/// 客户端要 / 不要 agent 端广播的当前值与后续更新
///
/// - `watch` 里的名字: 服务端读一次当前值（有值就发一条 `plugin_data`）再订阅，
///   之后的发布同样以 `plugin_data` 转发；重复请求是幂等的；
/// - `unwatch` 里的名字: 退订；不在名单里也不报错；
/// - 只增消息类型，不抬协议版本（旧服务端不认识就忽略）。
inline utilxx_base::Json makeBroadcastWatch(const WireBroadcastWatch& w) {
    utilxx_base::Json watch = utilxx_base::Json::array();
    for (const auto& id : w.watch) {
        watch.push_back(id);
    }
    utilxx_base::Json unwatch = utilxx_base::Json::array();
    for (const auto& id : w.unwatch) {
        unwatch.push_back(id);
    }
    return utilxx_base::Json{
        {"type",    MsgType::BroadcastWatch},
        {"watch",   std::move(watch)      },
        {"unwatch", std::move(unwatch)    },
    };
}

inline WireBroadcastWatch broadcastWatchFromJson(const utilxx_base::Json& j) {
    WireBroadcastWatch w;
    if (const auto it = j.find("watch"); it != j.end() && it->is_array()) {
        for (const auto& id : *it) {
            if (id.is_string()) {
                w.watch.push_back(id.get<std::string>());
            }
        }
    }
    if (const auto it = j.find("unwatch"); it != j.end() && it->is_array()) {
        for (const auto& id : *it) {
            if (id.is_string()) {
                w.unwatch.push_back(id.get<std::string>());
            }
        }
    }
    return w;
}

/// client 插件事件上行 (Client -> Server): WirePluginDataUp/// - `topic` 是 client 族全名 (`agentxx.client.plugin.<插件名>.<事件>` /
///   `agentxx.client.host.<事件>`); 服务端把同一主题发布到 agent 事件总线
inline utilxx_base::Json makePluginDataUp(const WirePluginDataUp& p) {
    utilxx_base::Json j = {
        {"type", MsgType::PluginDataUp},
        {"topic", p.topic             },
        {"data",  p.data              },
    };
    return j;
}

inline WirePluginDataUp pluginDataUpFromJson(const utilxx_base::Json& j) {
    WirePluginDataUp p;
    p.topic = j.value("topic", std::string{});
    p.data  = j.value("data", std::string{});
    return p;
}

// ---------------------------------------------------------------------------
// 消息队列相关 (Client <-> Server)
// ---------------------------------------------------------------------------

inline utilxx_base::Json makeMessageQueueUpdate(
    std::string_view                     sessionId,
    const std::vector<MessageQueueItem>& items,
    std::string_view                     state = ""
) {
    utilxx_base::Json j = {
        {"type",      MsgType::MessageQueueUpdate},
        {"sessionId", sessionId                  },
    };
    if (!state.empty()) {
        j["state"] = state;
    }
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& item : items) {
        arr.push_back(messageQueueItemToJson(item));
    }
    j["items"] = std::move(arr);
    return j;
}

inline WireMessageQueueUpdate messageQueueUpdateFromJson(const utilxx_base::Json& j) {
    WireMessageQueueUpdate u;
    u.sessionId = j.value("sessionId", std::string{});
    u.state     = j.value("state", std::string{});
    if (j.contains("items") && j["items"].is_array()) {
        for (const auto& item : j["items"]) {
            u.items.push_back(messageQueueItemFromJson(item));
        }
    }
    return u;
}

inline utilxx_base::Json makeClearMessageQueue(std::string_view sessionId) {
    return utilxx_base::Json{
        {"type",      MsgType::ClearMessageQueue},
        {"sessionId", sessionId                 },
    };
}

inline WireClearMessageQueue clearMessageQueueFromJson(const utilxx_base::Json& j) {
    WireClearMessageQueue q;
    q.sessionId = j.value("sessionId", std::string{});
    return q;
}

inline utilxx_base::Json makeRemoveQueueItem(std::string_view sessionId, std::string_view itemId) {
    return utilxx_base::Json{
        {"type",      MsgType::RemoveQueueItem},
        {"sessionId", sessionId               },
        {"itemId",    itemId                  },
    };
}

inline WireRemoveQueueItem removeQueueItemFromJson(const utilxx_base::Json& j) {
    WireRemoveQueueItem q;
    q.sessionId = j.value("sessionId", std::string{});
    q.itemId    = j.value("itemId", std::string{});
    return q;
}

inline utilxx_base::Json makeInterruptAndRunNext(std::string_view sessionId) {
    return utilxx_base::Json{
        {"type",      MsgType::InterruptAndRunNext},
        {"sessionId", sessionId                   },
    };
}

inline WireInterruptAndRunNext interruptAndRunNextFromJson(const utilxx_base::Json& j) {
    WireInterruptAndRunNext q;
    q.sessionId = j.value("sessionId", std::string{});
    return q;
}

// ---------------------------------------------------------------------------
// viewMessages 历史分页 (Client <-> Server)
// ---------------------------------------------------------------------------

/// 客户端请求历史分页 (Client -> Server): [max(0, beforeIndex-count), beforeIndex)
/// - beforeIndex == 0 表示"从末尾向前取 count 条"; count == 0 用服务端默认页大小
inline utilxx_base::Json
    makeGetViewMessages(std::string_view sessionId, uint64_t beforeIndex, uint32_t count) {
    utilxx_base::Json j = {
        {"type",        MsgType::GetViewMessages},
        {"sessionId",   sessionId               },
        {"beforeIndex", beforeIndex             },
        {"count",       count                   },
    };
    return j;
}

inline WireGetViewMessages getViewMessagesFromJson(const utilxx_base::Json& j) {
    WireGetViewMessages m;
    m.sessionId   = j.value("sessionId", std::string{});
    m.beforeIndex = j.value("beforeIndex", uint64_t{0});
    m.count       = j.value("count", uint32_t{0});
    return m;
}

/// 服务端历史分页响应 (Server -> Client): 绝对下标区间
/// [startIndex, startIndex + messages.size())
inline utilxx_base::Json makeViewMessagesPage(
    std::string_view                sessionId,
    uint64_t                        startIndex,
    uint64_t                        totalCount,
    const std::vector<ViewMessage>& messages
) {
    utilxx_base::Json j = {
        {"type",       MsgType::ViewMessagesPage},
        {"sessionId",  sessionId                },
        {"startIndex", startIndex               },
        {"totalCount", totalCount               },
    };
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& vm : messages) {
        arr.push_back(vm.toJson());
    }
    j["messages"] = std::move(arr);
    return j;
}

inline std::optional<WireViewMessagesPage> viewMessagesPageFromJson(const utilxx_base::Json& j) {
    if (!j.is_object()) {
        return std::nullopt;
    }
    WireViewMessagesPage p;
    p.sessionId  = j.value("sessionId", std::string{});
    p.startIndex = j.value("startIndex", uint64_t{0});
    p.totalCount = j.value("totalCount", uint64_t{0});
    auto msgs    = j.value("messages", utilxx_base::Json::array());
    if (msgs.is_array()) {
        for (const auto& m : msgs) {
            p.messages.push_back(ViewMessage::fromJson(m));
        }
    }
    return p;
}

inline utilxx_base::Json makeLog(int level, std::string message) {
    return utilxx_base::Json{
        {"type",    MsgType::LogMsg   },
        {"level",   level             },
        {"message", std::move(message)},
    };
}

// ---------------------------------------------------------------------------
// 通用字段读取
// ---------------------------------------------------------------------------

inline std::string msgType(const utilxx_base::Json& j) {
    return j.is_object() ? j.value("type", std::string{}) : std::string{};
}

// ---------------------------------------------------------------------------
// 服务端目录列举 (跨设备附件选择)
// ---------------------------------------------------------------------------

inline utilxx_base::Json wireDirEntryToJson(const WireDirEntry& e) {
    return utilxx_base::Json{
        {"name",      e.name                       },
        {"fullPath",  e.fullPath                   },
        {"isDir",     e.isDir                      },
        {"supported", e.supported                  },
        {"sizeBytes", e.sizeBytes                  },
        {"mediaType", static_cast<int>(e.mediaType)},
    };
}

inline WireDirEntry wireDirEntryFromJson(const utilxx_base::Json& j) {
    WireDirEntry e;
    e.name      = j.value("name", std::string{});
    e.fullPath  = j.value("fullPath", std::string{});
    e.isDir     = j.value("isDir", false);
    e.supported = j.value("supported", true);
    e.sizeBytes = j.value("sizeBytes", uint64_t{0});
    e.mediaType = static_cast<MediaType>(j.value("mediaType", 0));
    return e;
}

inline utilxx_base::Json makeListDir(
    uint64_t                        reqId,
    std::string_view                path,
    const std::vector<std::string>& allowedExtensions = {}
) {
    utilxx_base::Json j = {
        {"type",  MsgType::ListDir},
        {"reqId", reqId           },
        {"path",  path            },
    };
    if (!allowedExtensions.empty()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& ext : allowedExtensions) {
            arr.push_back(ext);
        }
        j["allowedExtensions"] = std::move(arr);
    }
    return j;
}

inline WireListDir listDirFromJson(const utilxx_base::Json& j) {
    WireListDir m;
    m.reqId = j.value("reqId", uint64_t{0});
    m.path  = j.value("path", std::string{});
    if (j.contains("allowedExtensions") && j["allowedExtensions"].is_array()) {
        for (const auto& ext : j["allowedExtensions"]) {
            if (ext.is_string()) {
                m.allowedExtensions.push_back(ext.get<std::string>());
            }
        }
    }
    return m;
}

inline utilxx_base::Json makeListDirResult(
    uint64_t                         reqId,
    bool                             ok,
    std::string_view                 currentDir,
    std::string_view                 parentDir,
    const std::vector<WireDirEntry>& entries,
    std::string_view                 error = ""
) {
    utilxx_base::Json j = {
        {"type",       MsgType::ListDirResult},
        {"reqId",      reqId                 },
        {"ok",         ok                    },
        {"currentDir", currentDir            },
        {"parentDir",  parentDir             },
    };
    if (!error.empty()) {
        j["error"] = error;
    }
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& e : entries) {
        arr.push_back(wireDirEntryToJson(e));
    }
    j["entries"] = std::move(arr);
    return j;
}

inline WireListDirResult listDirResultFromJson(const utilxx_base::Json& j) {
    WireListDirResult r;
    r.reqId      = j.value("reqId", uint64_t{0});
    r.ok         = j.value("ok", false);
    r.currentDir = j.value("currentDir", std::string{});
    r.parentDir  = j.value("parentDir", std::string{});
    r.error      = j.value("error", std::string{});
    if (j.contains("entries") && j["entries"].is_array()) {
        for (const auto& item : j["entries"]) {
            r.entries.push_back(wireDirEntryFromJson(item));
        }
    }
    return r;
}

// ---------------------------------------------------------------------------
// 权限状态 (完全授权切换)
// ---------------------------------------------------------------------------

inline utilxx_base::Json makeGetPermissionState() {
    return utilxx_base::Json{
        {"type", MsgType::GetPermissionState}
    };
}

inline WireGetPermissionState getPermissionStateFromJson(const utilxx_base::Json& /*j*/) {
    return WireGetPermissionState{};
}

inline utilxx_base::Json makeSetFullAuth(bool fullAuth) {
    return utilxx_base::Json{
        {"type",     MsgType::SetFullAuth},
        {"fullAuth", fullAuth            },
    };
}

inline WireSetFullAuth setFullAuthFromJson(const utilxx_base::Json& j) {
    WireSetFullAuth m;
    m.fullAuth = j.value("fullAuth", true);
    return m;
}

inline utilxx_base::Json makePermissionState(bool fullAuth) {
    return utilxx_base::Json{
        {"type",     MsgType::PermissionState},
        {"fullAuth", fullAuth                },
    };
}

inline WirePermissionState permissionStateFromJson(const utilxx_base::Json& j) {
    WirePermissionState m;
    m.fullAuth = j.value("fullAuth", false);
    return m;
}

// ---------------------------------------------------------------------------
// 新增模型配置 (TUI 选择模型弹窗的"添加模型配置")
// ---------------------------------------------------------------------------

/// 模型配置 + 会话 id → 线消息 (客户端表单取值 → WireAddModel)
inline WireAddModel addModelOfConfig(std::string_view sessionId, const ModelConfig& mc) {
    WireAddModel m;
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

/// 线消息 → 模型配置 (服务端校验/注册/写盘前的取值; 空值按默认值补齐)
inline ModelConfig addModelToConfig(const WireAddModel& m) {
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

inline utilxx_base::Json makeAddModelMsg(const WireAddModel& m) {
    utilxx_base::Json j = {
        {"type",      MsgType::AddModel},
        {"sessionId", m.sessionId      },
        {"name",      m.name           },
        {"modelType", m.modelType      },
        {"baseUrl",   m.baseUrl        },
        {"apiKey",    m.apiKey         },
        {"modelName", m.modelName      },
    };
    if (!m.apiPath.empty()) {
        j["apiPath"] = m.apiPath;
    }
    if (m.modelContextMaxToken > 0) {
        j["modelContextMaxToken"] = m.modelContextMaxToken;
    }
    if (m.maxConcurrentConnections != 5) {
        j["maxConcurrentConnections"] = m.maxConcurrentConnections;
    }
    if (m.connectTimeoutSeconds != 16) {
        j["connectTimeoutSeconds"] = m.connectTimeoutSeconds;
    }
    if (m.readChunkTimeoutSeconds != 60) {
        j["readChunkTimeoutSeconds"] = m.readChunkTimeoutSeconds;
    }
    if (m.sslVerify >= 0) {
        j["sslVerify"] = (m.sslVerify == 1);
    }
    if (m.sendThinking) {
        j["sendThinking"] = true;
    }
    if (!m.requestReasoningSummary) {
        j["requestReasoningSummary"] = false;
    }
    if (m.imageInput) {
        j["imageInput"] = true;
    }
    if (m.audioInput) {
        j["audioInput"] = true;
    }
    if (m.videoInput) {
        j["videoInput"] = true;
    }
    if (m.extraApiConfig.is_object() && m.extraApiConfig.size() > 0) {
        j["extraApiConfig"] = m.extraApiConfig;
    }
    if (m.extraHeaders.is_object() && m.extraHeaders.size() > 0) {
        j["extraHeaders"] = m.extraHeaders;
    }
    return j;
}

inline WireAddModel addModelFromJson(const utilxx_base::Json& j) {
    WireAddModel m;
    m.sessionId                = j.value("sessionId", std::string{});
    m.name                     = j.value("name", std::string{});
    m.modelType                = j.value("modelType", std::string{});
    m.baseUrl                  = j.value("baseUrl", std::string{});
    m.apiPath                  = j.value("apiPath", std::string{});
    m.apiKey                   = j.value("apiKey", std::string{});
    m.modelName                = j.value("modelName", std::string{});
    m.modelContextMaxToken     = j.value("modelContextMaxToken", uint64_t{0});
    m.maxConcurrentConnections = j.value("maxConcurrentConnections", uint64_t{5});
    m.connectTimeoutSeconds    = static_cast<int32_t>(j.value("connectTimeoutSeconds", 16));
    m.readChunkTimeoutSeconds  = static_cast<int32_t>(j.value("readChunkTimeoutSeconds", 60));
    m.sslVerify    = j.contains("sslVerify") ? (j.value("sslVerify", true) ? int8_t{1} : int8_t{0})
                                             : int8_t{-1};
    m.sendThinking = j.value("sendThinking", false);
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

inline utilxx_base::Json makeAddModelResultMsg(const WireAddModelResult& r) {
    utilxx_base::Json j = {
        {"type", MsgType::AddModelResult},
        {"ok",   r.ok                   },
        {"name", r.name                 },
    };
    if (!r.error.empty()) {
        j["error"] = r.error;
    }
    return j;
}

inline WireAddModelResult addModelResultFromJson(const utilxx_base::Json& j) {
    WireAddModelResult r;
    r.ok    = j.value("ok", false);
    r.name  = j.value("name", std::string{});
    r.error = j.value("error", std::string{});
    return r;
}

// ---------------------------------------------------------------------------
// WireRemoveModel / WireRemoveModelResult
// ---------------------------------------------------------------------------

inline utilxx_base::Json makeRemoveModelMsg(const WireRemoveModel& m) {
    return {
        {"type",      MsgType::RemoveModel},
        {"sessionId", m.sessionId         },
        {"name",      m.name              },
    };
}

inline WireRemoveModel removeModelFromJson(const utilxx_base::Json& j) {
    WireRemoveModel m;
    m.sessionId = j.value("sessionId", std::string{});
    m.name      = j.value("name", std::string{});
    return m;
}

inline utilxx_base::Json makeRemoveModelResultMsg(const WireRemoveModelResult& r) {
    utilxx_base::Json j = {
        {"type", MsgType::RemoveModelResult},
        {"ok",   r.ok                      },
        {"name", r.name                    },
    };
    if (!r.error.empty()) {
        j["error"] = r.error;
    }
    return j;
}

inline WireRemoveModelResult removeModelResultFromJson(const utilxx_base::Json& j) {
    WireRemoveModelResult r;
    r.ok    = j.value("ok", false);
    r.name  = j.value("name", std::string{});
    r.error = j.value("error", std::string{});
    return r;
}

// ---------------------------------------------------------------------------
// WireHostToolRegister / WireHostToolUnregister / WireHostToolCall / WireHostToolResult
// ---------------------------------------------------------------------------

inline utilxx_base::Json makeHostToolRegisterMsg(const WireHostToolRegister& m) {
    utilxx_base::Json tools = utilxx_base::Json::array();
    for (const auto& t : m.tools) {
        utilxx_base::Json tj = {
            {"name",          t.name         },
            {"description",   t.description  },
            {"inputSchema",   t.inputSchema  },
            {"timeoutSec",    t.timeoutSec   },
            {"maxConcurrent", t.maxConcurrent},
        };
        tools.push_back(std::move(tj));
    }
    return {
        {"type",      MsgType::HostToolRegister},
        {"sessionId", m.sessionId              },
        {"tools",     std::move(tools)         },
    };
}

inline WireHostToolRegister hostToolRegisterFromJson(const utilxx_base::Json& j) {
    WireHostToolRegister m;
    m.sessionId = j.value("sessionId", std::string{});
    if (j.contains("tools") && j["tools"].is_array()) {
        for (const auto& item : j["tools"]) {
            WireHostToolInfo info;
            info.name        = item.value("name", std::string{});
            info.description = item.value("description", std::string{});
            if (item.contains("inputSchema")) {
                info.inputSchema = item["inputSchema"];
            }
            info.timeoutSec    = item.value("timeoutSec", uint32_t{0});
            info.maxConcurrent = item.value("maxConcurrent", uint32_t{0});
            m.tools.push_back(std::move(info));
        }
    }
    return m;
}

inline utilxx_base::Json makeHostToolUnregisterMsg(const WireHostToolUnregister& m) {
    return {
        {"type",      MsgType::HostToolUnregister},
        {"sessionId", m.sessionId                },
        {"names",     m.names                    },
    };
}

inline WireHostToolUnregister hostToolUnregisterFromJson(const utilxx_base::Json& j) {
    WireHostToolUnregister m;
    m.sessionId = j.value("sessionId", std::string{});
    if (j.contains("names") && j["names"].is_array()) {
        for (const auto& item : j["names"]) {
            if (item.is_string()) {
                m.names.push_back(item.get<std::string>());
            }
        }
    }
    return m;
}

inline utilxx_base::Json makeHostToolCallMsg(const WireHostToolCall& m) {
    return {
        {"type",       MsgType::HostToolCall},
        {"callId",     m.callId             },
        {"sessionId",  m.sessionId          },
        {"name",       m.name               },
        {"argsJson",   m.argsJson           },
        {"timeoutSec", m.timeoutSec         },
    };
}

inline WireHostToolCall hostToolCallFromJson(const utilxx_base::Json& j) {
    WireHostToolCall m;
    m.callId     = j.value("callId", int64_t{0});
    m.sessionId  = j.value("sessionId", std::string{});
    m.name       = j.value("name", std::string{});
    m.argsJson   = j.value("argsJson", std::string{});
    m.timeoutSec = j.value("timeoutSec", uint32_t{0});
    return m;
}

inline utilxx_base::Json makeHostToolResultMsg(const WireHostToolResult& m) {
    return {
        {"type",         MsgType::HostToolResult},
        {"callId",       m.callId               },
        {"ok",           m.ok                   },
        {"resultJson",   m.resultJson           },
        {"errorMessage", m.errorMessage         },
    };
}

inline WireHostToolResult hostToolResultFromJson(const utilxx_base::Json& j) {
    WireHostToolResult m;
    m.callId       = j.value("callId", int64_t{0});
    m.ok           = j.value("ok", false);
    m.resultJson   = j.value("resultJson", std::string{});
    m.errorMessage = j.value("errorMessage", std::string{});
    return m;
}

/// 高频路由: JsonView 零拷贝提取 type (§4.3, ws_io_transport 收包路径先命中再物化)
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

// ---------------------------------------------------------------------------
// 统一的 toJson / fromJson 声明与顶层序列化接口 (方案 1)
// ---------------------------------------------------------------------------

utilxx_base::Json toJson(const WireHello& msg);
WireHello         helloFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireHelloAck& msg);
WireHelloAck      helloAckFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireUserInput& msg);
WireUserInput     userInputFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireInputAck& msg);
WireInputAck      inputAckMsgFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireCancel& msg);
WireCancel        cancelFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireSelectModel& msg);
WireSelectModel   selectModelFromJson(const utilxx_base::Json& j);

utilxx_base::Json    toJson(const WireInterruptRequest& msg);
WireInterruptRequest interruptRequestFromJson(const utilxx_base::Json& j);

utilxx_base::Json     toJson(const WireInterruptResponse& msg);
WireInterruptResponse interruptResponseFromJson(const utilxx_base::Json& j);

utilxx_base::Json    toJson(const WireInterruptExpired& msg);
WireInterruptExpired interruptExpiredFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireDelta& msg);

utilxx_base::Json toJson(const WireSyncPayload& msg);

utilxx_base::Json toJson(const WireTurnResult& msg);
WireTurnResult    turnResultFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireContextStats& msg);
WireContextStats  contextStatsFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireError& msg);
WireError         errorFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireLog& msg);
WireLog           logFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireGetModel& msg);
WireGetModel      getModelFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireModelInfo& msg);
WireModelInfo     modelInfoFromJson(const utilxx_base::Json& j);

utilxx_base::Json          toJson(const WireGetAppendComponentInfo& msg);
WireGetAppendComponentInfo getAppendComponentInfoFromJson(const utilxx_base::Json& j);

utilxx_base::Json       toJson(const WireAppendComponentInfo& msg);
WireAppendComponentInfo appendComponentInfoMessageFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireGetContext& msg);
WireGetContext    getContextFromJson(const utilxx_base::Json& j);

utilxx_base::Json  toJson(const WireCompactContext& msg);
WireCompactContext compactContextFromJson(const utilxx_base::Json& j);

utilxx_base::Json   toJson(const WireContextMessages& msg);
WireContextMessages contextMessagesFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireListSessions& msg);

utilxx_base::Json toJson(const WireSessionList& msg);

utilxx_base::Json toJson(const WireSwitchSession& msg);

utilxx_base::Json toJson(const WirePluginData& msg);

utilxx_base::Json toJson(const WirePluginDataUp& msg);

utilxx_base::Json toJson(const WireMessageQueueUpdate& msg);

utilxx_base::Json toJson(const WireClearMessageQueue& msg);

utilxx_base::Json toJson(const WireRemoveQueueItem& msg);

utilxx_base::Json toJson(const WireInterruptAndRunNext& msg);

utilxx_base::Json toJson(const WireGetViewMessages& msg);

utilxx_base::Json toJson(const WireViewMessagesPage& msg);

utilxx_base::Json toJson(const WireListDir& msg);

utilxx_base::Json toJson(const WireListDirResult& msg);

utilxx_base::Json toJson(const WireGetPermissionState& msg);

utilxx_base::Json toJson(const WireSetFullAuth& msg);

utilxx_base::Json toJson(const WirePermissionState& msg);

utilxx_base::Json toJson(const WireAddModel& msg);

utilxx_base::Json toJson(const WireAddModelResult& msg);

utilxx_base::Json toJson(const WireRenameSession& msg);

utilxx_base::Json toJson(const WireRenameSessionResult& msg);

utilxx_base::Json toJson(const WireRemoveModel& msg);
WireRemoveModel   removeModelMsgFromJson(const utilxx_base::Json& j);

utilxx_base::Json     toJson(const WireRemoveModelResult& msg);
WireRemoveModelResult removeModelResultMsgFromJson(const utilxx_base::Json& j);

utilxx_base::Json    toJson(const WireHostToolRegister& msg);
WireHostToolRegister hostToolRegisterMsgFromJson(const utilxx_base::Json& j);

utilxx_base::Json      toJson(const WireHostToolUnregister& msg);
WireHostToolUnregister hostToolUnregisterMsgFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireHostToolCall& msg);
WireHostToolCall  hostToolCallMsgFromJson(const utilxx_base::Json& j);

utilxx_base::Json  toJson(const WireHostToolResult& msg);
WireHostToolResult hostToolResultMsgFromJson(const utilxx_base::Json& j);

utilxx_base::Json toJson(const WireAck& msg);
WireAck           ackMsgFromJson(const utilxx_base::Json& j);

/// 统一序列化为 JSON 字符串
std::string serialize(const WireMessage& msg);

/// 统一从 JSON 字符串反序列化为 WireMessage
std::optional<WireMessage> deserialize(std::string_view jsonText);

} // namespace io
} // namespace agent
} // namespace agentxx
