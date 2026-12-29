#pragma once

#include "agentxx/agent/conversation_types.h"
#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx {
namespace agent {

/// 会话消息队列 (排队等下一轮的消息、队列状态与编号; 仅 io 线程访问)
///
/// - 属于会话上下文 ([Session]), 程序内代码直接读写, 不依赖端点
/// - 队列状态取值见 [SessionQueueState]: 取消、上一轮失败或中断时驱动方把队列
///   置为 `Paused`, 暂停的队列不自动开下一轮, 等下一次主动输入解除
/// - 待注入输入 (next-step / inject) 不在这里, 存在 [Session] 的待注入列表里
class SessionQueue {
public:
    /// 分配下一个队列条目编号 (`q-N`)
    std::string allocateItemId() {
        return "q-" + std::to_string(nextQueueItemId_++);
    }

    /// 分配下一个待注入输入编号 (`i-N`)
    std::string allocatePendingInputId() {
        return "i-" + std::to_string(nextInboxId_++);
    }

    /// 追加一条排队项; 条目没有 id 时分配一个
    void push(MessageQueueItem item) {
        if (item.id.empty()) {
            item.id = allocateItemId();
        }
        items_.push_back(std::move(item));
    }

    /// 取走队首条目 (调用方先判非空)
    MessageQueueItem popFront() {
        MessageQueueItem item = std::move(items_.front());
        items_.pop_front();
        return item;
    }

    /// 按 id 删除一条排队项; 找到时返回 true
    bool remove(std::string_view itemId) {
        auto it = std::find_if(
            items_.begin(),
            items_.end(),
            [&](const MessageQueueItem& item) {
                return item.id == itemId;
            }
        );
        if (it == items_.end()) {
            return false;
        }
        items_.erase(it);
        return true;
    }

    /// 清空队列条目 (队列状态保留)
    void clear() noexcept {
        items_.clear();
    }

    /// 把另一份队列的内容并进本队列
    /// - 用于会话加载前运行时先收下的条目: 会话加载后并入会话自己的队列
    void mergeFrom(SessionQueue& other) {
        for (auto& item : other.items_) {
            items_.push_back(std::move(item));
        }
        other.items_.clear();
        nextQueueItemId_ = std::max(nextQueueItemId_, other.nextQueueItemId_);
        nextInboxId_     = std::max(nextInboxId_, other.nextInboxId_);
        if (other.state_ != SessionQueueState::Idle) {
            state_ = other.state_;
        }
        if (other.pendingInsert_) {
            pendingInsert_ = true;
        }
    }

    bool empty() const noexcept {
        return items_.empty();
    }

    size_t size() const noexcept {
        return items_.size();
    }

    const std::deque<MessageQueueItem>& items() const noexcept {
        return items_;
    }

    MessageQueueItem& back() {
        return items_.back();
    }

    /// 队列快照副本 (推 wire 队列消息 / 填同步载荷用)
    std::vector<MessageQueueItem> snapshot() const {
        return std::vector<MessageQueueItem>(items_.begin(), items_.end());
    }

    /// 队列里各条目的 id
    std::vector<std::string> itemIds() const {
        std::vector<std::string> ids;
        ids.reserve(items_.size());
        for (const auto& item : items_) {
            ids.push_back(item.id);
        }
        return ids;
    }

    /// 是否有条目要求"轮末结果进上下文" (有则不因失败置暂停)
    bool hasResumeRequested() const noexcept {
        return std::any_of(
            items_.begin(),
            items_.end(),
            [](const MessageQueueItem& item) {
                return item.resumeRequested;
            }
        );
    }

    SessionQueueState state() const noexcept {
        return state_;
    }

    /// 状态迁移 (相同状态忽略); 返回是否真的变化
    bool setState(SessionQueueState state) noexcept {
        if (state_ == state) {
            return false;
        }
        state_ = state;
        return true;
    }

    bool isHalted() const noexcept {
        return state_ == SessionQueueState::Paused;
    }

    /// 运行循环: 轮次被中断后"先跑队列再跑新输入"的待处理标记 (读取并清掉)
    bool takePendingInsert() noexcept {
        const bool pending = pendingInsert_;
        pendingInsert_     = false;
        return pending;
    }

    void requestPendingInsert() noexcept {
        pendingInsert_ = true;
    }

private:
    std::deque<MessageQueueItem> items_;
    uint64_t                     nextQueueItemId_ = 1;
    uint64_t                     nextInboxId_      = 1;
    SessionQueueState            state_            = SessionQueueState::Idle;
    bool                         pendingInsert_    = false;
};

} // namespace agent
} // namespace agentxx
