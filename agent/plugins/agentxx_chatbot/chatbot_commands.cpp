#include "chatbot_commands.h"

#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <string>
#include <utility>

namespace agentxx {
namespace chatbot {

namespace {

constexpr const char* kLogTag = "chatbot";

using utilxx_base::Json;

} // namespace

std::map<std::string, std::string, std::less<>> CommandHandler::commandVars(
    const Host&         host,
    const std::string&  chatKeyText,
    const InboundEvent& event
) {
    const ChatbotConfig& config    = *host.config;
    const ChatbotRuntime& runtime  = *host.runtime;
    std::map<std::string, std::string, std::less<>> vars;
    const ChatKey key   = parseChatKey(chatKeyText);
    const auto    route = host.router != nullptr ? host.router->route(key) : RouteResult{};
    const ChatCounters counters = host.state != nullptr ? host.state->counters : ChatCounters{};

    vars["platform"]   = platformLabelOf(runtime, key.accountId);
    vars["account"]    = key.accountId;
    vars["chat"]       = key.chatId;
    vars["chatType"]   = chatTypeName(key.type);
    vars["chatName"]   = displayNameOf(event.chatName, key.chatId);
    vars["persona"]    = route.personaName;
    vars["mode"]       = chatModeName(route.mode);
    vars["sender"]     = displayNameOf(event.senderName, event.senderId, 64);
    vars["senderRole"] = event.senderRole;
    vars["text"]       = event.text;
    // `now` 是真正的当前时间 (以前给的也是启动时间, “当前”与“启动于”就分不开了)
    vars["now"]        = nowClockText(config, "%Y-%m-%d %H:%M:%S");
    vars["uptime"]     = host.startupTimeText != nullptr ? *host.startupTimeText : std::string{};
    vars["timezone"]   = timezoneLabelOf(config);
    vars["received"]   = std::to_string(counters.received);
    vars["sent"]       = std::to_string(counters.sent);
    vars["dropped"]    = std::to_string(counters.dropped);
    vars["failed"]     = std::to_string(counters.failed);
    vars["duplicated"] = std::to_string(counters.duplicated);
    if (host.router != nullptr) {
        const int64_t channelId = host.router->find(chatKeyText);
        // 没有通道时不要显示一个孤立的 `-`: 用户看不出这是"会话还没建"还是"取不到"。
        // 本地命令不建通道, 所以首条命令必然是未建状态。
        vars["channelId"] = channelId > 0 ? std::to_string(channelId) : std::string{"未建"};
        if (!route.personaName.empty()) {
            const auto* persona = config.findPersona(route.personaName);
            vars["model"]       = persona != nullptr ? persona->model : std::string{};
        }
    }
    std::string commandList;
    for (const auto& command : config.commands) {
        // 根命令本身等同 help, 列表里只列带子命令的写法 (不然会重复一项)
        if (command.name == kCommandRoot) {
            continue;
        }
        if (!commandList.empty()) {
            commandList += ", ";
        }
        commandList += command.name;
    }
    vars["commandList"] = commandList;
    return vars;
}

asio::awaitable<bool> CommandHandler::handle(
    Host                host,
    std::string         chatKeyText,
    const InboundEvent& event,
    const ParsedCommand& command
) {
    const ChatbotConfig&  config  = *host.config;
    const ChatbotRuntime& runtime = *host.runtime;
    SessionState&         state   = *host.state;
    ChatbotRouter*        router  = host.router;
    ChatbotOutbound*      outbound = host.outbound;
    const auto notify = [&host]() {
        if (host.notifyChanged) {
            host.notifyChanged();
        }
    };

    const CommandDef* def = nullptr;
    for (const auto& item : config.commands) {
        if (item.name == command.name) {
            def = &item;
            break;
        }
    }
    if (def == nullptr) {
        co_return false;
    }
    auto  vars   = commandVars(host, chatKeyText, event);
    vars["args"] = command.args;
    ++state.counters.routed;
    XX_LOGI(
        "[{}] matched command '{}' (mode={}, chat '{}')",
        kLogTag,
        def->name,
        commandModeName(def->mode),
        chatKeyText
    );

    const ChatKey key = parseChatKey(chatKeyText);

    if (def->mode == CommandMode::Local) {
        OutboundMessage message;
        message.accountId      = key.accountId;
        message.type           = key.type;
        message.chatId         = key.chatId;
        message.text           = renderTemplate(def->reply, vars);
        message.passiveReplyTo = event.platformMessageId;
        message.replyToRef     = event.replyRef;
        if (outbound != nullptr) {
            outbound->enqueueDirect(key, std::move(message));
        }
        notify();
        co_return true;
    }

    if (def->mode == CommandMode::Action) {
        if (def->action == kCommandActionCancel) {
            const int64_t channelId = router != nullptr ? router->find(chatKeyText) : 0;
            if (channelId > 0 && runtime.cancel) {
                runtime.cancel(channelId);
            }
            if (!def->reply.empty()) {
                OutboundMessage message;
                message.accountId      = key.accountId;
                message.type           = key.type;
                message.chatId         = key.chatId;
                message.text           = renderTemplate(def->reply, vars);
                message.passiveReplyTo = event.platformMessageId;
                if (outbound != nullptr) {
                    outbound->enqueueDirect(key, std::move(message));
                }
            }
            notify();
            co_return true;
        }
        if (def->action == kCommandActionTask) {
            // 后台任务: `submit <要做的事>` / `list` / `status [id]` / `cancel [id|all]`
            std::string reply;
            if (runtime.taskCommand) {
                reply = co_await runtime.taskCommand(chatKeyText, command.args);
            } else {
                reply = "后台任务不可用 (当前主程序没有 async work 入口)";
            }
            OutboundMessage message;
            message.accountId      = key.accountId;
            message.type           = key.type;
            message.chatId         = key.chatId;
            message.text           = std::move(reply);
            message.passiveReplyTo = event.platformMessageId;
            message.replyToRef     = event.replyRef;
            if (outbound != nullptr && !message.text.empty()) {
                outbound->enqueueDirect(key, std::move(message));
            }
            notify();
            co_return true;
        }
        // clear (本期未实现: 只提示)
        XX_LOGW("[{}] command action '{}' is not implemented in this version", kLogTag, def->action);
        notify();
        co_return true;
    }

    // model: 把渲染后的提示词作为一条单独输入投给会话 (需要通道)
    const auto route = router != nullptr ? router->route(key) : RouteResult{};
    std::string err;
    const int64_t channelId = router != nullptr
                                  ? co_await router->acquire(
                                        key,
                                        route,
                                        ChatbotRouter::titleOf(event.chatName, key),
                                        ++(*host.activitySeq),
                                        err
                                    )
                                  : 0;
    if (channelId <= 0) {
        XX_LOGW("[{}] model command delivery failed: {}", kLogTag, err);
        co_return true;
    }
    if (router != nullptr && router->isBusy(channelId)) {
        // 正在跑一轮: 这条命令作为下一条输入排队即可 (不打断当前轮)
        XX_LOGD("[{}] model command queued while the channel was busy (chat '{}')", kLogTag, chatKeyText);
    }
    Json input = Json::object();
    input["text"]     = renderTemplate(def->prompt, vars);
    input["delivery"] = "next-turn";
    if (runtime.sendInput) {
        const int32_t rc = co_await runtime.sendInput(channelId, input.dump());
        if (rc != 0) {
            CounterSink{state.counters, *host.globalCounters}.bump(&ChatCounters::failed);
            XX_LOGW("[{}] model command delivery failed (code {})", kLogTag, rc);
        }
    }
    // 这也算一轮: 让工具能拿到被动回复 id
    auto& turn            = state.turn;
    turn.active           = true;
    turn.chatKey          = chatKeyText;
    turn.personaName      = route.personaName;
    turn.sentCount        = 0;
    turn.modelSent        = false;
    turn.hadMention       = true;
    turn.wakeReason       = "command";
    turn.mode             = (key.type == ChatType::Private && route.mode == ChatMode::Mention)
                                ? ChatMode::Always
                                : route.mode;
    turn.startedAtMs      = monotonicNowMs();
    turn.lastPassiveMsgId = event.platformMessageId;
    turn.messages.clear();
    TurnMessage commandMessage;
    commandMessage.index             = 1;
    commandMessage.platformMessageId = event.platformMessageId;
    commandMessage.replyRef          = event.replyRef;
    commandMessage.senderMentionId   = event.senderMentionId;
    commandMessage.senderName        = event.senderName;
    commandMessage.mentionedMe       = true;
    commandMessage.timestampMs       = event.timestampMs;
    turn.messages.push_back(std::move(commandMessage));
    notify();
    co_return true;
}

} // namespace chatbot
} // namespace agentxx
