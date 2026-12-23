#include "chatbot_turn.h"

#include "chatbot_core.h"
#include "chatbot_time.h"
#include "utilxx_base/json.h"
#include "utilxx_base/string_util.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

namespace agentxx {
namespace chatbot {

namespace {

using utilxx_base::Json;

namespace fs = std::filesystem;

/// 小文本文件读取: 成功把内容写进 `out` 并返回 true
///
/// - 只读**已经写入磁盘**的本地路径 (远端 URL 不读)
/// - 上限由 `behavior.attachments.inlineTextMaxBytes` 给 (0 = 关)
/// - 判文本: 不含 NUL 字节且是合法 UTF-8 (二进制文件混进输入会把后面的内容搅乱)
/// - 读失败 (权限/文件没了) 一律当"不能内联", 调用方退回只给路径
bool inlineTextFile(const MediaRef& attachment, std::string& out) {
    if (attachment.localPath.empty() || attachment.sizeBytes == 0) {
        return false;
    }
    const fs::path path = utilxx_base::utf8ToPath(attachment.localPath);
    std::error_code ec;
    const auto      size = fs::file_size(path, ec);
    if (ec || size == 0) {
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::string content(static_cast<size_t>(size), '\0');
    in.read(content.data(), static_cast<std::streamsize>(size));
    const auto read = static_cast<size_t>(in.gcount());
    content.resize(read);
    if (content.empty()) {
        return false;
    }
    // 含 NUL 的一律当二进制 (文本可能是任意编码, 但不会是 UTF-8 + NUL)
    if (content.find('\0') != std::string::npos) {
        return false;
    }
    // 只看"是不是合法 UTF-8": 文件里出现 U+FFFD (合法的替换字符) 不算乱码,
    // 所以放行占位符 (allowBackstop = true), 只拒真正的非法字节
    if (!utilxx_base::utf8IsAvail(content, /*allowBackstop=*/true)) {
        return false;
    }
    out = std::move(content);
    return true;
}

/// 该附件是否值得内联 (大小与配置允许)
bool shouldInlineTextFile(const MediaRef& attachment, int32_t limitBytes) {
    if (limitBytes <= 0) {
        return false;
    }
    if (attachment.localPath.empty()) {
        return false;
    }
    if (attachment.sizeBytes > static_cast<uint64_t>(limitBytes)) {
        return false;
    }
    return true;
}

} // namespace

std::string TurnAssembler::assemble(
    const Input&                     in,
    const std::string&               chatKeyText,
    const std::vector<InboundEvent>& batch,
    std::string_view                 reason,
    std::string_view                 delivery,
    bool*                            hasAttachments
) {
    if (hasAttachments != nullptr) {
        *hasAttachments = false;
    }
    const ChatbotConfig& config = *in.config;
    const ChatKey        key    = parseChatKey(chatKeyText);
    auto&                state  = *in.state;
    const auto route = in.router != nullptr ? in.router->route(key) : RouteResult{};
    // 中途插入 (`next-step` 且本轮就在跑): 编号接着上一段排, 本轮记账不复位 ——
    // 模型看到的是同一轮里又插进来一段, `replyTo` 仍按本轮统一编号取
    const bool midTurn = delivery == "next-step" && state.turn.active;

    // 缓冲内按平台时间排序 (同一时间保持到达顺序), 再重新编号
    std::vector<InboundEvent> ordered = batch;
    std::stable_sort(
        ordered.begin(),
        ordered.end(),
        [](const InboundEvent& a, const InboundEvent& b) {
            return a.timestampMs < b.timestampMs;
        }
    );

    InputBlockOptions blockOpt;
    blockOpt.type = key.type;
    for (const auto& item : ordered) {
        if (!item.chatName.empty()) {
            blockOpt.chatName = item.chatName;
            break;
        }
    }
    blockOpt.chatId             = key.chatId;
    blockOpt.includeContextHint = config.behavior.injectContextHint;
    blockOpt.platformLabel      = platformLabelOf(*in.runtime, key.accountId);
    // 当前时间 + 时区一起告诉模型: 消息前的 `[MM-DD HH:MM]` 与它是什么关系,
    // 否则模型会拿自己假设的时区去对时间 (总觉得与所在地区对不上)
    {
        const std::string nowClock = nowClockText(config, "%Y-%m-%d %H:%M");
        if (!nowClock.empty()) {
            const bool followPlatform
                = config.behavior.timezoneSpec.kind == TimezoneSpec::Kind::Auto;
            blockOpt.currentTimeNote = "当前时间 " + nowClock + " ("
                                       + timezoneLabelOf(config)
                                       + "); 每条消息前的 [MM-DD HH:MM] 是平台给的发送时间"
                                       + (followPlatform ? ", 时区取自平台时间戳"
                                                         : ", 与它同一时区");
        }
    }
    if (!state.pendingNotice.empty()) {
        blockOpt.hintExtra = state.pendingNotice;
        state.pendingNotice.clear();
    }
    if (midTurn) {
        // 让模型知道这段是插进来的: 不要因为"上一句已经答完了"就忽略它
        if (!blockOpt.hintExtra.empty()) {
            blockOpt.hintExtra += "\n";
        }
        blockOpt.hintExtra += "这一轮还在执行中, 下面这段是中途插进来的新消息, 现在就可以看到; "
                              "回复时用到的编号与本轮前面那段是同一套";
    }

    std::vector<InputMessageView> views;
    std::vector<TurnMessage>      turnMessages;
    Json                          attachments = Json::array();
    size_t                        attachmentBudget
        = static_cast<size_t>(std::max(0, config.behavior.attachmentsMaxPerMessage));
    std::string lastPassiveMsgId;
    std::string lastMentionMsgId;
    bool        hadMention = false;
    /// 本轮里 @ 了机器人的消息编号 (`[#n]` 的 n), 用来写「唤醒原因」
    std::vector<int> mentionIndexes;

    int index = 0;
    if (midTurn) {
        // 接着上一段的编号往下排: 模型手上的 `[#n]` 与 `replyTo` 用同一套
        for (const auto& existing : state.turn.messages) {
            index = std::max(index, existing.index);
        }
    }
    for (const auto& item : ordered) {
        InputMessageView view;
        view.index           = ++index;
        view.senderName      = displayNameOf(item.senderName, item.senderId, 64);
        view.senderRole      = item.senderRole;
        view.mentionedMe     = item.mentionedMe();
        view.mentionedOthers = item.mentionOthers;
        view.mentionedBots   = item.mentionBots;
        view.hasQuote        = !item.quotedText.empty();
        view.quotedSender    = item.quotedSender;
        view.text            = item.text;
        if (!item.quotedText.empty()) {
            const std::string quoted = utf8TruncateWithNotice(item.quotedText, 200);
            view.text = "(回复 " + displayNameOf(item.quotedSender, std::string{}, 64) + ": "
                        + quoted + ") " + view.text;
        }
        const std::string clock
            = messageClockOf(config, item.timestampMs, item.timestampOffsetMinutes);
        if (!clock.empty()) {
            view.text = "[" + clock + "] " + view.text;
        }

        TurnMessage turnMessage;
        turnMessage.index             = view.index;
        turnMessage.platformMessageId = item.platformMessageId;
        turnMessage.replyRef          = item.replyRef;
        turnMessage.senderMentionId   = item.senderMentionId;
        turnMessage.senderName        = view.senderName;
        turnMessage.mentionedMe       = item.mentionedMe();
        turnMessage.timestampMs       = item.timestampMs;
        turnMessages.push_back(turnMessage);

        if (!item.platformMessageId.empty()) {
            lastPassiveMsgId = item.platformMessageId;
            if (item.mentionedMe()) {
                lastMentionMsgId = item.platformMessageId;
            }
        }
        if (item.mentionedMe()) {
            hadMention = true;
            mentionIndexes.push_back(view.index);
        }

        for (const auto& attachment : item.attachments) {
            AttachmentLine line;
            line.fileName = attachment.fileName.empty()
                                ? std::string{"附件"}
                                : attachment.fileName;
            const bool hasLocal = !attachment.localPath.empty();
            line.local          = hasLocal;
            line.location       = hasLocal ? attachment.localPath : attachment.url;

            const bool wantsAttachment = attachment.kind != MediaKind::File;
            if (wantsAttachment && attachmentBudget > 0) {
                Json one = Json::object();
                one["type"] = mediaKindName(attachment.kind);
                if (!line.fileName.empty()) {
                    one["display_name"] = line.fileName;
                }
                if (!attachment.mimeType.empty()) {
                    one["mime_type"] = attachment.mimeType;
                }
                one["path_or_url"] = line.location;
                if (attachment.sizeBytes > 0) {
                    one["size_bytes"] = static_cast<int64_t>(attachment.sizeBytes);
                }
                attachments.push_back(std::move(one));
                --attachmentBudget;
                view.attachments.push_back(std::move(line));
            } else if (wantsAttachment) {
                line.note = "未随消息传递 (附件数已达上限)";
                view.attachments.push_back(std::move(line));
            } else {
                // 普通文件: 能内联就把内容给模型, 否则只给路径
                //
                // 只给路径时模型要靠文件系统工具才能读到, 人设根没挂那个插件就
                // 彻底读不到 (实测: 群里引用一个 README 问内容, 模型答"看不到文件")。
                // 小文本文件直接内联, 不依赖任何工具。
                std::string inlined;
                const bool  canInline = shouldInlineTextFile(
                    attachment,
                    config.behavior.attachmentsInlineTextMaxBytes
                );
                if (canInline && inlineTextFile(attachment, inlined)) {
                    line.note = "内容已内联在下面";
                    view.attachments.push_back(std::move(line));
                    view.attachments.back().inlineText = std::move(inlined);
                } else {
                    line.note = canInline
                                    ? std::string{"普通文件, 可用 agentxx_filesystem_read 读取"}
                                    : std::string{"文件较大或不是文本, 可用 "
                                                  "agentxx_filesystem_read 读取"};
                    view.attachments.push_back(std::move(line));
                }
            }
        }
        views.push_back(std::move(view));
    }

    Json input = Json::object();
    // 「本轮为什么开始」写进输入块: 模型据此知道该不该接话
    // (被 @ / always 窗口到期 / 缓冲攒满), 而不是一概把最后一句话当问题回答
    blockOpt.wakeReason = wakeReasonNote(reason, ordered.size(), mentionIndexes);
    input["text"]       = renderInputBlock(blockOpt, views);
    input["delivery"]   = std::string{delivery};
    if (!attachments.empty()) {
        input["attachments"] = std::move(attachments);
        if (hasAttachments != nullptr) {
            *hasAttachments = true;
        }
    }

    // 一轮记账: 工具据此定位被动回复 id 与「回哪条」
    auto& turn       = state.turn;
    turn.active      = true;
    turn.wakeReason  = std::string{reason};
    turn.chatKey     = chatKeyText;
    turn.personaName = route.personaName;
    // 兜底策略 `mention` 也要看本轮模式: 私聊的 `mention` 已按 `always` 算
    turn.mode = (key.type == ChatType::Private && route.mode == ChatMode::Mention)
                    ? ChatMode::Always
                    : route.mode;
    if (midTurn) {
        // 同一轮里又插进来一段: 额度、是否调过工具、开始时间都不动, 编号接着排
        turn.turnSerial = ++(*in.activitySeq);
        turn.messages.insert(turn.messages.end(), turnMessages.begin(), turnMessages.end());
        turn.hadMention = turn.hadMention || hadMention;
        const std::string newest
            = lastMentionMsgId.empty() ? lastPassiveMsgId : lastMentionMsgId;
        if (!newest.empty()) {
            turn.lastPassiveMsgId = newest;
        }
        CounterSink{state.counters, *in.globalCounters}.bump(&ChatCounters::injected);
    } else {
        turn.turnSerial   = ++(*in.activitySeq);
        turn.sentCount    = 0;
        turn.modelSent    = false;
        turn.messages     = std::move(turnMessages);
        turn.hadMention   = hadMention;
        turn.lastAssistantText.clear();
        turn.startedAtMs      = monotonicNowMs();
        turn.lastPassiveMsgId = lastMentionMsgId.empty() ? lastPassiveMsgId : lastMentionMsgId;
    }

    return input.dump();
}

} // namespace chatbot
} // namespace agentxx
