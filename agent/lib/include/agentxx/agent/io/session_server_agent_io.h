#pragma once

#include "agentxx/agent/io/agent_io.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/session_input_sink.h"
#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "asio/steady_timer.hpp"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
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
class Session;

/// 按 sessionId 持久的会话控制器 (服务端 AgentIOBase 端点)
///
/// 数据流: BaseAgent → SessionServerAgentIO → 1:N transports → 客户端 AgentIOBase
///         客户端 AgentIOBase → transport → SessionServerAgentIO → BaseAgent
///
/// - 作为 AgentIOBase 被 BaseAgent 驱动; 驱动循环独立于连接存在
/// - 一对多支持 (1:N): 多个 client-io (UI / TUI / CLI / 控制面 / 插件通道) 可以同时
///   连接同一个会话控制器; 会话状态只由本端点持有, client-io 之间不直接通信,
///   大部分 client-io 操作都发给本端点执行, 再由本端点转发给所有 client-io:
///   - 广播 (发给所有 client-io): 会话实时增量 (WireDelta)、轮次结果 (WireTurnResult)、
///     上下文统计 (WireContextStats)、消息队列更新 (WireMessageQueueUpdate)、
///     中断询问 (WireInterruptRequest)、中断结束 (WireInterruptExpired)、
///     插件数据 (WirePluginData)、权限状态 (WirePermissionState)、
///     模型变更 (WireModelInfo changed=true)、会话重命名结果 (WireRenameSessionResult)、
///     会话切换后的同步 (WireSyncPayload 带 sessionId)
///   - 单播 (只回发起请求的 client-io): 握手应答/重放 (HelloAck/Replay)、输入受理应答
///     (WireInputAck / WireAck)、历史分页 (WireViewMessagesPage)、会话列表 (WireSessionList)、
///     模型/上下文/目录/组件清单查询、增删模型结果 (WireAddModelResult / WireRemoveModelResult)
///   - 每个 client-io 各自的偏好 (如 hello 里的 historyTail) 按连接记录, 不互相影响
/// - 持有 delta 环形缓冲, 供重连时增量重放 (seq 连续则重放, 否则回退完整 Sync)
/// - 运行不依赖客户端连接: 可以不接任何客户端单独构造后调用 run(); 客户端断开默认不影响会话
///   (轮次继续执行, 挂起的中断保持等待, 重新接入的客户端经 hello 会重新收到询问)
/// - 可选断线停止: `Config::stopWhenAllClientsDisconnected` 打开后, 仅在至少一个客户端在线时
///   保持运行; 全部客户端断开且轮次活动时进入 gracePeriod 宽限期, 期间任意客户端接入即取消宽限期;
///   `event.allow_headless_turn` 打开时仍不起宽限期也不取消轮次 (没有客户端也把会话跑完)
/// - 线程模型: 所有成员状态 (clients_/deltaBuffer_/pending_/graceTimer_) 仅在 ex_ 线程访问，
///   无需锁保护; stop() 通过 asio::dispatch(ex_) 保证在 ex_ 线程执行清理
class SessionServerAgentIO : public AgentIOBase,
                             public agentxx::agent::SessionInputSink,
                             public std::enable_shared_from_this<SessionServerAgentIO> {
public:

    struct Config {
        std::string sessionId = "session";
        /// 中断/权限等待客户端响应的超时; <=0 表示不限制 (无限等待用户响应)
        std::chrono::milliseconds interruptTimeout = std::chrono::milliseconds{0};
        /// 全部客户端断开后是否停止运行 (默认关闭)
        /// - false: 客户端连接状态变化不影响会话: 全部客户端断开后正在跑的轮次继续执行,
        ///   挂起的中断保持等待; 端点也可以不接任何客户端单独构造并运行
        /// - true: 全部 UI 客户端断开且轮次活动时按 `gracePeriod` 等待重连, 期满仍无客户端
        ///   则取消轮次并结束挂起的中断 (`event.allow_headless_turn` 打开时不取消)
        bool stopWhenAllClientsDisconnected = false;
        /// 断线后保持运行中轮次的宽限期; <=0 表示断线立即取消轮次
        /// - 仅在 `stopWhenAllClientsDisconnected` 打开时生效
        std::chrono::milliseconds gracePeriod = std::chrono::seconds{30};
        /// delta 环形缓冲容量 (按消息数)
        size_t deltaBufferCap = 4096;
        /// 首次接入/切换会话时同步的历史消息窗口大小 (历史分页)
        /// - 0 = 完整同步 (旧行为)
        /// - N > 0 = 仅同步末尾 N 条 (fromIndex=窗口起始下标), 客户端
        ///   (TUI) 向上滚动到窗口顶部时经 WireGetViewMessages 分页拉取
        ///   更早历史, 避免长会话恢复时整份传输
        /// - 仅在 hello 未声明 `historyTail` 时生效 (插件运行时通道、
        ///   未发 hello 的内部端点); 远程客户端的取值以它自己声明的为准
        size_t initialSyncTailCount = 0;
        /// `collect` 投递模式的静默合并窗口
        /// - 窗口内同一客户端的连续输入合并为一条, 窗口结束后按 next-turn 提交
        /// - <=0 表示不合并 (collect 等同 next-turn)
        std::chrono::milliseconds collectWindow = std::chrono::milliseconds{400};
    };

    SessionServerAgentIO(asio::any_io_executor ex, std::weak_ptr<BaseAgent> agent, Config config);

    ~SessionServerAgentIO() override;

    // ----- 多客户端 Transport 管理 (一对多 1:N) -----

    /// 客户端端点角色
    /// - `Ui`: 界面/交互端点 (终端界面、远程客户端)。参与"还有没有存活的客户端"
    ///   判断, 因而影响断线宽限期与断线取消轮次、中断过期通知与后台任务统计推送
    /// - `Control`: 控制面端点 (HTTP 命令面接入的那一个)。不参与上述判断:
    ///   它的接入与离开不应当改变界面的行为
    struct ClientOptions {
        enum class Role : uint8_t {
            Ui = 0,
            Control = 1,
        };

        Role role = Role::Ui;
    };

    /// 设置默认传输层 (覆写 AgentIOBase: 添加到客户端列表并设为当前 transport)
    void setTransport(std::shared_ptr<AgentIOTransportBase> transport) override;

    /// 接入一个新的客户端传输层
    void attachClient(
        std::shared_ptr<AgentIOTransportBase> transport,
        ClientOptions                         options = {}
    );

    /// 接入一个控制面端点 (等同 `attachClient(transport, {Role::Control})`)
    void attachControlClient(std::shared_ptr<AgentIOTransportBase> transport);

    /// 本端点是否已接入该控制面传输
    bool isControlClient(const std::shared_ptr<AgentIOTransportBase>& transport) const;

    /// 移除一个已断开的客户端传输层
    void detachClient(const std::shared_ptr<AgentIOTransportBase>& transport);

    /// 获取当前已连接客户端数量
    size_t clientCount() const noexcept;

    /// 是否存在存活 (alive) 的客户端传输
    bool hasAliveClient() const noexcept;

    /// 获取当前所有客户端传输列表快照
    std::vector<std::shared_ptr<AgentIOTransportBase>> clients() const;

    /// 广播消息到所有活跃的客户端
    void broadcastToClients(const WireMessage& msg);

    /// 广播消息给除指定客户端以外的其余活跃客户端
    /// - 用于"先向发起方定向应答, 再向其他人广播状态变化"的场景 (如权限状态切换),
    ///   避免发起方收两条 (收到是幂等的, 但会多出一条界面事件)
    /// - [except] 为空时等同 [broadcastToClients]
    void broadcastToClientsExcept(
        const std::shared_ptr<AgentIOTransportBase>& except,
        const WireMessage&                           msg
    );

    /// 定向发送消息给特定客户端
    /// - [transport] 为空: 等同 broadcastToClients (面向所有客户端)
    /// - [transport] 已断开: 丢弃这条消息 (应答不能漏给其他客户端), 记日志 Debug
    void sendToClient(const std::shared_ptr<AgentIOTransportBase>& transport, WireMessage msg);

    // ----- AgentIOBase: 主动发送 (覆写: 新产出的 WireDelta 先写入重放缓冲再广播给所有客户端) -----
    void sendToPeer(WireMessage msg) override;

    // ----- AgentIOBase: 传输接收循环 -----
    /// 针对基类 transport 运行接收循环 (兼容原有单连接用法)
    asio::awaitable<void> runTransportLoop() override;

    /// 针对特定客户端传输层运行接收循环 (多连接并发使用)
    asio::awaitable<void> runTransportLoop(std::shared_ptr<AgentIOTransportBase> transport);

    // ----- AgentIOBase: 对端从我这拉取的 (BaseAgent 调用) -----
    asio::awaitable<std::optional<std::string>> getInput() override;
    asio::awaitable<utilxx_base::Json>          handleInterrupt(
                 std::string_view sessionId,
                 std::string_view interruptNode,
                 std::string_view interruptValue,
                 std::string_view interruptArgJson
             ) override;

    // ----- AgentIOBase: 对端发来的消息分发 -----
    void onPeerMessage(WireMessage msg) override;
    void onPeerMessage(WireMessage msg, const std::shared_ptr<AgentIOTransportBase>& sender);

    // ----- 生命周期 -----

    /// 驱动循环: 取输入 -> 执行对话轮次 -> 推送结果; 由 AgentServer 创建控制器时 co_spawn 一次
    /// - 不要求先接入客户端: 没有 transport / 客户端时也能运行, 输入可经 onPeerMessage / submitTurnInput 送入,
    ///   产出的事件没有人接收时直接丢弃
    asio::awaitable<void> run();

    /// 停止驱动循环 (关闭输入 channel/取消轮次/失败 pending)
    void stop();

    // ----- 连接管理 -----

    /// 处理客户端 hello: 按需重放 delta 或完整 Sync, 发送 helloAck (仅定向回复给 sender 客户端)
    void handleHello(
        const WireHello&                             hello,
        std::vector<std::string>                     models = {},
        const std::shared_ptr<AgentIOTransportBase>& sender = nullptr
    );

    /// 传输断开时调用: 若指定 transport 则仅移除该客户端;
    /// 仅在 `stopWhenAllClientsDisconnected` 打开、无存活客户端且轮次进行中时才启动 grace 定时器
    void onDisconnect(const std::shared_ptr<AgentIOTransportBase>& transport = nullptr);

    // ----- 查询 -----

    std::string_view sessionId() const noexcept {
        return config_.sessionId;
    }

    /// 中断等待超时 (供 BaseAgent 中断请求显式传递, 避免被总线默认超时截断)
    std::chrono::milliseconds interruptTimeout() const noexcept {
        return config_.interruptTimeout;
    }

    /// 会话是否还有待跑的轮次 (正在跑, 或队列里还有排队的输入)
    /// - 队列里还有条目也算"忙": 事件投递据此决定"插进本次轮次"还是"排队"
    /// - override [SessionInputSink::turnActive]
    bool turnActive() const noexcept override {
        return turnActive_.load(std::memory_order_acquire) || !messageQueue_.empty();
    }

    /// 作为新一轮输入入队 ([SessionInputSink] 实现)
    /// - 与用户输入走同一条队列, 但带上来源标记 (`event:<名字>`)
    /// - 端点已停止时返回 false (调用方计丢弃)
    bool submitTurnInput(
        std::string_view text,
        std::string_view source,
        bool             unpausePaused
    ) override;

    /// 后台任务表变化 ([SessionInputSink] 实现)
    ///
    /// 界面的「后台任务」段随上下文统计下发 (见 [sendContextStats]), 而任务表变化本身
    /// 不会触发任何下发 —— 排队转运行、任务结束这些变化界面就看不到。这里把最新快照
    /// 重推一次给所有客户端, 并合并短时间内的多次变化。
    ///
    /// - 还有排队/运行中的任务时按秒续推, 让界面上的"已跑时长"继续走; 全部终态后
    ///   推送一次即停
    /// - 无存活客户端时不排定时器 (等下一次握手自然会拿到快照)
    /// - 可从任意线程调用 (统一投递到本端点的执行器)
    void onAsyncWorksChanged() override;

    /// 展示历史被整段替换后重推一次同步 (插件接口表 `set_view_messages`)
    /// - 尾窗大小按每个客户端自己声明的 historyTail
    /// - 可从任意线程调用 (统一投递到本端点的执行器)
    void onViewMessagesReplaced() override;

    /// 驱动循环 run() 是否仍在运行 (用于停止时等待其退出)
    bool running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    /// 测试辅助: 强制设置轮次活动状态
    void setTurnActiveForTest(bool v) noexcept {
        turnActive_.store(v, std::memory_order_release);
    }

    /// 测试辅助: 获取消息队列是否处于暂停态
    bool isQueuePausedForTest() const noexcept {
        return queueState_ == SessionQueueState::Paused;
    }

    /// 当前消息队列状态
    SessionQueueState queueState() const noexcept {
        return queueState_;
    }

    /// 测试辅助: 获取当前消息队列大小
    size_t queueSizeForTest() const noexcept {
        return messageQueue_.size();
    }

    /// 切换本端点绑定的会话 (会话选择弹窗确认后由客户端经 WireSwitchSession 请求)
    /// - 重新绑定 config_.sessionId 到目标会话 (不存在时由 SessionStore 从持久化恢复创建)
    /// - 清空 delta 重放缓冲 (新会话 delta seq 独立编号)
    /// - 回推新会话的完整 Sync + 模型信息 + 上下文统计, 客户端据此恢复界面
    /// - 仅当无进行中轮次时生效 (客户端已做前置拦截, 此处双重保护)
    void switchSession(std::string newSessionId);

protected:

    // ----- AgentIOBase: 被动接收回调 (server 端点不会从 client 收到这些消息,
    //       空实现仅用于满足纯虚约定) -----
    void onDelta(const WireDelta& delta) override;
    void onSync(const WireSyncPayload& payload) override;

private:

    using ErrorCode = utilxx_base::AsioErrorCode;

    struct PendingInterrupt {
        std::shared_ptr<asio::experimental::concurrent_channel<void(ErrorCode, utilxx_base::Json)>>
                    ch;
        std::string node;
        std::string value;
        std::string argJson;
    };

    using RespChannel = asio::experimental::concurrent_channel<void(ErrorCode, utilxx_base::Json)>;
    using WakeChannel = asio::experimental::concurrent_channel<void(ErrorCode, int)>;

    /// 取 seq 之后的 delta; nullopt 表示需完整 Sync
    std::optional<std::vector<WireDelta>> deltasSince(uint64_t seq);

    WireSyncPayload buildFullSync();
    /// 构建同步载荷; tailCount>0 时仅取末尾 tailCount 条 (历史分页尾窗)
    /// - fromIndex = 窗口起始绝对下标, totalMessages = 会话总消息数;
    ///   客户端据此展示"上方还有更早消息"并按 WireGetViewMessages 分页拉取
    /// - tailCount==0 时等价 buildFullSync() (全部, fromIndex=0)
    WireSyncPayload buildTailSync(size_t tailCount);
    /// 构建增量补拉载荷: 仅含 [afterSeq] 之后的展示消息
    /// - `incremental = true`: 客户端按 msg.id 去重后追加到本地历史尾部
    /// - 消息 id 为空的老数据不可去重: 此时返回完整同步 (调用方回退)
    WireSyncPayload buildIncrementalSync(std::vector<SequencedViewMessage> rows, uint64_t afterSeq);
    std::shared_ptr<Session> session();

    /// 构建模型信息快照 (WireModelInfo): 当前会话模型名 + 可用模型列表 +
    /// 各模型多模态能力
    /// - 能力 (image/audio/video 输入) 取自 agent 配置的 availableModels,
    ///   与具体会话无关; 客户端据此判断输入栏是否展示附件按钮
    /// - 客户端接入 (WireGetModel) 与会话切换 (switchSession) 都必须带上
    ///   该字段, 否则切换会话后客户端的能力表为空, 附件按钮会消失
    ///
    /// - `args`:
    ///     - [sessionId] 目标会话 id (取该会话的当前模型名)
    ///
    /// - `return` agent 已释放时返回除空模型名外全空的响应
    WireModelInfo buildModelInfo(std::string_view sessionId);

    /// 广播模型信息给所有 client-io (模型选择 / 增删模型 / 轮次携带模型 / 切换会话)
    /// - `changed=true` 表示服务端状态发生了变更, 客户端应采用 `currentModel`
    ///   (其它 client-io 的操作已改变服务端模型)
    void broadcastModelInfo(bool changed);

    /// 按每个客户端自己声明的历史尾窗分别构建一份 Sync 并广播 (会话切换 / 整段替换历史)
    void broadcastSync();

    /// 处理客户端新增模型配置请求 (WireAddModel)
    ///
    /// 顺序: 校验 (与客户端表单同一套规则, 见
    /// agentxx::agent::validateNewModelConfig) → 写入 {dataDir}/agentxx-config.yaml
    /// (文件不存在则创建) → 注册到 ModelProviderRegistry 与
    /// AgentConfig::availableModels → 当前会话切换为新模型 → 应答
    /// (WireAddModelResult) + 回推模型信息 (WireModelInfo)。
    ///
    /// 先写入磁盘再注册: 写盘失败时不注册, 避免出现"本次能用、重启后模型消失"的
    /// 半生效状态; 任何失败都经应答的 error 文本告知客户端。
    ///
    /// - `args`:
    ///     - [req] 客户端提交的模型配置
    ///     - [sender] 发起请求的客户端 transport (应答只回给它; 模型信息广播给所有 client-io)
    void handleAddModel(
        const WireAddModel&                          req,
        const std::shared_ptr<AgentIOTransportBase>& sender
    );

    /// 处理客户端删除模型配置请求 (WireRemoveModel)
    void handleRemoveModel(
        const WireRemoveModel&                       req,
        const std::shared_ptr<AgentIOTransportBase>& sender
    );

    /// 处理客户端注册的外部工具 (WireHostToolRegister)
    void handleHostToolRegister(
        const WireHostToolRegister&                  req,
        const std::shared_ptr<AgentIOTransportBase>& sender
    );

    /// 处理客户端注销的外部工具 (WireHostToolUnregister)
    void handleHostToolUnregister(
        const WireHostToolUnregister&                req,
        const std::shared_ptr<AgentIOTransportBase>& sender
    );

    /// 处理客户端返回的外部工具执行结果 (WireHostToolResult)
    /// - [sender] 来源 transport (带 reqId 时回通用应答; 未知 callId → `call_not_found`)
    void handleHostToolResult(
        const WireHostToolResult&                    resp,
        const std::shared_ptr<AgentIOTransportBase>& sender
    );

    /// 反向调用客户端执行主程序工具
    asio::awaitable<std::string> callHostToolAsync(
        std::shared_ptr<AgentIOTransportBase> client,
        std::string_view                      name,
        const utilxx_base::Json&              args,
        uint32_t                              timeoutSec
    );

    /// 向客户端推送当前上下文统计 (target 指定时仅发向该客户端; 为空时向所有客户端广播)
    void sendContextStats(const std::shared_ptr<AgentIOTransportBase>& target = nullptr);

    /// 清理一条连接在本端点上的记录 (断线 / 停止时调用):
    /// 退订广播、去掉 control 标记、清历史尾窗、注销该客户端注册的 host tool
    void cleanupClientResources(const std::shared_ptr<AgentIOTransportBase>& client);

    /// 向客户端推送当前消息队列更新
    void sendMessageQueueUpdate();

    /// 追加一条排队消息并同步客户端 (空闲时解除暂停并唤醒驱动循环)
    /// - `source` 来源标记 (事件投递用 `event:<名字>`; 只在服务端内部使用)
    /// - `unpauseHalted` 空闲且队列处于暂停态时是否解除暂停 (默认 true = 用户输入语义;
    ///   事件投递默认 false, 保持"积压不自动继续")
    /// - `resumeIfPaused` 轮次还在跑时也登记"结果必须进上下文": 条目带上
    ///   [MessageQueueItem::resumeRequested], 轮末就不置暂停 (事件投递进来时
    ///   还没到轮末, 那一刻队列没处于暂停态, 只传 `unpauseHalted` 会丢掉这个意向)
    /// - `return` 分配的条目 id (内容为空时返回空串, 不追加)
    std::string pushMessageQueueItem(
        std::string                  text,
        std::string                  model        = "",
        std::vector<MediaAttachment> attachments  = {},
        std::string                  delivery     = std::string{InputDelivery::NextTurn},
        bool                         recovered    = false,
        std::string                  source       = {},
        bool                         unpauseHalted = true,
        bool                         resumeIfPaused = false
    );
    void interruptAndRunNext();
    void clearMessageQueue();
    /// 删除消息队列条目; `return` false = 条目不存在 (调用方回 MessageNotFound)
    bool removeQueueItem(std::string_view itemId);

    // ----- 输入投递 (仅 ex_ 线程) -----

    /// 受理一条客户端输入 (投递模式分发 + 应答 + 收件箱写入数据库)
    ///
    /// 顺序: 会话校验 → 参数校验 (空内容/投递模式) → 按投递模式分发:
    /// - `next-turn`: 进入消息队列 (空闲时立即执行)
    /// - `next-step`: 轮次进行中登记为待注入 (下一个 modelcall 边界写入上下文),
    ///   空闲时按 next-turn 处理
    /// - `inject`:    登记为待注入 (只进入下一次请求; 不改写上下文/不唤醒会话)
    /// - `collect`:   进入静默合并窗口, 窗口结束后按 next-turn 提交
    ///
    /// 受理结果经 [WireInputAck] 回给请求方 (仅 requestId > 0 时);
    /// 被拒绝的输入不写收件箱。
    ///
    /// - `args`:
    ///     - [input]  客户端输入 (携带 sessionId/delivery/requestId)
    ///     - [sender] 来源 transport (应答只发给它; 为空时广播)
    void handleUserInput(WireUserInput input, const std::shared_ptr<AgentIOTransportBase>& sender);

    /// 发送输入受理应答 (requestId == 0 时跳过: 旧客户端不认识该消息类型)
    void sendInputAck(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        uint64_t                                     requestId,
        std::string_view                             delivery,
        std::string_view                             status,
        std::string_view                             reason = {},
        std::string                                  detail = {},
        std::string_view                             itemId = {}
    );

    /// 回通用应答 ([WireAck])
    /// - `reqId == 0` 直接跳过: 旧客户端/未投递 reqId 的请求保持原行为
    /// - 未与 `reqId != 0` 配对的应答不会被调用方收到, 发出去也只会被丢弃
    void sendAck(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        uint64_t                                     reqId,
        bool                                         ok,
        std::string_view                             reason = {},
        std::string                                  error  = {},
        utilxx_base::Json                            data   = {}
    );

    /// 队列状态转移 (记 Debug 日志: 旧状态 → 新状态 + 原因)
    void setQueueState(SessionQueueState state, std::string_view reason);

    /// 队列是否处于"不自动继续"状态
    bool isQueueHalted() const noexcept {
        return queueState_ == SessionQueueState::Paused;
    }

    /// 收件箱写入数据库 (status=admitted): 进程重启后可按"待确认"恢复
    /// - 无持久化 / 条目无 id / payload 为空时 no-op
    void persistInputAdmitted(const MessageQueueItem& item, uint64_t requestId);

    /// 标记收件箱条目终态 (promoted/dropped)
    void persistInputStatus(std::string_view id, std::string_view status, uint64_t promotedSeq = 0);

    /// 从持久化收件箱恢复未投递输入 (run() 预热会话后调用一次)
    /// - 只恢复 status=admitted 的条目, 作为"待确认"进入队列并置 Paused
    ///   (不自动执行, 避免重启后重放副作用)
    void recoverPendingInputs();

    /// `collect` 静默窗口到期: 合并暂存输入为一条并提交
    void flushCollectWindow();

    void startGraceTimer();
    void cancelGraceTimer();
    void failAllPending();

    /// 配置是否允许"没有客户端也把会话跑完" (`event.allow_headless_turn`)
    /// - 为 true 时客户端断开不取消正在跑的轮次, 也不起宽限定时器
    bool agentConfigAllowsHeadlessTurn() const;

    /// 排定一次「后台任务」段刷新 (仅 ex_ 线程)
    /// - 已在排定中时忽略: 窗口内的多次变化合并成一次推送, 那一刻读到的就是最新快照
    /// - 无存活客户端 / 端点已停止时不排
    void scheduleAsyncWorksStatsPush(std::chrono::milliseconds delay);

    /// 本会话是否还有排队或运行中的后台任务 (决定是否按秒续推已跑时长)
    bool hasActiveAsyncWorks() const;

    /// 处理客户端历史分页请求 (WireGetViewMessages → WireViewMessagesPage, target
    /// 指定时仅回复给请求方)
    void handleGetViewMessages(
        const WireGetViewMessages&                   req,
        const std::shared_ptr<AgentIOTransportBase>& target = nullptr
    );

    /// 处理会话重命名 (WireRenameSession → WireRenameSessionResult)
    /// - 标题写入会话库 `meta.title` 并标记来源为用户; 空标题/会话不存在/无持久化
    ///   都回 ok=false + 可读原因 (客户端据此提示)
    /// - 成功时发起方收到带 reqId 的应答, 其余 client-io 收到 reqId=0 的成功结果
    ///   (会话列表标题跟着更新)
    void handleRenameSession(
        const WireRenameSession&                     req,
        const std::shared_ptr<AgentIOTransportBase>& sender = nullptr
    );

    /// 会话 ID 校验 (端点绑定单一会话; 统一入口校验)
    /// - `sessionId` 为空: 视为"未指定", 按当前绑定会话处理 (旧客户端兼容)
    /// - 与当前绑定会话不一致: 拒绝该请求, `reqId` 非 0 时回
    ///   `WireAck{ok=false, reason="session_mismatch"}`, 否则回 WireError(SessionMismatch)
    ///   —— 带 reqId 的调用方拿确定的失败, 不必等超时
    ///
    /// - `args`:
    ///     - [sessionId] 请求携带的会话 ID
    ///     - [sender]    请求来源 transport (错误应答只发回给它)
    ///     - [what]      请求名称 (日志与错误文本用, 如 "user_input")
    ///     - [reqId]     请求的关联序号 (0 = 不回通用应答)
    /// - `return` 是否接受该请求
    bool acceptSessionScope(
        std::string_view                             sessionId,
        const std::shared_ptr<AgentIOTransportBase>& sender,
        std::string_view                             what,
        uint64_t                                     reqId = 0
    );

    /// 切换会话进行中时暂存发给目标会话的请求 (仅 ex_ 线程)
    ///
    /// 切换要先把目标会话历史在线程池里加载完 (避免 io 线程阻塞读), 期间端点仍
    /// 绑定在旧会话上。客户端切换后紧接着发的请求 (如"沿用当前模型"的
    /// WireSelectModel) 若按旧绑定校验会被判为会话不匹配而丢弃, 只能在切换提交
    /// 后按到达顺序重新分发 —— 效果等同"这些请求在切换之后才发出"。
    ///
    /// - `args`:
    ///     - [msg]    收到的消息
    ///     - [sender] 消息来源 transport (重放时原样回传, 保证错误应答仍只发给来源)
    /// - `return` true = 已暂存, 调用方应直接返回; false = 照常分发
    bool stashWhileSwitching(
        const WireMessage&                           msg,
        const std::shared_ptr<AgentIOTransportBase>& sender
    );

    /// 重新分发切换期间暂存的请求 (切换提交或失败后调用, 按到达顺序)
    void replayStashedWhileSwitching();

    /// 实际清理逻辑 (须在 ex_ 线程执行)
    void stopImpl();

    /// 结束一个挂起的中断 (把结果交给等待方并广播"已过期")
    /// - `return` 是否命中一个尚未应答的中断 (供命令应答判断 `interrupt_not_found`)
    bool resolveInterrupt(int64_t id, utilxx_base::Json result);
    /// 取消会话当前轮次 (取消令牌级联到正在跑的 LLM 请求 / 工具 / HIL 等待)
    /// - `reason` 只用于日志: 排查"没有用户操作但轮次被取消"时能直接看出是谁发起的
    void onCancel(std::string_view reason = "unspecified");

    // ----- 插件事件转发 (仅 ex_ 线程访问) -----

    /// 订阅主题并向客户端转发 (run 开始时调用一次):
    /// - `plugin.` 段: agent 侧插件 publish 的事件原样转发为
    ///   WirePluginData (topic/data), 主程序不解析载荷语义
    /// - `agentxx.agent.host.` 段: 主程序约定事件 (client_attached /
    ///   server_plugins) 同样转发
    /// - 频率由插件自身控制; 客户端据此判断插件可用性并展示
    /// - 注册成功后向总线发布主程序约定事件
    ///   `agentxx.agent.host.client_attached` (见文件头约定事件注释),
    ///   双端插件可据此重发当前状态快照
    ///   (修复"一次性 status 事件先于订阅发布而丢失"的滞留显示问题)
    /// - 同时订阅权限状态变更事件 (service.permission.full_auth): 状态变化时
    ///   向所有客户端广播 WirePermissionState (见 [subscribePermissionEvents])
    void subscribePluginEvents();

    /// 订阅"完全授权所有权限"状态变更事件 (run 开始时调用一次, 与插件事件订阅同处)
    /// - 权限状态由 agent 侧权限中间件持有, 客户端 (TUI Info 侧边栏按钮) 只能
    ///   经服务端读写; 状态变化 (询问卡片勾选 / 任一客户端切换) 经本订阅广播
    ///   给所有已连接客户端, 多端界面保持一致
    void subscribePermissionEvents(const std::shared_ptr<agentxx::events::EventBus>& bus);

    /// 订阅上下文压缩完成事件 (`Topic::SummarizationCompactDone`)
    /// - 压缩是异步长任务 (`session.compact` 请求受理后压缩还在跑), 命令应答必须
    ///   等它真的结束 —— 否则调用方以为压缩已完成就去取上下文, 拿到的还是旧的
    /// - 事件载荷带 sessionId, 与排队中的应答按会话 FIFO 配对
    void subscribeSummarizationDone(const std::shared_ptr<agentxx::events::EventBus>& bus);

    // ----- 广播按需代理 (仅 ex_ 线程访问) -----

    /// 一条连接要的远端广播: 已订阅的令牌与还在等声明的名字
    struct BroadcastWatchState {
        std::map<std::string, uint64_t, std::less<>> tokens;
        std::set<std::string, std::less<>>           pending;
    };

    /// 每连接的订阅记录（断线 / 端点停止时逐条退订）
    std::map<std::shared_ptr<AgentIOTransportBase>, BroadcastWatchState, std::owner_less<>>
        broadcastWatch_;

    /// 处理一条 `broadcast_watch`（仅 ex_ 线程）
    ///
    /// - `unwatch` 优先: 退订并删记录（不在记录里也不报错）；
    /// - `watch` 幂等: 已订阅 / 已在等声明的直接跳过；
    /// - 未声明的先记进 `pending`，由声明回调补上（名字可能在插件 start 之后才出现）；
    /// - `scope: system` 的广播不代理；每连接最多 256 条；
    /// - 已声明且有当前值时先发一条初值，再订阅。
    void handleBroadcastWatch(
        const WireBroadcastWatch&                    req,
        const std::shared_ptr<AgentIOTransportBase>& sender
    );

    /// 一个名字刚被首次声明: 给所有等它的连接补上订阅与初值（仅 ex_ 线程）
    void onBroadcastDeclared(std::string_view id);

    /// 退订某条连接的全部记录（断线 / 端点停止）
    void dropBroadcastWatch(const std::shared_ptr<AgentIOTransportBase>& transport);

    /// 把一条广播值发给指定连接（仅 ex_ 线程; 值为 `plugin_data` 消息）
    void sendBroadcastValue(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const std::string&                          id,
        std::string_view                            payload
    );

    /// 查询 agent 侧权限中间件 (未加载时返回 nullptr)
    agentxx::middleware::PermissionMiddlewareHandle* permissionMiddleware() const;

    /// 当前是否已"完全授权所有权限" (无权限中间件时按 false)
    bool fullAuthorized() const;

    /// 设置"完全授权所有权限"状态 (无权限中间件时忽略并返回 false; 状态变化由
    /// 中间件发布事件, 再经 [subscribePermissionEvents] 广播回各客户端)
    /// - `return` 是否已应用到权限中间件
    bool setFullAuthorized(bool authorized);

    asio::any_io_executor    ex_;
    std::weak_ptr<BaseAgent> agent_;
    Config                   config_;

    // 多客户端列表 (1:N 支持, 仅 ex_ 线程访问: attach/detach/broadcast)
    std::vector<std::shared_ptr<AgentIOTransportBase>> clients_;

    // 控制面端点 (角色为 Control 的那些; 仅 ex_ 线程访问)
    // - 广播照常发给它们 (事件流要看到增量), 但 [hasAliveClient] 不计它们
    std::set<std::shared_ptr<AgentIOTransportBase>, std::owner_less<>> controlClients_;

    // delta 环形缓冲 (仅 ex_ 线程访问: sendToPeer 写, handleHello 读)
    std::deque<WireDelta> deltaBuffer_;

    // ----- 会话切换中的请求暂存 (仅 ex_ 线程访问) -----
    /// 切换会话请求序号: 切换要等目标会话历史加载完才提交绑定, 期间可能又来一次
    /// 切换请求 —— 只让序号最新的一次提交, 避免先发出的旧请求后到把会话切回旧目标
    uint64_t switchSeq_ = 0;
    /// 正在切换过去的会话 id (空 = 没有进行中的切换; 见
    /// [SessionServerAgentIO::stashWhileSwitching])
    std::string switchTargetId_;
    /// 切换期间暂存的消息 (按到达顺序, 切换提交后原样重新分发)
    std::vector<std::pair<WireMessage, std::shared_ptr<AgentIOTransportBase>>>
        stashedWhileSwitching_;

    /// 各客户端在 hello 里声明的展示历史尾窗条数 (见 [WireHello::historyTail])
    /// - 按 transport 记录: 每个 client-io 的偏好独立, 不能互相影响
    /// - 不在表里 = 未声明 (用 config_.initialSyncTailCount)
    std::map<std::shared_ptr<AgentIOTransportBase>, int32_t, std::owner_less<>> clientHistoryTail_;

    /// 某客户端本次同步应使用的尾窗条数 (0 = 完整同步; transport 为空时用配置默认值)
    size_t effectiveSyncTailCount(const std::shared_ptr<AgentIOTransportBase>& transport = nullptr)
        const noexcept;

    // 服务端消息队列 (仅 ex_ 线程访问)
    std::deque<MessageQueueItem> messageQueue_;    uint64_t                     nextQueueItemId_ = 1;
    /// 队列状态 (取代 queuePaused_/pendingInsert_ 两个 bool)
    SessionQueueState queueState_ = SessionQueueState::Idle;
    /// 轮次进行中收到"打断并运行下一条"时置位: 本轮结束后不暂停队列, 直接继续
    bool pendingInsert_ = false;

    /// `collect` 静默合并窗口暂存 (仅 ex_ 线程)
    struct CollectEntry {
        uint64_t                              requestId = 0;
        std::string                           text;
        std::string                           model;
        std::vector<MediaAttachment>          attachments;
        std::shared_ptr<AgentIOTransportBase> sender;
    };

    std::vector<CollectEntry>           collectPending_;
    std::shared_ptr<asio::steady_timer> collectTimer_;
    uint64_t                            nextCollectId_ = 1;
    /// 收件箱条目自增序号 (与队列条目 id 无关, 仅用于恢复时的稳定 id)
    uint64_t nextInboxId_ = 1;
    /// 本端点实例受理过的收件箱条目 id (启动恢复时用于跳过"本进程刚受理、还没轮到
    /// 执行"的条目: 它们不是上次进程的遗留, 不该被当成待确认项)
    std::set<std::string, std::less<>> locallyAdmittedInputs_;

    // 唤醒 channel (驱动循环等待新输入/事件)
    std::shared_ptr<WakeChannel> wakeChannel_;

    // pending interrupt (仅 ex_ 线程访问: handleInterrupt 写, resolveInterrupt 读)
    std::map<int64_t, PendingInterrupt> pending_;
    int64_t                             nextReqId_ = 1;

    // grace 定时器 (仅 ex_ 线程访问: startGraceTimer/cancelGraceTimer)
    std::shared_ptr<asio::steady_timer> graceTimer_;

    // 后台任务段刷新定时器 (仅 ex_ 线程访问; 见 [onAsyncWorksChanged])
    std::shared_ptr<asio::steady_timer> asyncWorksStatsTimer_;
    /// 已排定一次刷新 (窗口内的多次变化合并成一次)
    bool asyncWorksStatsPending_ = false;

    // ----- 插件事件转发状态 (仅 ex_ 线程访问) -----

    /// 是否已注册插件事件订阅 (防止 run() 重复注册覆盖回调)
    bool pluginSubscribed_ = false;
    /// 事件总线前缀订阅 id (0 = 未订阅)
    /// - `plugin.`: agent 侧插件发布的事件
    /// - `agentxx.agent.host.`: 主程序约定事件 (client_attached / server_plugins)
    size_t pluginSubId_ = 0;
    size_t hostSubId_   = 0;
    /// 权限状态变更事件订阅 id (0 = 未订阅)
    size_t fullAuthSubId_ = 0;
    /// 压缩完成事件订阅 id (0 = 未订阅)
    size_t compactDoneSubId_ = 0;

    /// 等压缩完成的应答请求 (按会话 FIFO)
    /// - 同一会话可能连续提交多次压缩, 完成事件按次发布, 因此按顺序逐个应答
    struct PendingCompactAck {
        uint64_t                              reqId = 0;
        std::shared_ptr<AgentIOTransportBase> sender;
    };
    std::map<std::string, std::deque<PendingCompactAck>> pendingCompactAcks_;
    /// 上行 WirePluginDataUp 对端缺失警告冷却表 (仅 ex_ 线程访问):
    /// client 插件上行数据但 agent 侧未加载同名插件时, 每插件名最多每
    /// kUplinkWarnCooldown 一次 XX_LOGW, 防御高频上行刷屏
    std::map<std::string, std::chrono::steady_clock::time_point> uplinkWarnAt_;
    // 注: 同一 controller 可被多个 client 连接/重连 (1:N), 因此不在此存储
    // 各 client 的接口集上报 —— 收到 client_interfaces 约定事件时仅向 agent
    // 总线转发 (订阅方按事件到达知道各 client 快照), 不做单值缓存避免覆盖

    std::atomic<bool> running_{false};
    std::atomic<bool> turnActive_{false};
    std::atomic<bool> stopped_{false};

    using HostToolRespChannel
        = asio::experimental::concurrent_channel<void(ErrorCode, WireHostToolResult)>;

    struct PendingHostToolCall {
        std::shared_ptr<HostToolRespChannel> ch;
        std::string                          name;
    };

    std::map<int64_t, PendingHostToolCall> pendingHostToolCalls_;
    std::atomic<int64_t>                   nextHostToolCallId_{1};
    std::map<std::shared_ptr<AgentIOTransportBase>, std::vector<std::string>, std::owner_less<>>
        clientHostTools_;
};

} // namespace agent
} // namespace agentxx
