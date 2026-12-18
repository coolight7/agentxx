#pragma once

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/io/agent_io_transport.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "utilxx/http_server.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

namespace agentxx {
namespace agent {
namespace io {

/// Agent 服务
/// - 单 io_context/单线程多协程: 复用 host 的 io_context
/// - 单线程约定: 本类所有成员与方法仅在 host io 线程上使用 (assertIoThread 校验)
/// - 连接交给 host 端点 ([HostEndpoint]): 一条连接属于进程, 会话只是连接关注的对象
/// - 两种接入方式:
///   - WS 服务: start(ex) 启动 HttpServer, 每个 WS 连接 -> serveTransport
///   - 进程内: 直接 serveTransport(ChannelAgentIOTransport) 服务单个进程内连接
/// - 安全: WS 模式默认强制 token 鉴权 (可经 autoGenerateToken 关闭, 仅进程内用)
class AgentServer {
public:

    struct Config {
        inline static const std::string defaultBasePath = "/agent";

        utilxx::HttpServer::Config http;  // address
        ///  `/agent` 的长期凭据 (配置 `server.agentServer.password` / `--password`)
        /// - 本机来源 (回环或本机网卡地址) 不校验
        /// - 空且 `autoGenerateToken` 时自动生成一枚并写日志
        std::string password;
        /// 进程内可信连接可关闭鉴权 (password 留空即不校验)
        bool autoGenerateToken = true;
        ///  `/agent` 是否允许非本机连接 (配置 `server.agentServer.public`)
        /// - `false` (默认): 非本机连接直接拒绝, 与密码对不对无关
        /// - 控制面 (`/cli` / `/mcp` / `/active`) 不受它影响
        bool agentServerPublic = false;
        /// 中断/权限等待客户端响应的超时; <=0 表示不限制 (无限等待用户响应)
        std::chrono::milliseconds interruptTimeout{0};
        /// 全部客户端断开后是否停止运行 (默认关闭)
        bool                 stopWhenAllClientsDisconnected = false;
        std::chrono::seconds gracePeriod{30};
        size_t               deltaBufferCap = 4096;
        /// 历史分页尾窗: 首次关注会话时仅同步末尾 N 条 (0 = 全部)
        size_t initialSyncTailCount = 0;
    };

    AgentServer(std::shared_ptr<AgentHost> host, Config config);

    AgentServer(const AgentServer&)            = delete;
    AgentServer& operator=(const AgentServer&) = delete;

    ~AgentServer();

    /// WS 模式: 在指定 executor (应为 host 的 io_context) 上启动 accept loop
    /// - 须在 `co_await agent->init()` 及根挂载之后调用
    void start(asio::any_io_executor ex);

    void stop();

    uint16_t port() const;

    /// HTTP 服务实例 (控制面把自己的路由挂到同一个服务上, 不额外监听)
    utilxx::HttpServer* httpServer() const noexcept {
        return http_.get();
    }

    const std::string& password() const noexcept {
        return config_.password;
    }

    /// 在给定传输上服务一个连接 (WS handler 与进程内 ChannelAgentIOTransport 共用)
    /// - `peer` 为对端地址文本 (`1.2.3.4:5678`); 进程内通道为空 = 按本机处理
    /// - 须在 host 的 executor 线程上 co_await (assertIoThread 强制校验)
    asio::awaitable<void> serveTransport(
        std::shared_ptr<AgentIOTransportBase> transport,
        std::string                           peer = {}
    );

    /// 生成随机 hex token
    static std::string generateToken(size_t bytes = 24);

    /// 断言当前线程为已绑定的 host io 线程 (单线程无锁约定强制校验)
    void assertIoThread() const;
    bool isIoThread() const noexcept;
    void bindIoThread() const noexcept;
    void bindIoThreadIfUnset() const noexcept;

private:

    asio::awaitable<void> handleWs(utilxx::HttpServer::WsStream& ws);

    /// 把实际监听地址与端口写进本进程注册文件 (启动成功后调一次)
    void syncRuntimeEndpoint();

    std::shared_ptr<AgentHost>          host_;
    Config                              config_;
    std::unique_ptr<utilxx::HttpServer> http_;
    asio::any_io_executor               ex_;
    mutable std::atomic<std::thread::id> ioThreadId_{};
};

} // namespace io
} // namespace agent
} // namespace agentxx
