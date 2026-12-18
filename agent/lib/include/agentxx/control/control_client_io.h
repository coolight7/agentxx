/// 控制面接入 host 端点的客户端端点
///
/// 约束: 一个会话同一时刻只能有一个驱动循环 (见 docs/zh-cn/design/events.md 的
/// `SessionInputSink` 一节)。控制面不能自己再起一轮, 否则会和界面端点同时改同一个
/// 会话。做法是把控制面当成一个客户端端点接进 host 端点 ([HostEndpoint]), 所有命令
/// 都走已有的 Wire 消息。
///
/// 与界面端点的区别:
/// - 角色是 `Control`: 不参与"还有没有存活的客户端"的判断, 因为它的接入与离开
///   不应当改变断线宽限期、后台任务统计推送等界面行为
/// - 增量不合批: 事件流按原样转发, 由订阅方自己决定怎么合并
/// - 一条连接服务全部根与全部会话: 状态按 (agentId, sessionId) 分开存
/// - 多一份请求等待表: 每条命令带自己的 reqId, 应答 ([WireReply]) 由这里配给发起的调用
#pragma once

#include "utilxx_base/asio_error.h"
#include "agentxx/agent/io/embedded_client_agent_io.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "utilxx_base/json.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace agentxx {
namespace control {

/// 控制面端点: 进程内一条连接到 host 端点
class ControlClientAgentIO final : public agent::EmbeddedClientAgentIO,
                                   public std::enable_shared_from_this<ControlClientAgentIO> {
public:

    /// 事件回调 (在 host io 线程执行; 只看推送消息, 应答不进这里)
    using EventHandler = std::function<void(const agent::WireMessage&)>;

    explicit ControlClientAgentIO(asio::any_io_executor ex);

    ~ControlClientAgentIO() override;

    /// 订阅事件 (delta / turn_result / interrupt / 上下文统计 ...); 传空取消订阅
    void setEventHandler(EventHandler handler);

    /// 是否有事件订阅者
    bool hasEventHandler() const;

    /// 发起一次请求并等它的应答
    /// - `reqId` 必须非 0 (调用方分配, 用 [nextRequestId])
    /// - `timeoutMs` <= 0 表示不限
    /// - 超时或端点关闭时返回 nullopt
    asio::awaitable<std::optional<agent::WireReply>>
        request(agent::WireMessage msg, uint64_t reqId, int64_t timeoutMs);

    /// 分配一个请求序号 (单调递增, 进程内不重复)
    uint64_t nextRequestId();

    /// 连接握手: 发 hello 并等 hello_ack
    /// - 已经握手过时直接回上一次的结果
    asio::awaitable<std::optional<agent::WireHelloAck>>
        handshake(const agent::WireHello& hello, int64_t timeoutMs);

    /// 最近一次 hello_ack (未握手为空)
    std::optional<agent::WireHelloAck> helloAck() const;

    /// 可寻址的根清单 (来自 hello_ack 与 agent_list 推送)
    const std::vector<agent::WireAgentInfo>& agents() const {
        return agents_;
    }

    // ----- 关注集合 -----

    /// 把一个会话加入关注集合 (已在集合里时也重发一次: 服务端会重推状态)
    /// - 成功时回 focus 应答的数据 (`workDir` / `title`)
    asio::awaitable<std::optional<agent::WireDataFocus>> focusSession(
        const std::string& agentId,
        const std::string& sessionId,
        int64_t            timeoutMs
    );

    /// 把一个会话移出关注集合
    asio::awaitable<bool>
        unfocusSession(const std::string& agentId, const std::string& sessionId, int64_t timeoutMs);

    bool isFocused(const std::string& agentId, const std::string& sessionId) const;

    /// 已关注的会话 (按 agentId + sessionId 排序)
    std::vector<std::pair<std::string, std::string>> focusedSessions() const;

    // ----- 会话级最近状态 -----

    std::optional<agent::WireContextStats>
        lastContextStats(const std::string& agentId, const std::string& sessionId) const;

    std::optional<agent::WireMessageQueueUpdate>
        lastQueueUpdate(const std::string& agentId, const std::string& sessionId) const;

    std::optional<agent::WireTurnResult>
        lastTurnResult(const std::string& agentId, const std::string& sessionId) const;

    std::optional<agent::WireAsyncWorks>
        lastAsyncWorks(const std::string& agentId, const std::string& sessionId) const;

    /// 等一次上下文统计 (超时返回 nullopt)
    asio::awaitable<std::optional<agent::WireContextStats>> waitContextStats(
        const std::string& agentId,
        const std::string& sessionId,
        int64_t            timeoutMs
    );

    // ----- agent 级最近状态 -----

    /// 模型清单 (来自 model_list 推送)
    std::vector<std::string> modelsOf(const std::string& agentId) const;

    /// 会话当前模型 (来自 model_info 推送)
    std::string currentModelOf(const std::string& agentId, const std::string& sessionId) const;

    /// 权限状态 (来自 permission_state 推送; 没收到过为空 = 该根没有权限中间件)
    std::optional<bool> fullAuthOf(const std::string& agentId) const;

    /// 等一次权限状态推送 (超时返回 nullopt)
    asio::awaitable<std::optional<bool>> waitFullAuth(const std::string& agentId, int64_t timeoutMs);

    // ----- 中断 -----

    /// 当前挂起等待应答的中断 id (没有时为 0)
    int64_t pendingInterrupt(const std::string& agentId, const std::string& sessionId) const;

    /// 指定 id 是否仍挂起等待应答
    bool hasPendingInterrupt(
        const std::string& agentId,
        const std::string& sessionId,
        int64_t            id
    ) const;

    /// 提交中断应答 (权限询问的回答); 没有这条挂起的中断时返回 false
    bool respondInterrupt(
        const std::string& agentId,
        const std::string& sessionId,
        int64_t            id,
        utilxx_base::Json  values
    );

    /// 关闭本端点 (由控制面收尾时调用): 失败挂起请求与中断, 冲刷合批
    void shutdown();

protected:

    void onPeerMessage(agent::WireMessage msg) override;

    void onTurnResult(const agent::WireTurnResult& result) override;

    void onContextStats(const agent::WireContextStats& stats) override;

    /// 控制面端点不做文本合批: 原样交给事件订阅者
    void emitDeltaText(
        std::string_view /*msgId*/,
        std::string_view /*kind*/,
        std::string_view /*text*/
    ) override {}

    void emitDeltaEvent(const agent::WireDelta& delta) override;

    void onRuntimeStopping() override;

private:

    using ReplyChannel = asio::experimental::concurrent_channel<
        void(utilxx_base::AsioErrorCode, std::optional<agent::WireReply>)>;

    /// 会话级最近状态 (按 (agentId, sessionId) 分开)
    struct SessionState {
        std::optional<agent::WireContextStats>       lastStats;
        std::optional<agent::WireMessageQueueUpdate> lastQueueUpdate;
        std::optional<agent::WireTurnResult>         lastTurnResult;
        std::optional<agent::WireAsyncWorks>         lastAsyncWorks;
        std::string                                  currentModel;
        /// 挂起等待应答的中断 id (0 = 没有)
        int64_t pendingInterruptId = 0;
    };

    /// 完成一条等待中的请求
    void completeRequest(uint64_t reqId, std::optional<agent::WireReply> reply);

    /// 交给事件订阅者 (每条消息只发一次)
    void dispatchEvent(const agent::WireMessage& msg);

    /// 取会话状态 (没有时建一个空项)
    SessionState& sessionState(const std::string& agentId, const std::string& sessionId);

    EventHandler                                 eventHandler_;
    std::map<uint64_t, std::shared_ptr<ReplyChannel>> pending_;
    uint64_t                                     nextReqId_ = 1;

    /// 握手结果 (收到 hello_ack 后填)
    std::optional<agent::WireHelloAck>           helloAck_;
    /// hello 是否已经发过 (重复调用 handshake 不再重发)
    bool                                         helloSent_ = false;
    /// 根清单 (hello_ack 与 agent_list 推送)
    std::vector<agent::WireAgentInfo>            agents_;

    /// 会话状态与关注集合
    std::map<std::pair<std::string, std::string>, SessionState> sessions_;
    std::set<std::pair<std::string, std::string>>               focused_;

    /// agent 级状态: 模型清单与权限状态
    std::map<std::string, std::vector<std::string>> models_;
    std::map<std::string, bool>                     fullAuth_;
};

} // namespace control
} // namespace agentxx
