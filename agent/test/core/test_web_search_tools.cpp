#include "agentxx-test/core/test_web_search_tools.h"
#include "agentxx/agent/context.h"
#include <neograph/types.h>
// 原 lib 内置工具已迁移至 agentxx_websearch 插件 (同名同行为); 测试直测
// 插件同一实现 (websearch_impl.h), 保证插件行为与测试覆盖一致
#include "agentxx_websearch/websearch_impl.h"
#include "utilxx/http_client.h"
#include "utilxx/http_server.h"
#include <asio/awaitable.hpp>
#include <asio/redirect_error.hpp>
#include <asio/use_awaitable.hpp>
#include <boost/beast/http.hpp>
#include <chrono>
#include <expected>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

/// 本模块的网络注入: 用 HttpClient + 局部 io_context 同步驱动 (测试里没有主程序
/// `<应用名>.net` 表; 服务端跑在另一个线程, 不会互锁)
namespace {
agentxx_websearch_plugin::HttpResult
    localHttpExecute(const agentxx_websearch_plugin::HttpRequestSpec& spec) {
    using namespace agentxx_websearch_plugin;
    HttpResult out;

    utilxx::HeaderMap headers;
    try {
        auto parsed = utilxx_base::Json::parse(spec.headersJson);
        if (parsed.is_object()) {
            for (const auto& [k, v] : parsed.items()) {
                if (v.is_string()) {
                    headers.set(k, v.get<std::string>());
                }
            }
        }
    } catch (...) {
    }
    utilxx::HttpClient::RequestConfig config;
    const auto timeout           = std::chrono::seconds{spec.timeoutSeconds > 0 ? spec.timeoutSeconds
                                                                              : 30};
    config.connectTimeout        = timeout;
    config.readChunkTimeout      = timeout;

    asio::io_context io;

    if (spec.format == "markdown") {
        std::expected<std::string, std::string> result;
        auto operation = utilxx::HttpClient::fetchMarkdown(spec.url, headers, config);
        asio::co_spawn(
            io,
            [&result, w = std::move(operation)]() mutable -> asio::awaitable<void> {
                result = co_await std::move(w);
            },
            asio::detached
        );
        io.run();
        if (!result.has_value()) {
            out.error = result.error();
            return out;
        }
        out.ok     = true;
        out.status = 200;
        out.body   = std::move(*result);
        return out;
    }

    std::expected<utilxx::HttpResponse, std::string> response
        = std::unexpected{std::string{"not started"}};
    if (!spec.jsonBody.empty() || spec.method == "POST") {
        utilxx_base::Json body = utilxx_base::Json::object();
        if (!spec.jsonBody.empty()) {
            try {
                body = utilxx_base::Json::parse(spec.jsonBody);
            } catch (...) {
                body = utilxx_base::Json::object();
            }
        }
        auto operation = utilxx::HttpClient::postAsync(spec.url, body, headers, config);
        asio::co_spawn(
            io,
            [&response, w = std::move(operation)]() mutable -> asio::awaitable<void> {
                response = co_await std::move(w);
            },
            asio::detached
        );
        io.run();
    } else {
        auto operation = utilxx::HttpClient::getAsync(spec.url, headers, config);
        asio::co_spawn(
            io,
            [&response, w = std::move(operation)]() mutable -> asio::awaitable<void> {
                response = co_await std::move(w);
            },
            asio::detached
        );
        io.run();
    }

    if (!response.has_value()) {
        out.error = response.error();
        return out;
    }
    out.ok     = true;
    out.status = response->status;
    out.body   = response->body;
    return out;
}
} // namespace

/// web 工具通用参数集 (与插件入口 schema 一致): url/query + timeout/header
namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_ws_passed = 0;
int g_ws_failed = 0;
} // namespace

static neograph::json webToolParams(const char* queryKey, const char* timeoutDesc) {
    return neograph::json{
        {"type",       "object"                         },
        {"properties",
         {
             {queryKey,
              {
                  {"type", "string"},
                  {"description", "Absolute HTTP/HTTPS URL to fetch."},
              }},
             {"format",
              {
                  {"type", "string"},
                  {"enum", neograph::json::array({"markdown", "raw"})},
                  {"description", "Default `markdown`."},
              }},
             {"timeout", {{"type", "number"}, {"description", timeoutDesc}}},
             {"header",
              {{"type", "object"}, {"description", "Custom HTTP request headers to send."}}},
         }                                              },
        {"required",   neograph::json::array({queryKey})},
    };
}

namespace agentxx {
namespace tools {

/// 测试适配: 原工具类的同名薄包装 (构造签名保持不变; 执行体改为同步, 网络注入
/// 本地实现 [localHttpExecute])

/// WebSearchTool: api url 路径 (convertHtml2markdown 控制输出格式)
struct WebSearchTool {
    std::string searchApiUrl;
    bool        convertHtml2markdown = true;

    WebSearchTool(std::string_view url, bool conv, std::weak_ptr<agentxx::agent::AgentContext>) :
        searchApiUrl(url),
        convertHtml2markdown(conv) {}

    static neograph::ChatTool searchDefinition() {
        return {
            "agentxx_web_search",
            "Perform a web search. Returns a markdown-formatted list of results.",
            // schema 结构与 lib prompt 条目一致: required 含 query
            neograph::json{
                           {"type", "object"},
                           {"properties",
                 {
                     {"query", {{"type", "string"}, {"description", "The search query."}}},
                     {"timeout", {{"type", "number"}, {"description", "Default `15` seconds."}}},
                     {"header",
                      {{"type", "object"}, {"description", "Custom HTTP request headers."}}},
                 }},
                           {"required", neograph::json::array({"query"})},
                           }
        };
    }

    neograph::ChatTool get_definition() const {
        return searchDefinition();
    }

    std::string execute(const utilxx_base::Json& args) const {
        return agentxx_websearch_plugin::webSearchExecute(
            &localHttpExecute,
            args,
            searchApiUrl,
            convertHtml2markdown
        );
    }
};

struct WebFetchUrlTool {
    explicit WebFetchUrlTool(std::weak_ptr<agentxx::agent::AgentContext>) {}

    neograph::ChatTool get_definition() const {
        return {
            "agentxx_web_fetch",
            "Perform an HTTP GET request and return the response.\n"
            "With `format` = `markdown` (default) the page is converted to Markdown; "
            "with `format` = `raw` the raw response body is returned.",
            webToolParams("url", "Default `30` seconds. Request timeout in seconds.")
        };
    }

    std::string execute(const utilxx_base::Json& args) const {
        return agentxx_websearch_plugin::webFetchExecute(&localHttpExecute, args);
    }
};

/// 模型搜索路径薄包装 (构造取最小配置集; schema 与 API 版一致)
struct ModelWebSearchTool {
    explicit ModelWebSearchTool(const agentxx_websearch_plugin::ModelSearchConfig& cfg) :
        modelCfg(cfg) {}

    neograph::ChatTool get_definition() const {
        return {
            "agentxx_web_search",
            "Perform a web search. Returns a markdown-formatted list of results.",
            neograph::json{
                           {"type", "object"},
                           {"properties",
                 {
                     {"query", {{"type", "string"}, {"description", "The search query string."}}},
                     {"timeout", {{"type", "number"}, {"description", "Default `60` seconds."}}},
                     {"header",
                      {{"type", "object"}, {"description", "Custom HTTP request headers to send."}}
                     },
                 }},
                           {"required", neograph::json::array({"query"})},
                           }
        };
    }

    std::string execute(const utilxx_base::Json& args) const {
        return agentxx_websearch_plugin::modelWebSearchExecute(&localHttpExecute, args, modelCfg);
    }

private:

    agentxx_websearch_plugin::ModelSearchConfig modelCfg;
};

} // namespace tools
} // namespace agentxx

namespace agentxx {
namespace test {

/// 工具参数 timeout 解析: 缺失 / 非正数 / 非法字符串都用调用方默认值
asio::awaitable<void>
    test_web_search_timeout_arg_parse(std::weak_ptr<agentxx::agent::AgentContext>) {
    using agentxx_websearch_plugin::detail::parseTimeoutArg;
    const auto empty = utilxx_base::Json::object();
    bool       ok    = parseTimeoutArg(empty, 0) == 0 && parseTimeoutArg(empty, 20) == 20;
    auto       args  = utilxx_base::Json::object();
    args["timeout"]  = -1;
    ok               = ok && parseTimeoutArg(args, 20) == 20;
    args["timeout"]  = 0;
    ok               = ok && parseTimeoutArg(args, 20) == 20;
    args["timeout"]  = 7;
    ok               = ok && parseTimeoutArg(args, 20) == 7;
    args["timeout"]  = "9";
    ok               = ok && parseTimeoutArg(args, 20) == 9;
    args["timeout"]  = "bad";
    ok               = ok && parseTimeoutArg(args, 20) == 20;
    args["timeout"]  = true;
    ok               = ok && parseTimeoutArg(args, 20) == 20;
    if (ok) {
        g_ws_passed++;
        TEST_PASS << "parseTimeoutArg uses default for missing/invalid/non-positive"
                  << std::endl;
    } else {
        g_ws_failed++;
        TEST_FAIL << "parseTimeoutArg returned unexpected value" << std::endl;
    }
    co_return;
}

/// 模型搜索: 未传 timeout 时沿用配置的读块超时, 传了才覆盖; base_url 末尾 '/' 不叠双斜线;
/// 响应缺 choices / 空 choices / 缺 message content 按错误返回
asio::awaitable<void>
    test_web_search_model_timeout_and_response_validation(std::weak_ptr<agentxx::agent::AgentContext>) {
    using namespace agentxx_websearch_plugin;
    ModelSearchConfig cfg;
    cfg.baseUrl                 = "https://example.com/v1/";
    cfg.apiKey                  = "k";
    cfg.modelName               = "m";
    cfg.readChunkTimeoutSeconds = 77;
    HttpRequestSpec last;
    HttpFn          http = [&last](const HttpRequestSpec& spec) {
        last              = spec;
        HttpResult result;
        result.ok         = true;
        result.status     = 200;
        result.body       = R"({"choices":[{"message":{"content":"found"}}]})";
        return result;
    };
    const auto content = modelWebSearchExecute(http, utilxx_base::Json{{"query", "q"}}, cfg);
    bool       ok      = content == "found";
    ok                 = ok && last.url == "https://example.com/v1/chat/completions";
    ok                 = ok && last.timeoutSeconds == 77;
    (void)modelWebSearchExecute(http, utilxx_base::Json{{"query", "q"}, {"timeout", 12}}, cfg);
    ok = ok && last.timeoutSeconds == 12;
    (void)modelWebSearchExecute(http, utilxx_base::Json{{"query", "q"}, {"timeout", -3}}, cfg);
    ok = ok && last.timeoutSeconds == 77;

    const char* badBodies[] = {R"({})", R"({"choices":[]})", R"({"choices":[{}]})"};
    for (const char* body : badBodies) {
        HttpFn badHttp = [body](const HttpRequestSpec&) {
            HttpResult result;
            result.ok     = true;
            result.status = 200;
            result.body   = body;
            return result;
        };
        bool threw = false;
        try {
            (void)modelWebSearchExecute(badHttp, utilxx_base::Json{{"query", "q"}}, cfg);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        ok = ok && threw;
    }
    if (ok) {
        g_ws_passed++;
        TEST_PASS << "modelWebSearchExecute keeps config timeout and rejects bad responses"
                  << std::endl;
    } else {
        g_ws_failed++;
        TEST_FAIL << "modelWebSearchExecute timeout/response check failed" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_web_search_get_definition(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool
        = agentxx::tools::WebSearchTool{"https://example.com/search?q={}", false, agentContext};
    auto def = tool.get_definition();
    if (def.name == "agentxx_web_search") {
        g_ws_passed++;
        TEST_PASS << "WebSearchTool::get_definition() name correct" << std::endl;
    } else {
        g_ws_failed++;
        TEST_FAIL << "WebSearchTool::get_definition() name incorrect" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_web_search_empty_query(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool
        = agentxx::tools::WebSearchTool{"https://example.com/search?q={}", false, agentContext};
    auto args = utilxx_base::Json{
        {"query", ""}
    };
    bool threw = false;
    try {
        (void)tool.execute(args);
    } catch (const std::invalid_argument& e) {
        threw = true;
        if (std::string_view{e.what()}.find("`query` is empty") == std::string::npos) {
            TEST_FAIL << "unexpected message: " << e.what() << std::endl;
        }
    }
    if (threw) {
        g_ws_passed++;
        TEST_PASS << "WebSearchTool throws for empty query" << std::endl;
    } else {
        g_ws_failed++;
        TEST_FAIL << "WebSearchTool should throw for empty query" << std::endl;
    }
    co_return;
}

asio::awaitable<void> test_web_search_definition_has_required_query(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto tool
        = agentxx::tools::WebSearchTool{"https://example.com/search?q={}", false, agentContext};
    auto  def    = tool.get_definition();
    auto& params = def.parameters;
    if (params.is_object() && params.contains("required") && params["required"].is_array()) {
        auto required = params["required"];
        bool hasQuery = false;
        for (const auto& item : required) {
            if (item.is_string() && item.get<std::string>() == "query") {
                hasQuery = true;
                break;
            }
        }
        if (hasQuery) {
            g_ws_passed++;
            TEST_PASS << "WebSearchTool definition has 'query' as required param" << std::endl;
        } else {
            g_ws_failed++;
            TEST_FAIL << "WebSearchTool definition missing 'query' in required" << std::endl;
        }
    } else {
        g_ws_failed++;
        TEST_FAIL << "WebSearchTool definition has no required params" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_web_fetch_url_get_definition(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::WebFetchUrlTool{agentContext};
    auto def  = tool.get_definition();
    if (def.name == "agentxx_web_fetch") {
        g_ws_passed++;
        TEST_PASS << "WebFetchUrlTool::get_definition() name correct" << std::endl;
    } else {
        g_ws_failed++;
        TEST_FAIL << "WebFetchUrlTool::get_definition() name incorrect" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_web_fetch_url_empty_url(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::WebFetchUrlTool{agentContext};
    auto args = utilxx_base::Json{
        {"url", ""}
    };
    bool threw = false;
    try {
        (void)tool.execute(args);
    } catch (const std::invalid_argument& e) {
        threw = true;
        if (std::string_view{e.what()}.find("`url` is empty") == std::string::npos) {
            TEST_FAIL << "unexpected message: " << e.what() << std::endl;
        }
    }
    if (threw) {
        g_ws_passed++;
        TEST_PASS << "WebFetchUrlTool throws for empty url" << std::endl;
    } else {
        g_ws_failed++;
        TEST_FAIL << "WebFetchUrlTool should throw for empty url" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_web_fetch_url_default_timeout(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto  tool   = agentxx::tools::WebFetchUrlTool{agentContext};
    auto  def    = tool.get_definition();
    auto& params = def.parameters;
    if (params.is_object() && params.contains("properties") && params["properties"].is_object()) {
        auto props = params["properties"];
        if (props.contains("timeout") && props["timeout"].is_object()) {
            g_ws_passed++;
            TEST_PASS << "WebFetchUrlTool definition has timeout parameter" << std::endl;
        } else {
            g_ws_failed++;
            TEST_FAIL << "WebFetchUrlTool definition missing timeout parameter" << std::endl;
        }
    }
    co_return;
}

asio::awaitable<void>
    test_web_fetch_format_param(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto  tool   = agentxx::tools::WebFetchUrlTool{agentContext};
    auto  def    = tool.get_definition();
    auto& params = def.parameters;
    if (params.is_object() && params.contains("properties") && params["properties"].is_object()
        && params["properties"].contains("format")) {
        g_ws_passed++;
        TEST_PASS << "WebFetchUrlTool definition has format parameter" << std::endl;
    } else {
        g_ws_failed++;
        TEST_FAIL << "WebFetchUrlTool definition missing format parameter" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_web_fetch_invalid_format(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    auto tool = agentxx::tools::WebFetchUrlTool{agentContext};
    // 非法 `format` 在发起请求前就应报参数错误
    auto args = utilxx_base::Json{
        {"url",    "http://127.0.0.1:1/never"},
        {"format", "html"                    },
    };
    bool threw = false;
    try {
        (void)tool.execute(args);
    } catch (const std::invalid_argument& e) {
        threw = true;
        if (std::string_view{e.what()}.find("`format`") == std::string::npos) {
            TEST_FAIL << "unexpected message: " << e.what() << std::endl;
        }
    }
    if (threw) {
        g_ws_passed++;
        TEST_PASS << "WebFetchUrlTool throws for invalid format" << std::endl;
    } else {
        g_ws_failed++;
        TEST_FAIL << "WebFetchUrlTool should throw for invalid format" << std::endl;
    }
    co_return;
}

asio::awaitable<void> test_web_fetch_url_description_mentions_markdown(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto tool = agentxx::tools::WebFetchUrlTool{agentContext};
    auto def  = tool.get_definition();
    if (def.description.find("markdown") != std::string::npos
        || def.description.find("Markdown") != std::string::npos) {
        g_ws_passed++;
        TEST_PASS << "WebFetchUrlTool description mentions markdown" << std::endl;
    } else {
        g_ws_failed++;
        TEST_FAIL << "WebFetchUrlTool description should mention markdown" << std::endl;
    }
    co_return;
}

asio::awaitable<void>
    test_web_search_convert_html2markdown(std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) {
    auto tool
        = agentxx::tools::WebSearchTool{"https://example.com/search?q={}", true, agentContext};
    auto def = tool.get_definition();
    if (def.name == "agentxx_web_search") {
        g_ws_passed++;
        TEST_PASS << "WebSearchTool with convertHtml2markdown=true created "
                     "successfully"
                  << std::endl;
    } else {
        g_ws_failed++;
        TEST_FAIL << "WebSearchTool with convertHtml2markdown=true failed" << std::endl;
    }
    co_return;
}

/// 判断 tool 定义中是否包含指定参数
static bool definitionHasArg(const neograph::ChatTool& def, std::string_view argName) {
    const auto& params = def.parameters;
    if (!params.is_object() || !params.contains("properties")
        || !params["properties"].is_object()) {
        return false;
    }
    const auto props = params["properties"];
    return props.contains(std::string(argName));
}

/// 所有 web tool 的定义都应统一包含 `timeout` 与 `header` 参数
asio::awaitable<void> test_web_tools_definition_timeout_header(
    std::weak_ptr<agentxx::agent::AgentContext> agentContext
) {
    auto checkTool = [](std::string_view name, const neograph::ChatTool& def) {
        bool ok = definitionHasArg(def, "timeout") && definitionHasArg(def, "header");
        if (ok) {
            g_ws_passed++;
            TEST_PASS << name << " definition has timeout & header params" << std::endl;
        } else {
            g_ws_failed++;
            TEST_FAIL << name << " definition missing timeout/header params" << std::endl;
        }
    };

    {
        auto tool
            = agentxx::tools::WebSearchTool{"https://example.com/search?q={}", false, agentContext};
        checkTool("WebSearchTool", tool.get_definition());
    }
    {
        auto tool = agentxx::tools::WebFetchUrlTool{agentContext};
        checkTool("WebFetchUrlTool", tool.get_definition());
    }
    {
        // 测试适配: ModelWebSearchTool 同名薄包装 (空 ModelConfig 仅验证 schema)
        agentxx_websearch_plugin::ModelSearchConfig emptyCfg{};
        auto tool = agentxx::tools::ModelWebSearchTool{emptyCfg};
        checkTool("ModelWebSearchTool", tool.get_definition());
    }
    co_return;
}

/// 本地 HTTP 服务器验证 `header` 参数实际发送到了请求中
asio::awaitable<void>
    test_web_tools_header_parameter(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    using Server = utilxx::HttpServer;
    Server server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    // 回显收到的 X-Test-Header 请求头
    server.router().add(
        "/echo-header",
        0,
        std::make_shared<Server::Handler>(
            [](Server::Request& req, Server::Response& resp, std::string_view
            ) -> asio::awaitable<void> {
                resp.result(boost::beast::http::status::ok);
                resp.set(boost::beast::http::field::content_type, "text/plain");
                boost::beast::string_view v = req.base()["X-Test-Header"];
                resp.body()                 = v.empty() ? std::string{} : std::string(v);
                resp.prepare_payload();
                co_return;
            }
        )
    );
    // 固定返回非空内容, 用于仅验证 timeout 参数被接受 (不依赖 header 回显)
    server.router().add(
        "/hello",
        0,
        std::make_shared<Server::Handler>(
            [](Server::Request&, Server::Response& resp, std::string_view
            ) -> asio::awaitable<void> {
                resp.result(boost::beast::http::status::ok);
                resp.set(boost::beast::http::field::content_type, "text/plain");
                resp.body() = "hello world";
                resp.prepare_payload();
                co_return;
            }
        )
    );
    std::thread serverThread([&server]() {
        server.start();
    });
    uint16_t    port = 0;
    for (int i = 0; i < 100; ++i) {
        port = server.port();
        if (port != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (port == 0) {
        g_ws_failed++;
        TEST_FAIL << "web tools header test: server failed to start" << std::endl;
        server.stop();
        serverThread.join();
        co_return;
    }
    const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);

    // WebFetchUrlTool: header 参数 (JSON 对象格式)
    {
        auto tool = agentxx::tools::WebFetchUrlTool{agentContext};
        auto args = utilxx_base::Json{
            {"url",    baseUrl + "/echo-header"                                      },
            {"header", utilxx_base::Json{{"X-Test-Header", "fetch-url-header-value"}}},
        };
        auto result = tool.execute(args);
        if (result.find("fetch-url-header-value") != std::string::npos) {
            g_ws_passed++;
            TEST_PASS << "WebFetchUrlTool sends custom header" << std::endl;
        } else {
            g_ws_failed++;
            TEST_FAIL << "WebFetchUrlTool header not received, got: " << result << std::endl;
        }
    }
    // WebFetchUrlTool (`format` = markdown): header 参数
    {
        auto tool = agentxx::tools::WebFetchUrlTool{agentContext};
        auto args = utilxx_base::Json{
            {"url",    baseUrl + "/echo-header"                                     },
            {"format", "markdown"                                                   },
            {"header", utilxx_base::Json{{"X-Test-Header", "fetch-md-header-value"}}},
        };
        auto result = tool.execute(args);
        if (result.find("fetch-md-header-value") != std::string::npos) {
            g_ws_passed++;
            TEST_PASS << "WebFetchUrlTool (markdown) sends custom header" << std::endl;
        } else {
            g_ws_failed++;
            TEST_FAIL << "WebFetchUrlTool (markdown) header not received, got: " << result
                      << std::endl;
        }
    }
    // WebSearchTool (原始 body 路径): header 参数 + timeout 参数
    {
        auto tool
            = agentxx::tools::WebSearchTool{baseUrl + "/echo-header?q={}", false, agentContext};
        auto args = utilxx_base::Json{
            {"query",   "test"                                                         },
            {"timeout", 10                                                             },
            {"header",  utilxx_base::Json{{"X-Test-Header", "search-raw-header-value"}}},
        };
        auto result = tool.execute(args);
        if (result.find("search-raw-header-value") != std::string::npos) {
            g_ws_passed++;
            TEST_PASS << "WebSearchTool(raw) sends custom header & accepts timeout" << std::endl;
        } else {
            g_ws_failed++;
            TEST_FAIL << "WebSearchTool(raw) header not received, got: " << result << std::endl;
        }
    }
    // WebSearchTool (markdown 路径): header 参数 + timeout 参数
    {
        auto tool
            = agentxx::tools::WebSearchTool{baseUrl + "/echo-header?q={}", true, agentContext};
        auto args = utilxx_base::Json{
            {"query",   "test"                                                        },
            {"timeout", 10                                                            },
            {"header",  utilxx_base::Json{{"X-Test-Header", "search-md-header-value"}}},
        };
        auto result = tool.execute(args);
        if (result.find("search-md-header-value") != std::string::npos) {
            g_ws_passed++;
            TEST_PASS << "WebSearchTool(markdown) sends custom header & accepts timeout"
                      << std::endl;
        } else {
            g_ws_failed++;
            TEST_FAIL << "WebSearchTool(markdown) header not received, got: " << result
                      << std::endl;
        }
    }
    // timeout 参数被接受 (正常服务器不应报错)
    {
        auto tool = agentxx::tools::WebFetchUrlTool{agentContext};
        auto args = utilxx_base::Json{
            {"url",     baseUrl + "/hello"},
            {"timeout", 5                 },
        };
        auto result = tool.execute(args);
        if (result.find("\"error\"") == std::string::npos) {
            g_ws_passed++;
            TEST_PASS << "WebFetchUrlTool accepts timeout param" << std::endl;
        } else {
            g_ws_failed++;
            TEST_FAIL << "WebFetchUrlTool timeout param failed, got: " << result << std::endl;
        }
    }

    server.stop();
    serverThread.join();
    co_return;
}

asio::awaitable<TestResult>
    run_web_search_tools_tests(std::weak_ptr<agentxx::agent::AgentContext> agentContext) {
    g_ws_passed = 0;
    g_ws_failed = 0;

    auto run = [agentContext](auto testFn) -> asio::awaitable<void> {
        try {
            co_await testFn(agentContext);
        } catch (const std::exception& e) {
            g_ws_failed++;
            TEST_FAIL << "Exception in test: " << e.what() << std::endl;
        }
    };

    co_await run(test_web_search_timeout_arg_parse);
    co_await run(test_web_search_model_timeout_and_response_validation);
    co_await run(test_web_search_get_definition);
    co_await run(test_web_search_empty_query);
    co_await run(test_web_search_definition_has_required_query);
    co_await run(test_web_search_convert_html2markdown);
    co_await run(test_web_tools_definition_timeout_header);
    co_await run(test_web_tools_header_parameter);
    co_await run(test_web_fetch_url_get_definition);
    co_await run(test_web_fetch_url_empty_url);
    co_await run(test_web_fetch_url_default_timeout);
    co_await run(test_web_fetch_format_param);
    co_await run(test_web_fetch_invalid_format);
    co_await run(test_web_fetch_url_description_mentions_markdown);
    co_return TestResult{g_ws_passed, g_ws_failed};
}

} // namespace test
} // namespace agentxx
