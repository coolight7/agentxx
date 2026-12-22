#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "utilxx_base/json.h"
#include <asio/awaitable.hpp>
#include <asio/experimental/concurrent_channel.hpp>

#include "agentxx/agent/base_agent.h"
#include "neograph/graph/cancel.h"
#include "utilxx/http_server.h"

namespace agentxx {
namespace protocol {

using json = utilxx_base::Json;

// ---------------------------------------------------------------------------
// A2A 协议数据模型 (v1.0)
// ---------------------------------------------------------------------------

inline constexpr const char* kA2aVersion = "1.0";

enum class A2aTaskState {
    Unspecified,
    Submitted,
    Working,
    Completed,
    Failed,
    Canceled,
    InputRequired,
    Rejected,
    AuthRequired,
};

inline std::string taskStateToString(A2aTaskState s) {
    switch (s) {
        case A2aTaskState::Submitted:
            return "TASK_STATE_SUBMITTED";
        case A2aTaskState::Working:
            return "TASK_STATE_WORKING";
        case A2aTaskState::Completed:
            return "TASK_STATE_COMPLETED";
        case A2aTaskState::Failed:
            return "TASK_STATE_FAILED";
        case A2aTaskState::Canceled:
            return "TASK_STATE_CANCELED";
        case A2aTaskState::InputRequired:
            return "TASK_STATE_INPUT_REQUIRED";
        case A2aTaskState::Rejected:
            return "TASK_STATE_REJECTED";
        case A2aTaskState::AuthRequired:
            return "TASK_STATE_AUTH_REQUIRED";
        default:
            return "TASK_STATE_UNSPECIFIED";
    }
}

inline A2aTaskState taskStateFromString(std::string_view s) {
    if (s == "TASK_STATE_SUBMITTED") {
        return A2aTaskState::Submitted;
    }
    if (s == "TASK_STATE_WORKING") {
        return A2aTaskState::Working;
    }
    if (s == "TASK_STATE_COMPLETED") {
        return A2aTaskState::Completed;
    }
    if (s == "TASK_STATE_FAILED") {
        return A2aTaskState::Failed;
    }
    if (s == "TASK_STATE_CANCELED") {
        return A2aTaskState::Canceled;
    }
    if (s == "TASK_STATE_INPUT_REQUIRED") {
        return A2aTaskState::InputRequired;
    }
    if (s == "TASK_STATE_REJECTED") {
        return A2aTaskState::Rejected;
    }
    if (s == "TASK_STATE_AUTH_REQUIRED") {
        return A2aTaskState::AuthRequired;
    }
    return A2aTaskState::Unspecified;
}

inline bool isTerminalState(A2aTaskState s) {
    return s == A2aTaskState::Completed || s == A2aTaskState::Failed || s == A2aTaskState::Canceled
           || s == A2aTaskState::Rejected;
}

// A2A 专用 JSON-RPC 错误码
inline constexpr int kA2aTaskNotFound                 = -32001;
inline constexpr int kA2aTaskNotCancelable            = -32002;
inline constexpr int kA2aPushNotificationNotSupported = -32003;
inline constexpr int kA2aUnsupportedOperation         = -32004;
inline constexpr int kA2aContentTypeNotSupported      = -32005;
inline constexpr int kA2aInvalidAgentResponse         = -32006;
inline constexpr int kA2aVersionNotSupported          = -32009;

// ---------------------------------------------------------------------------
// A2A Server
//
// 实现 A2A 协议 (v1.0) 基于 HTTP 的 JSON-RPC 绑定:
//   GET  /.well-known/agent-card.json  – Agent Card 发现
//   POST /a2a                          – JSON-RPC 端点
//   GET  /a2a/sse                      – SSE 流式端点
//
// 核心方法:
//   SendMessage, SendStreamingMessage, GetTask, ListTasks, CancelTask
// ---------------------------------------------------------------------------

class A2aServer {
public:

    struct SkillDef {
        std::string              id;
        std::string              name;
        std::string              description;
        std::vector<std::string> tags;
        std::vector<std::string> examples;
    };

    struct Config {
        utilxx::HttpServer::Config httpConfig;
        std::string                a2aEndpoint   = "/a2a";
        std::string                sseEndpoint   = "/a2a/sse";
        std::string                agentCardPath = "/.well-known/agent-card.json";
        std::string                serverName    = "agentxx-a2a";
        std::string                serverVersion = "1.0.0";
        std::string                description   = "Agentxx A2A Server";
        std::vector<std::string>   inputModes    = {"text/plain"};
        std::vector<std::string>   outputModes   = {"text/plain", "application/json"};
        std::vector<SkillDef>      skills;
        bool                       supportStreaming = true;
        size_t                     maxTasks         = 10000;
        std::chrono::seconds       taskTimeout{300};
    };

    explicit A2aServer(std::shared_ptr<agentxx::agent::BaseAgent> agent, Config config);

    A2aServer(const A2aServer&)            = delete;
    A2aServer& operator=(const A2aServer&) = delete;

    ~A2aServer();

    void                  start();
    asio::awaitable<void> stop();

    uint16_t port() const;
    bool     isStopped() const;

    json agentCard() const;

    // -----------------------------------------------------------------------
    // JSON-RPC 工具函数 (公开供测试)
    // -----------------------------------------------------------------------

    static json jsonRpcResult(const json& id, json result);
    static json jsonRpcError(const json& id, int code, std::string_view msg);
    static json makeTaskNotFound(const json& id, std::string_view taskId);
    static json makeUnsupportedOperation(const json& id, std::string_view detail);
    static json makeVersionNotSupported(const json& id, std::string_view version);

    static std::string generateId();
    static std::string currentTimestamp();

    static json makeTextPart(std::string_view text);
    static json makeMessage(std::string_view role, std::string_view text);
    static json makeTask(
        std::string_view id,
        std::string_view contextId,
        A2aTaskState     state,
        const json&      statusMessage = json()
    );

    static std::string extractTextFromParts(const json& parts);

private:

    /// 流式响应 (SendStreamingMessage) 事件队列: 每条事件是一个 result 对象
    using TaskEventQueue = asio::experimental::concurrent_channel<
        void(utilxx_base::AsioErrorCode, json)>;

    struct TaskRecord {
        /// 任务字段在 agent io 线程的任务协程与 HTTP 处理线程间共享:
        /// 读写字段前先持本锁
        /// (锁序: tasksMutex_ → TaskRecord::mutex)
        mutable std::mutex                 mutex;
        std::string                        id;
        std::string                        contextId;
        A2aTaskState                       state     = A2aTaskState::Submitted;
        json                               history   = json::array();
        json                               artifacts = json::array();
        json                               metadata  = json::object();
        std::string                        createdAt;
        std::string                        updatedAt;
        /// 失败等终态的可读原因 (无原因时为 null)
        json                                          statusMessage = nullptr;
        /// 本轮运行的取消令牌: CancelTask / 超时 / 停止时调用 cancel(), 轮次随之结束
        std::shared_ptr<neograph::graph::CancelToken> cancelToken;

        /// 流式响应 (SendStreamingMessage) 订阅队列: 状态变化时收到 result 对象
        std::vector<std::shared_ptr<TaskEventQueue>> streamWatchers;
    };

    struct SseState;
    struct TaskCounter;

    // -----------------------------------------------------------------------
    // 路由设置
    // -----------------------------------------------------------------------

    void setupRoutes();

    // -----------------------------------------------------------------------
    // HTTP 处理器
    // -----------------------------------------------------------------------

    asio::awaitable<void>
        handleAgentCard(utilxx::HttpServer::Request& req, utilxx::HttpServer::Response& resp);

    asio::awaitable<void> handleA2aPost(
        utilxx::HttpServer::Request&                   req,
        utilxx::HttpServer::Response*                  resp,
        std::shared_ptr<utilxx::HttpServer::SseWriter> writer
    );

    asio::awaitable<void> handleSseRequest(
        utilxx::HttpServer::Request&                   req,
        std::shared_ptr<utilxx::HttpServer::SseWriter> writer
    );

    // -----------------------------------------------------------------------
    // JSON-RPC 分发
    // -----------------------------------------------------------------------

    json processJsonRpc(const json& request);

    json handleSendMessage(const json& id, const json& params);

    /// SendStreamingMessage: 建任务后以 SSE 流依次发任务快照与终态事件
    asio::awaitable<void> handleSendStreamingMessage(
        const json&                                    id,
        const json&                                    params,
        std::shared_ptr<utilxx::HttpServer::SseWriter> writer
    );

    /// SendMessage / SendStreamingMessage 共同的准备步骤: 校验参数、定位或创建任务、
    /// 推进到 Working 并启动执行; streamQueue 非空时作为流式订阅者在启动前登记。
    /// 校验失败返回错误响应信封; 成功返回空并填充 outTask 与首条响应结果
    std::optional<json> startSendTask(
        const json&                            id,
        const json&                            params,
        const std::shared_ptr<TaskEventQueue>& streamQueue,
        std::shared_ptr<TaskRecord>&           outTask,
        json&                                  outResult
    );
    json handleGetTask(const json& id, const json& params);
    json handleListTasks(const json& id, const json& params);
    json handleCancelTask(const json& id, const json& params);

    // -----------------------------------------------------------------------
    // 任务执行 (在 agent 的 io 线程上以协程运行)
    // -----------------------------------------------------------------------

    /// 把任务投递到 agent 的 io 线程执行 (立即返回)
    void executeTask(std::string_view taskId, std::string_view userInput);

    /// 任务执行协程体 (在 agent io 线程运行; 只持有共享状态, 不捕获 A2aServer 本体)
    static asio::awaitable<void> runTaskAsync(
        std::shared_ptr<agentxx::agent::BaseAgent> agent,
        std::shared_ptr<TaskRecord>                task,
        std::string                                userInput,
        std::shared_ptr<SseState>                  sseState,
        std::shared_ptr<TaskCounter>               counter,
        std::chrono::seconds                       taskTimeout
    );

    // -----------------------------------------------------------------------
    // SSE 广播
    // -----------------------------------------------------------------------

    asio::awaitable<void> broadcastSSE(std::string data);
    asio::awaitable<void> stopSSE();

    static asio::awaitable<void> broadcastSSETo(
        const std::shared_ptr<SseState>& sseState,
        std::string                      data
    );

    /// 向任务的流式订阅者投递一条 result 对象 (调用方须持有 task->mutex)
    static void pushTaskStreamEvent(TaskRecord& task, const json& result);
    /// 任务进入终态时给流式订阅者的事件: 完成时先发产物更新再发最终状态更新,
    /// 失败/取消只发最终状态更新 (调用方须持有 task->mutex)
    static void pushTaskTerminalEvents(TaskRecord& task);

    // -----------------------------------------------------------------------
    // 任务存储辅助
    // -----------------------------------------------------------------------

    std::shared_ptr<TaskRecord> findTask(std::string_view taskId);
    void                        updateTaskState(
                               std::string_view taskId,
                               A2aTaskState     state,
                               const json&      statusMsg = json()
                           );
    void pruneOldTasks();

    // -----------------------------------------------------------------------
    // 响应输出辅助
    // -----------------------------------------------------------------------

    void writeJsonResponse(
        utilxx::HttpServer::Response& resp,
        boost::beast::http::status    status,
        const json&                   body
    );

    // -----------------------------------------------------------------------
    // 成员
    // -----------------------------------------------------------------------

    Config                                     config_;
    std::shared_ptr<agentxx::agent::BaseAgent> agent_;
    std::unique_ptr<utilxx::HttpServer>        httpServer_;

    mutable std::mutex                                              tasksMutex_;
    std::map<std::string, std::shared_ptr<TaskRecord>, std::less<>> tasks_;

    struct SSEClient {
        std::shared_ptr<utilxx::HttpServer::SseWriter> writer;
        std::atomic<bool>                              closed{false};
    };

    /// SSE 客户端表; 与任务协程共享所有权 (服务端销毁后协程仍可安全读取)
    std::shared_ptr<SseState> sseState_;

    /// 进行中任务协程的计数; stop() 等它们退出后再停 HTTP 服务器
    std::shared_ptr<TaskCounter> taskCounter_;

    std::atomic<bool> stopped_{false};
};

} // namespace protocol
} // namespace agentxx
