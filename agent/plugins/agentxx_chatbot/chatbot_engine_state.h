#pragma once

/// 调度层共享状态：会话记账、一轮上下文、计数与运行时注入点
///
/// 从 `chatbot_engine.h` 拆出来，给 `TurnAssembler`（输入组装）、`CommandHandler`
/// （命令分派）与 `EngineViews`（面板与状态输出）共用；`ChatbotEngine` 持有这些
/// 状态并在入口处转发。
#include "chatbot_config.h"
#include "chatbot_time.h"
#include "chatbot_types.h"

#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "asio/steady_timer.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace chatbot {

namespace asio = ::boost::asio;

/// 一个会话的历史条目 (供 `chatbot_history`)
struct HistoryItem {
    int64_t     index = 0;
    int64_t     timestampMs = 0;
    /// 平台时间戳自带的 UTC 偏移 (分钟; 见 [InboundEvent::timestampOffsetMinutes])
    int32_t     timestampOffsetMinutes = kUnknownTzOffset;
    std::string senderName;
    std::string senderRole;
    std::string text;
    /// 平台消息 id (同一条消息两种事件都推时用来在历史里找到它)
    std::string platformMessageId;
    bool        mentionedMe = false;
    int         attachmentCount = 0;
    /// 是否真的投给了模型 (没有被路由过滤掉的标记)
    bool        delivered = false;
};

/// 一轮输入里的一条消息 (程序侧记账)
struct TurnMessage {
    /// 本轮编号 (1 起, 就是 `[#n]` 里的 n)
    int         index = 1;
    /// 平台消息 id (被动回复用)
    std::string platformMessageId;
    /// 平台引用句柄 (引用回复用)
    std::string replyRef;
    /// @ 这条消息的说话人时平台要的 id (被动回复过期后改发主动消息用)
    std::string senderMentionId;
    /// 说话人显示名 (同上; 平台不支持真 @ 时写成文本前缀)
    std::string senderName;
    bool        mentionedMe = false;
    int64_t     timestampMs = 0;
};

/// 一轮的记账 (本轮结束后清空)
struct TurnContext {
    bool                     active = false;
    uint64_t                 turnSerial = 0;
    std::string              chatKey;
    std::string              personaName;
    /// 已发几条 (`maxRepliesPerTurn` 的依据)
    int32_t                  sentCount = 0;
    /// 模型是否调过 `chatbot_send_message`
    bool                     modelSent = false;
    std::vector<TurnMessage> messages;
    /// 本轮输入里的最后一条 (兜底与默认被动回复 id 都用它)
    std::string              lastPassiveMsgId;
    /// 本轮是否被 @ (兜底策略 `mention` 用)
    bool                     hadMention = false;
    /// 本轮的唤醒原因码 (`mentioned` / `window_expired` / `buffer_full` ...)
    std::string              wakeReason;
    /// 本轮按什么模式跑 (`mention` / `always`)
    ///
    /// 兜底策略 `mention` 不只看 `hadMention`: `always` 会话本来就不需要 @,
    /// 只看 @ 会把那一轮的正文直接丢掉 (群里表现为“@ 了才回”)。
    ChatMode                 mode = ChatMode::Mention;
    /// 工具栏是否已经产出正文 (`fallbackReply` 用)
    std::string              lastAssistantText;
    int64_t                  startedAtMs = 0;
};

/// 会话计数 (供 `chatbot_status` / `/agentxx-cmd info`)
struct ChatCounters {
    uint64_t received   = 0;
    uint64_t duplicated = 0;
    uint64_t routed     = 0;
    uint64_t ignored    = 0;
    uint64_t sent       = 0;
    uint64_t dropped    = 0;
    uint64_t failed     = 0;
    uint64_t woken      = 0;
    /// 其中因为「被 @ 立刻唤醒」的次数 (always 会话里为 0)
    uint64_t wakeMentioned = 0;
    uint64_t aggregated = 0;
    uint64_t turns      = 0;
    /// 其中「会话正在执行一轮时按 next-step 插进本轮」的条数
    uint64_t injected   = 0;
    /// 其中来自群「全量消息」事件的条数 (平台没开「接收所有消息」时恒为 0)
    uint64_t fullMode   = 0;
    int64_t  lastTurnMs = 0;
};

/// 运行时会话操作的注入点 (由入口文件实现, 转成 SDK 调用)
///
/// 需要结果的入口是**协程形态** (`asio::awaitable`): 调度层跑在插件 io 线程上,
/// 表调用在那里只能 `co_await` (同步等会把这条线程堵住)。返回 void 的入口保持
/// 同步函数签名, 实现方投递后立即返回 (失败只记日志)。
struct ChatbotRuntime {
    /// 投一条输入到通道; 返回运行时错误码 (0 = 成功)
    ///
    /// 文本参数**按值**: 调用方常传临时量 (`input.dump()`), 而这里的实现是
    /// 一个协程 —— 帧只保存自己复制进去的内容。
    std::function<asio::awaitable<int32_t>(int64_t channelId, std::string inputJson)>
        sendInput;
    /// 取消通道当前轮次 (投递后即返回)
    std::function<void(int64_t channelId)> cancel;
    /// 应答一个中断 (投递后即返回)
    std::function<void(int64_t channelId, int64_t interruptId, std::string values)>
        respondInterrupt;
    /// 打开一个会话通道 (人设名 + sessionId + 标题 → 通道 id; 失败 0)
    std::function<asio::awaitable<int64_t>(std::string personaName,
                                           std::string sessionId,
                                           std::string title)>
        openChannel;
    /// 关闭一个通道 (投递后即返回)
    std::function<void(int64_t channelId)> closeChannel;
    /// 下载一个入站附件 (平台层实现; 写入磁盘后写回 `localPath`)
    std::function<void(const std::string& accountId, MediaRef& attachment)>
        downloadAttachment;
    /// 账号给人看的平台名 (平台实现给出, 如 `QQ`; 空 = 用兜底)
    std::function<std::string(const std::string& accountId)> platformLabel;
    /// `/agentxx-cmd task ...` 的后台任务操作 (插件入口实现: 提交/查询/取消/列表)
    ///
    /// - `args` 是命令名后面那段文字 (`submit 帮我查一下…` / `list` / `cancel all`)
    /// - 返回给用户看的回复正文 (不抛异常; 失败也在正文里说清楚)
    std::function<asio::awaitable<std::string>(std::string chatKey, std::string args)>
        taskCommand;
};

/// 一个会话的聚合状态
struct SessionState {
    std::deque<InboundEvent> items;
    std::shared_ptr<asio::steady_timer> timer;
    /// 缓冲里累积的字符数 (背压依据)
    size_t             chars = 0;
    /// 是否已经有未投递的积压 (用于 `flushStaleOnNextMessage`)
    bool               stale = false;
    ChatCounters       counters;
    std::deque<HistoryItem> history;
    int64_t            historyIndex = 0;
    TurnContext        turn;
    /// 上一条投递失败的原因 (写进下一轮元信息)
    std::string        pendingNotice;
    /// 最近一次活动时间 (本机时钟毫秒; 面板排序用)
    int64_t            lastActiveMs = 0;
};

/// 会话计数与全局计数的同名项一起加 (每处只写一行)
struct CounterSink {
    ChatCounters& session;
    ChatCounters& global;

    void bump(uint64_t ChatCounters::* field) {
        ++(session.*field);
        ++(global.*field);
    }

    void add(uint64_t ChatCounters::* field, uint64_t count) {
        session.*field += count;
        global.*field += count;
    }
};

/// 账号对应的平台显示名 (平台实现没提供时退回 `QQ`)
inline std::string platformLabelOf(const ChatbotRuntime& runtime, std::string_view accountId) {
    if (runtime.platformLabel) {
        std::string label = runtime.platformLabel(std::string{accountId});
        if (!label.empty()) {
            return label;
        }
    }
    return "QQ";
}

/// 当前时间毫秒 (同 `steady_clock`: 只用来算间隔与“最近活动”, 不是墙上时间)
inline int64_t monotonicNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()
    )
        .count();
}

/// 按配置的时区格式化当前时间
inline std::string nowClockText(const ChatbotConfig& config, std::string_view pattern) {
    return formatTimeInZone(
        config.behavior.timezoneSpec,
        systemNowMs(),
        kUnknownTzOffset,
        pattern
    );
}

/// 配置的时区展示名 (如 `UTC+08:00` / `Asia/Shanghai UTC+08:00`)
inline std::string timezoneLabelOf(const ChatbotConfig& config) {
    return timezoneLabel(config.behavior.timezoneSpec, systemNowMs());
}

/// 一条消息的时间显示 (`MM-DD HH:MM`; 按配置的时区)
inline std::string messageClockOf(
    const ChatbotConfig& config,
    int64_t              timestampMs,
    int32_t              timestampOffsetMinutes
) {
    return formatTimeInZone(
        config.behavior.timezoneSpec,
        timestampMs,
        timestampOffsetMinutes,
        "%m-%d %H:%M"
    );
}

} // namespace chatbot
} // namespace agentxx
