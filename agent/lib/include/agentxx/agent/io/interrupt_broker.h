#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>

namespace agentxx {
namespace agent {

class AgentIOTransportBase;

/// 会话的压缩应答等待表 (仅端点 io 线程)
///
/// 提交 compact_context 后按 FIFO 等 SummarizationCompactDone 再回。
/// - 中断询问的等待与应答在容器级待处理中断表 ([PendingInterruptCenter]) 里,
///   不在本类
class InterruptBroker {
public:
    /// 一条待应答的压缩请求
    struct PendingCompactAck {
        uint64_t                              requestId = 0;
        std::shared_ptr<AgentIOTransportBase> sender;
    };

    InterruptBroker() = default;
    ~InterruptBroker() = default;

    InterruptBroker(const InterruptBroker&)            = delete;
    InterruptBroker& operator=(const InterruptBroker&) = delete;

    // -------------------------------------------------------------------
    // 压缩应答 (按提交顺序 FIFO)
    // -------------------------------------------------------------------

    void addCompactAck(uint64_t requestId, const std::shared_ptr<AgentIOTransportBase>& sender);

    /// 取走最早一条 (压缩完成事件到达时用)
    std::optional<PendingCompactAck> popCompactAck();

    /// 按 requestId 取走一条 (压缩提交失败时移除对应条目)
    std::optional<PendingCompactAck> takeCompactAck(uint64_t requestId);

    /// 取走全部 (运行时停止时统一回失败)
    std::deque<PendingCompactAck> takeAllCompactAcks();

    size_t pendingCompactCount() const noexcept {
        return pendingCompactAcks_.size();
    }

private:
    std::deque<PendingCompactAck> pendingCompactAcks_;
};

} // namespace agent
} // namespace agentxx
