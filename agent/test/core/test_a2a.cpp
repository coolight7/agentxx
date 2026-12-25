#include "agentxx-test/core/test_a2a.h"

#include "agentxx/protocol/a2a_client.h"
#include "agentxx/protocol/a2a_server.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/util/exception.h"
#include "agentxx-test/fixtures/llm_simulator.h"
#include "utilxx/http_client.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/executor_work_guard.hpp"
#include "asio/io_context.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/log.h"
#include <chrono>
#include <thread>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_a2a_passed = 0;
int g_a2a_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_a2a_passed
#define XX_TEST_FAILED g_a2a_failed

namespace agentxx {
namespace test {

using agentxx::protocol::A2aClient;
using agentxx::protocol::A2aServer;
using agentxx::protocol::A2aTaskState;
using agentxx::protocol::taskStateFromString;
using agentxx::protocol::taskStateToString;
using json = utilxx_base::Json;

// ---------------------------------------------------------------------------
// 单元测试: 数据模型辅助
// ---------------------------------------------------------------------------

static void test_task_state_conversion() {
    XX_TEST_EXPECT_EQ(taskStateToString(A2aTaskState::Submitted), "TASK_STATE_SUBMITTED");
    XX_TEST_EXPECT_EQ(taskStateToString(A2aTaskState::Working), "TASK_STATE_WORKING");
    XX_TEST_EXPECT_EQ(taskStateToString(A2aTaskState::Completed), "TASK_STATE_COMPLETED");
    XX_TEST_EXPECT_EQ(taskStateToString(A2aTaskState::Failed), "TASK_STATE_FAILED");
    XX_TEST_EXPECT_EQ(taskStateToString(A2aTaskState::Canceled), "TASK_STATE_CANCELED");
    XX_TEST_EXPECT_EQ(taskStateToString(A2aTaskState::InputRequired), "TASK_STATE_INPUT_REQUIRED");
    XX_TEST_EXPECT_EQ(taskStateToString(A2aTaskState::Rejected), "TASK_STATE_REJECTED");
    XX_TEST_EXPECT_EQ(taskStateToString(A2aTaskState::AuthRequired), "TASK_STATE_AUTH_REQUIRED");
    XX_TEST_EXPECT_EQ(taskStateToString(A2aTaskState::Unspecified), "TASK_STATE_UNSPECIFIED");

    XX_TEST_EXPECT_TRUE(taskStateFromString("TASK_STATE_SUBMITTED") == A2aTaskState::Submitted);
    XX_TEST_EXPECT_TRUE(taskStateFromString("TASK_STATE_WORKING") == A2aTaskState::Working);
    XX_TEST_EXPECT_TRUE(taskStateFromString("TASK_STATE_COMPLETED") == A2aTaskState::Completed);
    XX_TEST_EXPECT_TRUE(taskStateFromString("TASK_STATE_FAILED") == A2aTaskState::Failed);
    XX_TEST_EXPECT_TRUE(taskStateFromString("TASK_STATE_CANCELED") == A2aTaskState::Canceled);
    XX_TEST_EXPECT_TRUE(
        taskStateFromString("TASK_STATE_INPUT_REQUIRED") == A2aTaskState::InputRequired
    );
    XX_TEST_EXPECT_TRUE(taskStateFromString("TASK_STATE_REJECTED") == A2aTaskState::Rejected);
    XX_TEST_EXPECT_TRUE(
        taskStateFromString("TASK_STATE_AUTH_REQUIRED") == A2aTaskState::AuthRequired
    );
    XX_TEST_EXPECT_TRUE(taskStateFromString("invalid") == A2aTaskState::Unspecified);
    XX_TEST_EXPECT_TRUE(taskStateFromString("") == A2aTaskState::Unspecified);
}

static void test_terminal_state() {
    using agentxx::protocol::isTerminalState;
    XX_TEST_EXPECT_TRUE(isTerminalState(A2aTaskState::Completed));
    XX_TEST_EXPECT_TRUE(isTerminalState(A2aTaskState::Failed));
    XX_TEST_EXPECT_TRUE(isTerminalState(A2aTaskState::Canceled));
    XX_TEST_EXPECT_TRUE(isTerminalState(A2aTaskState::Rejected));
    XX_TEST_EXPECT_FALSE(isTerminalState(A2aTaskState::Submitted));
    XX_TEST_EXPECT_FALSE(isTerminalState(A2aTaskState::Working));
    XX_TEST_EXPECT_FALSE(isTerminalState(A2aTaskState::InputRequired));
    XX_TEST_EXPECT_FALSE(isTerminalState(A2aTaskState::AuthRequired));
    XX_TEST_EXPECT_FALSE(isTerminalState(A2aTaskState::Unspecified));
}

static void test_json_rpc_helpers() {
    auto result = A2aServer::jsonRpcResult(
        json(1),
        json{
            {"key", "value"}
    }
    );
    XX_TEST_EXPECT_EQ(result["jsonrpc"].get<std::string>(), "2.0");
    XX_TEST_EXPECT_EQ(result["id"].get<int>(), 1);
    XX_TEST_EXPECT_TRUE(result.contains("result"));
    XX_TEST_EXPECT_EQ(result["result"]["key"].get<std::string>(), "value");

    auto err = A2aServer::jsonRpcError(json(2), -32601, "Method not found");
    XX_TEST_EXPECT_EQ(err["jsonrpc"].get<std::string>(), "2.0");
    XX_TEST_EXPECT_EQ(err["id"].get<int>(), 2);
    XX_TEST_EXPECT_TRUE(err.contains("error"));
    XX_TEST_EXPECT_EQ(err["error"]["code"].get<int>(), -32601);
    XX_TEST_EXPECT_EQ(err["error"]["message"].get<std::string>(), "Method not found");
}

static void test_make_text_part() {
    auto part = A2aServer::makeTextPart("hello");
    XX_TEST_EXPECT_TRUE(part.contains("text"));
    XX_TEST_EXPECT_EQ(part["text"].get<std::string>(), "hello");
}

static void test_make_message() {
    auto msg = A2aServer::makeMessage("ROLE_AGENT", "response text");
    XX_TEST_EXPECT_TRUE(msg.contains("messageId"));
    XX_TEST_EXPECT_EQ(msg["role"].get<std::string>(), "ROLE_AGENT");
    XX_TEST_EXPECT_TRUE(msg["parts"].is_array());
    XX_TEST_EXPECT_EQ(msg["parts"][0]["text"].get<std::string>(), "response text");
}

static void test_make_task() {
    auto task = A2aServer::makeTask("task-1", "ctx-1", A2aTaskState::Working);
    XX_TEST_EXPECT_EQ(task["id"].get<std::string>(), "task-1");
    XX_TEST_EXPECT_EQ(task["contextId"].get<std::string>(), "ctx-1");
    XX_TEST_EXPECT_TRUE(task.contains("status"));
    XX_TEST_EXPECT_EQ(task["status"]["state"].get<std::string>(), "TASK_STATE_WORKING");
    XX_TEST_EXPECT_TRUE(task["status"].contains("timestamp"));
}

static void test_extract_text_from_parts() {
    json parts = json::array({
        json{{"text", "hello"}},
        json{{"text", "world"}},
        json{{"data", json{{"key", "val"}}}},
    });
    auto text  = A2aServer::extractTextFromParts(parts);
    XX_TEST_EXPECT_EQ(text, "hello\nworld");

    json emptyParts = json::array();
    XX_TEST_EXPECT_EQ(A2aServer::extractTextFromParts(emptyParts), "");

    json nonArray = json("not array");
    XX_TEST_EXPECT_EQ(A2aServer::extractTextFromParts(nonArray), "");
}

static void test_generate_id() {
    auto id1 = A2aServer::generateId();
    auto id2 = A2aServer::generateId();
    XX_TEST_EXPECT_FALSE(id1.empty());
    XX_TEST_EXPECT_FALSE(id2.empty());
    XX_TEST_EXPECT_TRUE(id1 != id2);
}

static void test_current_timestamp() {
    auto ts = A2aServer::currentTimestamp();
    XX_TEST_EXPECT_FALSE(ts.empty());
    XX_TEST_EXPECT_TRUE(ts.size() >= 20);
    XX_TEST_EXPECT_TRUE(ts.back() == 'Z');
    XX_TEST_EXPECT_TRUE(ts.find('T') != std::string::npos);
}

static void test_error_helpers() {
    auto notFound = A2aServer::makeTaskNotFound(json(1), "task-xyz");
    XX_TEST_EXPECT_EQ(notFound["error"]["code"].get<int>(), -32001);
    XX_TEST_EXPECT_TRUE(
        notFound["error"]["message"].get<std::string>().find("task-xyz") != std::string::npos
    );

    auto unsupported = A2aServer::makeUnsupportedOperation(json(2), "not supported");
    XX_TEST_EXPECT_EQ(unsupported["error"]["code"].get<int>(), -32004);

    auto versionErr = A2aServer::makeVersionNotSupported(json(3), "0.5");
    XX_TEST_EXPECT_EQ(versionErr["error"]["code"].get<int>(), -32009);
    XX_TEST_EXPECT_TRUE(
        versionErr["error"]["message"].get<std::string>().find("0.5") != std::string::npos
    );
}

// ---------------------------------------------------------------------------
// 客户端辅助函数测试
// ---------------------------------------------------------------------------

static void test_client_build_text_message() {
    auto msg = A2aClient::buildTextMessage("hello agent");
    XX_TEST_EXPECT_EQ(msg["role"].get<std::string>(), "ROLE_USER");
    XX_TEST_EXPECT_TRUE(msg["parts"].is_array());
    XX_TEST_EXPECT_EQ(msg["parts"][0]["text"].get<std::string>(), "hello agent");
    XX_TEST_EXPECT_FALSE(msg.contains("taskId"));
    XX_TEST_EXPECT_FALSE(msg.contains("contextId"));

    auto msgWithIds = A2aClient::buildTextMessage("hi", "task-1", "ctx-1");
    XX_TEST_EXPECT_EQ(msgWithIds["taskId"].get<std::string>(), "task-1");
    XX_TEST_EXPECT_EQ(msgWithIds["contextId"].get<std::string>(), "ctx-1");
}

static void test_client_extract_helpers() {
    json sendResult;
    sendResult["task"]["id"] = "task-123";
    XX_TEST_EXPECT_EQ(A2aClient::extractTaskId(sendResult), "task-123");

    json noTask = json::object();
    XX_TEST_EXPECT_EQ(A2aClient::extractTaskId(noTask), "");

    json task;
    task["status"]["state"] = "TASK_STATE_COMPLETED";
    XX_TEST_EXPECT_EQ(A2aClient::extractTaskState(task), "TASK_STATE_COMPLETED");

    json noStatus = json::object();
    XX_TEST_EXPECT_EQ(A2aClient::extractTaskState(noStatus), "TASK_STATE_UNSPECIFIED");

    json taskWithArtifacts;
    taskWithArtifacts["artifacts"] = json::array({
        json{{"artifactId", "a1"}, {"parts", json::array({json{{"text", "result text"}}})}},
    });
    XX_TEST_EXPECT_EQ(A2aClient::extractArtifactText(taskWithArtifacts), "result text");

    json noArtifacts = json::object();
    XX_TEST_EXPECT_EQ(A2aClient::extractArtifactText(noArtifacts), "");
}

// ---------------------------------------------------------------------------
// 集成测试: A2A 服务器 + 客户端走 HTTP
// ---------------------------------------------------------------------------

static uint16_t startServerThread(A2aServer& server, std::thread& th) {
    th = std::thread([&server]() {
        try {
            server.start();
        } catch (const std::exception& e) {
            TEST_FAIL << "a2a server thread threw: " << e.what() << std::endl;
            ++g_a2a_failed;
        } catch (...) {
            TEST_FAIL << "a2a server thread threw unknown exception" << std::endl;
            ++g_a2a_failed;
        }
    });
    // 等待端口就绪最多 10 秒; 超时记失败, 不再无限等待
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (server.port() == 0 && !server.isStopped()
           && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (server.port() == 0 && !server.isStopped()) {
        ++g_a2a_failed;
        TEST_FAIL << "a2a server did not start within 10s" << std::endl;
    }
    return server.port();
}

/// 等任务进入终态 (不再处于 WORKING / SUBMITTED); 超时记一条失败并返回 false
///
/// 原先前用固定 200ms 假定执行线程已收尾, 机器忙时任务还在跑就会被后续断言误判
static asio::awaitable<bool> waitTaskTerminal(
    A2aClient&       client,
    std::string_view taskId,
    int64_t          timeoutMs = 5000
) {
    using agentxx::protocol::isTerminalState;
    using agentxx::protocol::taskStateFromString;
    const auto  deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
    std::string lastState;
    while (std::chrono::steady_clock::now() < deadline) {
        auto result = co_await client.getTask(taskId);
        if (result.has_value()) {
            lastState = A2aClient::extractTaskState(result.value());
            if (isTerminalState(taskStateFromString(lastState))) {
                co_return true;
            }
        }
        co_await asio::steady_timer(
            co_await asio::this_coro::executor,
            std::chrono::milliseconds(20)
        )
            .async_wait(asio::use_awaitable);
    }
    TEST_FAIL << "a2a task " << taskId << " stayed in " << lastState << " for " << timeoutMs
              << "ms" << std::endl;
    ++g_a2a_failed;
    co_return false;
}

static asio::awaitable<void> test_a2a_server_integration() {
    A2aServer::Config cfg;
    cfg.httpConfig.address = "127.0.0.1";
    cfg.httpConfig.port    = 0;
    cfg.serverName         = "test-a2a-agent";
    cfg.description        = "Test A2A Agent";
    cfg.skills             = {
        {"echo", "Echo Skill", "Echoes input back", {"echo", "test"}, {"say hello"}},
    };

    A2aServer   server(nullptr, std::move(cfg));
    std::thread serverThread;
    auto        port = startServerThread(server, serverThread);
    XX_TEST_EXPECT_TRUE(port > 0);

    auto baseUrl = "http://127.0.0.1:" + std::to_string(port);

    A2aClient::Config clientCfg;
    clientCfg.baseUrl = baseUrl;
    A2aClient client(std::move(clientCfg));

    // --- Agent Card 端点 ---
    {
        auto cardResult = co_await client.fetchAgentCard();
        XX_TEST_EXPECT_TRUE(cardResult.has_value());
        if (cardResult.has_value()) {
            auto& card = cardResult.value();
            XX_TEST_EXPECT_EQ(card["name"].get<std::string>(), "test-a2a-agent");
            XX_TEST_EXPECT_EQ(card["description"].get<std::string>(), "Test A2A Agent");
            XX_TEST_EXPECT_TRUE(card.contains("supportedInterfaces"));
            XX_TEST_EXPECT_TRUE(card["supportedInterfaces"].is_array());
            XX_TEST_EXPECT_TRUE(card["supportedInterfaces"].size() > 0);
            XX_TEST_EXPECT_EQ(
                card["supportedInterfaces"][0]["protocolBinding"].get<std::string>(),
                "JSONRPC"
            );
            XX_TEST_EXPECT_EQ(
                card["supportedInterfaces"][0]["protocolVersion"].get<std::string>(),
                "1.0"
            );
            XX_TEST_EXPECT_TRUE(card.contains("capabilities"));
            XX_TEST_EXPECT_TRUE(card["capabilities"]["streaming"].get<bool>());
            XX_TEST_EXPECT_TRUE(card.contains("skills"));
            XX_TEST_EXPECT_TRUE(card["skills"].is_array());
            XX_TEST_EXPECT_EQ(card["skills"].size(), size_t(1));
            XX_TEST_EXPECT_EQ(card["skills"][0]["id"].get<std::string>(), "echo");
            XX_TEST_EXPECT_TRUE(card.contains("defaultInputModes"));
            XX_TEST_EXPECT_TRUE(card.contains("defaultOutputModes"));
        }
    }

    // --- JSON-RPC: 方法不存在 ---
    {
        auto result = co_await client.rpcCall("NonExistentMethod", json::object());
        XX_TEST_EXPECT_FALSE(result.has_value());
        if (!result.has_value()) {
            XX_TEST_EXPECT_TRUE(result.error().find("-32601") != std::string::npos);
        }
    }

    // --- JSON-RPC: 请求非法 (没有 message) ---
    {
        auto result = co_await client.rpcCall("SendMessage", json::object());
        XX_TEST_EXPECT_FALSE(result.has_value());
        if (!result.has_value()) {
            XX_TEST_EXPECT_TRUE(result.error().find("-32602") != std::string::npos);
        }
    }

    // --- GetTask: 任务不存在 ---
    {
        auto result = co_await client.getTask("nonexistent-task");
        XX_TEST_EXPECT_FALSE(result.has_value());
        if (!result.has_value()) {
            XX_TEST_EXPECT_TRUE(result.error().find("-32001") != std::string::npos);
        }
    }

    // --- CancelTask: 任务不存在 ---
    {
        auto result = co_await client.cancelTask("nonexistent-task");
        XX_TEST_EXPECT_FALSE(result.has_value());
        if (!result.has_value()) {
            XX_TEST_EXPECT_TRUE(result.error().find("-32001") != std::string::npos);
        }
    }

    // --- ListTasks: 空结果 ---
    {
        auto result = co_await client.listTasks();
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            auto& r = result.value();
            XX_TEST_EXPECT_TRUE(r.contains("tasks"));
            XX_TEST_EXPECT_TRUE(r["tasks"].is_array());
            XX_TEST_EXPECT_EQ(r["totalSize"].get<int>(), 0);
        }
    }

    // --- SendMessage: 缺少 parts ---
    {
        json params;
        params["message"] = json{
            {"role", "ROLE_USER"}
        };
        auto result = co_await client.rpcCall("SendMessage", std::move(params));
        XX_TEST_EXPECT_FALSE(result.has_value());
    }

    // --- SendMessage: role 不对 ---
    {
        json params;
        params["message"] = json{
            {"role",  "ROLE_AGENT"                          },
            {"parts", json::array({json{{"text", "hello"}}})},
        };
        auto result = co_await client.rpcCall("SendMessage", std::move(params));
        XX_TEST_EXPECT_FALSE(result.has_value());
    }

    // --- 版本协商: 不支持的版本 ---
    {
        auto              url = baseUrl + "/a2a";
        utilxx::HeaderMap headers;
        headers.set("A2A-Version", "99.0");
        json request;
        request["jsonrpc"] = "2.0";
        request["id"]      = 1;
        request["method"]  = "GetTask";
        request["params"]  = json{
             {"id", "x"}
        };

        auto resp = co_await utilxx::HttpClient::postAsync(
            url,
            request.dump(),
            "application/json",
            headers,
            utilxx::RequestConfig{}
        );
        XX_TEST_EXPECT_TRUE(resp.has_value());
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp->status, 400);
            auto body = resp->bodyJson();
            XX_TEST_EXPECT_TRUE(body.has_value());
            if (body.has_value()) {
                XX_TEST_EXPECT_TRUE(body->contains("error"));
                XX_TEST_EXPECT_EQ((*body)["error"]["code"].get<int>(), -32009);
            }
        }
    }

    // --- 版本协商: 合法版本 0.3 ---
    {
        auto              url = baseUrl + "/a2a";
        utilxx::HeaderMap headers;
        headers.set("A2A-Version", "0.3");
        json request;
        request["jsonrpc"] = "2.0";
        request["id"]      = 1;
        request["method"]  = "ListTasks";
        request["params"]  = json::object();

        auto resp = co_await utilxx::HttpClient::postAsync(
            url,
            request.dump(),
            "application/json",
            headers,
            utilxx::RequestConfig{}
        );
        XX_TEST_EXPECT_TRUE(resp.has_value());
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp->status, 200);
            auto body = resp->bodyJson();
            XX_TEST_EXPECT_TRUE(body.has_value());
            if (body.has_value()) {
                XX_TEST_EXPECT_TRUE(body->contains("result"));
            }
        }
    }

    // --- 非法 JSON 正文 ---
    {
        auto url  = baseUrl + "/a2a";
        auto resp = co_await utilxx::HttpClient::postAsync(
            url,
            std::string_view("not valid json{{{"),
            "application/json",
            utilxx::HeaderMap{},
            utilxx::RequestConfig{}
        );
        XX_TEST_EXPECT_TRUE(resp.has_value());
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp->status, 200);
            auto body = resp->bodyJson();
            XX_TEST_EXPECT_TRUE(body.has_value());
            if (body.has_value()) {
                XX_TEST_EXPECT_TRUE(body->contains("error"));
                XX_TEST_EXPECT_EQ((*body)["error"]["code"].get<int>(), -32700);
            }
        }
    }

    // --- jsonrpc 版本不合法 ---
    {
        auto url = baseUrl + "/a2a";
        json request;
        request["jsonrpc"] = "1.0";
        request["id"]      = 1;
        request["method"]  = "ListTasks";
        request["params"]  = json::object();

        auto resp = co_await utilxx::HttpClient::postAsync(
            url,
            request.dump(),
            "application/json",
            utilxx::HeaderMap{},
            utilxx::RequestConfig{}
        );
        XX_TEST_EXPECT_TRUE(resp.has_value());
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp->status, 200);
            auto body = resp->bodyJson();
            XX_TEST_EXPECT_TRUE(body.has_value());
            if (body.has_value()) {
                XX_TEST_EXPECT_TRUE(body->contains("error"));
                XX_TEST_EXPECT_EQ((*body)["error"]["code"].get<int>(), -32600);
            }
        }
    }

    // --- GetTask: 缺少 id 参数 ---
    {
        auto result = co_await client.rpcCall("GetTask", json::object());
        XX_TEST_EXPECT_FALSE(result.has_value());
        if (!result.has_value()) {
            XX_TEST_EXPECT_TRUE(result.error().find("-32602") != std::string::npos);
        }
    }

    // --- CancelTask: 缺少 id 参数 ---
    {
        auto result = co_await client.rpcCall("CancelTask", json::object());
        XX_TEST_EXPECT_FALSE(result.has_value());
        if (!result.has_value()) {
            XX_TEST_EXPECT_TRUE(result.error().find("-32602") != std::string::npos);
        }
    }

    co_await server.stop();
    serverThread.join();
    co_return;
}

// ---------------------------------------------------------------------------
// 测试: SendMessage 创建任务 (没有 BaseAgent 时任务停在 Working)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_a2a_send_message_creates_task() {
    A2aServer::Config cfg;
    cfg.httpConfig.address = "127.0.0.1";
    cfg.httpConfig.port    = 0;
    cfg.serverName         = "task-test-agent";

    A2aServer   server(nullptr, std::move(cfg));
    std::thread serverThread;
    auto        port = startServerThread(server, serverThread);

    auto              baseUrl = "http://127.0.0.1:" + std::to_string(port);
    A2aClient::Config clientCfg;
    clientCfg.baseUrl = baseUrl;
    A2aClient client(std::move(clientCfg));

    // SendMessage 应创建任务 (没有 BaseAgent 时执行会失败,
    // 但任务记录应当存在)
    auto sendResult = co_await client.sendMessage("hello world");
    XX_TEST_EXPECT_TRUE(sendResult.has_value());
    std::string taskId;
    if (sendResult.has_value()) {
        taskId = A2aClient::extractTaskId(sendResult.value());
        XX_TEST_EXPECT_FALSE(taskId.empty());
        auto state = A2aClient::extractTaskState(sendResult.value()["task"]);
        XX_TEST_EXPECT_TRUE(state == "TASK_STATE_WORKING" || state == "TASK_STATE_SUBMITTED");
    }

    // 等执行线程收尾 (没有 BaseAgent 所以会失败); 靠轮询状态而不是固定等待
    if (!taskId.empty()) {
        XX_TEST_EXPECT_TRUE(co_await waitTaskTerminal(client, taskId));
    }

    // GetTask 应能查到该任务
    if (!taskId.empty()) {
        auto getResult = co_await client.getTask(taskId);
        XX_TEST_EXPECT_TRUE(getResult.has_value());
        if (getResult.has_value()) {
            auto& task = getResult.value();
            XX_TEST_EXPECT_EQ(task["id"].get<std::string>(), taskId);
            XX_TEST_EXPECT_TRUE(task.contains("contextId"));
            XX_TEST_EXPECT_TRUE(task.contains("status"));
            // 失败任务带上可读原因
            if (A2aClient::extractTaskState(task) == "TASK_STATE_FAILED") {
                XX_TEST_EXPECT_TRUE(task["status"].contains("message"));
            }
        }
    }

    // ListTasks 应包含该任务
    {
        auto listResult = co_await client.listTasks();
        XX_TEST_EXPECT_TRUE(listResult.has_value());
        if (listResult.has_value()) {
            XX_TEST_EXPECT_TRUE(listResult.value()["totalSize"].get<int>() >= 1);
        }
    }

    co_await server.stop();
    serverThread.join();
    co_return;
}

// ---------------------------------------------------------------------------
// 测试: 对终态任务调 CancelTask 返回错误
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_a2a_cancel_terminal_task() {
    A2aServer::Config cfg;
    cfg.httpConfig.address = "127.0.0.1";
    cfg.httpConfig.port    = 0;

    A2aServer   server(nullptr, std::move(cfg));
    std::thread serverThread;
    auto        port = startServerThread(server, serverThread);

    auto              baseUrl = "http://127.0.0.1:" + std::to_string(port);
    A2aClient::Config clientCfg;
    clientCfg.baseUrl = baseUrl;
    A2aClient client(std::move(clientCfg));

    // Create a task
    auto sendResult = co_await client.sendMessage("test cancel");
    XX_TEST_EXPECT_TRUE(sendResult.has_value());
    std::string taskId;
    if (sendResult.has_value()) {
        taskId = A2aClient::extractTaskId(sendResult.value());
    }

    // 等执行结束 (没有 BaseAgent 所以会失败, 任务进入终态)
    if (!taskId.empty()) {
        XX_TEST_EXPECT_TRUE(co_await waitTaskTerminal(client, taskId));
    }

    // 终态下取消应失败
    if (!taskId.empty()) {
        auto cancelResult = co_await client.cancelTask(taskId);
        XX_TEST_EXPECT_FALSE(cancelResult.has_value());
        if (!cancelResult.has_value()) {
            XX_TEST_EXPECT_TRUE(cancelResult.error().find("-32002") != std::string::npos);
        }
    }

    co_await server.stop();
    serverThread.join();
    co_return;
}

// ---------------------------------------------------------------------------
// 测试: 带过滤条件的 ListTasks
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_a2a_list_tasks_filters() {
    A2aServer::Config cfg;
    cfg.httpConfig.address = "127.0.0.1";
    cfg.httpConfig.port    = 0;

    A2aServer   server(nullptr, std::move(cfg));
    std::thread serverThread;
    auto        port = startServerThread(server, serverThread);

    auto              baseUrl = "http://127.0.0.1:" + std::to_string(port);
    A2aClient::Config clientCfg;
    clientCfg.baseUrl = baseUrl;
    A2aClient client(std::move(clientCfg));

    // 创建带指定上下文的多个任务
    auto sendResult = co_await client.sendMessage("task in context", "", "ctx-filter-test");
    XX_TEST_EXPECT_TRUE(sendResult.has_value());
    std::string taskId;
    if (sendResult.has_value()) {
        taskId = A2aClient::extractTaskId(sendResult.value());
    }

    // 等执行结束 (按状态轮询, 不假定固定耗时)
    if (!taskId.empty()) {
        XX_TEST_EXPECT_TRUE(co_await waitTaskTerminal(client, taskId));
    }

    // 按 contextId 过滤
    {
        auto result = co_await client.listTasks("ctx-filter-test");
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            XX_TEST_EXPECT_TRUE(result.value()["totalSize"].get<int>() >= 1);
        }
    }

    // 按不存在的 context 过滤
    {
        auto result = co_await client.listTasks("nonexistent-context");
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            XX_TEST_EXPECT_EQ(result.value()["totalSize"].get<int>(), 0);
        }
    }

    // 按 status 过滤
    {
        auto result = co_await client.listTasks("", "TASK_STATE_FAILED");
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            XX_TEST_EXPECT_TRUE(result.value()["totalSize"].get<int>() >= 1);
        }
    }

    co_await server.stop();
    serverThread.join();
    co_return;
}

// ---------------------------------------------------------------------------
// 测试: ListTasks 分页 (pageSize 截断 + nextPageToken)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_a2a_list_tasks_pagination() {
    A2aServer::Config cfg;
    cfg.httpConfig.address = "127.0.0.1";
    cfg.httpConfig.port    = 0;

    A2aServer   server(nullptr, std::move(cfg));
    std::thread serverThread;
    auto        port = startServerThread(server, serverThread);

    auto              baseUrl = "http://127.0.0.1:" + std::to_string(port);
    A2aClient::Config clientCfg;
    clientCfg.baseUrl = baseUrl;
    A2aClient client(std::move(clientCfg));

    std::vector<std::string> taskIds;
    for (int i = 0; i < 3; ++i) {
        auto sendResult = co_await client.sendMessage("page task");
        XX_TEST_EXPECT_TRUE(sendResult.has_value());
        if (sendResult.has_value()) {
            taskIds.push_back(A2aClient::extractTaskId(sendResult.value()));
        }
    }
    // 等三个任务都进终态 (按状态轮询, 不假定固定耗时)
    for (const auto& taskId : taskIds) {
        if (!taskId.empty()) {
            XX_TEST_EXPECT_TRUE(co_await waitTaskTerminal(client, taskId));
        }
    }

    std::string token;
    {
        auto page1 = co_await client.listTasks("", "", 2);
        XX_TEST_EXPECT_TRUE(page1.has_value());
        if (page1.has_value()) {
            XX_TEST_EXPECT_EQ(page1.value()["tasks"].size(), size_t{2});
            XX_TEST_EXPECT_EQ(page1.value()["totalSize"].get<int>(), 3);
            token = page1.value()["nextPageToken"].get<std::string>();
            XX_TEST_EXPECT_FALSE(token.empty());
        }
    }
    if (!token.empty()) {
        auto page2 = co_await client.listTasks("", "", 2, token);
        XX_TEST_EXPECT_TRUE(page2.has_value());
        if (page2.has_value()) {
            XX_TEST_EXPECT_EQ(page2.value()["tasks"].size(), size_t{1});
            XX_TEST_EXPECT_TRUE(page2.value()["nextPageToken"].get<std::string>().empty());
        }
    }

    co_await server.stop();
    serverThread.join();
    co_return;
}

// ---------------------------------------------------------------------------
// 测试: Agent Card 结构校验
// ---------------------------------------------------------------------------

static void test_agent_card_structure() {
    A2aServer::Config cfg;
    cfg.httpConfig.address = "127.0.0.1";
    cfg.httpConfig.port    = 0;
    cfg.serverName         = "card-test";
    cfg.description        = "Card structure test";
    cfg.serverVersion      = "2.0.0";
    cfg.inputModes         = {"text/plain", "application/json"};
    cfg.outputModes        = {"text/plain"};
    cfg.skills             = {
        {"skill-1", "Skill One", "First skill",  {"tag1", "tag2"}, {"example1"}},
        {"skill-2", "Skill Two", "Second skill", {"tag3"},         {}          },
    };

    A2aServer server(nullptr, std::move(cfg));
    auto      card = server.agentCard();

    XX_TEST_EXPECT_EQ(card["name"].get<std::string>(), "card-test");
    XX_TEST_EXPECT_EQ(card["description"].get<std::string>(), "Card structure test");
    XX_TEST_EXPECT_EQ(card["version"].get<std::string>(), "2.0.0");
    XX_TEST_EXPECT_TRUE(card["supportedInterfaces"].is_array());
    XX_TEST_EXPECT_TRUE(card["supportedInterfaces"].size() >= 1);
    XX_TEST_EXPECT_TRUE(card["defaultInputModes"].is_array());
    XX_TEST_EXPECT_EQ(card["defaultInputModes"].size(), size_t(2));
    XX_TEST_EXPECT_TRUE(card["defaultOutputModes"].is_array());
    XX_TEST_EXPECT_EQ(card["defaultOutputModes"].size(), size_t(1));
    XX_TEST_EXPECT_TRUE(card["skills"].is_array());
    XX_TEST_EXPECT_EQ(card["skills"].size(), size_t(2));
    XX_TEST_EXPECT_EQ(card["skills"][0]["id"].get<std::string>(), "skill-1");
    XX_TEST_EXPECT_EQ(card["skills"][0]["tags"].size(), size_t(2));
    XX_TEST_EXPECT_TRUE(card["skills"][0].contains("examples"));
    XX_TEST_EXPECT_FALSE(card["skills"][1].contains("examples"));
    XX_TEST_EXPECT_TRUE(card.contains("capabilities"));
    XX_TEST_EXPECT_TRUE(card["capabilities"]["streaming"].get<bool>());
}

// ---------------------------------------------------------------------------
// 测试: 向已处于终态的任务发 SendMessage
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_a2a_send_to_terminal_task() {
    A2aServer::Config cfg;
    cfg.httpConfig.address = "127.0.0.1";
    cfg.httpConfig.port    = 0;

    A2aServer   server(nullptr, std::move(cfg));
    std::thread serverThread;
    auto        port = startServerThread(server, serverThread);

    auto              baseUrl = "http://127.0.0.1:" + std::to_string(port);
    A2aClient::Config clientCfg;
    clientCfg.baseUrl = baseUrl;
    A2aClient client(std::move(clientCfg));

    // 创建任务并等它进入终态
    auto sendResult = co_await client.sendMessage("first message");
    XX_TEST_EXPECT_TRUE(sendResult.has_value());
    std::string taskId;
    if (sendResult.has_value()) {
        taskId = A2aClient::extractTaskId(sendResult.value());
    }

    if (!taskId.empty()) {
        XX_TEST_EXPECT_TRUE(co_await waitTaskTerminal(client, taskId));
    }

    // 再往同一个任务发一条消息 (任务已是终态, 应失败)
    if (!taskId.empty()) {
        auto result = co_await client.sendMessage("second message", taskId);
        XX_TEST_EXPECT_FALSE(result.has_value());
        if (!result.has_value()) {
            XX_TEST_EXPECT_TRUE(result.error().find("-32004") != std::string::npos);
        }
    }

    co_await server.stop();
    serverThread.join();
    co_return;
}

// ---------------------------------------------------------------------------
// 测试: 带 historyLength 的 GetTask
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_a2a_get_task_history() {
    A2aServer::Config cfg;
    cfg.httpConfig.address = "127.0.0.1";
    cfg.httpConfig.port    = 0;

    A2aServer   server(nullptr, std::move(cfg));
    std::thread serverThread;
    auto        port = startServerThread(server, serverThread);

    auto              baseUrl = "http://127.0.0.1:" + std::to_string(port);
    A2aClient::Config clientCfg;
    clientCfg.baseUrl = baseUrl;
    A2aClient client(std::move(clientCfg));

    auto sendResult = co_await client.sendMessage("history test");
    XX_TEST_EXPECT_TRUE(sendResult.has_value());
    std::string taskId;
    if (sendResult.has_value()) {
        taskId = A2aClient::extractTaskId(sendResult.value());
    }

    if (!taskId.empty()) {
        XX_TEST_EXPECT_TRUE(co_await waitTaskTerminal(client, taskId));
    }

    if (!taskId.empty()) {
        // 带历史记录查一次
        auto result = co_await client.getTask(taskId, 10);
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            auto& task = result.value();
            XX_TEST_EXPECT_TRUE(task.contains("history"));
            XX_TEST_EXPECT_TRUE(task["history"].is_array());
            XX_TEST_EXPECT_TRUE(task["history"].size() >= 1);
            // 第一条消息应来自用户
            XX_TEST_EXPECT_EQ(task["history"][0]["role"].get<std::string>(), "ROLE_USER");
        }

        // 不带历史记录查一次 (historyLength=0)
        auto result2 = co_await client.getTask(taskId, 0);
        XX_TEST_EXPECT_TRUE(result2.has_value());
        if (result2.has_value()) {
            XX_TEST_EXPECT_FALSE(result2.value().contains("history"));
        }
    }

    co_await server.stop();
    serverThread.join();
    co_return;
}

// ---------------------------------------------------------------------------
// 测试: 真实 agent 执行任务 (完成) 与 CancelTask 中断运行中的轮次
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_a2a_task_run_and_cancel() {
    auto sim = startDaSimServer();

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = "http://127.0.0.1:" + std::to_string(sim.port);
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";
    daSimSetResponseContent("a2a reply");
    daSimSetDelayMs(0);

    auto agent      = std::make_shared<agentxx::agent::CodeAgent>(cfg);
    auto agentGuard
        = std::make_shared<asio::executor_work_guard<asio::io_context::executor_type>>(
            asio::make_work_guard(*agent->ioCtx)
        );
    std::thread agentThread([agent]() {
        agent->ioCtx->run();
    });
    co_await asio::co_spawn(*agent->ioCtx, agent->init(), asio::use_awaitable);

    A2aServer::Config serverCfg;
    serverCfg.httpConfig.address = "127.0.0.1";
    serverCfg.httpConfig.port    = 0;
    A2aServer   server(agent, std::move(serverCfg));
    std::thread serverThread;
    auto        port = startServerThread(server, serverThread);
    XX_TEST_EXPECT_TRUE(port > 0);

    A2aClient::Config clientCfg;
    clientCfg.baseUrl = "http://127.0.0.1:" + std::to_string(port);
    A2aClient client(std::move(clientCfg));

    // --- 正常完成: 轮次在 agent io 线程上跑完, 产物写入任务记录 ---
    {
        auto sendResult = co_await client.sendMessage("hello a2a");
        XX_TEST_EXPECT_TRUE(sendResult.has_value());
        std::string taskId;
        if (sendResult.has_value()) {
            taskId = A2aClient::extractTaskId(sendResult.value());
            // 响应是对已受理任务的快照 (执行前取): 任务处于运行中
            XX_TEST_EXPECT_EQ(
                A2aClient::extractTaskState(sendResult.value()["task"]),
                std::string{"TASK_STATE_WORKING"}
            );
        }

        json task;
        for (int i = 0; i < 500 && !taskId.empty(); ++i) {
            auto r = co_await client.getTask(taskId);
            if (r.has_value()) {
                task = r.value();
                if (A2aClient::extractTaskState(task) == "TASK_STATE_COMPLETED") {
                    break;
                }
            }
            co_await asio::steady_timer(
                co_await asio::this_coro::executor,
                std::chrono::milliseconds(10)
            )
                .async_wait(asio::use_awaitable);
        }
        XX_TEST_EXPECT_EQ(
            A2aClient::extractTaskState(task),
            std::string{"TASK_STATE_COMPLETED"}
        );
        XX_TEST_EXPECT_EQ(A2aClient::extractArtifactText(task), std::string{"a2a reply"});
    }

    // --- SendStreamingMessage: 同一路径回 SSE 流 (任务快照 → 产物更新 → 最终状态) ---
    {
        daSimSetDelayMs(0);
        daSimSetResponseContent("stream reply");

        const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
        json              req;
        req["jsonrpc"] = "2.0";
        req["id"]      = json(9001);
        req["method"]  = "SendStreamingMessage";
        req["params"]  = json{
            {"message",
             json{{"role", "ROLE_USER"},
                  {"parts", json::array({A2aServer::makeTextPart("stream me")})}}}
        };

        std::string                       body;
        utilxx::HttpClient::RequestConfig httpCfg;
        httpCfg.readChunkTimeout = std::chrono::seconds{5};
        bool ok                  = co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                co_await utilxx::HttpClient::requestSseAsync(
                    "POST",
                    baseUrl + "/a2a",
                    req.dump(),
                    "application/json",
                    {},
                    httpCfg,
                    [&](std::string_view chunk) -> bool {
                        body.append(chunk);
                        // 收到 final 状态更新后即可结束读取
                        return body.find("\"final\":true") != std::string::npos;
                    }
                );
                co_return true;
            },
            [](std::string errmsg) -> asio::awaitable<bool> {
                TEST_FAIL << "SendStreamingMessage SSE failed: " << errmsg << std::endl;
                co_return false;
            }
        );
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_TRUE(body.find("event: message") != std::string::npos);
        XX_TEST_EXPECT_TRUE(body.find("\"task\"") != std::string::npos);
        XX_TEST_EXPECT_TRUE(body.find("artifactUpdate") != std::string::npos);
        XX_TEST_EXPECT_TRUE(body.find("stream reply") != std::string::npos);
        XX_TEST_EXPECT_TRUE(body.find("TASK_STATE_COMPLETED") != std::string::npos);
        XX_TEST_EXPECT_TRUE(body.find("\"id\":9001") != std::string::npos);
    }

    // --- 取消运行中的轮次: 任务保持 Canceled, 且不等待慢响应自然结束 ---
    {
        daSimSetDelayMs(5000);
        daSimSetResponseContent("Should never arrive");
        const int before = g_da_sim_request_count.load();

        auto sendResult = co_await client.sendMessage("slow a2a");
        XX_TEST_EXPECT_TRUE(sendResult.has_value());
        std::string taskId;
        if (sendResult.has_value()) {
            taskId = A2aClient::extractTaskId(sendResult.value());
        }

        // 等模拟器收到 LLM 请求, 确认轮次确实在运行
        for (int i = 0; i < 500 && g_da_sim_request_count.load() == before; ++i) {
            co_await asio::steady_timer(
                co_await asio::this_coro::executor,
                std::chrono::milliseconds(10)
            )
                .async_wait(asio::use_awaitable);
        }
        XX_TEST_EXPECT_TRUE(g_da_sim_request_count.load() > before);

        auto cancelResult = co_await client.cancelTask(taskId);
        XX_TEST_EXPECT_TRUE(cancelResult.has_value());
        if (cancelResult.has_value()) {
            XX_TEST_EXPECT_EQ(
                A2aClient::extractTaskState(cancelResult.value()),
                std::string{"TASK_STATE_CANCELED"}
            );
        }

        // 被取消的轮次结束后不得再把任务写成 Completed
        co_await asio::steady_timer(
            co_await asio::this_coro::executor,
            std::chrono::milliseconds(300)
        )
            .async_wait(asio::use_awaitable);
        auto after = co_await client.getTask(taskId);
        XX_TEST_EXPECT_TRUE(after.has_value());
        if (after.has_value()) {
            XX_TEST_EXPECT_EQ(
                A2aClient::extractTaskState(after.value()),
                std::string{"TASK_STATE_CANCELED"}
            );
        }

        // 停止应很快返回: 运行中的模型请求已随取消中止 (否则要等慢响应 5s)
        const auto stopStart = std::chrono::steady_clock::now();
        co_await server.stop();
        const auto stopMs
            = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - stopStart
            )
                  .count();
        XX_TEST_EXPECT_TRUE(stopMs < 2000);
    }
    serverThread.join();

    agentGuard->reset();
    agent->ioCtx->stop();
    agentThread.join();
    sim.stop();
    co_return;
}

// ---------------------------------------------------------------------------
// 程序入口
// ---------------------------------------------------------------------------

asio::awaitable<TestResult> run_a2a_tests() {
    g_a2a_passed = 0;
    g_a2a_failed = 0;

    TEST_INFO << "=== A2A Protocol Tests ===" << std::endl;

    // 单元测试 (同步)
    test_task_state_conversion();
    test_terminal_state();
    test_json_rpc_helpers();
    test_make_text_part();
    test_make_message();
    test_make_task();
    test_extract_text_from_parts();
    test_generate_id();
    test_current_timestamp();
    test_error_helpers();
    test_client_build_text_message();
    test_client_extract_helpers();
    test_agent_card_structure();

    // 集成测试 (异步)
    co_await test_a2a_server_integration();
    co_await test_a2a_send_message_creates_task();
    co_await test_a2a_cancel_terminal_task();
    co_await test_a2a_list_tasks_filters();
    co_await test_a2a_list_tasks_pagination();
    co_await test_a2a_send_to_terminal_task();
    co_await test_a2a_get_task_history();
    co_await test_a2a_task_run_and_cancel();

    co_return TestResult{g_a2a_passed, g_a2a_failed};
}

} // namespace test
} // namespace agentxx
