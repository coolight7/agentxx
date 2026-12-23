#pragma once

/// 面板与状态输出（EngineViews）
///
/// 侧边栏「机器人」栏快照、`chatbot_status` 全局状态与会话摘要都从同一份运行态读取，
/// 面板与状态字段因此同源。从 `chatbot_engine.cpp` 拆出，只读，不改会话状态。
#include "chatbot_config.h"
#include "chatbot_engine_state.h"
#include "chatbot_outbound.h"
#include "chatbot_panel.h"
#include "chatbot_router.h"
#include "chatbot_types.h"

#include <map>
#include <string>
#include <string_view>

namespace agentxx {
namespace chatbot {

class EngineViews {
public:

    /// 输出要用到的运行态（只读；都由 `ChatbotEngine` 提供）
    struct Input {
        const ChatbotConfig*                                  config        = nullptr;
        const ChatbotRouter*                                  router        = nullptr;
        const ChatbotOutbound*                                outbound      = nullptr;
        const std::map<std::string, SessionState, std::less<>>* sessions      = nullptr;
        const std::map<std::string, std::string, std::less<>>*  accountStatus = nullptr;
        const ChatCounters*                                   globalCounters = nullptr;
        const std::string*                                    startupTimeText = nullptr;
    };

    /// 是否有会话正在执行一轮（面板刷新周期据此决定要不要继续转动加载动画）
    static bool hasRunningSession(const Input& in);

    /// 侧边栏「机器人」栏用的快照 (只在插件 io 线程调用)
    static PanelSnapshot panelSnapshot(const Input& in);

    /// 全局计数与状态 (JSON)
    static std::string statusJson(const Input& in);

    /// 会话状态摘要 (JSON; `/agentxx-cmd info` 用)
    static std::string chatInfoJson(const Input& in, std::string_view chatKey);
};

} // namespace chatbot
} // namespace agentxx
