#pragma once

#include "agentxx/agent/io/wire_messages.h"
#include "asio/awaitable.hpp"
#include "utilxx_base/asio_error.h"
#include <cstdint>
#include <optional>
#include <string_view>

namespace agentxx {
namespace agent {

// ---------------------------------------------------------------------------
// AgentIOTransportBase: 两个 AgentIOBase 端点之间的协议传输层
//
// 设计原则:
// - 对调用方隐藏传输细节 (编解码/重连/心跳/序列化)
// - Channel 实现: 进程内线程间, 直接传递 WireMessage 对象, 无序列化开销
// - WS 实现: 内部处理 JSON 编解码、hello 握手、心跳、断线重连
// - 语义: 至多一个 outstanding recv + 一个 outstanding send
// ---------------------------------------------------------------------------

/// 传输发送结果: 发送队列有界, 满或已关闭时把结果明确交给调用方
/// - 消息未发送时调用方 (及上层端点) 可以据此计数/报错或断开连接
enum class TransportSendStatus : uint8_t {
    Sent = 0,  ///< 已受理 (入队 / 写出)
    QueueFull, ///< 发送队列已满, 消息未发送
    Closed,    ///< 传输已关闭 / 已停止, 消息未发送
};

class AgentIOTransportBase {
public:

    virtual ~AgentIOTransportBase() = default;

    /// 发送结构化消息到对端
    /// - Channel: 直接 move 到 channel (零拷贝)
    /// - WS: 内部序列化为 JSON 帧发送
    /// - 返回未发送的原因 (见 [TransportSendStatus]); 调用方可自行决定上报/降级
    virtual TransportSendStatus send(WireMessage msg) = 0;

    /// 接收对端发来的下一条消息 (协程阻塞直到有消息)
    /// - 返回 nullopt 表示传输已关闭/对端断开 (不可恢复)
    /// - WS 实现内部处理重连; 重连成功时调用方不需要关心, 重连失败才返回 nullopt
    virtual asio::awaitable<std::optional<WireMessage>> recv() = 0;

    /// 建立连接 (WS: TCP+握手+hello; Channel: 构造时已连通, 此为 no-op)
    /// - 返回 false 表示连接/鉴权失败
    virtual asio::awaitable<bool> connect(const WireHello& hello) {
        (void)hello;
        co_return true;
    }

    /// 关闭传输 (线程安全; 使挂起的 recv 返回 nullopt)
    virtual void close() = 0;

    /// 传输是否仍然存活
    virtual bool alive() const noexcept = 0;

    /// 输入是否已结束 (recv 不会再给新消息, 但 send 仍能写出)
    /// - 默认 false: recv 返回 nullopt 就是传输关闭/对端断开 (不可恢复)
    /// - JSONL 这类"对端只关写入端"的传输覆写: 输入结束后连接继续保留,
    ///   会话推送照常写出 (等 close 或 alive 变 false 再收掉)
    virtual bool inputEnded() const noexcept {
        return false;
    }

    /// 连接阶段
    /// - 进程内 Channel 传输建立即可用, 默认返回 [WireConnectionStage::Ready]
    /// - WS 传输覆写为真实阶段 (握手/重连/关闭)
    virtual WireConnectionStage stage() const noexcept {
        return WireConnectionStage::Ready;
    }

    /// 更新连接阶段 (默认忽略: 进程内传输没有阶段变化)
    /// - 由端点在对端握手完成、版本被拒、关闭时调用; WS 实现记录并打日志
    /// - 线程安全: 可从任意线程调用
    virtual void setStage(WireConnectionStage /*stage*/, std::string_view /*reason*/) {}

    /// 已收到的最大 delta 序号 (0 = 尚未收到)
    /// - 客户端端点重连后据此填 `session_focus.lastSeq`, 服务端只重放其后的增量
    /// - 默认 0: 进程内/JSONL 传输不会重连
    virtual uint64_t lastDeltaSeq() const noexcept {
        return 0;
    }

    /// 已持有的展示历史序号 (0 = 尚未收到快照)
    /// - 客户端端点重连后据此填 `session_focus.afterViewSeq`, 只补拉该序号之后的消息
    virtual uint64_t lastViewSeq() const noexcept {
        return 0;
    }
};

} // namespace agent
} // namespace agentxx
