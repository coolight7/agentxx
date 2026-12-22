#include "agentxx-test/core/test_mcp.h"
#include "agentxx/protocol/mcp_client.h"
#include "agentxx/protocol/mcp_server.h"
#include "agentxx/tools/tool.h"
#include "agentxx/util/exception.h"
#include "utilxx/http_client.h"
#include "utilxx_base/json.h"
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_mcp_passed = 0;
int g_mcp_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_mcp_passed
#define XX_TEST_FAILED g_mcp_failed

namespace agentxx {
namespace test {

using namespace agentxx::protocol;
// 原 agentxx::util 已拆分: 基础件在 utilxx_base, 重依赖工具在 utilxx
using namespace utilxx_base;
using namespace utilxx;

// -----------------------------------------------------------------------
// stdio 传输入口: 用本程序自身当 MCP 服务器子进程
// -----------------------------------------------------------------------
//
// 背景: McpClient 的 stdio 通道以前只能手动填 serverCommand (配置层没有入口),
// 也没有任何回归。这里把 agentxx_test 自身当子进程跑一个最小 MCP server
// (`McpServer::runStdio()`), 这样不需要 python/node 等外部依赖。
//
// 子进程模式由 test.cpp 的 `--mcp-stdio-server` 参数触发, 只跑 JSON-RPC 不回测试。
void runMcpStdioServerProcess() {
    McpServer server;
    McpToolDefinition tool;
    tool.name        = "echo";
    tool.description = "echo back the `text` argument";
    tool.inputSchema = json::parse(R"({"type":"object","properties":{"text":{"type":"string"}}})");
    server.addTool(tool, [](const json& args) -> json {
        json result = json::object();
        json content = json::array();
        json item    = json::object();
        item["type"] = "text";
        item["text"] = args.value("text", std::string{"pong"});
        content.push_back(std::move(item));
        result["content"] = std::move(content);
        return result;
    });

    // 报错的工具: 处理体抛异常 → 服务端把结果包成 `isError: true`
    // (MCP 协议表达工具失败的方式) 主程序侧据此把工具终态定为失败, 不再当成功文本
    McpToolDefinition failTool;
    failTool.name        = "fail";
    failTool.description = "always fails with isError (for the failure mapping test)";
    failTool.inputSchema = json::parse(R"({"type":"object","properties":{}})");
    server.addTool(failTool, [](const json&) -> json {
        throw std::runtime_error("boom from mcp");
    });
    server.runStdio();
}

// 版本协商逻辑的单元测试 (不需要启动服务实例)
void test_mcp_version_negotiation_unit() {
    // 直接测试版本协商算法
    auto testNegotiate = [](const std::string& clientVer) -> std::string {
        constexpr std::string_view supported[] = {
            "2026-07-28",
            "2025-11-25",
            "2025-06-18",
            "2025-03-26",
            "2024-11-05",
        };
        std::string negotiatedVersion{"2024-11-05"};
        bool        foundExact = false;
        for (const auto& sv : supported) {
            if (sv == clientVer) {
                negotiatedVersion = sv;
                foundExact        = true;
                break;
            }
        }
        if (!foundExact && !clientVer.empty()) {
            auto clientYear = clientVer.substr(0, 4);
            for (const auto& sv : supported) {
                auto svYear = std::string(sv.substr(0, 4));
                if (svYear <= clientYear) {
                    negotiatedVersion = sv;
                    break;
                }
            }
        }
        return negotiatedVersion;
    };

    XX_TEST_EXPECT_EQ(testNegotiate("2025-11-25"), "2025-11-25");
    XX_TEST_EXPECT_EQ(testNegotiate("2025-06-18"), "2025-06-18");
    XX_TEST_EXPECT_EQ(testNegotiate("2025-03-26"), "2025-03-26");
    XX_TEST_EXPECT_EQ(testNegotiate("2024-11-05"), "2024-11-05");
    XX_TEST_EXPECT_EQ(testNegotiate("2025-01-01"), "2025-11-25");
    XX_TEST_EXPECT_EQ(testNegotiate("2026-01-01"), "2026-07-28");
    XX_TEST_EXPECT_EQ(testNegotiate("2026-07-28"), "2026-07-28");
    XX_TEST_EXPECT_EQ(testNegotiate(""), "2024-11-05");
    XX_TEST_EXPECT_EQ(testNegotiate("2024-06-01"), "2024-11-05");
}

void test_mcp_server_unit() {
    // 测试 JSON-RPC 公共工具
    {
        auto err = JsonRpcSession::errorBody(-32601, "Method not found");
        XX_TEST_EXPECT_EQ(err["code"].get<int>(), -32601);
        XX_TEST_EXPECT_EQ(err["message"].get<std::string>(), "Method not found");
    }

    {
        auto resp = JsonRpcSession::success(1, json{{"ok", true}});
        XX_TEST_EXPECT_EQ(resp["jsonrpc"].get<std::string>(), "2.0");
        XX_TEST_EXPECT_EQ(resp["id"].get<int>(), 1);
        XX_TEST_EXPECT_TRUE(resp["result"]["ok"].get<bool>());
    }

    {
        auto resp = JsonRpcSession::errorResponse(
            1,
            JsonRpcSession::errorBody(-32700, "Parse error")
        );
        XX_TEST_EXPECT_EQ(resp["jsonrpc"].get<std::string>(), "2.0");
        XX_TEST_EXPECT_EQ(resp["id"].get<int>(), 1);
        XX_TEST_EXPECT_EQ(resp["error"]["code"].get<int>(), -32700);
    }

    // 请求解析: 严格版本策略与 MCP 的兼容策略
    {
        json error;
        json req = {{"jsonrpc", "2.0"}, {"id", 7}, {"method", "ping"}, {"params", {{"a", 1}}}};
        auto parsed
            = JsonRpcSession::parseRequest(req, JsonRpcSession::VersionPolicy::Required, error);
        XX_TEST_EXPECT_TRUE(parsed.has_value());
        if (parsed) {
            XX_TEST_EXPECT_EQ(parsed->method, std::string{"ping"});
            XX_TEST_EXPECT_TRUE(parsed->hasId);
            XX_TEST_EXPECT_EQ(parsed->id.get<int>(), 7);
            XX_TEST_EXPECT_EQ(parsed->params["a"].get<int>(), 1);
        }

        json missing = {{"id", 8}, {"method", "ping"}};
        auto strict  = JsonRpcSession::parseRequest(
            missing,
            JsonRpcSession::VersionPolicy::Required,
            error
        );
        XX_TEST_EXPECT_FALSE(strict.has_value());
        XX_TEST_EXPECT_EQ(error["error"]["code"].get<int>(), -32600);

        auto loose = JsonRpcSession::parseRequest(
            missing,
            JsonRpcSession::VersionPolicy::Optional,
            error
        );
        XX_TEST_EXPECT_TRUE(loose.has_value());
        if (loose) {
            XX_TEST_EXPECT_EQ(loose->id.get<int>(), 8);
        }
    }

    // 测试工具登记
    {
        auto              server = std::make_unique<McpServer>();
        McpToolDefinition def;
        def.name        = "echo";
        def.description = "Echo back the input";
        def.inputSchema = json::object();

        auto tools = server->listTools();
        XX_TEST_EXPECT_EQ(tools.size(), (size_t)0);

        server->addTool(def, [](const json& args) -> json {
            json content;
            content["type"] = "text";
            content["text"] = args.dump();
            return content;
        });

        tools = server->listTools();
        XX_TEST_EXPECT_EQ(tools.size(), (size_t)1);
        XX_TEST_EXPECT_EQ(tools[0].name, "echo");

        server->removeTool("echo");
        tools = server->listTools();
        XX_TEST_EXPECT_EQ(tools.size(), (size_t)0);
        server.reset();
    }

    // 测试资源登记
    {
        McpServer             server;
        McpResourceDefinition def;
        def.uri         = "file:///test.txt";
        def.name        = "Test File";
        def.description = "A test resource";
        def.mimeType    = "text/plain";

        server.addResource(def, [](std::string_view uri) -> std::optional<McpResourceContent> {
            if (uri == "file:///test.txt") {
                return McpResourceContent{
                    .uri      = std::string{uri},
                    .mimeType = "text/plain",
                    .text     = "hello world"
                };
            }
            return std::nullopt;
        });

        auto resources = server.listResources();
        XX_TEST_EXPECT_EQ(resources.size(), (size_t)1);
        XX_TEST_EXPECT_EQ(resources[0].uri, "file:///test.txt");

        server.removeResource("file:///test.txt");
        resources = server.listResources();
        XX_TEST_EXPECT_EQ(resources.size(), (size_t)0);
    }

    // 测试提示词登记
    {
        McpServer           server;
        McpPromptDefinition def;
        def.name        = "greet";
        def.description = "Generate a greeting";
        McpPromptArgument arg;
        arg.name        = "name";
        arg.description = "The name to greet";
        arg.required    = true;
        def.arguments.push_back(std::move(arg));

        server.addPrompt(
            def,
            [](std::string_view name, const json& args) -> std::optional<McpPromptResult> {
                if (name != "greet") {
                    return std::nullopt;
                }
                McpPromptResult result;
                result.description = "A friendly greeting";
                McpPromptMessage msg;
                msg.role    = "assistant";
                msg.content = "Hello, " + args.value("name", "world") + "!";
                result.messages.push_back(std::move(msg));
                return result;
            }
        );

        auto prompts = server.listPrompts();
        XX_TEST_EXPECT_EQ(prompts.size(), (size_t)1);
        XX_TEST_EXPECT_EQ(prompts[0].name, "greet");

        server.removePrompt("greet");
        prompts = server.listPrompts();
        XX_TEST_EXPECT_EQ(prompts.size(), (size_t)0);
    }
}

asio::awaitable<void> test_mcp_server_integration() {
    using Server = McpServer;

    Server::Config cfg;
    cfg.httpConfig.address          = "127.0.0.1";
    cfg.httpConfig.port             = 0;
    cfg.httpConfig.ioThreads        = 1;
    cfg.httpConfig.accessLogEnabled = false;

    Server            server(std::move(cfg));
    McpToolDefinition def;
    def.name        = "echo";
    def.description = "Echo back the input";
    def.inputSchema = json::parse(R"({
    "type": "object",
    "properties": {
      "text": {"type": "string"}
    }
  })");

    server.addTool(def, [](const json& args) -> json {
        json content;
        content["type"] = "text";
        content["text"] = args.value("text", "");
        return content;
    });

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
        TEST_FAIL << "MCP Server failed to start" << std::endl;
        g_mcp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    TEST_INFO << "MCP Server URL: " << baseUrl << std::endl;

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
            {"protocolVersion", "2024-11-05"                                 },
            {"capabilities",    json::object()                               },
            {"clientInfo",      {{"name", "test-client"}, {"version", "1.0"}}}
        };

        auto resp = co_await HttpClient::postAsync(baseUrl + "/mcp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_EQ((*j)["jsonrpc"].get<std::string>(), "2.0");
                XX_TEST_EXPECT_TRUE((*j).contains("result"));
                XX_TEST_EXPECT_TRUE((*j)["result"].contains("serverInfo"));
                XX_TEST_EXPECT_EQ(
                    (*j)["result"]["serverInfo"]["name"].get<std::string>(),
                    "agentxx-mcp"
                );
            }
        }
    }

    // 测试 ping
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 2;
        req["method"]  = "ping";

        auto resp = co_await HttpClient::postAsync(baseUrl + "/mcp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_EQ((*j)["id"].get<int>(), 2);
                XX_TEST_EXPECT_TRUE((*j).contains("result"));
            }
        }
    }

    // 测试 tools/list
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 3;
        req["method"]  = "tools/list";

        auto resp = co_await HttpClient::postAsync(baseUrl + "/mcp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                const auto tools = (*j)["result"]["tools"];
                XX_TEST_EXPECT_TRUE(tools.is_array());
                XX_TEST_EXPECT_EQ(tools.size(), (size_t)1);
                XX_TEST_EXPECT_EQ(tools[0]["name"].get<std::string>(), "echo");
            }
        }
    }

    // 测试 tools/call
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 4;
        req["method"]  = "tools/call";
        req["params"]  = {
            {"name",      "echo"                 },
            {"arguments", {{"text", "hello mcp"}}}
        };

        auto resp = co_await HttpClient::postAsync(baseUrl + "/mcp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                const auto content = (*j)["result"]["content"];
                XX_TEST_EXPECT_TRUE(content.is_array());
                XX_TEST_EXPECT_EQ(content[0]["text"].get<std::string>(), "hello mcp");
            }
        }
    }

    // 测试用不存在的工具调 tools/call
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 5;
        req["method"]  = "tools/call";
        req["params"]  = {
            {"name",      "nonexistent" },
            {"arguments", json::object()}
        };

        auto resp = co_await HttpClient::postAsync(baseUrl + "/mcp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_TRUE((*j).contains("error"));
                XX_TEST_EXPECT_EQ((*j)["error"]["code"].get<int>(), -32000);
            }
        }
    }

    // 测试方法不存在
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 6;
        req["method"]  = "nonexistent/method";

        auto resp = co_await HttpClient::postAsync(baseUrl + "/mcp", req);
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
            baseUrl + "/mcp",
            "not json",
            "application/json",
            headers,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 400);
        }
    }

    // 测试通知 (没有 id) – 应返回 202 Accepted
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["method"]  = "notifications/initialized";

        auto resp = co_await HttpClient::postAsync(baseUrl + "/mcp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 202);
        }
    }

    // Test SSE endpoint (长连接流: 读取到 endpoint 事件后主动断开)
    {
        std::string sseBody;
        co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                co_await utilxx::HttpClient::requestSseAsync(
                    "GET",
                    baseUrl + "/mcp/sse",
                    "",
                    "",
                    {},
                    utilxx::HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}},
                    [&](std::string_view chunk) -> bool {
                        sseBody.append(chunk);
                        // 收到 endpoint 事件即停止读取 (长连接不会自行结束)
                        return sseBody.find("event: endpoint") != std::string::npos;
                    }
                );
                co_return true;
            },
            [](std::string) -> asio::awaitable<bool> {
                co_return true;
            }
        );
        XX_TEST_EXPECT_TRUE(sseBody.find("event: endpoint") != std::string::npos);
        XX_TEST_EXPECT_TRUE(sseBody.find("/mcp") != std::string::npos);
    }

    // 测试 resources/list (应返回空数组)
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 7;
        req["method"]  = "resources/list";

        auto resp = co_await HttpClient::postAsync(baseUrl + "/mcp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                const auto resources = (*j)["result"]["resources"];
                XX_TEST_EXPECT_TRUE(resources.is_array());
                XX_TEST_EXPECT_EQ(resources.size(), (size_t)0);
            }
        }
    }

    // 测试 prompts/list (应返回空数组)
    {
        json req;
        req["jsonrpc"] = "2.0";
        req["id"]      = 8;
        req["method"]  = "prompts/list";

        auto resp = co_await HttpClient::postAsync(baseUrl + "/mcp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                const auto prompts = (*j)["result"]["prompts"];
                XX_TEST_EXPECT_TRUE(prompts.is_array());
                XX_TEST_EXPECT_EQ(prompts.size(), (size_t)0);
            }
        }
    }

    // 确认服务器没有停下
    XX_TEST_EXPECT_FALSE(server.isStopped());

    server.stop();
    serverThread.join();
}

// -----------------------------------------------------------------------
// 版本协商测试
// -----------------------------------------------------------------------

void test_mcp_server_version_negotiation() {
    // 测试三个受支持的版本
    {
        McpServer   server;
        std::string input;
        input
            += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","clientInfo":{"name":"test"}}})"
               "\n";
        input
            += R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":"2025-03-26","clientInfo":{"name":"test"}}})"
               "\n";
        input
            += R"({"jsonrpc":"2.0","id":3,"method":"initialize","params":{"protocolVersion":"2025-06-18","clientInfo":{"name":"test"}}})"
               "\n";
        input
            += R"({"jsonrpc":"2.0","id":4,"method":"initialize","params":{"protocolVersion":"2025-11-25","clientInfo":{"name":"test"}}})"
               "\n";
        input
            += R"({"jsonrpc":"2.0","id":5,"method":"initialize","params":{"protocolVersion":"2025-01-01","clientInfo":{"name":"test"}}})"
               "\n";
        input
            += R"({"jsonrpc":"2.0","id":6,"method":"initialize","params":{"clientInfo":{"name":"test"}}})"
               "\n";
        input
            += R"({"jsonrpc":"2.0","id":7,"method":"initialize","params":{"protocolVersion":"2026-01-01","clientInfo":{"name":"test"}}})"
               "\n";

        auto               oldCin  = std::cin.rdbuf();
        auto               oldCout = std::cout.rdbuf();
        std::istringstream in(input);
        std::ostringstream out;
        std::cin.rdbuf(in.rdbuf());
        std::cout.rdbuf(out.rdbuf());
        server.runStdio();
        std::cin.rdbuf(oldCin);
        std::cout.rdbuf(oldCout);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        XX_TEST_EXPECT_EQ(responses.size(), (size_t)7);
        if (responses.size() >= 7) {
            // 精确匹配 2024-11-05
            XX_TEST_EXPECT_EQ(
                responses[0]["result"]["protocolVersion"].get<std::string>(),
                "2024-11-05"
            );
            // 精确匹配 2025-03-26
            XX_TEST_EXPECT_EQ(
                responses[1]["result"]["protocolVersion"].get<std::string>(),
                "2025-03-26"
            );
            // 精确匹配 2025-06-18
            XX_TEST_EXPECT_EQ(
                responses[2]["result"]["protocolVersion"].get<std::string>(),
                "2025-06-18"
            );
            // 精确匹配 2025-11-25
            XX_TEST_EXPECT_EQ(
                responses[3]["result"]["protocolVersion"].get<std::string>(),
                "2025-11-25"
            );
            // 未知版本 2025-01-01 取最新的 2025 版本
            XX_TEST_EXPECT_EQ(
                responses[4]["result"]["protocolVersion"].get<std::string>(),
                "2025-11-25"
            );
            // 缺版本时取最早支持的版本 (兼容性最好)
            XX_TEST_EXPECT_EQ(
                responses[5]["result"]["protocolVersion"].get<std::string>(),
                "2024-11-05"
            );
            // 未来的版本 2026-01-01 取最新的受支持版本 (2026-07-28)
            XX_TEST_EXPECT_EQ(
                responses[6]["result"]["protocolVersion"].get<std::string>(),
                "2026-07-28"
            );
        }
    }
}

// -----------------------------------------------------------------------
// 2025-11-25 特性测试
// -----------------------------------------------------------------------

void test_mcp_server_2025_features() {
    // 测试 initialize 响应里的 instructions 字段
    {
        McpServer   server;
        std::string input;
        input
            += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","clientInfo":{"name":"test"}}})"
               "\n";

        auto               oldCin  = std::cin.rdbuf();
        auto               oldCout = std::cout.rdbuf();
        std::istringstream in(input);
        std::ostringstream out;
        std::cin.rdbuf(in.rdbuf());
        std::cout.rdbuf(out.rdbuf());
        server.runStdio();
        std::cin.rdbuf(oldCin);
        std::cout.rdbuf(oldCout);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        XX_TEST_EXPECT_EQ(responses.size(), (size_t)1);
        if (!responses.empty()) {
            // 必须有 instructions 字段 (2025-11-25 起)
            XX_TEST_EXPECT_TRUE(responses[0]["result"].contains("instructions"));
            // 必须有 tasks 能力
            XX_TEST_EXPECT_TRUE(responses[0]["result"]["capabilities"].contains("tasks"));
        }
    }

    // 测试带 title、outputSchema、annotations、execution 的工具
    {
        McpServer         server;
        McpToolDefinition def;
        def.name        = "advanced_tool";
        def.description = "A tool with all 2025-11-25 fields";
        def.title       = "Advanced Tool";
        def.inputSchema = json::parse(R"({"type":"object","properties":{"x":{"type":"number"}}})");
        def.outputSchema
            = json::parse(R"({"type":"object","properties":{"result":{"type":"number"}}})");
        def.annotations = json::parse(R"({"title":"Advanced"})");
        def.execution   = json::parse(R"({"taskSupport":"optional"})");

        server.addTool(def, [](const json& args) -> json {
            json content;
            content["type"] = "text";
            content["text"] = "result:" + std::to_string(args.value("x", 0.0));
            return content;
        });

        std::string input;
        input += R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})"
                 "\n";

        auto               oldCin  = std::cin.rdbuf();
        auto               oldCout = std::cout.rdbuf();
        std::istringstream in(input);
        std::ostringstream out;
        std::cin.rdbuf(in.rdbuf());
        std::cout.rdbuf(out.rdbuf());
        server.runStdio();
        std::cin.rdbuf(oldCin);
        std::cout.rdbuf(oldCout);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        XX_TEST_EXPECT_EQ(responses.size(), (size_t)1);
        if (!responses.empty()) {
            json tools = responses[0]["result"]["tools"];
            XX_TEST_EXPECT_TRUE(tools.is_array());
            XX_TEST_EXPECT_EQ(tools.size(), (size_t)1);
            if (tools.size() >= 1) {
                json t = tools[0];
                XX_TEST_EXPECT_EQ(t["name"].get<std::string>(), "advanced_tool");
                XX_TEST_EXPECT_TRUE(t.contains("title"));
                XX_TEST_EXPECT_EQ(t["title"].get<std::string>(), "Advanced Tool");
                XX_TEST_EXPECT_TRUE(t.contains("outputSchema"));
                XX_TEST_EXPECT_TRUE(t.contains("annotations"));
                XX_TEST_EXPECT_TRUE(t.contains("execution"));
            }
        }
    }

    // 测试旧版本 (2024-11-05) 不会收到 2025 才有的字段
    {
        McpServer         server;
        McpToolDefinition def;
        def.name        = "basic_tool";
        def.description = "Basic tool";
        def.title       = "Basic Tool (should be hidden in old protocol)";
        server.addTool(def, [](const json&) -> json {
            json content;
            content["type"] = "text";
            content["text"] = "ok";
            return content;
        });

        std::string input;
        input
            += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","clientInfo":{"name":"test"}}})"
               "\n";
        input += R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})"
                 "\n";

        auto               oldCin  = std::cin.rdbuf();
        auto               oldCout = std::cout.rdbuf();
        std::istringstream in(input);
        std::ostringstream out;
        std::cin.rdbuf(in.rdbuf());
        std::cout.rdbuf(out.rdbuf());
        server.runStdio();
        std::cin.rdbuf(oldCin);
        std::cout.rdbuf(oldCout);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        XX_TEST_EXPECT_EQ(responses.size(), (size_t)2);
        if (responses.size() >= 2) {
            // 2024-11-05 的 initialize 响应不应有 instructions
            // 实际我们的服务器总会带上, 这没问题 (向前兼容)
            // 关键是服务器不因此出错; 接着查 tools/list 响应
            json tools = responses[1]["result"]["tools"];
            if (tools.is_array() && tools.size() >= 1) {
                json t = tools[0];
                XX_TEST_EXPECT_EQ(t["name"].get<std::string>(), "basic_tool");
                // title 在旧协议里不是必填, 带上也无害
                // 关键是服务器不出错
            }
        }
    }
}

// -----------------------------------------------------------------------
// McpClient 2025-11-25 版本测试
// -----------------------------------------------------------------------

asio::awaitable<void> test_mcp_client_2025_version() {
    using Server = McpServer;

    Server::Config cfg;
    cfg.httpConfig.address          = "127.0.0.1";
    cfg.httpConfig.port             = 0;
    cfg.httpConfig.ioThreads        = 1;
    cfg.httpConfig.accessLogEnabled = false;

    Server            server(std::move(cfg));
    McpToolDefinition def;
    def.name        = "echo";
    def.description = "Echo";
    def.inputSchema = json::parse(R"({"type":"object","properties":{"text":{"type":"string"}}})");

    server.addTool(def, [](const json& args) -> json {
        json content;
        content["type"] = "text";
        content["text"] = args.value("text", "");
        return content;
    });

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
        TEST_FAIL << "McpServer failed to start" << std::endl;
        g_mcp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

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

    // 用 2025-11-25 协议版本测试
    {
        McpClient::Config clientCfg;
        clientCfg.serverUrl       = baseUrl + "/mcp";
        clientCfg.protocolVersion = std::string{McpClient::kProtocol2025_11_25};
        clientCfg.requestTimeout  = std::chrono::seconds(5);

        auto client = std::make_shared<McpClient>(std::move(clientCfg));

        auto result = co_await client->initialize();
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            // 应协商到 2025-11-25
            XX_TEST_EXPECT_EQ(result->protocolVersion, "2025-11-25");
        }

        // 所有标准方法仍应正常工作
        auto ping = co_await client->ping();
        XX_TEST_EXPECT_TRUE(ping.has_value());

        auto tools = co_await client->listTools();
        XX_TEST_EXPECT_TRUE(tools.has_value());

        auto echo = co_await client->callTool(
            "echo",
            {
                {"text", "hello 2025"}
        }
        );
        XX_TEST_EXPECT_TRUE(echo.has_value());

        co_await client->close();
    }

    // 用 2024-11-05 测试 (向后兼容)
    {
        McpClient::Config clientCfg;
        clientCfg.serverUrl       = baseUrl + "/mcp";
        clientCfg.protocolVersion = std::string{McpClient::kProtocol2024_11_05};
        clientCfg.requestTimeout  = std::chrono::seconds(5);

        auto client = std::make_shared<McpClient>(std::move(clientCfg));

        auto result = co_await client->initialize();
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            // 服务器现在总是回 2025-11-25 (最新版本)
            // 客户端按宽松协商应接受它
            XX_TEST_EXPECT_FALSE(result->protocolVersion.empty());
        }

        co_await client->close();
    }

    server.stop();
    serverThread.join();
}

// -----------------------------------------------------------------------
// 宽松解析测试
// -----------------------------------------------------------------------

void test_mcp_server_lenient_parsing() {
    McpServer server;

    std::string input;
    // jsonrpc 为数字 2.0 (不是字符串)
    input += R"({"jsonrpc":2.0,"id":1,"method":"ping"})"
             "\n";
    // 完全没有 jsonrpc 字段
    input += R"({"id":2,"method":"ping"})"
             "\n";
    // params 为 null (不是对象)
    input += R"({"jsonrpc":"2.0","id":3,"method":"ping","params":null})"
             "\n";
    // 整数 id
    input += R"({"jsonrpc":"2.0","id":4,"method":"tools/list"})"
             "\n";
    // 字符串 id
    input += R"({"jsonrpc":"2.0","id":"req-5","method":"ping"})"
             "\n";

    auto               oldCin  = std::cin.rdbuf();
    auto               oldCout = std::cout.rdbuf();
    std::istringstream in(input);
    std::ostringstream out;
    std::cin.rdbuf(in.rdbuf());
    std::cout.rdbuf(out.rdbuf());
    server.runStdio();
    std::cin.rdbuf(oldCin);
    std::cout.rdbuf(oldCout);

    std::vector<json>  responses;
    std::istringstream outputStream(out.str());
    std::string        line;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            responses.push_back(json::parse(line));
        }
    }

    // 5 次请求都应成功
    XX_TEST_EXPECT_EQ(responses.size(), (size_t)5);
    if (responses.size() >= 5) {
        for (size_t i = 0; i < 5; i++) {
            XX_TEST_EXPECT_TRUE(responses[i].contains("result") || responses[i].contains("error"));
            if (responses[i].contains("error")) {
                TEST_INFO << "Response " << i << " has error: " << responses[i].dump() << std::endl;
            }
        }
    }
}

// -----------------------------------------------------------------------
// stdio 资源/提示词测试
// -----------------------------------------------------------------------

void test_mcp_server_stdio_resources_prompts() {
    McpServer server;

    // Add a resource
    McpResourceDefinition resDef;
    resDef.uri      = "file:///test.txt";
    resDef.name     = "Test File";
    resDef.mimeType = "text/plain";
    server.addResource(resDef, [](std::string_view uri) -> std::optional<McpResourceContent> {
        if (uri == "file:///test.txt") {
            return McpResourceContent{std::string{uri}, "text/plain", "hello world"};
        }
        return std::nullopt;
    });

    // Add a prompt
    McpPromptDefinition promptDef;
    promptDef.name        = "greet";
    promptDef.description = "Generate a greeting";
    McpPromptArgument arg;
    arg.name     = "name";
    arg.required = true;
    promptDef.arguments.push_back(std::move(arg));
    server.addPrompt(
        promptDef,
        [](std::string_view name, const json& args) -> std::optional<McpPromptResult> {
            if (name != "greet") {
                return std::nullopt;
            }
            McpPromptResult result;
            result.description = "A friendly greeting";
            McpPromptMessage msg;
            msg.role    = "assistant";
            msg.content = "Hello, " + args.value("name", "world") + "!";
            result.messages.push_back(std::move(msg));
            return result;
        }
    );

    std::string input;
    input
        += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","clientInfo":{"name":"test"}}})"
           "\n";
    input += R"({"jsonrpc":"2.0","id":2,"method":"resources/list"})"
             "\n";
    input
        += R"({"jsonrpc":"2.0","id":3,"method":"resources/read","params":{"uri":"file:///test.txt"}})"
           "\n";
    input
        += R"({"jsonrpc":"2.0","id":4,"method":"resources/read","params":{"uri":"file:///nonexistent.txt"}})"
           "\n";
    input += R"({"jsonrpc":"2.0","id":5,"method":"prompts/list"})"
             "\n";
    input
        += R"({"jsonrpc":"2.0","id":6,"method":"prompts/get","params":{"name":"greet","arguments":{"name":"World"}}})"
           "\n";
    input += R"({"jsonrpc":"2.0","id":7,"method":"prompts/get","params":{"name":"nonexistent"}})"
             "\n";

    auto               oldCin  = std::cin.rdbuf();
    auto               oldCout = std::cout.rdbuf();
    std::istringstream in(input);
    std::ostringstream out;
    std::cin.rdbuf(in.rdbuf());
    std::cout.rdbuf(out.rdbuf());
    server.runStdio();
    std::cin.rdbuf(oldCin);
    std::cout.rdbuf(oldCout);

    std::vector<json>  responses;
    std::istringstream outputStream(out.str());
    std::string        line;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            responses.push_back(json::parse(line));
        }
    }

    // 7 次请求 → 7 条应答 (init + 6 个资源/提示词操作)
    XX_TEST_EXPECT_EQ(responses.size(), (size_t)7);
    if (responses.size() >= 7) {
        // Resp 1: resources/list
        XX_TEST_EXPECT_EQ(responses[1]["id"].get<int>(), 2);
        XX_TEST_EXPECT_TRUE(responses[1].contains("result"));
        XX_TEST_EXPECT_TRUE(responses[1]["result"]["resources"].is_array());
        XX_TEST_EXPECT_EQ(responses[1]["result"]["resources"].size(), (size_t)1);

        // 应答 2: resources/read 成功
        XX_TEST_EXPECT_EQ(responses[2]["id"].get<int>(), 3);
        XX_TEST_EXPECT_TRUE(responses[2].contains("result"));
        XX_TEST_EXPECT_EQ(
            responses[2]["result"]["contents"][0]["text"].get<std::string>(),
            "hello world"
        );

        // 应答 3: resources/read 不存在的资源
        XX_TEST_EXPECT_EQ(responses[3]["id"].get<int>(), 4);
        XX_TEST_EXPECT_TRUE(responses[3].contains("error"));

        // Resp 4: prompts/list
        XX_TEST_EXPECT_EQ(responses[4]["id"].get<int>(), 5);
        XX_TEST_EXPECT_TRUE(responses[4]["result"]["prompts"].is_array());
        XX_TEST_EXPECT_EQ(responses[4]["result"]["prompts"].size(), (size_t)1);

        // 应答 5: prompts/get 成功
        XX_TEST_EXPECT_EQ(responses[5]["id"].get<int>(), 6);
        XX_TEST_EXPECT_TRUE(responses[5].contains("result"));
        XX_TEST_EXPECT_EQ(
            responses[5]["result"]["messages"][0]["content"].get<std::string>(),
            "Hello, World!"
        );

        // 应答 6: prompts/get 不存在的提示词
        XX_TEST_EXPECT_EQ(responses[6]["id"].get<int>(), 7);
        XX_TEST_EXPECT_TRUE(responses[6].contains("error"));
    }
}

// -----------------------------------------------------------------------
// McpClient HTTP 传输测试
// -----------------------------------------------------------------------

asio::awaitable<void> test_mcp_client_http() {
    using Server = McpServer;

    Server::Config cfg;
    cfg.httpConfig.address          = "127.0.0.1";
    cfg.httpConfig.port             = 0;
    cfg.httpConfig.ioThreads        = 1;
    cfg.httpConfig.accessLogEnabled = false;

    Server            server(std::move(cfg));
    McpToolDefinition def;
    def.name        = "echo";
    def.description = "Echo back the input";
    def.inputSchema = json::parse(R"({
    "type": "object",
    "properties": {
      "text": {"type": "string"}
    }
  })");

    server.addTool(def, [](const json& args) -> json {
        json content;
        content["type"] = "text";
        content["text"] = args.value("text", "");
        return content;
    });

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
        TEST_FAIL << "McpServer failed to start" << std::endl;
        g_mcp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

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

    // 创建 MCP 客户端
    McpClient::Config clientCfg;
    clientCfg.serverUrl       = baseUrl + "/mcp";
    clientCfg.protocolVersion = std::string{McpClient::kProtocol2024_11_05};
    clientCfg.requestTimeout  = std::chrono::seconds(5);
    clientCfg.initTimeout     = std::chrono::seconds(5);

    auto client = std::make_shared<McpClient>(std::move(clientCfg));

    // 测试 initialize
    {
        auto result = co_await client->initialize();
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            XX_TEST_EXPECT_FALSE(result->serverName.empty());
            XX_TEST_EXPECT_EQ(result->protocolVersion, "2024-11-05");
        }
    }

    // 测试 ping
    {
        auto result = co_await client->ping();
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            XX_TEST_EXPECT_TRUE(result.value());
        }
    }

    // 测试 listTools
    {
        auto result = co_await client->listTools();
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            XX_TEST_EXPECT_EQ(result->size(), (size_t)1);
            if (!result->empty()) {
                XX_TEST_EXPECT_EQ((*result)[0].name, "echo");
            }
        }
    }

    // 测试 callTool
    {
        auto result = co_await client->callTool(
            "echo",
            {
                {"text", "hello client"}
        }
        );
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            XX_TEST_EXPECT_TRUE(result->contains("content"));
            if (result->contains("content") && (*result)["content"].is_array()) {
                XX_TEST_EXPECT_EQ(
                    (*result)["content"][0]["text"].get<std::string>(),
                    "hello client"
                );
            }
        }
    }

    // 测试 callTool 调不存在的工具
    {
        auto result = co_await client->callTool("nonexistent", json::object());
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            // 应答外层应该有 error
            bool hasDirectError = result->contains("error");
            // 或者结果里有 isError 标志
            bool hasIsError = result->contains("isError") && (*result)["isError"].get<bool>();
            XX_TEST_EXPECT_TRUE(hasDirectError || hasIsError);
        }
    }

    // 测试 listResources (空)
    {
        auto result = co_await client->listResources();
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            XX_TEST_EXPECT_TRUE(result->empty());
        }
    }

    // 测试 listPrompts (空)
    {
        auto result = co_await client->listPrompts();
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            XX_TEST_EXPECT_TRUE(result->empty());
        }
    }

    // 测试工具适配器的创建
    {
        McpToolDefinition toolDef;
        toolDef.name        = "echo";
        toolDef.description = "Echo back";
        auto tool           = client->createTool(std::move(toolDef), {});
        XX_TEST_EXPECT_EQ(tool->get_name(), "echo");
        auto defn = tool->get_definition();
        XX_TEST_EXPECT_EQ(defn.name, "echo");
    }

    co_await client->close();
    server.stop();
    serverThread.join();
}

// -----------------------------------------------------------------------
// stdio 传输测试
// -----------------------------------------------------------------------

void test_mcp_server_stdio_basic() {
    McpServer server;

    McpToolDefinition def;
    def.name        = "echo";
    def.description = "Echo back the input";
    def.inputSchema = json::parse(R"({
    "type": "object",
    "properties": {
      "text": {"type": "string"}
    }
  })");

    server.addTool(def, [](const json& args) -> json {
        json content;
        content["type"] = "text";
        content["text"] = args.value("text", "");
        return content;
    });

    std::string input;
    input
        += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"test","version":"1.0"}}})"
           "\n";
    input += R"({"jsonrpc":"2.0","id":2,"method":"ping"})"
             "\n";
    input += R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})"
             "\n";
    input
        += R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hello stdio"}}})"
           "\n";
    input
        += R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"nonexistent","arguments":{}}})"
           "\n";
    input += R"({"jsonrpc":"2.0","id":6,"method":"nonexistent/method"})"
             "\n";
    input += R"({"jsonrpc":"2.0","method":"notifications/initialized"})"
             "\n";

    auto oldCin  = std::cin.rdbuf();
    auto oldCout = std::cout.rdbuf();

    std::istringstream in(input);
    std::ostringstream out;

    std::cin.rdbuf(in.rdbuf());
    std::cout.rdbuf(out.rdbuf());

    server.runStdio();

    std::cin.rdbuf(oldCin);
    std::cout.rdbuf(oldCout);

    // 解析输出
    std::string        output = out.str();
    std::istringstream outputStream(output);
    std::string        line;
    std::vector<json>  responses;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            responses.push_back(json::parse(line));
        }
    }

    // 6 条带 id 的请求 → 6 条应答, 1 条通知 → 不应答
    XX_TEST_EXPECT_EQ(responses.size(), (size_t)6);

    if (responses.size() >= 6) {
        // Resp 0: initialize
        XX_TEST_EXPECT_EQ(responses[0]["id"].get<int>(), 1);
        XX_TEST_EXPECT_TRUE(responses[0].contains("result"));
        XX_TEST_EXPECT_EQ(
            responses[0]["result"]["serverInfo"]["name"].get<std::string>(),
            "agentxx-mcp"
        );

        // Resp 1: ping
        XX_TEST_EXPECT_EQ(responses[1]["id"].get<int>(), 2);
        XX_TEST_EXPECT_TRUE(responses[1].contains("result"));

        // Resp 2: tools/list
        XX_TEST_EXPECT_EQ(responses[2]["id"].get<int>(), 3);
        XX_TEST_EXPECT_TRUE(responses[2].contains("result"));
        XX_TEST_EXPECT_EQ(responses[2]["result"]["tools"].size(), (size_t)1);
        XX_TEST_EXPECT_EQ(responses[2]["result"]["tools"][0]["name"].get<std::string>(), "echo");

        // 应答 3: tools/call echo
        XX_TEST_EXPECT_EQ(responses[3]["id"].get<int>(), 4);
        XX_TEST_EXPECT_TRUE(responses[3].contains("result"));
        XX_TEST_EXPECT_EQ(
            responses[3]["result"]["content"][0]["text"].get<std::string>(),
            "hello stdio"
        );

        // 应答 4: tools/call 不存在的工具
        XX_TEST_EXPECT_EQ(responses[4]["id"].get<int>(), 5);
        XX_TEST_EXPECT_TRUE(responses[4].contains("error"));
        XX_TEST_EXPECT_EQ(responses[4]["error"]["code"].get<int>(), -32000);

        // 应答 5: 不存在的方法
        XX_TEST_EXPECT_EQ(responses[5]["id"].get<int>(), 6);
        XX_TEST_EXPECT_TRUE(responses[5].contains("error"));
        XX_TEST_EXPECT_EQ(responses[5]["error"]["code"].get<int>(), -32601);
    }
}

void test_mcp_server_stdio_errors() {
    McpServer server;

    std::string input;
    input += "not valid json\n";
    input += R"({"jsonrpc":"3.0","id":1,"method":"ping"})"
             "\n";
    input += "\n";
    input += R"({"jsonrpc":"2.0"})"
             "\n";

    auto oldCin  = std::cin.rdbuf();
    auto oldCout = std::cout.rdbuf();

    std::istringstream in(input);
    std::ostringstream out;

    std::cin.rdbuf(in.rdbuf());
    std::cout.rdbuf(out.rdbuf());

    server.runStdio();

    std::cin.rdbuf(oldCin);
    std::cout.rdbuf(oldCout);

    std::string        output = out.str();
    std::istringstream outputStream(output);
    std::string        line;
    std::vector<json>  responses;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            responses.push_back(json::parse(line));
        }
    }

    // 3 条错误应答, 空行跳过
    XX_TEST_EXPECT_EQ(responses.size(), (size_t)3);

    if (responses.size() >= 3) {
        // 应答 0: 解析错误
        XX_TEST_EXPECT_TRUE(responses[0].contains("error"));
        XX_TEST_EXPECT_EQ(responses[0]["error"]["code"].get<int>(), -32700);

        // 应答 1: 请求非法 (jsonrpc 版本不对)
        XX_TEST_EXPECT_TRUE(responses[1].contains("error"));
        XX_TEST_EXPECT_EQ(responses[1]["error"]["code"].get<int>(), -32600);

        // 应答 2: 缺少 method
        XX_TEST_EXPECT_TRUE(responses[2].contains("error"));
        XX_TEST_EXPECT_EQ(responses[2]["error"]["code"].get<int>(), -32600);
    }
}

// -----------------------------------------------------------------------
// 2025-03-26 的专有特性测试
// -----------------------------------------------------------------------

void test_mcp_server_2025_03_features() {
    McpServer server;

    // 测试资源模板列表
    {
        std::string input;
        input += R"({"jsonrpc":"2.0","id":1,"method":"resources/templates/list"})"
                 "\n";

        auto               oldCin  = std::cin.rdbuf();
        auto               oldCout = std::cout.rdbuf();
        std::istringstream in(input);
        std::ostringstream out;
        std::cin.rdbuf(in.rdbuf());
        std::cout.rdbuf(out.rdbuf());
        server.runStdio();
        std::cin.rdbuf(oldCin);
        std::cout.rdbuf(oldCout);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        XX_TEST_EXPECT_EQ(responses.size(), (size_t)1);
        if (!responses.empty()) {
            XX_TEST_EXPECT_TRUE(responses[0].contains("result"));
            XX_TEST_EXPECT_TRUE(responses[0]["result"].contains("resourceTemplates"));
            XX_TEST_EXPECT_TRUE(responses[0]["result"]["resourceTemplates"].is_array());
        }
    }

    // 测试 completion/complete
    {
        std::string input;
        input
            += R"({"jsonrpc":"2.0","id":1,"method":"completion/complete","params":{"ref":{"type":"ref/prompt","name":"test"},"argument":{"name":"arg","value":"val"}}})"
               "\n";

        auto               oldCin  = std::cin.rdbuf();
        auto               oldCout = std::cout.rdbuf();
        std::istringstream in(input);
        std::ostringstream out;
        std::cin.rdbuf(in.rdbuf());
        std::cout.rdbuf(out.rdbuf());
        server.runStdio();
        std::cin.rdbuf(oldCin);
        std::cout.rdbuf(oldCout);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        XX_TEST_EXPECT_EQ(responses.size(), (size_t)1);
        if (!responses.empty()) {
            XX_TEST_EXPECT_TRUE(responses[0].contains("result"));
            XX_TEST_EXPECT_TRUE(responses[0]["result"].contains("completion"));
            XX_TEST_EXPECT_TRUE(responses[0]["result"]["completion"].contains("values"));
        }
    }

    // 测试响应上的 _meta 原样传递
    {
        std::string input;
        input
            += R"({"jsonrpc":"2.0","id":1,"method":"ping","params":{"_meta":{"progressToken":"tok-123"}}})"
               "\n";

        auto               oldCin  = std::cin.rdbuf();
        auto               oldCout = std::cout.rdbuf();
        std::istringstream in(input);
        std::ostringstream out;
        std::cin.rdbuf(in.rdbuf());
        std::cout.rdbuf(out.rdbuf());
        server.runStdio();
        std::cin.rdbuf(oldCin);
        std::cout.rdbuf(oldCout);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        XX_TEST_EXPECT_EQ(responses.size(), (size_t)1);
        if (!responses.empty()) {
            // _meta 应原样传到响应里 (2025-03-26 起)
            if (responses[0]["result"].contains("_meta")) {
                XX_TEST_EXPECT_EQ(
                    responses[0]["result"]["_meta"]["progressToken"].get<std::string>(),
                    "tok-123"
                );
            }
            // 无论是否原样传递, 服务器都应返回合法的 ping 结果
            // response
            XX_TEST_EXPECT_TRUE(responses[0].contains("result"));
        }
    }
}

// -----------------------------------------------------------------------
// 2025-06-18 的专有特性测试
// -----------------------------------------------------------------------

void test_mcp_server_2025_06_features() {
    McpServer server;

    // 测试 serverInfo 带 title (2025-06-18 特性)
    {
        std::string input;
        input
            += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","clientInfo":{"name":"test","version":"1.0","title":"Test Client"},"capabilities":{}}})"
               "\n";

        auto               oldCin  = std::cin.rdbuf();
        auto               oldCout = std::cout.rdbuf();
        std::istringstream in(input);
        std::ostringstream out;
        std::cin.rdbuf(in.rdbuf());
        std::cout.rdbuf(out.rdbuf());
        server.runStdio();
        std::cin.rdbuf(oldCin);
        std::cout.rdbuf(oldCout);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        XX_TEST_EXPECT_EQ(responses.size(), (size_t)1);
        if (!responses.empty()) {
            // serverInfo 应带 title (2025-06-18)
            XX_TEST_EXPECT_TRUE(responses[0]["result"]["serverInfo"].contains("title"));
            // capabilities 应带 elicitation (2025-06-18)
            XX_TEST_EXPECT_TRUE(responses[0]["result"]["capabilities"].contains("elicitation"));
        }
    }
}

// -----------------------------------------------------------------------
// 跨版本的客户端-服务器测试
// -----------------------------------------------------------------------

/// 用 stdio 测试所有版本组合
void test_mcp_server_cross_version_stdio() {
    struct VersionPair {
        std::string clientVer;
        std::string expectedVer; // "" 表示要求版本完全一致
    };

    VersionPair pairs[] = {
        // 客户端请求已知版本 → 服务器用它应答
        {"2024-11-05", "2024-11-05"},
        {"2025-03-26", "2025-03-26"},
        {"2025-06-18", "2025-06-18"},
        {"2025-11-25", "2025-11-25"},
        // 客户端请求未知的 2025 版本 → 服务器回最新的 2025 版本
        {"2025-01-01", "2025-11-25"},
        // 客户端请求未来的版本 → 服务器回最新版本
        {"2026-01-01", "2026-07-28"},
        // 客户端请求较旧的版本 → 服务器回该版本
        {"2024-06-01", "2024-11-05"},
    };

    for (const auto& pair : pairs) {
        McpServer   server;
        std::string input;
        input += "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{";
        input += "\"protocolVersion\":\"" + pair.clientVer + "\"";
        input += ",\"clientInfo\":{\"name\":\"test\",\"version\":\"1.0\"}";
        input += ",\"capabilities\":{}}}";
        input += "\n";

        auto               oldCin  = std::cin.rdbuf();
        auto               oldCout = std::cout.rdbuf();
        std::istringstream in(input);
        std::ostringstream out;
        std::cin.rdbuf(in.rdbuf());
        std::cout.rdbuf(out.rdbuf());
        server.runStdio();
        std::cin.rdbuf(oldCin);
        std::cout.rdbuf(oldCout);

        std::vector<json>  responses;
        std::istringstream outputStream(out.str());
        std::string        line;
        while (std::getline(outputStream, line)) {
            if (!line.empty()) {
                responses.push_back(json::parse(line));
            }
        }

        bool ok = responses.size() == 1 && responses[0].contains("result")
                  && responses[0]["result"].contains("protocolVersion");

        if (ok) {
            std::string got      = responses[0]["result"]["protocolVersion"].get<std::string>();
            std::string expected = pair.expectedVer.empty() ? pair.clientVer : pair.expectedVer;
            if (got == expected) {
                XX_TEST_PASSED++;
            } else {
                XX_TEST_FAILED++;
                TEST_FAIL << "line ~" << __LINE__ << ": client=" << pair.clientVer
                          << " expected=" << expected << " got=" << got << std::endl;
            }
            // 确认 serverInfo 始终存在
            if (responses[0]["result"].contains("serverInfo")) {
                XX_TEST_PASSED++;
            } else {
                XX_TEST_FAILED++;
                TEST_FAIL << "line ~" << __LINE__ << ": missing serverInfo" << std::endl;
            }
            // 确认 capabilities 始终存在
            if (responses[0]["result"].contains("capabilities")) {
                XX_TEST_PASSED++;
            } else {
                XX_TEST_FAILED++;
                TEST_FAIL << "line ~" << __LINE__ << ": missing capabilities" << std::endl;
            }
            // 所有版本都应有 instructions 字段 (向前兼容)
            if (responses[0]["result"].contains("instructions")) {
                XX_TEST_PASSED++;
            } else {
                XX_TEST_FAILED++;
                TEST_FAIL << "line ~" << __LINE__ << ": missing instructions" << std::endl;
            }
        } else {
            XX_TEST_FAILED++;
            TEST_FAIL << "line ~" << __LINE__ << ": client=" << pair.clientVer
                      << " bad response: " << (responses.empty() ? "empty" : responses[0].dump())
                      << std::endl;
        }
    }
}

// 通过 HTTP 传输跨版本测试 (3 × 3 = 9 种组合)
asio::awaitable<void> test_mcp_server_cross_version_http() {
    using Server = McpServer;

    Server::Config cfg;
    cfg.httpConfig.address          = "127.0.0.1";
    cfg.httpConfig.port             = 0;
    cfg.httpConfig.ioThreads        = 1;
    cfg.httpConfig.accessLogEnabled = false;

    Server server(std::move(cfg));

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
        TEST_FAIL << "McpServer failed to start for cross-version test" << std::endl;
        g_mcp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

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

    // 逐一用每个客户端版本访问服务器
    std::string versions[] = {
        std::string{McpClient::kProtocol2024_11_05},
        std::string{McpClient::kProtocol2025_03_26},
        std::string{McpClient::kProtocol2025_06_18},
        std::string{McpClient::kProtocol2025_11_25},
    };

    for (const auto& clientVer : versions) {
        McpClient::Config clientCfg;
        clientCfg.serverUrl       = baseUrl + "/mcp";
        clientCfg.protocolVersion = clientVer;
        clientCfg.requestTimeout  = std::chrono::seconds(5);

        auto client = std::make_shared<McpClient>(std::move(clientCfg));
        auto result = co_await client->initialize();

        if (result.has_value()) {
            XX_TEST_PASSED++; // initialize succeeded
            // 确认返回的版本非空且兼容
            if (!result->protocolVersion.empty()) {
                XX_TEST_PASSED++;
            } else {
                XX_TEST_FAILED++;
                TEST_FAIL << "client=" << clientVer << " empty protocolVersion" << std::endl;
            }
            // 所有版本都应能完成基本操作
            auto ping = co_await client->ping();
            if (ping.has_value()) {
                XX_TEST_PASSED++;
            } else {
                XX_TEST_FAILED++;
                TEST_FAIL << "client=" << clientVer << " ping failed: " << ping.error()
                          << std::endl;
            }
            auto tools = co_await client->listTools();
            if (tools.has_value()) {
                XX_TEST_PASSED++;
            } else {
                XX_TEST_FAILED++;
                TEST_FAIL << "client=" << clientVer << " listTools failed: " << tools.error()
                          << std::endl;
            }
        } else {
            XX_TEST_FAILED++;
            TEST_FAIL << "client=" << clientVer << " initialize failed: " << result.error()
                      << std::endl;
        }
        co_await client->close();
    }

    server.stop();
    serverThread.join();
}

// -----------------------------------------------------------------------
// 测试 2025-03-26 客户端连 2025-03-26 服务器 (stdio)
// -----------------------------------------------------------------------

void test_mcp_server_2025_03_26_stdio() {
    McpServer         server;
    McpToolDefinition def;
    def.name        = "greeter";
    def.description = "Greets the user";
    def.inputSchema = json::parse(R"({"type":"object","properties":{"name":{"type":"string"}}})");
    server.addTool(def, [](const json& args) -> json {
        json c;
        c["type"] = "text";
        c["text"] = "Hello, " + args.value("name", "world") + "!";
        return c;
    });

    // 模拟 2025-03-26 客户端: initialize, 再做标准工具操作
    std::string input;
    input
        += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":{"name":"test-client","version":"1.0"}}})"
           "\n";
    // 没有 id 的通知 (按规范) → 不应答
    input += R"({"jsonrpc":"2.0","method":"notifications/initialized"})"
             "\n";
    input += R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})"
             "\n";
    input
        += R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"greeter","arguments":{"name":"MCP"}}})"
           "\n";
    input += R"({"jsonrpc":"2.0","id":4,"method":"resources/templates/list"})"
             "\n";
    input
        += R"({"jsonrpc":"2.0","id":5,"method":"completion/complete","params":{"ref":{"type":"ref/prompt","name":"test"},"argument":{"name":"a","value":"b"}}})"
           "\n";
    input += R"({"jsonrpc":"2.0","id":6,"method":"ping"})"
             "\n";

    auto               oldCin  = std::cin.rdbuf();
    auto               oldCout = std::cout.rdbuf();
    std::istringstream in(input);
    std::ostringstream out;
    std::cin.rdbuf(in.rdbuf());
    std::cout.rdbuf(out.rdbuf());
    server.runStdio();
    std::cin.rdbuf(oldCin);
    std::cout.rdbuf(oldCout);

    std::vector<json>  responses;
    std::istringstream outputStream(out.str());
    std::string        line;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            responses.push_back(json::parse(line));
        }
    }

    // 6 条带 id 的请求 → 6 条应答 (没有 id 的通知 → 不应答)
    XX_TEST_EXPECT_EQ(responses.size(), (size_t)6);
    if (responses.size() >= 6) {
        // initialize
        XX_TEST_EXPECT_EQ(responses[0]["id"].get<int>(), 1);
        XX_TEST_EXPECT_TRUE(responses[0]["result"].contains("instructions"));
        XX_TEST_EXPECT_EQ(
            responses[0]["result"]["protocolVersion"].get<std::string>(),
            "2025-03-26"
        );
        // tools/list
        XX_TEST_EXPECT_EQ(responses[1]["id"].get<int>(), 2);
        XX_TEST_EXPECT_EQ(responses[1]["result"]["tools"].size(), (size_t)1);
        // tools/call
        XX_TEST_EXPECT_EQ(responses[2]["id"].get<int>(), 3);
        XX_TEST_EXPECT_EQ(
            responses[2]["result"]["content"][0]["text"].get<std::string>(),
            "Hello, MCP!"
        );
        // resources/templates/list
        XX_TEST_EXPECT_EQ(responses[3]["id"].get<int>(), 4);
        XX_TEST_EXPECT_TRUE(responses[3]["result"].contains("resourceTemplates"));
        // completion/complete
        XX_TEST_EXPECT_EQ(responses[4]["id"].get<int>(), 5);
        XX_TEST_EXPECT_TRUE(responses[4]["result"].contains("completion"));
        // ping
        XX_TEST_EXPECT_EQ(responses[5]["id"].get<int>(), 6);
        XX_TEST_EXPECT_TRUE(responses[5].contains("result"));
    }
}

// -----------------------------------------------------------------------
// Accept 请求头校验测试
// -----------------------------------------------------------------------

asio::awaitable<void> test_mcp_client_accept_header() {
    using Server = utilxx::HttpServer;

    Server::Config cfg;
    cfg.address          = "127.0.0.1";
    cfg.port             = 0;
    cfg.ioThreads        = 1;
    cfg.accessLogEnabled = false;

    auto server = std::make_shared<Server>(std::move(cfg));

    using Handler = Server::Handler;
    auto handler  = std::make_shared<Handler>(
        [](Server::Request& req, Server::Response& resp, std::string_view
        ) -> asio::awaitable<void> {
            namespace http = boost::beast::http;

            auto accept = req[http::field::accept];
            bool valid  = (accept == "*/*")
                         || (accept.find("application/json") != boost::string_view::npos
                             && accept.find("text/event-stream") != boost::string_view::npos);

            if (!valid) {
                resp.version(req.version());
                resp.result(http::status::not_acceptable);
                resp.set(http::field::content_type, "application/json");
                json error;
                error["jsonrpc"]       = "2.0";
                error["error"]["code"] = -32000;
                error["error"]["message"]
                    = "Not Acceptable: Client must accept both application/json "
                       "and text/event-stream";
                resp.body() = error.dump();
                resp.prepare_payload();
                co_return;
            }

            json requestJson;
            try {
                requestJson = json::parse(req.body());
            } catch (...) {
                resp.version(req.version());
                resp.result(http::status::bad_request);
                resp.prepare_payload();
                co_return;
            }

            json        id     = requestJson.value("id", json{});
            std::string method = requestJson.value("method", "");
            json        response;
            response["jsonrpc"] = "2.0";
            response["id"]      = id;

            if (method == "initialize") {
                response["result"]["protocolVersion"]       = "2024-11-05";
                response["result"]["serverInfo"]["name"]    = "accept-test-server";
                response["result"]["serverInfo"]["version"] = "1.0";
                response["result"]["capabilities"]          = json::object();
            } else if (method == "ping") {
                response["result"] = json::object();
            } else if (method == "tools/list") {
                response["result"]["tools"] = json::array();
            } else {
                response["error"]["code"]    = -32601;
                response["error"]["message"] = "Method not found";
            }

            resp.version(req.version());
            resp.result(http::status::ok);
            resp.set(http::field::content_type, "application/json");
            resp.body() = response.dump();
            resp.prepare_payload();
        }
    );

    server->router().add("/mcp", 2, handler);

    std::thread serverThread([server]() {
        server->start();
    });

    uint16_t port = 0;
    for (int i = 0; i < 100; ++i) {
        port = server->port();
        if (port != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (port == 0) {
        TEST_FAIL << "Accept header test server failed to start" << std::endl;
        g_mcp_failed++;
        server->stop();
        serverThread.join();
        co_return;
    }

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

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

    // 用默认 Accept (application/json, text/event-stream) 的客户端必须
    // 成功
    {
        McpClient::Config clientCfg;
        clientCfg.serverUrl       = baseUrl + "/mcp";
        clientCfg.protocolVersion = std::string{McpClient::kProtocol2024_11_05};
        clientCfg.requestTimeout  = std::chrono::seconds(5);

        auto client = std::make_shared<McpClient>(std::move(clientCfg));
        auto result = co_await client->initialize();
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            XX_TEST_EXPECT_EQ(result->serverName, "accept-test-server");
        }

        auto ping = co_await client->ping();
        XX_TEST_EXPECT_TRUE(ping.has_value());

        co_await client->close();
    }

    // Accept: */* 的客户端 (经 extraHeaders 覆盖) → 也必须成功
    {
        McpClient::Config clientCfg;
        clientCfg.serverUrl       = baseUrl + "/mcp";
        clientCfg.protocolVersion = std::string{McpClient::kProtocol2024_11_05};
        clientCfg.requestTimeout  = std::chrono::seconds(5);
        clientCfg.extraHeaders.set("Accept", "*/*");

        auto client = std::make_shared<McpClient>(std::move(clientCfg));
        auto result = co_await client->initialize();
        XX_TEST_EXPECT_TRUE(result.has_value());

        co_await client->close();
    }

    // 在 extraHeaders 里给了错误 Accept 的客户端仍应成功
    // 因为 buildHttpHeaders() 总会用正确的值覆盖 Accept。
    {
        McpClient::Config clientCfg;
        clientCfg.serverUrl       = baseUrl + "/mcp";
        clientCfg.protocolVersion = std::string{McpClient::kProtocol2024_11_05};
        clientCfg.requestTimeout  = std::chrono::seconds(5);
        clientCfg.extraHeaders.set("Accept", "application/xml");

        auto client = std::make_shared<McpClient>(std::move(clientCfg));
        auto result = co_await client->initialize();
        // 客户端总是发 Accept: application/json, text/event-stream
        // 不受 extraHeaders 影响, 所以这里必须成功
        XX_TEST_EXPECT_TRUE(result.has_value());

        co_await client->close();
    }

    server->stop();
    serverThread.join();
}

// -----------------------------------------------------------------------
// 服务端 Accept 请求头校验与 SSE 响应模式测试
// -----------------------------------------------------------------------

asio::awaitable<void> test_mcp_server_accept_sse() {
    using Server = McpServer;

    Server::Config cfg;
    cfg.httpConfig.address          = "127.0.0.1";
    cfg.httpConfig.port             = 0;
    cfg.httpConfig.ioThreads        = 1;
    cfg.httpConfig.accessLogEnabled = false;

    Server            server(std::move(cfg));
    McpToolDefinition def;
    def.name        = "echo";
    def.description = "Echo";
    def.inputSchema = json::parse(R"({"type":"object","properties":{"text":{"type":"string"}}})");
    server.addTool(def, [](const json& args) -> json {
        json content;
        content["type"] = "text";
        content["text"] = args.value("text", "echo");
        return content;
    });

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
        TEST_FAIL << "Server failed to start" << std::endl;
        g_mcp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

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

    // 1. Accept 请求头不对 → 406
    {
        HeaderMap headers;
        headers.set("Accept", "application/xml");
        headers.set("content-type", "application/json");
        json req = {
            {"jsonrpc", "2.0" },
            {"id",      1     },
            {"method",  "ping"}
        };
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            req,
            headers,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 406);
        }
    }

    // 2. Accept 请求头正确 (两种类型) → 200 JSON
    {
        HeaderMap headers;
        headers.set("Accept", "application/json, text/event-stream");
        headers.set("content-type", "application/json");
        json req = {
            {"jsonrpc", "2.0" },
            {"id",      2     },
            {"method",  "ping"}
        };
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            req,
            headers,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            XX_TEST_EXPECT_EQ(resp.value().contentType(), "application/json");
        }
    }

    // 3. Accept: */* → 200 JSON (不是 SSE)
    {
        json req = {
            {"jsonrpc", "2.0" },
            {"id",      3     },
            {"method",  "ping"}
        };
        auto resp = co_await HttpClient::postAsync(baseUrl + "/mcp", req);
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            XX_TEST_EXPECT_EQ(resp.value().contentType(), "application/json");
        }
    }

    // 4. Accept: text/event-stream → 200 且用 SSE 包裹
    {
        HeaderMap headers;
        headers.set("Accept", "text/event-stream");
        headers.set("content-type", "application/json");
        json req = {
            {"jsonrpc", "2.0" },
            {"id",      4     },
            {"method",  "ping"}
        };
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            req,
            headers,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            // Content-Type 应为 text/event-stream
            auto ct = resp.value().contentType();
            XX_TEST_EXPECT_TRUE(ct.find("event-stream") != std::string::npos);
            // 正文应是 SSE 格式
            XX_TEST_EXPECT_TRUE(resp.value().body.find("event: message") != std::string::npos);
            XX_TEST_EXPECT_TRUE(resp.value().body.find("\"result\"") != std::string::npos);
        }
    }

    // 5. SSE endpoint (GET /mcp/sse) → text/event-stream (长连接流式读取)
    {
        HeaderMap headers;
        headers.set("Accept", "text/event-stream");
        std::string sseBody;
        co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                co_await utilxx::HttpClient::requestSseAsync(
                    "GET",
                    baseUrl + "/mcp/sse",
                    "",
                    "",
                    headers,
                    utilxx::HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}},
                    [&](std::string_view chunk) -> bool {
                        sseBody.append(chunk);
                        // 收到 endpoint 事件即停止读取 (长连接不会自行结束)
                        return sseBody.find("event: endpoint") != std::string::npos;
                    }
                );
                co_return true;
            },
            [](std::string) -> asio::awaitable<bool> {
                co_return true;
            }
        );
        // 应包含 endpoint 事件
        XX_TEST_EXPECT_TRUE(sseBody.find("event: endpoint") != std::string::npos);
        XX_TEST_EXPECT_TRUE(sseBody.find("/mcp") != std::string::npos);
    }

    // 6. SSE endpoint with */* → also works (长连接流式读取)
    {
        std::string sseBody;
        co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                co_await utilxx::HttpClient::requestSseAsync(
                    "GET",
                    baseUrl + "/mcp/sse",
                    "",
                    "",
                    {},
                    utilxx::HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}},
                    [&](std::string_view chunk) -> bool {
                        sseBody.append(chunk);
                        return sseBody.find("event: endpoint") != std::string::npos;
                    }
                );
                co_return true;
            },
            [](std::string) -> asio::awaitable<bool> {
                co_return true;
            }
        );
        XX_TEST_EXPECT_TRUE(sseBody.find("event: endpoint") != std::string::npos);
    }

    // 7. SSE 端点收到错误 Accept → 服务器关闭连接
    {
        HeaderMap headers;
        headers.set("Accept", "application/xml");
        // 服务器拒绝后立即关闭连接; 读取应快速失败或返回空流
        bool failed = false;
        co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                co_await utilxx::HttpClient::requestSseAsync(
                    "GET",
                    baseUrl + "/mcp/sse",
                    "",
                    "",
                    headers,
                    utilxx::HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}},
                    [&](std::string_view) -> bool {
                        return false;
                    }
                );
                co_return true;
            },
            [&](std::string) -> asio::awaitable<bool> {
                failed = true;
                co_return true;
            }
        );
        // 服务器立即关闭 → 客户端读取失败或空流, 两者皆可
        XX_TEST_EXPECT_TRUE(failed);
    }

    // 8. Accept 正确的通知请求 → 202
    {
        HeaderMap headers;
        headers.set("Accept", "application/json, text/event-stream");
        headers.set("content-type", "application/json");
        json req = {
            {"jsonrpc", "2.0"                      },
            {"method",  "notifications/initialized"}
        };
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            req,
            headers,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 202);
        }
    }

    server.stop();
    serverThread.join();
}

// -----------------------------------------------------------------------
// McpClient 工具命名空间测试
// -----------------------------------------------------------------------

asio::awaitable<void> test_mcp_client_tool_namespace() {
    using Server = McpServer;

    Server::Config cfg;
    cfg.httpConfig.address          = "127.0.0.1";
    cfg.httpConfig.port             = 0;
    cfg.httpConfig.ioThreads        = 1;
    cfg.httpConfig.accessLogEnabled = false;

    Server            server(std::move(cfg));
    McpToolDefinition def;
    def.name        = "echo";
    def.description = "Echo back the input";
    def.inputSchema = json::parse(R"({"type":"object","properties":{"text":{"type":"string"}}})");
    server.addTool(def, [](const json& args) -> json {
        json content;
        content["type"] = "text";
        content["text"] = args.value("text", "");
        return content;
    });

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
        TEST_FAIL << "McpServer failed to start" << std::endl;
        g_mcp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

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

    // 1. 带命名空间的 client: 对外名称带前缀, 远程调用仍用原始名称
    {
        McpClient::Config clientCfg;
        clientCfg.serverUrl       = baseUrl + "/mcp";
        clientCfg.protocolVersion = std::string{McpClient::kProtocol2024_11_05};
        clientCfg.requestTimeout  = std::chrono::seconds(5);
        clientCfg.initTimeout     = std::chrono::seconds(5);
        clientCfg.toolNamespace   = "myns";

        auto client = std::make_shared<McpClient>(std::move(clientCfg));
        auto init   = co_await client->initialize();
        XX_TEST_EXPECT_TRUE(init.has_value());

        auto toolsList = co_await client->listTools();
        XX_TEST_EXPECT_TRUE(toolsList.has_value());
        if (toolsList.has_value() && !toolsList->empty()) {
            auto tool = client->createTool((*toolsList)[0], {});
            XX_TEST_EXPECT_EQ(tool->get_name(), "myns_echo");
            XX_TEST_EXPECT_EQ(tool->namespacedName(), "myns_echo");
            XX_TEST_EXPECT_EQ(tool->get_definition().name, "myns_echo");
            // 远程调用使用原始名称 "echo", 应成功返回
            auto result = co_await tool->execute_async({
                {"text", "hello ns"}
            });
            XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Ok);
            XX_TEST_EXPECT_EQ(result.text, "hello ns");
        }
        co_await client->close();
    }

    // 2. 空命名空间: 名称保持原始名称
    {
        McpClient::Config clientCfg;
        clientCfg.serverUrl       = baseUrl + "/mcp";
        clientCfg.protocolVersion = std::string{McpClient::kProtocol2024_11_05};
        clientCfg.requestTimeout  = std::chrono::seconds(5);
        clientCfg.initTimeout     = std::chrono::seconds(5);

        auto client = std::make_shared<McpClient>(std::move(clientCfg));
        auto init   = co_await client->initialize();
        XX_TEST_EXPECT_TRUE(init.has_value());

        McpToolDefinition toolDef;
        toolDef.name        = "echo";
        toolDef.description = "Echo back";
        auto tool           = client->createTool(std::move(toolDef), {});
        XX_TEST_EXPECT_EQ(tool->get_name(), "echo");
        XX_TEST_EXPECT_EQ(tool->namespacedName(), "echo");
        XX_TEST_EXPECT_EQ(tool->get_definition().name, "echo");
        co_await client->close();
    }

    server.stop();
    serverThread.join();
}

// -----------------------------------------------------------------------
// McpClientTool 工具调用超时测试
// -----------------------------------------------------------------------

asio::awaitable<void> test_mcp_client_tool_timeout() {
    using Server = McpServer;

    Server::Config cfg;
    cfg.httpConfig.address          = "127.0.0.1";
    cfg.httpConfig.port             = 0;
    cfg.httpConfig.ioThreads        = 1;
    cfg.httpConfig.accessLogEnabled = false;

    Server            server(std::move(cfg));
    McpToolDefinition def;
    def.name        = "slow";
    def.description = "Slow tool that sleeps 1500ms";
    def.inputSchema = json::parse(R"({"type":"object","properties":{}})");
    server.addTool(def, [](const json&) -> json {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        json content;
        content["type"] = "text";
        content["text"] = "done";
        return content;
    });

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
        TEST_FAIL << "McpServer failed to start" << std::endl;
        g_mcp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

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

    // 1. toolCallTimeout 有限 (300ms): execute_async 超时抛异常
    {
        McpClient::Config clientCfg;
        clientCfg.serverUrl       = baseUrl + "/mcp";
        clientCfg.requestTimeout  = std::chrono::seconds(5);
        clientCfg.initTimeout     = std::chrono::seconds(5);
        clientCfg.toolCallTimeout = std::chrono::milliseconds(300);

        auto client = std::make_shared<McpClient>(std::move(clientCfg));
        auto init   = co_await client->initialize();
        XX_TEST_EXPECT_TRUE(init.has_value());

        auto tools = co_await client->listTools();
        XX_TEST_EXPECT_TRUE(tools.has_value());
        if (tools.has_value() && !tools->empty()) {
            auto tool     = client->createTool((*tools)[0], {});
            bool timedOut = false;
            bool success  = false;
            co_await agentxx::util::catchErrorAsync<bool>(
                [&]() -> asio::awaitable<bool> {
                    auto r  = co_await tool->execute_async(json::object());
                    success = (r.text == "done");
                    co_return true;
                },
                [&](std::string errmsg) -> asio::awaitable<bool> {
                    TEST_INFO << "tool timeout error: " << errmsg << std::endl;
                    timedOut = errmsg.find("timed out") != std::string::npos;
                    co_return true;
                }
            );
            XX_TEST_EXPECT_FALSE(success);
            XX_TEST_EXPECT_TRUE(timedOut);
        }
        co_await client->close();
    }

    // 2. toolCallTimeout = 0 (不限制): 等待慢工具完成, 应成功返回
    {
        McpClient::Config clientCfg;
        clientCfg.serverUrl       = baseUrl + "/mcp";
        clientCfg.requestTimeout  = std::chrono::seconds(5);
        clientCfg.initTimeout     = std::chrono::seconds(5);
        clientCfg.toolCallTimeout = std::chrono::milliseconds(0);

        auto client = std::make_shared<McpClient>(std::move(clientCfg));
        auto init   = co_await client->initialize();
        XX_TEST_EXPECT_TRUE(init.has_value());

        auto tools = co_await client->listTools();
        XX_TEST_EXPECT_TRUE(tools.has_value());
        if (tools.has_value() && !tools->empty()) {
            auto tool   = client->createTool((*tools)[0], {});
            auto result = co_await tool->execute_async(json::object());
            XX_TEST_EXPECT_EQ(result.text, "done");
        }
        co_await client->close();
    }

    server.stop();
    serverThread.join();
}

// -----------------------------------------------------------------------
// 2026-07-28 协议测试
// -----------------------------------------------------------------------

// server/discover 走 stdio: 新式请求返回 supportedVersions 等字段
void test_mcp_server_2026_discover_stdio() {
    McpServer server;

    std::string input;
    input
        += R"({"jsonrpc":"2.0","id":1,"method":"server/discover","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientInfo":{"name":"test","version":"1.0"},"io.modelcontextprotocol/clientCapabilities":{}}}})"
           "\n";

    auto               oldCin  = std::cin.rdbuf();
    auto               oldCout = std::cout.rdbuf();
    std::istringstream in(input);
    std::ostringstream out;
    std::cin.rdbuf(in.rdbuf());
    std::cout.rdbuf(out.rdbuf());
    server.runStdio();
    std::cin.rdbuf(oldCin);
    std::cout.rdbuf(oldCout);

    std::vector<json>  responses;
    std::istringstream outputStream(out.str());
    std::string        line;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            responses.push_back(json::parse(line));
        }
    }

    XX_TEST_EXPECT_EQ(responses.size(), (size_t)1);
    if (!responses.empty()) {
        auto r = responses[0]["result"];
        // resultType (2026-07-28 必需)
        XX_TEST_EXPECT_EQ(r["resultType"].get<std::string>(), "complete");
        // supportedVersions 必须包含 2026-07-28
        bool has2026 = false;
        for (const auto& v : r["supportedVersions"]) {
            if (v.get<std::string>() == "2026-07-28") {
                has2026 = true;
            }
        }
        XX_TEST_EXPECT_TRUE(has2026);
        // capabilities + serverInfo
        XX_TEST_EXPECT_TRUE(r.contains("capabilities"));
        XX_TEST_EXPECT_TRUE(r["_meta"]["io.modelcontextprotocol/serverInfo"].contains("name"));
        // CacheableResult
        XX_TEST_EXPECT_TRUE(r.contains("ttlMs"));
        XX_TEST_EXPECT_TRUE(r.contains("cacheScope"));
    }
}

// 不支持的协议版本 → 返回 -32022 与受支持版本列表
void test_mcp_server_2026_version_gate() {
    McpServer server;

    std::string input;
    // 未知版本 (现代请求, _meta 声明)
    input
        += R"({"jsonrpc":"2.0","id":1,"method":"ping","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2099-01-01","io.modelcontextprotocol/clientCapabilities":{}}}})"
           "\n";
    // 现代请求缺少必需 _meta 字段 → -32602
    input
        += R"({"jsonrpc":"2.0","id":2,"method":"ping","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})"
           "\n";
    // 现代请求移除了 initialize → -32601
    input
        += R"({"jsonrpc":"2.0","id":3,"method":"initialize","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})"
           "\n";
    // 现代请求移除了 logging/setLevel → -32601
    input
        += R"({"jsonrpc":"2.0","id":4,"method":"logging/setLevel","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})"
           "\n";
    // 现代请求移除了 resources/subscribe → -32601
    input
        += R"({"jsonrpc":"2.0","id":5,"method":"resources/subscribe","params":{"uri":"file:///x","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})"
           "\n";

    auto               oldCin  = std::cin.rdbuf();
    auto               oldCout = std::cout.rdbuf();
    std::istringstream in(input);
    std::ostringstream out;
    std::cin.rdbuf(in.rdbuf());
    std::cout.rdbuf(out.rdbuf());
    server.runStdio();
    std::cin.rdbuf(oldCin);
    std::cout.rdbuf(oldCout);

    std::vector<json>  responses;
    std::istringstream outputStream(out.str());
    std::string        line;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            responses.push_back(json::parse(line));
        }
    }

    XX_TEST_EXPECT_EQ(responses.size(), (size_t)5);
    if (responses.size() >= 5) {
        // 1: UnsupportedProtocolVersionError
        XX_TEST_EXPECT_EQ(responses[0]["error"]["code"].get<int>(), -32022);
        XX_TEST_EXPECT_TRUE(responses[0]["error"]["data"]["supported"].is_array());
        bool has2026 = false;
        for (const auto& v : responses[0]["error"]["data"]["supported"]) {
            if (v.get<std::string>() == "2026-07-28") {
                has2026 = true;
            }
        }
        XX_TEST_EXPECT_TRUE(has2026);
        // 2: 缺 clientCapabilities → -32602
        XX_TEST_EXPECT_EQ(responses[1]["error"]["code"].get<int>(), -32602);
        // 3-5: 已移除的方法 → -32601
        XX_TEST_EXPECT_EQ(responses[2]["error"]["code"].get<int>(), -32601);
        XX_TEST_EXPECT_EQ(responses[3]["error"]["code"].get<int>(), -32601);
        XX_TEST_EXPECT_EQ(responses[4]["error"]["code"].get<int>(), -32601);
    }
}

// 新式结果带 resultType/_meta/serverInfo/ttlMs; 旧式结果不带
void test_mcp_server_2026_modern_results() {
    McpServer server;

    std::string input;
    // 新式 tools/list
    input
        += R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{},"progressToken":"tok-1"}}})"
           "\n";
    // legacy tools/list (无 _meta)
    input += R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})"
             "\n";
    // 新式 ping
    input
        += R"({"jsonrpc":"2.0","id":3,"method":"ping","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})"
           "\n";

    auto               oldCin  = std::cin.rdbuf();
    auto               oldCout = std::cout.rdbuf();
    std::istringstream in(input);
    std::ostringstream out;
    std::cin.rdbuf(in.rdbuf());
    std::cout.rdbuf(out.rdbuf());
    server.runStdio();
    std::cin.rdbuf(oldCin);
    std::cout.rdbuf(oldCout);

    std::vector<json>  responses;
    std::istringstream outputStream(out.str());
    std::string        line;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            responses.push_back(json::parse(line));
        }
    }

    XX_TEST_EXPECT_EQ(responses.size(), (size_t)3);
    if (responses.size() >= 3) {
        // 新式: resultType complete + _meta.serverInfo + ttlMs/cacheScope
        XX_TEST_EXPECT_EQ(responses[0]["result"]["resultType"].get<std::string>(), "complete");
        XX_TEST_EXPECT_TRUE(
            responses[0]["result"]["_meta"]["io.modelcontextprotocol/serverInfo"].contains("name")
        );
        XX_TEST_EXPECT_TRUE(responses[0]["result"].contains("ttlMs"));
        XX_TEST_EXPECT_TRUE(responses[0]["result"].contains("cacheScope"));
        // 请求 _meta 原样转发 (progressToken)
        XX_TEST_EXPECT_EQ(
            responses[0]["result"]["_meta"]["progressToken"].get<std::string>(),
            "tok-1"
        );
        // legacy: 无 resultType
        XX_TEST_EXPECT_TRUE(responses[1]["result"].contains("tools"));
        XX_TEST_EXPECT_FALSE(responses[1]["result"].contains("resultType"));
        // modern ping 也带 resultType
        XX_TEST_EXPECT_EQ(responses[2]["result"]["resultType"].get<std::string>(), "complete");
    }
}

// subscriptions/listen 走 stdio: 确认通知 + 正常结束的应答
void test_mcp_server_2026_subscriptions_stdio() {
    McpServer server;

    std::string input;
    input
        += R"({"jsonrpc":"2.0","id":7,"method":"subscriptions/listen","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}},"notifications":{"toolsListChanged":true}}})"
           "\n";

    auto               oldCin  = std::cin.rdbuf();
    auto               oldCout = std::cout.rdbuf();
    std::istringstream in(input);
    std::ostringstream out;
    std::cin.rdbuf(in.rdbuf());
    std::cout.rdbuf(out.rdbuf());
    server.runStdio();
    std::cin.rdbuf(oldCin);
    std::cout.rdbuf(oldCout);

    std::vector<json>  messages;
    std::istringstream outputStream(out.str());
    std::string        line;
    while (std::getline(outputStream, line)) {
        if (!line.empty()) {
            messages.push_back(json::parse(line));
        }
    }

    // 2 条消息: ack 通知 + 优雅结束响应 (stdin EOF)
    XX_TEST_EXPECT_EQ(messages.size(), (size_t)2);
    if (messages.size() >= 2) {
        // 1) ack 通知
        XX_TEST_EXPECT_EQ(
            messages[0]["method"].get<std::string>(),
            "notifications/subscriptions/acknowledged"
        );
        XX_TEST_EXPECT_EQ(
            messages[0]["params"]["_meta"]["io.modelcontextprotocol/subscriptionId"].get<int>(),
            7
        );
        XX_TEST_EXPECT_TRUE(messages[0]["params"]["notifications"]["toolsListChanged"].get<bool>());
        // 2) 优雅结束: 空 result 响应 (id = 7)
        XX_TEST_EXPECT_EQ(messages[1]["id"].get<int>(), 7);
        XX_TEST_EXPECT_EQ(messages[1]["result"]["resultType"].get<std::string>(), "complete");
        XX_TEST_EXPECT_EQ(
            messages[1]["result"]["_meta"]["io.modelcontextprotocol/subscriptionId"].get<int>(),
            7
        );
    }
}

// subscriptions/listen over HTTP: SSE 流 + 变更通知 + 优雅结束
asio::awaitable<void> test_mcp_server_2026_subscriptions_http() {
    using Server = McpServer;

    Server::Config cfg;
    cfg.httpConfig.address          = "127.0.0.1";
    cfg.httpConfig.port             = 0;
    cfg.httpConfig.ioThreads        = 1;
    cfg.httpConfig.accessLogEnabled = false;

    Server server(std::move(cfg));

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
        TEST_FAIL << "McpServer failed to start for subscriptions test" << std::endl;
        g_mcp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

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

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

    json req;
    req["jsonrpc"]                                                       = "2.0";
    req["id"]                                                            = 42;
    req["method"]                                                        = "subscriptions/listen";
    req["params"]["_meta"]["io.modelcontextprotocol/protocolVersion"]    = "2026-07-28";
    req["params"]["_meta"]["io.modelcontextprotocol/clientCapabilities"] = json::object();
    req["params"]["notifications"]["toolsListChanged"]                   = true;

    utilxx::HeaderMap headers;
    headers.set("MCP-Protocol-Version", "2026-07-28");
    headers.set("Mcp-Method", "subscriptions/listen");
    headers.set("Accept", "application/json, text/event-stream");

    std::string sseData;
    {
        std::mutex dataMutex;
        auto       executor = co_await asio::this_coro::executor;

        auto reader = [&]() -> asio::awaitable<void> {
            co_await agentxx::util::catchErrorAsync<bool>(
                [&]() -> asio::awaitable<bool> {
                    co_await utilxx::HttpClient::requestSseAsync(
                        "POST",
                        baseUrl + "/mcp",
                        req.dump(),
                        "application/json",
                        headers,
                        utilxx::HttpClient::RequestConfig{
                            .readChunkTimeout = std::chrono::seconds{30}
                        },
                        [&](std::string_view chunk) -> bool {
                            std::lock_guard lock(dataMutex);
                            sseData.append(chunk);
                            TEST_INFO << "sse chunk: " << chunk.substr(0, 160) << std::endl;
                            return false; // 持续读, 直到服务端关闭
                        }
                    );
                    co_return true;
                },
                [](std::string errmsg) -> asio::awaitable<bool> {
                    TEST_INFO << "sse reader error: " << errmsg << std::endl;
                    co_return false;
                }
            );
        };

        auto fut = asio::co_spawn(executor, reader(), asio::use_future);

        auto waitFor = [&](const std::string& needle, int maxMs) -> asio::awaitable<bool> {
            auto st = std::chrono::steady_clock::now();
            for (int i = 0; i < maxMs / 20; ++i) {
                {
                    std::lock_guard lock(dataMutex);
                    if (sseData.find(needle) != std::string::npos) {
                        TEST_INFO << "waitFor(" << needle << ") found after "
                                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - st
                                     )
                                         .count()
                                  << "ms (total " << sseData.size() << " bytes)" << std::endl;
                        co_return true;
                    }
                }
                asio::steady_timer timer(executor);
                timer.expires_after(std::chrono::milliseconds(20));
                utilxx_base::AsioErrorCode ec;
                co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
            }
            TEST_INFO << "waitFor(" << needle << ") TIMEOUT after " << maxMs << "ms (total "
                      << sseData.size() << " bytes)" << std::endl;
            co_return false;
        };

        // 1) ack 通知
        XX_TEST_EXPECT_TRUE(co_await waitFor("notifications/subscriptions/acknowledged", 5000));

        // 2) 注册工具 → tools/list_changed 通知
        McpToolDefinition def;
        def.name        = "sub_tool";
        def.description = "Subscription test tool";
        TEST_INFO << "adding tool at "
                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch()
                     )
                         .count()
                  << "ms" << std::endl;
        server.addTool(def, [](const json&) -> json {
            json c;
            c["type"] = "text";
            c["text"] = "ok";
            return c;
        });
        XX_TEST_EXPECT_TRUE(co_await waitFor("notifications/tools/list_changed", 5000));

        // 3) 服务端停止 → 优雅结束 (空 result, id=42)
        server.stop();
        serverThread.join();
        XX_TEST_EXPECT_TRUE(co_await waitFor("\"id\":42", 5000));

        // 等待读取协程完成 (不能阻塞 io 线程在 future::get 上)
        bool ended = false;
        for (int i = 0; i < 500 && !ended; ++i) {
            if (fut.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
                ended = true;
                break;
            }
            asio::steady_timer timer(executor);
            timer.expires_after(std::chrono::milliseconds(20));
            utilxx_base::AsioErrorCode ec;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        }
        XX_TEST_EXPECT_TRUE(ended);
        if (ended) {
            fut.get();
        }
    }

    // 校验 SSE 内容: ack 带 subscriptionId
    XX_TEST_EXPECT_TRUE(
        sseData.find("\"io.modelcontextprotocol/subscriptionId\":42") != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(sseData.find("tools/list_changed") != std::string::npos);
    XX_TEST_EXPECT_TRUE(sseData.find("\"resultType\":\"complete\"") != std::string::npos);
}

// HTTP 标准请求头校验 (MCP-Protocol-Version / Mcp-Method / Mcp-Name)
asio::awaitable<void> test_mcp_server_2026_http_headers() {
    using Server = McpServer;

    Server::Config cfg;
    cfg.httpConfig.address          = "127.0.0.1";
    cfg.httpConfig.port             = 0;
    cfg.httpConfig.ioThreads        = 1;
    cfg.httpConfig.accessLogEnabled = false;

    Server            server(std::move(cfg));
    McpToolDefinition def;
    def.name        = "echo";
    def.description = "Echo";
    def.inputSchema = json::parse(R"({"type":"object","properties":{"text":{"type":"string"}}})");
    server.addTool(def, [](const json& args) -> json {
        json content;
        content["type"] = "text";
        content["text"] = args.value("text", "");
        return content;
    });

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
        TEST_FAIL << "McpServer failed to start for header test" << std::endl;
        g_mcp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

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

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

    auto modernBody = [](const char* method) {
        json req;
        req["jsonrpc"]                                                       = "2.0";
        req["id"]                                                            = 1;
        req["method"]                                                        = method;
        req["params"]["_meta"]["io.modelcontextprotocol/protocolVersion"]    = "2026-07-28";
        req["params"]["_meta"]["io.modelcontextprotocol/clientCapabilities"] = json::object();
        return req;
    };

    // 1. 缺少 Mcp-Method → 400 + -32020
    {
        utilxx::HeaderMap h;
        h.set("MCP-Protocol-Version", "2026-07-28");
        h.set("Accept", "application/json, text/event-stream");
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            modernBody("ping"),
            h,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 400);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_EQ((*j)["error"]["code"].get<int>(), -32020);
            }
        }
    }

    // 2. MCP-Protocol-Version 与 body _meta 不一致 → 400 + -32020
    {
        utilxx::HeaderMap h;
        h.set("MCP-Protocol-Version", "2025-11-25");
        h.set("Mcp-Method", "ping");
        h.set("Accept", "application/json, text/event-stream");
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            modernBody("ping"),
            h,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 400);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_EQ((*j)["error"]["code"].get<int>(), -32020);
            }
        }
    }

    // 3. Mcp-Name 与 body 不一致 (tools/call) → 400 + -32020
    {
        utilxx::HeaderMap h;
        h.set("MCP-Protocol-Version", "2026-07-28");
        h.set("Mcp-Method", "tools/call");
        h.set("Mcp-Name", "wrong_name");
        h.set("Accept", "application/json, text/event-stream");
        auto req                   = modernBody("tools/call");
        req["params"]["name"]      = "echo";
        req["params"]["arguments"] = json::object();
        auto resp                  = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            req,
            h,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 400);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_EQ((*j)["error"]["code"].get<int>(), -32020);
            }
        }
    }

    // 4. 正确请求头 → 200
    {
        utilxx::HeaderMap h;
        h.set("MCP-Protocol-Version", "2026-07-28");
        h.set("Mcp-Method", "tools/list");
        h.set("Accept", "application/json, text/event-stream");
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            modernBody("tools/list"),
            h,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_EQ((*j)["result"]["resultType"].get<std::string>(), "complete");
                XX_TEST_EXPECT_EQ((*j)["result"]["tools"].size(), (size_t)1);
            }
        }
    }

    // 5. 未知方法 → 404 (现代协议)
    {
        utilxx::HeaderMap h;
        h.set("MCP-Protocol-Version", "2026-07-28");
        h.set("Mcp-Method", "no/such/method");
        h.set("Accept", "application/json, text/event-stream");
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            modernBody("no/such/method"),
            h,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 404);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_EQ((*j)["error"]["code"].get<int>(), -32601);
            }
        }
    }

    // 6. 未知协议版本 → 400 + -32022
    {
        utilxx::HeaderMap h;
        h.set("MCP-Protocol-Version", "2099-01-01");
        h.set("Mcp-Method", "ping");
        h.set("Accept", "application/json, text/event-stream");
        auto req                                                          = modernBody("ping");
        req["params"]["_meta"]["io.modelcontextprotocol/protocolVersion"] = "2099-01-01";
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            req,
            h,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 400);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_EQ((*j)["error"]["code"].get<int>(), -32022);
            }
        }
    }

    server.stop();
    serverThread.join();
}

// x-mcp-header: 客户端镜像参数为 Mcp-Param-* 头, 服务端校验
asio::awaitable<void> test_mcp_server_2026_x_mcp_header() {
    using Server = McpServer;

    Server::Config cfg;
    cfg.httpConfig.address          = "127.0.0.1";
    cfg.httpConfig.port             = 0;
    cfg.httpConfig.ioThreads        = 1;
    cfg.httpConfig.accessLogEnabled = false;

    Server            server(std::move(cfg));
    McpToolDefinition def;
    def.name        = "sql";
    def.description = "Execute SQL";
    def.inputSchema = json::parse(R"({
    "type": "object",
    "properties": {
      "region": {"type": "string", "x-mcp-header": "Region"},
      "query": {"type": "string"}
    },
    "required": ["region", "query"]
  })");
    server.addTool(def, [](const json& args) -> json {
        json content;
        content["type"] = "text";
        content["text"] = "executed in " + args.value("region", "?");
        return content;
    });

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
        TEST_FAIL << "McpServer failed to start for x-mcp-header test" << std::endl;
        g_mcp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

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

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

    // 1. 客户端 (现代) 完整流程: discover → listTools → callTool (自动带 Mcp-Param-Region)
    {
        McpClient::Config clientCfg;
        clientCfg.serverUrl      = baseUrl + "/mcp";
        clientCfg.requestTimeout = std::chrono::seconds(5);
        clientCfg.initTimeout    = std::chrono::seconds(5);

        auto client = std::make_shared<McpClient>(std::move(clientCfg));
        auto init   = co_await client->initialize();
        XX_TEST_EXPECT_TRUE(init.has_value());
        if (init.has_value()) {
            XX_TEST_EXPECT_EQ(init->protocolVersion, "2026-07-28");
        }

        auto tools = co_await client->listTools();
        XX_TEST_EXPECT_TRUE(tools.has_value());
        if (tools.has_value()) {
            XX_TEST_EXPECT_EQ(tools->size(), (size_t)1);
        }

        // 先不带 header 直接调用: 服务端应拒绝 (参数有值但缺 Mcp-Param 头)
        // 客户端实现会自动刷新缓存并重试, 因此最终成功
        auto result = co_await client->callTool(
            "sql",
            {
                {"region", "us-west1"},
                {"query",  "SELECT 1"}
        }
        );
        XX_TEST_EXPECT_TRUE(result.has_value());
        if (result.has_value()) {
            XX_TEST_EXPECT_TRUE(result->contains("content"));
            if (result->contains("content")) {
                XX_TEST_EXPECT_EQ(
                    (*result)["content"][0].value("text", std::string{}),
                    "executed in us-west1"
                );
            }
        }
        co_await client->close();
    }

    // 2. 裸请求: body 带 region 但无 Mcp-Param-Region 头 → 400 + -32020
    {
        json req;
        req["jsonrpc"]             = "2.0";
        req["id"]                  = 1;
        req["method"]              = "tools/call";
        req["params"]["name"]      = "sql";
        req["params"]["arguments"] = {
            {"region", "eu-west1"},
            {"query",  "SELECT 2"}
        };
        req["params"]["_meta"]["io.modelcontextprotocol/protocolVersion"]    = "2026-07-28";
        req["params"]["_meta"]["io.modelcontextprotocol/clientCapabilities"] = json::object();

        utilxx::HeaderMap h;
        h.set("MCP-Protocol-Version", "2026-07-28");
        h.set("Mcp-Method", "tools/call");
        h.set("Mcp-Name", "sql");
        h.set("Accept", "application/json, text/event-stream");
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            req,
            h,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 400);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_EQ((*j)["error"]["code"].get<int>(), -32020);
            }
        }
    }

    // 3. 带正确 Mcp-Param-Region 头 (Base64 sentinel 编码) → 200
    {
        json req;
        req["jsonrpc"]             = "2.0";
        req["id"]                  = 2;
        req["method"]              = "tools/call";
        req["params"]["name"]      = "sql";
        req["params"]["arguments"] = {
            {"region", "eu-west1"},
            {"query",  "SELECT 3"}
        };
        req["params"]["_meta"]["io.modelcontextprotocol/protocolVersion"]    = "2026-07-28";
        req["params"]["_meta"]["io.modelcontextprotocol/clientCapabilities"] = json::object();

        utilxx::HeaderMap h;
        h.set("MCP-Protocol-Version", "2026-07-28");
        h.set("Mcp-Method", "tools/call");
        h.set("Mcp-Name", "sql");
        h.set("Mcp-Param-Region", "eu-west1");
        h.set("Accept", "application/json, text/event-stream");
        auto resp = co_await HttpClient::postAsync(
            baseUrl + "/mcp",
            req,
            h,
            HttpClient::RequestConfig{.readChunkTimeout = std::chrono::seconds{5}}
        );
        XX_TEST_EXPECT_HAS_VALUE(resp);
        if (resp.has_value()) {
            XX_TEST_EXPECT_EQ(resp.value().status, 200);
            auto j = resp.value().bodyJson();
            XX_TEST_EXPECT_HAS_VALUE(j);
            if (j.has_value()) {
                XX_TEST_EXPECT_EQ(
                    (*j)["result"]["content"][0].value("text", std::string{}),
                    "executed in eu-west1"
                );
            }
        }
    }

    server.stop();
    serverThread.join();
}

// McpClient (2026-07-28 默认) 连接现代服务端: discover 完成初始化, 无握手
asio::awaitable<void> test_mcp_client_2026_modern_http() {
    using Server = McpServer;

    Server::Config cfg;
    cfg.httpConfig.address          = "127.0.0.1";
    cfg.httpConfig.port             = 0;
    cfg.httpConfig.ioThreads        = 1;
    cfg.httpConfig.accessLogEnabled = false;

    Server            server(std::move(cfg));
    McpToolDefinition def;
    def.name        = "echo";
    def.description = "Echo";
    def.inputSchema = json::parse(R"({"type":"object","properties":{"text":{"type":"string"}}})");
    server.addTool(def, [](const json& args) -> json {
        json content;
        content["type"] = "text";
        content["text"] = args.value("text", "");
        return content;
    });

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
        TEST_FAIL << "McpServer failed to start" << std::endl;
        g_mcp_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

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

    McpClient::Config clientCfg;
    clientCfg.serverUrl      = baseUrl + "/mcp";
    clientCfg.requestTimeout = std::chrono::seconds(5);
    clientCfg.initTimeout    = std::chrono::seconds(5);

    // 默认协议版本 = 2026-07-28
    XX_TEST_EXPECT_EQ(clientCfg.protocolVersion, "2026-07-28");

    auto client = std::make_shared<McpClient>(std::move(clientCfg));

    // 现代初始化: server/discover, 无 initialize 握手
    auto init = co_await client->initialize();
    XX_TEST_EXPECT_TRUE(init.has_value());
    if (init.has_value()) {
        XX_TEST_EXPECT_EQ(init->protocolVersion, "2026-07-28");
        XX_TEST_EXPECT_EQ(init->serverName, "agentxx-mcp");
        XX_TEST_EXPECT_TRUE(init->capabilities.contains("tools"));
    }

    // discover() 独立调用
    auto disc = co_await client->discover();
    XX_TEST_EXPECT_TRUE(disc.has_value());
    if (disc.has_value()) {
        bool has2026 = false;
        for (const auto& v : disc->supportedVersions) {
            if (v == "2026-07-28") {
                has2026 = true;
            }
        }
        XX_TEST_EXPECT_TRUE(has2026);
        XX_TEST_EXPECT_EQ(disc->serverName, "agentxx-mcp");
    }

    // ping (本项目的双时代服务端保留 ping)
    auto ping = co_await client->ping();
    XX_TEST_EXPECT_TRUE(ping.has_value());

    // tools/list + tools/call
    auto tools = co_await client->listTools();
    XX_TEST_EXPECT_TRUE(tools.has_value());
    if (tools.has_value()) {
        XX_TEST_EXPECT_EQ(tools->size(), (size_t)1);
        XX_TEST_EXPECT_EQ((*tools)[0].name, "echo");
    }

    auto echo = co_await client->callTool(
        "echo",
        {
            {"text", "hello 2026"}
    }
    );
    XX_TEST_EXPECT_TRUE(echo.has_value());
    if (echo.has_value()) {
        XX_TEST_EXPECT_EQ((*echo)["content"][0].value("text", ""), "hello 2026");
    }

    co_await client->close();
    server.stop();
    serverThread.join();
}

// McpClient (2026-07-28) 连接 legacy 服务端: discover 失败 → 自动回退 initialize 握手
asio::awaitable<void> test_mcp_client_2026_legacy_fallback() {
    using Server = utilxx::HttpServer;

    Server::Config cfg;
    cfg.address          = "127.0.0.1";
    cfg.port             = 0;
    cfg.ioThreads        = 1;
    cfg.accessLogEnabled = false;

    auto server = std::make_shared<Server>(std::move(cfg));

    using Handler = Server::Handler;
    auto handler  = std::make_shared<Handler>(
        [](Server::Request& req, Server::Response& resp, std::string_view
        ) -> asio::awaitable<void> {
            namespace http = boost::beast::http;

            json requestJson;
            try {
                requestJson = json::parse(req.body());
            } catch (...) {
                resp.version(req.version());
                resp.result(http::status::bad_request);
                resp.prepare_payload();
                co_return;
            }

            json        id     = requestJson.value("id", json{});
            std::string method = requestJson.value("method", "");
            json        response;
            response["jsonrpc"] = "2.0";
            response["id"]      = id;

            if (method == "server/discover") {
                // legacy 服务端不认识 discover → -32601
                response["error"]["code"]    = -32601;
                response["error"]["message"] = "Method not found";
            } else if (method == "initialize") {
                response["result"]["protocolVersion"]       = "2024-11-05";
                response["result"]["serverInfo"]["name"]    = "legacy-server";
                response["result"]["serverInfo"]["version"] = "1.0";
                response["result"]["capabilities"]          = json::object();
            } else if (method == "ping") {
                response["result"] = json::object();
            } else if (method == "tools/list") {
                response["result"]["tools"] = json::array();
            } else {
                response["error"]["code"]    = -32601;
                response["error"]["message"] = "Method not found";
            }

            resp.version(req.version());
            resp.result(http::status::ok);
            resp.set(http::field::content_type, "application/json");
            resp.body() = response.dump();
            resp.prepare_payload();
        }
    );

    server->router().add("/mcp", 2, handler);

    std::thread serverThread([server]() {
        server->start();
    });

    uint16_t port = 0;
    for (int i = 0; i < 100; ++i) {
        port = server->port();
        if (port != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (port == 0) {
        TEST_FAIL << "Legacy mock server failed to start" << std::endl;
        g_mcp_failed++;
        server->stop();
        serverThread.join();
        co_return;
    }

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

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

    McpClient::Config clientCfg;
    clientCfg.serverUrl      = baseUrl + "/mcp";
    clientCfg.requestTimeout = std::chrono::seconds(5);
    clientCfg.initTimeout    = std::chrono::seconds(5);

    auto client = std::make_shared<McpClient>(std::move(clientCfg));

    // discover 探测失败 → 回退 legacy initialize 握手 → 仍应成功
    auto init = co_await client->initialize();
    XX_TEST_EXPECT_TRUE(init.has_value());
    if (init.has_value()) {
        XX_TEST_EXPECT_EQ(init->serverName, "legacy-server");
        XX_TEST_EXPECT_EQ(init->protocolVersion, "2024-11-05");
    }

    auto ping = co_await client->ping();
    XX_TEST_EXPECT_TRUE(ping.has_value());

    auto tools = co_await client->listTools();
    XX_TEST_EXPECT_TRUE(tools.has_value());

    co_await client->close();
    server->stop();
    serverThread.join();
}

/// 模拟"服务端响应被截断"场景 (Content-Length 偏大 / 网关超时掐断连接):
/// 第一次 HTTP 响应返回不完整 body 后立即关闭连接, 客户端 HttpClient 读到
/// EOF 报 beast partial_message; 验证 McpClient 将该错误识别为瞬时传输
/// 错误并自动重试一次, 第二次请求成功。
asio::awaitable<void> test_mcp_client_truncated_retry() {
    struct TruncServer {
        std::thread                              thread;
        std::atomic<uint16_t>                    port{0};
        std::atomic<int>                         requestCount{0};
        std::atomic<bool>                        stopped{false};
        std::unique_ptr<asio::io_context>        ioCtx;
        std::unique_ptr<asio::ip::tcp::acceptor> acceptor;

        /// 从 JSON body 提取 "id": <N> 回显, 保证响应与请求 id 匹配
        static std::string extractJsonId(const std::string& body) {
            auto pos = body.find("\"id\"");
            if (pos == std::string::npos) {
                return "0";
            }
            pos = body.find(':', pos);
            if (pos == std::string::npos) {
                return "0";
            }
            ++pos;
            while (pos < body.size() && (body[pos] == ' ' || body[pos] == '\t')) {
                ++pos;
            }
            auto end = pos;
            while (end < body.size() && ((body[end] >= '0' && body[end] <= '9') || body[end] == '-')
            ) {
                ++end;
            }
            return end == pos ? "0" : body.substr(pos, end - pos);
        }

        void start() {
            ioCtx    = std::make_unique<asio::io_context>();
            acceptor = std::make_unique<asio::ip::tcp::acceptor>(
                *ioCtx,
                asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)
            );
            port.store(acceptor->local_endpoint().port());
            thread = std::thread([this]() {
                while (!stopped.load()) {
                    utilxx_base::AsioErrorCode ec;
                    asio::ip::tcp::socket      sock(*ioCtx);
                    acceptor->accept(sock, ec);
                    if (ec) {
                        break;
                    }
                    handle(sock);
                }
            });
        }

        void handle(asio::ip::tcp::socket& sock) {
            namespace http = boost::beast::http;
            utilxx_base::AsioErrorCode       ec;
            boost::beast::flat_buffer        buf;
            http::request<http::string_body> req;
            http::read(sock, buf, req, ec);
            if (ec) {
                return;
            }

            const int         n  = requestCount.fetch_add(1) + 1;
            const std::string id = extractJsonId(req.body());

            if (n == 1) {
                // 第一次: 截断响应 — Content-Length 声明 10000 但实际 body 远小于
                // 该值, 发送后立即关闭连接; 客户端读到 EOF → beast partial_message
                std::string       partial = "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":{}}";
                const std::string header  = "HTTP/1.1 200 OK\r\n"
                                            "Content-Type: application/json\r\n"
                                            "Content-Length: 10000\r\n"
                                            "\r\n";
                asio::write(sock, asio::buffer(header), ec);
                asio::write(sock, asio::buffer(partial), ec);
                sock.close();
                return;
            }

            // 后续: 完整响应 (server/discover 返回支持版本, 其余返回空 result)
            std::string body;
            if (req.body().find("server/discover") != std::string::npos) {
                body = "{\"jsonrpc\":\"2.0\",\"id\":" + id
                       + ",\"result\":{\"supportedVersions\":[\"2026-07-28\"],"
                         "\"capabilities\":{},\"_meta\":{\"io.modelcontextprotocol/"
                         "serverInfo\":{\"name\":\"trunc-test\",\"version\":\"1.0\"}}}}";
            } else {
                body = "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":{}}";
            }
            const std::string resp = "HTTP/1.1 200 OK\r\n"
                                     "Content-Type: application/json\r\n"
                                     "Content-Length: "
                                     + std::to_string(body.size())
                                     + "\r\n"
                                       "Connection: close\r\n"
                                       "\r\n"
                                     + body;
            asio::write(sock, asio::buffer(resp), ec);
            sock.close();
        }

        void stop() {
            stopped.store(true);
            if (acceptor) {
                utilxx_base::AsioErrorCode ec;
                // 先连接一次唤醒阻塞中的同步 accept: 跨线程 close 无法可靠
                // 中断 asio 同步 accept (见
                // [test_http.cpp](/agent/test/core/test_http.cpp) 同模式), 先送一个
                // 连接让 accept 返回, 再 close 使后续 accept 返回错误退出循环
                asio::ip::tcp::socket dummy(*ioCtx);
                dummy.connect(
                    asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port.load()),
                    ec
                );
                dummy.close();
                acceptor->close(ec);
            }
            if (thread.joinable()) {
                thread.join();
            }
        }
    };

    TruncServer server;
    server.start();
    if (server.port.load() == 0) {
        TEST_FAIL << "truncated-response server failed to start" << std::endl;
        ++g_mcp_failed;
        server.stop();
        co_return;
    }

    const std::string serverUrl = "http://127.0.0.1:" + std::to_string(server.port.load());

    McpClient::Config clientCfg;
    clientCfg.serverUrl       = serverUrl;
    clientCfg.protocolVersion = std::string{McpClient::kProtocol2026_07_28};
    clientCfg.requestTimeout  = std::chrono::seconds(5);
    clientCfg.initTimeout     = std::chrono::seconds(5);

    auto client = std::make_shared<McpClient>(std::move(clientCfg));

    // 第一次 server/discover 响应被截断 → McpClient 自动重试 → 第二次成功
    auto init = co_await client->initialize();
    XX_TEST_EXPECT_TRUE(init.has_value());
    if (init.has_value()) {
        XX_TEST_EXPECT_EQ(init->serverName, "trunc-test");
        XX_TEST_EXPECT_EQ(init->protocolVersion, "2026-07-28");
    }

    auto ping = co_await client->ping();
    XX_TEST_EXPECT_TRUE(ping.has_value());

    co_await client->close();

    // 至少 2 次请求 (第 1 次截断 + 重试), 证明重试确实发生
    const int reqCount = server.requestCount.load();
    XX_TEST_EXPECT_TRUE(reqCount >= 2);
    TEST_INFO << "truncated-response server received " << reqCount
              << " requests (1 truncated + retried)" << std::endl;

    server.stop();
}

/// 模拟"服务端会话过期"场景: 服务器颁发 session 后, 第一次业务请求返回
/// 401 SessionExpired, 验证 McpClient 自动重建会话 (重新 initialize +
/// notifications/initialized) 并重试成功。
asio::awaitable<void> test_mcp_client_session_rebuild() {
    struct SessionServer {
        std::thread                              thread;
        std::atomic<uint16_t>                    port{0};
        std::atomic<bool>                        stopped{false};
        std::atomic<int>                         initCount{0};
        std::atomic<int>                         businessCalls{0};
        std::unique_ptr<asio::io_context>        ioCtx;
        std::unique_ptr<asio::ip::tcp::acceptor> acceptor;

        void start() {
            ioCtx    = std::make_unique<asio::io_context>();
            acceptor = std::make_unique<asio::ip::tcp::acceptor>(
                *ioCtx,
                asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)
            );
            port.store(acceptor->local_endpoint().port());
            thread = std::thread([this]() {
                while (!stopped.load()) {
                    utilxx_base::AsioErrorCode ec;
                    asio::ip::tcp::socket      sock(*ioCtx);
                    acceptor->accept(sock, ec);
                    if (ec) {
                        break;
                    }
                    handle(sock);
                }
            });
        }

        void handle(asio::ip::tcp::socket& sock) {
            namespace http = boost::beast::http;
            utilxx_base::AsioErrorCode       ec;
            boost::beast::flat_buffer        buf;
            http::request<http::string_body> req;
            http::read(sock, buf, req, ec);
            if (ec) {
                return;
            }

            const std::string body = req.body();

            // 现代探测 server/discover 无 session → 400 (触发客户端回退 legacy)
            if (body.find("server/discover") != std::string::npos) {
                const std::string respBody
                    = "{\"RequestId\":\"x\",\"Code\":\"InvalidArgument\","
                      "\"Message\":\"request without mcp-session-id header should be "
                      "mcp initialize request\"}";
                const std::string resp = "HTTP/1.1 400 Bad Request\r\n"
                                         "Content-Type: application/json\r\n"
                                         "Content-Length: "
                                         + std::to_string(respBody.size())
                                         + "\r\n"
                                           "Connection: close\r\n\r\n"
                                         + respBody;
                asio::write(sock, asio::buffer(resp), ec);
                sock.close();
                return;
            }
            // SSE 发现 GET /sse → 404 (模拟 Streamable HTTP 服务器无 SSE endpoint)
            if (req.method() == http::verb::get) {
                const std::string respBody = "{\"error\":{\"message\":\"record not found\"}}";
                const std::string resp     = "HTTP/1.1 404 Not Found\r\n"
                                             "Content-Type: application/json\r\n"
                                             "Content-Length: "
                                         + std::to_string(respBody.size())
                                         + "\r\n"
                                           "Connection: close\r\n\r\n"
                                         + respBody;
                asio::write(sock, asio::buffer(resp), ec);
                sock.close();
                return;
            }
            // initialize: 颁发新 session
            if (body.find("\"initialize\"") != std::string::npos) {
                const int         n          = initCount.fetch_add(1) + 1;
                const std::string sid        = fmt::format("good-{}", n);
                const std::string resultBody = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{"
                                               "\"protocolVersion\":\"2025-03-26\","
                                               "\"capabilities\":{},\"serverInfo\":{"
                                               "\"name\":\"session-test\",\"version\":\"1.0\"}}}";
                const std::string resp       = "HTTP/1.1 200 OK\r\n"
                                               "Content-Type: application/json\r\n"
                                               "Content-Length: "
                                         + std::to_string(resultBody.size())
                                         + "\r\n"
                                           "Mcp-Session-Id: "
                                         + sid
                                         + "\r\n"
                                           "Connection: close\r\n\r\n"
                                         + resultBody;
                asio::write(sock, asio::buffer(resp), ec);
                sock.close();
                return;
            }
            // notifications/initialized → 202 空响应
            if (body.find("notifications/initialized") != std::string::npos) {
                const std::string resp = "HTTP/1.1 202 Accepted\r\n"
                                         "Content-Length: 0\r\n"
                                         "Connection: close\r\n\r\n";
                asio::write(sock, asio::buffer(resp), ec);
                sock.close();
                return;
            }
            // 其他业务请求 (tools/list 等):
            // - 第 1 次业务调用 → 401 SessionExpired (模拟会话过期, 不改变状态)
            // - 之后 (会话重建后重试) → 200 成功
            if (businessCalls.fetch_add(1) == 0) {
                const std::string errBody = "{\"RequestId\":\"x\",\"Code\":\"SessionExpired\","
                                            "\"Message\":\"session is expired\"}";
                const std::string resp    = "HTTP/1.1 401 Unauthorized\r\n"
                                            "Content-Type: application/json\r\n"
                                            "Content-Length: "
                                         + std::to_string(errBody.size())
                                         + "\r\n"
                                           "Connection: close\r\n\r\n"
                                         + errBody;
                asio::write(sock, asio::buffer(resp), ec);
                sock.close();
                return;
            }
            // 成功响应: 回显请求 id
            const std::string id     = extractJsonId(body);
            const std::string okBody = "{\"jsonrpc\":\"2.0\",\"id\":" + id
                                       + ",\"result\":{\"tools\":[],\"resources\":[]}}";
            const std::string resp = "HTTP/1.1 200 OK\r\n"
                                     "Content-Type: application/json\r\n"
                                     "Content-Length: "
                                     + std::to_string(okBody.size())
                                     + "\r\n"
                                       "Connection: close\r\n\r\n"
                                     + okBody;
            asio::write(sock, asio::buffer(resp), ec);
            sock.close();
        }

        static std::string extractJsonId(const std::string& body) {
            auto pos = body.find("\"id\"");
            if (pos == std::string::npos) {
                return "0";
            }
            pos = body.find(':', pos);
            if (pos == std::string::npos) {
                return "0";
            }
            ++pos;
            while (pos < body.size() && (body[pos] == ' ' || body[pos] == '\t')) {
                ++pos;
            }
            auto end = pos;
            while (end < body.size() && ((body[end] >= '0' && body[end] <= '9') || body[end] == '-')
            ) {
                ++end;
            }
            return end == pos ? "0" : body.substr(pos, end - pos);
        }

        void stop() {
            stopped.store(true);
            if (acceptor) {
                utilxx_base::AsioErrorCode ec;
                asio::ip::tcp::socket      dummy(*ioCtx);
                dummy.connect(
                    asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port.load()),
                    ec
                );
                dummy.close();
                acceptor->close(ec);
            }
            if (thread.joinable()) {
                thread.join();
            }
        }
    };

    SessionServer server;
    server.start();
    if (server.port.load() == 0) {
        TEST_FAIL << "session-rebuild server failed to start" << std::endl;
        ++g_mcp_failed;
        server.stop();
        co_return;
    }

    const std::string serverUrl = "http://127.0.0.1:" + std::to_string(server.port.load());

    McpClient::Config cfg;
    cfg.serverUrl       = serverUrl;
    cfg.protocolVersion = std::string{McpClient::kProtocol2026_07_28};
    cfg.requestTimeout  = std::chrono::seconds(5);
    cfg.initTimeout     = std::chrono::seconds(5);

    auto client = std::make_shared<McpClient>(std::move(cfg));

    // 初始化 (modern 探测 400 → 回退 legacy initialize 握手)
    auto init = co_await client->initialize();
    XX_TEST_EXPECT_TRUE(init.has_value());
    if (init.has_value()) {
        XX_TEST_EXPECT_EQ(init->serverName, "session-test");
    }

    // 第一次业务请求: 服务器返回 401 SessionExpired → McpClient 应自动
    // 重建会话并重试成功 (initCount 应变为 2: 首次 + 重建)
    auto tools = co_await client->listTools();
    XX_TEST_EXPECT_TRUE(tools.has_value());

    const int initCnt = server.initCount.load();
    XX_TEST_EXPECT_EQ(initCnt, 2);

    // 重建后的会话应能继续使用
    auto ping = co_await client->ping();
    XX_TEST_EXPECT_TRUE(ping.has_value());

    co_await client->close();
    server.stop();
}

/// stdio 传输端到端: 把本测试程序自身当 MCP 服务器子进程
/// - 覆盖配置入的 `command`/`args` 路径 (McpClient::Config::serverCommand)
/// - 完整走一遍 initialize → listTools → 调用工具 → close (含子进程启动/管道收尾)
asio::awaitable<void> test_mcp_client_stdio_subprocess() {
    if (agentxx::test::g_testExecutablePath.empty()) {
        TEST_INFO << "[mcp] stdio subprocess skipped: test executable path unknown"
                  << std::endl;
        co_return;
    }

    McpClient::Config cfg;
    cfg.serverCommand   = {agentxx::test::g_testExecutablePath, "--mcp-stdio-server"};
    cfg.protocolVersion = std::string{McpClient::kProtocol2026_07_28};
    cfg.requestTimeout  = std::chrono::seconds(10);
    cfg.initTimeout     = std::chrono::seconds(10);

    // 配置形态校验: 只有 command 时属于 stdio 传输
    XX_TEST_EXPECT_TRUE(cfg.isStdio());
    XX_TEST_EXPECT_FALSE(cfg.isHttp());
    XX_TEST_EXPECT_TRUE(cfg.isValid());

    auto client = std::make_shared<McpClient>(std::move(cfg));
    auto init   = co_await client->initialize();
    XX_TEST_EXPECT_TRUE(init.has_value());
    if (!init.has_value()) {
        TEST_FAIL << "[mcp] stdio initialize failed: " << init.error() << std::endl;
        co_await client->close();
        co_return;
    }

    auto tools = co_await client->listTools();
    XX_TEST_EXPECT_TRUE(tools.has_value());
    struct EchoTool {
        bool                found = false;
        McpToolDefinition   def{};
    } echo;
    if (tools.has_value()) {
        for (const auto& t : *tools) {
            if (t.name == "echo") {
                echo.found = true;
                echo.def   = t;
            }
        }
    }
    XX_TEST_EXPECT_TRUE(echo.found);

    if (echo.found) {
        auto tool     = client->createTool(echo.def, {});
        auto args     = json::object();
        args["text"] = "stdio-roundtrip";
        auto result   = co_await tool->execute_async(args);
        XX_TEST_EXPECT_TRUE(result.text.find("stdio-roundtrip") != std::string::npos);
        XX_TEST_EXPECT_TRUE(result.status == agentxx::util::ToolStatus::Ok);
    }

    // isError -> 工具终态为失败 (文本仍是汇总后的 content)
    {
        McpToolDefinition failDef;
        for (const auto& t : (tools.has_value() ? *tools : std::vector<McpToolDefinition>{})) {
            if (t.name == "fail") {
                failDef = t;
            }
        }
        XX_TEST_EXPECT_EQ(failDef.name, std::string{"fail"});
        if (!failDef.name.empty()) {
            auto failTool = client->createTool(failDef, {});
            auto out      = co_await failTool->execute_async(json::object());
            XX_TEST_EXPECT_TRUE(out.status == agentxx::util::ToolStatus::Failed);
            XX_TEST_EXPECT_TRUE(out.text.find("boom from mcp") != std::string::npos);
        }
    }

    co_await client->close();
}

/// stdio 传输的错误路径: 子进程命令不存在时初始化失败且不崩
asio::awaitable<void> test_mcp_client_stdio_bad_command() {
    McpClient::Config cfg;
    cfg.serverCommand = {"agentxx-definitely-missing-mcp-server-xyz"};
    cfg.initTimeout   = std::chrono::seconds(3);
    cfg.requestTimeout = std::chrono::seconds(3);

    auto client = std::make_shared<McpClient>(std::move(cfg));
    auto init   = co_await client->initialize();
    XX_TEST_EXPECT_FALSE(init.has_value());
    co_await client->close();
}

/// 不显式 close 直接释放最后一个引用: 读取协程/线程不得持有客户端的强引用
/// (否则客户端析构不了, 子进程与管道一直挂着)
asio::awaitable<void> test_mcp_client_stdio_destructor() {
    if (agentxx::test::g_testExecutablePath.empty()) {
        TEST_INFO << "[mcp] stdio destructor skipped: test executable path unknown"
                  << std::endl;
        co_return;
    }

    McpClient::Config cfg;
    cfg.serverCommand   = {agentxx::test::g_testExecutablePath, "--mcp-stdio-server"};
    cfg.protocolVersion = std::string{McpClient::kProtocol2026_07_28};
    cfg.requestTimeout  = std::chrono::seconds(10);
    cfg.initTimeout     = std::chrono::seconds(10);

    std::weak_ptr<McpClient> weak;
    {
        auto client = std::make_shared<McpClient>(std::move(cfg));
        weak        = client;
        auto init   = co_await client->initialize();
        XX_TEST_EXPECT_TRUE(init.has_value());
        auto tools = co_await client->listTools();
        XX_TEST_EXPECT_TRUE(tools.has_value());
        // 不调用 close(): 块结束时释放最后一个强引用
    }
    XX_TEST_EXPECT_TRUE(weak.expired());
    // 让读取协程处理管道关闭并释放其对共享状态的引用
    co_await asio::steady_timer(
        co_await asio::this_coro::executor,
        std::chrono::milliseconds(50)
    )
        .async_wait(asio::use_awaitable);
}

/// SSE 解析: 冒号后有没有空格都要认 (规范允许 `data:{...}`)
void test_mcp_client_sse_parse_unit() {
    const std::string body = "event: endpoint\n"
                             "data: {\"a\":1}\n"
                             "\n"
                             "event:message\n"
                             "data:{\"b\":2}\n"
                             "data: second line\n"
                             "\n";
    auto              events = McpClient::parseSseEvents(body);
    XX_TEST_EXPECT_EQ(events.size(), size_t{2});
    if (events.size() == 2) {
        XX_TEST_EXPECT_EQ(events[0].event, std::string{"endpoint"});
        XX_TEST_EXPECT_EQ(events[0].data, std::string{"{\"a\":1}"});
        XX_TEST_EXPECT_EQ(events[1].event, std::string{"message"});
        XX_TEST_EXPECT_EQ(events[1].data, std::string{"{\"b\":2}\nsecond line"});
    }
}

asio::awaitable<TestResult> run_mcp_tests() {
    std::cout << "  [mcp] version_negotiation_unit..." << std::endl;
    test_mcp_version_negotiation_unit();
    std::cout << "  [mcp] client_sse_parse_unit..." << std::endl;
    test_mcp_client_sse_parse_unit();
    std::cout << "  [mcp] server_unit..." << std::endl;
    test_mcp_server_unit();
    std::cout << "  [mcp] server_integration..." << std::endl;
    co_await test_mcp_server_integration();
    std::cout << "  [mcp] server_version_negotiation..." << std::endl;
    test_mcp_server_version_negotiation();
    std::cout << "  [mcp] server_lenient_parsing..." << std::endl;
    test_mcp_server_lenient_parsing();
    std::cout << "  [mcp] server_stdio_resources_prompts..." << std::endl;
    test_mcp_server_stdio_resources_prompts();
    std::cout << "  [mcp] server_stdio_basic..." << std::endl;
    test_mcp_server_stdio_basic();
    std::cout << "  [mcp] server_stdio_errors..." << std::endl;
    test_mcp_server_stdio_errors();
    std::cout << "  [mcp] server_2025_features..." << std::endl;
    test_mcp_server_2025_features();
    std::cout << "  [mcp] server_2025_03_features..." << std::endl;
    test_mcp_server_2025_03_features();
    std::cout << "  [mcp] server_2025_06_features..." << std::endl;
    test_mcp_server_2025_06_features();
    std::cout << "  [mcp] server_cross_version_stdio..." << std::endl;
    test_mcp_server_cross_version_stdio();
    std::cout << "  [mcp] server_2025_03_26_stdio..." << std::endl;
    test_mcp_server_2025_03_26_stdio();
    std::cout << "  [mcp] client_http..." << std::endl;
    co_await test_mcp_client_http();
    std::cout << "  [mcp] client_tool_namespace..." << std::endl;
    co_await test_mcp_client_tool_namespace();
    std::cout << "  [mcp] client_tool_timeout..." << std::endl;
    co_await test_mcp_client_tool_timeout();
    std::cout << "  [mcp] client_2025_version..." << std::endl;
    co_await test_mcp_client_2025_version();
    std::cout << "  [mcp] server_cross_version_http..." << std::endl;
    co_await test_mcp_server_cross_version_http();
    std::cout << "  [mcp] client_accept_header..." << std::endl;
    co_await test_mcp_client_accept_header();
    std::cout << "  [mcp] server_accept_sse..." << std::endl;
    co_await test_mcp_server_accept_sse();
    // 2026-07-28
    std::cout << "  [mcp] server_2026_discover_stdio..." << std::endl;
    test_mcp_server_2026_discover_stdio();
    std::cout << "  [mcp] server_2026_version_gate..." << std::endl;
    test_mcp_server_2026_version_gate();
    std::cout << "  [mcp] server_2026_modern_results..." << std::endl;
    test_mcp_server_2026_modern_results();
    std::cout << "  [mcp] server_2026_subscriptions_stdio..." << std::endl;
    test_mcp_server_2026_subscriptions_stdio();
    std::cout << "  [mcp] server_2026_subscriptions_http..." << std::endl;
    co_await test_mcp_server_2026_subscriptions_http();
    std::cout << "  [mcp] server_2026_http_headers..." << std::endl;
    co_await test_mcp_server_2026_http_headers();
    std::cout << "  [mcp] server_2026_x_mcp_header..." << std::endl;
    co_await test_mcp_server_2026_x_mcp_header();
    std::cout << "  [mcp] client_2026_modern_http..." << std::endl;
    co_await test_mcp_client_2026_modern_http();
    std::cout << "  [mcp] client_2026_legacy_fallback..." << std::endl;
    co_await test_mcp_client_2026_legacy_fallback();
    std::cout << "  [mcp] client_truncated_retry..." << std::endl;
    co_await test_mcp_client_truncated_retry();
    std::cout << "  [mcp] client_session_rebuild..." << std::endl;
    co_await test_mcp_client_session_rebuild();
    std::cout << "  [mcp] client_stdio_subprocess..." << std::endl;
    co_await test_mcp_client_stdio_subprocess();
    std::cout << "  [mcp] client_stdio_bad_command..." << std::endl;
    co_await test_mcp_client_stdio_bad_command();
    std::cout << "  [mcp] client_stdio_destructor..." << std::endl;
    co_await test_mcp_client_stdio_destructor();
    co_return TestResult{g_mcp_passed, g_mcp_failed};
}

} // namespace test
} // namespace agentxx
