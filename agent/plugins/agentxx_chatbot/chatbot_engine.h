#pragma once

/// 入站流水线 + 调度 (平台消息 → 会话输入)
///
/// 一条消息的完整路径 (见 `resource/history/chatbot/plan.md` §7.1):
/// 规范化 → 去重 → 路由 → 关键词命令 → 聚合缓冲 → 生成输入 → `send_input`
///
/// 聚合是这里最核心的一条行为 (§7.3): 一轮耗时期间积累的多条新消息, 在下一轮
/// **全部带上**。实现是「每会话一个缓冲 + 一个静默窗口」:
/// - 被 @ 立刻唤醒 (不等窗口);
/// - `always` 模式每来一条重置窗口, 到期唤醒;
/// - 通道正在忙时不投, 缓冲继续积累, 等本轮 `TURN_END` 再投;
/// - `mention` 模式下未被 @ 的消息只进缓冲, 跟着下一次唤醒一起带上去。
///
/// 本类只做入站流水线与通道事件转发; 输入组装、命令分派、面板与状态输出分别在
/// `chatbot_turn.h` (TurnAssembler)、`chatbot_commands.h` (CommandHandler)、
/// `chatbot_views.h` (EngineViews); 共享的会话状态与计数在 `chatbot_engine_state.h`。
///
/// 线程: 全部入口只在插件 io 线程调用 (通道事件回调会把工作 post 到这里)。
#include "chatbot_config.h"
#include "chatbot_core.h"
#include "chatbot_engine_state.h"
#include "chatbot_outbound.h"
#include "chatbot_panel.h"
#include "chatbot_router.h"
#include "chatbot_types.h"
#include "chatbot_views.h"
#include "platform/platform.h"

#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "asio/steady_timer.hpp"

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

/// 调度层
class ChatbotEngine {
public:

    /// 运行时会话操作的注入点 (定义见 `chatbot_engine_state.h`)
    using Runtime = ChatbotRuntime;

    void init(
        asio::any_io_executor ex,
        ChatbotConfig         config,
        ChatbotRouter*        router,
        ChatbotOutbound*      outbound,
        Runtime               runtime
    );

    /// 建路由表 (start 里调; 之后配置不变)
    void buildRoutes();

    /// 平台事件入口 (平台层在插件 io 线程上调用; 入口以协程方式跑)
    ///
    /// 参数**按值**: 入口经 `spawnIo` 投到 io 线程, 平台回调里的引用
    /// 在协程恢复时早已失效 (协程帧里的引用不会把对象留住)。
    asio::awaitable<void> onInbound(InboundEvent event);

    void onPlatformState(
        std::string_view accountId,
        PlatformState    state,
        std::string_view reason
    );

    /// 通道事件 (调度层内部调用; 已在插件 io 线程)
    void onChannelReady(int64_t channelId);
    void onChannelTurnStart(int64_t channelId);
    void onChannelTurnEnd(int64_t channelId, std::string_view text, std::string_view payloadJson);
    void onChannelClosed(int64_t channelId, std::string_view payloadJson);
    void onChannelInterrupt(int64_t channelId, int64_t interruptId, std::string_view payloadJson);
    void onChannelDeltaText(int64_t channelId, std::string_view text);

    /// 工具侧入口: 定位当前会话; 返回会话键 (空 = 定位不到)
    std::string resolveChatKey(std::string_view threadId) const;

    /// 工具侧入口: 当前轮上下文 (按会话键)
    TurnContext*       turnOf(std::string_view chatKey);
    const TurnContext* turnOf(std::string_view chatKey) const;

    /// 工具侧入口: 历史
    std::vector<HistoryItem> historyOf(std::string_view chatKey, size_t limit) const;

    /// 工具侧入口: 会话计数
    ChatCounters countersOf(std::string_view chatKey) const;

    /// 工具侧入口: 把触发模式改成 mention/always/off (运行期生效, 不写回 yaml)
    bool setMode(std::string_view chatKey, ChatMode mode, std::string& err);

    /// 工具侧入口: 记录一次工具发送 (用于「一轮几条」额度与兜底判断)
    void noteToolSend(std::string_view chatKey);

    /// 工具侧入口: 该会话当前的默认被动回复 id (本轮最后一条 / 被 @ 的那条)
    std::string defaultPassiveMsgId(std::string_view chatKey) const;

    /// 工具侧入口: 某个被动回复 id 是谁说的 (被动回复过期后改 @ 他用)
    ///
    /// - `args`:
    ///     - [chatKey] 会话键
    ///     - [platformMessageId] 本轮里那条消息的平台 id
    ///     - [openId] 写回 @ 他要用的平台 id (找不到时不动)
    ///     - [name] 写回显示名
    /// - `return` 本轮里找到这条消息返回 true
    bool mentionTargetOf(
        std::string_view chatKey,
        std::string_view platformMessageId,
        std::string&     openId,
        std::string&     name
    ) const;

    /// 工具侧入口: 打一次「工具产出了正文」标记 (兜底发送的依据)
    void noteAssistantText(std::string_view chatKey, std::string_view text);

    /// 后台任务的结果回到会话 (插件在任务终态调用)
    ///
    /// - 通道存在: 作为一条「系统提示」输入投给会话 (下一轮开始), 由人设组织语言回复
    /// - 通道不存在 (会话已回收/从未创建): 返回 false, 调用方改用 `ChatbotOutbound`
    ///   直接发一条 (被动→主动降级)
    bool deliverTaskResult(std::string_view chatKey, std::string_view text);

    /// 停止: 清空缓冲与定时器
    void shutdown();

    /// 侧边栏「机器人」栏用的快照 (只在插件 io 线程调用)
    ///
    /// - 会话按「正在执行 → 最近有活动」排序;
    /// - 只列真的在用的会话 (有通道, 或收到过消息但通道还没建起来);
    /// - 人设/账号取自配置与当前状态, 与 `chatbot_status` 同源。
    PanelSnapshot panelSnapshot() const;

    /// 是否有会话正在执行一轮 (面板刷新周期据此决定要不要继续转动加载动画)
    bool hasRunningSession() const;

    /// 状态变化回调 (入口文件据此安排一次面板快照发布)
    ///
    /// 只在可见状态真的会变的地方调 ([notifyChanged]), 进度类高频入口
    /// (`onChannelDeltaText`) 不调; 入口文件自己负责合并短时间内的多次通知。
    void setChangeHook(std::function<void()> hook);

    /// 全局计数与状态 (JSON)
    std::string statusJson() const;

    /// 会话状态摘要 (JSON; `/agentxx-cmd info` 用)
    std::string chatInfoJson(std::string_view chatKey) const;

    /// 平台状态的 JSON (按账号)
    void setAccountStatus(std::string_view accountId, std::string json);

    const ChatbotConfig& config() const noexcept {
        return config_;
    }

    /// 当前时间毫秒 (同 `steady_clock`: 只用来算间隔与“最近活动”, 不是墙上时间)
    static int64_t nowMs();

    /// 一条消息的时间显示 (`MM-DD HH:MM`; 按 `behavior.timezone`, 见 `chatbot_time.h`)
    ///
    /// - `args`:
    ///     - [timestampMs] 消息时间点; <= 0 返回空串
    ///     - [timestampOffsetMinutes] 消息时间戳自带的偏移 ([kUnknownTzOffset] = 没有)
    std::string messageClockText(int64_t timestampMs, int32_t timestampOffsetMinutes) const;

    /// 按配置的时区格式化当前时间 (命令模板的`{now}`)
    ///
    /// - `args`:
    ///     - [pattern] `strftime` 格式串, 如 `%Y-%m-%d %H:%M:%S`
    std::string currentTimeText(std::string_view pattern) const;

    /// 配置的时区展示名 (如 `UTC+08:00` / `Asia/Shanghai UTC+08:00`)
    std::string timezoneText() const;

private:

    /// 通知状态变化 (面板快照发布)
    void notifyChanged();

    /// 在插件 io 执行器上起一段协程 (回调里发起投递用; 异常只记日志不外抛)
    void spawn(asio::awaitable<void> work);

    /// 把一段已构好的输入 JSON 投到通道 (异步完成; 失败只记日志)
    asio::awaitable<void> sendTaskResultToChannel(int64_t channelId, std::string inputJson);

    SessionState& stateOf(const std::string& chatKey);

    /// 面板与状态输出用的只读运行态
    EngineViews::Input viewsInput() const;

    /// 投递缓冲 (通道空闲时拼接并 send_input)
    ///
    /// 协程形态: 开通道与投输入都是表调用, 在插件 io 线程上只能 `co_await`。
    /// `chatKey` **按值**: 调用方多是 `spawn(flush(...))`, 发起方 (普通函数或
    /// 定时器回调) 在协程挂起后就返回了, 传引用会读到已释放的栈/闭包。
    asio::awaitable<void> flush(std::string chatKey, std::string_view reason);

    /// 处理关键词命令; 返回 true = 已被命令消费 (不进模型)
    asio::awaitable<bool> handleCommand(
        const std::string&       chatKey,
        const InboundEvent&      event,
        const ParsedCommand&     command
    );

    /// 把重复到达的同 msgId 事件合并进缓冲/历史
    ///
    /// - `return` true = 这条消息因此从「没 @ 我」变成「@ 了我」(调用方要立刻唤醒)
    bool mergeDuplicateInto(
        const std::string&  chatKey,
        SessionState&       state,
        const InboundEvent& event
    );

    /// 兜底发送 (模型没调工具时)
    void fallbackSend(const std::string& chatKey, TurnContext& turn);

    /// 附件接收 (按 behavior.attachments.fetch 决定 URL 直给还是先写入磁盘)
    void prepareAttachments(const std::string& chatKey, InboundEvent& event);

    /// 配置里是否有群聊绑定成 `always` (只有这类会话才需要群全量消息)
    bool hasAlwaysGroupBind() const;

    /// 账号上线后起一个一次性自检: 一直收不到群全量消息就提示去开平台权限
    void scheduleFullModeHint(std::string_view accountId);

    /// 追加历史 (含被过滤掉的)
    void appendHistory(const std::string& chatKey, const InboundEvent& event);

    asio::any_io_executor      ex_;
    ChatbotConfig              config_;
    ChatbotRouter*             router_ = nullptr;
    ChatbotOutbound*           outbound_ = nullptr;
    Runtime                    runtime_;
    std::map<std::string, SessionState, std::less<>> sessions_;
    /// 账号 → 平台状态 JSON
    std::map<std::string, std::string, std::less<>> accountStatus_;
    /// 账号 → 去重环 (同 msg_id 只处理一次)
    std::map<std::string, DedupeRing, std::less<>> dedupe_;
    uint64_t                   activitySeq_ = 0;
    bool                       stopped_     = false;
    std::function<void()>      changeHook_;
    ChatCounters               globalCounters_;
    std::string                startupTimeText_;
    /// 账号 → 是否收到过群「全量消息」事件 (平台是否真的推了非 @ 消息)
    std::map<std::string, bool, std::less<>> accountFullModeSeen_;
    /// 账号 → 上线后的一次性权限自检定时器
    std::map<std::string, std::shared_ptr<asio::steady_timer>, std::less<>>
        fullModeHintTimers_;
};

} // namespace chatbot
} // namespace agentxx
