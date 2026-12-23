#include "agentxx-test/core/test_openai_provider.h"
#include "agentxx-test/fixtures/coro_util.h"
#include "agentxx/agent/model_registry.h"
#include "agentxx/protocol/openai_provider.h"
#include "agentxx/protocol/provider_common.h"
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
#include <atomic>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <memory>
#include <set>
#include <thread>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_openai_passed = 0;
int g_openai_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_openai_passed
#define XX_TEST_FAILED g_openai_failed

namespace agentxx {
namespace test {

// 原 agentxx::util 已拆分: 基础件在 utilxx_base, 重依赖工具在 utilxx
using namespace utilxx_base;
using namespace utilxx;
namespace server = agentxx::protocol;

namespace {
agentxx::agent::ModelConfig makeOaiCfg(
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

/// Codex (Responses API) 配置
agentxx::agent::ModelConfig makeCodexCfg(const std::string& baseUrl) {
    auto mc      = makeOaiCfg("sk-codex", baseUrl);
    mc.name      = "codex-test";
    mc.type      = "openai-responses";
    mc.modelName = "gpt-5-codex";
    return mc;
}
} // namespace

// ---------------------------------------------------------------------------
// 单元测试
// ---------------------------------------------------------------------------

void test_factory_and_name() {
    {
        agentxx::agent::ModelConfig mc;
        mc.name   = "test";
        mc.apiKey = "sk-test-key";
        auto p    = server::OpenAIProvider::create(mc);
        XX_TEST_EXPECT_TRUE(p != nullptr);
        XX_TEST_EXPECT_EQ(p->get_name(), "openai");
    }

    {
        agentxx::agent::ModelConfig mc = makeOaiCfg("sk-test", "http://localhost:8080");
        mc.modelName                   = "my-model";
        auto p                         = server::OpenAIProvider::create(mc);
        XX_TEST_EXPECT_TRUE(p != nullptr);
        XX_TEST_EXPECT_EQ(p->get_name(), "openai");
    }

    {
        agentxx::agent::ModelConfig mc;
        mc.name   = "test";
        mc.apiKey = "sk-shared";
        auto p    = server::OpenAIProvider::create_shared(mc);
        XX_TEST_EXPECT_TRUE(p != nullptr);
        XX_TEST_EXPECT_EQ(p->get_name(), "openai");
    }
}

/// tool_calls 缺失 id 时用时间戳+随机数写回, 保证非空且不与 LLM 已返回的 id 重复
/// (旧逻辑按下标补齐 call_N, LLM 返回的 id 恰好为 call_N 形式时会生成重复 id)
void test_fill_missing_tool_call_ids_unique() {
    // 场景 1: 已有 id "call_1", 下标 1 缺失 -> 补齐的 id 不能与已有 id 重复
    {
        neograph::ChatCompletion completion;
        completion.message.role = "assistant";
        completion.message.tool_calls.push_back(neograph::ToolCall{
            .id        = "call_1",
            .name      = "get_weather",
            .arguments = "{}",
        });
        completion.message.tool_calls.push_back(neograph::ToolCall{
            .id        = "",
            .name      = "get_time",
            .arguments = "{}",
        });
        server::OpenAIProvider::fillMissingToolCallIds(completion);

        XX_TEST_EXPECT_EQ(completion.message.tool_calls.size(), (size_t)2);
        XX_TEST_EXPECT_EQ(completion.message.tool_calls[0].id, "call_1");
        XX_TEST_EXPECT_TRUE(!completion.message.tool_calls[1].id.empty());
        // 与已有 id 不同
        XX_TEST_EXPECT_TRUE(
            completion.message.tool_calls[1].id != completion.message.tool_calls[0].id
        );
        // 格式为 call_<时间戳>_<随机数>
        XX_TEST_EXPECT_TRUE(completion.message.tool_calls[1].id.rfind("call_", 0) == 0);
        XX_TEST_EXPECT_TRUE(completion.message.tool_calls[1].id.find('_', 5) != std::string::npos);
    }

    // 场景 2: 已有 id 为 call_N / call_N_1 形式, 补齐的 id 依然不冲突
    {
        neograph::ChatCompletion completion;
        completion.message.role = "assistant";
        completion.message.tool_calls.push_back(neograph::ToolCall{
            .id        = "call_2",
            .name      = "get_weather",
            .arguments = "{}",
        });
        completion.message.tool_calls.push_back(neograph::ToolCall{
            .id        = "call_2_1",
            .name      = "get_time",
            .arguments = "{}",
        });
        completion.message.tool_calls.push_back(neograph::ToolCall{
            .id        = "",
            .name      = "get_date",
            .arguments = "{}",
        });
        server::OpenAIProvider::fillMissingToolCallIds(completion);

        XX_TEST_EXPECT_TRUE(!completion.message.tool_calls[2].id.empty());
        XX_TEST_EXPECT_TRUE(completion.message.tool_calls[2].id != "call_2");
        XX_TEST_EXPECT_TRUE(completion.message.tool_calls[2].id != "call_2_1");
    }

    // 场景 3: 多个缺失 id 时整体唯一
    {
        neograph::ChatCompletion completion;
        completion.message.role = "assistant";
        completion.message.tool_calls.push_back(neograph::ToolCall{
            .id        = "call_0",
            .name      = "get_weather",
            .arguments = "{}",
        });
        for (size_t i = 1; i <= 3; ++i) {
            completion.message.tool_calls.push_back(neograph::ToolCall{
                .id        = "",
                .name      = "get_time",
                .arguments = "{}",
            });
        }
        server::OpenAIProvider::fillMissingToolCallIds(completion);

        std::set<std::string> ids;
        for (const auto& tc : completion.message.tool_calls) {
            XX_TEST_EXPECT_TRUE(!tc.id.empty());
            ids.insert(tc.id);
        }
        XX_TEST_EXPECT_EQ(ids.size(), completion.message.tool_calls.size());
    }
}

void test_config_defaults() {
    agentxx::agent::ModelConfig mc;
    mc.name        = "test";
    mc.apiKey      = "sk-defaults-test";
    mc.extraConfig = utilxx_base::Json::parse(R"({"top_p":0.9,"frequency_penalty":0.2,"seed":42})");
    auto p         = server::OpenAIProvider::create(mc);
    XX_TEST_EXPECT_TRUE(p != nullptr);
}

void test_extra_body_with_custom_params() {
    auto extra                 = utilxx_base::Json::object();
    extra["top_p"]             = 0.95;
    extra["frequency_penalty"] = 0.5;
    extra["presence_penalty"]  = 0.3;
    extra["seed"]              = 42;
    extra["response_format"]   = {
        {"type", "json_object"}
    };
    extra["stop"] = utilxx_base::Json::parse(R"(["\n\n","STOP"])");

    agentxx::agent::ModelConfig mc;
    mc.name        = "test";
    mc.apiKey      = "sk-extra";
    mc.extraConfig = std::move(extra);
    auto p         = server::OpenAIProvider::create(mc);
    XX_TEST_EXPECT_TRUE(p != nullptr);
    XX_TEST_EXPECT_EQ(p->get_name(), "openai");
}

// ---------------------------------------------------------------------------
// 单元测试 —— ModelProviderRegistry::createProvider
// ---------------------------------------------------------------------------

void test_create_provider_openai() {
    agentxx::agent::ModelConfig mc;
    mc.name    = "test";
    mc.apiKey  = "sk-test";
    mc.baseUrl = "http://localhost:8080";
    mc.type    = "openai";
    auto p     = agentxx::agent::ModelProviderRegistry::createProvider(mc);
    XX_TEST_EXPECT_TRUE(p != nullptr);
    XX_TEST_EXPECT_EQ(p->get_name(), "openai");
}

void test_create_provider_anthropic() {
    agentxx::agent::ModelConfig mc;
    mc.name    = "test";
    mc.apiKey  = "sk-ant-test";
    mc.baseUrl = "http://localhost:8080";
    mc.type    = "anthropic";
    auto p     = agentxx::agent::ModelProviderRegistry::createProvider(mc);
    XX_TEST_EXPECT_TRUE(p != nullptr);
    XX_TEST_EXPECT_EQ(p->get_name(), "anthropic");
}

void test_create_provider_default_type() {
    agentxx::agent::ModelConfig mc;
    mc.name    = "test";
    mc.apiKey  = "sk-test";
    mc.baseUrl = "http://localhost:8080";
    // type 默认是 "openai"
    auto p = agentxx::agent::ModelProviderRegistry::createProvider(mc);
    XX_TEST_EXPECT_TRUE(p != nullptr);
    XX_TEST_EXPECT_EQ(p->get_name(), "openai");
}

// ---------------------------------------------------------------------------
// Mock 服务器 —— 单个 /chat/completions 处理函数, 按模式分派
// ---------------------------------------------------------------------------

/// 控制 mock 下一条请求返回什么。
enum class MockMode {
    Normal,
    ToolCall,
    RateLimit,
    ServerError,
    Streaming,
    StreamingToolCall,
    // OpenAI Responses API (/responses) 相关响应
    ResponsesNormal,
    ResponsesToolCall,
    ResponsesStreaming,
    ResponsesStreamingToolCall,
    // 原始响应: 使用 rawStatus + rawBody (测试畸形/非标准响应容错)
    Raw,
};

class MockOpenAIServer {
public:

    std::unique_ptr<HttpServer> server;
    std::thread                 thread;
    MockMode                    mode = MockMode::Normal;
    std::string                 lastRequestBody;
    std::string                 lastAuthHeader;
    std::string                 lastCustomHeader;
    std::string                 lastSessionIdHeader;
    std::string                 lastOpencodeSessionHeader;

    // 流式模式下要发的 SSE 分片
    std::vector<std::string> sseChunks;

    // 可选覆盖: 非空时用于下一次非流式响应
    std::optional<utilxx_base::Json> customResponse;

    // 响应前等待时长 (0 = 不等待), 用于取消/超时类测试
    std::chrono::milliseconds responseDelay{0};

    // MockMode::Raw 使用的原始状态码与 body
    int         rawStatus = 200;
    std::string rawBody;
    std::string rawContentType = "application/json";

    static std::string sseData(std::string_view json) {
        return "data: " + std::string(json) + "\n\n";
    }

    static std::string sseEvent(std::string_view event, std::string_view json) {
        return "event: " + std::string(event) + "\ndata: " + std::string(json) + "\n\n";
    }

    static std::string sseDone() {
        return "data: [DONE]\n\n";
    }

    utilxx_base::Json
        makeCompletionResponse(std::string_view content, int prompt = 10, int completion = 5)
            const {
        utilxx_base::Json resp;
        resp["id"]                  = "chatcmpl-mock";
        resp["object"]              = "chat.completion";
        resp["created"]             = 1700000000;
        resp["model"]               = "mock-model";
        resp["choices"]             = utilxx_base::Json::array({utilxx_base::Json::object()});
        resp["choices"][0]["index"] = 0;
        resp["choices"][0]["message"]["role"]    = "assistant";
        resp["choices"][0]["message"]["content"] = std::string(content);
        resp["choices"][0]["finish_reason"]      = "stop";
        resp["usage"]["prompt_tokens"]           = prompt;
        resp["usage"]["completion_tokens"]       = completion;
        resp["usage"]["total_tokens"]            = prompt + completion;
        return resp;
    }

    utilxx_base::Json makeCompletionResponse(
        std::string_view content,
        std::string_view reasoning,
        int              prompt     = 10,
        int              completion = 5
    ) const {
        auto resp = makeCompletionResponse(content, prompt, completion);
        resp["choices"][0]["message"]["reasoning_content"] = std::string(reasoning);
        return resp;
    }

    utilxx_base::Json makeToolCallResponse() const {
        auto tcFunc         = utilxx_base::Json::object();
        tcFunc["name"]      = "get_weather";
        tcFunc["arguments"] = R"({"location":"Tokyo"})";
        auto tc             = utilxx_base::Json::object();
        tc["id"]            = "call_abc123";
        tc["type"]          = "function";
        tc["function"]      = tcFunc;
        auto tcArr          = utilxx_base::Json::array();
        tcArr.push_back(tc);
        auto msg                = utilxx_base::Json::object();
        msg["role"]             = "assistant";
        msg["content"]          = utilxx_base::Json(nullptr);
        msg["tool_calls"]       = tcArr;
        auto choice             = utilxx_base::Json::object();
        choice["index"]         = 0;
        choice["finish_reason"] = "tool_calls";
        choice["message"]       = msg;
        auto choices            = utilxx_base::Json::array();
        choices.push_back(choice);
        utilxx_base::Json resp;
        resp["id"]      = "chatcmpl-tool";
        resp["object"]  = "chat.completion";
        resp["created"] = 1700000001;
        resp["model"]   = "mock-model";
        resp["choices"] = choices;
        return resp;
    }

    // ------------------------------------------------------------------
    // OpenAI Responses API (/responses) 应答构造
    // ------------------------------------------------------------------

    utilxx_base::Json
        makeResponsesResponse(std::string_view content, int prompt = 10, int completion = 5) const {
        auto textPart           = utilxx_base::Json::object();
        textPart["type"]        = "output_text";
        textPart["text"]        = std::string(content);
        textPart["annotations"] = utilxx_base::Json::array();
        auto contentArr         = utilxx_base::Json::array();
        contentArr.push_back(textPart);

        auto msgItem       = utilxx_base::Json::object();
        msgItem["type"]    = "message";
        msgItem["role"]    = "assistant";
        msgItem["content"] = contentArr;

        auto output = utilxx_base::Json::array();
        output.push_back(msgItem);

        utilxx_base::Json resp;
        resp["id"]     = "resp_mock";
        resp["object"] = "response";
        resp["status"] = "completed";
        resp["output"] = output;
        resp["usage"]  = {
            {"input_tokens",  prompt             },
            {"output_tokens", completion         },
            {"total_tokens",  prompt + completion}
        };
        return resp;
    }

    utilxx_base::Json makeResponsesToolCallResponse() const {
        auto fcItem         = utilxx_base::Json::object();
        fcItem["type"]      = "function_call";
        fcItem["id"]        = "fc_1";
        fcItem["call_id"]   = "call_abc123";
        fcItem["name"]      = "get_weather";
        fcItem["arguments"] = R"({"location":"Tokyo"})";
        fcItem["status"]    = "completed";

        auto output = utilxx_base::Json::array();
        output.push_back(fcItem);

        utilxx_base::Json resp;
        resp["id"]     = "resp_tool";
        resp["object"] = "response";
        resp["status"] = "completed";
        resp["output"] = output;
        resp["usage"]  = {
            {"input_tokens",  8 },
            {"output_tokens", 4 },
            {"total_tokens",  12}
        };
        return resp;
    }

    /// 默认的 Responses 流式 SSE 事件序列
    void setDefaultResponsesSseChunks() {
        sseChunks = {
            sseEvent(
                "response.created",
                R"({"type":"response.created","response":{"id":"resp_mock"}})"
            ),
            sseEvent(
                "response.output_text.delta",
                R"({"type":"response.output_text.delta","item_id":"msg_1","output_index":0,"delta":"Hello"})"
            ),
            sseEvent(
                "response.output_text.delta",
                R"({"type":"response.output_text.delta","item_id":"msg_1","output_index":0,"delta":" world"})"
            ),
            sseEvent(
                "response.reasoning_text.delta",
                R"({"type":"response.reasoning_text.delta","item_id":"rs_1","output_index":0,"delta":"deep thought"})"
            ),
            sseEvent(
                "response.completed",
                R"({"type":"response.completed","response":{"id":"resp_mock","status":"completed","usage":{"input_tokens":5,"output_tokens":3,"total_tokens":8}}})"
            ),
        };
    }

    /// 默认的 Responses 流式 tool_call SSE 事件序列
    void setDefaultResponsesToolCallSseChunks() {
        sseChunks = {
            sseEvent(
                "response.output_item.added",
                R"({"type":"response.output_item.added","output_index":0,"item":{"type":"function_call","id":"fc_1","call_id":"call_abc123","name":"get_weather","arguments":"","status":"in_progress"}})"
            ),
            sseEvent(
                "response.function_call_arguments.delta",
                R"({"type":"response.function_call_arguments.delta","item_id":"fc_1","output_index":0,"delta":"{\"location\":"})"
            ),
            sseEvent(
                "response.function_call_arguments.delta",
                R"({"type":"response.function_call_arguments.delta","item_id":"fc_1","output_index":0,"delta":"\"Tokyo\"}"})"
            ),
            sseEvent(
                "response.function_call_arguments.done",
                R"({"type":"response.function_call_arguments.done","item_id":"fc_1","output_index":0,"arguments":"{\"location\":\"Tokyo\"}"})"
            ),
            sseEvent(
                "response.completed",
                R"({"type":"response.completed","response":{"id":"resp_tool","status":"completed","usage":{"input_tokens":8,"output_tokens":4,"total_tokens":12}}})"
            ),
        };
    }
};

std::unique_ptr<MockOpenAIServer> startMockServer(uint16_t& outPort) {
    auto mock = std::make_unique<MockOpenAIServer>();

    mock->sseChunks.clear();
    mock->sseChunks.push_back(MockOpenAIServer::sseData(
        R"({"choices":[{"index":0,"delta":{"role":"assistant","content":""}}]})"
    ));
    mock->sseChunks.push_back(
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"Hello"}}]})")
    );
    mock->sseChunks.push_back(
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":" "}}]})")
    );
    mock->sseChunks.push_back(
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"world"}}]})")
    );
    mock->sseChunks.push_back(MockOpenAIServer::sseData(
        R"({"choices":[{"index":0,"delta":{}}],"usage":{"prompt_tokens":5,"completion_tokens":3,"total_tokens":8}})"
    ));
    mock->sseChunks.push_back(MockOpenAIServer::sseDone());

    mock->server = std::make_unique<HttpServer>(
        HttpServer::Config{.address = "127.0.0.1", .port = 0, .ioThreads = 1}
    );

    // /chat/completions 的单一处理函数, 按模式分派
    auto makeHandler = [mock = mock.get()]() {
        return std::make_shared<HttpServer::Handler>(
            [mock](HttpServer::Request& req, HttpServer::Response& resp, std::string_view)
                -> asio::awaitable<void> {
                mock->lastRequestBody           = req.body();
                mock->lastAuthHeader            = std::string(req["authorization"]);
                mock->lastCustomHeader          = std::string(req["x-custom-test"]);
                mock->lastSessionIdHeader       = std::string(req["x-session-id"]);
                mock->lastOpencodeSessionHeader = std::string(req["x-opencode-session"]);

                if (mock->responseDelay.count() > 0) {
                    auto               ex = co_await asio::this_coro::executor;
                    asio::steady_timer delayTimer(ex, mock->responseDelay);
                    co_await delayTimer.async_wait(asio::use_awaitable);
                }

                switch (mock->mode) {
                    case MockMode::RateLimit:
                        resp.result(boost::beast::http::status::too_many_requests);
                        resp.set(boost::beast::http::field::content_type, "application/json");
                        resp.set(boost::beast::http::field::retry_after, "5");
                        resp.body() = R"({"error":{"message":"Rate limit exceeded"}})";
                        resp.prepare_payload();
                        break;

                    case MockMode::ServerError:
                        resp.result(boost::beast::http::status::internal_server_error);
                        resp.set(boost::beast::http::field::content_type, "application/json");
                        resp.body() = R"({"error":{"message":"Internal server error"}})";
                        resp.prepare_payload();
                        break;

                    case MockMode::ToolCall:
                        resp.result(boost::beast::http::status::ok);
                        resp.set(boost::beast::http::field::content_type, "application/json");
                        resp.body() = mock->makeToolCallResponse().dump();
                        resp.prepare_payload();
                        break;

                    case MockMode::ResponsesNormal:
                        resp.result(boost::beast::http::status::ok);
                        resp.set(boost::beast::http::field::content_type, "application/json");
                        if (mock->customResponse.has_value()) {
                            resp.body() = mock->customResponse->dump();
                            mock->customResponse.reset();
                        } else {
                            resp.body()
                                = mock->makeResponsesResponse("Hello from responses!").dump();
                        }
                        resp.prepare_payload();
                        break;

                    case MockMode::ResponsesToolCall:
                        resp.result(boost::beast::http::status::ok);
                        resp.set(boost::beast::http::field::content_type, "application/json");
                        resp.body() = mock->makeResponsesToolCallResponse().dump();
                        resp.prepare_payload();
                        break;

                    case MockMode::Raw:
                        resp.result(static_cast<boost::beast::http::status>(mock->rawStatus));
                        resp.set(boost::beast::http::field::content_type, mock->rawContentType);
                        resp.body() = mock->rawBody;
                        resp.prepare_payload();
                        break;

                    case MockMode::Streaming:
                    case MockMode::StreamingToolCall:
                    case MockMode::ResponsesStreaming:
                    case MockMode::ResponsesStreamingToolCall: {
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

                    case MockMode::Normal:
                    default:
                        resp.result(boost::beast::http::status::ok);
                        resp.set(boost::beast::http::field::content_type, "application/json");
                        if (mock->customResponse.has_value()) {
                            resp.body() = mock->customResponse->dump();
                            mock->customResponse.reset();
                        } else {
                            resp.body() = mock->makeCompletionResponse("Hello from mock!").dump();
                        }
                        resp.prepare_payload();
                        break;
                }
                co_return;
            }
        );
    };

    // Chat Completions API 路由
    mock->server->router().add("/chat/completions", 2, makeHandler());
    // Responses API 路由 (Codex): 默认路径为 /responses 兼容网关形态 /v1/responses (见
    // kDefaultResponsesPath)
    mock->server->router().add("/responses", 2, makeHandler());
    // 自定义 api_path 测试路由
    mock->server->router().add("/v1/chat/completions", 2, makeHandler());

    // 启动服务器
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
// reasoning / thinking 内容解析的单元测试
// ---------------------------------------------------------------------------

void test_parse_response_message_with_reasoning() {
    // 模拟一条带 reasoning_content 的 OpenAI 非流式响应 choice
    auto choice = agentxx::util::parseNeographJson(
        R"({
        "index": 0,
        "message": {
          "role": "assistant",
          "content": "Final answer",
          "reasoning_content": "Step-by-step reasoning..."
        },
        "finish_reason": "stop"
      })"
    );

    auto msg = neograph::parse_response_message(choice);
    XX_TEST_EXPECT_EQ(msg.role, "assistant");
    XX_TEST_EXPECT_EQ(msg.content, "Final answer");
    XX_TEST_EXPECT_EQ(msg.reasoning_content, "Step-by-step reasoning...");
}

/// Vercel AI Gateway / 部分网关把推理内容放在 message.reasoning 字段
void test_parse_response_message_with_reasoning_field() {
    auto choice = agentxx::util::parseNeographJson(
        R"({
        "index": 0,
        "message": {
          "role": "assistant",
          "content": "The meaning of life...",
          "reasoning": "Let me think about this carefully..."
        },
        "finish_reason": "stop"
      })"
    );

    auto msg = neograph::parse_response_message(choice);
    XX_TEST_EXPECT_EQ(msg.role, "assistant");
    XX_TEST_EXPECT_EQ(msg.content, "The meaning of life...");
    XX_TEST_EXPECT_EQ(msg.reasoning_content, "Let me think about this carefully...");
}

/// message.reasoning 为 null 时不应抛异常, 保持空
void test_parse_response_message_null_reasoning_field() {
    auto choice = agentxx::util::parseNeographJson(
        R"({
        "index": 0,
        "message": {
          "role": "assistant",
          "content": "Answer",
          "reasoning": null
        },
        "finish_reason": "stop"
      })"
    );

    auto msg = neograph::parse_response_message(choice);
    XX_TEST_EXPECT_EQ(msg.content, "Answer");
    XX_TEST_EXPECT_EQ(msg.reasoning_content, "");
}

void test_parse_response_message_with_thinking_field() {
    // 部分服务商 (如 Anthropic 风格) 改用 "thinking" 字段
    auto choice = agentxx::util::parseNeographJson(
        R"({
        "index": 0,
        "message": {
          "role": "assistant",
          "content": "I think therefore I am",
          "thinking": " cogito ergo sum"
        },
        "finish_reason": "stop"
      })"
    );

    auto msg = neograph::parse_response_message(choice);
    XX_TEST_EXPECT_EQ(msg.role, "assistant");
    XX_TEST_EXPECT_EQ(msg.content, "I think therefore I am");
    XX_TEST_EXPECT_EQ(msg.reasoning_content, " cogito ergo sum");
}

void test_parse_response_message_without_reasoning() {
    auto choice = agentxx::util::parseNeographJson(
        R"({
        "index": 0,
        "message": {
          "role": "assistant",
          "content": "Just answer"
        },
        "finish_reason": "stop"
      })"
    );

    auto msg = neograph::parse_response_message(choice);
    XX_TEST_EXPECT_EQ(msg.reasoning_content, "");
    XX_TEST_EXPECT_EQ(msg.content, "Just answer");
}

void test_parse_response_message_null_reasoning() {
    // 部分服务商会返回 "reasoning_content": null
    auto choice = agentxx::util::parseNeographJson(
        R"({
        "index": 0,
        "message": {
          "role": "assistant",
          "content": "Answer",
          "reasoning_content": null
        },
        "finish_reason": "stop"
      })"
    );

    auto msg = neograph::parse_response_message(choice);
    XX_TEST_EXPECT_EQ(msg.reasoning_content, "");
    XX_TEST_EXPECT_EQ(msg.content, "Answer");
}

void test_parse_response_message_reasoning_preferred_over_thinking() {
    // 两者都有时, reasoning_content 优先
    auto choice = agentxx::util::parseNeographJson(
        R"({
        "index": 0,
        "message": {
          "role": "assistant",
          "content": "Both",
          "reasoning_content": "primary reasoning",
          "thinking": "secondary thinking"
        },
        "finish_reason": "stop"
      })"
    );

    auto msg = neograph::parse_response_message(choice);
    XX_TEST_EXPECT_EQ(msg.reasoning_content, "primary reasoning");
}

void test_messages_to_json_with_reasoning() {
    neograph::ChatMessage msg;
    msg.role              = "assistant";
    msg.content           = "Visible answer";
    msg.reasoning_content = "Hidden reasoning";

    auto arr = neograph::messages_to_json({msg});
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(arr[0]["role"], "assistant");
    XX_TEST_EXPECT_EQ(arr[0]["content"], "Visible answer");
    XX_TEST_EXPECT_TRUE(arr[0].contains("reasoning_content"));
    XX_TEST_EXPECT_EQ(arr[0]["reasoning_content"], "Hidden reasoning");
}

void test_messages_to_json_without_reasoning() {
    neograph::ChatMessage msg;
    msg.role    = "assistant";
    msg.content = "Just answer";

    auto arr = neograph::messages_to_json({msg});
    XX_TEST_EXPECT_FALSE(arr[0].contains("reasoning_content"));
}

void test_messages_to_json_reasoning_roundtrip() {
    // 序列化再解析回来应保留 reasoning
    neograph::ChatMessage original;
    original.role              = "assistant";
    original.content           = "Roundtrip test";
    original.reasoning_content = "Deep thinking here";

    auto arr     = neograph::messages_to_json({original});
    auto jsonStr = arr[0].dump();

    // 模拟 provider 会收到什么, 以及会怎么解析
    auto choice = agentxx::util::parseNeographJson(
        R"({"index":0,"message":)" + jsonStr + R"(,"finish_reason":"stop"})"
    );
    auto parsed = neograph::parse_response_message(choice);
    XX_TEST_EXPECT_EQ(parsed.content, original.content);
    XX_TEST_EXPECT_EQ(parsed.reasoning_content, original.reasoning_content);
}

// ---------------------------------------------------------------------------
// 多模态消息 (image / audio / video) 的单元测试
// ---------------------------------------------------------------------------

void test_parse_data_url() {
    // 标准 base64 data URL
    {
        auto r = neograph::parse_data_url("data:image/png;base64,aGVsbG8=");
        XX_TEST_EXPECT_HAS_VALUE(r);
        if (r) {
            XX_TEST_EXPECT_EQ(r->first, "image/png");
            XX_TEST_EXPECT_EQ(r->second, "aGVsbG8=");
        }
    }
    // 带参数 (name=...) 的 data URL
    {
        auto r = neograph::parse_data_url("data:audio/wav;name=a.wav;base64,UklGRg==");
        XX_TEST_EXPECT_HAS_VALUE(r);
        if (r) {
            XX_TEST_EXPECT_EQ(r->first, "audio/wav");
            XX_TEST_EXPECT_EQ(r->second, "UklGRg==");
        }
    }
    // 无 media type (RFC 2397 允许 data:;base64,xxx)
    {
        auto r = neograph::parse_data_url("data:;base64,AAAA");
        XX_TEST_EXPECT_HAS_VALUE(r);
        if (r) {
            XX_TEST_EXPECT_EQ(r->first, "");
            XX_TEST_EXPECT_EQ(r->second, "AAAA");
        }
    }
    // 非 data URL → nullopt
    XX_TEST_EXPECT_NULLOPT(neograph::parse_data_url("https://example.com/a.png"));
    XX_TEST_EXPECT_NULLOPT(neograph::parse_data_url("/local/path/a.png"));
    // 无逗号分隔 → nullopt
    XX_TEST_EXPECT_NULLOPT(neograph::parse_data_url("data:image/png;base64"));
    // 非 base64 编码 (percent-encoded) → nullopt
    XX_TEST_EXPECT_NULLOPT(neograph::parse_data_url("data:text/plain,hello"));
}

void test_media_format_from_mime() {
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/wav"), "wav");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/x-wav"), "wav");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/wave"), "wav");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/mpeg"), "mp3");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/mp3"), "mp3");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/mpga"), "mp3");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/ogg"), "ogg");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/aac"), "aac");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/flac"), "flac");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/webm"), "webm");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("video/mp4"), "mp4");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("video/mpeg"), "mpeg");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("video/quicktime"), "mov");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("video/x-msvideo"), "avi");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("video/x-matroska"), "mkv");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("video/mp2t"), "mpegts");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("video/vnd.apple.mpegurl"), "m3u8");
    // 带 codecs 参数
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/mpeg;codecs=mp3"), "mp3");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("video/mp4;codecs=avc1.42E01E"), "mp4");
    // 未知类型: 返回子类型小写
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("audio/amr"), "amr");
    XX_TEST_EXPECT_EQ(neograph::media_format_from_mime("APPLICATION/PDF"), "pdf");
}

void test_messages_to_json_multimodal() {
    neograph::ChatMessage msg;
    msg.role       = "user";
    msg.content    = "看图说话";
    msg.image_urls = {"https://example.com/a.png"};
    msg.audio_urls = {"data:audio/wav;base64,UklGRg==", "https://example.com/a.wav"};
    msg.video_urls = {"data:video/mp4;base64,AAAA", "https://example.com/a.mp4"};

    auto arr = neograph::messages_to_json({msg});
    XX_TEST_EXPECT_EQ(arr.size(), (size_t)1);
    XX_TEST_EXPECT_TRUE(arr[0]["content"].is_array());

    const auto& parts = arr[0]["content"];
    // 文本 + 图片 + 音频 x2 + 视频 x2
    XX_TEST_EXPECT_EQ(parts.size(), (size_t)6);

    // text
    XX_TEST_EXPECT_EQ(parts[0]["type"].get<std::string>(), "text");
    XX_TEST_EXPECT_EQ(parts[0]["text"].get<std::string>(), "看图说话");
    // image
    XX_TEST_EXPECT_EQ(parts[1]["type"].get<std::string>(), "image_url");
    XX_TEST_EXPECT_EQ(parts[1]["image_url"]["url"].get<std::string>(), "https://example.com/a.png");
    // audio (data URL → input_audio 的 data+format)
    XX_TEST_EXPECT_EQ(parts[2]["type"].get<std::string>(), "input_audio");
    XX_TEST_EXPECT_EQ(parts[2]["input_audio"]["data"].get<std::string>(), "UklGRg==");
    XX_TEST_EXPECT_EQ(parts[2]["input_audio"]["format"].get<std::string>(), "wav");
    // audio (HTTP URL → url 原样转发)
    XX_TEST_EXPECT_EQ(parts[3]["type"].get<std::string>(), "input_audio");
    XX_TEST_EXPECT_EQ(
        parts[3]["input_audio"]["url"].get<std::string>(),
        "https://example.com/a.wav"
    );
    // video ×2 (data URL 与 HTTP URL)
    XX_TEST_EXPECT_EQ(parts[4]["type"].get<std::string>(), "video_url");
    XX_TEST_EXPECT_EQ(
        parts[4]["video_url"]["url"].get<std::string>(),
        "data:video/mp4;base64,AAAA"
    );
    XX_TEST_EXPECT_EQ(parts[5]["type"].get<std::string>(), "video_url");
    XX_TEST_EXPECT_EQ(parts[5]["video_url"]["url"].get<std::string>(), "https://example.com/a.mp4");
}

/// 请求体里的 messages / tools 数组由 typed 上下文直接构造 (省掉
/// "typed -> neograph json -> utilxx Json" 的一次整段 DOM 拷贝),
/// 输出必须与旧路径 (neograph::messages_to_json/tools_to_json + fromNeographJson)
/// 逐字节一致 —— 否则请求体会变, 属于静默行为变化
void test_request_body_messages_json_matches_legacy_path() {
    std::vector<neograph::ChatMessage> msgs;

    // system / user (含转义字符 / 多字节) / assistant 纯文本
    {
        neograph::ChatMessage m;
        m.role    = "system";
        m.content = "you are \"agent\" \\ helper\nline2\ttab";
        msgs.push_back(m);
    }
    {
        neograph::ChatMessage m;
        m.role    = "user";
        m.content = "中文 + emoji 🙂 + 控制字符 \x01 结束";
        msgs.push_back(m);
    }
    {
        neograph::ChatMessage m;
        m.role    = "assistant";
        m.content = "好的";
        msgs.push_back(m);
    }
    // assistant + tool_calls (含空正文: content 必须写成 null)
    {
        neograph::ChatMessage m;
        m.role    = "assistant";
        m.content = "";
        m.tool_calls.push_back(neograph::ToolCall{"call_1", "read_file", R"({"path":"a b.json"})"});
        m.tool_calls.push_back(neograph::ToolCall{"", "glob", "{}"});
        msgs.push_back(m);
    }
    // tool 应答
    {
        neograph::ChatMessage m;
        m.role         = "tool";
        m.content      = "[Error] 未找到\n路径";
        m.tool_call_id = "call_1";
        m.tool_name    = "read_file";
        msgs.push_back(m);
    }
    // assistant + 明文思考 (sendThinking 关闭时应被丢弃)
    {
        neograph::ChatMessage m;
        m.role              = "assistant";
        m.content           = "答案";
        m.reasoning_content = "思考过程";
        msgs.push_back(m);
    }
    // assistant + reasoning_details (数组优先于 reasoning_content)
    {
        neograph::ChatMessage m;
        m.role              = "assistant";
        m.content           = "";
        m.reasoning_content = "不应出现";
        m.reasoning_details = neograph::json::parse(R"([{"type":"reasoning","id":"r1"}])");
        msgs.push_back(m);
    }
    // 多模态: 文本 + 图片 + 音频 (data URL / HTTP URL) + 视频
    {
        neograph::ChatMessage m;
        m.role       = "user";
        m.content    = "看图";
        m.image_urls = {"https://example.com/a.png"};
        m.audio_urls = {"data:audio/wav;base64,UklGRg==", "https://example.com/a.wav"};
        m.video_urls = {"data:video/mp4;base64,AAAA"};
        msgs.push_back(m);
    }
    // 纯附件 (无正文)
    {
        neograph::ChatMessage m;
        m.role       = "user";
        m.audio_urls = {"data:audio/mpeg;base64,SUQzBAAAAA=="};
        msgs.push_back(m);
    }

    for (bool sendThinking : {true, false}) {
        auto direct = agentxx::protocol::chatMessagesToOpenAIJson(msgs, sendThinking);

        // 旧路径: neograph 形态 -> utilxx Json; 关闭思考时逐条删除 reasoning_content
        auto legacy = agentxx::util::fromNeographJson(neograph::messages_to_json(msgs));
        if (!sendThinking) {
            for (auto& item : legacy) {
                item.erase("reasoning_content");
            }
        }
        XX_TEST_EXPECT_EQ(direct.dump(), legacy.dump());
    }

    // 空上下文
    XX_TEST_EXPECT_EQ(
        agentxx::protocol::chatMessagesToOpenAIJson({}, true).dump(),
        agentxx::util::fromNeographJson(neograph::messages_to_json({})).dump()
    );
}

/// tools 数组同样逐字节一致 (含无参数 schema 的工具回退为空对象)
void test_request_body_tools_json_matches_legacy_path() {
    std::vector<neograph::ChatTool> tools;
    {
        neograph::ChatTool t;
        t.name        = "read_file";
        t.description = "读取文件\n支持 offset/limit";
        t.parameters  = neograph::json::parse(
            R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})"
        );
        tools.push_back(t);
    }
    {
        neograph::ChatTool t;
        t.name        = "no_schema";
        t.description = "";
        // parameters 保持 null -> 必须回退为空对象 schema
        tools.push_back(t);
    }

    auto direct = agentxx::protocol::chatToolsToOpenAIJson(tools);
    auto legacy = agentxx::util::fromNeographJson(neograph::tools_to_json(tools));
    XX_TEST_EXPECT_EQ(direct.dump(), legacy.dump());
}

/// 请求体"文本路径"与"DOM 路径"必须产出逐字节相同的线上请求体
///
/// - 文本路径逐条追加 messages / tools, 不先构造整段 DOM (长上下文下每轮请求都会
///   发完整消息, 整段 DOM + 整段文本会在请求期间同时占两份 O(上下文) 临时内存)
/// - 这里校验真实发出去的请求体: 与"旧实现拼法"(`buildBody()` 的键序 + 参考
///   `chatMessagesToOpenAIJson` / `chatToolsToOpenAIJson`) 逐字节比对, 一旦不一致
///   就是请求体变了, 属于静默行为变化
/// - 同时覆盖 `extra_fields` 与已有键重名时的回退: DOM 版本是原地覆盖 (键序不变),
///   文本路径无法表达, 必须回退到 DOM 版本而不是写出重复键
asio::awaitable<void>
    test_request_body_text_matches_dom_path(MockOpenAIServer& mock, uint16_t port) {
    const std::string baseUrl = fmt::format("http://127.0.0.1:{}", port);
    // 参考消息集: 纯文本 / 空正文的 tool_calls / tool 应答 / 多模态 / reasoning_details
    auto makeMessages = []() {
        std::vector<neograph::ChatMessage> msgs;
        {
            neograph::ChatMessage m;
            m.role    = "system";
            m.content = "you are \"agent\" \\ helper\nline2\ttab";
            msgs.push_back(m);
        }
        {
            neograph::ChatMessage m;
            m.role    = "user";
            m.content = "中文 + emoji 🙂 + 控制字符 \x01 结束";
            msgs.push_back(m);
        }
        {
            neograph::ChatMessage m;
            m.role    = "assistant";
            m.content = "";
            m.tool_calls.push_back(
                neograph::ToolCall{"call_1", "read_file", R"({"path":"a b.json"})"}
            );
            m.tool_calls.push_back(neograph::ToolCall{"", "glob", "{}"});
            msgs.push_back(m);
        }
        {
            neograph::ChatMessage m;
            m.role         = "tool";
            m.content      = "[Error] 未找到\n路径";
            m.tool_call_id = "call_1";
            m.tool_name    = "read_file";
            msgs.push_back(m);
        }
        {
            neograph::ChatMessage m;
            m.role       = "user";
            m.content    = "看图";
            m.image_urls = {"https://example.com/a.png"};
            m.audio_urls = {"data:audio/wav;base64,UklGRg=="};
            msgs.push_back(m);
        }
        {
            neograph::ChatMessage m;
            m.role              = "assistant";
            m.content           = "";
            m.reasoning_content = "不应出现的思考";
            m.reasoning_details = neograph::json::parse(R"([{"type":"reasoning","id":"r1"}])");
            msgs.push_back(m);
        }
        {
            neograph::ChatMessage m;
            m.role              = "assistant";
            m.content           = "带明文思考";
            m.reasoning_content = "思考内容";
            msgs.push_back(m);
        }
        return msgs;
    };
    auto makeTools = []() {
        std::vector<neograph::ChatTool> tools;
        {
            neograph::ChatTool t;
            t.name        = "read_file";
            t.description = "读取文件\n支持 offset/limit";
            t.parameters  = neograph::json::parse(
                R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})"
            );
            tools.push_back(t);
        }
        {
            neograph::ChatTool t;
            t.name = "no_schema"; // parameters 为 null -> 回退空对象 schema
            tools.push_back(t);
        }
        return tools;
    };

    const auto msgs  = makeMessages();
    const auto tools = makeTools();

    // 1. 流式 (末尾追加 stream / stream_options), 两种 sendThinking
    for (bool sendThinking : {true, false}) {
        mock.mode      = MockMode::Streaming;
        mock.sseChunks = {
            MockOpenAIServer::sseData(R"({"choices":[{"delta":{"content":"ok"}}]})"),
            MockOpenAIServer::sseDone(),
        };
        auto provider
            = server::OpenAIProvider::create(makeOaiCfg("sk-x", baseUrl, 10, 10, sendThinking));

        neograph::CompletionParams params;
        params.model      = "gpt-4o-mini";
        params.messages   = msgs;
        params.tools      = tools;
        params.max_tokens = 128;

        try {
            co_await provider->invoke(params, [](const std::string&) {});

            // 旧实现的拼法: buildBody() 的键序 + 调用方追加的 stream / stream_options
            std::string expected = "{\"model\":\"gpt-4o-mini\",\"messages\":";
            expected += agentxx::protocol::chatMessagesToOpenAIJson(msgs, sendThinking).dump();
            expected += ",\"tools\":";
            expected += agentxx::protocol::chatToolsToOpenAIJson(tools).dump();
            expected += ",\"tool_choice\":\"auto\",\"max_tokens\":128";
            expected += ",\"stream\":true,\"stream_options\":{\"include_usage\":true}}";

            XX_TEST_EXPECT_EQ(mock.lastRequestBody, expected);
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "request body text path (stream) failed: " << e.what() << std::endl;
        }
    }

    // 2. 非流式 + extraConfig (含与已有键冲突的 token 上限键) + extra_fields (非冲突键)
    {
        mock.mode = MockMode::Normal;
        // sendThinking 默认关闭: 参考输出里不应出现 reasoning_content
        const bool sendThinking = false;

        neograph::CompletionParams params;
        params.model      = "gpt-4o-mini";
        params.messages   = msgs;
        params.tools      = tools;
        params.max_tokens = 128;
        // session_id 是内部保留键, 不应进入请求体
        params.extra_fields["user"]       = neograph::json("u1");
        params.extra_fields["session_id"] = neograph::json("s1");

        auto cfg                       = makeOaiCfg("sk-x", baseUrl, 10, 10, sendThinking);
        cfg.extraConfig["temperature"] = 0.5;
        // 已存在 max_tokens 时, 互斥的输出上限键应被跳过
        cfg.extraConfig["max_completion_tokens"] = 999;
        auto provider2                           = server::OpenAIProvider::create(cfg);

        try {
            co_await provider2->invoke(params, nullptr);

            std::string expected = "{\"model\":\"gpt-4o-mini\",\"messages\":";
            expected += agentxx::protocol::chatMessagesToOpenAIJson(msgs, sendThinking).dump();
            expected += ",\"tools\":";
            expected += agentxx::protocol::chatToolsToOpenAIJson(tools).dump();
            expected += ",\"tool_choice\":\"auto\",\"max_tokens\":128";
            expected += ",\"temperature\":0.5";
            expected += ",\"user\":\"u1\"";
            expected += "}";
            XX_TEST_EXPECT_EQ(mock.lastRequestBody, expected);
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "request body text path (extraConfig/extra_fields) failed: " << e.what()
                      << std::endl;
        }
    }

    // 3. extra_fields 与已有键重名: 必须回退 DOM 版本 (原地覆盖, 不产生重复键)
    {
        mock.mode     = MockMode::Normal;
        auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-x", baseUrl));

        neograph::CompletionParams params;
        params.model                 = "gpt-4o-mini";
        params.messages              = msgs;
        params.extra_fields["model"] = neograph::json("override-model");

        try {
            co_await provider->invoke(params, nullptr);

            // 旧实现: body["model"] = "override-model" 原地覆盖 -> 仍是第 1 个键
            XX_TEST_EXPECT_TRUE(
                mock.lastRequestBody.starts_with("{\"model\":\"override-model\",\"messages\":")
            );
            // 只出现一次 model 键 (重复键是非法 JSON 语义)
            size_t hits = 0;
            for (size_t p = mock.lastRequestBody.find("\"model\":"); p != std::string::npos;
                 p        = mock.lastRequestBody.find("\"model\":", p + 1)) {
                ++hits;
            }
            XX_TEST_EXPECT_EQ(hits, size_t{1});
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "request body text path (fallback) failed: " << e.what() << std::endl;
        }
    }
}

void test_messages_to_json_multimodal_empty_content() {
    // content 为空但只有附件时, 不产生 text 块
    neograph::ChatMessage msg;
    msg.role          = "user";
    msg.audio_urls    = {"data:audio/mpeg;base64,SUQzBAAAAA=="};
    auto        arr   = neograph::messages_to_json({msg});
    const auto& parts = arr[0]["content"];
    XX_TEST_EXPECT_EQ(parts.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(parts[0]["type"].get<std::string>(), "input_audio");
    XX_TEST_EXPECT_EQ(parts[0]["input_audio"]["format"].get<std::string>(), "mp3");
}

void test_messages_to_json_multimodal_roundtrip() {
    // to_json/from_json (wire 协议) 应保留 audio_urls / video_urls
    neograph::ChatMessage msg;
    msg.role       = "user";
    msg.content    = "hi";
    msg.image_urls = {"https://example.com/i.png"};
    msg.audio_urls = {"data:audio/wav;base64,UklGRg=="};
    msg.video_urls = {"https://example.com/v.mp4"};

    neograph::json j;
    neograph::to_json(j, msg);
    neograph::ChatMessage back;
    neograph::from_json(j, back);
    XX_TEST_EXPECT_EQ(back.role, "user");
    XX_TEST_EXPECT_EQ(back.content, "hi");
    XX_TEST_EXPECT_EQ(back.image_urls.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(back.audio_urls.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(back.video_urls.size(), (size_t)1);
    XX_TEST_EXPECT_EQ(back.audio_urls[0], "data:audio/wav;base64,UklGRg==");
    XX_TEST_EXPECT_EQ(back.video_urls[0], "https://example.com/v.mp4");
}

// ---------------------------------------------------------------------------
// 提取 <think> 标签的单元测试
// ---------------------------------------------------------------------------

void test_extract_think_tags_basic() {
    std::string content = "<think>Let me reason</think>The answer is 42.";
    std::string thinking;
    // 与 OpenAIProvider 里的逻辑一致
    std::string cleaned;
    size_t      pos = 0;
    while (pos < content.size()) {
        auto start = content.find("<think>", pos);
        if (start == std::string::npos) {
            cleaned += content.substr(pos);
            break;
        }
        cleaned  += content.substr(pos, start - pos);
        auto end  = content.find("</think>", start + 7);
        if (end == std::string::npos) {
            thinking += content.substr(start + 7);
            content.erase(start);
            break;
        }
        thinking += content.substr(start + 7, end - start - 7);
        pos       = end + 8;
    }
    XX_TEST_EXPECT_EQ(cleaned, "The answer is 42.");
    XX_TEST_EXPECT_EQ(thinking, "Let me reason");
}

void test_extract_think_tags_no_tags() {
    std::string content = "Plain content without think tags.";
    std::string thinking;
    std::string cleaned;
    size_t      pos = 0;
    while (pos < content.size()) {
        auto start = content.find("<think>", pos);
        if (start == std::string::npos) {
            cleaned += content.substr(pos);
            break;
        }
        cleaned  += content.substr(pos, start - pos);
        auto end  = content.find("</think>", start + 7);
        if (end == std::string::npos) {
            thinking += content.substr(start + 7);
            content.erase(start);
            break;
        }
        thinking += content.substr(start + 7, end - start - 7);
        pos       = end + 8;
    }
    XX_TEST_EXPECT_EQ(cleaned, "Plain content without think tags.");
    XX_TEST_EXPECT_TRUE(thinking.empty());
}

void test_extract_think_tags_unclosed() {
    std::string content = "Start<think>Unclosed thinking";
    std::string thinking;
    std::string cleaned;
    size_t      pos = 0;
    while (pos < content.size()) {
        auto start = content.find("<think>", pos);
        if (start == std::string::npos) {
            cleaned += content.substr(pos);
            break;
        }
        cleaned  += content.substr(pos, start - pos);
        auto end  = content.find("</think>", start + 7);
        if (end == std::string::npos) {
            thinking += content.substr(start + 7);
            content.erase(start);
            break;
        }
        thinking += content.substr(start + 7, end - start - 7);
        pos       = end + 8;
    }
    XX_TEST_EXPECT_EQ(cleaned, "Start");
    XX_TEST_EXPECT_EQ(thinking, "Unclosed thinking");
}

void test_extract_think_tags_multiple_blocks() {
    std::string content = "<think>First</think>Middle<think>Second</think>End";
    std::string thinking;
    std::string cleaned;
    size_t      pos = 0;
    while (pos < content.size()) {
        auto start = content.find("<think>", pos);
        if (start == std::string::npos) {
            cleaned += content.substr(pos);
            break;
        }
        cleaned  += content.substr(pos, start - pos);
        auto end  = content.find("</think>", start + 7);
        if (end == std::string::npos) {
            thinking += content.substr(start + 7);
            content.erase(start);
            break;
        }
        thinking += content.substr(start + 7, end - start - 7);
        pos       = end + 8;
    }
    XX_TEST_EXPECT_EQ(cleaned, "MiddleEnd");
    XX_TEST_EXPECT_EQ(thinking, "FirstSecond");
}

void test_extract_think_tags_empty_block() {
    std::string content = "<think></think>Just answer.";
    std::string thinking;
    std::string cleaned;
    size_t      pos = 0;
    while (pos < content.size()) {
        auto start = content.find("<think>", pos);
        if (start == std::string::npos) {
            cleaned += content.substr(pos);
            break;
        }
        cleaned  += content.substr(pos, start - pos);
        auto end  = content.find("</think>", start + 7);
        if (end == std::string::npos) {
            thinking += content.substr(start + 7);
            content.erase(start);
            break;
        }
        thinking += content.substr(start + 7, end - start - 7);
        pos       = end + 8;
    }
    XX_TEST_EXPECT_EQ(cleaned, "Just answer.");
    XX_TEST_EXPECT_TRUE(thinking.empty());
}

void test_extract_think_tags_only_think() {
    std::string content = "<think>Only thinking, no visible content</think>";
    std::string thinking;
    std::string cleaned;
    size_t      pos = 0;
    while (pos < content.size()) {
        auto start = content.find("<think>", pos);
        if (start == std::string::npos) {
            cleaned += content.substr(pos);
            break;
        }
        cleaned  += content.substr(pos, start - pos);
        auto end  = content.find("</think>", start + 7);
        if (end == std::string::npos) {
            thinking += content.substr(start + 7);
            content.erase(start);
            break;
        }
        thinking += content.substr(start + 7, end - start - 7);
        pos       = end + 8;
    }
    XX_TEST_EXPECT_TRUE(cleaned.empty());
    XX_TEST_EXPECT_EQ(thinking, "Only thinking, no visible content");
}

/// 闭合 think 标签之后又出现未闭合标签: 已提取的闭合标签不应残留在 content 中
void test_extract_think_tags_closed_then_unclosed() {
    std::string content = "A<think>B</think>C<think>D";
    std::string thinking;
    server::OpenAIProvider::extractThinkTags(content, thinking);
    XX_TEST_EXPECT_EQ(thinking, "BD");
    XX_TEST_EXPECT_EQ(content, "AC");
}

/// 直接调用实现函数验证单个未闭合标签场景
void test_extract_think_tags_unclosed_direct() {
    std::string content = "Start<think>Unclosed thinking";
    std::string thinking;
    server::OpenAIProvider::extractThinkTags(content, thinking);
    XX_TEST_EXPECT_EQ(thinking, "Unclosed thinking");
    XX_TEST_EXPECT_EQ(content, "Start");
}

/// llama.cpp 本地模型在 content 末尾输出
/// `<tool_call> <function=musicxx_GetMediaInfo> </function> </tool_call>` 的兼容场景
void test_extract_tool_calls_xml_in_content() {
    std::string content
        = "让我查一下这首歌的信息。<tool_call> <function=musicxx_GetMediaInfo> </function> "
          "</tool_call>";
    std::vector<neograph::ToolCall> calls;
    server::OpenAIProvider::extractToolCalls(content, calls);
    XX_TEST_EXPECT_EQ(calls.size(), (size_t)1);
    if (calls.size() == 1) {
        XX_TEST_EXPECT_EQ(calls[0].name, "musicxx_GetMediaInfo");
        // 缺失参数时按空对象处理, 保证下游 json::parse 可用
        XX_TEST_EXPECT_EQ(calls[0].arguments, "{}");
    }
    // 提取后从 content 中移除
    XX_TEST_EXPECT_TRUE(content.find("tool_call") == std::string::npos);
    XX_TEST_EXPECT_TRUE(content.find("musicxx_GetMediaInfo") == std::string::npos);
    XX_TEST_EXPECT_EQ(content, "让我查一下这首歌的信息。");
}

/// XML 风格 + JSON 参数: <tool_call><function=name>{...}</function></tool_call>
void test_extract_tool_calls_xml_with_args() {
    std::string content
        = "<tool_call><function=get_weather>{\"location\":\"Tokyo\",\"unit\":\"c\"}</function></"
          "tool_call>";
    std::vector<neograph::ToolCall> calls;
    server::OpenAIProvider::extractToolCalls(content, calls);
    XX_TEST_EXPECT_EQ(calls.size(), (size_t)1);
    if (calls.size() == 1) {
        XX_TEST_EXPECT_EQ(calls[0].name, "get_weather");
        auto args = agentxx::util::parseNeographJson(calls[0].arguments);
        XX_TEST_EXPECT_EQ(args["location"].get<std::string>(), "Tokyo");
        XX_TEST_EXPECT_EQ(args["unit"].get<std::string>(), "c");
    }
    XX_TEST_EXPECT_TRUE(content.empty());
}

/// 未用 <tool_call> 包裹的裸 <function=...> 标签
void test_extract_tool_calls_xml_bare_function() {
    std::string content = "请稍等<function=musicxx_GetMediaInfo>{\"id\":42}</function>";
    std::vector<neograph::ToolCall> calls;
    server::OpenAIProvider::extractToolCalls(content, calls);
    XX_TEST_EXPECT_EQ(calls.size(), (size_t)1);
    if (calls.size() == 1) {
        XX_TEST_EXPECT_EQ(calls[0].name, "musicxx_GetMediaInfo");
        auto args = agentxx::util::parseNeographJson(calls[0].arguments);
        XX_TEST_EXPECT_EQ(args["id"].get<int>(), 42);
    }
    XX_TEST_EXPECT_EQ(content, "请稍等");
}

/// 未闭合的 <tool_call> (截断输出): 仍应提取到 content 末尾
void test_extract_tool_calls_xml_unclosed() {
    std::string content = "思考...<tool_call> <function=musicxx_GetMediaInfo>";
    std::vector<neograph::ToolCall> calls;
    server::OpenAIProvider::extractToolCalls(content, calls);
    XX_TEST_EXPECT_EQ(calls.size(), (size_t)1);
    if (calls.size() == 1) {
        XX_TEST_EXPECT_EQ(calls[0].name, "musicxx_GetMediaInfo");
        XX_TEST_EXPECT_EQ(calls[0].arguments, "{}");
    }
    XX_TEST_EXPECT_EQ(content, "思考...");
}

/// 标签不区分大小写
void test_extract_tool_calls_xml_case_insensitive() {
    std::string content = "<TOOL_CALL><FUNCTION=musicxx_GetMediaInfo></FUNCTION></TOOL_CALL>";
    std::vector<neograph::ToolCall> calls;
    server::OpenAIProvider::extractToolCalls(content, calls);
    XX_TEST_EXPECT_EQ(calls.size(), (size_t)1);
    if (calls.size() == 1) {
        XX_TEST_EXPECT_EQ(calls[0].name, "musicxx_GetMediaInfo");
    }
    XX_TEST_EXPECT_TRUE(content.empty());
}

/// <tool_call> 内直接是 JSON (未使用 <function=...> 包裹)
void test_extract_tool_calls_xml_with_json_block() {
    std::string content
        = "<tool_call>{\"name\":\"get_weather\",\"arguments\":{\"city\":\"Beijing\"}}</tool_call>";
    std::vector<neograph::ToolCall> calls;
    server::OpenAIProvider::extractToolCalls(content, calls);
    XX_TEST_EXPECT_EQ(calls.size(), (size_t)1);
    if (calls.size() == 1) {
        XX_TEST_EXPECT_EQ(calls[0].name, "get_weather");
        auto args = agentxx::util::parseNeographJson(calls[0].arguments);
        XX_TEST_EXPECT_EQ(args["city"].get<std::string>(), "Beijing");
    }
    XX_TEST_EXPECT_TRUE(content.empty());
}

/// 无 tool call 时文本保持原样
void test_extract_tool_calls_xml_no_call_keeps_text() {
    std::string content = "普通回复, 没有调用任何工具。<tool_call> </tool_call>";
    std::vector<neograph::ToolCall> calls;
    server::OpenAIProvider::extractToolCalls(content, calls);
    XX_TEST_EXPECT_TRUE(calls.empty());
    XX_TEST_EXPECT_EQ(content, "普通回复, 没有调用任何工具。<tool_call> </tool_call>");
}

/// thinking 内容中的 XML 风格 tool call (reasoning_content 同样适用)
void test_extract_tool_calls_xml_in_thinking() {
    std::string content
        = "先获取歌曲信息。<tool_call> <function=musicxx_GetMediaInfo> {\"song\":\"test\"} </function> </tool_call>";
    std::vector<neograph::ToolCall> calls;
    server::OpenAIProvider::extractToolCalls(content, calls);
    XX_TEST_EXPECT_EQ(calls.size(), (size_t)1);
    if (calls.size() == 1) {
        XX_TEST_EXPECT_EQ(calls[0].name, "musicxx_GetMediaInfo");
        auto args = agentxx::util::parseNeographJson(calls[0].arguments);
        XX_TEST_EXPECT_EQ(args["song"].get<std::string>(), "test");
    }
    XX_TEST_EXPECT_EQ(content, "先获取歌曲信息。");
}

/// 多个 <tool_call> 块全部提取
void test_extract_tool_calls_xml_multiple() {
    std::string content
        = "<tool_call><function=musicxx_GetMediaInfo></function></tool_call> 然后 <tool_call><function=musicxx_GetLyric></function></tool_call>";
    std::vector<neograph::ToolCall> calls;
    server::OpenAIProvider::extractToolCalls(content, calls);
    XX_TEST_EXPECT_EQ(calls.size(), (size_t)2);
    if (calls.size() == 2) {
        XX_TEST_EXPECT_EQ(calls[0].name, "musicxx_GetMediaInfo");
        XX_TEST_EXPECT_EQ(calls[1].name, "musicxx_GetLyric");
    }
    XX_TEST_EXPECT_EQ(content, "然后");
}

/// 提取后 block 之后的文本保留 (含 提取失败 时 block 原样保留)
void test_extract_tool_calls_xml_trailing_text() {
    {
        std::string content
            = "<tool_call><function=musicxx_GetMediaInfo></function></tool_call>以上完成";
        std::vector<neograph::ToolCall> calls;
        server::OpenAIProvider::extractToolCalls(content, calls);
        XX_TEST_EXPECT_EQ(calls.size(), (size_t)1);
        if (calls.size() == 1) {
            XX_TEST_EXPECT_EQ(calls[0].name, "musicxx_GetMediaInfo");
        }
        XX_TEST_EXPECT_EQ(content, "以上完成");
    }
    {
        // 提取失败: 保留 block 原文及前后文本
        std::string content = "前文<tool_call> 无有效内容 </tool_call>后文";
        std::vector<neograph::ToolCall> calls;
        server::OpenAIProvider::extractToolCalls(content, calls);
        XX_TEST_EXPECT_TRUE(calls.empty());
        XX_TEST_EXPECT_EQ(content, "前文<tool_call> 无有效内容 </tool_call>后文");
    }
}

// ---------------------------------------------------------------------------
// 集成测试
// ---------------------------------------------------------------------------

asio::awaitable<void> test_non_streaming_completion(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Say hello"}
    };

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.role, "assistant");
        XX_TEST_EXPECT_TRUE(result.message.content.find("Hello") != std::string::npos);
        XX_TEST_EXPECT_TRUE(result.usage.total_tokens > 0);

        // 确认请求体包含预期字段
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_EQ(sent["model"].get<std::string>(), "gpt-4o-mini");
        XX_TEST_EXPECT_TRUE(sent.contains("messages"));
        XX_TEST_EXPECT_EQ(sent["messages"][0]["role"].get<std::string>(), "user");
        XX_TEST_EXPECT_EQ(sent["messages"][0]["content"].get<std::string>(), "Say hello");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "non-streaming completion failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_non_streaming_tool_call(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ToolCall;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "What is the weather?"}
    };
    params.tools = {
        neograph::ChatTool{
                           .name        = "get_weather",
                           .description = "Get weather for a location",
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
        TEST_FAIL << "tool call completion failed: " << e.what() << std::endl;
    }
}

// ---------------------------------------------------------------------------
// Test: LLM API 响应 toolcall 时没有 toolcall_id
// 某些 LLM 提供商返回的 tool_calls 中可能缺少 id 字段，
// 需要验证解析行为：非流式路径 id 为空字符串；流式路径有 fallback 生成 "call_N"。
// ---------------------------------------------------------------------------

asio::awaitable<void>
    test_non_streaming_tool_call_missing_id(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    // 构造一个没有 "id" 字段的 tool_call 响应
    auto tcFunc         = utilxx_base::Json::object();
    tcFunc["name"]      = "get_weather";
    tcFunc["arguments"] = R"({"location":"Beijing"})";
    auto tc             = utilxx_base::Json::object();
    // 注意: 不设置 tc["id"]
    tc["type"]     = "function";
    tc["function"] = tcFunc;
    auto tcArr     = utilxx_base::Json::array();
    tcArr.push_back(tc);
    auto msg                = utilxx_base::Json::object();
    msg["role"]             = "assistant";
    msg["content"]          = utilxx_base::Json(nullptr);
    msg["tool_calls"]       = tcArr;
    auto choice             = utilxx_base::Json::object();
    choice["index"]         = 0;
    choice["finish_reason"] = "tool_calls";
    choice["message"]       = msg;
    auto choices            = utilxx_base::Json::array();
    choices.push_back(choice);
    utilxx_base::Json resp;
    resp["id"]      = "chatcmpl-no-id";
    resp["object"]  = "chat.completion";
    resp["created"] = 1700000002;
    resp["model"]   = "mock-model";
    resp["choices"] = choices;

    mock.customResponse = resp;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "What is the weather?"}
    };
    params.tools = {
        neograph::ChatTool{
                           .name        = "get_weather",
                           .description = "Get weather for a location",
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
                result.message.tool_calls[0].arguments.find("Beijing") != std::string::npos
            );
            // 兼容性增强: 非流式路径缺失 id 时同样写回 (时间戳+随机数, 与流式路径一致)
            XX_TEST_EXPECT_TRUE(!result.message.tool_calls[0].id.empty());
            XX_TEST_EXPECT_TRUE(result.message.tool_calls[0].id.rfind("call_", 0) == 0);
        }
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "non-streaming tool call missing id failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_streaming_tool_call_missing_id(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::StreamingToolCall;

    // 构造流式 tool_call SSE chunks，不包含 id 字段
    mock.sseChunks.clear();
    // 第一个 chunk: role + tool_call 开始 (无 id)
    mock.sseChunks.push_back(MockOpenAIServer::sseData(
        R"({"choices":[{"index":0,"delta":{"role":"assistant","content":null,"tool_calls":[{"index":0,"function":{"name":"get_weather","arguments":""}}]}}]})"
    ));
    // 第二个 chunk: arguments 增量 (无 id)
    mock.sseChunks.push_back(MockOpenAIServer::sseData(
        R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"{\"location\":"}}]}}]})"
    ));
    // 第三个 chunk: arguments 增量 (无 id)
    mock.sseChunks.push_back(MockOpenAIServer::sseData(
        R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\"Shanghai\"}"}}]}}]})"
    ));
    // usage + done
    mock.sseChunks.push_back(MockOpenAIServer::sseData(
        R"({"choices":[{"index":0,"delta":{}}],"usage":{"prompt_tokens":8,"completion_tokens":4,"total_tokens":12}})"
    ));
    mock.sseChunks.push_back(MockOpenAIServer::sseDone());

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "What is the weather?"}
    };
    params.tools = {
        neograph::ChatTool{
                           .name        = "get_weather",
                           .description = "Get weather for a location",
                           .parameters  = agentxx::util::parseNeographJson(
                R"({"type":"object","properties":{"location":{"type":"string"}}})"
            )
        }
    };

    try {
        std::string              accumulated;
        neograph::StreamCallback onChunk = [&](const std::string& chunk) {
            accumulated += chunk;
        };
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.role, "assistant");
        XX_TEST_EXPECT_FALSE(result.message.tool_calls.empty());
        if (!result.message.tool_calls.empty()) {
            XX_TEST_EXPECT_EQ(result.message.tool_calls[0].name, "get_weather");
            XX_TEST_EXPECT_TRUE(
                result.message.tool_calls[0].arguments.find("Shanghai") != std::string::npos
            );
            // 流式路径: doStream 结束后 fallback 补齐缺失 id (时间戳+随机数)
            XX_TEST_EXPECT_TRUE(!result.message.tool_calls[0].id.empty());
            XX_TEST_EXPECT_TRUE(result.message.tool_calls[0].id.rfind("call_", 0) == 0);
        }
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming tool call missing id failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_rate_limit_error(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::RateLimit;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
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
    } catch (const std::exception& e) {
        TEST_INFO << "rate limit test caught generic error: " << e.what() << std::endl;
    }

    if (caught) {
        XX_TEST_PASSED++;
        XX_TEST_EXPECT_EQ(retryAfter, 5);
    } else {
        XX_TEST_FAILED++;
        TEST_FAIL << "expected RateLimitError but was not thrown" << std::endl;
    }
}

asio::awaitable<void> test_server_error(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ServerError;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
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
        TEST_FAIL << "expected runtime_error for 500 but was not thrown" << std::endl;
    }
}

asio::awaitable<void> test_extra_body_passthrough(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto extra     = utilxx_base::Json::object();
    extra["top_p"] = 0.9;
    extra["seed"]  = 12345;

    agentxx::agent::ModelConfig mc = makeOaiCfg("sk-test", baseUrl);
    mc.extraConfig                 = std::move(extra);
    auto provider                  = server::OpenAIProvider::create(mc);

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "test extra"}
    };

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.role, "assistant");

        // 确认请求体包含 extra_body 字段
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_TRUE(sent.contains("top_p"));
        XX_TEST_EXPECT_EQ(sent["top_p"].get<double>(), 0.9);
        XX_TEST_EXPECT_TRUE(sent.contains("seed"));
        XX_TEST_EXPECT_EQ(sent["seed"].get<int>(), 12345);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "extra_body test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_per_call_extra_fields(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "test per-call"}
    };
    params.extra_fields["max_completion_tokens"] = 500;
    params.extra_fields["temperature"]           = 0.2;

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        // 单次调用的 extra_fields 应覆盖 provider 默认值
        XX_TEST_EXPECT_TRUE(sent.contains("temperature"));
        XX_TEST_EXPECT_EQ(sent["temperature"].get<double>(), 0.2);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "per-call extra_fields test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_streaming_completion(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Streaming;
    mock.sseChunks.clear();
    mock.sseChunks.push_back(MockOpenAIServer::sseData(
        R"({"choices":[{"index":0,"delta":{"role":"assistant","content":""}}]})"
    ));
    mock.sseChunks.push_back(
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"Hello"}}]})")
    );
    mock.sseChunks.push_back(
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":" "}}]})")
    );
    mock.sseChunks.push_back(
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"world"}}]})")
    );
    mock.sseChunks.push_back(MockOpenAIServer::sseData(
        R"({"choices":[{"index":0,"delta":{}}],"usage":{"prompt_tokens":5,"completion_tokens":3,"total_tokens":8}})"
    ));
    mock.sseChunks.push_back(MockOpenAIServer::sseDone());

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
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
        XX_TEST_EXPECT_TRUE(
            result.message.content.find("Hello") != std::string::npos
            || result.message.content.find("world") != std::string::npos
        );

        // onChunk 应被逐段调用
        XX_TEST_EXPECT_FALSE(accumulated.empty());
        // 确认 usage 来自最后一个流分片
        XX_TEST_EXPECT_TRUE(result.usage.total_tokens > 0);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming completion failed: " << e.what() << std::endl;
    }
}

// ---------------------------------------------------------------------------
// 集成测试 —— reasoning / thinking 内容
// ---------------------------------------------------------------------------

asio::awaitable<void> test_non_streaming_reasoning_content(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "deepseek-reasoner";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Think step by step"}
    };

    mock.customResponse = mock.makeCompletionResponse("42", "Let me calculate... 6*7 = 42");

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.role, "assistant");
        XX_TEST_EXPECT_EQ(result.message.content, "42");
        XX_TEST_EXPECT_TRUE(!result.message.reasoning_content.empty());
        XX_TEST_EXPECT_TRUE(
            result.message.reasoning_content.find("calculate") != std::string::npos
        );
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "non-streaming reasoning test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_non_streaming_thinking_field(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "compat-model";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Think quietly"}
    };

    // 部分 provider 把 "thinking" 放在消息层级
    auto resp                                 = mock.makeCompletionResponse("Answer");
    resp["choices"][0]["message"]["thinking"] = "quiet reasoning trace";
    mock.customResponse                       = resp;

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.content, "Answer");
        XX_TEST_EXPECT_TRUE(!result.message.reasoning_content.empty());
        XX_TEST_EXPECT_TRUE(result.message.reasoning_content.find("quiet") != std::string::npos);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "non-streaming thinking field test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_non_streaming_reasoning_at_choice_level(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "nonstandard-model";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Test choice-level"}
    };

    // 部分 provider 把 reasoning 放在 choice 层级, 不在 message 里
    auto resp                               = mock.makeCompletionResponse("Answer text");
    resp["choices"][0]["reasoning_content"] = "choice-level reasoning";
    mock.customResponse                     = resp;

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.content, "Answer text");
        XX_TEST_EXPECT_TRUE(!result.message.reasoning_content.empty());
        XX_TEST_EXPECT_TRUE(
            result.message.reasoning_content.find("choice-level") != std::string::npos
        );
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "choice-level reasoning test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_non_streaming_thinking_at_choice_level(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "nonstandard-model";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Test choice-level"}
    };

    auto resp                      = mock.makeCompletionResponse("Answer text");
    resp["choices"][0]["thinking"] = "choice-level thinking";
    mock.customResponse            = resp;

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.content, "Answer text");
        XX_TEST_EXPECT_TRUE(!result.message.reasoning_content.empty());
        XX_TEST_EXPECT_TRUE(
            result.message.reasoning_content.find("choice-level") != std::string::npos
        );
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "choice-level thinking test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_streaming_reasoning_content(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Streaming;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "deepseek-r1";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Reason about life"}
    };

    mock.sseChunks = {
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"role":"assistant","content":""}}]})"
        ),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"reasoning_content":"Let me think"}}]})"
        ),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"reasoning_content":" step by step"}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"The answer"}}]})"),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":" is 42"}}]})"),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{}}],"usage":{"prompt_tokens":8,"completion_tokens":6,"total_tokens":14}})"
        ),
        MockOpenAIServer::sseDone()
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.content, "The answer is 42");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "Let me think step by step");
        // StreamCallback 只收到正文分片; thinking 在 reasoning_content
        XX_TEST_EXPECT_EQ(accumulated, "The answer is 42");
        XX_TEST_EXPECT_TRUE(result.usage.total_tokens > 0);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming reasoning test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_streaming_thinking_field_compat(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Streaming;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "compat-model";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Use thinking field"}
    };

    // 部分 provider 在 delta 里用 "thinking" 而不是 "reasoning_content"
    mock.sseChunks = {
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"role":"assistant","content":""}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"thinking":"deep thought"}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"thinking":" process..."}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"Final answer"}}]})"
        ),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{}}],"usage":{"prompt_tokens":5,"completion_tokens":4,"total_tokens":9}})"
        ),
        MockOpenAIServer::sseDone()
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.content, "Final answer");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "deep thought process...");
        // StreamCallback 只收到正文分片; thinking 在 reasoning_content
        XX_TEST_EXPECT_EQ(accumulated, "Final answer");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming thinking compat test failed: " << e.what() << std::endl;
    }
}

/// Vercel AI Gateway / 部分网关使用 delta.reasoning 流式输出推理内容
asio::awaitable<void> test_streaming_reasoning_field_compat(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Streaming;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "vercel-gateway-model";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Reason via delta.reasoning"}
    };

    mock.sseChunks = {
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"role":"assistant","content":""}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"reasoning":"Think hard"}}]})"
        ),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"reasoning":" about the answer"}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"It is 7"}}]})"),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{}}],"usage":{"prompt_tokens":5,"completion_tokens":4,"total_tokens":9}})"
        ),
        MockOpenAIServer::sseDone()
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.content, "It is 7");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "Think hard about the answer");
        XX_TEST_EXPECT_EQ(accumulated, "It is 7");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming reasoning field compat test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_streaming_reasoning_with_null_skips(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Streaming;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "deepseek-r1";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Null reasoning"}
    };

    // 分片里 "reasoning_content" 明确为 null 时跳过
    mock.sseChunks = {
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"role":"assistant","content":""}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"reasoning_content":null}}]})"
        ),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"reasoning_content":"real thinking"}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"Done"}}]})"),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{}}],"usage":{"prompt_tokens":3,"completion_tokens":2,"total_tokens":5}})"
        ),
        MockOpenAIServer::sseDone()
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.content, "Done");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "real thinking");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming null reasoning test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_streaming_reasoning_preferred_over_thinking(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Streaming;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "compat-model";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Both reasoning and thinking"}
    };

    // 两个字段同时出现在 delta 里时, reasoning_content 优先
    mock.sseChunks = {
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"role":"assistant","content":""}}]})"
        ),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"reasoning_content":"primary","thinking":"secondary"}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"Done"}}]})"),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{}}],"usage":{"prompt_tokens":3,"completion_tokens":2,"total_tokens":5}})"
        ),
        MockOpenAIServer::sseDone()
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.content, "Done");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "primary");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming reasoning preferred test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_streaming_reasoning_only_no_content(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Streaming;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "thinker-model";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Only reasoning, no content"}
    };

    // 有些模型只输出 reasoning, 没有任何正文
    mock.sseChunks = {
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"role":"assistant","content":""}}]})"
        ),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"reasoning_content":"Just thinking"}}]})"
        ),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"reasoning_content":" out loud"}}]})"
        ),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{}}],"usage":{"prompt_tokens":2,"completion_tokens":3,"total_tokens":5}})"
        ),
        MockOpenAIServer::sseDone()
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.content, "");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "Just thinking out loud");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming reasoning-only test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_streaming_malformed_chunk_skipped(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Streaming;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "robust-model";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Test malformed chunks"}
    };

    // 合法分片之间的坏分片应被跳过而不报错
    mock.sseChunks = {
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"role":"assistant","content":""}}]})"
        ),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"reasoning_content":"Thinking"}}]})"
        ),
        "data: not-json\n\n",
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"Result"}}]})"),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{}}],"usage":{"prompt_tokens":2,"completion_tokens":2,"total_tokens":4}})"
        ),
        MockOpenAIServer::sseDone()
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.content, "Result");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "Thinking");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming malformed chunk test failed: " << e.what() << std::endl;
    }
}

/// 流未收到 [DONE] 就结束 (HTTP 层完整但 SSE 协议层被截断) 必须报错,
/// 不能把截断的响应静默当作正常结果返回
asio::awaitable<void> test_streaming_missing_done_throws(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Streaming;
    mock.sseChunks      = {
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"role":"assistant","content":""}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"Partial"}}]})"),
        // 故意不包含 sseDone(): 模拟长输出被中间代理截断
    };

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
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

// ---------------------------------------------------------------------------
// 集成测试 —— 正文里的 <think> 标签
// ---------------------------------------------------------------------------

asio::awaitable<void>
    test_non_streaming_think_tags_in_content(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "deepseek-r1-local";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Reason with think tags"}
    };

    auto resp = mock.makeCompletionResponse("<think>I need to calculate</think>The result is 42.");
    mock.customResponse = resp;

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.content, "The result is 42.");
        XX_TEST_EXPECT_TRUE(
            result.message.reasoning_content.find("calculate") != std::string::npos
        );
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "non-streaming think tags test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_non_streaming_think_tags_prefer_reasoning_field(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "hybrid-model";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Hybrid with both field and tag"}
    };

    // 已经给了 reasoning_content 时, 不解析 <think> 标签
    auto resp = mock.makeCompletionResponse(
        "<think>tag thinking</think>Visible answer",
        "field reasoning"
    );
    mock.customResponse = resp;

    try {
        auto result = co_await provider->invoke(params, nullptr);
        // 字段里的 reasoning_content 应优先
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "field reasoning");
        // content 应保留 <think> 标签, 因为我们没有重新解析
        XX_TEST_EXPECT_TRUE(result.message.content.find("<think>") != std::string::npos);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "non-streaming think tags priority test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_streaming_think_tags_split_across_chunks(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Streaming;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "deepseek-r1-local";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Stream think tags split across chunks"}
    };

    // 被切到多个分片里的 <think> 标签
    mock.sseChunks = {
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"role":"assistant","content":""}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"<think>Think"}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"ing step"}}]})"),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"content":" by step</think>"}}]})"
        ),
        MockOpenAIServer::sseData(R"({"choices":[{"index":0,"delta":{"content":"Result."}}]})"),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{}}],"usage":{"prompt_tokens":5,"completion_tokens":4,"total_tokens":9}})"
        ),
        MockOpenAIServer::sseDone()
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        // 应从拼好的正文里提取 <think> 标签
        XX_TEST_EXPECT_EQ(result.message.content, "Result.");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "Thinking step by step");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming think tags split test failed: " << e.what() << std::endl;
    }
}

// ---------------------------------------------------------------------------
// 集成测试 —— sendThinking 配置开关
// ---------------------------------------------------------------------------

asio::awaitable<void>
    test_sendthinking_false_strips_reasoning(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl, 10, 10, false));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{
                              .role              = "assistant",
                              .content           = "Previous answer",
                              .reasoning_content = "Hidden reasoning trace"
        },
        neograph::ChatMessage{.role = "user", .content = "Follow up"}
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_FALSE(sent["messages"][0].contains("reasoning_content"));
        XX_TEST_EXPECT_EQ(sent["messages"][0]["content"].get<std::string>(), "Previous answer");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "sendThinking=false test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_sendthinking_true_preserves_reasoning(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl, 10, 10, true));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{
                              .role              = "assistant",
                              .content           = "Previous answer",
                              .reasoning_content = "Reasoning to carry forward"
        },
        neograph::ChatMessage{.role = "user", .content = "Follow up"}
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_TRUE(sent["messages"][0].contains("reasoning_content"));
        XX_TEST_EXPECT_EQ(
            sent["messages"][0]["reasoning_content"].get<std::string>(),
            "Reasoning to carry forward"
        );
        XX_TEST_EXPECT_EQ(sent["messages"][0]["content"].get<std::string>(), "Previous answer");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "sendThinking=true test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_sendthinking_no_reasoning_has_no_effect(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl, 10, 10, true));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Hello"}
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        // 完全没有 reasoning_content —— sendThinking 标志不应注入
        XX_TEST_EXPECT_FALSE(sent["messages"][0].contains("reasoning_content"));
        XX_TEST_EXPECT_EQ(sent["messages"][0]["content"].get<std::string>(), "Hello");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "sendThinking no-reasoning test failed: " << e.what() << std::endl;
    }
}

// ---------------------------------------------------------------------------
// 真实流式校验 —— 服务器分片并带延迟发送
// ---------------------------------------------------------------------------

static std::string chunkFrame(const std::string& data) {
    // 缓冲区要放得下完整长度: %zx 最多 16 位十六进制 + CRLF + 结尾 '\0'
    char hexBuf[32];
    snprintf(hexBuf, sizeof(hexBuf), "%zx\r\n", data.size());
    return std::string(hexBuf) + data + "\r\n";
}

class DelayedStreamServer {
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
            auto framed = chunkFrame(chunk);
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

void test_true_streaming_incremental(uint16_t) {
    auto srv    = std::make_unique<DelayedStreamServer>();
    srv->chunks = {
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\"}}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"A\"}}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"B\"}}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"C\"}}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{}}],\"usage\":{\"prompt_tokens\":3,\"completion_tokens\":3,\"total_tokens\":6}}\n\n",
        "data: [DONE]\n\n",
    };
    srv->delay = std::chrono::milliseconds(80);
    srv->start();

    std::string baseUrl  = "http://127.0.0.1:" + std::to_string(srv->boundPort);
    auto        provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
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
            XX_TEST_EXPECT_EQ(result.message.content, "ABC");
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

/// 端到端: 上游只发保活心跳 (`: keep-alive` 注释 + 空 delta 事件) 时,
/// "无有效输出"上限必须打断请求并给出明确错误, 而不是一直等下去
///
/// 背景见 provider_common.h 的 StreamOutputWatchdog: 块间超时按"收到任意字节"重置,
/// 心跳能让它永远不到期 (实测卡十几分钟, 只能手动取消)。
void test_stream_idle_timeout_end_to_end() {
    auto srv = std::make_unique<DelayedStreamServer>();
    // 只有心跳: 没有正文、思考与工具参数分片
    for (int i = 0; i < 40; ++i) {
        srv->chunks.push_back(": keep-alive\n\n");
        srv->chunks.push_back("data: {\"choices\":[{\"index\":0,\"delta\":{}}]}\n\n");
    }
    srv->delay = std::chrono::milliseconds{50};
    srv->start();

    auto cfg                     = makeOaiCfg("sk-test", "http://127.0.0.1:" + std::to_string(srv->boundPort));
    cfg.outputIdleTimeoutSeconds = 1; // 1 秒没有有效输出即判定超时

    auto provider = server::OpenAIProvider::create(cfg);

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "heartbeat only"}
    };

    std::string errText;
    bool        gotCompletion = false;
    asio::io_context ctx;
    asio::co_spawn(
        ctx,
        [&]() -> asio::awaitable<void> {
            try {
                co_await provider->invoke(params, [](const std::string&) {});
                gotCompletion = true;
            } catch (const std::exception& e) {
                errText = e.what();
            } catch (...) {
                errText = "unknown";
            }
            co_return;
        },
        asio::detached
    );
    ctx.run();

    XX_TEST_EXPECT_FALSE(gotCompletion);
    XX_TEST_EXPECT_TRUE(errText.find("LLM stream idle timeout") != std::string::npos);
    XX_TEST_EXPECT_TRUE(errText.find("limit 1000 ms") != std::string::npos);

    srv->stop();
}

// ---------------------------------------------------------------------------
// 超时测试 —— 连接、发送、读取
// ---------------------------------------------------------------------------

class StallServer {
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
            auto framed = chunkFrame(chunk);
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

void test_connect_timeout() {
    auto provider
        = server::OpenAIProvider::create(makeOaiCfg("sk-test", "http://192.0.2.1:12345", 2, 2));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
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

void test_read_timeout_streaming() {
    auto srv           = std::make_unique<StallServer>();
    srv->mode          = StallServer::Mode::PartialThenStall;
    srv->partialChunks = {
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\"}}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hi\"}}]}\n\n",
    };
    srv->start();

    std::string baseUrl  = "http://127.0.0.1:" + std::to_string(srv->boundPort);
    auto        provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl, 5, 2));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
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
                XX_TEST_EXPECT_EQ(result.message.content, "Hi");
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

    XX_TEST_EXPECT_EQ(accumulated, "Hi");
    XX_TEST_EXPECT_TRUE(elapsed >= 1500);
    XX_TEST_EXPECT_TRUE(elapsed < 8000);

    srv->stop();
}

/// 已收到 [DONE] 后连接层报错 (如 stream_truncated/连接被中断) 不应使请求失败,
/// 应忽略传输错误并返回已完整接收的结果
void test_streaming_abort_after_done_ignored() {
    auto srv           = std::make_unique<StallServer>();
    srv->mode          = StallServer::Mode::AbortAfterChunks;
    srv->partialChunks = {
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\"}}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Full\"}}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\" text\"}}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{}}],\"usage\":{\"prompt_tokens\":3,"
        "\"completion_tokens\":2,\"total_tokens\":5}}\n\n",
        "data: [DONE]\n\n",
        // 无 chunked 终止块, 服务端直接断开 → 客户端传输层报错, 但 [DONE] 已收到
    };
    srv->start();

    std::string baseUrl  = "http://127.0.0.1:" + std::to_string(srv->boundPort);
    auto        provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl, 5, 5));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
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
                TEST_FAIL << "abort-after-done should be ignored, but threw: " << e.what()
                          << std::endl;
            }
        }),
        asio::detached
    );
    ctx.run();

    XX_TEST_EXPECT_FALSE(threw);
    XX_TEST_EXPECT_EQ(content, "Full text");
    XX_TEST_EXPECT_EQ(accumulated, "Full text");
    XX_TEST_EXPECT_EQ(totalTokens, 5);

    srv->stop();
}

void test_send_timeout_calculation() {
    XX_TEST_EXPECT_EQ(utilxx::HttpClient::calcTimeoutBySize(0).count(), 30);
    XX_TEST_EXPECT_EQ(utilxx::HttpClient::calcTimeoutBySize(1024).count(), 30);
    XX_TEST_EXPECT_EQ(utilxx::HttpClient::calcTimeoutBySize(65536 * 30).count(), 30);
    XX_TEST_EXPECT_EQ(utilxx::HttpClient::calcTimeoutBySize(65536 * 31).count(), 31);
    XX_TEST_EXPECT_EQ(utilxx::HttpClient::calcTimeoutBySize(65536 * 500).count(), 500);
}

// ---------------------------------------------------------------------------
// 测试 —— OpenAI provider 兼容性增强
// ---------------------------------------------------------------------------

void test_create_provider_codex() {
    agentxx::agent::ModelConfig mc;
    mc.name    = "codex-test";
    mc.apiKey  = "sk-codex";
    mc.baseUrl = "http://localhost:8080";
    mc.type    = "openai-responses";
    auto p     = agentxx::agent::ModelProviderRegistry::createProvider(mc);
    XX_TEST_EXPECT_TRUE(p != nullptr);
    XX_TEST_EXPECT_EQ(p->get_name(), "openai-responses");
}

void test_create_provider_openai_responses_flag() {
    agentxx::agent::ModelConfig mc;
    mc.name    = "resp-test";
    mc.apiKey  = "sk-test";
    mc.baseUrl = "http://localhost:8080";
    mc.type    = "openai-responses";
    auto p     = agentxx::agent::ModelProviderRegistry::createProvider(mc);
    XX_TEST_EXPECT_TRUE(p != nullptr);
    XX_TEST_EXPECT_EQ(p->get_name(), "openai-responses");
}

void test_responses_sse_parsing_edge_cases() {
    using server::OpenAIProvider;

    // [DONE] 兼容标记
    {
        std::string                       buf = "data: [DONE]\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        bool                              done = OpenAIProvider::processResponsesSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            nullptr
        );
        XX_TEST_EXPECT_TRUE(done);
    }

    // 末尾无换行, finalFlush 补解析
    {
        std::string buf = R"(data: {"type":"response.output_text.delta","delta":"End"})";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processResponsesSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            nullptr,
            /*finalFlush=*/true
        );
        XX_TEST_EXPECT_EQ(content, "End");
    }

    // error 事件写入 errOut
    {
        std::string              buf = "data: {\"type\":\"error\",\"message\":\"boom\"}\n\n";
        neograph::ChatCompletion completion;
        std::string              content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        std::string                       err;
        OpenAIProvider::processResponsesSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            nullptr,
            /*finalFlush=*/false,
            &err
        );
        XX_TEST_EXPECT_EQ(err, "boom");
    }

    // usage 官方格式: response.completed 事件中嵌套在 response.usage (含 input/output/total)
    {
        std::string buf = "data: {\"type\":\"response.output_text.delta\",\"delta\":\"Hi\"}\n\n"
                          "data: {\"type\":\"response.completed\",\"response\":{\"id\":\"resp_x\","
                          "\"status\":\"completed\",\"usage\":{\"input_tokens\":12,"
                          "\"output_tokens\":7,\"total_tokens\":19}}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        bool                              done = OpenAIProvider::processResponsesSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            nullptr
        );
        XX_TEST_EXPECT_TRUE(done);
        XX_TEST_EXPECT_EQ(content, "Hi");
        XX_TEST_EXPECT_EQ(completion.usage.prompt_tokens, 12);
        XX_TEST_EXPECT_EQ(completion.usage.completion_tokens, 7);
        XX_TEST_EXPECT_EQ(completion.usage.total_tokens, 19);
    }

    // usage 官方格式: 嵌套 usage 缺 total_tokens 时按 input+output 回退
    {
        std::string buf = "data: {\"type\":\"response.completed\",\"response\":{\"id\":\"resp_x\","
                          "\"status\":\"completed\",\"usage\":{\"input_tokens\":3,"
                          "\"output_tokens\":4}}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processResponsesSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            nullptr
        );
        XX_TEST_EXPECT_EQ(completion.usage.prompt_tokens, 3);
        XX_TEST_EXPECT_EQ(completion.usage.completion_tokens, 4);
        XX_TEST_EXPECT_EQ(completion.usage.total_tokens, 7);
    }

    // usage 网关兼容格式: 事件顶层直接携带 usage (部分网关非官方行为)
    {
        std::string buf = "data: {\"type\":\"response.completed\",\"response\":{\"id\":\"resp_x\","
                          "\"status\":\"completed\"},\"usage\":{\"input_tokens\":5,"
                          "\"output_tokens\":3,\"total_tokens\":8}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processResponsesSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            nullptr
        );
        XX_TEST_EXPECT_EQ(completion.usage.prompt_tokens, 5);
        XX_TEST_EXPECT_EQ(completion.usage.completion_tokens, 3);
        XX_TEST_EXPECT_EQ(completion.usage.total_tokens, 8);
    }

    // usage 非对象时跳过不抛异常 (顶层与嵌套两种位置)
    {
        std::string buf = "data: {\"type\":\"response.completed\",\"response\":{\"id\":\"resp_x\","
                          "\"status\":\"completed\",\"usage\":\"weird\"}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        try {
            OpenAIProvider::processResponsesSseBuffer(
                buf,
                completion,
                content,
                thinking,
                tcMap,
                nullptr
            );
        } catch (...) {
            XX_TEST_FAILED++;
            TEST_FAIL << "non-object nested usage should not throw" << std::endl;
        }
    }
}

/// 畸形 SSE chunk 容错: 非标准字段类型不应抛异常中断流
void test_openai_sse_malformed_types_tolerated() {
    using server::OpenAIProvider;

    // 数字 tool_call id / 字符串 index: 应转换为字符串 id 并按 index 归组
    {
        std::string buf
            = "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":\"0\",\"id\":12345,"
              "\"function\":{\"name\":\"get_weather\",\"arguments\":\"{\\\"a\\\":1}\"}}]}}]}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
        XX_TEST_EXPECT_EQ(tcMap.size(), (size_t)1);
        if (!tcMap.empty()) {
            XX_TEST_EXPECT_EQ(tcMap[0].id, "12345");
            XX_TEST_EXPECT_EQ(tcMap[0].name, "get_weather");
        }
    }

    // 非字符串 finish_reason / 非字符串 content / 非数组 tool_calls / 非对象 choices[0]:
    // 全部跳过且不抛异常
    {
        std::string buf = "data: {\"choices\":[{\"finish_reason\":3,\"delta\":{\"content\":42,"
                          "\"tool_calls\":{\"bad\":\"shape\"}}}]}\n"
                          "data: {\"choices\":[\"not-an-object\"]}\n"
                          "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        bool                              done = false;
        try {
            done = OpenAIProvider::processSseBuffer(
                buf,
                completion,
                content,
                thinking,
                tcMap,
                nullptr
            );
        } catch (...) {
            XX_TEST_FAILED++;
            TEST_FAIL << "malformed sse types should not throw" << std::endl;
        }
        XX_TEST_EXPECT_FALSE(done);
        XX_TEST_EXPECT_EQ(content, "ok");
    }

    // usage 为字符串数字时也应解析
    {
        std::string              buf = "data: {\"choices\":[{\"delta\":{\"content\":\"x\"}}],"
                                       "\"usage\":{\"prompt_tokens\":\"7\",\"completion_tokens\":\"3\","
                                       "\"total_tokens\":\"10\"}}\n";
        neograph::ChatCompletion completion;
        std::string              content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
        XX_TEST_EXPECT_EQ(completion.usage.prompt_tokens, 7);
        XX_TEST_EXPECT_EQ(completion.usage.completion_tokens, 3);
        XX_TEST_EXPECT_EQ(completion.usage.total_tokens, 10);
    }

    // usage 为非对象 (如字符串) 时跳过不抛异常
    {
        std::string              buf = "data: {\"choices\":[{\"delta\":{\"content\":\"y\"}}],"
                                       "\"usage\":\"weird\"}\n";
        neograph::ChatCompletion completion;
        std::string              content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        try {
            OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
            XX_TEST_EXPECT_EQ(content, "y");
        } catch (...) {
            XX_TEST_FAILED++;
            TEST_FAIL << "non-object usage should not throw" << std::endl;
        }
    }
}

/// Responses API: response.incomplete (max_output_tokens 截断) 也视为正常结束标记
void test_responses_sse_incomplete_done() {
    using server::OpenAIProvider;

    std::string                       buf = "event: response.output_text.delta\n"
                                            "data: {\"type\":\"response.output_text.delta\",\"delta\":\"Partial\"}\n\n"
                                            "event: response.incomplete\n"
                                            "data: {\"type\":\"response.incomplete\",\"response\":{\"id\":\"resp_x\","
                                            "\"status\":\"incomplete\"}}\n\n";
    neograph::ChatCompletion          completion;
    std::string                       content, thinking;
    std::map<int, neograph::ToolCall> tcMap;
    bool                              done = OpenAIProvider::processResponsesSseBuffer(
        buf,
        completion,
        content,
        thinking,
        tcMap,
        nullptr
    );
    XX_TEST_EXPECT_TRUE(done);
    XX_TEST_EXPECT_EQ(content, "Partial");
    // incomplete 按 max_tokens 上报 (与 finish_reason=length 一致)
    XX_TEST_EXPECT_EQ(completion.stop_reason, std::string{"max_tokens"});
}

asio::awaitable<void> test_max_tokens_sent(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model      = "gpt-4o-mini";
    params.max_tokens = 1024;
    params.messages   = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_TRUE(sent.contains("max_tokens"));
        XX_TEST_EXPECT_EQ(sent["max_tokens"].get<int>(), 1024);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "max_tokens test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_max_completion_tokens_sent(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto mc       = makeOaiCfg("sk-test", baseUrl);
    auto provider = server::OpenAIProvider::create(mc);

    neograph::CompletionParams params;
    params.model      = "gpt-5";
    params.max_tokens = 512;
    params.messages   = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_TRUE(sent.contains("max_completion_tokens"));
        XX_TEST_EXPECT_EQ(sent["max_completion_tokens"].get<int>(), 512);
        XX_TEST_EXPECT_FALSE(sent.contains("max_tokens"));
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "max_completion_tokens test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_stop_reason_mapping(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    // finish_reason = tool_calls → stop_reason = tool_use
    mock.customResponse = mock.makeToolCallResponse();
    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.stop_reason, "tool_use");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "stop_reason(tool_calls) failed: " << e.what() << std::endl;
    }

    // finish_reason = stop → stop_reason = end_turn
    mock.customResponse = mock.makeCompletionResponse("ok");
    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.stop_reason, "end_turn");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "stop_reason(stop) failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_stop_reason_incomplete_and_missing(
    MockOpenAIServer& mock,
    uint16_t          port
) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

    // Responses API 非流式: status=incomplete → max_tokens
    {
        mock.mode = MockMode::ResponsesNormal;
        auto resp = mock.makeResponsesResponse("partial");
        resp["status"]                        = "incomplete";
        resp["incomplete_details"]            = utilxx_base::Json::object();
        resp["incomplete_details"]["reason"] = "max_output_tokens";
        mock.customResponse                   = resp;

        auto provider = server::OpenAIProvider::create(makeCodexCfg(baseUrl));
        neograph::CompletionParams params;
        params.model    = "gpt-5-codex";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "hi"}
        };
        try {
            auto result = co_await provider->invoke(params, nullptr);
            XX_TEST_EXPECT_EQ(result.stop_reason, std::string{"max_tokens"});
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses incomplete stop_reason failed: " << e.what() << std::endl;
        }
    }

    // Chat Completions 非流式: 没带 finish_reason → 没工具调用按 end_turn
    {
        mock.mode = MockMode::Normal;
        utilxx_base::Json msg = utilxx_base::Json::object();
        msg["role"]           = "assistant";
        msg["content"]        = "plain";
        utilxx_base::Json choice = utilxx_base::Json::object();
        choice["index"]         = 0;
        choice["message"]       = std::move(msg);
        utilxx_base::Json resp = utilxx_base::Json::object();
        resp["id"]             = "chatcmpl_missing_finish";
        resp["choices"]        = utilxx_base::Json::array();
        resp["choices"].push_back(std::move(choice));
        mock.customResponse = std::move(resp);

        auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));
        neograph::CompletionParams params;
        params.model    = "gpt-4o-mini";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "hi"}
        };
        try {
            auto result = co_await provider->invoke(params, nullptr);
            XX_TEST_EXPECT_EQ(result.stop_reason, std::string{"end_turn"});
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "missing finish_reason stop_reason failed: " << e.what() << std::endl;
        }
    }

    // Chat Completions 流式: 收到 [DONE] 但没发 finish_reason → 按无工具调用补 end_turn
    {
        mock.mode = MockMode::Streaming;
        mock.sseChunks.clear();
        mock.sseChunks.push_back(MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"content":"hi"}}]})"
        ));
        mock.sseChunks.push_back(MockOpenAIServer::sseDone());

        auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));
        neograph::CompletionParams params;
        params.model    = "gpt-4o-mini";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "hi"}
        };
        std::string accumulated;
        neograph::StreamCallback onChunk = [&](const std::string& chunk) {
            accumulated += chunk;
        };
        try {
            auto result = co_await provider->invoke(params, onChunk);
            XX_TEST_EXPECT_EQ(result.stop_reason, std::string{"end_turn"});
            XX_TEST_EXPECT_EQ(accumulated, std::string{"hi"});
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "stream missing finish_reason stop_reason failed: " << e.what()
                      << std::endl;
        }
    }
}

asio::awaitable<void> test_custom_api_path(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto mc       = makeOaiCfg("sk-test", baseUrl);
    mc.apiPath    = "/v1/chat/completions";
    auto provider = server::OpenAIProvider::create(mc);

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "path test"}
    };

    try {
        co_await provider->invoke(params, nullptr);
        // 请求到达 /v1/chat/completions 路由则 lastRequestBody 会被填充
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_EQ(sent["model"].get<std::string>(), "gpt-4o-mini");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "custom api_path test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_send_temperature_disabled(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto mc       = makeOaiCfg("sk-test", baseUrl);
    auto provider = server::OpenAIProvider::create(mc);

    neograph::CompletionParams params;
    params.model       = "deepseek-reasoner";
    params.temperature = static_cast<float>(0.9);
    params.messages    = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_FALSE(sent.contains("temperature"));
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "send_temperature disabled test failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_extra_headers_sent(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto mc                          = makeOaiCfg("sk-test", baseUrl);
    mc.extraHeaders["x-custom-test"] = "custom-value";
    auto provider                    = server::OpenAIProvider::create(mc);

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "header test"}
    };

    try {
        co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(mock.lastCustomHeader, "custom-value");
        XX_TEST_EXPECT_TRUE(mock.lastAuthHeader.find("sk-test") != std::string::npos);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "extra headers test failed: " << e.what() << std::endl;
    }
}

/// 会话 ID 请求头测试: Provider 需在请求头携带 X-Session-Id 和 X-Opencode-Session
asio::awaitable<void> test_session_id_headers_sent(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    // 1. 非流式 Chat Completions API 携带 session_id
    {
        neograph::CompletionParams params;
        params.model    = "gpt-4o-mini";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "session test"}
        };
        params.extra_fields["session_id"] = "test-session-openai-001";

        try {
            co_await provider->invoke(params, nullptr);
            XX_TEST_EXPECT_EQ(mock.lastSessionIdHeader, "test-session-openai-001");
            XX_TEST_EXPECT_EQ(mock.lastOpencodeSessionHeader, "test-session-openai-001");
            XX_TEST_EXPECT_EQ(mock.lastSessionIdHeader, mock.lastOpencodeSessionHeader);

            // 校验内部控制字段未泄露到 upstream JSON 请求体中
            auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
            XX_TEST_EXPECT_FALSE(sent.contains("session_id"));
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "session id headers (chat completions) test failed: " << e.what()
                      << std::endl;
        }
    }

    // 2. 流式 Chat Completions API 携带 session_id
    {
        mock.mode = MockMode::Streaming;
        mock.sseChunks
            = {mock.sseData(R"({"choices":[{"delta":{"content":"hi"}}]})"), mock.sseDone()};

        neograph::CompletionParams params;
        params.model    = "gpt-4o-mini";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "stream session"}
        };
        params.extra_fields["session_id"] = "test-session-stream-002";

        try {
            co_await provider->invoke(params, [](const std::string&) {});
            XX_TEST_EXPECT_EQ(mock.lastSessionIdHeader, "test-session-stream-002");
            XX_TEST_EXPECT_EQ(mock.lastOpencodeSessionHeader, "test-session-stream-002");
            XX_TEST_EXPECT_EQ(mock.lastSessionIdHeader, mock.lastOpencodeSessionHeader);
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "session id headers (chat completions stream) test failed: " << e.what()
                      << std::endl;
        }
        mock.mode = MockMode::Normal;
    }

    // 3. Responses API (Codex) 携带 session_id
    {
        mock.mode      = MockMode::ResponsesNormal;
        auto codexProv = server::OpenAIProvider::create(makeCodexCfg(baseUrl));

        neograph::CompletionParams params;
        params.model    = "codex-test";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "responses session"}
        };
        params.extra_fields["session_id"] = "test-session-codex-003";

        try {
            co_await codexProv->invoke(params, nullptr);
            XX_TEST_EXPECT_EQ(mock.lastSessionIdHeader, "test-session-codex-003");
            XX_TEST_EXPECT_EQ(mock.lastOpencodeSessionHeader, "test-session-codex-003");
            XX_TEST_EXPECT_EQ(mock.lastSessionIdHeader, mock.lastOpencodeSessionHeader);

            auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
            XX_TEST_EXPECT_FALSE(sent.contains("session_id"));
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "session id headers (responses API) test failed: " << e.what()
                      << std::endl;
        }
        mock.mode = MockMode::Normal;
    }

    // 4. 无 session_id 时不发送对应请求头
    {
        neograph::CompletionParams params;
        params.model    = "gpt-4o-mini";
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

/// Chat Completions API: 用户消息携带图片/音频/视频附件时, 请求体应拼接为多模态 content parts
asio::awaitable<void> test_multimodal_body_chat_completions(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o";
    params.messages = {
        {.role       = "user",
         .content    = "描述这个视频",
         .image_urls = {"https://example.com/cat.png"},
         .audio_urls = {"data:audio/wav;base64,UklGRg=="},
         .video_urls = {"https://example.com/cat.mp4"}},
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_TRUE(sent["messages"].is_array());
        const auto& content = sent["messages"][0]["content"];
        XX_TEST_EXPECT_TRUE(content.is_array());
        XX_TEST_EXPECT_EQ(content.size(), (size_t)4);

        XX_TEST_EXPECT_EQ(content[0]["type"].get<std::string>(), "text");
        XX_TEST_EXPECT_EQ(content[0]["text"].get<std::string>(), "描述这个视频");
        XX_TEST_EXPECT_EQ(content[1]["type"].get<std::string>(), "image_url");
        XX_TEST_EXPECT_EQ(
            content[1]["image_url"]["url"].get<std::string>(),
            "https://example.com/cat.png"
        );
        XX_TEST_EXPECT_EQ(content[2]["type"].get<std::string>(), "input_audio");
        XX_TEST_EXPECT_EQ(content[2]["input_audio"]["data"].get<std::string>(), "UklGRg==");
        XX_TEST_EXPECT_EQ(content[2]["input_audio"]["format"].get<std::string>(), "wav");
        XX_TEST_EXPECT_EQ(content[3]["type"].get<std::string>(), "video_url");
        XX_TEST_EXPECT_EQ(
            content[3]["video_url"]["url"].get<std::string>(),
            "https://example.com/cat.mp4"
        );
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "multimodal chat.completions body test failed: " << e.what() << std::endl;
    }
}

/// Responses API (Codex): 用户消息携带图片/音频/视频附件时,
/// 请求体应拼接为 input_image / input_audio / input_video
asio::awaitable<void> test_multimodal_body_responses(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesNormal;

    auto provider = server::OpenAIProvider::create(makeCodexCfg(baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-5-codex";
    params.messages = {
        {.role       = "user",
         .content    = "视频里有什么?",
         .image_urls = {"https://example.com/scene.png"},
         .audio_urls = {"data:audio/mpeg;base64,SUQzBAAAAA=="},
         .video_urls = {"https://example.com/scene.mp4", "data:video/mp4;base64,AAAA"}},
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_TRUE(sent["input"].is_array());

        const auto& item = sent["input"][0];
        XX_TEST_EXPECT_EQ(item["role"].get<std::string>(), "user");
        const auto& content = item["content"];
        XX_TEST_EXPECT_TRUE(content.is_array());
        // 文本 + 1 张图片 + 1 个音频 + 2 个视频
        XX_TEST_EXPECT_EQ(content.size(), (size_t)5);

        XX_TEST_EXPECT_EQ(content[0]["type"].get<std::string>(), "input_text");
        XX_TEST_EXPECT_EQ(content[0]["text"].get<std::string>(), "视频里有什么?");
        XX_TEST_EXPECT_EQ(content[1]["type"].get<std::string>(), "input_image");
        XX_TEST_EXPECT_EQ(
            content[1]["image_url"].get<std::string>(),
            "https://example.com/scene.png"
        );
        XX_TEST_EXPECT_EQ(content[2]["type"].get<std::string>(), "input_audio");
        XX_TEST_EXPECT_EQ(content[2]["input_audio"]["data"].get<std::string>(), "SUQzBAAAAA==");
        XX_TEST_EXPECT_EQ(content[2]["input_audio"]["format"].get<std::string>(), "mp3");
        // HTTP URL 视频: 扁平对象 {type, video_url}, 无 format
        XX_TEST_EXPECT_EQ(content[3]["type"].get<std::string>(), "input_video");
        XX_TEST_EXPECT_EQ(
            content[3]["video_url"].get<std::string>(),
            "https://example.com/scene.mp4"
        );
        XX_TEST_EXPECT_FALSE(content[3].contains("format"));
        // data URL 视频: video_url + format 推导
        XX_TEST_EXPECT_EQ(content[4]["type"].get<std::string>(), "input_video");
        XX_TEST_EXPECT_EQ(content[4]["video_url"].get<std::string>(), "data:video/mp4;base64,AAAA");
        XX_TEST_EXPECT_EQ(content[4]["format"].get<std::string>(), "mp4");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "multimodal responses body test failed: " << e.what() << std::endl;
    }
}

// ---------------------------------------------------------------------------
// 测试 —— OpenAI Responses API (Codex)
// ---------------------------------------------------------------------------

asio::awaitable<void> test_responses_non_streaming(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesNormal;

    auto provider = server::OpenAIProvider::create(makeCodexCfg(baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-5-codex";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Hi"}
    };

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.role, "assistant");
        XX_TEST_EXPECT_TRUE(
            result.message.content.find("Hello from responses!") != std::string::npos
        );
        XX_TEST_EXPECT_TRUE(result.usage.total_tokens > 0);
        XX_TEST_EXPECT_EQ(result.stop_reason, "end_turn");

        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_EQ(sent["model"].get<std::string>(), "gpt-5-codex");
        // codex 默认: store=false; reasoning 不再硬编码, 由 extraConfig/extra_fields 控制
        XX_TEST_EXPECT_TRUE(sent.contains("store"));
        XX_TEST_EXPECT_EQ(sent["store"].get<bool>(), false);
        XX_TEST_EXPECT_FALSE(sent.contains("reasoning"));
        // sendThinking 关闭时不请求 reasoning 摘要
        XX_TEST_EXPECT_FALSE(sent.contains("include"));
        // 无 system 消息时不应发送 instructions
        XX_TEST_EXPECT_FALSE(sent.contains("instructions"));
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "responses non-streaming failed: " << e.what() << std::endl;
    }
}

/// Responses API: reasoning 参数可通过 extraConfig (config 级) 与
/// params.extra_fields (per-call 级) 配置, 不再硬编码 effort=high
asio::awaitable<void> test_responses_reasoning_configurable(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesNormal;

    // 1) config 级: extraConfig.reasoning
    {
        auto mc        = makeCodexCfg(baseUrl);
        mc.extraConfig = utilxx_base::Json::parse(R"({"reasoning":{"effort":"medium"}})");
        auto                       provider = server::OpenAIProvider::create(mc);
        neograph::CompletionParams params;
        params.model    = "gpt-5-codex";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "hi"}
        };
        try {
            co_await provider->invoke(params, nullptr);
            auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
            XX_TEST_EXPECT_TRUE(sent.contains("reasoning"));
            XX_TEST_EXPECT_EQ(sent["reasoning"]["effort"].get<std::string>(), "medium");
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses reasoning via extraConfig failed: " << e.what() << std::endl;
        }
    }

    // 2) per-call 级: params.extra_fields.reasoning 覆盖 config 级
    {
        auto mc        = makeCodexCfg(baseUrl);
        mc.extraConfig = utilxx_base::Json::parse(R"({"reasoning":{"effort":"medium"}})");
        auto                       provider = server::OpenAIProvider::create(mc);
        neograph::CompletionParams params;
        params.model    = "gpt-5-codex";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "hi"}
        };
        params.extra_fields = agentxx::util::parseNeographJson(R"({"reasoning":{"effort":"low"}})");
        try {
            co_await provider->invoke(params, nullptr);
            auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
            XX_TEST_EXPECT_TRUE(sent.contains("reasoning"));
            XX_TEST_EXPECT_EQ(sent["reasoning"]["effort"].get<std::string>(), "low");
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses reasoning per-call override failed: " << e.what() << std::endl;
        }
    }

    // 3) OpenAI 模型支持的 reasoning.summary (摘要粒度)
    {
        auto                       mc       = makeCodexCfg(baseUrl);
        auto                       provider = server::OpenAIProvider::create(mc);
        neograph::CompletionParams params;
        params.model    = "gpt-5-codex";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "hi"}
        };
        params.extra_fields = agentxx::util::parseNeographJson(
            R"({"reasoning":{"effort":"high","summary":"concise"}})"
        );
        try {
            co_await provider->invoke(params, nullptr);
            auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
            XX_TEST_EXPECT_TRUE(sent.contains("reasoning"));
            XX_TEST_EXPECT_EQ(sent["reasoning"]["effort"].get<std::string>(), "high");
            XX_TEST_EXPECT_EQ(sent["reasoning"]["summary"].get<std::string>(), "concise");
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses reasoning summary failed: " << e.what() << std::endl;
        }
    }
}

/// Responses API: sendThinking=true 时
///   - 请求 include=["reasoning.summary_text"] 获取思考摘要
///   - assistant 消息有思考文字但没有捕获到的 reasoning item 时, 用思考文字重建
///     reasoning item, 明文放进 content 的 reasoning_text
///     (思考模式的上游要求回传 reasoning_text; 只发 summary_text 会被
///     HTTP 400 "The `reasoning_text` in the thinking mode must be passed back to the API" 拒绝)
asio::awaitable<void> test_responses_send_thinking(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesNormal;

    auto mc         = makeCodexCfg(baseUrl);
    mc.sendThinking = true;
    auto provider   = server::OpenAIProvider::create(mc);

    neograph::CompletionParams params;
    params.model    = "gpt-5-codex";
    params.messages = {
        {.role = "user", .content = "前一个问题"},
        {.role = "assistant", .content = "上一个回答", .reasoning_content = "上一轮思考过程"},
        {.role = "user", .content = "追问"},
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);

        // 请求 reasoning 摘要 (官方 include 值: reasoning.summary_text)
        XX_TEST_EXPECT_TRUE(sent.contains("include"));
        XX_TEST_EXPECT_TRUE(sent["include"].is_array());
        XX_TEST_EXPECT_EQ(sent["include"].size(), (size_t)1);
        XX_TEST_EXPECT_EQ(sent["include"][0].get<std::string>(), "reasoning.summary_text");

        // assistant 消息重建 reasoning item (明文思考放在 content 里, summary 空数组)
        const auto& input = sent["input"];
        XX_TEST_EXPECT_TRUE(input.is_array());
        bool foundReasoningItem = false;
        for (const auto& item : input) {
            if (item.is_object() && item.value("type", std::string{}) == "reasoning") {
                foundReasoningItem  = true;
                const auto& content = item["content"];
                XX_TEST_EXPECT_TRUE(content.is_array());
                XX_TEST_EXPECT_EQ(content.size(), (size_t)1);
                XX_TEST_EXPECT_EQ(content[0]["type"].get<std::string>(), "reasoning_text");
                XX_TEST_EXPECT_EQ(content[0]["text"].get<std::string>(), "上一轮思考过程");
                // summary 字段仍补齐 (部分网关要求该字段存在)
                XX_TEST_EXPECT_TRUE(item.contains("summary"));
                XX_TEST_EXPECT_TRUE(item["summary"].is_array());
                XX_TEST_EXPECT_TRUE(item["summary"].empty());
            }
        }
        XX_TEST_EXPECT_TRUE(foundReasoningItem);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "responses send thinking failed: " << e.what() << std::endl;
    }
}

/// Responses API: 回传捕获的 reasoning item 时补 reasoning_text
///
/// 回归背景: opencode zen (deepseek 思考模式) 要求回传历史思考时必须带
/// `content:[{"type":"reasoning_text","text":...}]`; 只回传 encrypted_content / id
/// 会返回 HTTP 400
/// "The `reasoning_text` in the thinking mode must be passed back to the API"
/// (捕获条目时明文不重复保存, 只存在 message.reasoning_content 里, 发送前从这里补回)
asio::awaitable<void>
    test_responses_reasoning_text_passed_back_with_item(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesNormal;

    auto mc         = makeCodexCfg(baseUrl);
    mc.sendThinking = true;
    auto provider   = server::OpenAIProvider::create(mc);

    /// 收集请求体 input 里的 reasoning item (调用方负责解析成功)
    auto findReasoningItems = [](const utilxx_base::Json& body) {
        std::vector<utilxx_base::Json> out;
        if (!body.contains("input") || !body["input"].is_array()) {
            return out;
        }
        for (const auto& item : body["input"]) {
            if (item.is_object() && item.value("type", std::string{}) == "reasoning") {
                out.push_back(item);
            }
        }
        return out;
    };

    // 场景 1: 条目只有 encrypted_content / id → 用 reasoning_content 补 reasoning_text
    {
        neograph::ChatMessage assistant;
        assistant.role              = "assistant";
        assistant.reasoning_content = "上一轮思考过程";
        assistant.tool_calls.push_back(neograph::ToolCall{
            .id        = "call_1",
            .name      = "get_time",
            .arguments = "{}",
        });
        assistant.extra = agentxx::util::parseNeographJson(
            R"({"responses_reasoning_items":[{"type":"reasoning","encrypted_content":"enc_ref_1","id":"rs_1"}]})"
        );

        neograph::CompletionParams params;
        params.model    = "deepseek-v4.1-flash";
        params.messages = {
            {.role = "user", .content = "现在几点"},
            assistant,
            {.role = "tool", .content = "12:00", .tool_call_id = "call_1", .tool_name = "get_time"},
        };

        try {
            co_await provider->invoke(params, nullptr);
            auto sent  = utilxx_base::Json::parse(mock.lastRequestBody);
            auto items = findReasoningItems(sent);
            XX_TEST_EXPECT_EQ(items.size(), (size_t)1);
            if (items.size() == 1) {
                // 原样保留的字段
                XX_TEST_EXPECT_EQ(items[0]["encrypted_content"].get<std::string>(), "enc_ref_1");
                XX_TEST_EXPECT_EQ(items[0]["id"].get<std::string>(), "rs_1");
                XX_TEST_EXPECT_TRUE(items[0].contains("summary"));
                XX_TEST_EXPECT_TRUE(items[0]["summary"].empty());
                // 补回的明文思考
                const auto& content = items[0]["content"];
                XX_TEST_EXPECT_TRUE(content.is_array());
                XX_TEST_EXPECT_EQ(content.size(), (size_t)1);
                XX_TEST_EXPECT_EQ(content[0]["type"].get<std::string>(), "reasoning_text");
                XX_TEST_EXPECT_EQ(content[0]["text"].get<std::string>(), "上一轮思考过程");
            }
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses reasoning_text backfill failed: " << e.what() << std::endl;
        }
    }

    // 场景 2: 条目自带明文 (网关只在条目里给明文, 消息里没有) → 保持条目原样
    {
        neograph::ChatMessage assistant;
        assistant.role    = "assistant";
        assistant.content = "好的";
        assistant.extra   = agentxx::util::parseNeographJson(
            R"({"responses_reasoning_items":[{"type":"reasoning","encrypted_content":"enc_ref_2","id":"rs_2",)"
              R"("content":[{"type":"reasoning_text","text":"条目自带的思考"}]}]})"
        );

        neograph::CompletionParams params;
        params.model    = "deepseek-v4.1-flash";
        params.messages = {
            {.role = "user", .content = "在吗"   },
            assistant,
            {.role = "user", .content = "做点事"},
        };

        try {
            co_await provider->invoke(params, nullptr);
            auto sent  = utilxx_base::Json::parse(mock.lastRequestBody);
            auto items = findReasoningItems(sent);
            XX_TEST_EXPECT_EQ(items.size(), (size_t)1);
            if (items.size() == 1) {
                const auto& content = items[0]["content"];
                XX_TEST_EXPECT_TRUE(content.is_array());
                XX_TEST_EXPECT_EQ(content.size(), (size_t)1);
                XX_TEST_EXPECT_EQ(content[0]["text"].get<std::string>(), "条目自带的思考");
            }
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses reasoning item text kept failed: " << e.what() << std::endl;
        }
    }

    // 场景 3: 条目没有明文、消息也没有思考文字 → 原样回传 (不补 content, 不失败)
    {
        neograph::ChatMessage assistant;
        assistant.role    = "assistant";
        assistant.content = "好的";
        assistant.extra   = agentxx::util::parseNeographJson(
            R"({"responses_reasoning_items":[{"type":"reasoning","encrypted_content":"enc_ref_3"}]})"
        );

        neograph::CompletionParams params;
        params.model    = "deepseek-v4.1-flash";
        params.messages = {
            {.role = "user", .content = "在吗"   },
            assistant,
            {.role = "user", .content = "做点事"},
        };

        try {
            co_await provider->invoke(params, nullptr);
            auto sent  = utilxx_base::Json::parse(mock.lastRequestBody);
            auto items = findReasoningItems(sent);
            XX_TEST_EXPECT_EQ(items.size(), (size_t)1);
            if (items.size() == 1) {
                XX_TEST_EXPECT_TRUE(items[0].contains("summary"));
                XX_TEST_EXPECT_TRUE(items[0]["summary"].empty());
                XX_TEST_EXPECT_FALSE(items[0].contains("content"));
            }
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses reasoning item without text failed: " << e.what() << std::endl;
        }
    }

    // 场景 4: sendThinking=false → 不回传 reasoning item
    {
        auto mcNoThink         = makeCodexCfg(baseUrl);
        mcNoThink.sendThinking = false;
        auto providerNoThink   = server::OpenAIProvider::create(mcNoThink);

        neograph::ChatMessage assistant;
        assistant.role              = "assistant";
        assistant.reasoning_content = "不该被回传的思考";
        assistant.extra             = agentxx::util::parseNeographJson(
            R"({"responses_reasoning_items":[{"type":"reasoning","encrypted_content":"enc_ref_4"}]})"
        );

        neograph::CompletionParams params;
        params.model    = "deepseek-v4.1-flash";
        params.messages = {
            {.role = "user", .content = "在吗"   },
            assistant,
            {.role = "user", .content = "做点事"},
        };

        try {
            co_await providerNoThink->invoke(params, nullptr);
            auto sent  = utilxx_base::Json::parse(mock.lastRequestBody);
            auto items = findReasoningItems(sent);
            XX_TEST_EXPECT_EQ(items.size(), (size_t)0);
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses sendThinking=false reasoning stripped failed: " << e.what()
                      << std::endl;
        }
    }
}

/// Responses API: 加密 thinking (如 Gemini encrypted_content) 捕获与多轮原样回传
asio::awaitable<void>
    test_responses_encrypted_thinking_capture_and_forward(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesNormal;

    const std::string kMockEncrypted
        = "cpa-gemini-responses-carrier-v1:previous:text:dGVzdF9lbmNyeXB0ZWRfZGF0YQ==";

    // 1) 测试非流式捕获 encrypted_content 与 reasoning_tokens
    {
        mock.customResponse = utilxx_base::Json{
            {"id", "resp_test_enc"},
            {"object", "response"},
            {"created_at", 1787260000},
            {"status", "completed"},
            {"model", "gemini-3.7-flash-high"},
            {"output",
             utilxx_base::Json::array(
                 {{{"id", "rs_test_1"},
                   {"type", "reasoning"},
                   {"encrypted_content", kMockEncrypted},
                   {"summary", utilxx_base::Json::array()}},
                  {{"id", "msg_test_1"},
                   {"type", "message"},
                   {"status", "completed"},
                   {"content",
                    utilxx_base::Json::array({{{"type", "output_text"}, {"text", "回答内容"}}})},
                   {"role", "assistant"}}}
             )},
            {
             "usage", utilxx_base::Json{
                    {"input_tokens", 10},
                    {"output_tokens", 20},
                    {"total_tokens", 30},
                    {"output_tokens_details", utilxx_base::Json{{"reasoning_tokens", 854}}}
                }, }
        };

        auto mc         = makeCodexCfg(baseUrl);
        mc.sendThinking = true;
        auto provider   = server::OpenAIProvider::create(mc);

        neograph::CompletionParams params;
        params.model    = "gemini-3.7-flash-high";
        params.messages = {
            {.role = "user", .content = "1+1=?"}
        };

        try {
            auto result = co_await provider->invoke(params, nullptr);
            XX_TEST_EXPECT_EQ(result.message.content, "回答内容");
            XX_TEST_EXPECT_EQ(result.usage.reasoning_tokens, 854);
            XX_TEST_EXPECT_TRUE(result.message.reasoning_content.empty());
            XX_TEST_EXPECT_EQ(
                result.message.extra[server::OpenAIProvider::kReasoningTokensKey].get<int>(),
                854
            );
            XX_TEST_EXPECT_TRUE(
                result.message.extra.contains(server::OpenAIProvider::kResponsesReasoningItemsKey)
            );
            const auto& rItems
                = result.message.extra[server::OpenAIProvider::kResponsesReasoningItemsKey];
            XX_TEST_EXPECT_TRUE(rItems.is_array());
            XX_TEST_EXPECT_EQ(rItems.size(), (size_t)1);
            XX_TEST_EXPECT_EQ(rItems[0]["encrypted_content"].get<std::string>(), kMockEncrypted);

            // 2) 下一轮请求中携带该 assistant 消息，验证是否原样回传 encrypted_content
            neograph::CompletionParams params2;
            params2.model    = "gemini-3.7-flash-high";
            params2.messages = {
                {.role = "user", .content = "1+1=?"       },
                result.message,
                {.role = "user", .content = "为什么？"}
            };

            co_await provider->invoke(params2, nullptr);
            auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
            XX_TEST_EXPECT_TRUE(sent.contains("input"));
            const auto& input          = sent["input"];
            int         reasoningIndex = -1;
            int         assistantIndex = -1;
            for (size_t idx = 0; idx < input.size(); ++idx) {
                const auto& item = input[idx];
                if (item.is_object()) {
                    if (item.value("type", std::string{}) == "reasoning"
                        && item.value("encrypted_content", std::string{}) == kMockEncrypted) {
                        reasoningIndex = static_cast<int>(idx);
                    } else if (item.value("role", std::string{}) == "assistant") {
                        assistantIndex = static_cast<int>(idx);
                    }
                }
            }
            XX_TEST_EXPECT_TRUE(reasoningIndex >= 0);
            XX_TEST_EXPECT_TRUE(assistantIndex >= 0);
            // 严格断言: reasoning item 必须在 assistant message 之前
            XX_TEST_EXPECT_TRUE(reasoningIndex < assistantIndex);
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses encrypted thinking test failed: " << e.what() << std::endl;
        }
    }

    // 3) 测试流式响应中正确触发 TYPE_THINKING chunk 并捕获 encrypted_content
    // (思考信号在 output_item.done 时机发射: added 仅捕获不发信号)
    {
        mock.mode      = MockMode::ResponsesStreaming;
        mock.sseChunks = {
            MockOpenAIServer::sseData(
                R"({"type":"response.output_item.added","item":{"id":"rs_stream_1","type":"reasoning","encrypted_content":"enc_stream_data"}})"
            ) + "\n\n",
            MockOpenAIServer::sseData(
                R"({"type":"response.output_item.done","item":{"id":"rs_stream_1","type":"reasoning","encrypted_content":"enc_stream_data","summary":[]}})"
            ) + "\n\n",
            MockOpenAIServer::sseData(
                R"({"type":"response.output_text.delta","delta":"Hello world"})"
            ) + "\n\n",
            MockOpenAIServer::sseData(
                R"({"type":"response.completed","response":{"status":"completed","usage":{"input_tokens":5,"output_tokens":10,"total_tokens":15,"output_tokens_details":{"reasoning_tokens":300}}}})"
            ) + "\n\n",
        };

        auto mc         = makeCodexCfg(baseUrl);
        mc.sendThinking = true;
        auto provider   = server::OpenAIProvider::create(mc);

        neograph::CompletionParams params;
        params.model    = "gemini-3.7-flash-high";
        params.messages = {
            {.role = "user", .content = "Hi"}
        };

        std::vector<neograph::ChatStreamChunk> receivedChunks;
        auto onChunk = [&](const neograph::ChatStreamChunk& chunk) {
            receivedChunks.push_back(chunk);
        };

        try {
            auto result = co_await provider->invoke_format_data(params, onChunk);
            XX_TEST_EXPECT_EQ(result.message.content, "Hello world");
            XX_TEST_EXPECT_EQ(result.usage.reasoning_tokens, 300);
            XX_TEST_EXPECT_TRUE(result.message.reasoning_content.empty());
            XX_TEST_EXPECT_TRUE(
                result.message.extra.contains(server::OpenAIProvider::kResponsesReasoningItemsKey)
            );
            // 验证 chunk 回调: 包含 TYPE_THINKING (空文本) 和 TYPE_CONTENT ("Hello world")
            XX_TEST_EXPECT_TRUE(receivedChunks.size() >= 2);
            if (receivedChunks.size() >= 2) {
                XX_TEST_EXPECT_EQ(receivedChunks[0].type, neograph::ChatStreamChunk::TYPE_THINKING);
                XX_TEST_EXPECT_TRUE(receivedChunks[0].data.empty());
                XX_TEST_EXPECT_EQ(receivedChunks[1].type, neograph::ChatStreamChunk::TYPE_CONTENT);
                XX_TEST_EXPECT_EQ(receivedChunks[1].data, "Hello world");
            }
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses encrypted thinking streaming test failed: " << e.what()
                      << std::endl;
        }
    }
}

/// Responses API: 回传无 summary 字段的 reasoning item 时自动补 "summary": []
/// (回归测试: opencode-muse-spark / ConsoleGo 网关返回的 reasoning item 仅含
///  encrypted_content 无 summary, 原样回传会触发
///  HTTP 400 "input[N] missing required field summary")
asio::awaitable<void> test_responses_reasoning_item_missing_summary_normalized(
    MockOpenAIServer& mock,
    uint16_t          port
) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesNormal;

    // 上游返回的 reasoning item 不带 summary 字段 (muse / ConsoleGo 网关行为)
    mock.customResponse = utilxx_base::Json{
        {"id", "resp_muse_no_summary"},
        {"object", "response"},
        {"created_at", 1787260000},
        {"status", "completed"},
        {"model", "muse-spark-1.2-contributor"},
        {"output",
         utilxx_base::Json::array(
             {{{"id", "rs_muse_1"}, {"type", "reasoning"}, {"encrypted_content", "enc_muse_data"}},
              {{"id", "msg_muse_1"},
               {"type", "message"},
               {"status", "completed"},
               {"content",
                utilxx_base::Json::array({{{"type", "output_text"}, {"text", "回答内容"}}})},
               {"role", "assistant"}}}
         )},
        {
         "usage", utilxx_base::Json{{"input_tokens", 10}, {"output_tokens", 20}, {"total_tokens", 30}},
         }
    };

    auto mc         = makeCodexCfg(baseUrl);
    mc.sendThinking = true;
    auto provider   = server::OpenAIProvider::create(mc);

    neograph::CompletionParams params;
    params.model    = "muse-spark-1.2-contributor";
    params.messages = {
        {.role = "user", .content = "1+1=?"}
    };

    try {
        // 第一轮: 捕获无 summary 的 reasoning item
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.content, "回答内容");
        XX_TEST_EXPECT_TRUE(
            result.message.extra.contains(server::OpenAIProvider::kResponsesReasoningItemsKey)
        );
        const auto& rItems
            = result.message.extra[server::OpenAIProvider::kResponsesReasoningItemsKey];
        XX_TEST_EXPECT_TRUE(rItems.is_array());
        XX_TEST_EXPECT_EQ(rItems.size(), (size_t)1);
        // 捕获阶段保持原样: 无 summary 字段
        XX_TEST_EXPECT_FALSE(rItems[0].contains("summary"));

        // 第二轮: 回传该 assistant 消息, 验证发送前已补 summary 空数组
        neograph::CompletionParams params2;
        params2.model    = "muse-spark-1.2-contributor";
        params2.messages = {
            {.role = "user", .content = "1+1=?"       },
            result.message,
            {.role = "user", .content = "为什么？"}
        };

        co_await provider->invoke(params2, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_TRUE(sent.contains("input"));
        bool foundNormalized = false;
        for (const auto& item : sent["input"]) {
            if (item.is_object() && item.value("type", std::string{}) == "reasoning"
                && item.value("encrypted_content", std::string{}) == "enc_muse_data") {
                foundNormalized = true;
                XX_TEST_EXPECT_TRUE(item.contains("summary"));
                XX_TEST_EXPECT_TRUE(item["summary"].is_array());
                XX_TEST_EXPECT_TRUE(item["summary"].empty());
                // 其余字段应保留
                XX_TEST_EXPECT_EQ(item["encrypted_content"].get<std::string>(), "enc_muse_data");
            }
        }
        XX_TEST_EXPECT_TRUE(foundNormalized);
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "responses reasoning item missing summary normalized failed: " << e.what()
                  << std::endl;
    }
}

/// Responses API: 加密思考内容信号时机回归测试
/// (deepseek-v4-flash / opencode zen 网关: output_item.added 即预填 encrypted_content,
///  随后流式输出明文 reasoning_text.delta; 思考信号应推迟到 done 且该项有可见
///  思考文本时不发, 避免先弹"加密思考"提示再跟明文思考气泡)
asio::awaitable<void>
    test_responses_encrypted_signal_deferred_to_done(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesStreaming;

    // 1) deepseek 形态: added 带 enc → 明文思考增量 → done 带可见 content → 无思考信号
    {
        mock.sseChunks = {
            MockOpenAIServer::sseData(
                R"({"type":"response.output_item.added","item":{"id":"rs_ds_1","type":"reasoning","status":"in_progress","encrypted_content":"enc_ds_ref","content":[],"summary":[]}})"
            ) + "\n\n",
            MockOpenAIServer::sseData(
                R"({"type":"response.reasoning_text.delta","delta":"明文思考一"})"
            ) + "\n\n",
            MockOpenAIServer::sseData(
                R"({"type":"response.reasoning_text.delta","delta":"明文思考二"})"
            ) + "\n\n",
            MockOpenAIServer::sseData(
                R"({"type":"response.output_item.done","item":{"id":"rs_ds_1","type":"reasoning","status":"completed","encrypted_content":"enc_ds_ref","content":[{"type":"reasoning_text","text":"明文思考一明文思考二"}],"summary":[]}})"
            ) + "\n\n",
            MockOpenAIServer::sseData(R"({"type":"response.output_text.delta","delta":"回答"})")
                + "\n\n",
            MockOpenAIServer::sseData(
                R"({"type":"response.completed","response":{"status":"completed","usage":{"input_tokens":5,"output_tokens":10,"total_tokens":15}}})"
            ) + "\n\n",
        };

        auto mc         = makeCodexCfg(baseUrl);
        mc.sendThinking = true;
        auto provider   = server::OpenAIProvider::create(mc);

        neograph::CompletionParams params;
        params.model    = "deepseek-v4-flash";
        params.messages = {
            {.role = "user", .content = "hi"}
        };

        std::vector<neograph::ChatStreamChunk> receivedChunks;
        auto onChunk = [&](const neograph::ChatStreamChunk& chunk) {
            receivedChunks.push_back(chunk);
        };

        try {
            auto result = co_await provider->invoke_format_data(params, onChunk);
            XX_TEST_EXPECT_EQ(result.message.content, "回答");
            XX_TEST_EXPECT_EQ(result.message.reasoning_content, "明文思考一明文思考二");
            // enc 照常捕获 (多轮回传不受影响)
            XX_TEST_EXPECT_TRUE(
                result.message.extra.contains(server::OpenAIProvider::kResponsesReasoningItemsKey)
            );
            XX_TEST_EXPECT_EQ(
                result.message.extra[server::OpenAIProvider::kResponsesReasoningItemsKey].size(),
                (size_t)1
            );
            // 不应有空文本 TYPE_THINKING (加密思考信号), 只允许明文思考增量与正文
            bool hasEmptyThinking = false;
            for (const auto& ch : receivedChunks) {
                if (ch.type == neograph::ChatStreamChunk::TYPE_THINKING && ch.data.empty()) {
                    hasEmptyThinking = true;
                }
            }
            XX_TEST_EXPECT_FALSE(hasEmptyThinking);
            // 明文思考增量正常原样转发
            bool hasPlainThinking = false;
            for (const auto& ch : receivedChunks) {
                if (ch.type == neograph::ChatStreamChunk::TYPE_THINKING && !ch.data.empty()) {
                    hasPlainThinking = true;
                }
            }
            XX_TEST_EXPECT_TRUE(hasPlainThinking);
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses encrypted signal deferred (visible text) failed: " << e.what()
                      << std::endl;
        }
    }

    // 2) 仅 added 带 enc 的网关形态: done 无 enc 字段, 回退检查已捕获项,
    //    思考信号仍应在 done 时机发出 (无可见思考文本时)
    {
        mock.sseChunks = {
            MockOpenAIServer::sseData(
                R"({"type":"response.output_item.added","item":{"id":"rs_added_only","type":"reasoning","status":"in_progress","encrypted_content":"enc_added_only"}})"
            ) + "\n\n",
            MockOpenAIServer::sseData(
                R"({"type":"response.output_item.done","item":{"id":"rs_added_only","type":"reasoning","status":"completed","summary":[]}})"
            ) + "\n\n",
            MockOpenAIServer::sseData(R"({"type":"response.output_text.delta","delta":"回答"})")
                + "\n\n",
            MockOpenAIServer::sseData(
                R"({"type":"response.completed","response":{"status":"completed","usage":{"input_tokens":5,"output_tokens":10,"total_tokens":15}}})"
            ) + "\n\n",
        };

        auto mc         = makeCodexCfg(baseUrl);
        mc.sendThinking = true;
        auto provider   = server::OpenAIProvider::create(mc);

        neograph::CompletionParams params;
        params.model    = "gpt-5-codex";
        params.messages = {
            {.role = "user", .content = "hi"}
        };

        std::vector<neograph::ChatStreamChunk> receivedChunks;
        auto onChunk = [&](const neograph::ChatStreamChunk& chunk) {
            receivedChunks.push_back(chunk);
        };

        try {
            auto result = co_await provider->invoke_format_data(params, onChunk);
            // enc 在 added 阶段捕获
            XX_TEST_EXPECT_TRUE(
                result.message.extra.contains(server::OpenAIProvider::kResponsesReasoningItemsKey)
            );
            XX_TEST_EXPECT_EQ(
                result.message.extra[server::OpenAIProvider::kResponsesReasoningItemsKey].size(),
                (size_t)1
            );
            // done 时回退判定有思考内容 → 发出空文本 TYPE_THINKING 信号
            bool hasEmptyThinking = false;
            for (const auto& ch : receivedChunks) {
                if (ch.type == neograph::ChatStreamChunk::TYPE_THINKING && ch.data.empty()) {
                    hasEmptyThinking = true;
                }
            }
            XX_TEST_EXPECT_TRUE(hasEmptyThinking);
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses encrypted signal deferred (added-only enc) failed: " << e.what()
                      << std::endl;
        }
    }
}

/// Responses API: sendThinking=true 但 requestReasoningSummary=false 时
/// (如 opencode-muse-spark / ConsoleGo 网关不支持 reasoning.summary_text include 变体,
///  需关闭避免 HTTP 400):
///   - 请求体不应包含 include 参数
///   - 不回传历史 reasoning item (summary 形式)
///   - extraConfig 显式指定 include 数组时可覆盖默认值
asio::awaitable<void>
    test_responses_request_reasoning_summary_disabled(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesNormal;

    // 1) requestReasoningSummary=false: 不请求摘要、不回传历史 reasoning
    {
        auto mc                    = makeCodexCfg(baseUrl);
        mc.sendThinking            = true;
        mc.requestReasoningSummary = false;
        auto provider              = server::OpenAIProvider::create(mc);

        neograph::CompletionParams params;
        params.model    = "gpt-5-codex";
        params.messages = {
            {.role = "assistant", .content = "上一个回答", .reasoning_content = "上一轮思考过程"},
            {.role = "user", .content = "追问"},
        };

        try {
            co_await provider->invoke(params, nullptr);
            auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
            XX_TEST_EXPECT_FALSE(sent.contains("include"));
            const auto& input = sent["input"];
            XX_TEST_EXPECT_TRUE(input.is_array());
            for (const auto& item : input) {
                if (item.is_object()) {
                    XX_TEST_EXPECT_FALSE(item.value("type", std::string{}) == "reasoning");
                }
            }
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses requestReasoningSummary=false failed: " << e.what()
                      << std::endl;
        }
    }

    // 2) extraConfig.include 显式覆盖默认 include (sendThinking 仍开启)
    {
        auto mc         = makeCodexCfg(baseUrl);
        mc.sendThinking = true;
        mc.extraConfig = utilxx_base::Json::parse(R"({"include":["reasoning.encrypted_content"]})");
        auto                       provider = server::OpenAIProvider::create(mc);
        neograph::CompletionParams params;
        params.model    = "gpt-5-codex";
        params.messages = {
            neograph::ChatMessage{.role = "user", .content = "hi"}
        };

        try {
            co_await provider->invoke(params, nullptr);
            auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
            XX_TEST_EXPECT_TRUE(sent.contains("include"));
            XX_TEST_EXPECT_TRUE(sent["include"].is_array());
            XX_TEST_EXPECT_EQ(sent["include"].size(), (size_t)1);
            XX_TEST_EXPECT_EQ(sent["include"][0].get<std::string>(), "reasoning.encrypted_content");
        } catch (const std::exception& e) {
            XX_TEST_FAILED++;
            TEST_FAIL << "responses extraConfig.include override failed: " << e.what() << std::endl;
        }
    }
}

/// Responses API: sendThinking=false 时不应请求 reasoning 摘要、也不回传历史 reasoning
asio::awaitable<void> test_responses_no_send_thinking(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesNormal;

    auto provider = server::OpenAIProvider::create(makeCodexCfg(baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-5-codex";
    params.messages = {
        {.role = "assistant", .content = "上一个回答", .reasoning_content = "上一轮思考过程"},
        {.role = "user", .content = "追问"},
    };

    try {
        co_await provider->invoke(params, nullptr);
        auto sent = utilxx_base::Json::parse(mock.lastRequestBody);
        XX_TEST_EXPECT_FALSE(sent.contains("include"));
        const auto& input = sent["input"];
        XX_TEST_EXPECT_TRUE(input.is_array());
        for (const auto& item : input) {
            if (item.is_object()) {
                XX_TEST_EXPECT_FALSE(item.value("type", std::string{}) == "reasoning");
            }
        }
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "responses no-send-thinking failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void>
    test_responses_non_streaming_tool_call(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesToolCall;

    auto provider = server::OpenAIProvider::create(makeCodexCfg(baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-5-codex";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Weather?"}
    };
    params.tools = {
        neograph::ChatTool{
                           .name        = "get_weather",
                           .description = "Get weather for a location",
                           .parameters  = agentxx::util::parseNeographJson(
                R"({"type":"object","properties":{"location":{"type":"string"}}})"
            )
        }
    };

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_FALSE(result.message.tool_calls.empty());
        if (!result.message.tool_calls.empty()) {
            XX_TEST_EXPECT_EQ(result.message.tool_calls[0].name, "get_weather");
            XX_TEST_EXPECT_EQ(result.message.tool_calls[0].id, "call_abc123");
            XX_TEST_EXPECT_TRUE(
                result.message.tool_calls[0].arguments.find("Tokyo") != std::string::npos
            );
        }
        XX_TEST_EXPECT_EQ(result.stop_reason, "tool_use");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "responses non-streaming tool call failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_responses_streaming(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesStreaming;
    mock.setDefaultResponsesSseChunks();

    auto provider = server::OpenAIProvider::create(makeCodexCfg(baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-5-codex";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Stream"}
    };

    std::string              accumulated;
    neograph::StreamCallback onChunk = [&](const std::string& chunk) {
        accumulated += chunk;
    };

    try {
        auto result = co_await provider->invoke(params, onChunk);
        XX_TEST_EXPECT_EQ(result.message.content, "Hello world");
        XX_TEST_EXPECT_EQ(result.message.reasoning_content, "deep thought");
        XX_TEST_EXPECT_EQ(accumulated, "Hello world");
        XX_TEST_EXPECT_EQ(result.usage.total_tokens, 8);
        XX_TEST_EXPECT_EQ(result.stop_reason, "end_turn");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "responses streaming failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_responses_streaming_tool_call(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesStreamingToolCall;
    mock.setDefaultResponsesToolCallSseChunks();

    auto provider = server::OpenAIProvider::create(makeCodexCfg(baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-5-codex";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "Weather?"}
    };
    params.tools = {
        neograph::ChatTool{
                           .name        = "get_weather",
                           .description = "Get weather for a location",
                           .parameters  = agentxx::util::parseNeographJson(
                R"({"type":"object","properties":{"location":{"type":"string"}}})"
            )
        }
    };

    std::string accumulated;
    try {
        auto result = co_await provider->invoke(
            params,
            neograph::StreamCallback{[&](const std::string& chunk) {
                accumulated += chunk;
            }}
        );
        XX_TEST_EXPECT_FALSE(result.message.tool_calls.empty());
        if (!result.message.tool_calls.empty()) {
            XX_TEST_EXPECT_EQ(result.message.tool_calls[0].name, "get_weather");
            XX_TEST_EXPECT_EQ(result.message.tool_calls[0].id, "call_abc123");
            XX_TEST_EXPECT_TRUE(
                result.message.tool_calls[0].arguments.find("Tokyo") != std::string::npos
            );
        }
        XX_TEST_EXPECT_EQ(result.stop_reason, "tool_use");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "responses streaming tool call failed: " << e.what() << std::endl;
    }
}

asio::awaitable<void> test_responses_rate_limit(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::RateLimit;

    auto provider = server::OpenAIProvider::create(makeCodexCfg(baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-5-codex";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    bool caught     = false;
    int  retryAfter = -2;
    try {
        co_await provider->invoke(params, nullptr);
    } catch (const neograph::RateLimitError& e) {
        caught     = true;
        retryAfter = e.retry_after_seconds();
    } catch (const std::exception& e) {
        TEST_INFO << "responses rate limit caught generic error: " << e.what() << std::endl;
    }
    XX_TEST_EXPECT_TRUE(caught);
    XX_TEST_EXPECT_EQ(retryAfter, 5);
}

asio::awaitable<void> test_responses_server_error(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ServerError;

    auto provider = server::OpenAIProvider::create(makeCodexCfg(baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-5-codex";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "err"}
    };

    bool caught = false;
    try {
        co_await provider->invoke(params, nullptr);
    } catch (const std::runtime_error& e) {
        caught = true;
        // extractApiError 应提取 error.message
        XX_TEST_EXPECT_TRUE(
            std::string(e.what()).find("Internal server error") != std::string::npos
        );
    } catch (...) {
    }
    XX_TEST_EXPECT_TRUE(caught);
}

// ---------------------------------------------------------------------------
// Integration tests — 畸形/非标准响应容错
// ---------------------------------------------------------------------------

/// 200 但 body 非 JSON (如网关返回 HTML 错误页): 应抛可读错误而不是 json 异常
asio::awaitable<void> test_invalid_json_response(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Raw;
    mock.rawStatus      = 200;
    mock.rawBody        = "<html><body>502 Bad Gateway</body></html>";
    mock.rawContentType = "text/html";

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    bool        caught = false;
    std::string errMsg;
    try {
        co_await provider->invoke(params, nullptr);
    } catch (const std::exception& e) {
        caught = true;
        errMsg = e.what();
    }
    XX_TEST_EXPECT_TRUE(caught);
    XX_TEST_EXPECT_TRUE(errMsg.find("invalid JSON") != std::string::npos);
}

/// 200 合法 JSON 但缺失 choices: 应抛可读错误
asio::awaitable<void> test_missing_choices_response(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Raw;
    mock.rawStatus      = 200;
    mock.rawBody        = R"({"id":"x","object":"chat.completion","data":[]})";
    mock.rawContentType = "application/json";

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    bool        caught = false;
    std::string errMsg;
    try {
        co_await provider->invoke(params, nullptr);
    } catch (const std::exception& e) {
        caught = true;
        errMsg = e.what();
    }
    XX_TEST_EXPECT_TRUE(caught);
    XX_TEST_EXPECT_TRUE(errMsg.find("choices") != std::string::npos);
}

/// 部分网关返回 201/202 等其它 2xx 状态码也应视为成功
asio::awaitable<void> test_non_200_2xx_accepted(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Raw;
    mock.rawStatus      = 201;
    mock.rawBody        = MockOpenAIServer{}.makeCompletionResponse("Created ok").dump();
    mock.rawContentType = "application/json";

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.message.content, "Created ok");
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "2xx (201) response should succeed: " << e.what() << std::endl;
    }
}

/// 错误 body 使用顶层 {"message": ...} (无 error 包裹) 时也应提取
asio::awaitable<void> test_error_top_level_message(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Raw;
    mock.rawStatus      = 500;
    mock.rawBody        = R"({"message":"upstream model overloaded"})";
    mock.rawContentType = "application/json";

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    bool        caught = false;
    std::string errMsg;
    try {
        co_await provider->invoke(params, nullptr);
    } catch (const std::exception& e) {
        caught = true;
        errMsg = e.what();
    }
    XX_TEST_EXPECT_TRUE(caught);
    XX_TEST_EXPECT_TRUE(errMsg.find("upstream model overloaded") != std::string::npos);
}

/// Responses API: 200 + status="failed" 应报错而不是静默返回空结果
asio::awaitable<void> test_responses_status_failed(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::ResponsesNormal;
    mock.customResponse = utilxx_base::Json::parse(
        R"({"id":"resp_failed","object":"response","status":"failed",
            "error":{"message":"content policy violation","code":"content_filter"}})"
    );

    auto provider = server::OpenAIProvider::create(makeCodexCfg(baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-5-codex";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    bool        caught = false;
    std::string errMsg;
    try {
        co_await provider->invoke(params, nullptr);
    } catch (const std::exception& e) {
        caught = true;
        errMsg = e.what();
    }
    XX_TEST_EXPECT_TRUE(caught);
    XX_TEST_EXPECT_TRUE(errMsg.find("content policy violation") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 测试入口
// ---------------------------------------------------------------------------

/// 直接单测 SSE 解析: 冒号后无空格 / 末尾无 "\n" 的行
void test_openai_sse_parsing_edge_cases() {
    using server::OpenAIProvider;

    // B2: "data:" 冒号后无单个空格也必须解析
    {
        std::string              buf = "data:{\"choices\":[{\"delta\":{\"content\":\"Hi\"}}]}\n\n";
        neograph::ChatCompletion completion;
        std::string              content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
        XX_TEST_EXPECT_EQ(content, "Hi");
    }

    // B3: 连接关闭时末尾未以 "\n" 结尾的行, finalFlush=true 时应补解析
    {
        std::string buf
            = "data: {\"choices\":[{\"delta\":{\"content\":\"End\"}}]}"; // 无 trailing \n
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            nullptr,
            /*finalFlush=*/false
        );
        XX_TEST_EXPECT_EQ(content, "");
        OpenAIProvider::processSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            nullptr,
            /*finalFlush=*/true
        );
        XX_TEST_EXPECT_EQ(content, "End");
    }
}

/// processSseBuffer 返回值: 仅当处理到 "data: [DONE]" 时为 true (流截断检测依据)
void test_openai_sse_done_flag() {
    using server::OpenAIProvider;

    // 普通数据行 → false
    {
        std::string              buf = "data: {\"choices\":[{\"delta\":{\"content\":\"Hi\"}}]}\n\n";
        neograph::ChatCompletion completion;
        std::string              content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        bool                              done
            = OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
        XX_TEST_EXPECT_FALSE(done);
        XX_TEST_EXPECT_EQ(content, "Hi");
    }

    // 含 [DONE] → true
    {
        std::string buf
            = "data: {\"choices\":[{\"delta\":{\"content\":\"Ok\"}}]}\n\ndata: [DONE]\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        bool                              done
            = OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
        XX_TEST_EXPECT_TRUE(done);
    }

    // [DONE] 无结尾换行, finalFlush 时也应识别
    {
        std::string                       buf = "data: [DONE]";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        bool                              done = OpenAIProvider::processSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            nullptr,
            /*finalFlush=*/true
        );
        XX_TEST_EXPECT_TRUE(done);
    }

    // [DONE] 行尾被网关附加空白时也应识别
    {
        std::string                       buf = "data: [DONE] \t\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        bool                              done
            = OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
        XX_TEST_EXPECT_TRUE(done);
    }
}

/// 缓存用量解析: 各网关回报"命中缓存的 prompt token"用的字段名不一致
/// - 覆盖 Chat Completions SSE / Responses SSE 两条流式路径的字段兼容
void test_usage_cached_tokens_parsing() {
    using server::OpenAIProvider;

    // Chat Completions SSE: 主流网关形态 prompt_tokens_details.cached_tokens
    // (实测 commandcode 网关同时给出 cache_read_input_tokens / cache_write_tokens, 其中一组恒为 0)
    {
        std::string buf
            = "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hi\"}}]}\n\n"
              "data: {\"id\":\"c1\",\"choices\":[],\"usage\":{\"prompt_tokens\":517,"
              "\"completion_tokens\":16,\"total_tokens\":533,\"prompt_tokens_details\":"
              "{\"audio_tokens\":0,\"cached_tokens\":512,\"cache_write_tokens\":0,"
              "\"cache_creation_input_tokens\":0,\"cache_read_input_tokens\":0}}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
        XX_TEST_EXPECT_EQ(completion.usage.prompt_tokens, 517);
        XX_TEST_EXPECT_EQ(completion.usage.cached_prompt_tokens, 512);
        const auto detail = agentxx::protocol::readUsageDetail(completion);
        XX_TEST_EXPECT_EQ(detail.cacheReadTokens, int64_t{512});
        XX_TEST_EXPECT_EQ(detail.cacheWriteTokens, int64_t{0});
    }

    // 同一对象里多组字段并存时取最大值 (不取"第一个出现的字段": 先出现的可能恒为 0)
    {
        std::string buf
            = "data: {\"usage\":{\"prompt_tokens\":1000,\"completion_tokens\":20,"
              "\"cache_read_input_tokens\":768,\"cache_creation_input_tokens\":128,"
              "\"prompt_tokens_details\":{\"cached_tokens\":0,\"cache_read_input_tokens\":400}}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
        XX_TEST_EXPECT_EQ(completion.usage.cached_prompt_tokens, 768);
        const auto detail = agentxx::protocol::readUsageDetail(completion);
        XX_TEST_EXPECT_EQ(detail.cacheReadTokens, int64_t{768});
        XX_TEST_EXPECT_EQ(detail.cacheWriteTokens, int64_t{128});
    }

    // DeepSeek 官方字段名 prompt_cache_hit_tokens (顶层), 且字符串数字应能解析
    {
        std::string buf = "data: {\"usage\":{\"prompt_tokens\":410,\"completion_tokens\":9,"
                          "\"total_tokens\":419,\"prompt_cache_hit_tokens\":\"384\","
                          "\"prompt_cache_miss_tokens\":26}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
        XX_TEST_EXPECT_EQ(completion.usage.cached_prompt_tokens, 384);
    }

    // Responses API SSE: input_tokens_details.cached_tokens (嵌套在 response.usage 里)
    {
        std::string buf
            = "data: {\"type\":\"response.completed\",\"response\":{\"id\":\"resp_x\","
              "\"status\":\"completed\",\"usage\":{\"input_tokens\":900,\"output_tokens\":30,"
              "\"total_tokens\":930,\"input_tokens_details\":{\"cached_tokens\":832}}}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processResponsesSseBuffer(
            buf,
            completion,
            content,
            thinking,
            tcMap,
            nullptr
        );
        XX_TEST_EXPECT_EQ(completion.usage.cached_prompt_tokens, 832);
        XX_TEST_EXPECT_EQ(
            agentxx::protocol::readUsageDetail(completion).cacheReadTokens,
            int64_t{832}
        );
    }

    // 离谱形态不抛异常: details 不是对象 / 缓存字段缺失 / 上游不上报缓存
    {
        std::string buf = "data: {\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":2,"
                          "\"prompt_tokens_details\":\"weird\"}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
        XX_TEST_EXPECT_EQ(completion.usage.cached_prompt_tokens, 0);
        XX_TEST_EXPECT_TRUE(agentxx::protocol::readUsageDetail(completion).empty());
    }

    {
        // 完全没有缓存信息: usage 照常解析, 缓存量保持 0 且不占用补充用量通道
        std::string buf = "data: {\"usage\":{\"prompt_tokens\":7,\"completion_tokens\":3,"
                          "\"total_tokens\":10}}\n\n";
        neograph::ChatCompletion          completion;
        std::string                       content, thinking;
        std::map<int, neograph::ToolCall> tcMap;
        OpenAIProvider::processSseBuffer(buf, completion, content, thinking, tcMap, nullptr);
        XX_TEST_EXPECT_EQ(completion.usage.prompt_tokens, 7);
        XX_TEST_EXPECT_EQ(completion.usage.cached_prompt_tokens, 0);
        XX_TEST_EXPECT_TRUE(agentxx::protocol::readUsageDetail(completion).empty());
    }
}

/// 非流式路径的缓存用量解析 (与流式路径同一套字段兼容规则)
asio::awaitable<void>
    test_non_streaming_usage_cached_tokens(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Normal;

    auto resp                              = mock.makeCompletionResponse("Hello", 2000, 40);
    resp["usage"]["prompt_tokens_details"] = {
        {"cached_tokens",      1792},
        {"cache_write_tokens", 0   }
    };
    mock.customResponse = resp;

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    try {
        auto result = co_await provider->invoke(params, nullptr);
        XX_TEST_EXPECT_EQ(result.usage.prompt_tokens, 2000);
        XX_TEST_EXPECT_EQ(result.usage.cached_prompt_tokens, 1792);
        XX_TEST_EXPECT_EQ(
            agentxx::protocol::readUsageDetail(result).cacheReadTokens,
            int64_t{1792}
        );
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "non-streaming cached usage failed: " << e.what() << std::endl;
    }
}

/// 流式路径的缓存用量解析 (末帧 usage 取自实测网关形状)
asio::awaitable<void> test_streaming_usage_cached_tokens(MockOpenAIServer& mock, uint16_t port) {
    std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode           = MockMode::Streaming;
    mock.sseChunks.clear();
    mock.sseChunks.push_back(MockOpenAIServer::sseData(
        R"({"id":"c1","choices":[{"index":0,"delta":{"role":"assistant","content":"Hello"}}]})"
    ));
    mock.sseChunks.push_back(MockOpenAIServer::sseData(
        R"({"id":"c1","choices":[],"usage":{"prompt_tokens":517,"completion_tokens":16,"total_tokens":533,"prompt_tokens_details":{"audio_tokens":0,"cached_tokens":512,"cache_write_tokens":0,"cache_creation_input_tokens":0,"cache_read_input_tokens":0,"text_tokens":0}}})"
    ));
    mock.sseChunks.push_back(MockOpenAIServer::sseDone());

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "hi"}
    };

    try {
        std::string accumulated;
        auto result = co_await provider->invoke(params, [&accumulated](const std::string& chunk) {
            accumulated += chunk;
        });
        XX_TEST_EXPECT_EQ(accumulated, "Hello");
        XX_TEST_EXPECT_EQ(result.usage.prompt_tokens, 517);
        XX_TEST_EXPECT_EQ(result.usage.cached_prompt_tokens, 512);
        XX_TEST_EXPECT_EQ(agentxx::protocol::readUsageDetail(result).cacheReadTokens, int64_t{512});
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "streaming cached usage failed: " << e.what() << std::endl;
    }
}

// ---------------------------------------------------------------------------
// 收尾判定 / 超时诊断 / 发送期限
// ---------------------------------------------------------------------------

/// 收尾宽限与发送期限的取值表 (纯函数, 不需服务端)
void test_stream_finish_grace_and_send_timeout_values() {
    using namespace std::chrono;
    // 收尾宽限 = max(10s, read_chunk_timeout/5), 并以 read_chunk_timeout 为上界
    XX_TEST_EXPECT_EQ(agentxx::protocol::streamFinishGraceTimeout(seconds{60}).count(), 12000LL);
    XX_TEST_EXPECT_EQ(agentxx::protocol::streamFinishGraceTimeout(seconds{100}).count(), 20000LL);
    XX_TEST_EXPECT_EQ(agentxx::protocol::streamFinishGraceTimeout(seconds{10}).count(), 10000LL);
    XX_TEST_EXPECT_EQ(agentxx::protocol::streamFinishGraceTimeout(seconds{3}).count(), 3000LL);
    XX_TEST_EXPECT_EQ(agentxx::protocol::streamFinishGraceTimeout(seconds{200}).count(), 40000LL);
    // 发送期限 = max(60s, ceil(body/16KiB) 秒)
    XX_TEST_EXPECT_EQ(agentxx::protocol::llmSendTimeout(0).count(), 60000LL);
    XX_TEST_EXPECT_EQ(agentxx::protocol::llmSendTimeout(1024 * 1024).count(), 64000LL);
    XX_TEST_EXPECT_EQ(agentxx::protocol::llmSendTimeout(16 * 1024 * 1024).count(), 1024000LL);
}

/// SSE 解析进度: 事件计数与结束原因原文 (供超时诊断与收尾判定)
void test_sse_progress_finish_reason_and_events() {
    std::string                       buf;
    neograph::ChatCompletion          completion;
    std::string                       fullContent;
    std::string                       fullThinking;
    std::map<int, neograph::ToolCall> tcMap;
    agentxx::protocol::StreamProgress progress;

    buf += MockOpenAIServer::sseData(
        R"({"choices":[{"index":0,"delta":{"role":"assistant","content":"hi"}}]})"
    );
    buf += MockOpenAIServer::sseData(
        R"({"choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]})"
    );
    buf += MockOpenAIServer::sseData(
        R"({"choices":[],"usage":{"prompt_tokens":1,"completion_tokens":2,"total_tokens":3}})"
    );

    const bool done = server::OpenAIProvider::processSseBuffer(
        buf,
        completion,
        fullContent,
        fullThinking,
        tcMap,
        nullptr,
        /*finalFlush=*/true,
        &progress
    );
    XX_TEST_EXPECT_FALSE(done); // 这组事件里没有 [DONE]
    XX_TEST_EXPECT_EQ(progress.events, size_t{3});
    XX_TEST_EXPECT_TRUE(progress.finishSeen);
    XX_TEST_EXPECT_EQ(progress.finishReason, std::string{"tool_calls"});
    XX_TEST_EXPECT_EQ(completion.stop_reason, std::string{"tool_use"});
}

/// "无有效输出"看门狗: 只有真正的输出才算进展, 保活心跳不刷新空闲计时
///
/// 背景: 块间超时按"这次读有没有返回字节"重置, 上游持续发 `: ping` 注释 /
/// 空 delta 事件时永远不到期 (实测卡十几分钟, 只能手动取消)。看门狗按有效输出计时,
/// 到期把下一次读的超时压到最短, 让既有的读超时机制关掉连接。
void test_stream_output_watchdog() {
    using namespace std::chrono;
    namespace proto = agentxx::protocol;

    // 上限关闭: 原样返回块间超时, 不判定到期
    {
        proto::StreamOutputWatchdog dogwatch;
        proto::StreamProgress        progress;
        progress.lastOutputAt = std::chrono::steady_clock::now() - seconds{30};
        XX_TEST_EXPECT_EQ(dogwatch.nextReadTimeout(progress, seconds{60}).count(), 60000LL);
        XX_TEST_EXPECT_FALSE(dogwatch.tripped(progress));
    }
    // 上限内: 取"剩余预算"与"块间超时"的较小者
    {
        proto::StreamOutputWatchdog dogwatch;
        dogwatch.limit       = seconds{100};
        dogwatch.logInterval = milliseconds{0}; // 测试里不打等待日志
        proto::StreamProgress progress;
        progress.lastOutputAt = std::chrono::steady_clock::now() - seconds{95};
        const auto next       = dogwatch.nextReadTimeout(progress, seconds{60});
        XX_TEST_EXPECT_TRUE(next.count() > 0 && next.count() <= 5000);
        XX_TEST_EXPECT_FALSE(dogwatch.tripped(progress));
    }
    // 到期: 压到 1 ms 让这次读立刻结束, 并判定为"无输出超时"
    {
        proto::StreamOutputWatchdog dogwatch;
        dogwatch.limit       = seconds{10};
        dogwatch.logInterval = milliseconds{0};
        proto::StreamProgress progress;
        progress.lastOutputAt = std::chrono::steady_clock::now() - seconds{11};
        XX_TEST_EXPECT_EQ(dogwatch.nextReadTimeout(progress, seconds{60}).count(), 1LL);
        XX_TEST_EXPECT_TRUE(dogwatch.tripped(progress));
    }
    // 解析器打点: 只有正文/思考/工具参数分片才刷新有效输出
    {
        proto::StreamProgress             progress;
        neograph::ChatCompletion          completion;
        std::string                       fullContent;
        std::string                       fullThinking;
        std::map<int, neograph::ToolCall> tcMap;
        // 人为把"上次有效输出"放到 2 分钟前
        progress.lastOutputAt = std::chrono::steady_clock::now() - seconds{120};
        const auto before     = progress.idleSinceOutput();

        // 心跳: SSE 注释行 + 空 delta 事件 (只算事件, 不算输出)
        std::string heartbeat
            = ": keep-alive\n\n"
              "data: {\"choices\":[{\"index\":0,\"delta\":{}}]}\n\n";
        server::OpenAIProvider::processSseBuffer(
            heartbeat,
            completion,
            fullContent,
            fullThinking,
            tcMap,
            nullptr,
            /*finalFlush=*/true,
            &progress
        );
        XX_TEST_EXPECT_EQ(progress.events, size_t{1});
        XX_TEST_EXPECT_TRUE(progress.idleSinceOutput() >= before);
        XX_TEST_EXPECT_TRUE(progress.idleSinceOutput() >= seconds{120});

        // 正文增量: 有效输出复位
        std::string content
            = "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hi\"}}]}\n\n";
        server::OpenAIProvider::processSseBuffer(
            content,
            completion,
            fullContent,
            fullThinking,
            tcMap,
            nullptr,
            /*finalFlush=*/true,
            &progress
        );
        XX_TEST_EXPECT_EQ(fullContent, std::string{"hi"});
        XX_TEST_EXPECT_TRUE(progress.idleSinceOutput() < seconds{5});

        // 工具参数分片: 长参数生成期间没有正文, 也必须算作有输出
        progress.lastOutputAt = std::chrono::steady_clock::now() - seconds{120};
        std::string toolArgs
            = "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":["
              "{\"index\":0,\"function\":{\"arguments\":\"{\\\"a\\\":1}\"}}]}}]}\n\n";
        server::OpenAIProvider::processSseBuffer(
            toolArgs,
            completion,
            fullContent,
            fullThinking,
            tcMap,
            nullptr,
            /*finalFlush=*/true,
            &progress
        );
        XX_TEST_EXPECT_EQ(tcMap[0].arguments, std::string{"{\"a\":1}"});
        XX_TEST_EXPECT_TRUE(progress.idleSinceOutput() < seconds{5});
    }
}

/// 已收到 finish_reason 但缺少 [DONE] 就结束: 按"已完整"收尾, 不能丢掉工具调用
asio::awaitable<void>
    test_streaming_finish_reason_without_done_accepted(MockOpenAIServer& mock, uint16_t port) {
    const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
    mock.mode                 = MockMode::Streaming;
    mock.sseChunks            = {
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"role":"assistant","content":null,"tool_calls":[{"index":0,"id":"call_done","function":{"name":"agentxx_filesystem_write","arguments":""}}]}}]})"
        ),
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"{\"path\":\"a.txt\"}"}}]}}]})"
        ),
        // 故意不包含 [DONE]: 模拟网关发了结束原因却不再发结束标记
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]})"
        ),
    };

    auto provider = server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl));

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "写文件"}
    };

    try {
        auto result = co_await provider->invoke(params, [](const std::string&) {});
        XX_TEST_EXPECT_EQ(result.stop_reason, std::string{"tool_use"});
        XX_TEST_EXPECT_FALSE(result.message.tool_calls.empty());
        if (!result.message.tool_calls.empty()) {
            XX_TEST_EXPECT_EQ(
                result.message.tool_calls[0].name,
                std::string{"agentxx_filesystem_write"}
            );
            XX_TEST_EXPECT_TRUE(
                result.message.tool_calls[0].arguments.find("a.txt") != std::string::npos
            );
        }
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "finish_reason without [DONE] must be accepted: " << e.what() << std::endl;
    }
}

/// 构造只写头部与 body、之后不关连接也不发数据的 SSE 响应 (body 由连接关闭定长)
std::string makeStallSseResponse(std::string_view sseEvents) {
    std::string resp = "HTTP/1.1 200 OK\r\n"
                       "Content-Type: text/event-stream\r\n"
                       "Cache-Control: no-cache\r\n"
                       "Connection: close\r\n"
                       "\r\n";
    resp += sseEvents;
    return resp;
}

/// 原始 TCP 的 SSE 服务端: 先写出 sseBody, 然后**保持连接不关也不发数据**
/// (模拟"上游在生成长工具参数期间一个字节都不发"), holdMs 之后关闭。
class StallSseServer {
public:

    std::thread       thread;
    uint16_t          boundPort = 0;
    std::atomic<bool> stopped{false};
    std::string       sseBody;      ///< 建连后先写出的完整 HTTP 响应
    int               holdMs = 5000; ///< 写完 sseBody 后保持静默的时长

    void start() {
        acceptor = std::make_unique<asio::ip::tcp::acceptor>(
            ioCtx,
            asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)
        );
        ep        = acceptor->local_endpoint();
        boundPort = ep.port();
        thread    = std::thread([this]() {
            while (!stopped.load()) {
                utilxx_base::AsioErrorCode ec;
                asio::ip::tcp::socket      sock(ioCtx);
                acceptor->accept(sock, ec);
                if (ec || stopped.load()) {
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

    asio::io_context                         ioCtx;
    std::unique_ptr<asio::ip::tcp::acceptor> acceptor;
    asio::ip::tcp::endpoint                  ep;

    void handleConn(asio::ip::tcp::socket& sock) {
        utilxx_base::AsioErrorCode ec;

        boost::beast::flat_buffer                                   buf;
        boost::beast::http::request<boost::beast::http::string_body> req;
        boost::beast::http::read(sock, buf, req, ec);
        if (ec) {
            return;
        }

        asio::write(sock, asio::buffer(sseBody), ec);
        // 静默保持: 不写数据也不关闭
        for (int waited = 0; waited < holdMs; waited += 20) {
            if (stopped.load()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        utilxx_base::AsioErrorCode ignore;
        sock.close(ignore);
    }
};

/// 已收到结束原因后上游保持静默: 收尾宽限到点即按完整收尾 (不报超时丢结果)
asio::awaitable<void> test_streaming_stall_after_finish_accepted() {
    StallSseServer srv;
    srv.sseBody = makeStallSseResponse(
        MockOpenAIServer::sseData(
            R"({"choices":[{"index":0,"delta":{"role":"assistant","content":"ok"}}]})"
        )
            + MockOpenAIServer::sseData(
                R"({"choices":[{"index":0,"delta":{},"finish_reason":"stop"}]})"
            )
    );
    srv.holdMs = 8000;
    srv.start();

    // read_chunk_timeout = 2s -> 收尾宽限也取 2s (远小于 holdMs)
    auto provider = server::OpenAIProvider::create(
        makeOaiCfg("sk-test", "http://127.0.0.1:" + std::to_string(srv.boundPort), 5, 2)
    );

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "长输出"}
    };

    const auto started = std::chrono::steady_clock::now();
    try {
        auto result = co_await provider->invoke(params, [](const std::string&) {});
        const auto elapsed = std::chrono::steady_clock::now() - started;
        XX_TEST_EXPECT_EQ(result.message.content, std::string{"ok"});
        XX_TEST_EXPECT_EQ(result.stop_reason, std::string{"end_turn"});
        // 宽限到点就收尾, 不等满 holdMs
        XX_TEST_EXPECT_TRUE(elapsed < std::chrono::seconds{6});
    } catch (const std::exception& e) {
        XX_TEST_FAILED++;
        TEST_FAIL << "stall after finish_reason must be accepted: " << e.what() << std::endl;
    }
    srv.stop();
}

/// 没有任何结束原因的静默: 仍按超时失败, 且错误文本带收包进度
asio::awaitable<void> test_streaming_stall_timeout_diagnostics() {
    StallSseServer srv;
    srv.sseBody = makeStallSseResponse(MockOpenAIServer::sseData(
        R"({"choices":[{"index":0,"delta":{"role":"assistant","content":"partial"}}]})"
    ));
    srv.holdMs = 6000;
    srv.start();

    auto provider = server::OpenAIProvider::create(
        makeOaiCfg("sk-test", "http://127.0.0.1:" + std::to_string(srv.boundPort), 5, 1)
    );

    neograph::CompletionParams params;
    params.model    = "gpt-4o-mini";
    params.messages = {
        neograph::ChatMessage{.role = "user", .content = "静默"}
    };

    bool        threw = false;
    std::string errMsg;
    try {
        co_await provider->invoke(params, [](const std::string&) {});
    } catch (const std::exception& e) {
        threw  = true;
        errMsg = e.what();
    }
    XX_TEST_EXPECT_TRUE(threw);
    XX_TEST_EXPECT_TRUE(errMsg.find("read-body timeout") != std::string::npos);
    XX_TEST_EXPECT_TRUE(errMsg.find("recv=") != std::string::npos);
    XX_TEST_EXPECT_TRUE(errMsg.find("events=") != std::string::npos);
    XX_TEST_EXPECT_TRUE(errMsg.find("idle=") != std::string::npos);
    XX_TEST_EXPECT_TRUE(errMsg.find("finish=none") != std::string::npos);
    srv.stop();
}

/// 非流式请求取消 (G-13): 取消令牌发出后请求立即结束, 不等慢响应或超时
asio::awaitable<void> test_non_streaming_cancel(MockOpenAIServer& mock, uint16_t port) {
    const std::string baseUrl = fmt::format("http://127.0.0.1:{}", port);
    auto              executor = co_await asio::this_coro::executor;

    // 运行中取消: 非流式请求阻塞在响应读取时取消, 应立即抛取消异常返回
    auto runCancelCase = [&](std::unique_ptr<server::OpenAIProvider> provider,
                             MockMode                                  mode) -> asio::awaitable<void> {
        mock.mode          = mode;
        mock.responseDelay = std::chrono::milliseconds(2000);

        auto                       token = std::make_shared<neograph::graph::CancelToken>();
        neograph::CompletionParams params;
        params.model        = "gpt-4o-mini";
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
    };

    // 1) Chat Completions 非流式
    co_await runCancelCase(
        server::OpenAIProvider::create(makeOaiCfg("sk-test", baseUrl)),
        MockMode::Normal
    );

    // 2) Responses API 非流式
    co_await runCancelCase(
        server::OpenAIProvider::create(makeCodexCfg(baseUrl)),
        MockMode::ResponsesNormal
    );

    co_return;
}

asio::awaitable<TestResult> run_openai_provider_tests() {
    g_openai_passed = 0;
    g_openai_failed = 0;

    // 单元测试 (不需要服务器)
    test_factory_and_name();
    test_fill_missing_tool_call_ids_unique();
    test_config_defaults();
    test_extra_body_with_custom_params();
    test_openai_sse_parsing_edge_cases();
    test_openai_sse_done_flag();
    test_openai_sse_malformed_types_tolerated();
    test_usage_cached_tokens_parsing();
    test_responses_sse_incomplete_done();
    // 收尾宽限 / 发送期限取值表 + SSE 进度统计
    test_stream_finish_grace_and_send_timeout_values();
    test_sse_progress_finish_reason_and_events();
    test_stream_output_watchdog();

    // ModelProviderRegistry::createProvider 测试
    test_create_provider_openai();
    test_create_provider_anthropic();
    test_create_provider_default_type();
    test_create_provider_codex();
    test_create_provider_openai_responses_flag();

    // Responses API SSE 解析单测
    test_responses_sse_parsing_edge_cases();

    // reasoning/thinking 解析的单元测试 (不需要服务器)
    test_parse_response_message_with_reasoning();
    test_parse_response_message_with_reasoning_field();
    test_parse_response_message_null_reasoning_field();
    test_parse_response_message_with_thinking_field();
    test_parse_response_message_without_reasoning();
    test_parse_response_message_null_reasoning();
    test_parse_response_message_reasoning_preferred_over_thinking();
    test_messages_to_json_with_reasoning();
    test_messages_to_json_without_reasoning();
    test_messages_to_json_reasoning_roundtrip();

    // 多模态消息 (image / audio / video) 的单元测试
    test_parse_data_url();
    test_media_format_from_mime();
    test_messages_to_json_multimodal();
    test_messages_to_json_multimodal_empty_content();
    test_messages_to_json_multimodal_roundtrip();

    // 请求体 messages / tools 数组: 直接构造与旧路径逐字节一致
    test_request_body_messages_json_matches_legacy_path();
    test_request_body_tools_json_matches_legacy_path();

    //  标签提取的单元测试 (不需要服务器)
    test_extract_think_tags_basic();
    test_extract_think_tags_no_tags();
    test_extract_think_tags_unclosed();
    test_extract_think_tags_multiple_blocks();
    test_extract_think_tags_empty_block();
    test_extract_think_tags_only_think();
    test_extract_think_tags_closed_then_unclosed();
    test_extract_think_tags_unclosed_direct();

    // Unit tests for XML 风格 <tool_call> 提取 (no server needed)
    test_extract_tool_calls_xml_in_content();
    test_extract_tool_calls_xml_with_args();
    test_extract_tool_calls_xml_bare_function();
    test_extract_tool_calls_xml_unclosed();
    test_extract_tool_calls_xml_case_insensitive();
    test_extract_tool_calls_xml_with_json_block();
    test_extract_tool_calls_xml_no_call_keeps_text();
    test_extract_tool_calls_xml_in_thinking();
    test_extract_tool_calls_xml_multiple();
    test_extract_tool_calls_xml_trailing_text();

    // 用 mock 服务器的集成测试
    uint16_t port = 0;
    auto     mock = startMockServer(port);
    if (!mock || port == 0) {
        TEST_FAIL << "Failed to start mock server" << std::endl;
        g_openai_failed++;
        co_return TestResult{g_openai_passed, g_openai_failed};
    }

    std::cout << "Mock OpenAI server on port " << port << std::endl;

    co_await test_non_streaming_completion(*mock, port);
    co_await test_non_streaming_cancel(*mock, port);
    co_await test_non_streaming_tool_call(*mock, port);
    co_await test_non_streaming_tool_call_missing_id(*mock, port);
    co_await test_streaming_tool_call_missing_id(*mock, port);
    co_await test_rate_limit_error(*mock, port);
    co_await test_server_error(*mock, port);
    co_await test_extra_body_passthrough(*mock, port);
    co_await test_per_call_extra_fields(*mock, port);
    co_await test_streaming_completion(*mock, port);
    // 缓存用量 (命中缓存读取量) 解析: 非流式与流式两条路径
    co_await test_non_streaming_usage_cached_tokens(*mock, port);
    co_await test_streaming_usage_cached_tokens(*mock, port);

    // OpenAI 兼容性增强测试
    co_await test_max_tokens_sent(*mock, port);
    co_await test_max_completion_tokens_sent(*mock, port);
    co_await test_stop_reason_mapping(*mock, port);
    co_await test_stop_reason_incomplete_and_missing(*mock, port);
    co_await test_custom_api_path(*mock, port);
    co_await test_send_temperature_disabled(*mock, port);
    co_await test_extra_headers_sent(*mock, port);
    co_await test_session_id_headers_sent(*mock, port);

    // 多模态消息体 (图片/音频/视频附件)
    co_await test_multimodal_body_chat_completions(*mock, port);
    co_await test_multimodal_body_responses(*mock, port);

    // 请求体文本路径与 DOM 路径逐字节一致 (含重名 extra_fields 的回退)
    co_await test_request_body_text_matches_dom_path(*mock, port);

    // Responses API (Codex) 测试
    co_await test_responses_non_streaming(*mock, port);
    co_await test_responses_reasoning_configurable(*mock, port);
    co_await test_responses_send_thinking(*mock, port);
    co_await test_responses_reasoning_text_passed_back_with_item(*mock, port);
    co_await test_responses_encrypted_thinking_capture_and_forward(*mock, port);
    co_await test_responses_reasoning_item_missing_summary_normalized(*mock, port);
    co_await test_responses_encrypted_signal_deferred_to_done(*mock, port);
    co_await test_responses_request_reasoning_summary_disabled(*mock, port);
    co_await test_responses_no_send_thinking(*mock, port);
    co_await test_responses_non_streaming_tool_call(*mock, port);
    co_await test_responses_streaming(*mock, port);
    co_await test_responses_streaming_tool_call(*mock, port);
    co_await test_responses_rate_limit(*mock, port);
    co_await test_responses_server_error(*mock, port);

    // 畸形/非标准响应容错测试
    co_await test_invalid_json_response(*mock, port);
    co_await test_missing_choices_response(*mock, port);
    co_await test_non_200_2xx_accepted(*mock, port);
    co_await test_error_top_level_message(*mock, port);
    co_await test_responses_status_failed(*mock, port);

    // reasoning / thinking 内容测试
    co_await test_non_streaming_reasoning_content(*mock, port);
    co_await test_non_streaming_thinking_field(*mock, port);
    co_await test_non_streaming_reasoning_at_choice_level(*mock, port);
    co_await test_non_streaming_thinking_at_choice_level(*mock, port);
    co_await test_streaming_reasoning_content(*mock, port);
    co_await test_streaming_thinking_field_compat(*mock, port);
    co_await test_streaming_reasoning_field_compat(*mock, port);
    co_await test_streaming_reasoning_with_null_skips(*mock, port);
    co_await test_streaming_reasoning_preferred_over_thinking(*mock, port);
    co_await test_streaming_reasoning_only_no_content(*mock, port);
    co_await test_streaming_malformed_chunk_skipped(*mock, port);
    co_await test_streaming_missing_done_throws(*mock, port);

    // 收尾判定 / 超时诊断 (长工具参数生成期间的静默)
    co_await test_streaming_finish_reason_without_done_accepted(*mock, port);
    co_await test_streaming_stall_after_finish_accepted();
    co_await test_streaming_stall_timeout_diagnostics();

    // <think> 标签相关测试
    co_await test_non_streaming_think_tags_in_content(*mock, port);
    co_await test_non_streaming_think_tags_prefer_reasoning_field(*mock, port);
    co_await test_streaming_think_tags_split_across_chunks(*mock, port);

    // sendThinking 配置测试
    co_await test_sendthinking_false_strips_reasoning(*mock, port);
    co_await test_sendthinking_true_preserves_reasoning(*mock, port);
    co_await test_sendthinking_no_reasoning_has_no_effect(*mock, port);

    // 真实流式的增量校验
    test_true_streaming_incremental(port);
    test_stream_idle_timeout_end_to_end();

    // 超时测试
    test_send_timeout_calculation();
    test_connect_timeout();
    test_read_timeout_streaming();
    test_streaming_abort_after_done_ignored();

    mock->server->stop();
    mock->thread.join();

    co_return TestResult{g_openai_passed, g_openai_failed};
}

} // namespace test
} // namespace agentxx
