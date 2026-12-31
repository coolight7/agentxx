#include "agentxx/agent/io/plugin_channel_agent_io.h"

#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <utility>

namespace agentxx {
namespace agent {

PluginChannelAgentIO::PluginChannelAgentIO(asio::any_io_executor ex, int64_t channelId) :
    EmbeddedClientAgentIO(std::move(ex)),
    channelId_(channelId) {}

// ---------------------------------------------------------------------------
// 管理器发起的事件
// ---------------------------------------------------------------------------

void PluginChannelAgentIO::notifyReady(std::string_view rootId, std::string_view model) {
    // 投递期间持有自身: 这类通知由管理器发起, 投递出去之后通道可能已被关闭并摘掉
    // 记录 —— 只捕 `this` 时闭包会在对象销毁后执行
    auto self = shared_from_this();
    postToClientThread([self, rootId = std::string{rootId}, model = std::string{model}]() {
        utilxx_base::Json payload = utilxx_base::Json::object();
        payload["rootId"]         = rootId;
        payload["sessionId"]      = self->sessionId();
        payload["model"]          = model;
        self->emit(AGENTXX_PLUGIN_CHANNEL_EVT_READY, 0, {}, &payload);
    });
}

void PluginChannelAgentIO::notifyError(std::string code, std::string message) {
    auto self = shared_from_this();
    postToClientThread([self, code = std::move(code), message = std::move(message)]() {
        utilxx_base::Json payload = utilxx_base::Json::object();
        payload["code"]           = code;
        payload["message"]        = message;
        self->emit(AGENTXX_PLUGIN_CHANNEL_EVT_ERROR, 0, message, &payload);
    });
}

void PluginChannelAgentIO::notifyClosed(std::string_view reason) {
    auto self = shared_from_this();
    postToClientThread([self, reason = std::string{reason}]() {
        utilxx_base::Json payload = utilxx_base::Json::object();
        payload["reason"]         = reason;
        self->emit(AGENTXX_PLUGIN_CHANNEL_EVT_CLOSED, 0, {}, &payload);
    });
}

// ---------------------------------------------------------------------------
// 中断应答
// ---------------------------------------------------------------------------

int64_t PluginChannelAgentIO::pendingInterruptId() const {
    return pendingInterruptId_.load(std::memory_order_acquire);
}

bool PluginChannelAgentIO::submitInterrupt(int64_t interruptId, utilxx_base::Json values) {
    const bool ok = submitInterruptResponse(interruptId, std::move(values));
    if (ok) {
        int64_t expected = interruptId;
        pendingInterruptId_.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
    }
    return ok;
}

// ---------------------------------------------------------------------------
// 被动回调
// ---------------------------------------------------------------------------

void PluginChannelAgentIO::emit(
    int32_t                  kind,
    int64_t                  interruptId,
    std::string_view         text,
    const utilxx_base::Json* payload
) {
    if (!eventFn_) {
        return;
    }
    try {
        eventFn_(kind, interruptId, text, payload);
    } catch (const std::exception& e) {
        XX_LOGE("[runtime] channel #{} event callback threw: {}", channelId_, e.what());
    } catch (...) {
        XX_LOGE("[runtime] channel #{} event callback threw unknown exception", channelId_);
    }
}

void PluginChannelAgentIO::emitDeltaText(
    std::string_view msgId,
    std::string_view kind,
    std::string_view text
) {
    (void)msgId;
    const bool isText = (kind != "thinking");
    if (isText) {
        turnText_ += text;
        segmentText_ += text;
    }
    emit(
        isText ? AGENTXX_PLUGIN_CHANNEL_EVT_DELTA_TEXT : AGENTXX_PLUGIN_CHANNEL_EVT_DELTA_THINKING,
        0,
        text,
        nullptr
    );
}

void PluginChannelAgentIO::emitDeltaEvent(const WireDelta& delta) {
    using T = WireDelta::Type;
    using R = ViewMessage::Role;
    switch (delta.type) {
        // 历史行 (整条下发): 插件侧的 TURN_START / TOOL_START / TOOL_END 从这里派生,
        // 不再有专门的 tool_start/tool_end 增量
        case T::InsertMessage:
        case T::UpdateMessage: {
            if (!delta.message) {
                break;
            }
            const auto& msg = *delta.message;
            if (msg.role == R::User || msg.role == R::Event) {
                // 用户行 (轮次开始): 重置本轮累积, 交 TURN_START 事件
                turnText_.clear();
                segmentText_.clear();
                lastSegment_.clear();
                utilxx_base::Json payload = utilxx_base::Json::object();
                payload["msgId"]          = msg.id;
                payload["startTimeMs"]    = msg.startTimeMs;
                if (!msg.attachments.empty()) {
                    utilxx_base::Json atts = utilxx_base::Json::array();
                    for (const auto& att : msg.attachments) {
                        utilxx_base::Json one = att.toJson();
                        // dataUrl 体积大: 通道事件只给元数据 (需要内容时走附件路径)
                        one.erase("data_url");
                        atts.push_back(std::move(one));
                    }
                    payload["attachments"] = std::move(atts);
                }
                emit(AGENTXX_PLUGIN_CHANNEL_EVT_TURN_START, 0, msg.text, &payload);
                break;
            }
            if (msg.role == R::Tool && msg.tool) {
                if (!msg.tool->toolFinished) {
                    // 工具行写入 = 调用开始: 正文段被工具打断, 记下已产出的那一段
                    if (!segmentText_.empty()) {
                        lastSegment_ = segmentText_;
                        segmentText_.clear();
                    }
                    utilxx_base::Json payload = utilxx_base::Json::object();
                    payload["msgId"]          = msg.id;
                    payload["toolName"]       = msg.tool->toolName;
                    payload["toolCallId"]     = msg.tool->toolCallId;
                    payload["arguments"]      = msg.text;
                    emit(AGENTXX_PLUGIN_CHANNEL_EVT_TOOL_START, 0, {}, &payload);
                } else {
                    utilxx_base::Json payload = utilxx_base::Json::object();
                    payload["msgId"]          = msg.id;
                    payload["toolName"]       = msg.tool->toolName;
                    payload["toolCallId"]     = msg.tool->toolCallId;
                    payload["result"]         = msg.tool->toolResult;
                    // 终态名 (ok/failed/interrupted/canceled), 不再传布尔 hasError
                    payload["status"]
                        = std::string{agentxx::util::toolStatusName(msg.tool->status)};
                    emit(AGENTXX_PLUGIN_CHANNEL_EVT_TOOL_END, 0, {}, &payload);
                }
                break;
            }
            if (msg.role == R::Tip && msg.tip) {
                // 提示行 (服务端写入展示历史的 Role::Tip): 派生成 TIP 事件
                utilxx_base::Json payload = utilxx_base::Json::object();
                switch (msg.tip->tipLevel) {
                    case ViewMessage::TipLevel::Warning:
                        payload["level"] = "warning";
                        break;
                    case ViewMessage::TipLevel::Error:
                        payload["level"] = "error";
                        break;
                    default:
                        payload["level"] = "info";
                        break;
                }
                emit(AGENTXX_PLUGIN_CHANNEL_EVT_TIP, 0, msg.text, &payload);
                break;
            }
            // 其它角色 (assistant/think 的定稿行): 正文已经以 token 发出, 不重复派生
            break;
        }
        case T::StreamBegin:
        case T::TextToken:
        case T::ThinkToken: {
            // 合批关闭时逐 token 走到这里 (合批开启时这些增量在 [onDelta] 里就
            // 被攒起来, 由 [emitDeltaText] 统一交出)
            if (delta.type == T::StreamBegin) {
                break;
            }
            const bool isText = (delta.type == T::TextToken);
            if (isText) {
                turnText_ += delta.text;
                segmentText_ += delta.text;
            }
            emit(
                isText ? AGENTXX_PLUGIN_CHANNEL_EVT_DELTA_TEXT
                       : AGENTXX_PLUGIN_CHANNEL_EVT_DELTA_THINKING,
                0,
                delta.text,
                nullptr
            );
            break;
        }
        case T::GenStatus: {
            utilxx_base::Json payload = utilxx_base::Json::object();
            payload["phase"]          = std::string{io::genPhaseToString(delta.genPhase)};
            payload["toolName"]       = delta.toolName;
            emit(AGENTXX_PLUGIN_CHANNEL_EVT_GEN_STATUS, 0, {}, &payload);
            break;
        }
        case T::TurnStart:
        case T::TurnEnd:
        case T::NodeStart:
        case T::NodeEnd:
        case T::StreamEnd:
        default:
            // 轮次/节点标记与纯界面 op: 插件关心的是对话内容与工具, 不是渲染细节
            break;
    }
}

void PluginChannelAgentIO::onTurnResult(const WireTurnResult& result) {
    // 先把积压的正文交出去, 再交本轮结束 (顺序对插件有意义)
    flushDeltaBatch();
    if (!segmentText_.empty()) {
        lastSegment_ = segmentText_;
        segmentText_.clear();
    }

    // text = 本轮最后一个非空正文段 (工具调用之后那段), payload.fullText 是整轮拼接
    utilxx_base::Json payload = utilxx_base::Json::object();
    payload["hasError"]       = result.hasError;
    payload["errorMessage"]   = result.errorMessage;
    payload["interrupted"]    = result.interrupted;
    payload["startTimeMs"]    = result.startTimeMs;
    payload["durationMs"]     = result.durationMs;
    payload["tps"]            = lastTps_;
    payload["fullText"]       = turnText_;
    emit(AGENTXX_PLUGIN_CHANNEL_EVT_TURN_END, 0, lastSegment_, &payload);

    turnText_.clear();
    segmentText_.clear();
    lastSegment_.clear();
}

void PluginChannelAgentIO::onContextStats(const WireContextStats& stats) {
    utilxx_base::Json payload = utilxx_base::Json::object();
    payload["contextTokens"]    = stats.contextTokens;
    payload["maxContextTokens"] = stats.maxContextTokens;
    payload["tps"]              = stats.tps;
    payload["usage"]            = utilxx_base::Json{
        {"promptTokens",       stats.promptTokens      },
        {"completionTokens",   stats.completionTokens  },
        {"totalTokens",        stats.totalTokens       },
        {"cachedPromptTokens", stats.cachedPromptTokens},
    };
    lastTps_ = stats.tps;
    emit(AGENTXX_PLUGIN_CHANNEL_EVT_CONTEXT_STATS, 0, {}, &payload);
}

void PluginChannelAgentIO::onServerReady() {
    // 就绪事件由管理器发 (它知道根 id 与模型名): 这里不重复发
}

void PluginChannelAgentIO::onPeerMessage(WireMessage msg) {
    std::visit(
        [this](auto&& m) {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, WirePendingInterrupts>) {
                // 待处理中断全量列表: 只关心本通道会话的中断, 新增条目发询问事件,
                // 从列表里消失的已见条目发过期事件
                std::set<int64_t> nowPending;
                for (const auto& item : m.items) {
                    if (item.sessionId != sessionId()) {
                        continue;
                    }
                    nowPending.insert(item.interruptId);
                    if (seenPendingInterrupts_.contains(item.interruptId)) {
                        continue;
                    }
                    const int64_t id = item.interruptId;
                    auto ch = beginInterrupt(item.agentId, item.sessionId, id);
                    pendingInterruptId_.store(id, std::memory_order_release);

                    utilxx_base::Json payload = utilxx_base::Json::object();
                    payload["id"]             = id;
                    payload["node"]           = item.node;
                    payload["handle"]         = item.handle;
                    payload["argJson"]        = item.argJson;
                    emit(AGENTXX_PLUGIN_CHANNEL_EVT_INTERRUPT, id, {}, &payload);

                    auto self = shared_from_this();
                    asio::co_spawn(
                        ex_,
                        [self, id, ch]() -> asio::awaitable<void> {
                            co_await self->awaitInterruptResponse(id, ch);
                        },
                        asio::detached
                    );
                }
                for (const auto id : seenPendingInterrupts_) {
                    if (nowPending.contains(id)) {
                        continue;
                    }
                    expireInterrupt(id);
                    int64_t expected = id;
                    pendingInterruptId_.compare_exchange_strong(
                        expected,
                        0,
                        std::memory_order_acq_rel
                    );
                    utilxx_base::Json payload = utilxx_base::Json::object();
                    payload["id"]             = id;
                    emit(AGENTXX_PLUGIN_CHANNEL_EVT_INTERRUPT_EXPIRED, id, {}, &payload);
                }
                seenPendingInterrupts_ = std::move(nowPending);
            } else if constexpr (std::is_same_v<T, WireReply>) {
                // user_input 的应答 (data 里带 status/delivery/itemId): 转成受理事件
                if (m.data.is_object() && m.data.contains("status")) {
                    utilxx_base::Json payload = utilxx_base::Json::object();
                    payload["status"]   = m.data.value("status", std::string{});
                    payload["delivery"] = m.data.value("delivery", std::string{});
                    payload["itemId"]   = m.data.value("itemId", std::string{});
                    payload["reason"]   = m.data.value("reason", std::string{});
                    payload["detail"]   = m.data.value("detail", std::string{});
                    payload["ok"]       = m.ok;
                    emit(AGENTXX_PLUGIN_CHANNEL_EVT_INPUT_ACK, 0, {}, &payload);
                }
            } else if constexpr (std::is_same_v<T, WireMessageQueueUpdate>) {
                utilxx_base::Json payload = utilxx_base::Json::object();
                payload["state"]          = m.state;
                utilxx_base::Json items   = utilxx_base::Json::array();
                for (const auto& item : m.items) {
                    items.push_back(utilxx_base::Json{
                        {"id",          item.id         },
                        {"text",        item.text       },
                        {"createdAtMs", item.createdAtMs},
                    });
                }
                payload["items"] = std::move(items);
                emit(AGENTXX_PLUGIN_CHANNEL_EVT_QUEUE_STATE, 0, {}, &payload);
            } else {
                ClientAgentIOBase::onPeerMessage(WireMessage{std::move(m)});
            }
        },
        std::move(msg)
    );
}

} // namespace agent
} // namespace agentxx
