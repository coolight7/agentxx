/// 控制面接入会话的客户端端点
///
/// 约束: 一个会话同一时刻只能有一个驱动循环 (见 docs/zh-cn/design/events.md 的
/// `SessionInputSink` 一节)。控制面不能自己再起一轮, 否则会和界面端点同时改同一个
/// 会话。做法是把控制面当成一个客户端端点接进已有的控制器
/// ([SessionServerAgentIO]), 所有命令都走已有的 Wire 消息。
///
/// 与界面端点的区别:
/// - 角色是 `Control`: 不参与"还有没有存活的客户端"的判断, 因为它的接入与离开
///   不应当改变断线宽限期、后台任务统计推送等界面行为
/// - 增量不合批: 事件流按原样转发, 由订阅方自己决定怎么合并
/// - 多一份请求等待表: 每条命令带自己的 reqId, 应答由这里配给发起的调用
#pragma once

#include "utilxx_base/asio_error.h"
#include "agentxx/agent/io/embedded_client_agent_io.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "utilxx_base/json.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace agentxx {
namespace control {

/// 从线消息里取请求/应答的相关序号 (0 = 这条消息不带序号)
uint64_t wireMessageReqId(const agent::WireMessage& msg);

class ControlClientAgentIO final : public agent::EmbeddedClientAgentIO,
                                   public std::enable_shared_from_this<ControlClientAgentIO> {
public:

    /// 事件回调 (在 client io 线程执行; 只看非应答消息)
    using EventHandler = std::function<void(const agent::WireMessage&)>;

    explicit ControlClientAgentIO(asio::any_io_executor ex);

    ~ControlClientAgentIO() override;

    /// 订阅事件 (delta / turn_result / interrupt / 上下文统计 ...); 传空取消订阅
    void setEventHandler(EventHandler handler);

    /// 是否有事件订阅者 (没有时不推送中断事件, 直接按超时拒绝)
    bool hasEventHandler() const;

    /// 发起一次请求并等应答
    /// - `reqId` 必须非 0 (调用方分配, 用 [nextRequestId])
    /// - `timeoutMs` <= 0 表示不限
    /// - 超时或端点关闭时返回 nullopt
    asio::awaitable<std::optional<agent::WireMessage>>
        request(agent::WireMessage msg, uint64_t reqId, int64_t timeoutMs);

    /// 分配一个请求序号 (单调递增, 进程内不重复)
    uint64_t nextRequestId();

    /// 最近一次上下文统计 (没有收到过时为 nullopt)
    std::optional<agent::WireContextStats> lastContextStats() const;

    /// 最近一次收到的排队同步 (`input.queue.list` 靠它回快照; 没收到过为空)
    std::optional<agent::WireMessageQueueUpdate> lastQueueUpdate() const;

    /// 等一次上下文统计 (超时返回 nullopt)
    asio::awaitable<std::optional<agent::WireContextStats>> waitContextStats(int64_t timeoutMs);

    /// 提交中断应答 (权限询问的回答); 没有这条挂起的中断时返回 false
    bool respondInterrupt(int64_t id, utilxx_base::Json values);

    /// 当前挂起等待应答的中断 id (没有时为 0)
    int64_t currentPendingInterrupt() const;

    /// 最近一次轮次结果 (没有时为 nullopt)
    std::optional<agent::WireTurnResult> lastTurnResult() const;

    /// 关闭本端点 (由控制面收尾时调用): 失败挂起请求与中断, 冲刷合批
    /// - 与 [AgentIOBase::onRuntimeStopping] 同义, 但那个是 protected, 外部调不到
    void shutdown();

protected:

    void onPeerMessage(agent::WireMessage msg) override;

    void onTurnResult(const agent::WireTurnResult& result) override;

    void onContextStats(const agent::WireContextStats& stats) override;

    /// 控制面端点不做文本合批: 原样交给事件订阅者
    void emitDeltaText(std::string_view /*msgId*/, std::string_view /*kind*/, std::string_view /*text*/)
        override {}

    void emitDeltaEvent(const agent::WireDelta& delta) override;

    void onRuntimeStopping() override;

private:

    using RespChannel
        = asio::experimental::concurrent_channel<void(utilxx_base::AsioErrorCode, std::optional<agent::WireMessage>)>;

    /// 完成一条等待中的请求
    void completeRequest(uint64_t reqId, std::optional<agent::WireMessage> reply);

    /// 交给事件订阅者 (只由子类的消息分发回调调用: 每条消息只能发一次)
    void dispatchEvent(const agent::WireMessage& msg);

    /// 最近一次收到的排队同步 (受 queueMutex_ 保护)
    std::optional<agent::WireMessageQueueUpdate> lastQueueUpdate_;
    mutable std::mutex                          queueMutex_;

    EventHandler                                                    eventHandler_;
    std::map<uint64_t, std::shared_ptr<RespChannel>>                pending_;
    uint64_t                                                        nextReqId_ = 1;
    std::optional<agent::WireContextStats>                          lastStats_;
    std::optional<agent::WireTurnResult>                            lastTurnResult_;
    /// 当前挂起的中断 id (0 = 没有; 任意线程可读)
    std::atomic<int64_t> pendingInterruptId_{0};
    std::shared_ptr<asio::experimental::concurrent_channel<void(utilxx_base::AsioErrorCode, int)>>
        statsSignal_;
};

} // namespace control
} // namespace agentxx
