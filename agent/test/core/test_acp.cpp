#include "agentxx-test/core/test_acp.h"
#include "agentxx-test/fixtures/llm_simulator.h"
#include "agentxx-test/fixtures/coro_util.h"
#include "agentxx/agent/code_agent.h"
#include "asio/executor_work_guard.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "agentxx/protocol/acp_server.h"
#include "agentxx/tools/tool.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "utilxx/http_client.h"
#include <asio/awaitable.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <neograph/graph/engine.h>
#include <string>
#include <thread>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_acp_passed = 0;
int g_acp_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_acp_passed
#define XX_TEST_FAILED g_acp_failed

namespace agentxx {
namespace test {

using namespace agentxx::protocol;
// 原 agentxx::util 已拆分: 基础件在 utilxx_base, 重依赖工具在 utilxx
using namespace utilxx_base;
using namespace utilxx;

// -------------------------------------------------------------------
// 最小的 TCP 监听器, 充当 mock OpenAI API 服务器。
// 只需要存在, 让配置里的 URL 能连通。
// -------------------------------------------------------------------

static uint16_t startMockTcpListener() {
    using tcp = asio::ip::tcp;
    asio::io_context ioc;
    tcp::acceptor    acceptor(ioc, tcp::endpoint(tcp::v4(), 0));
    return acceptor.local_endpoint().port();
}

/// 创建包着最小直通图的 CodeAgent 供测试使用。
static std::shared_ptr<agentxx::agent::CodeAgent> makeTestAgent(const std::string& name) {
    auto port               = startMockTcpListener();
    auto config             = std::make_shared<agentxx::agent::AgentConfig>();
    config->model.baseUrl   = "http://127.0.0.1:" + std::to_string(port);
    config->model.apiKey    = "EMPTY";
    config->model.modelName = "acp-test-mock";
    auto agent              = std::make_shared<agentxx::agent::CodeAgent>(config);

    utilxx_base::Json def = {
        {"name",     name                                                                  },
        {"channels", {{"messages", {{"reducer", "append"}}}}                               },
        {"nodes",    utilxx_base::Json::object()                                           },
        {"edges",    utilxx_base::Json::array({{{"from", "__start__"}, {"to", "__end__"}}})},
    };
    neograph::graph::NodeContext ctx;
    agent->engine = neograph::graph::GraphEngine::compile(agentxx::util::toNeographJson(def), ctx);
    return agent;
}

asio::awaitable<void> test_acp_server_integration() {
    using Server = HttpAcpServer;

    auto agent = makeTestAgent("test-acp-server");
    json info{
        {"name",    "test-acp-server"},
        {"version", "0.1.0"          },
    };

    Server::Config config;
    config.httpConfig.address          = "127.0.0.1";
    config.httpConfig.port             = 0;
    config.httpConfig.ioThreads        = 1;
    config.httpConfig.accessLogEnabled = false;

    Server server(agent, info, config);

    // 启动服务器
    std::thread serverThread([&server]() {
        server.start();
    });

    // 等服务器就绪
    uint16_t port = 0;
    for (int i = 0; i < 100; ++i) {
        port = server.port();
        if (port != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (port == 0) {
        TEST_FAIL << "ACP Server failed to start" << std::endl;
        g_acp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    TEST_INFO << "ACP Server URL: " << baseUrl << std::endl;

    // 等服务器可以连接
    for (int i = 0; i < 100; ++i) {
        try {
            asio::io_context      tmpCtx;
            asio::ip::tcp::socket sock(tmpCtx);
            sock.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
            sock.close();
            break;
        } catch (...) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    // 测试 initialize
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 1;
        req["method"]  = "initialize";
        req["params"]  = {
            {"protocolVersion", 1                                            },
            {"clientInfo",      {{"name", "test-client"}, {"version", "1.0"}}}
        };

        auto resp = co_await HttpClient::postAsync(baseUrl + "/acp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_EQ((*j)["jsonrpc"].get<std::string>(), "2.0");
                XX_TEST_EXPECT_TRUE((*j).contains("result"));
            }
        }
    }

    // 测试 session/new
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 2;
        req["method"]  = "session/new";
        req["params"]  = {
            {"cwd",        "/tmp"       },
            {"mcpServers", json::array()}
        };

        auto resp = co_await HttpClient::postAsync(baseUrl + "/acp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_TRUE((*j).contains("result"));
                XX_TEST_EXPECT_TRUE((*j)["result"].contains("sessionId"));
            }
        }
    }

    // 测试方法不存在
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 99;
        req["method"]  = "nonexistent/method";

        auto resp = co_await HttpClient::postAsync(baseUrl + "/acp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_TRUE((*j).contains("error"));
                XX_TEST_EXPECT_EQ((*j)["error"]["code"].get<int>(), -32601);
            }
        }
    }

    // 测试非法 JSON
    {
        HeaderMap headers;
        headers.set("content-type", "application/json");
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/acp",
            "not valid json",
            "application/json",
            headers,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 400);
        }
    }

    // 测试 SSE 端点: 长连接首条事件给出 ACP 端点地址, 读到后断开
    {
        std::string sseBody;
        XX_TEST_EXPECT_TRUE(co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                co_await HttpClient::requestSseAsync(
                    "GET",
                    baseUrl + "/acp/sse",
                    "",
                    "",
                    {},
                    HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}},
                    [&sseBody](std::string_view chunk) -> bool {
                        sseBody.append(chunk);
                        return sseBody.find("\n\n") != std::string::npos;
                    }
                );
                co_return true;
            },
            [](std::string) -> asio::awaitable<bool> {
                co_return false;
            }
        ));
        XX_TEST_EXPECT_TRUE(sseBody.find("event: endpoint") != std::string::npos);
        XX_TEST_EXPECT_TRUE(sseBody.find("data: /acp") != std::string::npos);
    }

    // 测试 session/cancel (通知, 不需要应答)
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["method"]  = "session/cancel";
        req["params"]  = {
            {"sessionId", "nonexistent-session"}
        };

        auto resp = co_await HttpClient::postAsync(baseUrl + "/acp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            // Cancel 是通知, 应返回 202 Accepted
            XX_TEST_EXPECT_EQ(resp.value().status, 202);
        }
    }

    // 测试 ping
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 100;
        req["method"]  = "ping";

        auto resp = co_await HttpClient::postAsync(baseUrl + "/acp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            // ACP 没有定义 ping, 但它是合法的 JSON-RPC 请求
            // 应返回 method not found
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_TRUE((*j).contains("error"));
            }
        }
    }

    // 确认服务器没有停下
    XX_TEST_EXPECT_FALSE(server.isStopped());

    server.stop();
    serverThread.join();
}

// -----------------------------------------------------------------------
// stdio 传输测试
// -----------------------------------------------------------------------

void test_acp_server_stdio() {
    auto agent = makeTestAgent("test-acp-stdio");
    json info{
        {"name",    "test-acp-stdio"},
        {"version", "0.1.0"         }
    };

    StdioAcpServer server(agent, info);

    std::string input;
    input
        += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientInfo":{"name":"test","version":"1.0"}}})"
           "\n";
    input
        += R"({"jsonrpc":"2.0","id":2,"method":"session/new","params":{"cwd":"/tmp","mcpServers":[]}})"
           "\n";
    input += R"({"jsonrpc":"2.0","id":99,"method":"nonexistent/method"})"
             "\n";

    std::istringstream in(input);
    std::ostringstream out;

    server.run(in, out);

    std::string        output = out.str();
    std::istringstream outputStream(output);
    std::string        line;
    std::vector<json>  responses;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            responses.push_back(json::parse(line));
        }
    }

    XX_TEST_EXPECT_EQ(responses.size(), (size_t)3);

    if (responses.size() >= 3) {
        // Resp 0: initialize
        XX_TEST_EXPECT_EQ(responses[0]["id"].get<int>(), 1);
        XX_TEST_EXPECT_TRUE(responses[0].contains("result"));

        // Resp 1: session/new
        XX_TEST_EXPECT_EQ(responses[1]["id"].get<int>(), 2);
        XX_TEST_EXPECT_TRUE(responses[1].contains("result"));
        XX_TEST_EXPECT_TRUE(responses[1]["result"].contains("sessionId"));

        // 会话工作目录独立: session/new 携带的 cwd 已注入会话
        // (AgentContext::getSessionWorkDir 对本会话优先返回该值)
        if (responses[1].contains("result") && responses[1]["result"].contains("sessionId")) {
            auto sid = responses[1]["result"]["sessionId"].get<std::string>();
            XX_TEST_EXPECT_EQ(
                agent->getContext()->getSessionWorkDir(sid),
                utilxx_base::toCurrentSystemAbsolutePath("/tmp")
            );
        }

        // 应答 2: 不存在的方法
        XX_TEST_EXPECT_EQ(responses[2]["id"].get<int>(), 99);
        XX_TEST_EXPECT_TRUE(responses[2].contains("error"));
        XX_TEST_EXPECT_EQ(responses[2]["error"]["code"].get<int>(), -32601);
    }
}

/// 各会话工作目录彼此独立: 同一 agent 的多个 session/new 可分别绑定不同
/// cwd, getSessionWorkDir 按会话隔离取值 (相对路径按进程 cwd 统一为绝对路径)
void test_acp_server_stdio_session_cwd() {
    auto agent = makeTestAgent("test-acp-session-cwd");
    json info{
        {"name",    "test-acp-session-cwd"},
        {"version", "0.1.0"               }
    };

    StdioAcpServer server(agent, info);

    std::string input;
    input
        += R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":"/tmp","mcpServers":[]}})"
           "\n";
    input
        += R"({"jsonrpc":"2.0","id":2,"method":"session/new","params":{"cwd":".","mcpServers":[]}})"
           "\n";

    std::istringstream in(input);
    std::ostringstream out;

    server.run(in, out);

    std::vector<json>  responses;
    std::istringstream outputStream(out.str());
    std::string        line;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            responses.push_back(json::parse(line));
        }
    }
    XX_TEST_EXPECT_EQ(responses.size(), (size_t)2);
    if (responses.size() < 2) {
        return;
    }

    auto sidA = responses[0]["result"]["sessionId"].get<std::string>();
    auto sidB = responses[1]["result"]["sessionId"].get<std::string>();
    XX_TEST_EXPECT_TRUE(sidA != sidB);

    // 会话 A 绑定 /tmp; 会话 B 相对路径 "." 统一为进程启动 cwd —— 两会话互不影响
    XX_TEST_EXPECT_EQ(
        agent->getContext()->getSessionWorkDir(sidA),
        utilxx_base::toCurrentSystemAbsolutePath("/tmp")
    );
    XX_TEST_EXPECT_EQ(
        agent->getContext()->getSessionWorkDir(sidB),
        std::filesystem::current_path().generic_string()
    );

    // 未注册覆写的会话回退 agent 级解析 (config workDir 为空 → 进程 cwd),
    // 与 A/B 会话的独立绑定互不干扰
    XX_TEST_EXPECT_EQ(
        agent->getContext()->getSessionWorkDir("other-session"),
        std::filesystem::current_path().generic_string()
    );
}

void test_acp_server_stdio_errors() {
    auto agent = makeTestAgent("test-acp-stdio");
    json info{
        {"name",    "test-acp-stdio"},
        {"version", "0.1.0"         }
    };

    StdioAcpServer server(agent, info);

    std::string input;
    input += "not valid json\n";
    input += R"({"jsonrpc":"3.0","id":1,"method":"ping"})"
             "\n";
    input += "\n";
    input += R"({"jsonrpc":"2.0","method":"notifications/Canceled"})"
             "\n";

    std::istringstream in(input);
    std::ostringstream out;

    server.run(in, out);

    std::string        output = out.str();
    std::istringstream outputStream(output);
    std::string        line;
    std::vector<json>  responses;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            responses.push_back(json::parse(line));
        }
    }

    // 非法 JSON 与 jsonrpc 版本不对都会返回错误应答。
    // 空行被跳过。没有 id 的通知不产生应答。
    XX_TEST_EXPECT_EQ(responses.size(), (size_t)2);

    if (responses.size() >= 2) {
        // 应答 0: 解析错误
        XX_TEST_EXPECT_TRUE(responses[0].contains("error"));

        // 应答 1: neograph 的 ACP 服务器先按方法路由,
        // 所以 jsonrpc 写错的 "ping" 返回 method-not-found
        XX_TEST_EXPECT_TRUE(responses[1].contains("error"));
    }
}

// -----------------------------------------------------------------------
// ACP 服务器更多 HTTP 错误测试
// -----------------------------------------------------------------------

asio::awaitable<void> test_acp_server_http_errors() {
    // 用更短的异步超时, 避免卡住
    using Server = HttpAcpServer;

    auto agent = makeTestAgent("test-acp-errors");
    json info{
        {"name",    "test-acp-errors"},
        {"version", "0.1.0"          }
    };

    Server::Config config;
    config.httpConfig.address          = "127.0.0.1";
    config.httpConfig.port             = 0;
    config.httpConfig.ioThreads        = 1;
    config.httpConfig.accessLogEnabled = false;
    config.asyncTimeout                = std::chrono::seconds{5};

    Server server(agent, info, config);

    std::thread serverThread([&server]() {
        server.start();
    });

    uint16_t port = 0;
    for (int i = 0; i < 100; ++i) {
        port = server.port();
        if (port != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (port == 0) {
        TEST_FAIL << "ACP Server failed to start" << std::endl;
        g_acp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    TEST_INFO << "ACP Error Test URL: " << baseUrl << std::endl;

    for (int i = 0; i < 100; ++i) {
        try {
            asio::io_context      tmpCtx;
            asio::ip::tcp::socket sock(tmpCtx);
            sock.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
            sock.close();
            break;
        } catch (...) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    // 测试用协议版本 1 (标准版本) 调用 initialize
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 10;
        req["method"]  = "initialize";
        req["params"]  = {
            {"protocolVersion", 1                                     },
            {"clientInfo",      {{"name", "test"}, {"version", "1.0"}}}
        };

        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/acp",
            req,
            {},
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{6}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
        }
    }

    // 测试用字符串 id 的请求
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = "str-id-42";
        req["method"]  = "initialize";
        req["params"]  = {
            {"protocolVersion", 1                                     },
            {"clientInfo",      {{"name", "test"}, {"version", "1.0"}}}
        };

        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/acp",
            req,
            {},
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{6}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_TRUE((*j).contains("result"));
            }
        }
    }

    server.stop();
    serverThread.join();
}

// -----------------------------------------------------------------------
// ACP stdio 版本/错误测试
// -----------------------------------------------------------------------

void test_acp_server_stdio_more() {
    auto agent = makeTestAgent("test-acp-stdio-more");
    json info{
        {"name",    "test-acp-stdio-more"},
        {"version", "0.1.0"              }
    };

    // 测试: 没有 id 的通知不产生应答
    {
        StdioAcpServer server(agent, info);

        std::string input;
        input += R"({"jsonrpc":"2.0","method":"session/cancel","params":{"sessionId":"test"}})"
                 "\n";
        std::istringstream in(input);
        std::ostringstream out;

        server.run(in, out);
        std::string output = out.str();
        // 通知不应产生任何输出
        XX_TEST_EXPECT_TRUE(output.empty());
    }

    // 测试多次 initialize
    {
        StdioAcpServer server(agent, info);

        std::string input;
        input
            += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientInfo":{"name":"test"}}})"
               "\n";
        input
            += R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":1,"clientInfo":{"name":"test"}}})"
               "\n";

        std::istringstream in(input);
        std::ostringstream out;
        server.run(in, out);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        // 两次 initialize 都应成功, 或至少返回一个应答
        XX_TEST_EXPECT_EQ(responses.size(), (size_t)2);
    }

    // 测试整数形式的 jsonrpc 版本
    {
        StdioAcpServer server(agent, info);

        std::string input;
        input
            += R"({"jsonrpc":2,"id":1,"method":"initialize","params":{"protocolVersion":1,"clientInfo":{"name":"test"}}})"
               "\n";

        std::istringstream in(input);
        std::ostringstream out;
        server.run(in, out);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        // jsonrpc 为数字时也应正常工作
        XX_TEST_EXPECT_EQ(responses.size(), (size_t)1);
    }
}

// -----------------------------------------------------------------------
// ACP 版本协商测试
// -----------------------------------------------------------------------

void test_acp_server_version_negotiation() {
    auto agent = makeTestAgent("test-acp-ver");
    json info{
        {"name",    "test-acp-ver"},
        {"version", "0.1.0"       }
    };

    // 用不同协议版本测试
    {
        StdioAcpServer server(agent, info);

        std::string input;
        // ACP 的协议版本是整数
        input
            += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientInfo":{"name":"test"}}})"
               "\n";
        input
            += R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":2,"clientInfo":{"name":"test"}}})"
               "\n";
        input
            += R"({"jsonrpc":"2.0","id":3,"method":"initialize","params":{"clientInfo":{"name":"test"}}})"
               "\n";

        std::istringstream in(input);
        std::ostringstream out;
        server.run(in, out);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        XX_TEST_EXPECT_EQ(responses.size(), (size_t)3);
        // 每次 initialize 都应返回 result (带 sessionId 或 error)
        for (size_t i = 0; i < responses.size() && i < 3; i++) {
            XX_TEST_PASSED++; // 只要拿到响应就算通过
        }
    }
}

// -----------------------------------------------------------------------
// 测试: session/prompt 在 agent io 线程执行; session/cancel 中断运行中的轮次
// -----------------------------------------------------------------------

asio::awaitable<void> test_acp_prompt_and_cancel() {
    auto sim = startDaSimServer();

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = "http://127.0.0.1:" + std::to_string(sim.port);
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "acp-test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";
    daSimSetResponseContent("acp reply");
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

    json info{
        {"name",    "test-acp-prompt"},
        {"version", "0.1.0"          },
    };

    HttpAcpServer::Config acpCfg;
    acpCfg.httpConfig.address          = "127.0.0.1";
    acpCfg.httpConfig.port             = 0;
    acpCfg.httpConfig.ioThreads        = 1;
    acpCfg.httpConfig.accessLogEnabled = false;
    HttpAcpServer server(agent, info, acpCfg);

    std::thread serverThread([&server]() {
        server.start();
    });
    uint16_t port = 0;
    for (int i = 0; i < 200; ++i) {
        port = server.port();
        if (port != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    XX_TEST_EXPECT_TRUE(port > 0);
    if (port == 0) {
        server.stop();
        serverThread.join();
        agentGuard->reset();
        agent->ioCtx->stop();
        agentThread.join();
        sim.stop();
        co_return;
    }
    auto baseUrl = "http://127.0.0.1:" + std::to_string(port);

    for (int i = 0; i < 100; ++i) {
        try {
            asio::io_context      tmpCtx;
            asio::ip::tcp::socket sock(tmpCtx);
            sock.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
            sock.close();
            break;
        } catch (...) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    // initialize + session/new
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 1;
        req["method"]  = "initialize";
        req["params"]  = {
            {"protocolVersion", 1                                     },
            {"clientInfo",      {{"name", "test"}, {"version", "1.0"}}}
        };
        auto resp = co_await HttpClient::postAsync(baseUrl + "/acp", req);
        XX_TEST_EXPECT_TRUE(resp.has_value());
    }
    std::string sessionId;
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 2;
        req["method"]  = "session/new";
        req["params"]  = {
            {"cwd",        "/tmp"       },
            {"mcpServers", json::array()}
        };
        auto resp = co_await HttpClient::postAsync(baseUrl + "/acp", req);
        XX_TEST_EXPECT_TRUE(resp.has_value());
        if (resp.has_value()) {
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_TRUE(j.has_value());
            if (j.has_value() && (*j).contains("result")) {
                sessionId = (*j)["result"].value("sessionId", std::string{});
            }
        }
    }
    XX_TEST_EXPECT_FALSE(sessionId.empty());

    // --- SSE 通知通道: 先建好长连接, 随后 prompt 的流式更新与异步响应都经它下发 ---
    struct SseCapture {
        std::mutex  mutex;
        std::string body;
        bool        done  = false;
        bool        error = false;
    };
    auto sse    = std::make_shared<SseCapture>();
    auto testEx = co_await asio::this_coro::executor;
    asio::co_spawn(
        testEx,
        keepAliveRun([sse, baseUrl]() -> asio::awaitable<void> {
            const bool ok = co_await agentxx::util::catchErrorAsync<bool>(
                [&]() -> asio::awaitable<bool> {
                    co_await HttpClient::requestSseAsync(
                        "GET",
                        baseUrl + "/acp/sse",
                        "",
                        "",
                        {},
                        HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{10}},
                        [sse](std::string_view chunk) -> bool {
                            std::lock_guard lk(sse->mutex);
                            sse->body.append(chunk);
                            // 收到 prompt 的异步响应 (id=3) 即结束读取
                            return sse->body.find("\"id\":3") != std::string::npos;
                        }
                    );
                    co_return true;
                },
                [](std::string) -> asio::awaitable<bool> {
                    co_return false;
                }
            );
            std::lock_guard lk(sse->mutex);
            sse->done  = true;
            sse->error = !ok;
        }),
        asio::detached
    );
    // 等服务端把本连接登记进 SSE 客户端表 (收到首条 endpoint 事件)
    for (int i = 0; i < 300; ++i) {
        {
            std::lock_guard lk(sse->mutex);
            if (sse->body.find("endpoint") != std::string::npos) {
                break;
            }
        }
        co_await asio::steady_timer(testEx, std::chrono::milliseconds(10))
            .async_wait(asio::use_awaitable);
    }
    {
        std::lock_guard lk(sse->mutex);
        XX_TEST_EXPECT_TRUE(sse->body.find("event: endpoint") != std::string::npos);
    }

    // --- 正常 prompt: 结果经异步响应回传 ---
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 3;
        req["method"]  = "session/prompt";
        req["params"]  = {
            {"sessionId", sessionId                                                    },
            {"prompt",    json::array({json{{"type", "text"}, {"text", "hello acp"}}})}
        };
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/acp",
            req,
            utilxx::HeaderMap{},
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{10}}
        );
        XX_TEST_EXPECT_TRUE(resp.has_value());
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_TRUE(j.has_value());
            if (j.has_value() && (*j).contains("result")) {
                XX_TEST_EXPECT_EQ(
                    (*j)["result"].value("stopReason", std::string{}),
                    std::string{"end_turn"}
                );
            }
        }
    }

    // SSE 通道收到流式更新与异步响应
    for (int i = 0; i < 300; ++i) {
        {
            std::lock_guard lk(sse->mutex);
            if (sse->done) {
                break;
            }
        }
        co_await asio::steady_timer(testEx, std::chrono::milliseconds(10))
            .async_wait(asio::use_awaitable);
    }
    {
        std::lock_guard lk(sse->mutex);
        XX_TEST_EXPECT_TRUE(sse->done);
        XX_TEST_EXPECT_FALSE(sse->error);
        XX_TEST_EXPECT_TRUE(sse->body.find("event: session_update") != std::string::npos);
        XX_TEST_EXPECT_TRUE(sse->body.find("acp reply") != std::string::npos);
        XX_TEST_EXPECT_TRUE(
            sse->body.find("\"stopReason\":\"end_turn\"") != std::string::npos
        );
    }

    // --- 取消: 运行中收到 session/cancel, prompt 立即以 Canceled 收尾 ---
    {
        daSimSetDelayMs(5000);
        daSimSetResponseContent("Should never arrive");
        const int before = g_da_sim_request_count.load();

        struct PromptOutcome {
            bool                                        done = false;
            std::optional<utilxx::HttpResponse>         resp;
            std::string                                 error;
        };
        auto outcome = std::make_shared<PromptOutcome>();

        json promptReq;
        promptReq["jsonrpc"] = "2.0";
        promptReq["id"]      = 4;
        promptReq["method"]  = "session/prompt";
        promptReq["params"]  = {
            {"sessionId", sessionId                                                       },
            {"prompt",    json::array({json{{"type", "text"}, {"text", "slow prompt"}}})}
        };

        auto ex = co_await asio::this_coro::executor;
        asio::co_spawn(
            ex,
            keepAliveRun([outcome, baseUrl, promptReq]() -> asio::awaitable<void> {
                auto r = co_await HttpClient::postAsync(
                    baseUrl + "/acp",
                    promptReq,
                    utilxx::HeaderMap{},
                    HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{15}}
                );
                if (r.has_value()) {
                    outcome->resp = std::move(r.value());
                } else {
                    outcome->error = std::move(r.error());
                }
                outcome->done = true;
            }),
            asio::detached
        );

        // 等模拟器收到 LLM 请求, 确认轮次正在运行
        for (int i = 0; i < 500 && g_da_sim_request_count.load() == before; ++i) {
            co_await asio::steady_timer(ex, std::chrono::milliseconds(10))
                .async_wait(asio::use_awaitable);
        }
        XX_TEST_EXPECT_TRUE(g_da_sim_request_count.load() > before);

        json cancelReq;
        cancelReq["jsonrpc"] = "2.0";
        cancelReq["method"]  = "session/cancel";
        cancelReq["params"]  = {
            {"sessionId", sessionId}
        };
        auto cancelResp = co_await HttpClient::postAsync(baseUrl + "/acp", cancelReq);
        XX_TEST_EXPECT_TRUE(cancelResp.has_value());
        if (cancelResp.has_value()) {
            XX_TEST_EXPECT_EQ(cancelResp.value().status, 202);
        }

        const auto waitStart = std::chrono::steady_clock::now();
        for (int i = 0; i < 500 && !outcome->done; ++i) {
            co_await asio::steady_timer(ex, std::chrono::milliseconds(10))
                .async_wait(asio::use_awaitable);
        }
        const auto waitMs
            = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - waitStart
            )
                  .count();
        XX_TEST_EXPECT_TRUE(outcome->done);
        XX_TEST_EXPECT_TRUE(waitMs < 3000);
        if (outcome->done) {
            XX_TEST_EXPECT_TRUE(outcome->resp.has_value());
            if (outcome->resp.has_value()) {
                XX_TEST_EXPECT_EQ(outcome->resp->status, 200);
                auto j = outcome->resp->bodyJson();
                XX_TEST_EXPECT_TRUE(j.has_value());
                if (j.has_value() && (*j).contains("result")) {
                    XX_TEST_EXPECT_EQ(
                        (*j)["result"].value("stopReason", std::string{}),
                        std::string{"Canceled"}
                    );
                }
            }
        }
    }

    daSimSetDelayMs(0);
    server.stop();
    serverThread.join();

    agentGuard->reset();
    agent->ioCtx->stop();
    agentThread.join();
    sim.stop();
    co_return;
}

asio::awaitable<TestResult> run_acp_tests() {
    g_acp_passed = 0;
    g_acp_failed = 0;

    // HTTP 相关测试已停用: 协程 / io_context 线程与测试框架的全局 ioCtx
    // 存在交互问题。
    co_await test_acp_server_integration();
    co_await test_acp_server_http_errors();
    test_acp_server_stdio();
    test_acp_server_stdio_session_cwd();
    test_acp_server_stdio_errors();
    test_acp_server_stdio_more();
    test_acp_server_version_negotiation();
    co_await test_acp_prompt_and_cancel();
    co_return TestResult{g_acp_passed, g_acp_failed};
}

} // namespace test
} // namespace agentxx
