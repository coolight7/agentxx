#include "agentxx-test/core/test_anthropic_provider.h"
#include "agentxx-test/fixtures/coro_util.h"
#include "agentxx/protocol/anthropic_provider.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "neograph/graph/cancel.h"
#include "utilxx/http_client.h"
#include "utilxx/http_server.h"
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <memory>
#include <thread>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_anthropic_passed = 0;
int g_anthropic_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_anthropic_passed
#define XX_TEST_FAILED g_anthropic_failed

namespace agentxx {
namespace test {

// 原 agentxx::util 已拆分: 基础件在 utilxx_base, 重依赖工具在 utilxx
using namespace utilxx_base;
using namespace utilxx;
namespace server = agentxx::protocol;

namespace {
agentxx::agent::ModelConfig makeAntCfg(
    const std::string& apiKey,
    const std::string& baseUrl,
    int                connectTO    = 10,
    int                readTO       = 10,
    bool               sendThinking = false
) {
    agentxx::agent::ModelConfig mc;
    mc.name                    = "test";
    mc.apiKey                  = apiKey;
    mc.baseUrl                 = baseUrl;
    mc.connectTimeoutSeconds   = connectTO;
    mc.readChunkTimeoutSeconds = readTO;
    mc.sendThinking            = sendThinking;
    return mc;
}
} // namespace

// ---------------------------------------------------------------------------
// 单元测试
// ---------------------------------------------------------------------------

void test_anthropic_factory_and_name() {
    {
        agentxx::agent::ModelConfig mc;
        mc.name   = "test";
        mc.apiKey = "sk-ant-test";
        auto p    = server::AnthropicProvider::create(mc);
        XX_TEST_EXPECT_TRUE(p != nullptr);
        XX_TEST_EXPECT_EQ(p->get_name(), "anthropic");
    }
    {
        agentxx::agent::ModelConfig mc;
        mc.name   = "test";
        mc.apiKey = "sk-ant-shared";
        auto p    = server::AnthropicProvider::create_shared(mc);
        XX_TEST_EXPECT_TRUE(p != nullptr);
        XX_TEST_EXPECT_EQ(p->get_name(), "anthropic");
    }
}

void test_anthropic_config_defaults() {
    agentxx::agent::ModelConfig mc;
    mc.name   = "test";
    mc.apiKey = "sk-ant-defaults";
    auto p    = server::AnthropicProvider::create(mc);
    XX_TEST_EXPECT_TRUE(p != nullptr);
    XX_TEST_EXPECT_EQ(p->get_name(), "anthropic");
}

void test_convert_messages_basic() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "user",      .content = "Hello"   },
        {.role = "assistant", .content = "Hi there"},
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs);
    XX_TEST_EXPECT_TRUE(system.empty());
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)2);
    XX_TEST_EXPECT_EQ(arr[0]["role"].get<std::string>(), "user");
    XX_TEST_EXPECT_EQ(arr[0]["content"].get<std::string>(), "Hello");
    XX_TEST_EXPECT_EQ(arr[1]["role"].get<std::string>(), "assistant");
    XX_TEST_EXPECT_EQ(arr[1]["content"].get<std::string>(), "Hi there");
}

void test_convert_messages_system_extraction() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "system", .content = "You are helpful."},
        {.role = "user",   .content = "Hello"           },
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs);
    XX_TEST_EXPECT_EQ(system, "You are helpful.");
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(arr[0]["role"].get<std::string>(), "user");
}

void test_convert_messages_multiple_system() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "system", .content = "Rule 1."},
        {.role = "system", .content = "Rule 2."},
        {.role = "user",   .content = "Hi"     },
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs);
    XX_TEST_EXPECT_EQ(system, "Rule 1.\nRule 2.");
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);
}

void test_convert_messages_tool_result() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "user", .content = "What is the weather?"},
        {.role    = "assistant",
         .content = "",
         .tool_calls
         = {{.id = "call_1", .name = "get_weather", .arguments = R"({"location":"Tokyo"})"}}},
        {.role = "tool", .content = "Sunny, 25C", .tool_call_id = "call_1"},
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs);
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)3);

    // 检查 assistant 消息里的 tool_use 块
    const auto& assistantMsg = arr[1];
    XX_TEST_EXPECT_EQ(assistantMsg["role"].get<std::string>(), "assistant");
    XX_TEST_EXPECT_TRUE(assistantMsg["content"].is_array());
    const auto& blocks = assistantMsg["content"];
    XX_TEST_EXPECT_EQ(blocks.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(blocks[0]["type"].get<std::string>(), "tool_use");
    XX_TEST_EXPECT_EQ(blocks[0]["id"].get<std::string>(), "call_1");
    XX_TEST_EXPECT_EQ(blocks[0]["name"].get<std::string>(), "get_weather");
    XX_TEST_EXPECT_EQ(blocks[0]["input"]["location"].get<std::string>(), "Tokyo");

    // Check tool_result block
    const auto& toolMsg = arr[2];
    XX_TEST_EXPECT_EQ(toolMsg["role"].get<std::string>(), "user");
    XX_TEST_EXPECT_TRUE(toolMsg["content"].is_array());
    const auto& toolBlocks = toolMsg["content"];
    XX_TEST_EXPECT_EQ(toolBlocks[0]["type"].get<std::string>(), "tool_result");
    XX_TEST_EXPECT_EQ(toolBlocks[0]["tool_use_id"].get<std::string>(), "call_1");
    XX_TEST_EXPECT_EQ(toolBlocks[0]["content"].get<std::string>(), "Sunny, 25C");
}

void test_convert_messages_assistant_with_text_and_tool() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role       = "assistant",
         .content    = "Let me check.",
         .tool_calls = {{.id = "call_2", .name = "search", .arguments = R"({"q":"test"})"}}},
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs);
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);
    const auto& blocks = arr[0]["content"];
    XX_TEST_EXPECT_EQ(blocks.size(), (size_t)2);
    XX_TEST_EXPECT_EQ(blocks[0]["type"].get<std::string>(), "text");
    XX_TEST_EXPECT_EQ(blocks[0]["text"].get<std::string>(), "Let me check.");
    XX_TEST_EXPECT_EQ(blocks[1]["type"].get<std::string>(), "tool_use");
}

void test_convert_messages_thinking_enabled() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "assistant", .content = "Final answer", .reasoning_content = "Step by step..."},
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs, true);
    XX_TEST_EXPECT_TRUE(system.empty());
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);

    // content 应是包含 thinking + text 块的数组
    XX_TEST_EXPECT_TRUE(arr[0]["content"].is_array());
    XX_TEST_EXPECT_EQ(arr[0]["content"].size(), (size_t)2);
    XX_TEST_EXPECT_EQ(arr[0]["content"][0]["type"].get<std::string>(), "thinking");
    XX_TEST_EXPECT_EQ(arr[0]["content"][0]["thinking"].get<std::string>(), "Step by step...");
    XX_TEST_EXPECT_EQ(arr[0]["content"][1]["type"].get<std::string>(), "text");
    XX_TEST_EXPECT_EQ(arr[0]["content"][1]["text"].get<std::string>(), "Final answer");
}

void test_convert_messages_thinking_disabled() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "assistant", .content = "Final answer", .reasoning_content = "Step by step..."},
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs, false);
    XX_TEST_EXPECT_TRUE(system.empty());
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);

    // content 应是纯字符串, 不是数组
    XX_TEST_EXPECT_TRUE(arr[0]["content"].is_string());
    XX_TEST_EXPECT_EQ(arr[0]["content"].get<std::string>(), "Final answer");
}

void test_convert_messages_thinking_default_disabled() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "assistant", .content = "No thinking sent", .reasoning_content = "Hidden reasoning"
        },
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs); // 默认 false
    XX_TEST_EXPECT_TRUE(arr[0]["content"].is_string());
    XX_TEST_EXPECT_EQ(arr[0]["content"].get<std::string>(), "No thinking sent");
}

void test_convert_messages_thinking_with_tool_calls() {
    neograph::ChatMessage msg;
    msg.role              = "assistant";
    msg.content           = "Let me check";
    msg.reasoning_content = "I need to search";
    msg.tool_calls        = {
        {.id = "call_1", .name = "search", .arguments = R"({"q":"test"})"}
    };
    std::vector<neograph::ChatMessage> msgs = {msg};
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs, true);
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);
    const auto& blocks = arr[0]["content"];
    // 顺序为 thinking、text、tool_use
    XX_TEST_EXPECT_EQ(blocks.size(), (size_t)3);
    XX_TEST_EXPECT_EQ(blocks[0]["type"].get<std::string>(), "thinking");
    XX_TEST_EXPECT_EQ(blocks[0]["thinking"].get<std::string>(), "I need to search");
    XX_TEST_EXPECT_EQ(blocks[1]["type"].get<std::string>(), "text");
    XX_TEST_EXPECT_EQ(blocks[2]["type"].get<std::string>(), "tool_use");
}

void test_convert_messages_thinking_disabled_with_tool_calls() {
    neograph::ChatMessage msg;
    msg.role              = "assistant";
    msg.content           = "Let me check";
    msg.reasoning_content = "I need to search";
    msg.tool_calls        = {
        {.id = "call_1", .name = "search", .arguments = R"({"q":"test"})"}
    };
    std::vector<neograph::ChatMessage> msgs = {msg};
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs, false);
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);
    const auto& blocks = arr[0]["content"];
    // 只有 text 与 tool_use, 没有 thinking
    XX_TEST_EXPECT_EQ(blocks.size(), (size_t)2);
    XX_TEST_EXPECT_EQ(blocks[0]["type"].get<std::string>(), "text");
    XX_TEST_EXPECT_EQ(blocks[1]["type"].get<std::string>(), "tool_use");
}

void test_convert_messages_thinking_only_reasoning_no_content() {
    // 边界情况: 有 reasoning_content 但 content 为空
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "assistant", .content = "", .reasoning_content = "Just thinking"},
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs, true);
    XX_TEST_EXPECT_TRUE(arr[0]["content"].is_array());
    XX_TEST_EXPECT_EQ(arr[0]["content"].size(), (size_t)1);
    XX_TEST_EXPECT_EQ(arr[0]["content"][0]["type"].get<std::string>(), "thinking");
    XX_TEST_EXPECT_EQ(arr[0]["content"][0]["thinking"].get<std::string>(), "Just thinking");
}

void test_convert_messages_thinking_user_no_effect() {
    // 带 reasoning_content 的用户消息不应受影响
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "user", .content = "Hello", .reasoning_content = "User thinking"},
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs, true);
    XX_TEST_EXPECT_TRUE(arr[0]["content"].is_string());
    XX_TEST_EXPECT_EQ(arr[0]["content"].get<std::string>(), "Hello");
}

void test_convert_tools() {
    std::vector<neograph::ChatTool> tools = {
        {.name        = "get_weather",
         .description = "Get weather",
         .parameters  = agentxx::util::parseNeographJson(
             R"({"type":"object","properties":{"location":{"type":"string"}}})"
         )},
    };
    auto arr = server::AnthropicProvider::convertTools(tools);
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(arr[0]["name"].get<std::string>(), "get_weather");
    XX_TEST_EXPECT_EQ(arr[0]["description"].get<std::string>(), "Get weather");
    XX_TEST_EXPECT_TRUE(arr[0].contains("input_schema"));
    XX_TEST_EXPECT_EQ(arr[0]["input_schema"]["type"].get<std::string>(), "object");
    XX_TEST_EXPECT_FALSE(arr[0].contains("parameters"));
}

void test_parse_response_text() {
    auto resp       = utilxx_base::Json::parse(R"({
    "id": "msg_001",
    "type": "message",
    "role": "assistant",
    "content": [{"type": "text", "text": "Hello from Claude!"}],
    "stop_reason": "end_turn",
    "usage": {"input_tokens": 10, "output_tokens": 5}
  })");
    auto completion = server::AnthropicProvider::parseResponse(resp);
    XX_TEST_EXPECT_EQ(completion.message.role, "assistant");
    XX_TEST_EXPECT_EQ(completion.message.content, "Hello from Claude!");
    XX_TEST_EXPECT_TRUE(completion.message.tool_calls.empty());
    XX_TEST_EXPECT_TRUE(completion.message.reasoning_content.empty());
    XX_TEST_EXPECT_EQ(completion.usage.prompt_tokens, 10);
    XX_TEST_EXPECT_EQ(completion.usage.completion_tokens, 5);
    XX_TEST_EXPECT_EQ(completion.usage.total_tokens, 15);
}

void test_parse_response_tool_use() {
    auto resp       = utilxx_base::Json::parse(R"({
    "id": "msg_002",
    "type": "message",
    "role": "assistant",
    "content": [
      {"type": "text", "text": "Let me check the weather."},
      {"type": "tool_use", "id": "toolu_01", "name": "get_weather", "input": {"location": "Tokyo"}}
    ],
    "stop_reason": "tool_use",
    "usage": {"input_tokens": 20, "output_tokens": 15}
  })");
    auto completion = server::AnthropicProvider::parseResponse(resp);
    XX_TEST_EXPECT_EQ(completion.message.content, "Let me check the weather.");
    XX_TEST_EXPECT_EQ(completion.message.tool_calls.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(completion.message.tool_calls[0].id, "toolu_01");
    XX_TEST_EXPECT_EQ(completion.message.tool_calls[0].name, "get_weather");
    XX_TEST_EXPECT_TRUE(
        completion.message.tool_calls[0].arguments.find("Tokyo") != std::string::npos
    );
}

void test_parse_response_thinking() {
    auto resp       = utilxx_base::Json::parse(R"({
    "id": "msg_003",
    "type": "message",
    "role": "assistant",
    "content": [
      {"type": "thinking", "thinking": "Let me reason step by step..."},
      {"type": "text", "text": "The answer is 42."}
    ],
    "stop_reason": "end_turn",
    "usage": {"input_tokens": 5, "output_tokens": 20}
  })");
    auto completion = server::AnthropicProvider::parseResponse(resp);
    XX_TEST_EXPECT_EQ(completion.message.content, "The answer is 42.");
    XX_TEST_EXPECT_EQ(completion.message.reasoning_content, "Let me reason step by step...");
}

void test_parse_response_mixed() {
    auto resp       = utilxx_base::Json::parse(R"({
    "id": "msg_004",
    "type": "message",
    "role": "assistant",
    "content": [
      {"type": "thinking", "thinking": "Hmm..."},
      {"type": "text", "text": "Part 1. "},
      {"type": "text", "text": "Part 2."},
      {"type": "tool_use", "id": "toolu_02", "name": "calc", "input": {"expr": "6*7"}}
    ],
    "stop_reason": "tool_use",
    "usage": {"input_tokens": 8, "output_tokens": 30}
  })");
    auto completion = server::AnthropicProvider::parseResponse(resp);
    XX_TEST_EXPECT_EQ(completion.message.content, "Part 1. Part 2.");
    XX_TEST_EXPECT_EQ(completion.message.reasoning_content, "Hmm...");
    XX_TEST_EXPECT_EQ(completion.message.tool_calls.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(completion.message.tool_calls[0].name, "calc");
}

void test_parse_response_usage() {
    auto resp       = utilxx_base::Json::parse(R"({
    "id": "msg_005",
    "type": "message",
    "role": "assistant",
    "content": [{"type": "text", "text": "Hi"}],
    "usage": {"input_tokens": 100, "output_tokens": 50}
  })");
    auto completion = server::AnthropicProvider::parseResponse(resp);
    XX_TEST_EXPECT_EQ(completion.usage.prompt_tokens, 100);
    XX_TEST_EXPECT_EQ(completion.usage.completion_tokens, 50);
    XX_TEST_EXPECT_EQ(completion.usage.total_tokens, 150);
}

// ---------------------------------------------------------------------------
// mock 服务器
// ---------------------------------------------------------------------------

enum class AnthropicMockMode {
    Normal,
    ToolCall,
    Think,
    RateLimit,
    ServerError,
    Streaming,
    StreamingThinking,
    StreamingToolCall,
};

class MockAnthropicServer {
public:

    std::unique_ptr<HttpServer> server;
    std::thread                 thread;
    AnthropicMockMode           mode = AnthropicMockMode::Normal;
    std::string                 lastRequestBody;
    std::string                 lastRequestHeaders;
    std::string                 lastSessionIdHeader;
    std::string                 lastOpencodeSessionHeader;

    std::vector<std::string>         sseChunks;
    std::optional<utilxx_base::Json> customResponse;

    // 响应前等待时长 (0 = 不等待), 用于取消/超时类测试
    std::chrono::milliseconds responseDelay{0};

    static std::string sseEvent(std::string_view event, std::string_view data) {
        return "event: " + std::string(event) + "\ndata: " + std::string(data) + "\n\n";
    }

    utilxx_base::Json
        makeTextResponse(std::string_view content, int inputTok = 10, int outputTok = 5) const {
        return utilxx_base::Json::parse(
            R"({
      "id": "msg_mock",
      "type": "message",
      "role": "assistant",
      "content": [{"type": "text", "text": ")"
            + std::string(content) + R"("}],
      "stop_reason": "end_turn",
      "usage": {"input_tokens": )"
            + std::to_string(inputTok) + R"(, "output_tokens": )" + std::to_string(outputTok) + R"(}
    })"
        );
    }

    utilxx_base::Json makeToolCallResponse() const {
        return utilxx_base::Json::parse(R"({
      "id": "msg_tool",
      "type": "message",
      "role": "assistant",
      "content": [
        {"type": "text", "text": "Let me check."},
        {"type": "tool_use", "id": "toolu_mock", "name": "get_weather", "input": {"location": "Tokyo"}}
      ],
      "stop_reason": "tool_use",
      "usage": {"input_tokens": 15, "output_tokens": 20}
    })");
    }

    utilxx_base::Json makeThinkingResponse() const {
        return utilxx_base::Json::parse(R"({
      "id": "msg_think",
      "type": "message",
      "role": "assistant",
      "content": [
        {"type": "thinking", "thinking": "Step by step reasoning..."},
        {"type": "text", "text": "The answer is 42."}
      ],
      "stop_reason": "end_turn",
      "usage": {"input_tokens": 8, "output_tokens": 25}
    })");
    }
};

std::unique_ptr<MockAnthropicServer> startAnthropicMockServer(uint16_t& outPort) {
    auto mock = std::make_unique<MockAnthropicServer>();

    // 默认的流式分片
    mock->sseChunks = {
        MockAnthropicServer::sseEvent(
            "message_start",
            R"({"type":"message_start","message":{"id":"msg_stream","type":"message","role":"assistant","usage":{"input_tokens":5}}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Hello"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":" world"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":0})"
        ),
        MockAnthropicServer::sseEvent(
            "message_delta",
            R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":3}})"
        ),
        MockAnthropicServer::sseEvent("message_stop", R"({"type":"message_stop"})"),
    };

    mock->server = std::make_unique<HttpServer>(
        HttpServer::Config{.address = "127.0.0.1", .port = 0, .ioThreads = 1}
    );

    auto handle = [mock = mock.get(
                   )](HttpServer::Request& req, HttpServer::Response& resp, std::string_view
                  ) -> asio::awaitable<void> {
        mock->lastRequestBody = req.body();
        // 保存请求头以便校验
        std::string headers;
        for (const auto& field : req) {
            headers += std::string(field.name_string()) + ": " + std::string(field.value()) + "\n";
        }
        mock->lastRequestHeaders        = headers;
        mock->lastSessionIdHeader       = std::string(req["x-session-id"]);
        mock->lastOpencodeSessionHeader = std::string(req["x-opencode-session"]);

        if (mock->responseDelay.count() > 0) {
            auto               ex = co_await asio::this_coro::executor;
            asio::steady_timer delayTimer(ex, mock->responseDelay);
            co_await delayTimer.async_wait(asio::use_awaitable);
        }

        switch (mock->mode) {
            case AnthropicMockMode::RateLimit:
                resp.result(boost::beast::http::status::too_many_requests);
                resp.set(boost::beast::http::field::content_type, "application/json");
                resp.set(boost::beast::http::field::retry_after, "7");
                resp.body(
                ) = R"({"type":"error","error":{"type":"rate_limit_error","message":"Rate limit exceeded"}})";
                resp.prepare_payload();
                break;

            case AnthropicMockMode::ServerError:
                resp.result(boost::beast::http::status::internal_server_error);
                resp.set(boost::beast::http::field::content_type, "application/json");
                resp.body()
                    = R"({"type":"error","error":{"type":"api_error","message":"Internal error"}})";
                resp.prepare_payload();
                break;

            case AnthropicMockMode::ToolCall:
                resp.result(boost::beast::http::status::ok);
                resp.set(boost::beast::http::field::content_type, "application/json");
                resp.body() = mock->makeToolCallResponse().dump();
                resp.prepare_payload();
                break;

            case AnthropicMockMode::Think:
                resp.result(boost::beast::http::status::ok);
                resp.set(boost::beast::http::field::content_type, "application/json");
                resp.body() = mock->makeThinkingResponse().dump();
                resp.prepare_payload();
                break;

            case AnthropicMockMode::Streaming:
            case AnthropicMockMode::StreamingThinking:
            case AnthropicMockMode::StreamingToolCall: {
                resp.result(boost::beast::http::status::ok);
                resp.set(boost::beast::http::field::content_type, "text/event-stream");
                resp.set(boost::beast::http::field::cache_control, "no-cache");
                resp.keep_alive(false);
                std::string sseBody;
                for (const auto& chunk : mock->sseChunks) {
                    sseBody += chunk;
                }
                resp.body() = sseBody;
                resp.prepare_payload();
                break;
            }

            case AnthropicMockMode::Normal:
            default:
                resp.result(boost::beast::http::status::ok);
                resp.set(boost::beast::http::field::content_type, "application/json");
                if (mock->customResponse.has_value()) {
                    resp.body() = mock->customResponse->dump();
                    mock->customResponse.reset();
                } else {
                    resp.body() = mock->makeTextResponse("Hello from Claude!").dump();
                }
                resp.prepare_payload();
                break;
        }
        co_return;
    };

    mock->server->router().add("/v1/messages", 2, std::make_shared<HttpServer::Handler>(handle));

    mock->thread = std::thread([s = mock->server.get()]() {
        s->start();
    });

    for (int i = 0; i < 100; ++i) {
        outPort = mock->server->port();
        if (outPort != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (outPort == 0) {
        mock->server->stop();
        if (mock->thread.joinable()) {
            mock->thread.join();
        }
        return nullptr;
    }

    for (int i = 0; i < 100; ++i) {
        try {
            asio::io_context      tmpCtx;
            asio::ip::tcp::socket sock(tmpCtx);
            sock.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), outPort));
            sock.close();
            break;
        } catch (...) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    return mock;
}

// ---------------------------------------------------------------------------
// 集成测试
// ---------------------------------------------------------------------------

asio::awaitable<void> test_non_streaming_completion(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::Normal;

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Say hello"}
    };

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.role, "assistant");
        XX_TEST_EXPECT_TRUE(result.message.content.find("Hello") != std::string::npos);
        XX_TEST_EXPECT_TRUE(result.usage.total_tokens > 0);

        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_EQ(sent["model"].get<std::string>(), "claude-sonnet-4-20250514");
        XX_TEST_EXPECT_TRUE(sent.contains("messages"));
        XX_TEST_EXPECT_TRUE(sent.contains("max_tokens"));
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "non-streaming completion failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_non_streaming_tool_call(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::ToolCall;

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Weather?"}
    };
    params.tools = {
        neograph::ChatTool{
                           .name        = "get_weather",
                           .description = "Get weather",
                           .parameters  = agentxx::util::parseNeographJson(
                R"({"type":"object","properties":{"location":{"type":"string"}}})"
            )
        }
    };

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.role, "assistant");
        XX_TEST_EXPECT_FALSE(result.message.tool_calls.empty());
        if (!result.message.tool_calls.empty()) {
            XX_TEST_EXPECT_EQ(result.message.tool_calls[0].name, "get_weather");
            XX_TEST_EXPECT_TRUE(
                result.message.tool_calls[0].arguments.find("Tokyo") != std::string::npos
            );
        }
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "tool call failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_non_streaming_thinking(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::Think;

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Think step by step"}
    };

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.content, "The answer is 42.");
        XX_TEST_EXPECT_TRUE(!result.message.reasoning_content.empty());
        XX_TEST_EXPECT_TRUE(
            result.message.reasoning_content.find("reasoning") != std::string::npos
        );
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "thinking test failed: " << e.what() << std::endl;
    }
}

/// prompt 缓存断点: 打开 `cache_control` 时, 断点落在稳定前缀末尾
///
/// 覆盖: system 字符串转内容块数组 (末块带断点) / 工具定义只给最后一个加断点 /
/// 消息断点落在**动态段之前**那条 (末条 `<dynamic_context ...>` 不加断点)
asio::awaitable<void> test_cache_control_breakpoints(MockAnthropicServer& mock, uint16_t port) {
    const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode                 = AnthropicMockMode::Normal;

    auto cfg         = makeAntCfg("sk-ant-test", baseUrl);
    cfg.cacheControl = true;
    auto provider    = server::AnthropicProvider::create(cfg);

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "system",    .content = "你是助手"   },
        neograph::ChatMessage{.role = "user",      .content = "第一轮问题"},
        neograph::ChatMessage{.role = "assistant", .content = "第一轮回答"},
    };
    // 请求末尾的动态段 (稳定段/动态段分离): 内容每轮都可能变,
    // 断点若落在它上面就每轮写新缓存而读不到旧缓存, 因此必须跳过
    {
        neograph::ChatMessage dyn;
        dyn.role    = "user";
        dyn.content = "<dynamic_context source=\"memory\">\n记忆内容\n</dynamic_context>\n";
        dyn.flags   = neograph::MessageFlag::AutoInserted;
        params.messages.push_back(std::move(dyn));
    }
    params.tools = {
        neograph::ChatTool{
                           .name        = "tool_a",
                           .description = "A",
                           .parameters  = agentxx::util::parseNeographJson(R"({"type":"object"})")
        },
        neograph::ChatTool{
                           .name        = "tool_b",
                           .description = "B",
                           .parameters  = agentxx::util::parseNeographJson(R"({"type":"object"})")
        },
    };

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.role, "assistant");

        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);

        // ① 系统提示: 字符串形态转成内容块数组, 末块带断点 (原文不变)
        XX_TEST_EXPECT_TRUE(sent.contains("system"));
        XX_TEST_EXPECT_TRUE(sent["system"].is_array());
        if (sent["system"].is_array() && !sent["system"].empty()) {
            const auto& block = sent["system"].back();
            XX_TEST_EXPECT_EQ(block.value("type", std::string{}), std::string{"text"});
            XX_TEST_EXPECT_EQ(block.value("text", std::string{}), std::string{"你是助手"});
            XX_TEST_EXPECT_TRUE(block.contains("cache_control"));
            if (block.contains("cache_control")) {
                XX_TEST_EXPECT_EQ(
                    block["cache_control"].value("type", std::string{}),
                    std::string{"ephemeral"}
                );
            }
        }

        // ② 工具定义: 只有最后一个带断点 (前缀断点之后的工具变化不影响缓存)
        XX_TEST_EXPECT_TRUE(sent.contains("tools"));
        XX_TEST_EXPECT_EQ(sent["tools"].size(), size_t{2});
        XX_TEST_EXPECT_FALSE(sent["tools"][0].contains("cache_control"));
        XX_TEST_EXPECT_TRUE(sent["tools"][1].contains("cache_control"));

        // ③ 消息: 末条是动态段 (不加断点), 断点落在前一条 (第一轮回答) 上
        XX_TEST_EXPECT_TRUE(sent.contains("messages"));
        const auto& msgs = sent["messages"];
        XX_TEST_EXPECT_GE(msgs.size(), size_t{3});
        if (msgs.size() >= 3) {
            const auto& dynamicMsg = msgs.back();
            XX_TEST_EXPECT_EQ(dynamicMsg.value("role", std::string{}), std::string{"user"});
            XX_TEST_EXPECT_TRUE(
                dynamicMsg["content"].is_string()
                && dynamicMsg["content"].get<std::string>().starts_with("<dynamic_context")
            );
            // 字符串内容里不会带 cache_control (断点不落在动态段上)
            XX_TEST_EXPECT_FALSE(
                dynamicMsg["content"].get<std::string>().find("cache_control") != std::string::npos
            );

            const auto& stableMsg = msgs[msgs.size() - 2];
            XX_TEST_EXPECT_EQ(stableMsg.value("role", std::string{}), std::string{"assistant"});
            XX_TEST_EXPECT_TRUE(stableMsg["content"].is_array());
            if (stableMsg["content"].is_array() && !stableMsg["content"].empty()) {
                const auto& block = stableMsg["content"].back();
                XX_TEST_EXPECT_TRUE(block.contains("cache_control"));
                XX_TEST_EXPECT_EQ(block.value("text", std::string{}), std::string{"第一轮回答"});
            }
        }

        // 未打开开关时请求体里不出现该字段 (兼容不认识的网关)
        {
            auto cfgOff         = makeAntCfg("sk-ant-test", baseUrl);
            cfgOff.cacheControl = false;
            auto providerOff    = server::AnthropicProvider::create(cfgOff);
            co_await providerOff->invoke(params, nullptr);
            XX_TEST_EXPECT_TRUE(mock.lastRequestBody.find("cache_control") == std::string::npos);
        }
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "cache breakpoint test failed: " << e.what() << std::endl;
    }
}

/// 缓存用量: Anthropic 的 input_tokens 只含未命中缓存的输入,
/// 缓存读/写量单独回报 —— 统一折算成整段 prompt 规模, 并保留写入量供用量记录使用
asio::awaitable<void> test_usage_cache_tokens(MockAnthropicServer& mock, uint16_t port) {
    const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode                 = AnthropicMockMode::Normal;
    mock.customResponse       = utilxx_base::Json::parse(R"({
        "id": "msg_cache",
        "type": "message",
        "role": "assistant",
        "content": [{"type": "text", "text": "cached answer"}],
        "stop_reason": "end_turn",
        "usage": {
            "input_tokens": 100,
            "output_tokens": 20,
            "cache_read_input_tokens": 900,
            "cache_creation_input_tokens": 512
        }
    })");

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "cache usage?"}
    };

    try {
        auto result = co_await provider->invoke(params, nullptr);
        // prompt = input + cache_read + cache_creation (整段 prompt 规模)
        XX_TEST_EXPECT_EQ(result.usage.prompt_tokens, 100 + 900 + 512);
        XX_TEST_EXPECT_EQ(result.usage.completion_tokens, 20);
        XX_TEST_EXPECT_EQ(result.usage.total_tokens, 100 + 900 + 512 + 20);
        XX_TEST_EXPECT_EQ(result.usage.cached_prompt_tokens, 900);

        // 补充用量经额外字段带给模型调用节点; 取出后置空 (不进入会话消息)
        const auto detail = agentxx::protocol::readUsageDetail(result);
        XX_TEST_EXPECT_EQ(detail.cacheReadTokens, int64_t{900});
        XX_TEST_EXPECT_EQ(detail.cacheWriteTokens, int64_t{512});
        const auto taken = agentxx::protocol::takeUsageDetail(result);
        XX_TEST_EXPECT_EQ(taken.cacheWriteTokens, int64_t{512});
        XX_TEST_EXPECT_TRUE(agentxx::protocol::readUsageDetail(result).empty());
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "cache usage test failed: " << e.what() << std::endl;
    }
}

/// 缓存用量 (流式): message_start 报输入与缓存量, message_delta 只报输出量 ——
/// 缺失字段必须沿用已知值, 不能把 prompt 计数清零
asio::awaitable<void> test_streaming_usage_cache_tokens(MockAnthropicServer& mock, uint16_t port) {
    const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode                 = AnthropicMockMode::Streaming;
    mock.sseChunks            = {
        MockAnthropicServer::sseEvent(
            "message_start",
            R"({"type":"message_start","message":{"id":"msg_stream","type":"message","role":"assistant","usage":{"input_tokens":7,"cache_read_input_tokens":800,"cache_creation_input_tokens":64}}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"hi"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":0})"
        ),
        MockAnthropicServer::sseEvent(
            "message_delta",
            R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":4}})"
        ),
        MockAnthropicServer::sseEvent("message_stop", R"({"type":"message_stop"})"),
    };

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "stream cache usage"}
    };

    try {
        // 有 stream 回调才会走向流式路径 (与真实调用一致)
        neograph::StreamCallback noop   = [](const std::string&) {};
        auto                     result = co_await provider->invoke(params, noop);
        XX_TEST_EXPECT_EQ(result.usage.prompt_tokens, 7 + 800 + 64);
        XX_TEST_EXPECT_EQ(result.usage.completion_tokens, 4);
        XX_TEST_EXPECT_EQ(result.usage.total_tokens, 7 + 800 + 64 + 4);
        XX_TEST_EXPECT_EQ(result.usage.cached_prompt_tokens, 800);
        const auto detail = agentxx::protocol::readUsageDetail(result);
        XX_TEST_EXPECT_EQ(detail.cacheReadTokens, int64_t{800});
        XX_TEST_EXPECT_EQ(detail.cacheWriteTokens, int64_t{64});
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming cache usage test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_rate_limit_error(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::RateLimit;

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "hello"}
    };

    bool caught     = false;
    int  retryAfter = -2;
    try {
        co_await provider->invoke(params, nullptr);
    } catch (const neograph::RateLimitError& e) {
        caught     = true;
        retryAfter = e.retry_after_seconds();
    } catch (...) {
    }

    if (caught) {
        XX_TEST_PASSED++;
        XX_TEST_EXPECT_EQ(retryAfter, 7);
    } else {
        XX_TEST_FAILED++;
        TEST_FAIL << "expected RateLimitError" << std::endl;
    }
}

asio::awaitable<void> test_server_error(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::ServerError;

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "trigger error"}
    };

    bool caught = false;
    try {
        co_await provider->invoke(params, nullptr);
    } catch (const std::runtime_error& e) {
        caught = true;
        XX_TEST_EXPECT_TRUE(std::string(e.what()).find("500") != std::string::npos);
    } catch (...) {
    }

    if (caught) {
        XX_TEST_PASSED++;
    } else {
        XX_TEST_FAILED++;
        TEST_FAIL << "expected runtime_error for 500" << std::endl;
    }
}

asio::awaitable<void> test_request_headers(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::Normal;

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-header-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "test headers"}
    };

    try {
        co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_TRUE(
            mock.lastRequestHeaders.find("x-api-key: sk-ant-header-test") != std::string::npos
        );
        XX_TEST_EXPECT_TRUE(
            mock.lastRequestHeaders.find("anthropic-version: 2023-06-01") != std::string::npos
        );
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "request headers test failed: " << e.what() << std::endl;
    }
}

/// 会话 ID 请求头测试: AnthropicProvider 需在请求头携带 X-Session-Id 和 X-Opencode-Session
asio::awaitable<void> test_session_id_headers_sent(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::Normal;

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    // 1. 非流式调用携带 session_id
    {
        neograph::CompletionParams params;
        params.model    = "claude-sonnet-4-20250514";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "session test"}
        };
        params.extra_fields["session_id"] = "test-session-anthropic-001";

        try {
            co_await provider->invoke(params, nullptr);
            XX_TEST_EXPECT_EQ(mock.lastSessionIdHeader, "test-session-anthropic-001");
            XX_TEST_EXPECT_EQ(mock.lastOpencodeSessionHeader, "test-session-anthropic-001");
            XX_TEST_EXPECT_EQ(mock.lastSessionIdHeader, mock.lastOpencodeSessionHeader);

            // 校验内部控制字段未泄露进 request body
            auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
            XX_TEST_EXPECT_FALSE(sent.contains("session_id"));
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "session id headers (anthropic non-streaming) test failed: " << e.what()
                      << std::endl;
        }
    }

    // 2. 流式调用携带 session_id
    {
        mock.mode      = AnthropicMockMode::Streaming;
        mock.sseChunks = {
            MockAnthropicServer::sseEvent(
                "message_start",
                R"({"type":"message_start","message":{"id":"msg_s","type":"message","role":"assistant","usage":{"input_tokens":5}}})"
            ),
            MockAnthropicServer::sseEvent(
                "content_block_start",
                R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"
            ),
            MockAnthropicServer::sseEvent(
                "content_block_delta",
                R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"hello"}})"
            ),
            MockAnthropicServer::sseEvent(
                "content_block_stop",
                R"({"type":"content_block_stop","index":0})"
            ),
            MockAnthropicServer::sseEvent(
                "message_delta",
                R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":3}})"
            ),
            MockAnthropicServer::sseEvent("message_stop", R"({"type":"message_stop"})")
        };

        neograph::CompletionParams params;
        params.model    = "claude-sonnet-4-20250514";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "session stream test"}
        };
        params.extra_fields["session_id"] = "test-session-anthropic-stream-002";

        try {
            co_await provider->invoke(params, [](const std::string&) {});
            XX_TEST_EXPECT_EQ(mock.lastSessionIdHeader, "test-session-anthropic-stream-002");
            XX_TEST_EXPECT_EQ(mock.lastOpencodeSessionHeader, "test-session-anthropic-stream-002");
            XX_TEST_EXPECT_EQ(mock.lastSessionIdHeader, mock.lastOpencodeSessionHeader);
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "session id headers (anthropic streaming) test failed: " << e.what()
                      << std::endl;
        }
        mock.mode = AnthropicMockMode::Normal;
    }

    // 3. 无 session_id 时不发送对应请求头
    {
        neograph::CompletionParams params;
        params.model    = "claude-sonnet-4-20250514";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "no session"}
        };

        try {
            co_await provider->invoke(params, nullptr);
            XX_TEST_EXPECT_TRUE(mock.lastSessionIdHeader.empty());
            XX_TEST_EXPECT_TRUE(mock.lastOpencodeSessionHeader.empty());
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "empty session id test failed: " << e.what() << std::endl;
        }
    }
}

asio::awaitable<void> test_request_body_format(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::Normal;

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "system", .content = "Be helpful."},
        neograph::ChatMessage{.role = "user",   .content = "Hi"         },
    };
    params.tools = {
        neograph::ChatTool{
                           .name        = "search",
                           .description = "Search the web",
                           .parameters  = agentxx::util::parseNeographJson(R"({"type":"object","properties":{}})")
        }
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);

        // system 应在顶层
        XX_TEST_EXPECT_TRUE(sent.contains("system"));
        XX_TEST_EXPECT_EQ(sent["system"].get<std::string>(), "Be helpful.");

        // messages 里不应包含 system
        XX_TEST_EXPECT_EQ(sent["messages"].size(), (size_t)1);
        XX_TEST_EXPECT_EQ(sent["messages"][0]["role"].get<std::string>(), "user");

        // tools 应使用 input_schema
        XX_TEST_EXPECT_TRUE(sent.contains("tools"));
        XX_TEST_EXPECT_TRUE(sent["tools"][0].contains("input_schema"));
        XX_TEST_EXPECT_FALSE(sent["tools"][0].contains("parameters"));

        // max_tokens required
        XX_TEST_EXPECT_TRUE(sent.contains("max_tokens"));
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "request body format test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_sendthinking_in_request_body(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::Normal;

    auto provider
        = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl, 10, 10, true));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{
                              .role              = "assistant",
                              .content           = "Final answer",
                              .reasoning_content = "Deep thinking..."
        },
        neograph::ChatMessage{.role = "user", .content = "Continue"}
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);

        // 第一条消息应带 thinking 内容块
        XX_TEST_EXPECT_TRUE(sent["messages"][0]["content"].is_array());
        XX_TEST_EXPECT_EQ(sent["messages"][0]["content"].size(), (size_t)2);
        XX_TEST_EXPECT_EQ(sent["messages"][0]["content"][0]["type"].get<std::string>(), "thinking");
        XX_TEST_EXPECT_EQ(
            sent["messages"][0]["content"][0]["thinking"].get<std::string>(),
            "Deep thinking..."
        );
        XX_TEST_EXPECT_EQ(sent["messages"][0]["content"][1]["type"].get<std::string>(), "text");
        XX_TEST_EXPECT_EQ(
            sent["messages"][0]["content"][1]["text"].get<std::string>(),
            "Final answer"
        );
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "sendThinking integration test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_streaming_completion(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::Streaming;

    // 重置为默认的流式分片
    mock.sseChunks = {
        MockAnthropicServer::sseEvent(
            "message_start",
            R"({"type":"message_start","message":{"id":"msg_s","type":"message","role":"assistant","usage":{"input_tokens":5}}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Hello"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":" world"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":0})"
        ),
        MockAnthropicServer::sseEvent(
            "message_delta",
            R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":3}})"
        ),
        MockAnthropicServer::sseEvent("message_stop", R"({"type":"message_stop"})"),
    };

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Stream hello"}
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.role, "assistant");
        XX_TEST_EXPECT_EQ(result.message.content, "Hello world");
        XX_TEST_EXPECT_EQ(accumulated, "Hello world");
        XX_TEST_EXPECT_TRUE(result.usage.total_tokens > 0);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming completion failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_streaming_thinking(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::StreamingThinking;

    mock.sseChunks = {
        MockAnthropicServer::sseEvent(
            "message_start",
            R"({"type":"message_start","message":{"id":"msg_t","type":"message","role":"assistant","usage":{"input_tokens":5}}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Let me think"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":" carefully..."}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":0})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"The answer is 42."}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":1})"
        ),
        MockAnthropicServer::sseEvent(
            "message_delta",
            R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":10}})"
        ),
        MockAnthropicServer::sseEvent("message_stop", R"({"type":"message_stop"})"),
    };

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Think about it"}
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.content, "The answer is 42.");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "Let me think carefully...");
        // StreamCallback 只收到正文分片; thinking 在
        // reasoning_content 里
        XX_TEST_EXPECT_EQ(accumulated, "The answer is 42.");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming thinking failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_streaming_tool_call(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::StreamingToolCall;

    mock.sseChunks = {
        MockAnthropicServer::sseEvent(
            "message_start",
            R"({"type":"message_start","message":{"id":"msg_tc","type":"message","role":"assistant","usage":{"input_tokens":10}}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"toolu_stream","name":"get_weather"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"location\":"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"\"Tokyo\"}"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":0})"
        ),
        MockAnthropicServer::sseEvent(
            "message_delta",
            R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":8}})"
        ),
        MockAnthropicServer::sseEvent("message_stop", R"({"type":"message_stop"})"),
    };

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Weather in Tokyo?"}
    };
    params.tools = {
        neograph::ChatTool{
                           .name        = "get_weather",
                           .description = "Get weather",
                           .parameters  = agentxx::util::parseNeographJson(
                R"({"type":"object","properties":{"location":{"type":"string"}}})"
            )
        }
    };

    neograph::StreamCallback noop = [](const std::string&) {};

    try {
        auto result = co_await provider->invoke(params, noop);
        XX_TEST_EXPECT_EQ(result.message.tool_calls.size(), (size_t)1);
        if (!result.message.tool_calls.empty()) {
            XX_TEST_EXPECT_EQ(result.message.tool_calls[0].id, "toolu_stream");
            XX_TEST_EXPECT_EQ(result.message.tool_calls[0].name, "get_weather");
            XX_TEST_EXPECT_TRUE(
                result.message.tool_calls[0].arguments.find("Tokyo") != std::string::npos
            );
        }
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming tool call failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_streaming_mixed_thinking_and_content(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::StreamingThinking;

    mock.sseChunks = {
        MockAnthropicServer::sseEvent(
            "message_start",
            R"({"type":"message_start","message":{"id":"msg_mix","type":"message","role":"assistant","usage":{"input_tokens":5}}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Hmm..."}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":0})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"Result."}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":1})"
        ),
        MockAnthropicServer::sseEvent(
            "message_delta",
            R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":6}})"
        ),
        MockAnthropicServer::sseEvent("message_stop", R"({"type":"message_stop"})"),
    };

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Mixed test"}
    };

    std::string              contentAccum;
    std::string              thinkingAccum;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        contentAccum += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.content, "Result.");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "Hmm...");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming mixed test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_streaming_usage(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::Streaming;

    mock.sseChunks = {
        MockAnthropicServer::sseEvent(
            "message_start",
            R"({"type":"message_start","message":{"id":"msg_u","type":"message","role":"assistant","usage":{"input_tokens":42}}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Hi"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":0})"
        ),
        MockAnthropicServer::sseEvent(
            "message_delta",
            R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":7}})"
        ),
        MockAnthropicServer::sseEvent("message_stop", R"({"type":"message_stop"})"),
    };

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Usage test"}
    };

    neograph::StreamCallback noop = [](const std::string&) {};

    try {
        auto result = co_await provider->invoke(params, noop);
        XX_TEST_EXPECT_EQ(result.usage.prompt_tokens, 42);
        XX_TEST_EXPECT_EQ(result.usage.completion_tokens, 7);
        XX_TEST_EXPECT_EQ(result.usage.total_tokens, 49);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming usage test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_streaming_malformed_event_skipped(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::Streaming;

    mock.sseChunks = {
        MockAnthropicServer::sseEvent(
            "message_start",
            R"({"type":"message_start","message":{"id":"msg_m","type":"message","role":"assistant","usage":{"input_tokens":3}}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"
        ),
        "event: content_block_delta\ndata: not-valid-json\n\n",
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"OK"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":0})"
        ),
        MockAnthropicServer::sseEvent(
            "message_delta",
            R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":1}})"
        ),
        MockAnthropicServer::sseEvent("message_stop", R"({"type":"message_stop"})"),
    };

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Malformed test"}
    };

    neograph::StreamCallback noop = [](const std::string&) {};

    try {
        auto result = co_await provider->invoke(params, noop);
        XX_TEST_EXPECT_EQ(result.message.content, "OK");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "malformed event test failed: " << e.what() << std::endl;
    }
}

/// 流未收到 message_stop 就结束 (HTTP 层完整但 SSE 协议层被截断) 必须报错,
/// 不能把截断的响应静默当作正常结果返回
asio::awaitable<void>
    test_streaming_missing_message_stop_throws(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::Streaming;

    mock.sseChunks = {
        MockAnthropicServer::sseEvent(
            "message_start",
            R"({"type":"message_start","message":{"id":"msg_t2","type":"message","role":"assistant","usage":{"input_tokens":3}}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Partial"}})"
        ),
        // 故意不包含 message_stop: 模拟长输出被中间代理截断
    };

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Truncation test"}
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    bool        threw = false;
    std::string errMsg;
    try {
        co_await provider->invoke(params, onChunk);
    } catch (const std::exception& e) {
        threw  = true;
        errMsg = e.what();
    }
    XX_TEST_EXPECT_TRUE(threw);
    XX_TEST_EXPECT_TRUE(errMsg.find("truncated") != std::string::npos);
    // 截断前已送达的增量数据仍应已回调给调用方 (用于 UI 展示)
    XX_TEST_EXPECT_EQ(accumulated, "Partial");
}

asio::awaitable<void> test_thinking_callback_separation(MockAnthropicServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = AnthropicMockMode::StreamingThinking;

    mock.sseChunks = {
        MockAnthropicServer::sseEvent(
            "message_start",
            R"({"type":"message_start","message":{"id":"msg_sep","type":"message","role":"assistant","usage":{"input_tokens":5}}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Deep thought"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":0})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"Answer"}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_stop",
            R"({"type":"content_block_stop","index":1})"
        ),
        MockAnthropicServer::sseEvent(
            "message_delta",
            R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":5}})"
        ),
        MockAnthropicServer::sseEvent("message_stop", R"({"type":"message_stop"})"),
    };

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Separation test"}
    };

    // 设置 thinking 回调, 把 thinking 与正文分开
    std::string thinkingAccum;
    std::string contentAccum;

    try {
        auto result = co_await provider->invoke_format_data(
            params,
            [&](const neograph::ChatStreamChunk& chunk) {
                switch (chunk.type) {
                    case neograph::ChatStreamChunk::TYPE_CONTENT: {
                        contentAccum += chunk.data;
                    } break;
                    case neograph::ChatStreamChunk::TYPE_THINKING: {
                        thinkingAccum += chunk.data;
                    } break;
                }
            }
        );
        XX_TEST_EXPECT_EQ(result.message.content, "Answer");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "Deep thought");
        // 设置了 thinking_callback 后, on_chunk 只应拿到正文
        XX_TEST_EXPECT_EQ(contentAccum, "Answer");
        XX_TEST_EXPECT_EQ(thinkingAccum, "Deep thought");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "thinking callback separation failed: " << e.what() << std::endl;
    }
}

// ---------------------------------------------------------------------------
// 真实流式校验 —— 服务器分片并带延迟发送
// ---------------------------------------------------------------------------

static std::string antChunkFrame(const std::string& data) {
    // 缓冲区要放得下完整长度: %zx 最多 16 位十六进制 + CRLF + 结尾 '\0'
    char hexBuf[32];
    snprintf(hexBuf, sizeof(hexBuf), "%zx\r\n", data.size());
    return std::string(hexBuf) + data + "\r\n";
}

class AnthropicDelayedStreamServer {
public:

    std::thread               thread;
    uint16_t                  boundPort = 0;
    std::vector<std::string>  chunks;
    std::chrono::milliseconds delay{80};
    std::atomic<bool>         stopped{false};

private:

    asio::io_context                         ioCtx;
    std::unique_ptr<asio::ip::tcp::acceptor> acceptor;
    asio::ip::tcp::endpoint                  ep;

public:

    void start() {
        acceptor = std::make_unique<asio::ip::tcp::acceptor>(
            ioCtx,
            asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)
        );
        ep        = acceptor->local_endpoint();
        boundPort = ep.port();

        thread = std::thread([this]() {
            while (!stopped.load()) {
                utilxx_base::AsioErrorCode ec;
                asio::ip::tcp::socket      sock(ioCtx);
                acceptor->accept(sock, ec);
                if (ec) {
                    break;
                }
                if (stopped.load()) {
                    break;
                }
                handleConn(sock);
            }
        });
    }

    void stop() {
        stopped.store(true);
        if (acceptor) {
            utilxx_base::AsioErrorCode ec;
            asio::ip::tcp::socket      dummy(ioCtx);
            dummy.connect(ep, ec);
            acceptor->close(ec);
        }
        if (thread.joinable()) {
            thread.join();
        }
    }

private:

    void handleConn(asio::ip::tcp::socket& sock) {
        namespace http = boost::beast::http;
        utilxx_base::AsioErrorCode ec;

        boost::beast::flat_buffer        buf;
        http::request<http::string_body> req;
        http::read(sock, buf, req, ec);
        if (ec) {
            return;
        }

        std::string header = "HTTP/1.1 200 OK\r\n"
                             "Content-Type: text/event-stream\r\n"
                             "Cache-Control: no-cache\r\n"
                             "Transfer-Encoding: chunked\r\n"
                             "\r\n";
        asio::write(sock, asio::buffer(header), ec);
        if (ec) {
            return;
        }

        for (const auto& chunk : chunks) {
            auto framed = antChunkFrame(chunk);
            asio::write(sock, asio::buffer(framed), ec);
            if (ec) {
                return;
            }
            std::this_thread::sleep_for(delay);
        }

        std::string finalChunk = "0\r\n\r\n";
        asio::write(sock, asio::buffer(finalChunk), ec);
        sock.shutdown(asio::ip::tcp::socket::shutdown_send, ec);
    }
};

void test_anthropic_true_streaming_incremental() {
    auto srv    = std::make_unique<AnthropicDelayedStreamServer>();
    srv->chunks = {
        "event: message_start\ndata: "
        "{\"type\":\"message_start\",\"message\":{\"id\":\"msg_ts\",\"type\":"
        "\"message\",\"role\":\"assistant\",\"usage\":{\"input_tokens\":5}}}\n\n",
        "event: content_block_start\ndata: "
        "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{"
        "\"type\":\"text\",\"text\":\"\"}}\n\n",
        "event: content_block_delta\ndata: "
        "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":"
        "\"text_delta\",\"text\":\"X\"}}\n\n",
        "event: content_block_delta\ndata: "
        "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":"
        "\"text_delta\",\"text\":\"Y\"}}\n\n",
        "event: content_block_delta\ndata: "
        "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":"
        "\"text_delta\",\"text\":\"Z\"}}\n\n",
        "event: content_block_stop\ndata: "
        "{\"type\":\"content_block_stop\",\"index\":0}\n\n",
        "event: message_delta\ndata: "
        "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
        "\"usage\":{\"output_tokens\":3}}\n\n",
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
    };
    srv->delay = std::chrono::milliseconds(80);
    srv->start();

    std::string baseUrl  = "http://127.0.0.1:" + std::to_string(srv->boundPort);
    auto        provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Stream test"}
    };

    std::vector<std::chrono::steady_clock::time_point> callbackTimes;
    auto                                               startTime = std::chrono::steady_clock::now();

    neograph::StreamCallback onChunk = [&](const std::string&) {
        callbackTimes.push_back(std::chrono::steady_clock::now());
    };

    asio::io_context ctx;
    asio::co_spawn(
        ctx,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto result = co_await provider->invoke(params, onChunk);
            XX_TEST_EXPECT_EQ(result.message.content, "XYZ");
        }),
        asio::detached
    );
    ctx.run();

    XX_TEST_EXPECT_TRUE(callbackTimes.size() >= 3);

    if (callbackTimes.size() >= 3) {
        auto firstOffset = std::chrono::duration_cast<std::chrono::milliseconds>(
                               callbackTimes.front() - startTime
        )
                               .count();
        auto lastOffset = std::chrono::duration_cast<std::chrono::milliseconds>(
                              callbackTimes.back() - startTime
        )
                              .count();
        auto spread = lastOffset - firstOffset;

        XX_TEST_EXPECT_TRUE(spread >= 100);
        if (spread < 100) {
            TEST_FAIL << "streaming not incremental: spread=" << spread
                      << "ms, callbacks=" << callbackTimes.size() << std::endl;
        }
    }

    srv->stop();
}

// ---------------------------------------------------------------------------
// 超时测试 —— 连接、发送、读取
// ---------------------------------------------------------------------------

class AnthropicStallServer {
public:

    enum class Mode {
        NeverReadBody,
        PartialThenStall,
        AbortAfterChunks, // 发完 partialChunks 后直接断开 (不发 chunked 终止块)
    };

    std::thread              thread;
    uint16_t                 boundPort = 0;
    Mode                     mode      = Mode::NeverReadBody;
    std::vector<std::string> partialChunks;
    std::atomic<bool>        stopped{false};

private:

    asio::io_context                         ioCtx;
    std::unique_ptr<asio::ip::tcp::acceptor> acceptor;
    asio::ip::tcp::endpoint                  ep;

public:

    void start() {
        acceptor = std::make_unique<asio::ip::tcp::acceptor>(
            ioCtx,
            asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)
        );
        ep        = acceptor->local_endpoint();
        boundPort = ep.port();

        thread = std::thread([this]() {
            while (!stopped.load()) {
                utilxx_base::AsioErrorCode ec;
                asio::ip::tcp::socket      sock(ioCtx);
                acceptor->accept(sock, ec);
                if (ec) {
                    break;
                }
                if (stopped.load()) {
                    break;
                }
                handleConn(sock);
            }
        });
    }

    void stop() {
        stopped.store(true);
        if (acceptor) {
            utilxx_base::AsioErrorCode ec;
            asio::ip::tcp::socket      dummy(ioCtx);
            dummy.connect(ep, ec);
            acceptor->close(ec);
        }
        if (thread.joinable()) {
            thread.join();
        }
    }

private:

    void handleConn(asio::ip::tcp::socket& sock) {
        if (mode == Mode::NeverReadBody) {
            for (int i = 0; i < 1200 && !stopped.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            return;
        }

        namespace http = boost::beast::http;
        utilxx_base::AsioErrorCode ec;

        boost::beast::flat_buffer        buf;
        http::request<http::string_body> req;
        http::read(sock, buf, req, ec);
        if (ec) {
            return;
        }

        std::string header = "HTTP/1.1 200 OK\r\n"
                             "Content-Type: text/event-stream\r\n"
                             "Transfer-Encoding: chunked\r\n"
                             "\r\n";
        asio::write(sock, asio::buffer(header), ec);
        if (ec) {
            return;
        }

        for (const auto& chunk : partialChunks) {
            auto framed = antChunkFrame(chunk);
            asio::write(sock, asio::buffer(framed), ec);
            if (ec) {
                return;
            }
        }

        if (mode == Mode::AbortAfterChunks) {
            // 不发 chunked 终止块直接关闭 (FIN), 模拟长输出末尾连接被对端中断
            return;
        }

        for (int i = 0; i < 1200 && !stopped.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
};

void test_anthropic_connect_timeout() {
    auto provider = server::AnthropicProvider::create(
        makeAntCfg("sk-ant-test", "http://192.0.2.1:12345", 2, 2)
    );

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "hello"}
    };

    auto             start  = std::chrono::steady_clock::now();
    bool             caught = false;
    asio::io_context ctx;
    asio::co_spawn(
        ctx,
        keepAliveRun([&]() -> asio::awaitable<void> {
            try {
                co_await provider->invoke(params, nullptr);
            } catch (const std::exception&) {
                caught = true;
            }
        }),
        asio::detached
    );
    ctx.run();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start
    )
                       .count();

    XX_TEST_EXPECT_TRUE(caught);
    XX_TEST_EXPECT_TRUE(elapsed < 5000);
}

void test_anthropic_read_timeout_streaming() {
    auto srv           = std::make_unique<AnthropicStallServer>();
    srv->mode          = AnthropicStallServer::Mode::PartialThenStall;
    srv->partialChunks = {
        "event: message_start\ndata: "
        "{\"type\":\"message_start\",\"message\":{\"id\":\"msg_t\",\"type\":"
        "\"message\",\"role\":\"assistant\",\"usage\":{\"input_tokens\":5}}}\n\n",
        "event: content_block_start\ndata: "
        "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{"
        "\"type\":\"text\",\"text\":\"\"}}\n\n",
        "event: content_block_delta\ndata: "
        "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":"
        "\"text_delta\",\"text\":\"Par\"}}\n\n",
    };
    srv->start();

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(srv->boundPort);
    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl, 5, 2));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Stream test"}
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    auto             start = std::chrono::steady_clock::now();
    asio::io_context ctx;
    asio::co_spawn(
        ctx,
        keepAliveRun([&]() -> asio::awaitable<void> {
            try {
                auto result = co_await provider->invoke(params, onChunk);
                XX_TEST_EXPECT_EQ(result.message.content, "Par");
            } catch (const std::exception&) {
            }
        }),
        asio::detached
    );
    ctx.run();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start
    )
                       .count();

    XX_TEST_EXPECT_EQ(accumulated, "Par");
    XX_TEST_EXPECT_TRUE(elapsed >= 1500);
    XX_TEST_EXPECT_TRUE(elapsed < 8000);

    srv->stop();
}

/// 已收到 message_stop 后连接层报错 (如 stream_truncated/连接被中断) 不应使请求失败,
/// 应忽略传输错误并返回已完整接收的结果
void test_anthropic_streaming_abort_after_message_stop_ignored() {
    auto srv           = std::make_unique<AnthropicStallServer>();
    srv->mode          = AnthropicStallServer::Mode::AbortAfterChunks;
    srv->partialChunks = {
        "event: message_start\ndata: "
        "{\"type\":\"message_start\",\"message\":{\"id\":\"msg_a\",\"type\":"
        "\"message\",\"role\":\"assistant\",\"usage\":{\"input_tokens\":4}}}\n\n",
        "event: content_block_start\ndata: "
        "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{"
        "\"type\":\"text\",\"text\":\"\"}}\n\n",
        "event: content_block_delta\ndata: "
        "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":"
        "\"text_delta\",\"text\":\"Full\"}}\n\n",
        "event: content_block_delta\ndata: "
        "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":"
        "\"text_delta\",\"text\":\" text\"}}\n\n",
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n",
        "event: message_delta\ndata: "
        "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
        "\"usage\":{\"output_tokens\":2}}\n\n",
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
        // 无 chunked 终止块, 服务端直接断开 → 客户端传输层报错, 但 message_stop 已收到
    };
    srv->start();

    std::string baseUrl = "http://127.0.0.1:" + std::to_string(srv->boundPort);
    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl, 5, 5));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Stream abort test"}
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    bool             threw = false;
    std::string      content;
    int              totalTokens = 0;
    asio::io_context ctx;
    asio::co_spawn(
        ctx,
        keepAliveRun([&]() -> asio::awaitable<void> {
            try {
                auto result = co_await provider->invoke(params, onChunk);
                content     = result.message.content;
                totalTokens = result.usage.total_tokens;
            } catch (const std::exception& e) {
                threw = true;
                TEST_FAIL << "abort-after-message_stop should be ignored, but threw: " << e.what()
                          << std::endl;
            }
        }),
        asio::detached
    );
    ctx.run();

    XX_TEST_EXPECT_FALSE(threw);
    XX_TEST_EXPECT_EQ(content, "Full text");
    XX_TEST_EXPECT_EQ(accumulated, "Full text");
    XX_TEST_EXPECT_EQ(totalTokens, 6);

    srv->stop();
}

void test_anthropic_send_timeout_calculation() {
    XX_TEST_EXPECT_EQ(utilxx::HttpClient::calcTimeoutBySize(0).count(), 30);
    XX_TEST_EXPECT_EQ(utilxx::HttpClient::calcTimeoutBySize(1024).count(), 30);
    XX_TEST_EXPECT_EQ(utilxx::HttpClient::calcTimeoutBySize(65536 * 30).count(), 30);
    XX_TEST_EXPECT_EQ(utilxx::HttpClient::calcTimeoutBySize(65536 * 31).count(), 31);
    XX_TEST_EXPECT_EQ(utilxx::HttpClient::calcTimeoutBySize(65536 * 500).count(), 500);
}

// ---------------------------------------------------------------------------
// 测试入口
// ---------------------------------------------------------------------------

/// 直接单测 SSE 解析: 多 data: 行拼接 / 冒号后无空格 / 末尾无 "\n\n" 的事件
void test_anthropic_sse_parsing_edge_cases() {
    using server::AnthropicProvider;

    // B2: "data:" / "event:" 冒号后无单个空格也必须解析
    {
        std::string buf
            = "event:content_block_delta\n"
              "data:{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_"
              "delta\",\"text\":\"Hi\"}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        std::map<int, std::string>        blockTypes;
        std::map<int, std::string>        thinkingTexts;
        std::map<int, std::string>        blockSignatures;
        AnthropicProvider::processSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            blockTypes,
            thinkingTexts,
            blockSignatures,
            nullptr
        );
        XX_TEST_EXPECT_EQ(content, "Hi");
    }

    // B1: 同一事件的多个 data: 行应按 SSE 规范以 "\n" 拼接后再解析
    {
        std::string                       buf = "event: content_block_delta\n"
                                                "data: {\"type\":\"content_block_delta\",\"index\":0,\n"
                                                "data: \"delta\":{\"type\":\"text_delta\",\"text\":\"AB\"}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        std::map<int, std::string>        blockTypes;
        std::map<int, std::string>        thinkingTexts;
        std::map<int, std::string>        blockSignatures;
        AnthropicProvider::processSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            blockTypes,
            thinkingTexts,
            blockSignatures,
            nullptr
        );
        // 修复前仅保留最后一个 data: 行 -> 非法 JSON -> content 为空
        XX_TEST_EXPECT_EQ(content, "AB");
    }

    // B3: 连接关闭时末尾未以 "\n\n" 结尾的事件, finalFlush=true 时应补解析
    {
        std::string buf
            = "event: content_block_delta\n"
              "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_"
              "delta\",\"text\":\"End\"}}"; // 无 trailing "\n\n"
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        std::map<int, std::string>        blockTypes;
        std::map<int, std::string>        thinkingTexts;
        std::map<int, std::string>        blockSignatures;
        // finalFlush=false: 事件不完整, 暂不解析
        AnthropicProvider::processSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            blockTypes,
            thinkingTexts,
            blockSignatures,
            nullptr,
            /*finalFlush=*/false
        );
        XX_TEST_EXPECT_EQ(content, "");
        // finalFlush=true: 解析末尾块
        AnthropicProvider::processSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            blockTypes,
            thinkingTexts,
            blockSignatures,
            nullptr,
            /*finalFlush=*/true
        );
        XX_TEST_EXPECT_EQ(content, "End");
    }
}

/// tool 消息映射为 user 后可能出现连续同 role, 必须合并以满足 Anthropic 的交替 role 要求
void test_convert_messages_merges_consecutive_roles() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "user", .content = "Q?"},
        {.role    = "assistant",
         .content = "",
         .tool_calls
         = {{.id = "c1", .name = "t1", .arguments = "{}"},
            {.id = "c2", .name = "t2", .arguments = "{}"}}},
        {.role = "tool", .content = "R1", .tool_call_id = "c1"},
        {.role = "tool", .content = "R2", .tool_call_id = "c2"},
        {.role = "user", .content = "Follow-up"},
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs);
    // user, assistant, user (合并: 2 个 tool_result + follow-up 文本)
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)3);
    XX_TEST_EXPECT_EQ(arr[2]["role"].get<std::string>(), "user");
    XX_TEST_EXPECT_TRUE(arr[2]["content"].is_array());
    XX_TEST_EXPECT_EQ(arr[2]["content"].size(), (size_t)3);
    XX_TEST_EXPECT_EQ(arr[2]["content"][0]["type"].get<std::string>(), "tool_result");
    XX_TEST_EXPECT_EQ(arr[2]["content"][0]["tool_use_id"].get<std::string>(), "c1");
    XX_TEST_EXPECT_EQ(arr[2]["content"][1]["type"].get<std::string>(), "tool_result");
    XX_TEST_EXPECT_EQ(arr[2]["content"][1]["tool_use_id"].get<std::string>(), "c2");
    XX_TEST_EXPECT_EQ(arr[2]["content"][2]["type"].get<std::string>(), "text");
    XX_TEST_EXPECT_EQ(arr[2]["content"][2]["text"].get<std::string>(), "Follow-up");
}

/// sendThinking 时应优先原样回传从响应中捕获的带 signature 的 thinking 块
void test_convert_messages_thinking_signature_roundtrip() {
    neograph::ChatMessage msg;
    msg.role              = "assistant";
    msg.content           = "Answer";
    msg.reasoning_content = "Thinking text";
    msg.extra[server::AnthropicProvider::kThinkingBlocksKey] = agentxx::util::parseNeographJson(R"([
        {"type":"thinking","thinking":"Thinking text","signature":"sig123"},
        {"type":"redacted_thinking","data":"redacted-data"}
    ])");
    std::vector<neograph::ChatMessage> msgs = {msg};
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs, true);
    XX_TEST_EXPECT_TRUE(arr[0]["content"].is_array());
    const auto& blocks = arr[0]["content"];
    XX_TEST_EXPECT_EQ(blocks.size(), (size_t)3);
    XX_TEST_EXPECT_EQ(blocks[0]["type"].get<std::string>(), "thinking");
    XX_TEST_EXPECT_EQ(blocks[0]["signature"].get<std::string>(), "sig123");
    XX_TEST_EXPECT_EQ(blocks[1]["type"].get<std::string>(), "redacted_thinking");
    XX_TEST_EXPECT_EQ(blocks[1]["data"].get<std::string>(), "redacted-data");
    XX_TEST_EXPECT_EQ(blocks[2]["type"].get<std::string>(), "text");
    XX_TEST_EXPECT_EQ(blocks[2]["text"].get<std::string>(), "Answer");
}

/// 多模态消息: 图片/音频/视频附件应转换为 image/audio/video 内容块
/// - data URL → base64 source (自动推导 media_type)
/// - HTTP URL → url 来源
void test_convert_messages_multimodal() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role       = "user",
         .content    = "看看这个视频",
         .image_urls = {"https://example.com/a.png"},
         .audio_urls = {"data:audio/wav;base64,UklGRg=="},
         .video_urls = {"data:video/mp4;base64,AAAA", "https://example.com/b.mp4"}},
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs);
    XX_TEST_EXPECT_TRUE(system.empty());
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(arr[0]["role"].get<std::string>(), "user");
    XX_TEST_EXPECT_TRUE(arr[0]["content"].is_array());

    const auto& blocks = arr[0]["content"];
    // 文本 + 图片 + 音频 + 视频 x2
    XX_TEST_EXPECT_EQ(blocks.size(), (size_t)5);

    // text
    XX_TEST_EXPECT_EQ(blocks[0]["type"].get<std::string>(), "text");
    XX_TEST_EXPECT_EQ(blocks[0]["text"].get<std::string>(), "看看这个视频");
    // image (HTTP URL → url 来源)
    XX_TEST_EXPECT_EQ(blocks[1]["type"].get<std::string>(), "image");
    XX_TEST_EXPECT_EQ(blocks[1]["source"]["type"].get<std::string>(), "url");
    XX_TEST_EXPECT_EQ(blocks[1]["source"]["url"].get<std::string>(), "https://example.com/a.png");
    // audio (data URL → base64 来源)
    XX_TEST_EXPECT_EQ(blocks[2]["type"].get<std::string>(), "audio");
    XX_TEST_EXPECT_EQ(blocks[2]["source"]["type"].get<std::string>(), "base64");
    XX_TEST_EXPECT_EQ(blocks[2]["source"]["media_type"].get<std::string>(), "audio/wav");
    XX_TEST_EXPECT_EQ(blocks[2]["source"]["data"].get<std::string>(), "UklGRg==");
    // video (data URL → base64 来源)
    XX_TEST_EXPECT_EQ(blocks[3]["type"].get<std::string>(), "video");
    XX_TEST_EXPECT_EQ(blocks[3]["source"]["type"].get<std::string>(), "base64");
    XX_TEST_EXPECT_EQ(blocks[3]["source"]["media_type"].get<std::string>(), "video/mp4");
    XX_TEST_EXPECT_EQ(blocks[3]["source"]["data"].get<std::string>(), "AAAA");
    // video (HTTP URL → url 来源)
    XX_TEST_EXPECT_EQ(blocks[4]["type"].get<std::string>(), "video");
    XX_TEST_EXPECT_EQ(blocks[4]["source"]["type"].get<std::string>(), "url");
    XX_TEST_EXPECT_EQ(blocks[4]["source"]["url"].get<std::string>(), "https://example.com/b.mp4");
}

/// 多模态消息: 无文本时不应产生 text 块
void test_convert_messages_multimodal_no_text() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "user", .audio_urls = {"data:audio/mpeg;base64,SUQzBAAAAA=="}},
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs);
    const auto& blocks = arr[0]["content"];
    XX_TEST_EXPECT_EQ(blocks.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(blocks[0]["type"].get<std::string>(), "audio");
    XX_TEST_EXPECT_EQ(blocks[0]["source"]["media_type"].get<std::string>(), "audio/mpeg");
}

/// 多模态消息合并: 相邻同 role 多模态消息的 content 块应正确拼接
void test_convert_messages_multimodal_merge() {
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "user", .content = "图1", .image_urls = {"https://example.com/1.png"}},
        {.role = "user", .content = "图2", .image_urls = {"https://example.com/2.png"}},
    };
    auto [system, arr] = server::AnthropicProvider::convertMessages(msgs);
    // 相邻同 role 合并为一条
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);
    const auto& blocks = arr[0]["content"];
    XX_TEST_EXPECT_TRUE(blocks.is_array());
    XX_TEST_EXPECT_EQ(blocks.size(), (size_t)4);
    XX_TEST_EXPECT_EQ(blocks[0]["type"].get<std::string>(), "text");
    XX_TEST_EXPECT_EQ(blocks[0]["text"].get<std::string>(), "图1");
    XX_TEST_EXPECT_EQ(blocks[1]["type"].get<std::string>(), "image");
    XX_TEST_EXPECT_EQ(blocks[1]["source"]["url"].get<std::string>(), "https://example.com/1.png");
    XX_TEST_EXPECT_EQ(blocks[2]["type"].get<std::string>(), "text");
    XX_TEST_EXPECT_EQ(blocks[2]["text"].get<std::string>(), "图2");
    XX_TEST_EXPECT_EQ(blocks[3]["type"].get<std::string>(), "image");
    XX_TEST_EXPECT_EQ(blocks[3]["source"]["url"].get<std::string>(), "https://example.com/2.png");
}

/// 非流式响应解析: 带 signature 的 thinking 块与 redacted_thinking 块应存入 extra 以便回传
void test_parse_response_thinking_signature() {
    auto resp       = utilxx_base::Json::parse(R"({
        "content": [
            {"type":"thinking","thinking":"Hmm...","signature":"sig-abc"},
            {"type":"redacted_thinking","data":"EQo=="},
            {"type":"text","text":"Ok"}
        ],
        "usage": {"input_tokens": 1, "output_tokens": 1}
    })");
    auto completion = server::AnthropicProvider::parseResponse(resp);
    XX_TEST_EXPECT_EQ(completion.message.reasoning_content, "Hmm...");
    XX_TEST_EXPECT_EQ(completion.message.content, "Ok");
    XX_TEST_EXPECT_TRUE(
        completion.message.extra.contains(server::AnthropicProvider::kThinkingBlocksKey)
    );
    const auto& blocks = completion.message.extra[server::AnthropicProvider::kThinkingBlocksKey];
    XX_TEST_EXPECT_EQ(blocks.size(), (size_t)2);
    XX_TEST_EXPECT_EQ(blocks[0]["type"].get<std::string>(), "thinking");
    XX_TEST_EXPECT_EQ(blocks[0]["signature"].get<std::string>(), "sig-abc");
    XX_TEST_EXPECT_EQ(blocks[1]["type"].get<std::string>(), "redacted_thinking");
    XX_TEST_EXPECT_EQ(blocks[1]["data"].get<std::string>(), "EQo==");
}

/// 流式 SSE: signature_delta 累积, content_block_stop 时拼接带 signature 的 thinking 块
void test_anthropic_sse_signature_capture() {
    using server::AnthropicProvider;
    std::string buf
        = "event: content_block_start\n"
          "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"thinking\","
          "\"thinking\":\"\"}}\n\n"
          "event: content_block_delta\n"
          "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\","
          "\"thinking\":\"Let me\"}}\n\n"
          "event: content_block_delta\n"
          "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\","
          "\"thinking\":\" think\"}}\n\n"
          "event: content_block_delta\n"
          "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"signature_delta\","
          "\"signature\":\"sig-xyz\"}}\n\n"
          "event: content_block_stop\n"
          "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n";
    neograph::ChatCompletion          completion;
    std::string                       content, thinking;
    std::map<int, neograph::ToolCall> tcMap;
    std::map<int, std::string>        blockTypes;
    std::map<int, std::string>        thinkingTexts;
    std::map<int, std::string>        blockSignatures;
    AnthropicProvider::processSseBuffer(
        buf,
        completion,
        content,
        thinking,
        tcMap,
        blockTypes,
        thinkingTexts,
        blockSignatures,
        nullptr
    );
    XX_TEST_EXPECT_EQ(thinking, "Let me think");
    XX_TEST_EXPECT_TRUE(completion.message.extra.contains(AnthropicProvider::kThinkingBlocksKey));
    const auto& blocks = completion.message.extra[AnthropicProvider::kThinkingBlocksKey];
    XX_TEST_EXPECT_EQ(blocks.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(blocks[0]["type"].get<std::string>(), "thinking");
    XX_TEST_EXPECT_EQ(blocks[0]["thinking"].get<std::string>(), "Let me think");
    XX_TEST_EXPECT_EQ(blocks[0]["signature"].get<std::string>(), "sig-xyz");
}

/// 事件分隔符为 "\r\n\r\n" (部分代理使用 CRLF 行结尾) 时也必须正确切分
void test_anthropic_sse_crlf_separator() {
    using server::AnthropicProvider;
    std::string buf
        = "event: content_block_delta\r\n"
          "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\","
          "\"text\":\"CRLF\"}}\r\n\r\n"
          "event: content_block_delta\r\n"
          "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\","
          "\"text\":\" ok\"}}\r\n\r\n";
    neograph::ChatCompletion          completion;
    std::string                       content, thinking;
    std::map<int, neograph::ToolCall> tcMap;
    std::map<int, std::string>        blockTypes;
    std::map<int, std::string>        thinkingTexts;
    std::map<int, std::string>        blockSignatures;
    AnthropicProvider::processSseBuffer(
        buf,
        completion,
        content,
        thinking,
        tcMap,
        blockTypes,
        thinkingTexts,
        blockSignatures,
        nullptr
    );
    XX_TEST_EXPECT_EQ(content, "CRLF ok");
    XX_TEST_EXPECT_TRUE(buf.empty());
}

/// processSseBuffer 返回值: 仅当处理到 "message_stop" 事件时为 true (流截断检测依据)
void test_anthropic_sse_message_stop_flag() {
    using server::AnthropicProvider;

    auto run = [](const std::string& input, bool finalFlush = false) {
        std::string                       buf = input;
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        std::map<int, std::string>        blockTypes, thinkingTexts, blockSignatures;
        return AnthropicProvider::processSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            blockTypes,
            thinkingTexts,
            blockSignatures,
            nullptr,
            finalFlush
        );
    };

    // 普通事件 → false
    XX_TEST_EXPECT_FALSE(run(
        "event: content_block_delta\n"
        "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\","
        "\"text\":\"Hi\"}}\n\n"
    ));

    // 含 message_stop → true
    XX_TEST_EXPECT_TRUE(
        run("event: message_delta\n"
            "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
            "\"usage\":{\"output_tokens\":1}}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n")
    );

    // message_stop 无结尾分隔符, finalFlush 时也应识别
    XX_TEST_EXPECT_TRUE(run("event: message_stop\ndata: {\"type\":\"message_stop\"}", true));
}

/// `ping` 保活事件不计作"有效输出": 只有正文/思考/工具参数分片才算进展
///
/// Anthropic 在思考与排队期间会持续发 `event: ping`, 块间超时因此永远不到期
/// (见 protocol/provider_common.h 的 StreamOutputWatchdog)。
void test_anthropic_ping_is_not_output() {
    using server::AnthropicProvider;
    namespace proto = agentxx::protocol;

    proto::StreamProgress             progress;
    neograph::ChatCompletion          completion;
    std::string                       content, thinking;
    std::map<int, neograph::ToolCall> tcMap;
    std::map<int, std::string>        blockTypes, thinkingTexts, blockSignatures;
    progress.lastOutputAt = std::chrono::steady_clock::now() - std::chrono::seconds{120};
    const auto before     = progress.idleSinceOutput();

    std::string buf
        = "event: ping\ndata: {\"type\":\"ping\"}\n\n"
          "event: ping\ndata: {\"type\":\"ping\"}\n\n";
    AnthropicProvider::processSseBuffer(
        buf,
        completion,
        content,
        thinking,
        tcMap,
        blockTypes,
        thinkingTexts,
        blockSignatures,
        nullptr,
        /*finalFlush=*/true,
        &progress
    );
    XX_TEST_EXPECT_EQ(progress.events, size_t{2});
    XX_TEST_EXPECT_TRUE(progress.idleSinceOutput() >= before);

    // 正文增量: 有效输出复位
    std::string delta
        = "event: content_block_delta\n"
          "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\","
          "\"text\":\"hi\"}}\n\n";
    AnthropicProvider::processSseBuffer(
        delta,
        completion,
        content,
        thinking,
        tcMap,
        blockTypes,
        thinkingTexts,
        blockSignatures,
        nullptr,
        /*finalFlush=*/true,
        &progress
    );
    XX_TEST_EXPECT_EQ(content, std::string{"hi"});
    XX_TEST_EXPECT_TRUE(progress.idleSinceOutput() < std::chrono::seconds{5});
}

/// 已收到 message_delta.stop_reason 但缺少 message_stop 就结束:
/// 按"已完整"收尾, 不能把已生成完的正文/工具调用丢掉
asio::awaitable<void>
    test_streaming_stop_reason_without_message_stop_accepted(
        MockAnthropicServer& mock,
        uint16_t             port
    ) {
    const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode                 = AnthropicMockMode::Streaming;
    mock.sseChunks            = {
        MockAnthropicServer::sseEvent(
            "message_start",
            R"({"type":"message_start","message":{"id":"msg_sr","type":"message","role":"assistant","usage":{"input_tokens":3}}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"
        ),
        MockAnthropicServer::sseEvent(
            "content_block_delta",
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Partial"}})"
        ),
        // 结束原因到了, 但故意不发 message_stop (模拟网关不发结束标记)
        MockAnthropicServer::sseEvent(
            "message_delta",
            R"({"type":"message_delta","delta":{"stop_reason":"end_turn","stop_sequence":null},"usage":{"output_tokens":7}})"
        ),
    };

    auto provider = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "claude-sonnet-4-20250514";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "stop_reason only"}
    };

    try {
        auto result = co_await provider->invoke(params, [](const std::string&) {});
        XX_TEST_EXPECT_EQ(result.message.content, std::string{"Partial"});
        XX_TEST_EXPECT_EQ(result.usage.completion_tokens, 7);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "stop_reason without message_stop must be accepted: " << e.what()
                  << std::endl;
    }
}

/// 非流式请求取消 (G-13): 取消令牌发出后请求立即结束, 不等慢响应或超时
asio::awaitable<void> test_anthropic_non_streaming_cancel(MockAnthropicServer& mock, uint16_t port) {
    const std::string baseUrl = fmt::format("http://127.0.0.1:{}", port);
    auto              executor = co_await asio::this_coro::executor;

    mock.mode          = AnthropicMockMode::Normal;
    mock.responseDelay = std::chrono::milliseconds(2000);
    auto provider      = server::AnthropicProvider::create(makeAntCfg("sk-ant-test", baseUrl));

    auto                       token = std::make_shared<neograph::graph::CancelToken>();
    neograph::CompletionParams params;
    params.model        = "claude-sonnet-4-20250514";
    params.messages     = {neograph::ChatMessage{.role = "user", .content = "slow"}};
    params.cancel_token = token;

    asio::steady_timer cancelTimer(executor, std::chrono::milliseconds(100));
    auto               cancelLater = [&cancelTimer, token]() -> asio::awaitable<void> {
        co_await cancelTimer.async_wait(asio::use_awaitable);
        token->cancel();
    };
    asio::co_spawn(executor, cancelLater(), asio::detached);

    const auto start    = std::chrono::steady_clock::now();
    bool       canceled = false;
    try {
        co_await provider->invoke(params, nullptr);
    } catch (const neograph::graph::CancelledException&) {
        canceled = true;
    } catch (const utilxx::CanceledException&) {
        canceled = true;
    } catch (const std::exception& e) {
        ++XX_TEST_FAILED;
        TEST_FAIL << "unexpected exception type: " << e.what() << std::endl;
    }
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start
    )
                               .count();
    XX_TEST_EXPECT_TRUE(canceled);
    XX_TEST_EXPECT_TRUE(elapsedMs < 1500); // 2 秒慢响应: 取消后应立即返回
    mock.responseDelay = std::chrono::milliseconds(0);
    co_return;
}

asio::awaitable<TestResult> run_anthropic_provider_tests() {
    g_anthropic_passed = 0;
    g_anthropic_failed = 0;

    // 单元测试
    test_anthropic_factory_and_name();
    test_anthropic_config_defaults();
    test_convert_messages_basic();
    test_convert_messages_system_extraction();
    test_convert_messages_multiple_system();
    test_convert_messages_tool_result();
    test_convert_messages_assistant_with_text_and_tool();
    test_convert_messages_thinking_enabled();
    test_convert_messages_thinking_disabled();
    test_convert_messages_thinking_default_disabled();
    test_convert_messages_thinking_with_tool_calls();
    test_convert_messages_thinking_disabled_with_tool_calls();
    test_convert_messages_thinking_only_reasoning_no_content();
    test_convert_messages_thinking_user_no_effect();
    test_convert_tools();
    test_parse_response_text();
    test_parse_response_tool_use();
    test_parse_response_thinking();
    test_parse_response_mixed();
    test_parse_response_usage();
    test_anthropic_sse_parsing_edge_cases();
    test_convert_messages_merges_consecutive_roles();
    test_convert_messages_thinking_signature_roundtrip();
    test_convert_messages_multimodal();
    test_convert_messages_multimodal_no_text();
    test_convert_messages_multimodal_merge();
    test_parse_response_thinking_signature();
    test_anthropic_sse_signature_capture();
    test_anthropic_sse_crlf_separator();
    test_anthropic_sse_message_stop_flag();
    test_anthropic_ping_is_not_output();

    // 集成测试
    uint16_t port = 0;
    auto     mock = startAnthropicMockServer(port);
    if (!mock || port == 0) {
        TEST_FAIL << "Failed to start Anthropic mock server" << std::endl;
        g_anthropic_failed++;
        co_return TestResult{g_anthropic_passed, g_anthropic_failed};
    }

    std::cout << "Mock Anthropic server on port " << port << std::endl;

    co_await test_non_streaming_completion(*mock, port);
    co_await test_anthropic_non_streaming_cancel(*mock, port);
    co_await test_non_streaming_tool_call(*mock, port);
    co_await test_non_streaming_thinking(*mock, port);
    co_await test_cache_control_breakpoints(*mock, port);
    co_await test_usage_cache_tokens(*mock, port);
    co_await test_streaming_usage_cache_tokens(*mock, port);
    co_await test_rate_limit_error(*mock, port);
    co_await test_server_error(*mock, port);
    co_await test_request_headers(*mock, port);
    co_await test_session_id_headers_sent(*mock, port);
    co_await test_request_body_format(*mock, port);
    co_await test_streaming_completion(*mock, port);
    co_await test_streaming_thinking(*mock, port);
    co_await test_streaming_tool_call(*mock, port);
    co_await test_streaming_mixed_thinking_and_content(*mock, port);
    co_await test_streaming_usage(*mock, port);
    co_await test_streaming_malformed_event_skipped(*mock, port);
    co_await test_streaming_missing_message_stop_throws(*mock, port);
    co_await test_streaming_stop_reason_without_message_stop_accepted(*mock, port);
    co_await test_sendthinking_in_request_body(*mock, port);
    co_await test_thinking_callback_separation(*mock, port);

    // 真实流式的增量校验
    test_anthropic_true_streaming_incremental();

    // 超时测试
    test_anthropic_send_timeout_calculation();
    test_anthropic_connect_timeout();
    test_anthropic_read_timeout_streaming();
    test_anthropic_streaming_abort_after_message_stop_ignored();

    mock->server->stop();
    mock->thread.join();

    co_return TestResult{g_anthropic_passed, g_anthropic_failed};
}

} // namespace test
} // namespace agentxx
