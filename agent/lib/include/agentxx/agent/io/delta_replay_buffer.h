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
    /// - 单条载荷超过上限时只记日志跳过 (该条仍然照常发给在线连接)
    /// - 只接收 seq 严格大于缓冲尾的 delta: 重放路径重新发布的旧 seq 不重复入缓冲
    /// - `sessionId` 仅用于日志
    void push(const WireDelta& delta, std::string_view sessionId);

    /// 取 `seq` 之后的所有 delta
    /// - 缓冲为空 / `seq` 过旧 (其后缀已不在缓冲内) / `seq` 倒退 (大于缓冲尾) 时返回空
    /// - 序号倒退说明服务端进程重启或会话重建过 (seq 从 0 重新计数), 会记一条日志
    std::optional<std::vector<WireDelta>> since(uint64_t seq, std::string_view sessionId) const;

    void clear() {
        buffer_.clear();
    }

    size_t size() const noexcept {
        return buffer_.size();
    }

    size_t capacity() const noexcept {
        return capacity_;
    }

    /// 调整容量 (超出的最旧条目立即丢弃)
    void setCapacity(size_t capacity) noexcept;

private:
    std::deque<WireDelta> buffer_;
    size_t                capacity_ = 4096;
};

} // namespace agent
} // namespace agentxx
