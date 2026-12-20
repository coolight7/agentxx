#pragma once

#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/io/wire_messages.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

class AgentIOTransportBase;

/// 会话收件箱对运行时的需要 (由 SessionRuntime 实现; 全部只在 io 线程调用)
class SessionInboxHost {
public:
    virtual ~SessionInboxHost() = default;

    /// 轮次是否正在进行
    virtual bool isTurnActive() const = 0;

    /// 唤醒驱动循环 (有新输入可跑)
    virtual void wakeDriver() = 0;

    /// 推送一次队列快照 (队列条目或状态变化后)
    virtual void notifyQueueChanged() = 0;

    /// 写一条已受理输入记录
    virtual void persistInputAdmitted(const MessageQueueItem& item, uint64_t reqId) = 0;

    /// 写一条输入丢弃记录
    virtual void persistInputDropped(std::string_view id) = 0;

    /// 回复一次输入受理结果
    virtual void replyUserInput(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        uint64_t                                     reqId,
        std::string_view                             delivery,
        std::string_view                             status,
        std::string_view                             reason,
        std::string                                  detail,
        std::string_view                             itemId
    ) = 0;
};

/// 会话运行时的输入收件箱 (仅 io 线程)
///
/// 管着进入"下一轮"的排队与合并:
/// - 消息队列 (next-turn): 条目 id (`q-N`)、队列状态、中断后"先跑队列再跑新输入"
///   的待处理标记
/// - collect 静默合并窗口: 窗口内的连续输入合并成一条 next-turn (窗口定时器由
///   运行时持有并触发 [flushCollectWindow])
/// - 待注入输入的 id 分配 (`i-N`)
///
/// 收件箱本身不碰连接与会话库: 唤醒、推送队列快照、写输入记录与回应答都转给
/// [SessionInboxHost]。
class SessionInbox {
public:
    /// collect 窗口里待合并的一条输入
    struct CollectEntry {
        std::shared_ptr<AgentIOTransportBase> sender; ///< 发起这条输入连接 (应答只回它)
        uint64_t                              reqId = 0;
        std::string                           text;
        std::string                           model;
        std::vector<MediaAttachment>          attachments;
    };

    SessionInbox(
        std::string               sessionId,
        std::chrono::milliseconds collectWindow,
        SessionInboxHost&         host
    );
    ~SessionInbox();

    SessionInbox(const SessionInbox&)            = delete;
    SessionInbox& operator=(const SessionInbox&) = delete;

    // -------------------------------------------------------------------
    // 消息队列
    // -------------------------------------------------------------------

    /// 追加一条排队输入并返回分配的条目 id (文本与附件都为空时返回空)
    /// - 会话空闲 (轮到它跑) 时唤醒驱动循环; 队列原本有积压时不重复唤醒
    /// - 空闲且原处于暂停态、`unpauseHalted` 为真时解除暂停
    /// - 队列非空或轮次在跑时推送一次队列快照
    std::string pushMessageQueueItem(
        std::string                  text,
        std::string                  model,
        std::vector<MediaAttachment> attachments,
        std::string                  delivery,
        bool                         recovered      = false,
        std::string                  source         = {},
        bool                         unpauseHalted  = false,
        bool                         resumeIfPaused = false
    );

    /// 追加一条重启恢复出的条目 (入队但不唤醒、不推送; 调用方随后置暂停态并推送)
    void appendRecovered(MessageQueueItem item);

    /// 取走队首条目 (调用方已判非空)
    MessageQueueItem popFront();

    /// 删除一条排队项; 找到时写丢弃记录并推送队列快照
    bool removeItem(std::string_view itemId);

    /// 清空队列与待合并的 collect 输入 (后者逐条回拒绝应答) 并推送队列快照
    void clearAll();

    bool empty() const noexcept {
        return items_.empty();
    }

    size_t size() const noexcept {
        return items_.size();
    }

    const std::deque<MessageQueueItem>& items() const noexcept {
        return items_;
    }

    /// 队列快照副本 (推 wire 队列消息 / 填同步载荷用)
    std::vector<MessageQueueItem> itemsSnapshot() const;

    /// 队列里各条目的 id
    std::vector<std::string> itemIds() const;

    /// 是否有条目要求"轮末结果进上下文" (有则不因失败置暂停)
    bool hasResumeRequested() const noexcept;

    // -------------------------------------------------------------------
    // 队列状态
    // -------------------------------------------------------------------

    SessionQueueState state() const noexcept {
        return state_;
    }

    /// 状态迁移 (相同状态忽略); 返回是否真的变化
    bool setState(SessionQueueState state, std::string_view reason);

    bool isHalted() const noexcept {
        return state_ == SessionQueueState::Paused;
    }

    /// 运行循环: 轮次被中断后"先跑队列再跑新输入"的待处理标记 (读取并清掉)
    bool takePendingInsert() noexcept;

    void requestPendingInsert() noexcept {
        pendingInsert_ = true;
    }

    /// 给待注入输入分配一个 id (`i-N`)
    std::string allocatePendingInputId();

    // -------------------------------------------------------------------
    // collect 静默合并窗口
    // -------------------------------------------------------------------

    bool collectEnabled() const noexcept {
        return collectWindow_.count() > 0;
    }

    std::chrono::milliseconds collectWindow() const noexcept {
        return collectWindow_;
    }

    /// 登记一条 collect 输入 (调用方随后启动窗口定时器)
    void addCollectEntry(CollectEntry entry);

    size_t collectPendingCount() const noexcept {
        return collectPending_.size();
    }

    /// 合并窗口到期: 窗口内输入合并成一条 next-turn 入队, 写受理记录并逐条回应答
    void flushCollectWindow();

    /// 运行时停止: 丢弃待合并输入 (窗口定时器由运行时取消)
    void clearCollectEntries() noexcept {
        collectPending_.clear();
    }

private:
    std::string               sessionId_;
    std::chrono::milliseconds collectWindow_;
    SessionInboxHost&         host_;

    std::deque<MessageQueueItem> items_;
    uint64_t                     nextQueueItemId_ = 1;
    SessionQueueState            state_            = SessionQueueState::Idle;
    bool                         pendingInsert_    = false;
    uint64_t                     nextInboxId_      = 1;
    std::vector<CollectEntry>    collectPending_;
};

/// 会话的待注入输入队列 (next-step / inject; 仅 io 线程)
///
/// 与消息队列 (SessionInbox) 的区别: 这里登记的输入不唤醒会话、不占队列, 等
/// 下一个安全的 modelcall 边界由节点取走 (见 base_agent.cpp 与
/// nodes/session_context.cpp)。由 Session 持有 (不随运行时停止而丢)。
class PendingInputQueue {
public:
    /// 登记一条输入 (delivery 为空时填 next-turn); 保持登记顺序
    void enqueue(SessionPendingInput input);

    /// 取走并清空指定投递模式的输入 (按登记顺序返回)
    std::vector<SessionPendingInput> take(std::string_view delivery);

    /// 条数; `sourcePrefix` 非空时只数来源匹配的 (事件投递背压统计用 `event:`)
    size_t count(std::string_view sourcePrefix = {}) const;

private:
    std::vector<SessionPendingInput> inputs_;
};

} // namespace agent
} // namespace agentxx
