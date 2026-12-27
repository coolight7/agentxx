#pragma once

#include "agentxx/agent/conversation_types.h"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

/// 会话增量重放缓冲 (仅端点 io 线程)
///
/// 保存最近若干个实时产出的 WireDelta (按 seq 单调递增), 断线重连的客户端
/// 回报 lastSeq 时取出其后的增量补发; 序号过旧或倒退时返回空, 由调用方回退
/// 增量补拉或完整同步。
class DeltaReplayBuffer {
public:
    explicit DeltaReplayBuffer(size_t capacity = 4096);

    /// 新产出的 delta 入缓冲
    /// - 单条载荷超过上限时不入缓冲 (该条仍然照常发给在线连接), 并记下这个缺口序号;
    ///   之后按更早的序号重放会返回空, 由调用方回退完整同步
    /// - 只接收 seq 严格大于缓冲尾的 delta: 重放路径重新发布的旧 seq 不重复入缓冲
    /// - `sessionId` 仅用于日志
    void push(const WireDelta& delta, std::string_view sessionId);

    /// 取 `seq` 之后的所有 delta
    /// - 缓冲为空 / `seq` 过旧 (其后缀已不在缓冲内) / `seq` 倒退 (大于缓冲尾) /
    ///   起点早于某条未入缓冲的超大消息时返回空
    /// - 序号倒退说明服务端进程重启或会话重建过 (seq 从 0 重新计数), 会记一条日志
    std::optional<std::vector<WireDelta>> since(uint64_t seq, std::string_view sessionId) const;

    void clear() {
        buffer_.clear();
        skippedSeq_ = 0;
    }

    size_t size() const noexcept {
        return buffer_.size();
    }

    /// 缓冲里最新一条 delta 的序号（空缓冲或从未入缓冲时为 0）
    uint64_t newestSeq() const noexcept {
        return buffer_.empty() ? 0 : buffer_.back().seq;
    }

    /// 重放窗口的起点（订阅模块 `set_retained_from` 用的事实 =
    /// - 缓冲里还留着的最早序号；因超大消息留了缺口时取缺口之后
    /// - 缓冲为空且没有缺口时返回 0（没有可重放的窗口）
    uint64_t retainedFrom() const noexcept {
        uint64_t from = buffer_.empty() ? 0 : buffer_.front().seq;
        if (skippedSeq_ != 0 && (from == 0 || skippedSeq_ + 1 > from)) {
            from = skippedSeq_ + 1;
        }
        return from;
    }

    size_t capacity() const noexcept {
        return capacity_;
    }

    /// 调整容量 (超出的最旧条目立即丢弃)
    void setCapacity(size_t capacity) noexcept;

private:
    std::deque<WireDelta> buffer_;
    size_t                capacity_ = 4096;
    /// 因超过单条上限没有入缓冲的最大 seq (0 = 没有缺口)
    uint64_t              skippedSeq_ = 0;
};

} // namespace agent
} // namespace agentxx
