#pragma once

#include "agentxx/agent/io/transport.h"
#include "asio/any_io_executor.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "asio/steady_timer.hpp"
#include "utilxx/ws_client.h"
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <string>

namespace agentxx {
namespace agent {

/// WS 传输: 跨进程/设备的 AgentIO 端点间通信
///
/// 对调用方隐藏所有网络细节:
/// - JSON 编解码: send(WireMessage) 内部序列化为 JSON 帧; recv() 内部反序列化
/// - 心跳: 定时发送 ping, 保持连接活性
/// - 重连 (客户端模式): 断线自动重连并重新握手 (会话续传由客户端端点在重连后
///   发 `session_focus` 带 `lastSeq` / `afterViewSeq`)
/// - 握手: connect() 完成 hello/helloAck 鉴权
///
/// 两种使用模式:
/// - 客户端: 提供 url, 内部管理连接生命周期 (wsConnect + 重连)
/// - 服务端: 由控制面的 `/agent` WS 路由接受连接后注入已建立的 WsClient
class WsAgentIOTransport : public AgentIOTransportBase,
                           public std::enable_shared_from_this<WsAgentIOTransport> {
public:

    struct Config {
        std::chrono::seconds      heartbeatInterval    = std::chrono::seconds{20};
        std::chrono::milliseconds reconnectBackoff     = std::chrono::seconds{2};
        int                       maxReconnectAttempts = 0; // 0 = 无限
        std::chrono::milliseconds authTimeout          = std::chrono::seconds{15};
        size_t                    writeQueueCap        = 4096;
    };

    /// 客户端模式: 内部管理连接 (wsConnect + 自动重连)
    WsAgentIOTransport(
        asio::any_io_executor  ex,
        std::string            url,
        std::string            token,
        Config                 config,
        utilxx::WsClientConfig wsConfig = {}
    );

    /// 服务端模式: 注入已建立的 WsClient (由控制面 `/agent` 路由 accept 后传入)
    WsAgentIOTransport(
        asio::any_io_executor             ex,
        std::unique_ptr<utilxx::WsClient> client,
        Config                            config
    );

    ~WsAgentIOTransport() override;

    WsAgentIOTransport(const WsAgentIOTransport&)            = delete;
    WsAgentIOTransport& operator=(const WsAgentIOTransport&) = delete;

    // ----- AgentIOTransportBase -----

    TransportSendStatus send(WireMessage msg) override;

    asio::awaitable<std::optional<WireMessage>> recv() override;

    asio::awaitable<bool> connect(const WireHello& hello) override;

    void close() override;

    bool alive() const noexcept override;

    /// 获取最近一次握手成功的 WireHelloAck
    std::optional<WireHelloAck> lastHelloAck() const noexcept {
        return lastHelloAck_;
    }

    /// 当前连接阶段; 见 [WireConnectionStage]
    WireConnectionStage stage() const noexcept override;

    /// 更新连接阶段 (握手完成/被拒/重连/关闭时调用; 阶段变化记 Info 日志)
    void setStage(WireConnectionStage stage, std::string_view reason) override;

    /// 已收到的最大 delta 序号 (重连后 session_focus.lastSeq 用)
    uint64_t lastDeltaSeq() const noexcept override {
        return lastDeltaSeq_.load(std::memory_order_acquire);
    }

    /// 已持有的展示历史序号 (重连后 session_focus.afterViewSeq 用)
    uint64_t lastViewSeq() const noexcept override {
        return lastViewSeq_.load(std::memory_order_acquire);
    }

    // ----- 序列化工具 (供 ServerWsIOTransport 复用) -----

    /// WireMessage -> JSON 文本帧
    static std::string serialize(const WireMessage& msg);

    /// JSON 文本帧 -> WireMessage (解析失败返回 nullopt)
    static std::optional<WireMessage> deserialize(std::string_view jsonText);

private:

    using ErrorCode  = utilxx_base::AsioErrorCode;
    using WriteQueue = asio::experimental::concurrent_channel<void(ErrorCode, std::string)>;
    using RecvQueue  = asio::experimental::concurrent_channel<void(ErrorCode, WireMessage)>;

    asio::awaitable<void> writeLoop();
    asio::awaitable<void> readLoop();
    asio::awaitable<void> heartbeatLoop();

    /// 客户端模式: 建立 WS 连接 (含重连循环)
    asio::awaitable<bool> establishConnection();

    void spawnLoops();
    void stopLoops();

    asio::any_io_executor ex_;
    Config                config_;

    // 客户端模式参数
    std::string            url_;
    std::string            token_;
    utilxx::WsClientConfig wsConfig_;
    bool                   clientMode_ = false;

    // 连接状态
    std::shared_ptr<utilxx::WsClient>   wsClient_;
    std::shared_ptr<WriteQueue>         writeQueue_;
    std::shared_ptr<RecvQueue>          recvQueue_;
    std::shared_ptr<asio::steady_timer> heartbeatTimer_;
    /// 重连退避定时器 (成员化以便 close() 时取消, 打断退避等待立即退出)
    std::shared_ptr<asio::steady_timer> reconnectTimer_;

    // 重连增量重放状态
    std::atomic<uint64_t> lastDeltaSeq_{0};
    /// 已持有的展示历史序号 (由 Sync 快照更新; 客户端端点重连后按它发 session_focus)
    std::atomic<uint64_t> lastViewSeq_{0};
    /// 首次 connect 时的协议版本与能力声明, 重连时复用
    /// (会话地址与同步参数在 `session_focus` 里, 由客户端端点在每次握手后重发)
    int                         helloProtocolVersion_ = 0;
    std::vector<std::string>    helloCapabilities_;
    std::optional<WireHelloAck> lastHelloAck_; // 最近一次握手成功的 HelloAck

    /// 握手期间 (connect 等待 HelloAck) 到达的非 HelloAck 消息 (仅 ex_ 线程访问)
    /// - 协议上服务端先发 HelloAck 再重放, 正常为空; 防御性保留先于 HelloAck
    ///   到达的消息 (如 Log/ContextStats), 由 recv() 优先处理, 避免被握手循环丢弃
    std::deque<agentxx::agent::WireMessage> helloPending_;

    std::atomic<bool> stopped_{false};
    std::atomic<bool> connected_{false};
    /// 发送队列满或已关闭时丢弃的消息条数 (限频记日志; 诊断用)
    std::atomic<uint64_t> sendDropCount_{0};
    /// 连接阶段: 端点可能从其它线程读取/设置, 用原子保存枚举底层类型
    std::atomic<uint8_t> stage_{static_cast<uint8_t>(WireConnectionStage::Unhandshaken)};
};

} // namespace agent
} // namespace agentxx
