#pragma once

/// 关键词命令分派（CommandHandler）
///
/// 命中 `config.commands` 的命令按模式走三条路：本地回复（outbound）、固定动作
/// （cancel / task）与模型提示词（投给会话并记一轮记账）；未命中返回 false 回到聚合缓冲。
/// 命令模板变量（`{platform}` / `{chat}` / `{now}` …）也在本文件生成。
/// 从 `chatbot_engine.cpp` 拆出，供 `ChatbotEngine::onInbound` 调用。
#include "chatbot_config.h"
#include "chatbot_core.h"
#include "chatbot_engine_state.h"
#include "chatbot_outbound.h"
#include "chatbot_router.h"
#include "chatbot_types.h"

#include "asio/awaitable.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace agentxx {
namespace chatbot {

class CommandHandler {
public:

    /// 分派一条命令要用到的会话状态与外部入口（都由 `ChatbotEngine` 提供）
    struct Host {
        const ChatbotConfig*  config        = nullptr;
        ChatbotRouter*        router        = nullptr;
        ChatbotOutbound*      outbound      = nullptr;
        const ChatbotRuntime* runtime       = nullptr;
        SessionState*         state         = nullptr;
        ChatCounters*         globalCounters = nullptr;
        uint64_t*             activitySeq   = nullptr;
        const std::string*    startupTimeText = nullptr;
        std::function<void()> notifyChanged;
    };

    /// 处理一条关键词命令；返回 true = 已被命令消费（不进模型）
    static asio::awaitable<bool> handle(
        Host                host,
        std::string         chatKeyText,
        const InboundEvent& event,
        const ParsedCommand& command
    );

private:

    /// 命令模板变量
    static std::map<std::string, std::string, std::less<>> commandVars(
        const Host&         host,
        const std::string&  chatKeyText,
        const InboundEvent& event
    );
};

} // namespace chatbot
} // namespace agentxx
