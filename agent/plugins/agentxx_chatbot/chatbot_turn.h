#pragma once

/// 一轮输入组装（TurnAssembler）
///
/// 把缓冲里的一批入站消息拼成给模型的输入 JSON，并更新本轮记账（编号、被动回复 id、
/// 是否被 @、唤醒原因、本轮模式）。只做组装：不投递，也不碰通道与定时器。
/// 从 `chatbot_engine.cpp` 拆出，供 `ChatbotEngine::flush` 调用。
#include "chatbot_config.h"
#include "chatbot_engine_state.h"
#include "chatbot_router.h"
#include "chatbot_types.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace chatbot {

class TurnAssembler {
public:

    /// 组装一次输入要用到的会话状态与只读配置（都由 `ChatbotEngine` 提供）
    struct Input {
        const ChatbotConfig*  config   = nullptr;
        const ChatbotRouter*  router   = nullptr;
        const ChatbotRuntime* runtime  = nullptr;
        SessionState*         state    = nullptr;
        uint64_t*             activitySeq    = nullptr;
        ChatCounters*         globalCounters = nullptr;
    };

    /// 生成一次输入 JSON
    ///
    /// - [in] 当前会话状态、配置与计数（`state` 的待发提示与本轮记账会被更新）
    /// - `chatKeyText`: 会话键（`account|type|chatId`）
    /// - [reason] 唤醒原因码（写进输入块，见 [wakeReasonNote]）
    /// - [delivery] 投递模式: `next-turn` = 排队成新一轮; `next-step` = 插进正在跑的这轮
    /// - [hasAttachments] 非空时写回“本次是否带了多模态附件”（投递被拒时据此重试）
    static std::string assemble(
        const Input&                     in,
        const std::string&               chatKeyText,
        const std::vector<InboundEvent>& batch,
        std::string_view                 reason,
        std::string_view                 delivery,
        bool*                            hasAttachments = nullptr
    );
};

} // namespace chatbot
} // namespace agentxx
