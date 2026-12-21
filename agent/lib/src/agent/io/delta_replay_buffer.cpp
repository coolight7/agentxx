#include "agentxx/agent/io/delta_replay_buffer.h"

#include "utilxx_base/log.h"

namespace agentxx {
namespace agent {

namespace {

/// 单个消息级 op 进重放缓冲的字节上限 (超过则只发布, 不入缓冲)
constexpr size_t kDeltaBufferMaxMsgBytes = 64 * 1024;

/// 粗略估算一个 op 的载荷字节 (只用于判断要不要进重放缓冲)
bool deltaTooLargeForReplay(const WireDelta& delta) {
    size_t bytes = delta.text.size() + delta.msgId.size();
    if (delta.message) {
        bytes += delta.message->text.size();
        if (delta.message->tool) {
            bytes += delta.message->tool->toolResult.size();
        }
    }
    return bytes > kDeltaBufferMaxMsgBytes;
}

} // namespace

DeltaReplayBuffer::DeltaReplayBuffer(size_t capacity) : capacity_(capacity) {}

void DeltaReplayBuffer::setCapacity(size_t capacity) noexcept {
    capacity_ = capacity;
    while (buffer_.size() > capacity_) {
        buffer_.pop_front();
    }
}

void DeltaReplayBuffer::push(const WireDelta& delta, std::string_view sessionId) {
    if (deltaTooLargeForReplay(delta)) {
        // 记下缺口: 客户端只从更早的序号重放时, 缓冲里会缺这一条
        if (delta.seq > 0 && delta.seq > skippedSeq_) {
            skippedSeq_ = delta.seq;
        }
        XX_LOGD(
            "[session] skip replay buffer for large delta (kind={}, seq={}, session={})",
            static_cast<int>(delta.type),
            delta.seq,
            sessionId
        );
        return;
    }
    if (buffer_.empty() || delta.seq > buffer_.back().seq) {
        buffer_.push_back(delta);
        while (buffer_.size() > capacity_) {
            buffer_.pop_front();
        }
    }
}

std::optional<std::vector<WireDelta>>
    DeltaReplayBuffer::since(uint64_t seq, std::string_view sessionId) const {
    if (buffer_.empty()) {
        return std::nullopt;
    }
    // 有超大消息没进缓冲: 客户端起点在它之前时增量重放会缺这一条, 回退完整同步
    if (skippedSeq_ != 0 && seq < skippedSeq_) {
        XX_LOGI(
            "[session] replay crosses an oversized delta (client={}, skipped={}), fallback "
            "to full sync (session={})",
            seq,
            skippedSeq_,
            sessionId
        );
        return std::nullopt;
    }
    const uint64_t oldest = buffer_.front().seq;
    const uint64_t newest = buffer_.back().seq;
    if (seq + 1 < oldest) {
        return std::nullopt;
    }
    // 客户端序号超过服务端当前 seq: 服务端进程重启/会话重建后 seq 从 0 重新计数,
    // 按增量续传只能得到空列表, 故回退完整同步
    if (seq > newest) {
        XX_LOGI(
            "[session] delta seq regressed (client={}, server={}), fallback to full sync "
            "(session={})",
            seq,
            newest,
            sessionId
        );
        return std::nullopt;
    }
    std::vector<WireDelta> out;
    for (const auto& d : buffer_) {
        if (d.seq > seq) {
            out.push_back(d);
        }
    }
    return out;
}

} // namespace agent
} // namespace agentxx
