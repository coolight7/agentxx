#include "agentxx/protocol/acp_server.h"
#include "agentxx/version.h"

#include "agentxx/util/exception.h"
#include "asio/as_tuple.hpp"
#include "asio/cancel_after.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/container_util.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <fmt/format.h>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

namespace agentxx {
namespace protocol {

// ---------------------------------------------------------------------------
// AcpProtocolHandler
// ---------------------------------------------------------------------------

AcpProtocolHandler::AcpProtocolHandler(
    std::shared_ptr<agentxx::agent::BaseAgent> agent,
    json                                       agentInfo,
    Config                                     config
) :
    config_(std::move(config)),
    agentInfo_(std::move(agentInfo)),
    agent_(std::move(agent)) {}

AcpProtocolHandler::~AcpProtocolHandler() {
    stop();
}

bool AcpProtocolHandler::initialized() const {
    return initialized_.load(std::memory_order_acquire);
}

const json& AcpProtocolHandler::agentInfo() const {
    return agentInfo_;
}

void AcpProtocolHandler::setNotificationSink(NotificationSink sink) {
    sink_ = std::move(sink);
}

bool AcpProtocolHandler::stopRequested() const {
    return stopFlag_.load(std::memory_order_acquire);
}

void AcpProtocolHandler::stop() {
    stopFlag_.store(true, std::memory_order_release);
    {
        std::lock_guard lk(sessionsMu_);
        for (auto& [sid, token] : cancelTokens_) {
            if (token) {
                token->cancel();
            }
        }
    }
    workersCv_.notify_all();
    // 等待所有进行中的 prompt 结束: 协程在 agent io 线程上捕获本对象,
    // 不等待就析构会访问已销毁成员 (agent_/sessions/sink) → UAF。
    // 取消令牌已触发, 运行中的轮次会尽快退出。
    drainWorkers();
}

json AcpProtocolHandler::handleMessage(const json& env) {
    bool hasMethod = env.contains("method") && !env["method"].is_null();

    if (!hasMethod) {
        if (env.contains("id")) {
            auto    idV = env["id"];
            int64_t id  = idV.is_number_integer() ? idV.get<int64_t>() : -1;
            std::shared_ptr<std::promise<json>> p = nullptr;
            {
                std::lock_guard lk(pendingMu_);
                auto            it = pending_.find(id);
                if (it != pending_.end()) {
                    p = it->second;
                    pending_.erase(it);
                }
            }
            if (p) {
                p->set_value(env);
            }
        }
        return {};
    }

    auto method         = env.value("method", std::string());
    auto params         = env.contains("params") ? env["params"] : json::object();
    auto id             = env.contains("id") ? env["id"] : json();
    bool isNotification = !env.contains("id");

    bool handled = false;
    auto result  = agentxx::util::catchError<json>(
        [&]() -> json {
            if (method == "initialize") {
                handled = true;
                return handleInitialize(params, id);
            }
            if (method == "session/new") {
                handled = true;
                return handleSessionNew(params, id);
            }
            if (method == "session/prompt") {
                handled = true;
                handleSessionPrompt(env, params, id);
                return {};
            }
            if (method == "session/cancel") {
                handled = true;
                handleSessionCancel(params);
                return {};
            }
            return {};
        },
        [&](std::string errmsg) -> json {
            XX_LOGE("[acp] error handling '{}': {}", method, errmsg);
            if (!isNotification) {
                return jsonRpcError(id, -32602, fmt::format("Invalid params: {}", errmsg));
            }
            return {};
        }
    );
    if (!handled) {
        if (isNotification) {
            return {};
        }
        return jsonRpcError(id, -32601, fmt::format("Method not found: {}", method));
    }
    return result;
}

json AcpProtocolHandler::callClient(
    std::string_view          method,
    json                      params,
    std::chrono::milliseconds timeout
) {
    if (!sink_) {
        throw std::runtime_error("AcpProtocolHandler::callClient: no notification sink set");
    }

    auto id = nextOutboundId_.fetch_add(1, std::memory_order_relaxed);
    json env;
    env["jsonrpc"] = "2.0";
    env["id"]      = id;
    env["method"]  = method;
    env["params"]  = std::move(params);

    auto promise = std::make_shared<std::promise<json>>();
    auto fut     = promise->get_future();
    {
        std::lock_guard lk(pendingMu_);
        pending_[id] = promise;
    }

    sink_(env);

    auto status = fut.wait_for(timeout);
    if (status != std::future_status::ready) {
        std::lock_guard lk(pendingMu_);
        pending_.erase(id);
        throw std::runtime_error(
            fmt::format("AcpProtocolHandler::callClient: timeout for '{}'", method)
        );
    }
    auto resp = fut.get();
    if (resp.contains("error")) {
        throw std::runtime_error(
            fmt::format("AcpProtocolHandler::callClient: error: {}", resp["error"].dump())
        );
    }
    return resp.contains("result") ? resp["result"] : json::object();
}

bool AcpProtocolHandler::hasSession(std::string_view sessionId) const {
    std::lock_guard lk(sessionsMu_);
    return sessions_.find(sessionId) != sessions_.end();
}

std::string AcpProtocolHandler::sessionCwd(std::string_view sessionId) const {
    std::lock_guard lk(sessionsMu_);
    auto            it = sessions_.find(sessionId);
    return it != sessions_.end() ? it->second : std::string{};
}

bool AcpProtocolHandler::isInFlight(std::string_view sessionId) const {
    std::lock_guard lk(inflightMu_);
    return inflightSessions_.count(sessionId) > 0;
}

int AcpProtocolHandler::inflightCount() const {
    return inflightCount_.load(std::memory_order_acquire);
}

void AcpProtocolHandler::drainWorkers() {
    std::unique_lock lk(workersMu_);
    workersCv_.wait(lk, [this] {
        return inflightCount_.load(std::memory_order_acquire) == 0;
    });
}

json AcpProtocolHandler::jsonRpcResult(const json& id, json result) {
    json j;
    j["jsonrpc"] = "2.0";
    j["id"]      = id;
    j["result"]  = std::move(result);
    return j;
}

json AcpProtocolHandler::jsonRpcError(const json& id, int code, std::string_view msg) {
    json j;
    j["jsonrpc"] = "2.0";
    j["id"]      = id;
    j["error"]   = {
        {"code",    code},
        {"message", msg }
    };
    return j;
}

json AcpProtocolHandler::makeParseError(std::string_view detail) {
    return jsonRpcError(json{}, -32700, fmt::format("Parse error: {}", detail));
}

json AcpProtocolHandler::makeInvalidRequest() {
    return jsonRpcError(json{}, -32600, "Invalid Request");
}

std::string AcpProtocolHandler::extractUserText(const json& prompt) {
    if (!prompt.is_array()) {
        return {};
    }
    std::string text;
    for (const auto& block : prompt) {
        if (block.value("type", "") == "text" && block.contains("text")) {
            if (!text.empty()) {
                text += ' ';
            }
            text += block["text"].get<std::string>();
        }
    }
    return text;
}

std::string AcpProtocolHandler::generateSessionId() {
    static std::atomic<uint64_t> counter{0};
    static uint64_t              seed = std::chrono::steady_clock::now().time_since_epoch().count();
    auto                         c    = counter.fetch_add(1, std::memory_order_relaxed);
    std::ostringstream           oss;
    oss << "sess-" << std::hex << (seed & 0xFFFFFFFF) << "-" << std::setw(12) << std::setfill('0')
        << c;
    return oss.str();
}

json AcpProtocolHandler::handleInitialize(const json& params, const json& id) {
    initialized_.store(true, std::memory_order_release);

    auto caps = json{
        {"loadSession",         false                                                           },
        {"promptCapabilities",  {{"image", false}, {"audio", false}, {"embeddedContext", false}}},
        {"mcpCapabilities",     {{"http", false}, {"sse", false}}                               },
        {"sessionCapabilities", {{"close", false}, {"list", false}, {"resume", false}}          },
    };

    auto result = json{
        {"protocolVersion", params.value("protocolVersion", 1)},
        {"agentCapabilities", std::move(caps)},
        {"authMethods", json::array()},
        {"agentInfo", agentInfo_},
    };
    return jsonRpcResult(id, std::move(result));
}

json AcpProtocolHandler::handleSessionNew(const json& params, const json& id) {
    std::string cwd       = params.value("cwd", std::string{});
    auto        sessionId = generateSessionId();

    {
        std::lock_guard lk(sessionsMu_);
        utilxx_base::insertOrAssignHeterogeneous(sessions_, sessionId, cwd);
    }

    // 会话工作目录独立: 把客户端提供的 cwd 注入本会话 (AgentContext::
    // getSessionWorkDir 解析时优先于 agent 级配置), filesystem/命令执行等
    // 工具的相对路径基准与权限放行范围随之切换到该目录 —— 各 ACP 会话可绑定
    // 不同项目目录, 不再隐式依赖 agent 进程启动目录 (cwd 为空/上下文不可用
    // 时保持旧行为: 回退 AgentConfig::resolvedWorkDir / 进程 cwd)
    if (!cwd.empty()) {
        auto ctx = agent_ ? agent_->getContext() : nullptr;
        if (ctx) {
            // 统一为绝对路径 (~ 展开与相对路径按进程 cwd 解析; ACP 客户端
            // 通常直接发送绝对路径, 此处仅兼容非规范输入)
            auto absCwd = utilxx_base::toCurrentSystemAbsolutePath(cwd);
            // 词法规范化对以 '.'/'..' 结尾的路径保留尾部分隔符 (".../dir/"
            // 形式); 工作目录基准统一去除尾斜杠 (根目录 "/" 除外),
            // 便于各使用方拼接与比较
            while (absCwd.size() > 1 && absCwd.back() == '/') {
                absCwd.pop_back();
            }
            if (!absCwd.empty()) {
                ctx->setSessionWorkDir(sessionId, absCwd);
            }
        }
    }

    XX_LOGI("[acp] session/new: {} (cwd={})", sessionId, cwd);

    auto result = json{
        {"sessionId",     sessionId     },
        {"configOptions", json::object()},
        {"modes",         json::object()}
    };
    return jsonRpcResult(id, std::move(result));
}

void AcpProtocolHandler::handleSessionPrompt(
    const json& /*env*/,
    const json& params,
    const json& id
) {
    std::string sessionId = params.value("sessionId", std::string{});

    if (inflightCount_.load(std::memory_order_acquire) >= config_.maxInflightPrompts) {
        auto err = jsonRpcError(
            id,
            -32000,
            fmt::format(
                "ACP server overloaded: {} concurrent prompts in flight; retry shortly",
                config_.maxInflightPrompts
            )
        );
        emit(err);
        return;
    }

    {
        std::lock_guard lk(sessionsMu_);
        utilxx_base::getOrCreateHeterogeneous(sessions_, sessionId);
    }

    {
        std::lock_guard lk(inflightMu_);
        if (!utilxx_base::insertHeterogeneous(inflightSessions_, sessionId).second) {
            auto err = jsonRpcError(
                id,
                -32000,
                fmt::format(
                    "session_id {} already has a prompt in flight; "
                    "ACP requires single-flight per session",
                    sessionId
                )
            );
            emit(err);
            return;
        }
    }

    inflightCount_.fetch_add(1, std::memory_order_acq_rel);

    auto promptBlocks = params.contains("prompt") ? params["prompt"] : json::array();
    auto cancelToken  = std::make_shared<neograph::graph::CancelToken>();
    {
        std::lock_guard lk(sessionsMu_);
        utilxx_base::insertOrAssignHeterogeneous(cancelTokens_, sessionId, cancelToken);
    }

    if (!agent_ || !agent_->ioCtx) {
        // 没有可用的 agent: 直接经通知回错误应答并清掉进行中标记
        emit(jsonRpcResult(
            id,
            {
                {"stopReason", "end_turn"}
            }
        ));
        workerCleanup(sessionId);
        return;
    }

    // 投递到 agent 的 io 线程执行: BaseAgent 只在所属 io 线程上运行 (单线程多协程交错)
    asio::co_spawn(
        *agent_->ioCtx,
        workerRunPromptAsync(sessionId, promptBlocks, id, cancelToken),
        asio::detached
    );
}

asio::awaitable<void> AcpProtocolHandler::workerRunPromptAsync(
    std::string                                   sessionId,
    json                                          promptBlocks,
    json                                          id,
    std::shared_ptr<neograph::graph::CancelToken> cancelToken
) {
    // 取消的终态由取消分支统一回 stopReason=Canceled; 其余错误/正常结束各回一次
    bool canceled = false;
    co_await agentxx::util::catchErrorAsync<bool>(
        [&]() -> asio::awaitable<bool> {
            auto userText = extractUserText(promptBlocks);
            std::vector<neograph::ChatMessage> msgs{
                neograph::ChatMessage{"user", userText}
            };
            auto agentText = co_await agent_->runOverMsgsTurnAsync(
                sessionId,
                msgs,
                nullptr,
                "",
                cancelToken
            );
            if (cancelToken->is_cancelled()) {
                canceled = true;
                co_return true;
            }
            if (!agentText.empty()) {
                json chunk                        = json::object();
                chunk["sessionId"]                = sessionId;
                chunk["update"]["session_update"] = "agent_message_chunk";
                chunk["update"]["content"]        = json{
                           {"type", "text"   },
                           {"text", agentText}
                };
                chunk["update"]["raw"] = chunk["update"];
                emitNotification("session/update", chunk);
            }
            emit(jsonRpcResult(
                id,
                {
                    {"stopReason", "end_turn"}
                }
            ));
            co_return true;
        },
        [&](std::string errmsg) -> asio::awaitable<bool> {
            if (cancelToken->is_cancelled()) {
                canceled = true;
                co_return true;
            }
            XX_LOGE("[acp] worker error: {}", errmsg);
            emitAgentMessageChunk(sessionId, fmt::format("(graph error: {})", errmsg));
            emit(jsonRpcResult(
                id,
                {
                    {"stopReason", "end_turn"}
                }
            ));
            co_return false;
        },
        [&](std::string& /*errmsg*/) -> std::optional<bool> {
            canceled = true;
            return std::optional<bool>{true};
        },
        cancelToken
    );

    if (canceled) {
        emit(jsonRpcResult(
            id,
            {
                {"stopReason", "Canceled"}
            }
        ));
    }
    workerCleanup(sessionId);
    co_return;
}

void AcpProtocolHandler::workerCleanup(std::string_view sessionId) {
    {
        std::lock_guard lk(inflightMu_);
        (void)utilxx_base::eraseHeterogeneous(inflightSessions_, sessionId); // 异构删除免拷贝
    }
    auto prev = inflightCount_.fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 1) {
        std::lock_guard lk(workersMu_);
        workersCv_.notify_all();
    }
}

void AcpProtocolHandler::handleSessionCancel(const json& params) {
    std::string sessionId = params.value("sessionId", std::string{});
    if (sessionId.empty()) {
        return;
    }

    std::shared_ptr<neograph::graph::CancelToken> token;
    {
        std::lock_guard lk(sessionsMu_);
        auto            it = cancelTokens_.find(sessionId);
        if (it != cancelTokens_.end()) {
            token = it->second;
        }
    }
    if (token) {
        token->cancel();
        XX_LOGI("[acp] session/cancel: {}", sessionId);
    }
}

void AcpProtocolHandler::emit(const json& env) {
    if (sink_) {
        sink_(env);
    }
}

void AcpProtocolHandler::emitNotification(std::string_view method, const json& params) {
    json env;
    env["jsonrpc"] = "2.0";
    env["method"]  = method;
    env["params"]  = params;
    emit(env);
}

void AcpProtocolHandler::emitAgentMessageChunk(std::string_view sessionId, std::string_view text) {
    json chunk;
    chunk["sessionId"]                = sessionId;
    chunk["update"]["session_update"] = "agent_message_chunk";
    chunk["update"]["content"]        = json{
               {"type", "text"},
               {"text", text  }
    };
    chunk["update"]["raw"] = chunk["update"];
    emitNotification("session/update", chunk);
}

// ---------------------------------------------------------------------------
// HttpAcpServer
// ---------------------------------------------------------------------------

HttpAcpServer::HttpAcpServer(
    std::shared_ptr<agentxx::agent::BaseAgent> agent,
    utilxx_base::Json                          agentInfo,
    Config                                     config
) :
    config_(std::move(config)),
    agent_(std::move(agent)),
    handler_(
        agent_,
        std::move(agentInfo),
        {.serverName = config_.serverName, .serverVersion = config_.serverVersion}
    ) {
    setupHandlerSink();
    httpServer_ = std::make_unique<utilxx::HttpServer>(config_.httpConfig);
    setupRoutes();
}

HttpAcpServer::~HttpAcpServer() {
    stop();
}

void HttpAcpServer::start() {
    httpServer_->start();
}

void HttpAcpServer::stop() {
    handler_.stop();
    stopSSE();
    httpServer_->stop();
}

uint16_t HttpAcpServer::port() const {
    return httpServer_->port();
}

bool HttpAcpServer::isStopped() const {
    return httpServer_->isStopped();
}

AcpProtocolHandler& HttpAcpServer::handler() {
    return handler_;
}

void HttpAcpServer::setupHandlerSink() {
    handler_.setNotificationSink([this](const utilxx_base::Json& envelope) {
        const bool isResponse
            = !envelope.contains("method") && envelope.contains("id") && !envelope["id"].is_null();

        if (isResponse) {
            // 与请求侧同键: id 的 JSON 文本 (整数与字符串 id 走同一张表)
            const auto                     idKey = envelope["id"].dump();
            std::shared_ptr<ResponseQueue> queue;
            {
                std::lock_guard lk(pendingMutex_);
                auto            it = pendingResponses_.find(idKey);
                if (it != pendingResponses_.end()) {
                    queue = it->second;
                    pendingResponses_.erase(it);
                }
            }
            if (queue) {
                // 容量 1 且每条请求只有一个响应; 接收方已超时退出时 try_send 返回失败, 忽略
                (void)queue->try_send(utilxx_base::AsioErrorCode{}, envelope);
            }
            // 响应没有方法名: 只写 data 行
            broadcastSSE({}, envelope.dump());
            return;
        }

        // 通知按方法名作为事件名发出 (斜杠换成下划线, 如 session_update)
        std::string method = envelope.value("method", "");
        for (auto& c : method) {
            if (c == '/') {
                c = '_';
            }
        }
        broadcastSSE(method, envelope.dump());
    });
}

void HttpAcpServer::setupRoutes() {
    using Handler = utilxx::HttpServer::Handler;

    auto acpHandler = std::make_shared<Handler>(Handler(
        [this](
            utilxx::HttpServer::Request&  req,
            utilxx::HttpServer::Response& resp,
            std::string_view
        ) -> asio::awaitable<void> {
            co_await handleAcpRequest(req, resp);
        }
    ));
    httpServer_->router().add(config_.acpEndpoint, 2, acpHandler);

    std::function<asio::awaitable<void>(
        utilxx::HttpServer::Request&,
        std::shared_ptr<utilxx::HttpServer::SseWriter>
    )>
        sseHandler = [this](
                        utilxx::HttpServer::Request&                   req,
                        std::shared_ptr<utilxx::HttpServer::SseWriter> writer
                    ) -> asio::awaitable<void> {
        co_await serveSse(req, std::move(writer));
    };
    httpServer_->addSseRoute(config_.sseEndpoint, std::move(sseHandler));
}

asio::awaitable<void> HttpAcpServer::handleAcpRequest(
    utilxx::HttpServer::Request&  req,
    utilxx::HttpServer::Response& resp
) {
    namespace http = boost::beast::http;

    bool              isError     = false;
    utilxx_base::Json requestJson = agentxx::util::catchError<utilxx_base::Json>(
        [&req]() -> utilxx_base::Json {
            return utilxx_base::Json::parse(req.body());
        },
        [&](std::string errmsg) -> utilxx_base::Json {
            writeJsonResponse(
                resp,
                http::status::bad_request,
                AcpProtocolHandler::makeParseError(std::move(errmsg))
            );
            isError = true;
            return utilxx_base::Json{};
        }
    );
    if (isError) {
        co_return;
    }

    if (!requestJson.is_object() || requestJson.value("jsonrpc", "") != "2.0") {
        writeJsonResponse(
            resp,
            http::status::bad_request,
            AcpProtocolHandler::makeInvalidRequest()
        );
        isError = true;
    }
    if (isError) {
        co_return;
    }

    utilxx_base::Json id = requestJson.contains("id") ? requestJson["id"] : utilxx_base::Json{};

    // 异步方法的响应可能在本函数登记挂起项之前就经通知 sink 发出 (任务协程很快结束),
    // 所以在调用 handleMessage 之前先登记挂起项; 键是 id 的 JSON 文本, 整数与字符串
    // id 同一张表, 与通知 sink 的查找键一致
    std::shared_ptr<ResponseQueue> pendingQueue;
    std::string                    idKey;
    if (!id.is_null()) {
        idKey        = id.dump();
        pendingQueue = std::make_shared<ResponseQueue>(co_await asio::this_coro::executor, 1);
        std::unique_lock lock(pendingMutex_);
        auto [it, inserted] = pendingResponses_.try_emplace(idKey, pendingQueue);
        if (!inserted) {
            writeJsonResponse(
                resp,
                http::status::internal_server_error,
                jsonRpcError(id, -32603, "Duplicate request ID")
            );
            co_return;
        }
    }

    auto dropPending = [&]() {
        if (pendingQueue) {
            std::unique_lock lock(pendingMutex_);
            pendingResponses_.erase(idKey);
        }
    };

    bool              msgError = false;
    utilxx_base::Json response = agentxx::util::catchError<utilxx_base::Json>(
        [&]() -> utilxx_base::Json {
            return handler_.handleMessage(requestJson);
        },
        [&](std::string errmsg) -> utilxx_base::Json {
            XX_LOGE("[acp] handleMessage error: {}", errmsg);
            dropPending();
            writeJsonResponse(
                resp,
                http::status::internal_server_error,
                jsonRpcError(id, -32603, fmt::format("Internal error: {}", errmsg))
            );
            msgError = true;
            return utilxx_base::Json{};
        }
    );
    if (msgError) {
        co_return;
    }

    if (!response.is_null()) {
        dropPending();
        writeJsonResponse(resp, http::status::ok, response);
        co_return;
    }

    if (!pendingQueue) {
        writeJsonResponse(
            resp,
            http::status::accepted,
            utilxx_base::Json{
                {"jsonrpc", "2.0"                      },
                {"id",      utilxx_base::Json(nullptr) },
                {"result",  utilxx_base::Json::object()}
        }
        );
        co_return;
    }

    // 异步等待: 通知 sink 收到匹配 id 的响应后写入队列并唤醒本协程;
    // 超时由 cancel_after 触发, 不再轮询
    auto [ec, asyncResponse] = co_await pendingQueue->async_receive(
        asio::cancel_after(config_.asyncTimeout, asio::as_tuple(asio::use_awaitable))
    );
    if (ec) {
        dropPending();
        writeJsonResponse(
            resp,
            http::status::gateway_timeout,
            jsonRpcError(id, -32000, "Async request timed out")
        );
        co_return;
    }
    dropPending();

    writeJsonResponse(resp, http::status::ok, asyncResponse);
}

asio::awaitable<void> HttpAcpServer::serveSse(
    utilxx::HttpServer::Request&                   req,
    std::shared_ptr<utilxx::HttpServer::SseWriter> writer
) {
    (void)req;
    if (!writer) {
        co_return;
    }
    auto executor = co_await asio::this_coro::executor;

    auto client = std::make_shared<SseClient>();
    // 容量 256: 客户端跟不上时丢弃新事件, 不让发布方 (可能是 agent io 线程) 等待
    client->queue = std::make_shared<SseQueue>(executor, 256);
    {
        std::lock_guard lk(sseMutex_);
        sseClients_.push_back(client);
    }
    auto removeClient = [this, client]() {
        std::lock_guard lk(sseMutex_);
        sseClients_.erase(
            std::remove(sseClients_.begin(), sseClients_.end(), client),
            sseClients_.end()
        );
    };

    // 首条事件告知 ACP 端点地址 (原有握手约定)
    if (!co_await writer->writeEvent("endpoint", config_.acpEndpoint)) {
        removeClient();
        co_await writer->close();
        co_return;
    }

    // 长连接: 从队列取事件写给客户端; 15 秒没有事件就发一条注释心跳, 顺便发现已断开的客户端
    bool alive = true;
    while (alive && !client->closed.load(std::memory_order_relaxed)
           && !httpServer_->isStopped()) {
        asio::steady_timer heartbeatTimer(executor);
        heartbeatTimer.expires_after(std::chrono::seconds{15});
        heartbeatTimer.async_wait([queue = client->queue](const utilxx_base::AsioErrorCode& ec) {
            if (ec) {
                return;
            }
            // 空事件名 + 空数据 = 心跳 (真实事件的 data 是 JSON, 不会为空)
            (void)queue->try_send(
                utilxx_base::AsioErrorCode{},
                std::pair<std::string, std::string>{}
            );
        });

        auto [ec, item]
            = co_await client->queue->async_receive(asio::as_tuple(asio::use_awaitable));
        heartbeatTimer.cancel();
        if (ec) {
            break; // 队列已关闭 (服务停止)
        }
        if (item.first.empty() && item.second.empty()) {
            alive = co_await writer->writeChunk(": keepalive\n\n");
            continue;
        }
        alive = co_await writer->writeEvent(item.first, item.second);
    }

    client->closed.store(true, std::memory_order_relaxed);
    removeClient();
    co_await writer->close();
    co_return;
}

void HttpAcpServer::broadcastSSE(std::string_view event, std::string_view data) {
    std::vector<std::shared_ptr<SseClient>> targets;
    {
        std::lock_guard lk(sseMutex_);
        if (sseClients_.empty()) {
            return;
        }
        targets = sseClients_;
    }
    // 队列满或已关闭时 try_send 返回 false: 丢弃本条, 不阻塞发布方
    for (const auto& client : targets) {
        if (!client || !client->queue || client->closed.load(std::memory_order_relaxed)) {
            continue;
        }
        (void)client->queue->try_send(
            utilxx_base::AsioErrorCode{},
            std::pair<std::string, std::string>{std::string{event}, std::string{data}}
        );
    }
}

void HttpAcpServer::stopSSE() {
    std::vector<std::shared_ptr<SseClient>> targets;
    {
        std::lock_guard lk(sseMutex_);
        targets.swap(sseClients_);
    }
    for (auto& client : targets) {
        if (!client) {
            continue;
        }
        client->closed.store(true, std::memory_order_relaxed);
        if (client->queue) {
            client->queue->close();
        }
    }
}

void HttpAcpServer::writeJsonResponse(
    utilxx::HttpServer::Response& resp,
    boost::beast::http::status    status,
    const utilxx_base::Json&      body
) {
    resp.result(status);
    resp.set(boost::beast::http::field::content_type, "application/json");
    resp.body() = body.dump();
    resp.prepare_payload();
}

utilxx_base::Json
    HttpAcpServer::jsonRpcError(const utilxx_base::Json& id, int code, std::string_view message)
        const {
    utilxx_base::Json err;
    err["jsonrpc"] = "2.0";
    err["id"]      = id;
    err["error"]   = {
        {"code",    code   },
        {"message", message}
    };
    return err;
}

// ---------------------------------------------------------------------------
// StdioAcpServer
// ---------------------------------------------------------------------------

StdioAcpServer::StdioAcpServer(
    std::shared_ptr<agentxx::agent::BaseAgent> agent,
    utilxx_base::Json                          agentInfo
) :
    agent_(std::move(agent)),
    handler_(
        agent_,
        std::move(agentInfo),
        {.serverName = "agentxx-acp-stdio", .serverVersion = std::string{agentxx::kVersion}}
    ) {}

StdioAcpServer::~StdioAcpServer() {
    stop();
}

void StdioAcpServer::run() {
    run(std::cin, std::cout);
}

void StdioAcpServer::run(std::istream& in, std::ostream& out) {
    running_.store(true, std::memory_order_release);

    struct RunningGuard {
        std::atomic<bool>* flag;

        ~RunningGuard() {
            if (flag) {
                flag->store(false, std::memory_order_release);
            }
        }
    };

    RunningGuard guard{&running_};

    auto outMu  = std::make_shared<std::mutex>();
    auto outPtr = &out;

    handler_.setNotificationSink([outPtr, outMu](const utilxx_base::Json& env) {
        auto            s = env.dump();
        std::lock_guard lk(*outMu);
        (*outPtr) << s << '\n';
        outPtr->flush();
    });

    std::string line;
    while (!handler_.stopRequested() && std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }

        utilxx_base::Json env;
        bool              parsed = agentxx::util::catchError<bool>(
            [&]() -> bool {
                env = utilxx_base::Json::parse(line);
                return true;
            },
            [&](std::string) -> bool {
                std::lock_guard lk(*outMu);
                (*outPtr) << AcpProtocolHandler::makeParseError("invalid JSON").dump() << '\n';
                outPtr->flush();
                return false;
            }
        );
        if (!parsed) {
            continue;
        }

        auto resp = handler_.handleMessage(env);
        if (!resp.is_null()) {
            std::lock_guard lk(*outMu);
            (*outPtr) << resp.dump() << '\n';
            outPtr->flush();
        }
    }

    handler_.drainWorkers();

    handler_.setNotificationSink(nullptr);
}

void StdioAcpServer::stop() {
    handler_.stop();
}

bool StdioAcpServer::isRunning() const {
    return running_.load(std::memory_order_acquire);
}

AcpProtocolHandler& StdioAcpServer::handler() {
    return handler_;
}

} // namespace protocol
} // namespace agentxx
