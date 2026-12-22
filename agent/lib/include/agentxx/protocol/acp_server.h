#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "utilxx_base/json.h"

#include "agentxx/agent/base_agent.h"
#include "agentxx/version.h"
#include "neograph/graph/cancel.h"
#include "utilxx/http_server.h"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"

namespace agentxx {
namespace protocol {

using json = utilxx_base::Json;

// ---------------------------------------------------------------------------
// ACP 协议处理器 (HTTP 与 stdio 传输共用)
//
// 实现 Agent Client Protocol 的 JSON-RPC 2.0 子集:
//   - initialize        – 握手, 返回 capabilities 与 agent 信息
//   - session/new       – 创建会话
//   - session/prompt    – 提交提示 (异步, 结果经 notification 返回)
//   - session/cancel    – 取消进行中的 prompt
// ---------------------------------------------------------------------------

class AcpProtocolHandler {
public:

    struct Config {
        std::string serverName         = "agentxx-acp";
        std::string serverVersion      = std::string{agentxx::kVersion};
        int         maxInflightPrompts = 32;
    };

    using NotificationSink = std::function<void(const json&)>;

    AcpProtocolHandler(
        std::shared_ptr<agentxx::agent::BaseAgent> agent,
        json                                       agentInfo,
        Config                                     config
    );

    AcpProtocolHandler(const AcpProtocolHandler&)            = delete;
    AcpProtocolHandler& operator=(const AcpProtocolHandler&) = delete;

    ~AcpProtocolHandler();

    /// 是否已收到 initialize 握手
    bool initialized() const;

    /// 本 server 上报的 agent 信息 JSON (能力声明等)
    const json& agentInfo() const;

    /// 设置通知接收器 (用于异步结果与流式更新); 处理消息前必须先设置
    void setNotificationSink(NotificationSink sink);

    /// 是否已请求停止 (stop 后为 true)
    bool stopRequested() const;

    /// 停止所有进行中的 prompt 并取消挂起请求
    void stop();

    /// 处理一条 JSON-RPC 信封。同步方法返回响应信封;
    /// 通知/异步派发返回空 json。异步响应经 notification sink 投递。
    json handleMessage(const json& env);

    /// 发出一个出站请求 (agent→client) 并等待响应。
    /// 调用前必须先设置 notification sink。
    json callClient(
        std::string_view          method,
        json                      params,
        std::chrono::milliseconds timeout = std::chrono::seconds{30}
    );

    // -- 会话查询 (供测试/内省) ---------------------------------------------

    bool        hasSession(std::string_view sessionId) const;
    std::string sessionCwd(std::string_view sessionId) const;
    bool        isInFlight(std::string_view sessionId) const;
    int         inflightCount() const;

    /// 等待进行中的 prompt 排空 (传输层关闭前使用)
    void drainWorkers();

    // -----------------------------------------------------------------------
    // JSON-RPC 工具
    // -----------------------------------------------------------------------

    static json        jsonRpcResult(const json& id, json result);
    static json        jsonRpcError(const json& id, int code, std::string_view msg);
    static json        makeParseError(std::string_view detail);
    static json        makeInvalidRequest();
    static std::string extractUserText(const json& prompt);
    static std::string generateSessionId();

    // -----------------------------------------------------------------------
    // 各 JSON-RPC 方法处理器
    // -----------------------------------------------------------------------

    json handleInitialize(const json& params, const json& id);
    json handleSessionNew(const json& params, const json& id);
    void handleSessionPrompt(const json& env, const json& params, const json& id);
    asio::awaitable<void> workerRunPromptAsync(
        std::string                                   sessionId,
        json                                          promptBlocks,
        json                                          id,
        std::shared_ptr<neograph::graph::CancelToken> cancelToken
    );
    void workerCleanup(std::string_view sessionId);
    void handleSessionCancel(const json& params);

    // -----------------------------------------------------------------------
    // 通知 / 流式输出工具
    // -----------------------------------------------------------------------

    void emit(const json& env);
    void emitNotification(std::string_view method, const json& params);
    void emitAgentMessageChunk(std::string_view sessionId, std::string_view text);

private:

    // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节

    // -- 会话表 --
    mutable std::mutex sessionsMu_;

    // -- 进行中 prompt 追踪 --
    mutable std::mutex inflightMu_;

    std::mutex workersMu_;

    // -- 出站请求追踪 (agent→client) --
    mutable std::mutex pendingMu_;

    // -----------------------------------------------------------------------
    // 成员
    // -----------------------------------------------------------------------

    Config                                          config_;
    std::condition_variable                         workersCv_;
    NotificationSink                                sink_;
    json                                            agentInfo_;
    std::shared_ptr<agentxx::agent::BaseAgent>      agent_;
    std::map<std::string, std::string, std::less<>> sessions_; // sessionId → 工作目录
    std::map<std::string, std::shared_ptr<neograph::graph::CancelToken>, std::less<>> cancelTokens_;
    std::set<std::string, std::less<>>                                     inflightSessions_;
    std::map<int64_t, std::shared_ptr<std::promise<utilxx_base::Json>>>    pending_;
    std::atomic<int64_t>                                                   nextOutboundId_{1};
    std::atomic<int>                                                       inflightCount_{0};
    std::atomic<bool>                                                      initialized_{false};
    std::atomic<bool>                                                      stopFlag_{false};
};

// ===========================================================================
// HTTP ACP 服务器
//
// 以 HTTP 传输包装 AcpProtocolHandler。
//   POST /acp    – 主 JSON-RPC 端点
//   GET /acp/sse – SSE 端点 (流式通知)
// ===========================================================================

class HttpAcpServer {
public:

    struct Config {
        utilxx::HttpServer::Config httpConfig;
        std::string                acpEndpoint   = "/acp";
        std::string                sseEndpoint   = "/acp/sse";
        std::string                serverName    = "agentxx-acp";
        std::string                serverVersion = std::string{agentxx::kVersion};
        std::chrono::seconds       asyncTimeout{120};
    };

    HttpAcpServer(
        std::shared_ptr<agentxx::agent::BaseAgent> agent,
        utilxx_base::Json                          agentInfo,
        Config                                     config
    );

    HttpAcpServer(const HttpAcpServer&)            = delete;
    HttpAcpServer& operator=(const HttpAcpServer&) = delete;

    ~HttpAcpServer();

    /// 启动 HTTP 监听 (阻塞到 startAsync 模式调度)
    void start();
    /// 停止服务并回收
    void stop();

    /// 实际监听端口 (自动分配端口时用)
    uint16_t port() const;
    /// 是否已停止
    bool isStopped() const;

    /// 底层协议处理器引用
    AcpProtocolHandler& handler();

private:

    // -----------------------------------------------------------------------
    // 将 handler 的 notification sink 接到 SSE 广播与 pending resolver
    // -----------------------------------------------------------------------

    void setupHandlerSink();

    // -----------------------------------------------------------------------
    // 路由注册
    // -----------------------------------------------------------------------

    void setupRoutes();

    // -----------------------------------------------------------------------
    // ACP 请求处理 (HTTP JSON-RPC)
    // -----------------------------------------------------------------------

    asio::awaitable<void>
        handleAcpRequest(utilxx::HttpServer::Request& req, utilxx::HttpServer::Response& resp);

    // -----------------------------------------------------------------------
    // SSE 通知端点 (GET)
    // -----------------------------------------------------------------------

    /// 一条待发送的 SSE 事件: (事件名, 数据); 事件名为空时只写 data 行
    using SseQueue = asio::experimental::concurrent_channel<
        void(utilxx_base::AsioErrorCode, std::pair<std::string, std::string>)>;

    /// 一条已连接的 SSE 客户端: 通知从任意线程投递到它的队列,
    /// 由该连接的 SSE 协程串行写出 (SseWriter 不能并发写)
    struct SseClient {
        std::shared_ptr<SseQueue> queue;
        std::atomic<bool>         closed{false};
    };

    asio::awaitable<void> serveSse(
        utilxx::HttpServer::Request&                   req,
        std::shared_ptr<utilxx::HttpServer::SseWriter> writer
    );

    /// 向所有 SSE 客户端广播一条事件 (队满或已关闭的客户端丢弃本条, 不阻塞调用方)
    void broadcastSSE(std::string_view event, std::string_view data);
    void stopSSE();

    // -----------------------------------------------------------------------
    // HTTP 响应工具
    // -----------------------------------------------------------------------

    void writeJsonResponse(
        utilxx::HttpServer::Response& resp,
        boost::beast::http::status    status,
        const utilxx_base::Json&      body
    );

    utilxx_base::Json
        jsonRpcError(const utilxx_base::Json& id, int code, std::string_view message) const;

    // -----------------------------------------------------------------------
    // 成员
    // -----------------------------------------------------------------------

    Config                                     config_;
    std::shared_ptr<agentxx::agent::BaseAgent> agent_;
    AcpProtocolHandler                         handler_;
    std::unique_ptr<utilxx::HttpServer>        httpServer_;

    // 挂起的异步响应: 键为请求 id 的 JSON 文本 (整数与字符串 id 同表);
    // 响应经 sink 写入队列并唤醒等待的请求协程 (不用轮询 future)
    using ResponseQueue = asio::experimental::concurrent_channel<
        void(utilxx_base::AsioErrorCode, utilxx_base::Json)>;
    std::mutex                                                   pendingMutex_;
    std::map<std::string, std::shared_ptr<ResponseQueue>>       pendingResponses_;
    std::mutex                                                   sseMutex_;
    std::vector<std::shared_ptr<SseClient>>                      sseClients_;
};

// ===========================================================================
// stdio ACP 服务器
//
// 从输入流读取换行分隔的 JSON-RPC 并写入输出流 (默认 std::cin / std::cout)。
// ===========================================================================

class StdioAcpServer {
public:

    StdioAcpServer(std::shared_ptr<agentxx::agent::BaseAgent> agent, utilxx_base::Json agentInfo);

    StdioAcpServer(const StdioAcpServer&)            = delete;
    StdioAcpServer& operator=(const StdioAcpServer&) = delete;

    ~StdioAcpServer();

    void run();
    void run(std::istream& in, std::ostream& out);

    void stop();

    bool isRunning() const;

    AcpProtocolHandler& handler();

private:

    std::shared_ptr<agentxx::agent::BaseAgent> agent_;
    AcpProtocolHandler                         handler_;
    std::atomic<bool>                          running_{false};
};

} // namespace protocol
} // namespace agentxx
