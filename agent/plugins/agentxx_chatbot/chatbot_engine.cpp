#include "chatbot_commands.h"
#include "chatbot_engine.h"
#include "chatbot_turn.h"

#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"

#include <algorithm>
#include <chrono>

namespace agentxx {
namespace chatbot {

namespace {

constexpr const char* kLogTag = "chatbot";

using utilxx_base::Json;

/// 一轮输入里单条原文的截断说明 (原文仍在历史里, 模型可经 chatbot_history 取)
constexpr const char* kTruncatedNotice = "…（本条内容过长已截断）";

/// 账号上线后多久仍没收到群全量消息就提示“去开平台权限”
constexpr int64_t kFullModeHintDelayMs = 180000;

/// 包一层: 协程体的异常在这里记日志, 不让它被 `asio::detached` 默默忽略
///
/// 写成普通函数 (不是 lambda) 才能让帧自己持有入参 —— 项目约定: 不要用内联调用的
/// lambda 协程作为 enqueue 参数, 帧里只有闭包指针, 闭包可能比协程先死。
asio::awaitable<void> runLogged(const char* tag, asio::awaitable<void> body) {
    try {
        co_await std::move(body);
    } catch (const std::exception& e) {
        XX_LOGW("[{}] dispatcher coroutine threw: {}", tag, e.what());
    }
    co_return;
}

/// 去掉输入 JSON 里的 `attachments` (投递被拒时的重试形态)
///
/// 主程序对附件有条数与单文件大小上限, 超限时把**整条输入**判为参数错误 (连正文
/// 一起丢掉)。重试只去掉附件即可: 渲染好的输入块里已经有文件名/大小/路径, 模型
/// 仍能知道收到了什么。解析失败时原样返回 (宁可报错也不要改坏报文)。
std::string withoutAttachments(const std::string& inputJson) {
    try {
        auto input = Json::parse(inputJson);
        if (!input.is_object()) {
            return inputJson;
        }
        input.erase("attachments");
        return input.dump();
    } catch (const std::exception&) {
        return inputJson;
    }
}

} // namespace

int64_t ChatbotEngine::nowMs() {
    return monotonicNowMs();
}

std::string ChatbotEngine::messageClockText(
    int64_t timestampMs,
    int32_t timestampOffsetMinutes
) const {
    return messageClockOf(config_, timestampMs, timestampOffsetMinutes);
}

std::string ChatbotEngine::currentTimeText(std::string_view pattern) const {
    return nowClockText(config_, pattern);
}

std::string ChatbotEngine::timezoneText() const {
    return timezoneLabelOf(config_);
}

void ChatbotEngine::init(
    asio::any_io_executor ex,
    ChatbotConfig         config,
    ChatbotRouter*        router,
    ChatbotOutbound*      outbound,
    Runtime               runtime
) {
    ex_       = std::move(ex);
    config_   = std::move(config);
    router_   = router;
    outbound_ = outbound;
    runtime_  = std::move(runtime);
    stopped_  = false;
    // 启动时间也按配置的时区显示: 命令模板里给人看的“启动于”与消息时间用同一个时区
    startupTimeText_ = currentTimeText("%Y-%m-%d %H:%M:%S");
}

void ChatbotEngine::buildRoutes() {
    if (router_ == nullptr) {
        return;
    }
    ChatbotRouter::Hooks hooks;
    hooks.open  = [this](
                     std::string_view personaName,
                     std::string_view sessionId,
                     std::string_view title
                 ) -> asio::awaitable<int64_t> {
        if (!runtime_.openChannel) {
            co_return 0;
        }
        co_return co_await runtime_.openChannel(
            std::string{personaName},
            std::string{sessionId},
            std::string{title}
        );
    };
    hooks.close = [this](int64_t channelId) {
        if (runtime_.closeChannel) {
            runtime_.closeChannel(channelId);
        }
    };
    router_->build(config_, config_.behavior.maxChatsPerPersona, std::move(hooks));
}

constexpr size_t kMaxSessionStates = 512;

SessionState& ChatbotEngine::stateOf(const std::string& chatKey) {
    if (sessions_.size() >= kMaxSessionStates && sessions_.find(chatKey) == sessions_.end()) {
        // 会话状态按会话键只增不减会随群聊/私聊越积越多: 到上限时回收最久没活动且
        // 当前空闲的一条 (正在跑一轮的、通道还开着的不动)
        auto victim = sessions_.end();
        for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
            if (it->second.turn.active) {
                continue;
            }
            if (router_ != nullptr && router_->find(it->first) > 0) {
                continue;
            }
            if (victim == sessions_.end()
                || it->second.lastActiveMs < victim->second.lastActiveMs) {
                victim = it;
            }
        }
        if (victim != sessions_.end()) {
            sessions_.erase(victim);
        }
    }
    return sessions_[chatKey];
}

void ChatbotEngine::shutdown() {
    stopped_ = true;
    for (auto& [key, state] : sessions_) {
        (void)key;
        if (state.timer) {
            state.timer->cancel();
            // 连对象一起放掉: 插件 io 线程随后会停, 定时器不能留到它的 io_context
            // 析构之后 (那时 service 已失效, 再析构就是读已释放内存)
            state.timer.reset();
        }
        state.items.clear();
        state.chars = 0;
    }
    // 停掉后不再展示活跃会话: 一次释放全部会话状态 (重启后重新积累)
    sessions_.clear();
    // 自检定时器同样不能留到插件 io 线程停止之后
    for (auto& [accountId, timer] : fullModeHintTimers_) {
        (void)accountId;
        if (timer) {
            timer->cancel();
            timer.reset();
        }
    }
    fullModeHintTimers_.clear();
}

/* ==================== 状态变化通知 ==================== */

void ChatbotEngine::setChangeHook(std::function<void()> hook) {
    changeHook_ = std::move(hook);
}

void ChatbotEngine::notifyChanged() {
    if (changeHook_) {
        changeHook_();
    }
}

void ChatbotEngine::spawn(asio::awaitable<void> work) {
    asio::co_spawn(ex_, runLogged(kLogTag, std::move(work)), asio::detached);
}

/* ==================== 平台事件 ==================== */

void ChatbotEngine::onPlatformState(
    std::string_view accountId,
    PlatformState    state,
    std::string_view reason
) {
    Json item = Json::object();
    item["state"]  = platformStateName(state);
    item["reason"] = std::string{reason};
    setAccountStatus(accountId, item.dump());
    // 面板上的账号状态随之变化
    notifyChanged();
    XX_LOGI(
        "[{}] account '{}' connection state: {}{}{}",
        kLogTag,
        std::string{accountId},
        platformStateName(state),
        reason.empty() ? "" : " (",
        std::string{reason}
    );
    // 上线后起一次自检: 群全量消息一直不来就提示去开平台权限
    if (state == PlatformState::Online) {
        scheduleFullModeHint(accountId);
    }
}

bool ChatbotEngine::hasAlwaysGroupBind() const {
    for (const auto& persona : config_.personas) {
        for (const auto& bind : persona.binds) {
            if (bind.type == ChatType::Group && bind.mode == ChatMode::Always) {
                return true;
            }
        }
    }
    return false;
}

void ChatbotEngine::scheduleFullModeHint(std::string_view accountId) {
    // 只对“群聊绑定成 always”的配置提示: 其它模式本来就不靠全量消息
    if (!hasAlwaysGroupBind() || !ex_) {
        return;
    }
    const std::string id{accountId};
    const auto        seen = accountFullModeSeen_.find(id);
    if (seen != accountFullModeSeen_.end() && seen->second) {
        return; // 已经收到过全量消息, 平台权限是开的
    }
    if (fullModeHintTimers_.count(id) != 0) {
        return; // 一次会话只提示一次
    }
    auto timer = std::make_shared<asio::steady_timer>(ex_);
    timer->expires_after(std::chrono::milliseconds(kFullModeHintDelayMs));
    fullModeHintTimers_[id] = timer;
    timer->async_wait([this, id](const auto& ec) {
        if (ec || stopped_) {
            return;
        }
        const auto it = accountFullModeSeen_.find(id);
        if (it != accountFullModeSeen_.end() && it->second) {
            return;
        }
        XX_LOGW(
            "[{}] account '{}' has received no group full-message {} minutes after coming online, but the config has a group chat bound as "
            "always: when the platform does not give the bot the receive-all-messages ability, the group only pushes messages that mention the bot, "
            "so always equals mention in groups. This switch has to be changed by the group owner: group chat top right -> "
            "group settings -> group members -> tap the bot avatar -> profile top right 'Settings' -> set 'messages the bot can receive' "
            "to 'all messages in the group'; if that entry is missing, remove the bot from the group and add it again "
            "(the developer console has no such option), then reconnect the plugin after granting. Use chatbot_status to check "
            "accounts[].state.fullModeMessage / atMessage to see what the platform actually pushed",
            kLogTag,
            id,
            kFullModeHintDelayMs / 60000
        );
    });
}

void ChatbotEngine::setAccountStatus(std::string_view accountId, std::string json) {
    accountStatus_[std::string{accountId}] = std::move(json);
}

void ChatbotEngine::prepareAttachments(const std::string& chatKey, InboundEvent& event) {
    (void)chatKey;
    const std::string policy = config_.behavior.attachmentsFetch;
    for (auto& attachment : event.attachments) {
        if (attachment.localPath.empty() && !attachment.url.empty() && policy == "url") {
            // 直给平台 URL: 不写入磁盘, 由模型自己拉远端
            continue;
        }
        if (!attachment.localPath.empty()) {
            continue;
        }
        // download / auto: 交给入口文件注入的下载实现 (它在插件 io 线程上经主程序的
        // 网络表写入磁盘, 完成后再写回 `localPath`; 失败时保留 URL 由模型自己拉)
        if (runtime_.downloadAttachment) {
            runtime_.downloadAttachment(event.accountId, attachment);
        }
    }
}

void ChatbotEngine::appendHistory(const std::string& chatKey, const InboundEvent& event) {
    auto& state = stateOf(chatKey);
    HistoryItem item;
    item.index                  = ++state.historyIndex;
    item.timestampMs            = event.timestampMs;
    item.timestampOffsetMinutes = event.timestampOffsetMinutes;
    item.senderName             = displayNameOf(event.senderName, event.senderId, 64);
    item.senderRole             = event.senderRole;
    item.text                   = event.text;
    item.platformMessageId      = event.platformMessageId;
    item.mentionedMe            = event.mentionedMe();
    item.attachmentCount        = static_cast<int>(event.attachments.size());
    item.delivered              = false;
    state.history.push_back(std::move(item));
    const size_t keep = static_cast<size_t>(std::max(0, config_.behavior.historyKeep));
    while (state.history.size() > keep && keep > 0) {
        state.history.pop_front();
    }
    if (keep == 0) {
        state.history.clear();
    }
}

bool ChatbotEngine::mergeDuplicateInto(
    const std::string&  chatKeyText,
    SessionState&       state,
    const InboundEvent& event
) {
    bool upgraded = false;
    // 1) 还在缓冲里: 合并 (补空 + @ 取更可靠的来源)
    for (auto it = state.items.rbegin(); it != state.items.rend(); ++it) {
        if (it->platformMessageId != event.platformMessageId) {
            continue;
        }
        const size_t beforeChars = utf8CodePointCount(it->text);
        upgraded                 = mergeSameMessage(*it, event);
        const size_t afterChars  = utf8CodePointCount(it->text);
        if (afterChars > beforeChars) {
            state.chars += afterChars - beforeChars;
        }
        break;
    }
    // 2) 历史里那条也补一下 (`chatbot_history` 看到的是它)
    for (auto it = state.history.rbegin(); it != state.history.rend(); ++it) {
        if (it->platformMessageId != event.platformMessageId) {
            continue;
        }
        it->mentionedMe = it->mentionedMe || event.mentionedMe();
        if (it->text.empty()) {
            it->text = event.text;
        }
        break;
    }
    XX_LOGD(
        "[{}] duplicate message merged (chat '{}', msgId={}, mention={}, wake now={})",
        kLogTag,
        chatKeyText,
        event.platformMessageId,
        mentionSelfSourceName(event.mentionSelf),
        upgraded
    );
    return upgraded;
}

asio::awaitable<void> ChatbotEngine::onInbound(InboundEvent event) {
    if (stopped_) {
        co_return;
    }
    if (event.accountId.empty() || event.chatId.empty()) {
        co_return;
    }
    if (event.timestampMs <= 0) {
        // 平台没给时间 (调试注入也常不填): 用本机时钟顶上, 否则这条消息既不能参与
        // 排序, 也拿不到显示用的钟点
        event.timestampMs = systemNowMs();
    }
    ++activitySeq_;

    ChatKey key;
    key.accountId = event.accountId;
    key.type      = event.type;
    key.chatId    = event.chatId;
    const std::string chatKeyText = key.key();
    auto&             state       = stateOf(chatKeyText);
    CounterSink       tally{state.counters, globalCounters_};
    tally.bump(&ChatCounters::received);
    if (event.fromFullMode) {
        // 群「全量消息」事件: 平台没开「接收所有消息」时这种事件恒为 0
        tally.bump(&ChatCounters::fullMode);
        accountFullModeSeen_[event.accountId] = true;
    }

    // ---- 去重 (同一 msg_id 可能重复推送) ----
    if (!event.platformMessageId.empty()) {
        auto [it, inserted] = dedupe_.try_emplace(
            event.accountId,
            DedupeRing(static_cast<size_t>(std::max(16, config_.behavior.dedupeCapacity)))
        );
        if (it->second.seenOrAdd(event.platformMessageId)) {
            tally.bump(&ChatCounters::duplicated);
            // 全量模式下「@ 了我」的消息会按 `GROUP_MESSAGE_CREATE` 与
            // `GROUP_AT_MESSAGE_CREATE` 各推一次: 两份携带的信息不一样 (一份有正文与附件,
            // 另一份一定带 @ 语义)。直接丢掉后到的那份会让「该唤醒的没唤醒」,
            // 所以把新信息并进缓冲里那条, 若因此变成「@ 了我」就立刻唤醒。
            if (mergeDuplicateInto(chatKeyText, state, event)) {
                co_await flush(chatKeyText, "mentioned");
            }
            co_return;
        }
    }

    // ---- 路由 ----
    auto route = router_ != nullptr ? router_->route(key) : RouteResult{};
    if (!route.found || route.mode == ChatMode::Off) {
        tally.bump(&ChatCounters::ignored);
        // 第一次碰到这个会话就打成 info 并给出可抄的配置行: 拿到平台 id 本身不容易
        // (群号 / QQ 号都不对, 要用 openid), 这条日志里的 chatId 就是要填的值。
        // 之后降为 debug, 以免没人管的群刷屏。
        if (state.counters.ignored == 1) {
            XX_LOGI(
                "[{}] chat '{}' has no matching bind, message dropped; to handle it add an entry to personas[].bind.chats "
                "here: type={}, id=\"{}\" (mode: mention/always)",
                kLogTag,
                chatKeyText,
                chatTypeName(key.type),
                key.chatId
            );
        } else {
            XX_LOGD(
                "[{}] message belongs to no enabled persona, dropped (chat '{}')",
                kLogTag,
                chatKeyText
            );
        }
        co_return;
    }
    tally.bump(&ChatCounters::routed);

    if (!event.chatName.empty() && router_ != nullptr) {
        router_->rememberChatName(chatKeyText, event.chatName);
    }

    // ---- 原文截断 (原文仍留在历史里) ----
    const size_t inboundLimit
        = static_cast<size_t>(std::max(100, config_.behavior.inboundMaxChars));
    if (utf8CodePointCount(event.text) > inboundLimit) {
        event.text = std::string{utf8Truncate(event.text, inboundLimit)} + kTruncatedNotice;
    }

    appendHistory(chatKeyText, event);

    // ---- 关键词命令 (不进聚合缓冲) ----
    const ParsedCommand command = parseCommand(event.text, config_.commands);
    if (command.matched) {
        if (co_await handleCommand(chatKeyText, event, command)) {
            co_return;
        }
    }

    // ---- 聚合缓冲 ----
    prepareAttachments(chatKeyText, event);
    const size_t chars = utf8CodePointCount(event.text);
    state.items.push_back(std::move(event));
    state.chars        += chars;
    state.lastActiveMs  = nowMs();
    if (state.items.size() > 1) {
        tally.bump(&ChatCounters::aggregated);
    }
    // 排队条数变了: 侧边栏面板要重画
    notifyChanged();

    // 私聊里 `mention` 等同 `always` (单聊消息本来就是直接发给机器人的)
    ChatMode mode = route.mode;
    if (key.type == ChatType::Private && mode == ChatMode::Mention) {
        mode = ChatMode::Always;
    }
    const bool mentioned = state.items.back().mentionedMe();

    // 背压: 达到上限先投再开新窗口
    const size_t maxItems = static_cast<size_t>(std::max(1, config_.behavior.aggregateMaxItems));
    const size_t maxChars = static_cast<size_t>(std::max(100, config_.behavior.aggregateMaxChars));
    if (state.items.size() >= maxItems || state.chars >= maxChars) {
        XX_LOGW(
            "[{}] chat '{}' aggregation buffer reached the limit ({} items / {} chars), delivering a batch first",
            kLogTag,
            chatKeyText,
            state.items.size(),
            state.chars
        );
        co_await flush(chatKeyText, "buffer_full");
        co_return;
    }

    if (mentioned) {
        // 被 @ 立刻唤醒 (不等窗口)
        co_await flush(chatKeyText, "mentioned");
        co_return;
    }
    if (mode == ChatMode::Always) {
        // 每来一条重置窗口, 到期唤醒
        const int32_t windowMs = std::max(0, config_.behavior.aggregateWindowMs);
        if (windowMs <= 0) {
            co_await flush(chatKeyText, "always_immediate");
            co_return;
        }
        if (!state.timer) {
            state.timer = std::make_shared<asio::steady_timer>(ex_);
        }
        state.timer->expires_after(std::chrono::milliseconds(windowMs));
        const std::string chatKeyCopy = chatKeyText;
        state.timer->async_wait([this, chatKeyCopy](const auto& ec) {
            if (ec || stopped_) {
                return;
            }
            spawn(flush(chatKeyCopy, "window_expired"));
        });
    }
    // `mention` 模式下的普通消息: 只进缓冲, 跟下一次被 @ 一起带上去
}

/* ==================== 拼接与投递 ==================== */

asio::awaitable<void> ChatbotEngine::flush(std::string chatKeyText, std::string_view reason) {
    if (stopped_) {
        co_return;
    }
    auto sessionIt = sessions_.find(chatKeyText);
    if (sessionIt == sessions_.end()) {
        co_return;
    }
    auto& state = sessionIt->second;
    if (state.items.empty()) {
        co_return;
    }
    CounterSink tally{state.counters, globalCounters_};
    if (state.timer) {
        state.timer->cancel();
    }

    const ChatKey key   = parseChatKey(chatKeyText);
    const auto    route = router_ != nullptr ? router_->route(key) : RouteResult{};
    if (!route.found || route.mode == ChatMode::Off) {
        state.items.clear();
        state.chars = 0;
        notifyChanged();
        co_return;
    }

    // 通道正在跑一轮: **不**攒到 TURN_END, 按 `next-step` 插进本轮 ——
    // 主程序在下一个 modelcall 边界把它写进上下文 (drainPendingSessionInputs),
    // 模型不用等这一轮跑完就能知道群里又说了什么 (见 README §2.1)
    const int64_t existingChannel = router_ != nullptr ? router_->find(chatKeyText) : 0;
    const bool    running = router_ != nullptr && existingChannel > 0
                            && router_->isBusy(existingChannel);
    if (running) {
        XX_LOGD(
            "[{}] chat '{}' is running a turn, {} messages inserted into this turn as next-step (reason: {})",
            kLogTag,
            chatKeyText,
            state.items.size(),
            std::string{reason}
        );
    }

    std::string err;
    const std::string title = ChatbotRouter::titleOf(
        state.items.back().chatName,
        key
    );
    const int64_t channelId = router_ != nullptr
                                  ? co_await router_->acquire(key, route, title, ++activitySeq_, err)
                                  : 0;
    if (channelId <= 0) {
        tally.bump(&ChatCounters::failed);
        state.pendingNotice = "上一条消息投递失败: " + err;
        XX_LOGW("[{}] chat '{}' delivery failed: {}", kLogTag, chatKeyText, err);
        // 保留缓冲 (下次有消息时一起投), 但别无限增长
        const size_t maxItems
            = static_cast<size_t>(std::max(1, config_.behavior.aggregateMaxItems));
        while (state.items.size() > maxItems) {
            state.chars -= utf8CodePointCount(state.items.front().text);
            state.items.pop_front();
            tally.bump(&ChatCounters::dropped);
        }
        if (state.items.empty()) {
            state.chars = 0;
        }
        notifyChanged();
        co_return;
    }

    std::vector<InboundEvent> batch(state.items.begin(), state.items.end());
    state.items.clear();
    state.chars = 0;
    state.stale = false;
    tally.bump(&ChatCounters::woken);
    if (reason == "mentioned") {
        tally.bump(&ChatCounters::wakeMentioned);
    }
    // 排队被取走: 面板上的条数要归零
    notifyChanged();

    bool                 hasAttachments = false;
    TurnAssembler::Input assemblerInput;
    assemblerInput.config         = &config_;
    assemblerInput.router         = router_;
    assemblerInput.runtime        = &runtime_;
    assemblerInput.state          = &state;
    assemblerInput.activitySeq    = &activitySeq_;
    assemblerInput.globalCounters = &globalCounters_;
    const std::string inputJson   = TurnAssembler::assemble(
        assemblerInput,
        chatKeyText,
        batch,
        reason,
        // 正在跑一轮 → next-step (插进本轮); 否则排队成新一轮
        running ? "next-step" : "next-turn",
        &hasAttachments
    );
    int32_t rc = runtime_.sendInput ? co_await runtime_.sendInput(channelId, inputJson) : -1;
    if (rc != 0 && hasAttachments) {
        // 附件被拒 (超出主程序的单文件大小/条数上限): 去掉附件重投一次
        // - 主程序对这类输入返回参数错误, 整条输入 (含正文) 都不会进上下文;
        //   而渲染好的输入块里已写清文件名/大小/路径, 只丢多模态附件不影响模型
        //   知道“收到了什么”。不重试的话现象是“群里发了视频后机器人再也不出声”
        const std::string retryJson = withoutAttachments(inputJson);
        const int32_t     retryRc
            = runtime_.sendInput ? co_await runtime_.sendInput(channelId, retryJson) : -1;
        XX_LOGW(
            "[{}] chat '{}' input with attachments rejected (code {}), {} (code {})",
            kLogTag,
            chatKeyText,
            rc,
            retryRc == 0 ? "retried without attachments" : "retry without attachments also failed",
            retryRc
        );
        rc = retryRc;
    }
    if (rc != 0) {
        // 投递失败: 把原文标进下一轮元信息, 并计数 (不重投, 避免重复上下文)
        state.pendingNotice = "上一条消息投递失败 (运行时错误码 " + std::to_string(rc) + ")";
        tally.bump(&ChatCounters::failed);
        XX_LOGW(
            "[{}] chat '{}' delivery failed (channel {}, code {})",
            kLogTag,
            chatKeyText,
            channelId,
            rc
        );
        if (running) {
            // 插不进本轮: 放回缓冲队首, 等本轮 TURN_END 再投 —— 内容不能丢
            state.items.insert(state.items.begin(), batch.begin(), batch.end());
            for (const auto& item : batch) {
                state.chars += utf8CodePointCount(item.text);
            }
            state.stale = true;
            notifyChanged();
        }
        co_return;
    }
    XX_LOGI(
        "[{}] delivered {} messages to chat '{}' (channel {}, reason: {})",
        kLogTag,
        batch.size(),
        chatKeyText,
        channelId,
        std::string{reason}
    );
    notifyChanged();
}

/* ==================== 命令 ==================== */

asio::awaitable<bool> ChatbotEngine::handleCommand(
    const std::string&   chatKeyText,
    const InboundEvent&  event,
    const ParsedCommand& command
) {
    CommandHandler::Host host;
    host.config          = &config_;
    host.router          = router_;
    host.outbound        = outbound_;
    host.runtime         = &runtime_;
    host.state           = &stateOf(chatKeyText);
    host.globalCounters  = &globalCounters_;
    host.activitySeq     = &activitySeq_;
    host.startupTimeText = &startupTimeText_;
    host.notifyChanged   = [this]() { notifyChanged(); };
    co_return co_await CommandHandler::handle(
        std::move(host),
        chatKeyText,
        event,
        command
    );
}

/* ==================== 通道事件 ==================== */

void ChatbotEngine::onChannelReady(int64_t channelId) {
    if (router_ == nullptr) {
        return;
    }
    router_->markReady(channelId, true);
    const auto chatKey = router_->chatKeyOfChannel(channelId);
    if (chatKey.empty()) {
        notifyChanged();
        return;
    }
    // 通道就绪时如果有积压, 立刻投 (例如首条消息在 root init 期间到达)
    auto& state = stateOf(chatKey);
    if (!state.items.empty()) {
        spawn(flush(chatKey, "channel_ready"));
    }
    notifyChanged();
}

void ChatbotEngine::onChannelTurnStart(int64_t channelId) {
    if (router_ == nullptr) {
        return;
    }
    router_->markBusy(channelId, true);
    const auto chatKey = router_->chatKeyOfChannel(channelId);
    if (chatKey.empty()) {
        notifyChanged();
        return;
    }
    auto&       state = stateOf(chatKey);
    state.turn.active = true;
    state.lastActiveMs = nowMs();
    if (state.turn.startedAtMs == 0) {
        state.turn.startedAtMs = nowMs();
    }
    CounterSink{state.counters, globalCounters_}.bump(&ChatCounters::turns);
    // 面板左侧的加载动画靠这次变化启动
    notifyChanged();
}

void ChatbotEngine::onChannelTurnEnd(
    int64_t          channelId,
    std::string_view text,
    std::string_view payloadJson
) {
    if (router_ == nullptr) {
        return;
    }
    router_->markBusy(channelId, false);
    const auto chatKey = router_->chatKeyOfChannel(channelId);
    if (chatKey.empty()) {
        return;
    }
    auto& state = stateOf(chatKey);

    Json payload;
    try {
        payload = payloadJson.empty() ? Json::object() : Json::parse(std::string{payloadJson});
    } catch (const std::exception&) {
        payload = Json::object();
    }
    const bool interrupted = payload.value("interrupted", false);
    const bool hasError    = payload.value("hasError", false);
    const double durationMs = payload.value("durationMs", 0.0);
    state.counters.lastTurnMs = static_cast<int64_t>(durationMs);
    if (!state.turn.active || state.turn.chatKey != chatKey) {
        // 不是本插件发起的一轮 (例如用户从 TUI 直接投了一条): 只更新忙状态
        state.turn.active = false;
    }

    // 本轮正文先落到记账里: 兜底发送要用它 (`text` 是本轮最后一段正文)
    if (!text.empty()) {
        state.turn.lastAssistantText.assign(text);
    }
    // 兜底发送: 模型一次都没调工具时按 fallbackReply 发最后一段正文
    if (state.turn.active && !state.turn.modelSent && !interrupted && !hasError) {
        fallbackSend(chatKey, state.turn);
    }
    state.turn.active = false;

    // 本轮结束时把积压的消息一次性带走 (要求 5 的核心行为)
    if (!state.items.empty()) {
        spawn(flush(chatKey, "turn_end"));
    }
    // 一轮结束: 面板左侧的加载动画停下 (flush 内部也会通知一次, 由入口合并)
    notifyChanged();
}

void ChatbotEngine::onChannelClosed(int64_t channelId, std::string_view payloadJson) {
    if (router_ == nullptr) {
        return;
    }
    const auto chatKey = router_->chatKeyOfChannel(channelId);
    router_->markReady(channelId, false);
    router_->markBusy(channelId, false);
    XX_LOGI(
        "[{}] channel {} closed ({}), the context of chat '{}' stays in the session store",
        kLogTag,
        channelId,
        std::string{payloadJson},
        chatKey
    );
    notifyChanged();
}

void ChatbotEngine::onChannelInterrupt(
    int64_t          channelId,
    int64_t          interruptId,
    std::string_view payloadJson
) {
    Json payload;
    try {
        payload = payloadJson.empty() ? Json::object() : Json::parse(std::string{payloadJson});
    } catch (const std::exception&) {
        payload = Json::object();
    }
    const std::string node = payload.value("node", std::string{});
    // 权限询问: 群里没人盯着弹窗, 按配置自动放行/拒绝
    if (node == "permission") {
        const bool allow = config_.behavior.humanInLoop != "auto-deny";
        const std::string values = allow
                                       ? R"_({"values":{"decision":"true","remember":false,"fullAuth":false}})_"
                                       : R"_({"values":{"decision":"false","remember":false,"fullAuth":false}})_";
        if (runtime_.respondInterrupt) {
            runtime_.respondInterrupt(channelId, interruptId, values);
        }
        XX_LOGI(
            "[{}] permission request answered automatically as {} (channel {})",
            kLogTag,
            allow ? "auto-allow" : "auto-deny",
            channelId
        );
        return;
    }
    // 其它中断 (未来的表单类 HIL) 一律按取消应答, 避免会话卡住
    if (runtime_.respondInterrupt) {
        runtime_.respondInterrupt(channelId, interruptId, R"_({"values":{}})_");
    }
    XX_LOGW(
        "[{}] unknown interrupt type '{}' answered as cancel (channel {})",
        kLogTag,
        node,
        channelId
    );
}

void ChatbotEngine::onChannelDeltaText(int64_t channelId, std::string_view text) {
    if (router_ == nullptr || text.empty()) {
        return;
    }
    const auto chatKey = router_->chatKeyOfChannel(channelId);
    if (chatKey.empty()) {
        return;
    }
    auto& state = stateOf(chatKey);
    // 只留最后一段 (兜底发送用它), 不做累积 —— 累积会把整轮思考都发到群里
    state.turn.lastAssistantText.assign(text);
}

/* ==================== 兜底发送 ==================== */

void ChatbotEngine::fallbackSend(const std::string& chatKey, TurnContext& turn) {
    const std::string policy = config_.behavior.fallbackReply;
    if (policy == "never") {
        return;
    }
    // `mention`: 本轮被 @ 时兜底。`always` 会话本来就不需要 @, 所以模式也要算进来
    // —— 只看 `hadMention` 会把 always 会话里“没被 @ 的那一轮”整段丢掉:
    // 模型把回答写在正文里而没调工具时, 群里一个字都发不出去 (表现为“@ 了才回”)。
    if (policy == "mention" && !turn.hadMention && turn.mode != ChatMode::Always) {
        return;
    }
    const std::string text = trimCopy(turn.lastAssistantText);
    if (text.empty()) {
        return;
    }
    // 模型这轮明确表示不说话 (正文只有「保持安静」这类标记): 兜底也不能把它发出去
    if (isSilenceReply(text)) {
        XX_LOGI("[{}] this turn's text is the silence marker, not sending a fallback (chat '{}'): {}", kLogTag, chatKey, text);
        return;
    }
    const ChatKey key = parseChatKey(chatKey);
    OutboundRequest request;
    request.text         = text;
    request.passiveMsgId = defaultPassiveMsgId(chatKey);
    // 被动回复窗口过期时改发主动消息要 @ 原说话人
    if (!request.passiveMsgId.empty()) {
        mentionTargetOf(
            chatKey,
            request.passiveMsgId,
            request.mentionOpenId,
            request.mentionName
        );
    }
    if (outbound_ == nullptr) {
        return;
    }
    const auto outcome = outbound_->submit(key, request, turn.sentCount);
    if (outcome.ok) {
        ++turn.sentCount;
        turn.modelSent = true;
        auto& state    = stateOf(chatKey);
        CounterSink{state.counters, globalCounters_}.bump(&ChatCounters::sent);
        outbound_->noteFallback(chatKey);
        notifyChanged();
        XX_LOGI("[{}] the model did not call the send tool, sent the last text block as a fallback (chat '{}')", kLogTag, chatKey);
    } else if (!outcome.reason.empty()) {
        XX_LOGW("[{}] fallback send failed: {}", kLogTag, outcome.reason);
    }
}

/* ==================== 工具侧入口 ==================== */

std::string ChatbotEngine::resolveChatKey(std::string_view threadId) const {
    if (threadId.empty() || router_ == nullptr) {
        return {};
    }
    // 工具的 thread_id 就是会话 id (sessionId); 反查会话键
    const std::string chatKey = router_->chatKeyOfSession(threadId);
    if (!chatKey.empty()) {
        return chatKey;
    }
    // 也接受直接传 `account|type|chatId` (主会话里调试时用)
    const ChatKey key = parseChatKey(threadId);
    if (key.valid() && router_->route(key).found) {
        return key.key();
    }
    return {};
}

TurnContext* ChatbotEngine::turnOf(std::string_view chatKey) {
    auto it = sessions_.find(std::string{chatKey});
    return it == sessions_.end() ? nullptr : &it->second.turn;
}

const TurnContext* ChatbotEngine::turnOf(std::string_view chatKey) const {
    auto it = sessions_.find(std::string{chatKey});
    return it == sessions_.end() ? nullptr : &it->second.turn;
}

std::vector<HistoryItem> ChatbotEngine::historyOf(std::string_view chatKey, size_t limit) const {
    std::vector<HistoryItem> out;
    auto                     it = sessions_.find(std::string{chatKey});
    if (it == sessions_.end()) {
        return out;
    }
    const auto& history = it->second.history;
    const size_t take   = limit == 0 || limit >= history.size() ? history.size() : limit;
    const size_t begin  = history.size() - take;
    for (size_t i = begin; i < history.size(); ++i) {
        out.push_back(history[i]);
    }
    return out;
}

ChatCounters ChatbotEngine::countersOf(std::string_view chatKey) const {
    auto it = sessions_.find(std::string{chatKey});
    return it == sessions_.end() ? ChatCounters{} : it->second.counters;
}

bool ChatbotEngine::setMode(std::string_view chatKey, ChatMode mode, std::string& err) {
    if (router_ == nullptr) {
        err = "路由表未就绪";
        return false;
    }
    const ChatKey key = parseChatKey(chatKey);
    if (!key.valid()) {
        err = "会话键非法 (期望 `account|group|chatId`)";
        return false;
    }
    auto route = router_->route(key);
    if (!route.found) {
        err = "该会话不属于任何已配置的人设";
        return false;
    }
    router_->setModeOverride(chatKey, mode);
    // 改成 `off` 时清空缓冲 (不投旧消息)
    if (mode == ChatMode::Off) {
        auto& state = stateOf(std::string{chatKey});
        state.items.clear();
        state.chars = 0;
        if (state.timer) {
            state.timer->cancel();
        }
    }
    notifyChanged();
    return true;
}

void ChatbotEngine::noteToolSend(std::string_view chatKey) {
    auto it = sessions_.find(std::string{chatKey});
    if (it == sessions_.end()) {
        return;
    }
    it->second.turn.modelSent = true;
    ++it->second.turn.sentCount;
    CounterSink{it->second.counters, globalCounters_}.bump(&ChatCounters::sent);
    notifyChanged();
}

std::string ChatbotEngine::defaultPassiveMsgId(std::string_view chatKey) const {
    auto it = sessions_.find(std::string{chatKey});
    if (it == sessions_.end()) {
        return {};
    }
    if (!it->second.turn.lastPassiveMsgId.empty()) {
        return it->second.turn.lastPassiveMsgId;
    }
    if (!it->second.turn.messages.empty()) {
        return it->second.turn.messages.back().platformMessageId;
    }
    return {};
}

bool ChatbotEngine::mentionTargetOf(
    std::string_view chatKey,
    std::string_view platformMessageId,
    std::string&     openId,
    std::string&     name
) const {
    if (platformMessageId.empty()) {
        return false;
    }
    auto it = sessions_.find(std::string{chatKey});
    if (it == sessions_.end()) {
        return false;
    }
    // 从新往旧找: 同一个 msgId 正常只有一条, 重复到达的也已合并
    const auto& messages = it->second.turn.messages;
    for (auto r = messages.rbegin(); r != messages.rend(); ++r) {
        if (r->platformMessageId != platformMessageId) {
            continue;
        }
        openId = r->senderMentionId;
        name   = r->senderName;
        return true;
    }
    return false;
}

void ChatbotEngine::noteAssistantText(std::string_view chatKey, std::string_view text) {
    auto it = sessions_.find(std::string{chatKey});
    if (it == sessions_.end()) {
        return;
    }
    it->second.turn.lastAssistantText.assign(text);
}

asio::awaitable<void> ChatbotEngine::sendTaskResultToChannel(int64_t channelId, std::string inputJson) {
    if (runtime_.sendInput) {
        const int32_t rc = co_await runtime_.sendInput(channelId, inputJson);
        if (rc != 0) {
            XX_LOGW(
                "[{}] async work result delivery rejected (channel {}, code {})",
                kLogTag,
                channelId,
                rc
            );
        }
    }
    co_return;
}

bool ChatbotEngine::deliverTaskResult(std::string_view chatKey, std::string_view text) {
    if (stopped_ || text.empty() || router_ == nullptr || !runtime_.sendInput) {
        return false;
    }
    const int64_t channelId = router_->find(chatKey);
    if (channelId <= 0) {
        // 会话通道还没建 / 已被回收: 由调用方改用 outbound 直接发
        return false;
    }
    Json input        = Json::object();
    input["text"]     = std::string{text};
    input["delivery"] = "next-turn";
    // 投递是异步的: 这里只保证“已交给运行时”, 失败只记日志 (调用方此时已经回到
    // “不要再用 outbound 发一遍”的判定上, 重发会变成两条)
    const std::string inputJson = input.dump();
    spawn(sendTaskResultToChannel(channelId, inputJson));
    XX_LOGI("[{}] async work result handed to chat '{}' (channel {})", kLogTag, chatKey, channelId);
    notifyChanged();
    return true;
}

/* ==================== 面板与状态输出 ==================== */

EngineViews::Input ChatbotEngine::viewsInput() const {
    EngineViews::Input in;
    in.config          = &config_;
    in.router          = router_;
    in.outbound        = outbound_;
    in.sessions        = &sessions_;
    in.accountStatus   = &accountStatus_;
    in.globalCounters  = &globalCounters_;
    in.startupTimeText = &startupTimeText_;
    return in;
}

bool ChatbotEngine::hasRunningSession() const {
    return EngineViews::hasRunningSession(viewsInput());
}

PanelSnapshot ChatbotEngine::panelSnapshot() const {
    return EngineViews::panelSnapshot(viewsInput());
}

std::string ChatbotEngine::statusJson() const {
    return EngineViews::statusJson(viewsInput());
}

std::string ChatbotEngine::chatInfoJson(std::string_view chatKey) const {
    return EngineViews::chatInfoJson(viewsInput(), chatKey);
}

} // namespace chatbot
} // namespace agentxx
