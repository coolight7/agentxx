#pragma once

#include "agentxx/agent/io/wire_messages.h"
#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::graph {
class CancelToken;
}

namespace agentxx {
namespace agent {

class AgentIOTransportBase;

/// 会话的中断询问与压缩应答 (仅端点 io 线程)
///
/// 收拢两类"等客户端 / 总线回话"的挂起请求:
/// - 中断询问: 每个询问一个应答 channel; 客户端回 interrupt_response、本轮取消、
///   超时或运行时停止时结束
/// - 压缩应答: 提交 compact_context 后按 FIFO 等 SummarizationCompactDone 再回
class InterruptBroker {
public:
    /// 一条待应答的压缩请求
    struct PendingCompactAck {
        uint64_t                              reqId = 0;
        std::shared_ptr<AgentIOTransportBase> sender;
    };

    /// 外部运行环境 (由 SessionRuntime 提供; 回调在 io 线程上调用)
    struct Port {
        asio::any_io_executor ex;
        std::string           agentId;
        std::string           sessionId;
        /// 中断询问等客户端响应的超时; <=0 表示一直等
        std::chrono::milliseconds timeout{0};
        /// 发布会话级消息 (中断询问 / 过期通知)
        std::function<void(WireMessage)> publish;
        /// 当前是否还有存活的界面连接
        std::function<bool()> hasAliveUiClient;
        /// 本轮取消令牌 (为空表示没有可等待的令牌)
        std::function<std::shared_ptr<neograph::graph::CancelToken>()> cancelToken;
    };

    explicit InterruptBroker(Port port);
    ~InterruptBroker();

    InterruptBroker(const InterruptBroker&)            = delete;
    InterruptBroker& operator=(const InterruptBroker&) = delete;

    // -------------------------------------------------------------------
    // 中断询问
    // -------------------------------------------------------------------

    /// 发起一次中断询问并等待结果
    /// - 没有界面连接且未设超时时照样挂起 (等客户端重新接入或运行时停止), 记一条警告
    /// - 本轮取消返回 `{"__Canceled__": true}`
    /// - 超时或异常结束返回空数组, 并通知有连接的客户端该询问已过期
    asio::awaitable<utilxx_base::Json> ask(
        std::string_view interruptNode,
        std::string_view interruptValue,
        std::string_view interruptArgJson
    );

    /// 客户端回了 interrupt_response: 结束该询问并通知其它关注者
    /// - `return` false = 没有这个 id (已回答或不存在)
    bool resolve(int64_t id, utilxx_base::Json result);

    /// 结束全部未解决的询问 (运行时停止 / 宽限期满): 等的一方拿到空数组
    void failAllPending();

    /// 当前未解决的询问 (关注会话时补发给新接入的连接; 按 id 升序)
    std::vector<WireInterruptRequest> pendingRequests() const;

    // -------------------------------------------------------------------
    // 压缩应答 (按提交顺序 FIFO)
    // -------------------------------------------------------------------

    void addCompactAck(uint64_t reqId, const std::shared_ptr<AgentIOTransportBase>& sender);

    /// 取走最早一条 (压缩完成事件到达时用)
    std::optional<PendingCompactAck> popCompactAck();

    /// 按 reqId 取走一条 (压缩提交失败时移除对应条目)
    std::optional<PendingCompactAck> takeCompactAck(uint64_t reqId);

    /// 取走全部 (运行时停止时统一回失败)
    std::deque<PendingCompactAck> takeAllCompactAcks();

    size_t pendingCompactCount() const noexcept {
        return pendingCompactAcks_.size();
    }

private:
    using ErrorCode   = utilxx_base::AsioErrorCode;
    using RespChannel = asio::experimental::concurrent_channel<void(ErrorCode, utilxx_base::Json)>;

    struct PendingInterrupt {
        std::shared_ptr<RespChannel> ch;
        std::string                  node;
        std::string                  value;
        std::string                  argJson;
    };

    /// 通知关注者某条中断询问已结束
    void publishExpired(int64_t id);

    Port                                port_;
    std::map<int64_t, PendingInterrupt> pending_;
    int64_t                             nextReqId_ = 1;
    std::deque<PendingCompactAck>       pendingCompactAcks_;
};

} // namespace agent
} // namespace agentxx
