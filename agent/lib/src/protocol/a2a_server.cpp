#include "agentxx/protocol/a2a_server.h"

#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/container_util.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <condition_variable>
#include <fmt/chrono.h>
#include <fmt/format.h>
#include <random>
#include <sstream>
#include <thread>

namespace agentxx {
namespace protocol {

// ---------------------------------------------------------------------------
// 与任务协程共享的状态 (协程不捕获 A2aServer 本体, 服务端先销毁也安全)
// ---------------------------------------------------------------------------

struct A2aServer::SseState {
    std::mutex                              mutex;
    std::vector<std::shared_ptr<SSEClient>> clients;
    std::atomic<bool>                       closed{false};
};

struct A2aServer::TaskCounter {
    std::mutex              mutex;
    std::condition_variable cv;
    int                     active = 0;
};

// ---------------------------------------------------------------------------
// Construction / Destruction
// ---------------------------------------------------------------------------

A2aServer::A2aServer(std::shared_ptr<agentxx::agent::BaseAgent> agent, Config config) :
    config_(std::move(config)),
    agent_(std::move(agent)),
    httpServer_(std::make_unique<utilxx::HttpServer>(config_.httpConfig)) {
    sseState_    = std::make_shared<SseState>();
    taskCounter_ = std::make_shared<TaskCounter>();
    setupRoutes();
}

A2aServer::~A2aServer() {
    auto ioCtx = std::make_shared<asio::io_context>();
    asio::co_spawn(
        *ioCtx,
        [this]() -> asio::awaitable<void> {
            co_await stop();
        },
        asio::detached
    );
    ioCtx->run();
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void A2aServer::start() {
    httpServer_->start();
}

asio::awaitable<void> A2aServer::stop() {
    if (stopped_.exchange(true)) {
        co_return;
    }
    co_await stopSSE();
    {
        std::lock_guard<std::mutex> lock(tasksMutex_);
        for (auto& [id, task] : tasks_) {
            std::lock_guard<std::mutex> taskLock(task->mutex);
            if (!isTerminalState(task->state) && task->cancelToken) {
                task->cancelToken->cancel();
            }
        }
    }
    // 等进行中的任务协程退出后再停 HTTP 服务器: 任务完成时会在 agent io 线程上
    // 经 SSE 写响应, 而 writer 指向的连接归 HTTP 服务器所有
    if (taskCounter_) {
        std::unique_lock<std::mutex> lock(taskCounter_->mutex);
        const bool                   drained = taskCounter_->cv.wait_for(
            lock,
            std::chrono::seconds{5},
            [this]() {
                return taskCounter_->active == 0;
            }
        );
        if (!drained) {
            XX_LOGW("[a2a] stop: {} task(s) still running after 5s", taskCounter_->active);
        }
    }
    httpServer_->stop();
}

uint16_t A2aServer::port() const {
    return httpServer_->port();
}

bool A2aServer::isStopped() const {
    return stopped_.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// Agent Card 端点
// ---------------------------------------------------------------------------

json A2aServer::agentCard() const {
    json skills = json::array();
    for (const auto& s : config_.skills) {
        json sk;
        sk["id"]          = s.id;
        sk["name"]        = s.name;
        sk["description"] = s.description;
        sk["tags"]        = s.tags;
        if (!s.examples.empty()) {
            sk["examples"] = s.examples;
        }
        skills.push_back(std::move(sk));
    }

    json interfaces = json::array();
    {
        json iface;
        // Agent Card 的地址取监听地址 (通配地址不能直接给客户端用)
        std::string host = config_.httpConfig.address;
        if (host.empty() || host == "0.0.0.0" || host == "::") {
            host = "localhost";
        }
        iface["url"]             = fmt::format("http://{}:{}{}", host, port(), config_.a2aEndpoint);
        iface["protocolBinding"] = "JSONRPC";
        iface["protocolVersion"] = kA2aVersion;
        interfaces.push_back(std::move(iface));
    }

    json card;
    card["name"]                = config_.serverName;
    card["description"]         = config_.description;
    card["version"]             = config_.serverVersion;
    card["supportedInterfaces"] = std::move(interfaces);
    card["defaultInputModes"]   = config_.inputModes;
    card["defaultOutputModes"]  = config_.outputModes;
    card["skills"]              = std::move(skills);

    json caps;
    caps["streaming"]         = config_.supportStreaming;
    caps["pushNotifications"] = false;
    card["capabilities"]      = std::move(caps);

    return card;
}

// ---------------------------------------------------------------------------
// 路由设置
// ---------------------------------------------------------------------------

void A2aServer::setupRoutes() {
    using Handler = utilxx::HttpServer::Handler;

    auto cardHandler = std::make_shared<Handler>(Handler(
        [this](
            utilxx::HttpServer::Request&  req,
            utilxx::HttpServer::Response& resp,
            std::string_view
        ) -> asio::awaitable<void> {
            co_await handleAgentCard(req, resp);
        }
    ));
    httpServer_->router().add(config_.agentCardPath, 0, cardHandler);

    auto a2aHandler = std::make_shared<Handler>(Handler(
        [this](
            utilxx::HttpServer::Request&  req,
            utilxx::HttpServer::Response& resp,
            std::string_view
        ) -> asio::awaitable<void> {
            co_await handleA2aRequest(req, resp);
        }
    ));
    httpServer_->router().add(config_.a2aEndpoint, 2, a2aHandler);

    httpServer_->addSseRoute(
        config_.sseEndpoint,
        [this](
            utilxx::HttpServer::Request&                   req,
            std::shared_ptr<utilxx::HttpServer::SseWriter> writer
        ) -> asio::awaitable<void> {
            co_await handleSseRequest(req, writer);
        }
    );
}

// ---------------------------------------------------------------------------
// HTTP 处理函数
// ---------------------------------------------------------------------------

asio::awaitable<void> A2aServer::handleAgentCard(
    utilxx::HttpServer::Request& /*req*/,
    utilxx::HttpServer::Response& resp
) {
    writeJsonResponse(resp, boost::beast::http::status::ok, agentCard());
    co_return;
}

asio::awaitable<void> A2aServer::handleA2aRequest(
    utilxx::HttpServer::Request&  req,
    utilxx::HttpServer::Response& resp
) {
    auto versionIt = req.find("A2A-Version");
    if (versionIt != req.end()) {
        auto ver = versionIt->value();
        if (ver != kA2aVersion && ver != "0.3") {
            writeJsonResponse(
                resp,
                boost::beast::http::status::bad_request,
                makeVersionNotSupported(json(1), std::string(ver))
            );
            co_return;
        }
    }

    json request;
    bool parsed = agentxx::util::catchError<bool>(
        [&]() -> bool {
            request = json::parse(req.body());
            return true;
        },
        [&](std::string) -> bool {
            writeJsonResponse(
                resp,
                boost::beast::http::status::ok,
                jsonRpcError(json(nullptr), -32700, "Parse error")
            );
            return false;
        }
    );
    if (!parsed) {
        co_return;
    }

    auto result = processJsonRpc(request);
    writeJsonResponse(resp, boost::beast::http::status::ok, result);
    co_return;
}

asio::awaitable<void> A2aServer::handleSseRequest(
    utilxx::HttpServer::Request& /*req*/,
    std::shared_ptr<utilxx::HttpServer::SseWriter> writer
) {
    auto client    = std::make_shared<SSEClient>();
    client->writer = writer;
    auto sseState  = sseState_;
    {
        std::lock_guard<std::mutex> lock(sseState->mutex);
        sseState->clients.push_back(client);
    }

    while (!client->closed.load(std::memory_order_acquire)
           && !stopped_.load(std::memory_order_acquire)
           && !sseState->closed.load(std::memory_order_acquire)) {
        // 须具名 timer: 临时 steady_timer 在 co_await 挂起时即被销毁,
        // 而异步等待操作仍需引用它 → UAF
        asio::steady_timer timer(co_await asio::this_coro::executor);
        timer.expires_after(std::chrono::milliseconds(100));
        co_await timer.async_wait(asio::use_awaitable);
    }

    {
        std::lock_guard<std::mutex> lock(sseState->mutex);
        sseState->clients.erase(
            std::remove_if(
                sseState->clients.begin(),
                sseState->clients.end(),
                [&](const auto& c) {
                    return c.get() == client.get();
                }
            ),
            sseState->clients.end()
        );
    }
    co_return;
}

// ---------------------------------------------------------------------------
// JSON-RPC 分派
// ---------------------------------------------------------------------------

json A2aServer::processJsonRpc(const json& request) {
    if (!request.is_object()) {
        return jsonRpcError(json(nullptr), -32600, "Invalid Request");
    }

    auto jsonrpc = request.value("jsonrpc", std::string{});
    if (jsonrpc != "2.0") {
        return jsonRpcError(
            request.contains("id") ? request["id"] : json(nullptr),
            -32600,
            "Invalid Request: jsonrpc must be \"2.0\""
        );
    }

    auto method = request.value("method", std::string{});
    auto id     = request.contains("id") ? request["id"] : json(nullptr);
    auto params = request.value("params", json::object());

    if (method == "SendMessage") {
        return handleSendMessage(id, params);
    }
    if (method == "SendStreamingMessage") {
        return handleSendMessage(id, params);
    }
    if (method == "GetTask") {
        return handleGetTask(id, params);
    }
    if (method == "ListTasks") {
        return handleListTasks(id, params);
    }
    if (method == "CancelTask") {
        return handleCancelTask(id, params);
    }

    return jsonRpcError(id, -32601, fmt::format("Method not found: {}", method));
}

// ---------------------------------------------------------------------------
// 方法处理函数
// ---------------------------------------------------------------------------

json A2aServer::handleSendMessage(const json& id, const json& params) {
    if (!params.is_object() || !params.contains("message")) {
        return jsonRpcError(id, -32602, "Invalid params: message is required");
    }

    auto message = params["message"];
    if (!message.is_object() || !message.contains("parts")) {
        return jsonRpcError(id, -32602, "Invalid params: message.parts is required");
    }

    auto role = message.value("role", std::string{"ROLE_USER"});
    if (role != "ROLE_USER") {
        return jsonRpcError(id, -32602, "Invalid params: role must be ROLE_USER");
    }

    auto text = extractTextFromParts(message["parts"]);
    if (text.empty()) {
        return jsonRpcError(id, -32602, "Invalid params: message contains no text");
    }

    auto taskId    = message.value("taskId", std::string{});
    auto contextId = message.value("contextId", std::string{});

    std::shared_ptr<TaskRecord> task = nullptr;
    {
        std::lock_guard<std::mutex> lock(tasksMutex_);

        if (!taskId.empty()) {
            auto it = tasks_.find(taskId);
            if (it == tasks_.end()) {
                return makeTaskNotFound(id, taskId);
            }
            task = it->second;
            bool terminal = false;
            {
                std::lock_guard<std::mutex> taskLock(task->mutex);
                terminal = isTerminalState(task->state);
            }
            if (terminal) {
                return makeUnsupportedOperation(
                    id,
                    "Cannot send message to task in terminal state"
                );
            }
        } else {
            taskId = generateId();
            if (contextId.empty()) {
                contextId = generateId();
            }
            task             = std::make_shared<TaskRecord>();
            task->id         = taskId;
            task->contextId  = contextId;
            task->state      = A2aTaskState::Submitted;
            task->createdAt  = currentTimestamp();
            task->updatedAt  = task->createdAt;
            task->cancelToken = std::make_shared<neograph::graph::CancelToken>();
            utilxx_base::insertOrAssignHeterogeneous(tasks_, taskId, task);
            pruneOldTasks();
        }

        json userMsg;
        userMsg["messageId"] = generateId();
        userMsg["role"]      = "ROLE_USER";
        userMsg["parts"]     = json::array({makeTextPart(text)});
        {
            std::lock_guard<std::mutex> taskLock(task->mutex);
            task->history.push_back(std::move(userMsg));
        }
    }

    updateTaskState(taskId, A2aTaskState::Working);

    // 先取响应快照再启动执行: 否则任务协程可能抢先进入终态, 响应里的状态随调度变化
    auto result = json::object();
    {
        std::lock_guard<std::mutex> lock(tasksMutex_);
        auto                        it = tasks_.find(taskId);
        if (it != tasks_.end()) {
            std::lock_guard<std::mutex> taskLock(it->second->mutex);
            result["task"] = makeTask(it->second->id, it->second->contextId, it->second->state);
        }
    }

    executeTask(taskId, text);

    return jsonRpcResult(id, std::move(result));
}

json A2aServer::handleGetTask(const json& id, const json& params) {
    auto taskId = params.value("id", std::string{});
    if (taskId.empty()) {
        return jsonRpcError(id, -32602, "Invalid params: id is required");
    }

    auto task = findTask(taskId);
    if (!task) {
        return makeTaskNotFound(id, taskId);
    }

    auto historyLength = params.value("historyLength", 0);

    json result;
    {
        // 任务协程可能在同时改 state / history / artifacts: 取一致快照
        std::lock_guard<std::mutex> taskLock(task->mutex);
        json status = {
            {"state", taskStateToString(task->state)},
            {"timestamp", task->updatedAt               }
        };
        if (!task->statusMessage.is_null()) {
            status["message"] = task->statusMessage;
        }
        result["id"]        = task->id;
        result["contextId"] = task->contextId;
        result["status"]    = std::move(status);
        result["artifacts"] = task->artifacts;
        result["metadata"]  = task->metadata;
        if (historyLength > 0 && !task->history.empty()) {
            json hist  = json::array();
            auto start = task->history.size() > static_cast<size_t>(historyLength)
                             ? task->history.size() - historyLength
                             : 0;
            for (size_t i = start; i < task->history.size(); ++i) {
                hist.push_back(task->history[i]);
            }
            result["history"] = std::move(hist);
        }
    }

    return jsonRpcResult(id, std::move(result));
}

json A2aServer::handleListTasks(const json& id, const json& params) {
    auto contextId    = params.value("contextId", std::string{});
    auto statusFilter = params.value("status", std::string{});
    auto pageSize     = params.value("pageSize", 50);
    auto pageToken    = params.value("pageToken", std::string{});
    if (pageSize < 1) {
        pageSize = 1;
    }
    if (pageSize > 100) {
        pageSize = 100;
    }

    std::vector<json> matched;
    {
        std::lock_guard<std::mutex> lock(tasksMutex_);
        for (const auto& entry : tasks_) {
            const auto& task = entry.second;
            std::lock_guard<std::mutex> taskLock(task->mutex);
            if (!contextId.empty() && task->contextId != contextId) {
                continue;
            }
            if (!statusFilter.empty() && taskStateToString(task->state) != statusFilter) {
                continue;
            }
            json t;
            t["id"]        = task->id;
            t["contextId"] = task->contextId;
            t["status"]    = json{
                   {"state", taskStateToString(task->state)},
                   {"timestamp", task->updatedAt               }
            };
            matched.push_back(std::move(t));
        }
    }

    // tasks_ 按任务 id 升序: 上一页最后一个 id 之后的从下一页开始
    const int totalSize = static_cast<int>(matched.size());
    size_t    start     = 0;
    if (!pageToken.empty()) {
        while (start < matched.size()
               && matched[start]["id"].get<std::string>() <= pageToken) {
            ++start;
        }
    }
    const size_t take = std::min(matched.size() - start, static_cast<size_t>(pageSize));
    json         tasksArr = json::array();
    for (size_t i = start; i < start + take; ++i) {
        tasksArr.push_back(std::move(matched[i]));
    }
    std::string nextPageToken;
    if (start + take < matched.size() && !tasksArr.empty()) {
        nextPageToken = tasksArr.back()["id"].get<std::string>();
    }
    json result;
    result["tasks"]         = std::move(tasksArr);
    result["nextPageToken"] = std::move(nextPageToken);
    result["pageSize"]      = pageSize;
    result["totalSize"]     = totalSize;

    return jsonRpcResult(id, std::move(result));
}

json A2aServer::handleCancelTask(const json& id, const json& params) {
    auto taskId = params.value("id", std::string{});
    if (taskId.empty()) {
        return jsonRpcError(id, -32602, "Invalid params: id is required");
    }

    std::shared_ptr<TaskRecord> task = nullptr;
    {
        std::lock_guard<std::mutex> lock(tasksMutex_);
        auto                        it = tasks_.find(taskId);
        if (it == tasks_.end()) {
            return makeTaskNotFound(id, taskId);
        }
        task = it->second;
    }

    std::string taskContextId;
    bool        terminal = false;
    {
        std::lock_guard<std::mutex> taskLock(task->mutex);
        terminal     = isTerminalState(task->state);
        taskContextId = task->contextId;
        if (!terminal) {
            if (task->cancelToken) {
                task->cancelToken->cancel();
            }
            task->state     = A2aTaskState::Canceled;
            task->updatedAt = currentTimestamp();
        }
    }
    if (terminal) {
        return jsonRpcError(
            id,
            kA2aTaskNotCancelable,
            "Task is in terminal state and cannot be canceled"
        );
    }

    return jsonRpcResult(id, makeTask(taskId, taskContextId, A2aTaskState::Canceled));
}

// ---------------------------------------------------------------------------
// 任务执行
// ---------------------------------------------------------------------------

void A2aServer::executeTask(std::string_view taskId, std::string_view userInput) {
    auto task = findTask(taskId);
    if (!task) {
        return;
    }
    if (!agent_ || !agent_->ioCtx) {
        // 没有可用的 agent: 直接记失败, 不投递任务
        std::lock_guard<std::mutex> lock(task->mutex);
        if (!isTerminalState(task->state)) {
            task->state         = A2aTaskState::Failed;
            task->updatedAt     = currentTimestamp();
            task->statusMessage = makeMessage("ROLE_AGENT", "Error: no agent configured");
        }
        return;
    }
    {
        // 与 stop() 互斥: 已请求停止时不再接收新任务
        std::lock_guard<std::mutex> lock(taskCounter_->mutex);
        if (stopped_.load(std::memory_order_acquire)) {
            return;
        }
        ++taskCounter_->active;
    }
    asio::co_spawn(
        *agent_->ioCtx,
        runTaskAsync(
            agent_,
            task,
            std::string{userInput},
            sseState_,
            taskCounter_,
            config_.taskTimeout
        ),
        asio::detached
    );
}

asio::awaitable<void> A2aServer::runTaskAsync(
    std::shared_ptr<agentxx::agent::BaseAgent> agent,
    std::shared_ptr<TaskRecord>                task,
    std::string                                userInput,
    std::shared_ptr<SseState>                  sseState,
    std::shared_ptr<TaskCounter>               counter,
    std::chrono::seconds                       taskTimeout
) {
    // 退出时递减进行中计数 (stop() 据此等待任务收尾)
    struct ActiveGuard {
        std::shared_ptr<TaskCounter> c;

        ~ActiveGuard() {
            {
                std::lock_guard<std::mutex> lock(c->mutex);
                --c->active;
            }
            c->cv.notify_all();
        }
    } activeGuard{counter};

    auto cancelToken = task->cancelToken;
    if (!cancelToken) {
        std::lock_guard<std::mutex> lock(task->mutex);
        if (!task->cancelToken) {
            task->cancelToken = std::make_shared<neograph::graph::CancelToken>();
        }
        cancelToken = task->cancelToken;
    }
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        if (isTerminalState(task->state) || cancelToken->is_cancelled()) {
            co_return;
        }
    }

    // 任务超时: 到点仍无终态就标记失败并取消令牌 (运行中的轮次一起退出)
    auto timeoutTimer = std::make_shared<asio::steady_timer>(co_await asio::this_coro::executor);
    if (taskTimeout.count() > 0) {
        timeoutTimer->expires_after(taskTimeout);
        asio::co_spawn(
            timeoutTimer->get_executor(),
            [task, cancelToken, timer = timeoutTimer]() -> asio::awaitable<void> {
                utilxx_base::AsioErrorCode ec;
                co_await timer->async_wait(asio::redirect_error(asio::use_awaitable, ec));
                if (ec) {
                    co_return; // 任务先结束, 定时器被取消
                }
                bool markFailed = false;
                {
                    std::lock_guard<std::mutex> lock(task->mutex);
                    if (!isTerminalState(task->state)) {
                        task->state     = A2aTaskState::Failed;
                        task->updatedAt = A2aServer::currentTimestamp();
                        task->statusMessage = A2aServer::makeMessage(
                            "ROLE_AGENT",
                            "Error: task timed out"
                        );
                        markFailed = true;
                    }
                }
                if (markFailed) {
                    cancelToken->cancel();
                }
                co_return;
            },
            asio::detached
        );
    }

    const auto  sessionId = fmt::format("a2a_{}", task->id);
    std::string collected;
    bool        runOk = co_await agentxx::util::catchErrorAsync<bool>(
        [&]() -> asio::awaitable<bool> {
            std::vector<neograph::ChatMessage> msgs{
                neograph::ChatMessage{"user", userInput}
            };
            collected = co_await agent->runOverMsgsTurnAsync(
                sessionId,
                msgs,
                nullptr,
                "",
                cancelToken
            );
            co_return true;
        },
        [&](std::string errmsg) -> asio::awaitable<bool> {
            std::lock_guard<std::mutex> lock(task->mutex);
            if (!isTerminalState(task->state) && !cancelToken->is_cancelled()) {
                task->state         = A2aTaskState::Failed;
                task->updatedAt     = A2aServer::currentTimestamp();
                task->statusMessage = A2aServer::makeMessage(
                    "ROLE_AGENT",
                    std::string("Error: ") + errmsg
                );
            }
            co_return false;
        },
        [&](std::string&) -> std::optional<bool> {
            // 取消或超时的终态已由 CancelTask / 超时分支记录, 这里不覆盖
            return std::optional<bool>{false};
        },
        cancelToken
    );

    timeoutTimer->cancel();
    if (!runOk || cancelToken->is_cancelled()) {
        co_return;
    }

    // 只有任务尚未进入终态 (没有被取消 / 判超时) 时才写入结果并广播
    std::string contextId;
    bool        completed = false;
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        if (!isTerminalState(task->state)) {
            contextId = task->contextId;

            json agentMsg;
            agentMsg["messageId"] = generateId();
            agentMsg["role"]      = "ROLE_AGENT";
            agentMsg["parts"]     = json::array({makeTextPart(collected)});
            task->history.push_back(std::move(agentMsg));

            json artifact;
            artifact["artifactId"] = generateId();
            artifact["name"]       = "response";
            artifact["parts"]      = json::array({makeTextPart(collected)});
            task->artifacts.push_back(std::move(artifact));

            task->state     = A2aTaskState::Completed;
            task->updatedAt = currentTimestamp();
            completed       = true;
        }
    }
    if (!completed) {
        co_return;
    }

    json event;
    event["taskId"]    = task->id;
    event["contextId"] = contextId;
    event["status"]    = json{
        {"state",     taskStateToString(A2aTaskState::Completed)},
        {"timestamp", currentTimestamp()                        }
    };
    json sseMsg;
    sseMsg["jsonrpc"] = "2.0";
    sseMsg["id"]      = json(nullptr);
    sseMsg["result"]  = json{
        {"statusUpdate", std::move(event)}
    };
    co_await broadcastSSETo(sseState, sseMsg.dump());
}

// ---------------------------------------------------------------------------
// SSE
// ---------------------------------------------------------------------------

asio::awaitable<void> A2aServer::broadcastSSE(std::string data) {
    co_await broadcastSSETo(sseState_, std::move(data));
}

asio::awaitable<void> A2aServer::broadcastSSETo(
    const std::shared_ptr<SseState>& sseState,
    std::string                      data
) {
    if (!sseState || sseState->closed.load(std::memory_order_acquire)) {
        co_return;
    }
    // 仅在锁内拷贝客户端快照, 释放锁后再逐个 co_await 写入,
    // 避免持有 std::mutex 跨越 co_await 挂起点导致死锁
    std::vector<std::shared_ptr<SSEClient>> snapshot;
    {
        std::lock_guard<std::mutex> lock(sseState->mutex);
        snapshot = sseState->clients;
    }
    for (auto& client : snapshot) {
        if (!client->closed.load(std::memory_order_acquire) && client->writer) {
            co_await client->writer->writeEvent("message", data);
        }
    }
}

asio::awaitable<void> A2aServer::stopSSE() {
    // 锁内取走全部客户端, 锁外关闭, 避免持锁跨越 co_await
    auto sseState = sseState_;
    sseState->closed.store(true, std::memory_order_release);
    std::vector<std::shared_ptr<SSEClient>> snapshot;
    {
        std::lock_guard<std::mutex> lock(sseState->mutex);
        snapshot.swap(sseState->clients);
    }
    for (auto& client : snapshot) {
        client->closed.store(true, std::memory_order_release);
        if (client->writer) {
            co_await client->writer->close();
        }
    }
    co_return;
}

// ---------------------------------------------------------------------------
// 任务存储辅助
// ---------------------------------------------------------------------------

std::shared_ptr<A2aServer::TaskRecord> A2aServer::findTask(std::string_view taskId) {
    std::lock_guard<std::mutex> lock(tasksMutex_);
    auto                        it = tasks_.find(taskId);
    return it != tasks_.end() ? it->second : nullptr;
}

void A2aServer::updateTaskState(
    std::string_view taskId,
    A2aTaskState     state,
    const json&      statusMsg
) {
    std::lock_guard<std::mutex> lock(tasksMutex_);
    auto                        it = tasks_.find(taskId);
    if (it == tasks_.end()) {
        return;
    }
    std::lock_guard<std::mutex> taskLock(it->second->mutex);
    it->second->state     = state;
    it->second->updatedAt = currentTimestamp();
    if (!statusMsg.is_null()) {
        // 失败原因等可读说明写进任务记录, GetTask 时带出
        it->second->statusMessage = statusMsg;
    }
}

void A2aServer::pruneOldTasks() {
    if (tasks_.size() <= config_.maxTasks) {
        return;
    }
    auto excess = tasks_.size() - config_.maxTasks;
    for (auto it = tasks_.begin(); it != tasks_.end() && excess > 0;) {
        bool terminal = false;
        {
            std::lock_guard<std::mutex> taskLock(it->second->mutex);
            terminal = isTerminalState(it->second->state);
        }
        if (terminal) {
            it = tasks_.erase(it);
            --excess;
        } else {
            ++it;
        }
    }
}

// ---------------------------------------------------------------------------
// 应答辅助
// ---------------------------------------------------------------------------

void A2aServer::writeJsonResponse(
    utilxx::HttpServer::Response& resp,
    boost::beast::http::status    status,
    const json&                   body
) {
    resp.result(status);
    resp.set(boost::beast::http::field::content_type, "application/json");
    resp.body() = body.dump();
    resp.prepare_payload();
}

// ---------------------------------------------------------------------------
// 静态辅助函数
// ---------------------------------------------------------------------------

json A2aServer::jsonRpcResult(const json& id, json result) {
    json resp;
    resp["jsonrpc"] = "2.0";
    resp["id"]      = id;
    resp["result"]  = std::move(result);
    return resp;
}

json A2aServer::jsonRpcError(const json& id, int code, std::string_view msg) {
    json resp;
    resp["jsonrpc"] = "2.0";
    resp["id"]      = id;
    resp["error"]   = json{
          {"code",    code},
          {"message", msg }
    };
    return resp;
}

json A2aServer::makeTaskNotFound(const json& id, std::string_view taskId) {
    return jsonRpcError(id, kA2aTaskNotFound, fmt::format("Task not found: {}", taskId));
}

json A2aServer::makeUnsupportedOperation(const json& id, std::string_view detail) {
    return jsonRpcError(id, kA2aUnsupportedOperation, detail);
}

json A2aServer::makeVersionNotSupported(const json& id, std::string_view version) {
    return jsonRpcError(
        id,
        kA2aVersionNotSupported,
        fmt::format("A2A version not supported: {}", version)
    );
}

std::string A2aServer::generateId() {
    static std::atomic<uint64_t> counter{0};

    auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    // mt19937 不是线程安全的: 本函数会被多个 worker/请求线程并发调用, 因此每个
    // 线程一份引擎 (thread_local), 不再需要互斥量
    static thread_local std::mt19937_64 gen{[] {
        std::random_device rd;
        std::seed_seq      seq{rd(), rd(), rd(), rd(), rd(), rd(), rd(), rd()};
        return std::mt19937_64{seq};
    }()};
    std::uniform_int_distribution<uint64_t> dist;
    const uint64_t                          rnd = dist(gen);
    auto cnt = counter.fetch_add(1, std::memory_order_relaxed);

    std::ostringstream oss;
    oss << std::hex << ts << "-" << rnd << "-" << cnt;
    return oss.str();
}

std::string A2aServer::currentTimestamp() {
    auto now = std::chrono::system_clock::now();
    auto tt  = std::chrono::system_clock::to_time_t(now);
    auto ms  = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;

    return fmt::format("{:%Y-%m-%dT%H:%M:%S}.{:03d}Z", fmt::gmtime(tt), ms.count());
}

json A2aServer::makeTextPart(std::string_view text) {
    return json{
        {"text", text}
    };
}

json A2aServer::makeMessage(std::string_view role, std::string_view text) {
    json msg;
    msg["messageId"] = generateId();
    msg["role"]      = role;
    msg["parts"]     = json::array({makeTextPart(text)});
    return msg;
}

json A2aServer::makeTask(
    std::string_view id,
    std::string_view contextId,
    A2aTaskState     state,
    const json&      statusMessage
) {
    json task;
    task["id"]        = id;
    task["contextId"] = contextId;

    json status;
    status["state"]     = taskStateToString(state);
    status["timestamp"] = currentTimestamp();
    if (!statusMessage.is_null()) {
        status["message"] = statusMessage;
    }
    task["status"] = std::move(status);

    return task;
}

std::string A2aServer::extractTextFromParts(const json& parts) {
    std::string result;
    if (!parts.is_array()) {
        return result;
    }
    for (const auto& part : parts) {
        if (part.is_object() && part.contains("text") && part["text"].is_string()) {
            if (!result.empty()) {
                result += "\n";
            }
            result += part["text"].get<std::string>();
        }
    }
    return result;
}

} // namespace protocol
} // namespace agentxx
