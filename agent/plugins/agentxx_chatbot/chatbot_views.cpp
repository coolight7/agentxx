#include "chatbot_views.h"

#include "chatbot_core.h"
#include "utilxx_base/json.h"
#include "utilxx_base/string_util.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace agentxx {
namespace chatbot {

namespace {

using utilxx_base::Json;

/// 取提示词的第一段非空行 (侧边栏面板只显示一行摘录)
std::string firstLineOf(std::string_view text, size_t maxCodePoints = 60) {
    std::string line;
    size_t      begin = 0;
    while (begin <= text.size()) {
        const size_t end  = text.find('\n', begin);
        std::string  part = trimCopy(text.substr(
            begin,
            end == std::string_view::npos ? std::string_view::npos : end - begin
        ));
        if (!part.empty()) {
            line = std::move(part);
            break;
        }
        if (end == std::string_view::npos) {
            break;
        }
        begin = end + 1;
    }
    if (line.empty()) {
        return {};
    }
    if (utf8CodePointCount(line) > maxCodePoints) {
        return std::string{utf8Truncate(line, maxCodePoints)} + "…";
    }
    return line;
}

} // namespace

bool EngineViews::hasRunningSession(const Input& in) {
    if (in.sessions == nullptr) {
        return false;
    }
    for (const auto& [chatKeyText, state] : *in.sessions) {
        if (state.turn.active) {
            return true;
        }
        if (in.router == nullptr) {
            continue;
        }
        const auto* entry = in.router->entry(chatKeyText);
        if (entry != nullptr && entry->busy) {
            return true;
        }
    }
    return false;
}

PanelSnapshot EngineViews::panelSnapshot(const Input& in) {
    const ChatbotConfig& config = *in.config;
    PanelSnapshot        snapshot;
    snapshot.startupTime = in.startupTimeText != nullptr ? *in.startupTimeText : std::string{};
    const ChatCounters emptyCounters;
    const ChatCounters& globalCounters
        = in.globalCounters != nullptr ? *in.globalCounters : emptyCounters;
    snapshot.received = globalCounters.received;
    snapshot.sent     = globalCounters.sent;
    snapshot.failed   = globalCounters.failed;

    // ---- 账号连接状态 ----
    for (const auto& account : config.accounts) {
        PanelAccountView view;
        view.id    = account.id;
        view.type  = account.type;
        view.state = "unknown";
        if (in.accountStatus != nullptr) {
            const auto it = in.accountStatus->find(account.id);
            if (it != in.accountStatus->end()) {
                try {
                    const auto parsed = Json::parse(it->second);
                    view.state        = parsed.value("state", std::string{"unknown"});
                    view.reason       = parsed.value("reason", std::string{});
                } catch (const std::exception&) {
                    view.state = "unknown";
                }
            }
        }
        snapshot.accounts.push_back(std::move(view));
    }

    // ---- 人设 ----
    for (const auto& persona : config.personas) {
        PanelPersonaView view;
        view.name   = persona.name;
        view.model  = persona.model;
        view.rootId = in.router != nullptr ? in.router->rootIdOf(persona.name)
                                           : std::string{};
        view.mounted = !view.rootId.empty();
        view.chats   = in.router != nullptr ? in.router->activeCount(persona.name) : 0;
        view.chatBudget = static_cast<size_t>(std::max(0, config.behavior.maxChatsPerPersona));
        view.binds      = persona.binds.size();
        view.tools      = persona.tools.size();
        view.promptHead = firstLineOf(persona.prompt.systemPrompt);
        snapshot.personas.push_back(std::move(view));
    }

    // ---- 会话 ----
    std::vector<PanelSessionView> sessions;
    if (in.sessions != nullptr) {
        sessions.reserve(in.sessions->size());
        for (const auto& [chatKeyText, state] : *in.sessions) {
            const ChannelEntry* entry
                = in.router != nullptr ? in.router->entry(chatKeyText) : nullptr;
            const int64_t channelId = entry != nullptr ? entry->channelId : 0;
            // 通道没建起来、也没收过消息的条目不算「已创建的会话」
            if (channelId <= 0 && state.counters.received == 0) {
                continue;
            }
            const ChatKey key   = parseChatKey(chatKeyText);
            const auto    route = in.router != nullptr ? in.router->route(key) : RouteResult{};

            PanelSessionView view;
            view.chatKey = chatKeyText;
            view.title   = ChatbotRouter::titleOf(
                in.router != nullptr ? in.router->chatNameOf(chatKeyText) : std::string{},
                key
            );
            view.persona   = route.personaName;
            view.account   = key.accountId;
            view.chatType  = chatTypeName(key.type);
            view.mode      = chatModeName(route.mode);
            view.sessionId = entry != nullptr ? entry->sessionId : std::string{};
            view.channelId = channelId;
            view.ready     = entry != nullptr && entry->ready;
            view.running   = state.turn.active || (entry != nullptr && entry->busy);
            view.queued    = state.items.size();
            view.turns     = state.counters.turns;
            view.sent      = state.counters.sent;
            view.lastTurnMs   = state.counters.lastTurnMs;
            view.lastActiveMs = state.lastActiveMs;
            sessions.push_back(std::move(view));
        }
    }
    // 正在执行的排最前 (用户最关心), 其余按最近活动时间倒序
    std::sort(
        sessions.begin(),
        sessions.end(),
        [](const PanelSessionView& a, const PanelSessionView& b) {
            if (a.running != b.running) {
                return a.running;
            }
            if (a.lastActiveMs != b.lastActiveMs) {
                return a.lastActiveMs > b.lastActiveMs;
            }
            return a.chatKey < b.chatKey;
        }
    );
    snapshot.sessions = std::move(sessions);
    return snapshot;
}

std::string EngineViews::statusJson(const Input& in) {
    const ChatbotConfig& config = *in.config;
    Json                 out    = Json::object();
    out["startupTime"] = in.startupTimeText != nullptr ? *in.startupTimeText : std::string{};
    // 消息时间按哪个时区显示 (排查“时间对不上”先看这两项)
    out["timezone"]       = timezoneLabelOf(config);
    out["configTimezone"] = config.behavior.timezone;
    out["now"]            = nowClockText(config, "%Y-%m-%d %H:%M:%S");

    Json accounts = Json::array();
    for (const auto& account : config.accounts) {
        Json item = Json::object();
        item["id"]   = account.id;
        item["type"] = account.type;
        bool hasState = false;
        if (in.accountStatus != nullptr) {
            const auto it = in.accountStatus->find(account.id);
            if (it != in.accountStatus->end()) {
                hasState = true;
                try {
                    item["state"] = Json::parse(it->second);
                } catch (const std::exception&) {
                    item["state"] = it->second;
                }
            }
        }
        if (!hasState) {
            item["state"] = Json{{"state", "unknown"}};
        }
        accounts.push_back(std::move(item));
    }
    out["accounts"] = std::move(accounts);

    Json personas = Json::array();
    for (const auto& persona : config.personas) {
        Json item = Json::object();
        item["name"]   = persona.name;
        item["rootId"] = in.router != nullptr ? in.router->rootIdOf(persona.name)
                                              : std::string{};
        item["chats"]  = static_cast<int64_t>(
            in.router != nullptr ? in.router->activeCount(persona.name) : 0
        );
        item["budget"] = config.behavior.maxChatsPerPersona;
        personas.push_back(std::move(item));
    }
    out["personas"] = std::move(personas);

    const OutboundCounters emptyOutbound;
    const OutboundCounters& counters
        = in.outbound != nullptr ? in.outbound->counters() : emptyOutbound;
    Json outboundJson = Json::object();
    outboundJson["sent"]      = static_cast<int64_t>(counters.sent);
    outboundJson["sentParts"] = static_cast<int64_t>(counters.sentParts);
    outboundJson["dropped"]   = static_cast<int64_t>(counters.dropped);
    outboundJson["failed"]    = static_cast<int64_t>(counters.failed);
    outboundJson["activeBlocked"] = static_cast<int64_t>(counters.activeBlocked);
    // 被动回复窗口过期 → 改发 @ 的主动消息的条数
    outboundJson["passiveFallback"] = static_cast<int64_t>(counters.passiveFallback);
    outboundJson["pending"]   = static_cast<int64_t>(
        in.outbound != nullptr ? in.outbound->pendingTotal() : 0
    );
    out["outbound"] = std::move(outboundJson);

    const ChatCounters emptyCounters;
    const ChatCounters& globalCounters
        = in.globalCounters != nullptr ? *in.globalCounters : emptyCounters;
    Json countersJson = Json::object();
    countersJson["received"]   = static_cast<int64_t>(globalCounters.received);
    countersJson["duplicated"] = static_cast<int64_t>(globalCounters.duplicated);
    countersJson["routed"]     = static_cast<int64_t>(globalCounters.routed);
    countersJson["ignored"]    = static_cast<int64_t>(globalCounters.ignored);
    countersJson["woken"]      = static_cast<int64_t>(globalCounters.woken);
    countersJson["wakeMentioned"] = static_cast<int64_t>(globalCounters.wakeMentioned);
    countersJson["aggregated"] = static_cast<int64_t>(globalCounters.aggregated);
    countersJson["turns"]      = static_cast<int64_t>(globalCounters.turns);
    // 会话正在执行一轮时按 next-step 插进本轮的条数
    countersJson["injected"]   = static_cast<int64_t>(globalCounters.injected);
    // 群里“非 @ 消息”的条数: 一直为 0 就说明平台没给「接收所有消息」权限
    countersJson["fullMode"]   = static_cast<int64_t>(globalCounters.fullMode);
    out["counters"]            = std::move(countersJson);

    out["channels"] = static_cast<int64_t>(
        in.router != nullptr ? in.router->channelCount() : 0
    );
    return out.dump();
}

std::string EngineViews::chatInfoJson(const Input& in, std::string_view chatKey) {
    const ChatbotConfig& config = *in.config;
    Json                 out    = Json::object();
    const ChatKey        key    = parseChatKey(chatKey);
    out["chatKey"]  = std::string{chatKey};
    out["account"]  = key.accountId;
    out["chat"]     = key.chatId;
    out["chatType"] = chatTypeName(key.type);
    out["timezone"] = timezoneLabelOf(config);
    if (in.router == nullptr) {
        return out.dump();
    }
    const auto route = in.router->route(key);
    out["persona"]  = route.personaName;
    out["mode"]     = chatModeName(route.mode);
    out["wildcard"] = route.wildcard;
    const int64_t channelId = in.router->find(chatKey);
    out["channelId"]        = channelId;
    if (const auto* entry = in.router->entry(chatKey); entry != nullptr) {
        out["sessionId"] = entry->sessionId;
        out["ready"]     = entry->ready;
        out["busy"]      = entry->busy;
    }
    const SessionState* session = nullptr;
    if (in.sessions != nullptr) {
        const auto it = in.sessions->find(std::string{chatKey});
        if (it != in.sessions->end()) {
            session = &it->second;
        }
    }
    const ChatCounters counters = session != nullptr ? session->counters : ChatCounters{};
    Json countersJson = Json::object();
    countersJson["received"]   = static_cast<int64_t>(counters.received);
    countersJson["sent"]       = static_cast<int64_t>(counters.sent);
    countersJson["dropped"]    = static_cast<int64_t>(counters.dropped);
    countersJson["failed"]     = static_cast<int64_t>(counters.failed);
    countersJson["duplicated"] = static_cast<int64_t>(counters.duplicated);
    countersJson["wakeMentioned"] = static_cast<int64_t>(counters.wakeMentioned);
    countersJson["turns"]      = static_cast<int64_t>(counters.turns);
    countersJson["injected"]   = static_cast<int64_t>(counters.injected);
    countersJson["lastTurnMs"] = counters.lastTurnMs;
    // 本会话里来自群「全量消息」事件的条数 (`always` 会话靠它判断平台权限)
    countersJson["fullMode"]   = static_cast<int64_t>(counters.fullMode);
    out["counters"]            = std::move(countersJson);
    out["buffered"] = session != nullptr ? static_cast<int64_t>(session->items.size()) : 0;
    // 上一轮为什么开始 (`mentioned` / `window_expired` / `buffer_full` ...)
    out["lastWakeReason"] = session != nullptr ? session->turn.wakeReason : std::string{};
    return out.dump();
}

} // namespace chatbot
} // namespace agentxx
