#pragma once

#include "agentxx/agent/io/agent_io.h"
#include "agentxx/agent/io/session_io.h"
#include "agentxx/agent/io/delta_replay_buffer.h"
#include "agentxx/agent/io/grace_timer.h"
#include "agentxx/agent/io/input_ledger.h"
#include "agentxx/agent/io/interrupt_broker.h"
#include "agentxx/agent/io/session_inbox.h"
#include "agentxx/agent/io/service_result.h"
#include "agentxx/agent/io/sync_builder.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/io/connection_table.h"
#include "agentxx/agent/io/session_event_fanout.h"
#include "agentxx/agent/io/agent_session_directory.h"
#include "agentxx/agent/io/agent_model_permissions.h"
#include "agentxx/agent/io/agent_host_tool_bridge.h"
#include "agentxx/agent/session_input_sink.h"
#include "agentxx/base/session_kind.h"
#include "agentxx/verify/subscriber_module.h"
#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "asio/io_context.hpp"
#include "asio/steady_timer.hpp"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::graph {
class CancelToken;
}

namespace agentxx {

namespace events {
class EventBus;
}

namespace middleware {
class PermissionMiddlewareHandle;
}

namespace agent {

class BaseAgent;
class ModelConfig;
class Session;
class SessionStore;
class AgentHost;
class HostEndpoint;
class AgentEndpoint;
class SessionRuntime;

/// 会话种类: 根会话 (主会话 / 插件根会话 / 代码建的根会话) 与派生会话
/// - 定义在 `agentxx/base/session_kind.h`; 文本与列表索引 (SessionListDb) 和会话库
///   meta 里的 `session_kind` 一致

/// 会话运行时的附加属性 (根会话用默认值: 没有自己的 agent, 种类 agent)
struct SessionRuntimeOptions {
    /// 本会话自己的 agent (空 = 用 AgentEndpoint 的根 agent)
    std::shared_ptr<BaseAgent> agent;
    /// 会话种类
    SessionKind sessionKind = SessionKind::Agent;
    /// agent 类型名 (派生会话的模板名; 根会话为空)
    std::string agentType;
    /// 创建者 (派生会话的记录用; 根会话为空)
    std::string creatorAgentId;
    std::string creatorSessionId;
};

/// host 端点的配置 (连接级与每会话运行时共用的默认值)
struct EndpointConfig {
    /// 中断/权限等待客户端响应的超时; <=0 表示不限制 (无限等待用户响应)
    std::chrono::milliseconds interruptTimeout = std::chrono::milliseconds{0};
    /// 全部界面连接断开后是否停止运行 (默认关闭)
    /// - false: 连接状态变化不影响会话: 全部断开后正在跑的轮次继续执行
    /// - true: 全部界面连接断开且轮次活动时按 `gracePeriod` 等待重连, 期满取消轮次
    bool stopWhenAllClientsDisconnected = false;
    /// 断线后保持运行中轮次的宽限期; <=0 表示断线立即取消轮次
    std::chrono::milliseconds gracePeriod = std::chrono::seconds{30};
    /// delta 环形缓冲容量 (按消息数)
    size_t deltaBufferCap = 4096;
    /// 首次关注会话时同步的历史消息窗口大小
    /// - 0 = 完整同步; N > 0 = 仅同步末尾 N 条
    /// - 仅在 `session_focus` 未声明 `historyTail` 时生效
    size_t initialSyncTailCount = 0;
    /// `collect` 投递模式的静默合并窗口
    std::chrono::milliseconds collectWindow = std::chrono::milliseconds{400};
};

// ---------------------------------------------------------------------------
// SessionRuntime: 一个会话的运行时 (按需创建, 地址 agentId + sessionId)
//
// 持有: 消息队列与输入投递、轮次驱动、delta 重放缓冲、展示历史同步、中断等待、
// 输入记录持久化、压缩应答、后台任务快照。不持有连接: 产出的消息一律交给
// AgentEndpoint → HostEndpoint, 由端点按关注集合分发给关注的连接。
// ---------------------------------------------------------------------------

class SessionRuntime : public agentxx::agent::SessionInputSink,
                       public SessionIO,
                       public std::enable_shared_from_this<SessionRuntime>,
                       private SessionInboxHost {
public:

    /// 每会话运行时沿用端点配置 (超时 / 宽限期 / 缓冲容量 / 合并窗口)
    using Config = EndpointConfig;

    SessionRuntime(
        asio::any_io_executor        ex,
        std::weak_ptr<AgentEndpoint> agentEndpoint,
        std::string                  agentId,
        std::string                  sessionId,
        Config                       config,
        SessionRuntimeOptions        options = {}
    );

    ~SessionRuntime() override;

    // ----- 身份 -----

    const std::string& agentId() const noexcept {
        return agentId_;
    }

    const std::string& sessionId() const noexcept {
        return sessionId_;
    }

    /// 会话种类 (agent = 根会话; subagent = 派生会话)
    SessionKind sessionKind() const noexcept {
        return sessionKind_;
    }

    /// 是否根会话 (种类 agent; 只有根会话受断线宽限期约束)
    bool isRootSession() const noexcept {
        return sessionKind_ == SessionKind::Agent && !ownAgent_;
    }

    /// 是否自带 agent (派生会话)
    bool hasOwnAgent() const noexcept {
        return ownAgent_ != nullptr;
    }

    /// agent 类型名 (派生会话的模板名; 根会话为空)
    const std::string& agentType() const noexcept {
        return agentType_;
    }

    /// 创建者 (派生会话的记录用; 根会话为空)
    const std::string& creatorAgentId() const noexcept {
        return creatorAgentId_;
    }
    const std::string& creatorSessionId() const noexcept {
        return creatorSessionId_;
    }

    /// 本会话自带的 agent (根会话为空)
    std::shared_ptr<BaseAgent> ownAgent() const noexcept {
        return ownAgent_;
    }

    /// 中断等待超时 (供 BaseAgent 中断请求显式传递)
    std::chrono::milliseconds interruptTimeout() const noexcept override {
        return config_.interruptTimeout;
    }

    // ----- 生命周期 -----

    /// 驱动循环: 取输入 -> 执行对话轮次 -> 推送结果
    asio::awaitable<void> run();

    /// 停止驱动循环 (关闭输入 channel/取消轮次/失败 pending)
    void stop();

    /// 驱动循环是否仍在运行
    bool running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    /// 等驱动循环退出 (已退出时立即返回)
    /// - 回收会话时先等它退出, 再销毁该会话的 agent 节点
    asio::awaitable<void> waitDriverExit();

    /// 运行时是否空闲: 没有轮次在跑也没有排队输入 (回收判定用)
    bool idle() const;

    /// 是否有轮次正在执行 (不含排队输入)
    bool turnInProgress() const noexcept {
        return turnActive_.load(std::memory_order_acquire);
    }

    /// 已受理、还没开始执行的排队输入条数
    size_t queueSize() const noexcept {
        return inbox_.size();
    }

    /// 消息队列是否停在暂停态 (上一轮失败或取消后不自动继续)
    bool queueHalted() const noexcept {
        return inbox_.isHalted();
    }

    /// 当前会话对象 (还没加载或运行时已停止时为空)
    std::shared_ptr<Session> currentSession() {
        return session();
    }

    /// 已推送的轮次结果序号 (每推一条轮次结果加一; 等下一轮结果用)
    uint64_t turnResultSeq() const noexcept {
        return turnResultSeq_;
    }

    /// 最近一轮的流式正文 (本轮流式片段拼起来; 没有流式片段时为空)
    const std::string& lastTurnText() const noexcept {
        return lastTurnStreamText_;
    }

    /// 最近一次活动时刻 (轮次开始/结束与输入受理时更新; 回收计时用)
    std::chrono::steady_clock::time_point lastActiveAt() const noexcept {
        return lastActiveAt_;
    }

    /// 刷新最近活动时刻
    void touchActive() noexcept {
        lastActiveAt_ = std::chrono::steady_clock::now();
    }

    /// 端点已停止 (不再受理输入)
    bool stopped() const noexcept {
        return stopped_.load(std::memory_order_acquire);
    }

    // ----- 会话级消息处理 (由 AgentEndpoint 按地址路由进来) -----
    // - `sender` 是发起请求的连接 (应答只回它)
    // - `requestId` 是请求序号 (原样回显)

    void handleUserInput(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        WireUserInput                                input,
        uint64_t                                     requestId
    );
    void handleCancel(const std::shared_ptr<AgentIOTransportBase>& sender, uint64_t requestId);
    void handleInterruptAndRunNext(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        uint64_t                                     requestId
    );
    void handleSelectModel(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireSelectModel&                       req,
        uint64_t                                     requestId
    );
    void handleGetContext(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireGetContext&                        req,
        uint64_t                                     requestId
    );
    void handleCompactContext(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireCompactContext&                    req,
        uint64_t                                     requestId
    );
    void handleGetViewMessages(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireGetViewMessages&                   req,
        uint64_t                                     requestId
    );
    void handleClearMessageQueue(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        uint64_t                                     requestId
    );
    void handleRemoveQueueItem(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireRemoveQueueItem&                   req,
        uint64_t                                     requestId
    );
    void handleListDir(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireListDir&                           req,
        uint64_t                                     requestId
    );
    /// 会话标题变化 (改名 / 自动标题) 后向关注者推送
    void publishTitle(const std::string& title);

    /// 向一条连接推一份展示历史同步 (整段替换历史后重推)
    void sendSyncTo(const std::shared_ptr<AgentIOTransportBase>& transport, int32_t historyTail);

    /// 当前模型变化后向关注者推送 model_info
    void handleModelChanged();

    /// 界面连接全部断开: 打开"断线停止"时进入宽限期
    void onUiConnectionsLost();

    /// 一条连接不再关注本会话 (取消关注或连接断开)
    void onFocusDetached(const std::shared_ptr<AgentIOTransportBase>& transport);

    /// 关注该会话时向这条连接补发当前状态 (由 HostEndpoint 调用)
    /// - 同步 (完整 / 尾窗 / 增量补拉 / delta 重放)、模型、上下文统计、后台任务、
    ///   队列、未解决的中断询问
    void sendFocusState(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const WireSessionFocus&                      focus,
        bool                                         firstOfAgent
    );

    /// 等会话对象预加载完成 (见 [run] 的异步预热)
    /// - 关注一个还没加载的会话时, 展示历史还在从会话库读; 读完再推关注状态,
    ///   否则会把"还没读出来"当成空会话推给客户端
    /// - 已经加载好时立即返回; 运行时停止后也立即返回 (此时会话可能仍为空)
    asio::awaitable<std::shared_ptr<Session>> awaitSessionLoaded();

    /// 会话标题 (读会话库/内存会话; 空 = 未命名)
    std::string currentTitle();

    // ----- 直接服务接口 (控制面命令用; 直接调用, 不经连接与线协议) -----

    /// 提交一条用户输入并等受理结果
    /// - 返回值的 `data` 与 `user_input` 应答数据相同 (见 `WireDataUserInput`);
    ///   collect 投递在合并窗口到期后才返回
    /// - 被拒绝时 `ok=false`, `reason` 按参数/状态错误分类, `error` 是说明文字
    asio::awaitable<ServiceResult> submitUserInput(
        std::string                  text,
        std::string                  model,
        std::string                  delivery,
        std::vector<MediaAttachment> attachments
    );

    /// 等一轮轮次结果
    /// - 只认 `startTimeMs == 0` 或 `startTimeMs >= afterStartMs` 的结果, 早于它的
    ///   上一轮结果不算
    /// - `timeoutMs` <= 0 表示不限; 超时或运行时停止时返回空
    asio::awaitable<std::optional<WireTurnResult>>
        waitTurnResult(int64_t afterStartMs, int64_t timeoutMs);

    /// 等一条序号大于 afterSeq 的轮次结果 (直接服务接口用)
    /// - `timeoutMs` <= 0 表示不限; 超时或运行时停止时返回空
    asio::awaitable<std::optional<WireTurnResult>>
        waitNextTurnResult(uint64_t afterSeq, int64_t timeoutMs);

    /// 发起一次上下文压缩并等它结束
    asio::awaitable<ServiceResult> compactContext();

    /// 会话的 LLM 上下文消息 (补齐 systemPrompt; `tail` > 0 只回最后这么多条)
    utilxx_base::Json contextMessages(uint32_t tail);

    /// 当前上下文统计 (会话还没有统计时为空)
    std::optional<WireContextStats> contextStatsSnapshot();

    /// 消息队列快照 (排队项与队列状态)
    WireMessageQueueUpdate queueUpdateSnapshot() const;

    /// 取消当前轮次: 仅在轮次进行中时暂停队列
    void cancelTurn();

    /// 打断当前轮次并立即执行队首 (队列为空时不做)
    void interruptAndRunNext();

    /// 清空消息队列 (含待合并的 collect 输入, 逐条回拒绝)
    void clearMessageQueue();

    /// 删除一条排队输入; 找不到返回 false
    bool removeQueueItem(std::string_view itemId);

    /// 会话最近一条助手消息的正文 (没有时为空)
    std::string lastAssistantText();

    /// 切换会话模型; 成功时 `data` 为 `{model}` (见 `WireDataModel`)
    ServiceResult selectModel(std::string_view model);

    // ----- SessionInputSink -----

    bool turnActive() const noexcept override {
        return turnActive_.load(std::memory_order_acquire) || !inbox_.empty();
    }

    bool submitTurnInput(std::string_view text, std::string_view source, bool unpausePaused)
        override;

    bool submitInterruptResume() override;

    void onAsyncWorksChanged() override;

    void onViewMessagesReplaced() override;

    // ----- SessionIO (BaseAgent 的输出与中断口) -----

    /// 会话产出的一条消息 (补地址后交给 publishFromSession)
    bool publish(WireMessage msg) override;

    /// 问用户要一次中断询问的应答 (登记到容器待处理中断表并等待)
    asio::awaitable<utilxx_base::Json> requestInterrupt(
        std::string_view sessionId,
        std::string_view interruptNode,
        std::string_view interruptValue,
        std::string_view interruptArgJson
    ) override;

    // ----- 会话发布 -----

    /// 会话产出的一条消息 (delta / 上下文统计 / 轮次结果 ...): 记录重放缓冲后发布
    /// - 返回 false = 至少一条关注连接未受理 (发送队列满或已关闭)
    bool publishFromSession(WireMessage msg);

    /// 会话后台任务清单 (供 async_works 推送)
    std::vector<WireAsyncWorkItem> asyncWorksSnapshot() const;

    // ----- 测试辅助 -----

    /// 测试辅助: 强制设置"轮次进行中"标记 (同时写会话状态)
    void setTurnActiveForTest(bool v) noexcept;
    bool isQueuePausedForTest() const noexcept {
        return inbox_.isHalted();
    }
    SessionQueueState queueState() const noexcept {
        return inbox_.state();
    }
    size_t queueSizeForTest() const noexcept {
        return inbox_.size();
    }
private:

    // ----- SessionInboxHost (收件箱回调) -----

    bool isTurnActive() const override {
        return turnActive_.load(std::memory_order_acquire);
    }
    void wakeDriver() override;
    void notifyQueueChanged() override;
    void persistInputAdmitted(const MessageQueueItem& item, uint64_t requestId) override;
    void persistInputDropped(std::string_view id) override;
    void replyUserInput(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        uint64_t                                     requestId,
        std::string_view                             delivery,
        std::string_view                             status,
        std::string_view                             reason        = {},
        std::string                                  detail        = {},
        std::string_view                             itemId        = {}
    ) override;
    SessionQueue& inboxQueue() override;

    using ErrorCode = utilxx_base::AsioErrorCode;
    using WakeChannel = asio::experimental::concurrent_channel<void(ErrorCode, int)>;
    /// 直接调用方的应答通道 (控制面命令直接调用时用)
    using LocalReplyChannel = asio::experimental::concurrent_channel<void(ErrorCode, ServiceResult)>;
    /// 等一轮轮次结束的等待信号 (true = 有新结果, false = 超时)
    using TurnWaiter = asio::experimental::concurrent_channel<void(ErrorCode, bool)>;
    /// 等驱动循环退出的等待信号 (true = 循环已退出)
    using DriverExitWaiter = asio::experimental::concurrent_channel<void(ErrorCode, bool)>;
    /// 等会话预加载结束的等待信号 (true = 预加载结束)
    using SessionLoadedWaiter = asio::experimental::concurrent_channel<void(ErrorCode, bool)>;

    // ----- 直接调用的应答 -----

    /// 一个本地等待项 (控制面直接调用时等结果用)
    struct LocalReplyTicket {
        uint64_t                           id = 0;
        std::shared_ptr<LocalReplyChannel> channel;
    };

    /// 登记一个本地等待项
    LocalReplyTicket openLocalReply();

    /// 完成一个本地等待项 (已完成或不存在时忽略)
    void completeLocalReply(uint64_t id, ServiceResult result);

    /// 等一个本地等待项的结果
    asio::awaitable<ServiceResult> waitLocalReply(const LocalReplyTicket& ticket);

    /// 失败全部未完成的本地等待项 (运行时停止)
    void failAllLocalReplies(std::string_view error);

    /// 会话预加载结束 (预加载完成或运行停止时调用): 唤醒等会话的等待者 (幂等)
    void signalSessionLoaded();

    /// 回一次请求结果: sender 为空时交给本地等待项, 否则回 WireReply 给发起连接
    void completeRequest(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        uint64_t                                     requestId,
        ServiceResult                                result
    );

    // ----- 发布 -----

    /// 返回 false = 至少一个接收方未受理 (发送队列满或已关闭)
    bool publishToConnections(WireMessage msg);
    /// 会话标题与最近推送值不同时推 session_title (空标题不推)
    void publishTitleIfChanged();
    void sendContextStats();
    void sendMessageQueueUpdate();
    void publishModelInfo();
    void publishAsyncWorks();

    // ----- 同步与历史 -----

    size_t effectiveSyncTailCount(int32_t historyTail) const noexcept;
    std::shared_ptr<Session>      session();
    std::shared_ptr<SessionStore> sessionStore() const;
    std::shared_ptr<BaseAgent>    agent() const;
    SyncQueueSnapshot             queueSnapshot() const;

    // ----- 输入与队列 -----

    void onCancel(std::string_view reason = "unspecified");

    /// 跑一轮恢复轮次: 重启恢复出来的待处理中断已应答, 从图检查点续跑
    /// - 不取队列条目, 也不追加新输入
    asio::awaitable<void> runInterruptResumeTurn();

    // ----- 持久化输入记录 -----

    /// 会话种类写进会话库 meta (已有值不覆盖)
    /// - 写 meta 会建出会话库, 只在会话已写库或即将首次写库时调
    void ensureSessionKindMeta();

    void persistInputStatus(
        std::string_view id,
        std::string_view status,
        uint64_t         promotedSeq = 0
    );
    void recoverPendingInputs();

    // ----- 结束与宽限 -----

    void stopImpl();
    void onGraceExpired();
    void startGraceTimer();
    void cancelGraceTimer();
    bool agentConfigAllowsHeadlessTurn() const;

    // ----- 后台任务段刷新 -----

    void scheduleAsyncWorksStatsPush(std::chrono::milliseconds delay);
    bool hasActiveAsyncWorks() const;

    // ----- 受检订阅模块 (verify::SubscriberModule, 对应 Lean 模型 M6Subscriber) -----

    /// 取连接在模块里的编号 (第一次见到时分配)
    uint64_t subscriberIdFor(const std::shared_ptr<AgentIOTransportBase>& transport);
    /// 把重放窗口的起点告诉模块 (重放判定靠它)
    void syncSubscriberRetainedFrom(uint64_t subId);
    /// 表满时放掉已断开又不在宽限里的记录
    void pruneDetachedSubscribers();

    // ----- 订阅 (压缩完成) -----

    void subscribeSessionEvents();
    /// 发起一次压缩: 在总线发布压缩请求 (发布失败时移除等待项并回失败)
    void publishCompactRequest(uint64_t requestId);

    asio::any_io_executor        ex_;
    std::weak_ptr<AgentEndpoint> agentEndpoint_;
    std::string                  agentId_;
    std::string                  sessionId_;
    Config                       config_;

    /// 本会话自带的 agent (空 = 用 AgentEndpoint 的根 agent)
    std::shared_ptr<BaseAgent> ownAgent_;
    /// 会话种类
    SessionKind sessionKind_ = SessionKind::Agent;
    /// agent 类型名 (派生会话的模板名)
    std::string agentType_;
    /// 创建者 (派生会话)
    std::string creatorAgentId_;
    std::string creatorSessionId_;
    /// 最近一次活动时刻 (回收计时用)
    std::chrono::steady_clock::time_point lastActiveAt_{std::chrono::steady_clock::now()};
    /// 最近一次推给客户端的会话标题 (自动标题变化时据此只推一次; 改名与关注应答也会更新)
    std::string lastPublishedTitle_;

    // 五个协作部件 (实现见各自头文件; 全部只在 ex_ 线程访问)

    /// delta 重放缓冲 (按 seq 单调追加)
    DeltaReplayBuffer deltaBuffer_;
    /// 消息队列 + 队列状态 + collect 静默合并窗口
    /// - 队列本体存在会话上下文 (Session::queue) 里, 这里只走受理流程
    SessionInbox inbox_;
    /// 会话还没加载好时先收下的队列 (预热完成后并入会话的队列)
    std::shared_ptr<SessionQueue> pendingQueue_;
    /// 中断询问与压缩应答
    InterruptBroker interruptBroker_;
    /// 进行中的中断询问 → 展示历史里的行 (结算后移除)
    /// - 待处理中断的表在容器侧 ([AgentHost::interrupts]), 运行时不再保存
    /// 断线宽限定时器
    GraceTimer graceTimer_;
    /// 输入记录持久化 (session_input 表)
    InputLedger ledger_;

    /// 受检订阅模块: 关注本会话的每条连接一条记录 (verify::SubscriberModule)
    /// - 和订阅表在同一线程 (ex_ 线程) 访问, 不加锁
    verify::SubscriberModule subscriberModule_{};
    /// 连接 → 模块里的订阅编号 (第一次关注时分配)
    std::map<std::shared_ptr<AgentIOTransportBase>, uint64_t, std::owner_less<>> subscriberIds_;
    /// 下一条订阅编号
    uint64_t nextSubscriberId_ = 0;

    // collect 静默合并窗口定时器 (由 SessionRuntime 持有, 到期刷 inbox_)
    std::shared_ptr<asio::steady_timer> collectTimer_;

    // 唤醒 channel
    std::shared_ptr<WakeChannel> wakeChannel_;

    // grace / 后台任务段刷新定时器 (后台任务推送留在本类)
    std::shared_ptr<asio::steady_timer> asyncWorksStatsTimer_;
    bool                                asyncWorksStatsPending_ = false;

    /// 本地等待项 (控制面直接调用的应答等待; 编号 -> 通道)
    std::map<uint64_t, std::shared_ptr<LocalReplyChannel>> localReplies_;
    uint64_t                                               nextLocalReplyId_ = 1;
    /// 最近一次轮次结果 (直接调用等本轮结束时读)
    std::optional<WireTurnResult>            lastTurnResult_;
    /// 轮次结果序号 (每收到一条轮次结果加一; 等下一轮结果用)
    uint64_t                                 turnResultSeq_ = 0;
    /// 当前轮已收到的流式正文 (TextToken 拼接; 轮次开始时清空)
    std::string                              turnStreamText_;
    /// 最近一轮的流式正文 (收到轮次结果时从 turnStreamText_ 抄存)
    std::string                              lastTurnStreamText_;
    std::vector<std::shared_ptr<TurnWaiter>> turnWaiters_;
    /// 等驱动循环退出的调用 (驱动循环退出时逐个唤醒)
    std::vector<std::shared_ptr<DriverExitWaiter>> driverExitWaiters_;

    /// 等会话预加载结束的等待者 (预加载结束或运行停止时全部唤醒; 见 [awaitSessionLoaded])
    std::vector<std::shared_ptr<SessionLoadedWaiter>> sessionLoadedWaiters_;
    /// 会话预加载是否已经结束 (幂等唤醒用)
    bool sessionLoadedSignaled_ = false;

    bool sessionSubscribed_ = false;
    size_t compactDoneSubId_ = 0;

    std::atomic<bool> running_{false};
    std::atomic<bool> turnActive_{false};
    std::atomic<bool> stopped_{false};
    /// 收到"恢复中断轮次"请求 (由驱动循环在空闲时处理)
    std::atomic<bool> resumeRequested_{false};
};

// ---------------------------------------------------------------------------
// AgentEndpoint: 一个根 (agent) 在 host 端点里的分组对象
//
// 持有: 该根的会话运行时表、该根总线的订阅 (插件事件 / 权限状态)、
// agent 级处理 (会话列表 / 改名 / 模型 / 权限 / host tool / 组件清单)。
// 不持有连接: 推送经 HostEndpoint 的 publishAgent 发出。
// ---------------------------------------------------------------------------

class AgentEndpoint : public std::enable_shared_from_this<AgentEndpoint> {
public:

    AgentEndpoint(std::shared_ptr<HostEndpoint> endpoint, std::string agentId);

    ~AgentEndpoint();

    const std::string& agentId() const noexcept {
        return agentId_;
    }

    /// 所在的 host 端点 (端点已释放时为空)
    std::shared_ptr<HostEndpoint> endpoint() const {
        return endpoint_.lock();
    }

    /// 绑定根 agent (挂载时调用; 卸载时传空)
    void setAgent(std::shared_ptr<BaseAgent> agent);

    std::shared_ptr<BaseAgent> agent() const;

    /// 取/建一个会话运行时 (同一 sessionId 只有一个; 根会话属性)
    std::shared_ptr<SessionRuntime> getOrCreateSession(const std::string& sessionId);

    /// 取/建一个会话运行时, 带会话属性 (自带 agent / 种类 / 类型 / 创建者)
    std::shared_ptr<SessionRuntime> getOrCreateSession(
        const std::string&          sessionId,
        const SessionRuntimeOptions& options
    );

    /// 按 sessionId 找会话运行时 (没有则空)
    std::shared_ptr<SessionRuntime> findSession(const std::string& sessionId) const;

    /// 根被卸载: 停止并移除全部会话运行时与订阅
    void shutdown();

    /// 停止全部会话运行时并从登记表移除
    /// - 还没退出的驱动循环经退役列表保留, 供收尾等待 (`hasRunningSessions`)
    void stopSessions();

    /// 停止一个会话运行时并从登记表移除 (下一次取会话会新建)
    void stopSession(const std::string& sessionId);

    /// 会话运行时是否忙 (有轮次在跑或有排队输入; 没有运行时算空闲)
    bool sessionBusy(const std::string& sessionId) const;

    /// 会话运行时最近一次活动时刻 (没有运行时为空)
    std::optional<std::chrono::steady_clock::time_point>
        sessionLastActiveAt(const std::string& sessionId) const;

    /// 还有会话在跑轮次或有排队输入 (一次性运行收尾前等它们跑完)
    bool hasActiveWork() const;

    /// 还有会话运行时的驱动循环没退出 (停止后等循环结束再释放)
    bool hasRunningSessions() const;

    // ----- 直接服务接口 (控制面命令用; 直接调用, 不经连接与线协议) -----

    /// 持久化会话列表 (分页/关键词检索; 有线程池时在其上查库)
    /// - [kinds] 会话种类过滤; 空 = 只列根会话 (`agent`)
    asio::awaitable<ServiceResult> listSessions(
        const std::string&              keyword,
        int64_t                         beforeMs,
        const std::string&              beforeId,
        uint32_t                        limit,
        const std::vector<std::string>& kinds = {}
    );

    /// 重命名会话 (写会话库并推送标题变化)
    ServiceResult renameSession(const std::string& sessionId, const std::string& title);

    /// 新增模型配置: 校验、写入模型配置文件并注册; `sessionId` 非空时同时切到新模型
    ServiceResult addModel(const ModelConfig& mc, const std::string& sessionId);

    /// 删除模型配置: 写配置文件并注销; 正在使用的模型不允许删除
    ServiceResult removeModel(const std::string& name, const std::string& sessionId);

    /// 设置授权策略; 没有权限中间件时失败
    /// - `sessionId` 为空: 改根默认; 非空: 改该会话的覆盖 (`accessPolicy` 为空或
    ///   `inherit` 时清掉覆盖)
    ServiceResult setAccessPolicy(const std::string& accessPolicy, const std::string& sessionId);

    /// 模型清单快照
    WireModelList modelListSnapshot() const;

    /// 会话当前模型名 (没有根或会话时为空)
    std::string currentModelOf(const std::string& sessionId) const;

    /// 已创建的会话运行时个数
    size_t sessionCount() const noexcept {
        return sessions_.size();
    }

    // ----- agent 级请求 (地址 agentId) -----

    void handleListSessions(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireListSessions&                      req,
        uint64_t                                     requestId
    );
    void handleRenameSession(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireRenameSession&                     req,
        uint64_t                                     requestId
    );
    void handleModelAdd(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireModelAdd&                          req,
        uint64_t                                     requestId
    );
    void handleModelRemove(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireModelRemove&                       req,
        uint64_t                                     requestId
    );
    void handlePermissionSet(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireSetAccessPolicy&                   req,
        uint64_t                                     requestId
    );
    void handleHostToolRegister(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireHostToolRegister&                  req,
        uint64_t                                     requestId
    );
    void handleHostToolUnregister(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireHostToolUnregister&                req,
        uint64_t                                     requestId
    );
    void handleGetAppendComponentInfo(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireGetAppendComponentInfo&            req,
        uint64_t                                     requestId
    );
    void handlePluginDataUp(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WirePluginDataUp&                      req,
        uint64_t                                     requestId
    );

    /// 处理会话级请求: 按 sessionId 找到/建出会话运行时再转发
    void routeSessionMessage(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        WireMessage                                  msg,
        uint64_t                                     requestId
    );

    /// 一条连接关注了本根的一个会话: 首次关注时补发 agent 级状态
    /// (model_list / permission_state)
    void sendAgentState(const std::shared_ptr<AgentIOTransportBase>& transport);

    /// 模型清单快照 (transport 为空 = 广播给所有连接)
    void sendModelList(const std::shared_ptr<AgentIOTransportBase>& transport = nullptr);

    /// 权限状态快照
    WirePermissionState permissionStateSnapshot() const;

    /// 会话自己的授权策略覆盖 (没有覆盖或没有权限中间件时返回 nullopt)
    std::optional<agentxx::base::AccessPolicy>
        sessionAccessPolicy(const std::string& sessionId) const;

    /// 会话的有效授权策略 (没有权限中间件时按 `ask` 回)
    agentxx::base::AccessPolicy effectiveAccessPolicy(const std::string& sessionId) const;

    /// 本根是否加载了权限中间件
    bool hasPermissionMiddleware() const;

    /// 向本根的客户端执行一次 host tool 调用 (选一个注册了该工具的连接)
    asio::awaitable<std::string> callHostToolAsync(
        std::string_view         name,
        const utilxx_base::Json& args,
        uint32_t                 timeoutSec
    );

    /// 一条连接注册/注销的 host tool 名字变化时同步本根工具表
    void addHostTools(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::vector<std::string>&              names
    );
    void removeHostTools(const std::shared_ptr<AgentIOTransportBase>& transport);

    /// 界面连接全部断开时通知本根的会话运行时进入宽限期
    void notifyNoUiConnections();

    /// 处理客户端对 `host_tool_call` 的应答 (由 HostEndpoint 按 requestId 转进来)
    void handleHostToolReply(const std::shared_ptr<AgentIOTransportBase>& sender, const WireReply& reply);

private:

    friend class AgentModelPermissions;

    void subscribeAgentEvents();
    void publishAgent(WireMessage msg);

    /// 只弱引用端点: HostEndpoint::agents_ 持有本对象, 强引用会形成环
    /// (容器释放后端点与根分组都析构不了)
    std::weak_ptr<HostEndpoint> endpoint_;
    std::string                 agentId_;
    std::weak_ptr<BaseAgent>    agent_;

    /// 模型配置与权限状态
    AgentModelPermissions modelPermissions_{*this};
    /// host tool 调用桥 (调用号、挂起应答与注册表同步)
    AgentHostToolBridge hostTools_{*this};
    /// 会话运行时目录 (取/建、停止与退役列表; 最后声明, 析构时先停止运行时)
    AgentSessionDirectory sessions_;

    bool   busSubscribed_ = false;
    size_t pluginSubId_   = 0;
    size_t hostSubId_     = 0;
    /// 上行 plugin_data_up 对端缺失警告冷却 (按插件名)
    std::map<std::string, std::chrono::steady_clock::time_point, std::less<>> uplinkWarnAt_;
};

// ---------------------------------------------------------------------------
// HostEndpoint: 每个 AgentHost 一个的连接端点 (host io 线程, 单线程无锁)
//
// - 连接表与每连接状态 (角色、能力、关注集合、广播订阅、host tool 注册)
// - 路由: host 级直接处理; agent 级按 msg.agentId; 会话级按 (agentId, sessionId)
// - 出站: publishSession / publishAgent / publishHost
// - 收包循环与按连接发送用 AgentIOBase 的 serveConnection / sendOnConnection
// ---------------------------------------------------------------------------

class HostEndpoint : public AgentIOBase,
                     public std::enable_shared_from_this<HostEndpoint> {
    friend class AgentEndpoint;
    friend class AgentHostToolBridge;

public:

    /// 每条连接的覆盖参数
    struct ServeOptions {
        ClientRole                role             = ClientRole::Ui;
        std::chrono::milliseconds interruptTimeout = std::chrono::milliseconds{-1}; ///< <0 = 用配置默认值
        size_t                    deltaBufferCap   = 0;  ///< 0 = 用配置默认值
        /// 已经读过的一条消息 (接入方为鉴权先读走了 hello): 端点先处理它再进收包循环
        std::optional<WireMessage> firstMessage;
    };

    /// 一条连接上某个关注会话的状态 (定义在 connection_table.h)
    using FocusState = agentxx::agent::FocusState;

    /// 进程级广播订阅状态 (定义在 connection_table.h)
    using BroadcastWatchState = agentxx::agent::BroadcastWatchState;

    /// 一条连接的状态 (定义在 connection_table.h)
    using ConnectionState = agentxx::agent::ConnectionState;

    static std::shared_ptr<HostEndpoint>
        create(std::shared_ptr<AgentHost> host, EndpointConfig config);

    ~HostEndpoint();

    const EndpointConfig& config() const noexcept {
        return config_;
    }

    void setConfig(EndpointConfig config) {
        config_ = std::move(config);
    }

    asio::any_io_executor executor() const {
        return ex_;
    }

    /// 所在的 AgentHost (容器已释放时为空)
    std::shared_ptr<AgentHost> host() const {
        return host_.lock();
    }

    // ----- 连接 -----

    /// 在给定传输上服务一个连接 (收包循环 + 断线清理); 调用方 co_await
    /// 不写成 `ServeOptions options = {}` 默认实参: GCC 16 在类内求值嵌套结构体
    /// ServeOptions 的默认成员初始化器会报 "required before the end of its enclosing class"。
    asio::awaitable<void> serveTransport(std::shared_ptr<AgentIOTransportBase> transport) {
        return serveTransport(std::move(transport), ServeOptions{});
    }

    /// 同上, 带每条连接的覆盖参数
    asio::awaitable<void>
        serveTransport(std::shared_ptr<AgentIOTransportBase> transport, ServeOptions options);

    /// 已接入的连接数 (诊断用)
    size_t connectionCount() const noexcept {
        return connections_.size();
    }

    /// 是否存在存活的界面连接 (Control 角色不算)
    bool hasAliveUiConnection() const noexcept;

    /// 取连接的覆盖参数 (超时/缓冲容量)
    std::chrono::milliseconds
        interruptTimeoutOf(const std::shared_ptr<AgentIOTransportBase>& transport) const;
    size_t deltaBufferCapOf(const std::shared_ptr<AgentIOTransportBase>& transport) const;

    /// 该连接的角色 (控制面 / 界面)
    bool isControlConnection(const std::shared_ptr<AgentIOTransportBase>& transport) const;

    /// 该连接声明的能力清单 (连接不存在时返回空)
    std::vector<std::string>
        capabilitiesOf(const std::shared_ptr<AgentIOTransportBase>& transport) const;

    // ----- 根挂载/卸载通知 -----

    void onRootMounted(
        const std::shared_ptr<BaseAgent>& agent,
        const std::string&                agentId,
        const std::string&                name,
        const std::string&                owner,
        bool                              primary
    );
    void onRootUnmounted(const std::string& agentId);

    /// 全部根的清单 (给 hello_ack / agent_list)
    std::vector<WireAgentInfo> agentInfos() const;

    /// 已创建的会话运行时总数 (全部根)
    size_t sessionCount() const;

    // ----- 会话事件观察者 -----

    /// 会话事件的观察者: 每条会话级推送都会调用一次 (控制面事件流用)
    /// - 在端点 io 线程上调用; 参数为会话地址与被推送的消息
    using SessionEventObserver = SessionEventFanout::SessionEventObserver;

    /// 注册会话事件观察者, 返回编号 (0 = 失败)
    size_t addSessionEventObserver(SessionEventObserver observer);

    /// 注销会话事件观察者
    void removeSessionEventObserver(size_t id);

    // ----- 出站 -----

    /// 会话级推送: 只发给关注该会话的连接
    /// - 返回 false = 至少一条连接未受理
    bool publishSession(const std::string& agentId, const std::string& sessionId, WireMessage msg);
    /// agent 级推送: 发给所有连接 (返回 false = 至少一条连接未受理)
    bool publishAgent(const std::string& agentId, WireMessage msg);
    /// host 级推送: 发给所有连接 (返回 false = 至少一条连接未受理)
    bool publishHost(WireMessage msg);

    /// 该会话的关注者重推一次同步 (展示历史被整段替换后)
    void publishSessionSyncAll(const std::string& agentId, const std::string& sessionId);

    // ----- 应答 -----

    /// 统一应答 (ok=true)
    void replyOk(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        uint64_t                                     requestId,
        utilxx_base::Json                            data = {}
    );
    /// 统一应答 (ok=false)
    /// - `data` 非空时随失败应答一起回 (如输入被拒时的结构化原因)
    void replyFail(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        uint64_t                                     requestId,
        std::string_view                             reason,
        std::string                                  error = {},
        utilxx_base::Json                            data  = {}
    );

    // ----- 内部: 供 AgentEndpoint / SessionRuntime 使用 -----

    /// 取/建某个根的分组对象
    std::shared_ptr<AgentEndpoint> findAgentEndpoint(const std::string& agentId) const;
    std::shared_ptr<AgentEndpoint> getOrCreateAgentEndpoint(const std::string& agentId);

    /// 关注集合操作
    void focusSession(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId,
        const std::string&                           sessionId,
        int32_t                                      historyTail
    );
    void unfocusSession(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId,
        const std::string&                           sessionId
    );
    bool isFocused(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId,
        const std::string&                           sessionId
    ) const;
    /// 该连接是否已关注该根的任何会话
    bool focusesAnySessionOf(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId
    ) const;

    /// 是否有存活连接正在关注该根下的该会话 (回收判定用)
    bool hasSessionFocus(const std::string& agentId, const std::string& sessionId) const;

    /// 插件关注项: 让回收判定把 (agentId, sessionId) 视作有关注
    /// - `owner` 是插件实例名: 同一属主重复关注幂等, 取消没有的关注项无副作用
    void addPluginSessionFocus(
        const std::string& owner,
        const std::string& agentId,
        const std::string& sessionId
    );
    void removePluginSessionFocus(
        const std::string& owner,
        const std::string& agentId,
        const std::string& sessionId
    );
    /// 清掉一个属主的全部插件关注项 (插件禁用/卸载时用)
    void clearPluginSessionFocus(std::string_view owner);

    /// 连接断开: 清掉它的关注项、广播订阅与 host tool 注册
    void onDisconnect(const std::shared_ptr<AgentIOTransportBase>& transport);

    // ----- host tool 调用 (供 AgentHostToolBridge 使用) -----

    /// 分配一个端点范围内唯一的调用号 (全部根共用)
    int64_t allocateHostToolCallId();

    /// 登记调用号所属的根 (供应答路由)
    void registerHostToolPending(int64_t callId, const std::string& agentId);

    /// 清掉调用号的路由登记
    void unregisterHostToolPending(int64_t callId);

    /// 找一条注册了该 host tool 且存活的连接
    std::shared_ptr<AgentIOTransportBase>
        findHostToolTransport(const std::string& agentId, std::string_view name) const;

    /// 该连接在某个根下登记的 host tool 名表 (没有时创建空表)
    std::vector<std::string>& hostToolsOf(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId
    );

    /// 该连接在某个根下登记的 host tool 名表 (未登记返回空指针)
    std::vector<std::string>* findHostTools(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId
    );

    /// 本地投递一条消息 (没有连接: 应答丢弃; 无客户端端点的本地运行壳用)
    /// - 任意线程可调用: 不在容器 io 线程时先投递到那里再路由 (会话运行时只在
    ///   容器 io 线程上访问)
    void submitLocalMessage(WireMessage msg, uint64_t requestId = 0);

    /// 停止全部会话运行时 (运行壳关闭时)
    void shutdownSessions();

    /// 停止一个会话运行时 (运行壳关闭时: 只停本壳的会话, 不碰同容器的其它根)
    void shutdownSession(const std::string& agentId, const std::string& sessionId);

    /// 停止全部会话运行时, 并把 io_context 推进到驱动循环与已取消的会话处理器都跑完
    ///
    /// - 释放 io_context 之前调用: 驱动协程帧强持有会话运行时, 不等它退出就销毁
    ///   io_context, 最后一个引用会在 io_context 析构过程中释放, 那时会话运行时的
    ///   channel / 定时器所属的 asio 服务可能已经没了
    /// - 调用方所在的 io_context 若已停止, 会先 restart 再 poll (最多等 timeout)
    /// - HostEndpoint 析构时自动调一次 (自己的 ioCtx_ 强引用保证 io_context 仍存活)
    void shutdownSessionsAndDrain(std::chrono::milliseconds timeout = std::chrono::seconds{5});

    /// 还有会话在跑轮次或有排队输入 (一次性运行收尾前等它们跑完)
    bool hasActiveWork() const;

    /// 还有会话运行时的驱动循环没退出 (停止后等循环结束再释放)
    bool hasRunningSessions() const;

    /// 测试辅助: 取某个根的某个会话运行时 (没有则空)
    std::shared_ptr<SessionRuntime>
        findSessionRuntime(const std::string& agentId, const std::string& sessionId) const;

    /// 测试辅助: 取某个根的分组对象 (没有则空)
    std::shared_ptr<AgentEndpoint> findAgentEndpointForTest(const std::string& agentId) const {
        return findAgentEndpoint(agentId);
    }

    void broadcastAgentList();

private:

    explicit HostEndpoint(std::shared_ptr<AgentHost> host, EndpointConfig config);

    /// 处理一条收到的消息 (按作用域路由; AgentIOBase 的连接收包回调)
    void onConnectionMessage(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        WireMessage                                  msg
    ) override;

    /// 连接不再可读: 摘掉它的连接状态、关注项与 host tool 注册
    void onConnectionClosed(const std::shared_ptr<AgentIOTransportBase>& transport) override;

    void handleHello(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const WireHello&                             hello
    );
    void handleSessionFocus(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const WireSessionFocus&                      req
    );
    void handleSessionUnfocus(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const WireSessionUnfocus&                    req
    );
    /// 客户端提交一条待处理中断的应答 (按容器待处理中断表定位)
    void handleInterruptResponse(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const WireInterruptResponse&                 req
    );
    void handleHostToolReply(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const WireReply&                             reply
    );
    void sendAgentListTo(const std::shared_ptr<AgentIOTransportBase>& transport);
    std::vector<WirePluginInfo> loadedPluginInfos() const;
    void sendConnectionError(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        std::string_view                             code,
        std::string                                  message
    );

    /// 处理一条连接的 broadcast_watch 请求 (订阅/退订并应答)
    void handleBroadcastWatch(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const WireBroadcastWatch&                    req
    );
    /// 某个广播频道刚被声明: 为等待它的连接补上订阅并推当前值
    void onBroadcastDeclared(std::string_view id);
    /// 连接断开: 退订该连接的全部广播订阅
    void unsubscribeBroadcasts(ConnectionState& state);
    /// 给一条连接发一条广播值
    void sendBroadcastValue(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           id,
        std::string_view                             payload
    );

    /// 执行器所属的 io_context: 强引用保证它比端点活得久
    /// (端点可能被连接协程持有到容器释放之后, 执行器不能悬空)
    std::shared_ptr<asio::io_context> ioCtx_;
    /// 只弱引用容器: AgentHost::endpoint_ 持有本对象, 强引用会形成环
    /// (容器释放后端点析构不了)
    std::weak_ptr<AgentHost> host_;
    EndpointConfig           config_;
    asio::any_io_executor    ex_;

    /// 连接表: 每条连接的全部状态 (角色 / 能力 / 握手 / 覆盖参数 / host tool 名表 /
    /// 关注集合 / 广播订阅)
    ConnectionTable connections_;
    /// 插件关注项: 属主 (插件实例名) -> 关注的 (根 agentId, sessionId) 集合
    /// - 回收判定 (hasSessionFocus) 把插件关注与连接关注同样看待; 按属主整批清掉
    std::map<std::string, std::set<std::pair<std::string, std::string>>, std::less<>>
        pluginSessionFocus_;
    /// 出站分发与会话事件观察者
    SessionEventFanout fanout_{connections_};
    /// 根分组 (agentId -> AgentEndpoint)
    std::map<std::string, std::shared_ptr<AgentEndpoint>, std::less<>> agents_;
    /// 根清单快照 (挂载时填, 卸载时删)
    std::map<std::string, WireAgentInfo, std::less<>> agentInfos_;
    /// host_tool_call 应答路由: 服务端统一分配的 requestId -> 目标根
    std::map<int64_t, std::string, std::less<>> pendingHostToolAgent_;
    /// host_tool_call 调用号 (全部根共用, 回话按调用号定位到发起根)
    int64_t                                    nextHostToolCallId_ = 1;
};

} // namespace agent
} // namespace agentxx
