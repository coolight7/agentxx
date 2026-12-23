#include "agentxx-test/fixtures/http_recorder.h"

#include "agentxx/agent/diagnostics.h" // redactSecrets
#include "agentxx/util/exception.h"    // catchErrorAsync
#include "utilxx/http_client.h"
#include "utilxx_base/hash.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <chrono>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace agentxx {
namespace test {

std::string httpRequestDigest(std::string_view method, std::string_view path, std::string_view body) {
    const auto mixed = fmt::format("{} {}\n{}", method, path, body);
    return fmt::format("{:016x}", utilxx_base::hash::fnv1a64(mixed));
}

utilxx_base::Json migrateHttpFixtureJson(utilxx_base::Json json, int version) {
    if (version < 1 || version > kHttpFixtureVersion) {
        throw std::runtime_error{fmt::format(
            "unsupported http fixture version {} (supported: 1..{})",
            version,
            kHttpFixtureVersion
        )};
    }
    if (version < 2) {
        json[http_fixture_fields::kVersion] = 2;
    }
    return json;
}

utilxx_base::Json HttpFixture::toJson() const {
    using namespace http_fixture_fields;
    auto arr = utilxx_base::Json::array();
    for (const auto& it : interactions) {
        arr.push_back(utilxx_base::Json{
            {kMethod, it.method                                            },
            {kPath, it.path                                                },
            {kRequestDigest, it.requestDigest                              },
            {kRequestBytes, static_cast<int64_t>(it.requestBytes)          },
            {kRequestHeaders, it.requestHeaders                            },
            {kRequestBody, it.requestBody                                  },
            {kStatus, it.status                                            },
            {kContentType, it.contentType                                  },
            {kResponseBody, it.responseBody                                },
        });
    }
    utilxx_base::Json root;
    root[kVersion]      = kHttpFixtureVersion;
    root[kNote]         = note;
    root[kInteractions] = std::move(arr);
    return root;
}

HttpFixture HttpFixture::fromJson(const utilxx_base::Json& json) {
    using namespace http_fixture_fields;
    if (!json.is_object()) {
        throw std::runtime_error{"http fixture must be a JSON object"};
    }
    // 没写 version 的旧文件按 1 处理; 版本超出范围时 migrate 抛出
    const int  version   = static_cast<int>(json.value(kVersion, int64_t{1}));
    const auto migrated  = migrateHttpFixtureJson(json, version);
    HttpFixture out;
    out.version = static_cast<int>(migrated.value(kVersion, int64_t{kHttpFixtureVersion}));
    out.note    = migrated.value(kNote, std::string{});
    if (migrated.contains(kInteractions) && migrated[kInteractions].is_array()) {
        for (const auto& node : migrated[kInteractions]) {
            HttpInteraction it;
            it.method        = node.value(kMethod, std::string{});
            it.path          = node.value(kPath, std::string{});
            it.requestDigest = node.value(kRequestDigest, std::string{});
            it.requestBytes  = static_cast<size_t>(node.value(kRequestBytes, int64_t{0}));
            it.requestBody   = node.value(kRequestBody, std::string{});
            it.status        = static_cast<int>(node.value(kStatus, 0));
            it.contentType   = node.value(kContentType, std::string{});
            it.responseBody  = node.value(kResponseBody, std::string{});
            if (node.contains(kRequestHeaders)) {
                it.requestHeaders = node[kRequestHeaders];
            }
            out.interactions.push_back(std::move(it));
        }
    }
    return out;
}

bool HttpFixture::saveToFile(const std::string& path, std::string* error) const {
    std::error_code ec;
    if (const auto parent = std::filesystem::path{path}.parent_path(); !parent.empty()) {
        std::filesystem::create_directories(utilxx_base::utf8ToPath(parent.string()), ec);
    }
    std::ofstream out(utilxx_base::utf8ToPath(path), std::ios::binary | std::ios::trunc);
    if (!out) {
        if (error) {
            *error = "cannot open file for write: " + path;
        }
        return false;
    }
    out << toJson().dump(2) << "\n";
    return out.good();
}

HttpFixture HttpFixture::loadFromFile(const std::string& path) {
    std::ifstream in(utilxx_base::utf8ToPath(path), std::ios::binary);
    if (!in) {
        throw std::runtime_error{"http fixture not found: " + path};
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    return fromJson(utilxx_base::Json::parse(buf.str()));
}

namespace {

/// 固定装置里需要保留取值的请求头 (其余头一律不写入磁盘)
const std::vector<std::string>& fixtureKeptHeaders() {
    static const std::vector<std::string> kKept = {
        "content-type",
        "accept",
        "anthropic-version",
        "user-agent",
    };
    return kKept;
}

/// 凭据类请求头: 只记"是否出现过", 不记取值
const std::vector<std::string>& credentialHeaders() {
    static const std::vector<std::string> kCred = {
        "authorization",
        "x-api-key",
        "api-key",
        "cookie",
        "proxy-authorization",
    };
    return kCred;
}

/// 按字面替换需要屏掉的取值 (调用方补充的 secrets)
std::string maskSecrets(std::string text, const std::vector<std::string>& secrets) {
    for (const auto& secret : secrets) {
        if (secret.empty()) {
            continue;
        }
        size_t pos = 0;
        while ((pos = text.find(secret, pos)) != std::string::npos) {
            text.replace(pos, secret.size(), "***");
            pos += 3;
        }
    }
    return text;
}

/// 起一个本地 HTTP 服务并在后台线程运行 (返回端口; 0 = 启动失败)
uint16_t startServerInThread(
    const std::shared_ptr<utilxx::HttpServer>& server,
    std::thread&                               thread
) {
    thread = std::thread([s = server.get()]() {
        s->start();
    });
    for (int i = 0; i < 200; ++i) {
        const auto port = server->port();
        if (port != 0) {
            return port;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    return 0;
}

/// LLM 接口常用的路径 (路由是精确匹配, 这里把常见形态都注册上)
const std::vector<std::string>& llmPaths() {
    static const std::vector<std::string> kPaths = {
        "/",
        "/chat/completions",
        "/v1/chat/completions",
        "/messages",
        "/v1/messages",
        "/responses",
        "/v1/responses",
    };
    return kPaths;
}

/// 把处理器注册到全部常见路径的全部方法插槽
void registerOnLlmPaths(
    const std::shared_ptr<utilxx::HttpServer>&          server,
    const std::shared_ptr<utilxx::HttpServer::Handler>& handler
) {
    for (const auto& path : llmPaths()) {
        for (int slot = 0; slot <= 3; ++slot) {
            server->router().add(path, slot, handler);
        }
    }
}

} // namespace

namespace detail {

std::string sanitizeText(std::string_view text, const std::vector<std::string>& secrets) {
    return agentxx::util::redactSecrets(maskSecrets(std::string{text}, secrets));
}

utilxx_base::Json sanitizeHeaders(const utilxx::HttpServer::Request& req) {
    utilxx_base::Json out = utilxx_base::Json::object();
    for (const auto& field : req) {
        std::string name = utilxx_base::toLower(std::string{field.name_string()});
        std::string value{field.value()};
        for (const auto& kept : fixtureKeptHeaders()) {
            if (name == kept) {
                out[name] = value;
            }
        }
        for (const auto& cred : credentialHeaders()) {
            if (name == cred && !value.empty()) {
                out[name + "_present"] = true;
            }
        }
    }
    return out;
}

} // namespace detail

std::shared_ptr<HttpRecorder> HttpRecorder::start(Options options) {
    auto recorder = std::shared_ptr<HttpRecorder>(new HttpRecorder(std::move(options)));
    if (!recorder->setup()) {
        return nullptr;
    }
    return recorder;
}

HttpRecorder::~HttpRecorder() {
    stop();
}

void HttpRecorder::stop() {
    if (server_) {
        server_->stop();
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    server_.reset();
}

uint16_t HttpRecorder::port() const {
    return port_;
}

std::string HttpRecorder::baseUrl() const {
    return fmt::format("http://127.0.0.1:{}", port_);
}

size_t HttpRecorder::count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return interactions_.size();
}

HttpFixture HttpRecorder::fixture() const {
    std::lock_guard<std::mutex> lock(mutex_);
    HttpFixture                 out;
    out.version = kHttpFixtureVersion;
    out.note = "由 http_recorder 录制 (请求头白名单 + 凭据只记存在标记, 正文已脱敏)";
    out.interactions = interactions_;
    return out;
}

HttpRecorder::HttpRecorder(Options options) :
    options_(std::move(options)) {}

bool HttpRecorder::setup() {
    server_ = std::make_shared<utilxx::HttpServer>(
        utilxx::HttpServer::Config{.address = "127.0.0.1", .port = 0, .ioThreads = 1}
    );
    auto self    = this;
    auto handler = std::make_shared<utilxx::HttpServer::Handler>(
        [self](
            utilxx::HttpServer::Request&  req,
            utilxx::HttpServer::Response& resp,
            std::string_view
        ) -> asio::awaitable<void> {
            co_await self->handle(req, resp);
            co_return;
        }
    );
    registerOnLlmPaths(server_, handler);
    port_ = startServerInThread(server_, thread_);
    if (port_ == 0) {
        server_->stop();
        if (thread_.joinable()) {
            thread_.join();
        }
        server_.reset();
        return false;
    }
    XX_LOGI(
        "[http_recorder] recording: local={} -> upstream={}",
        baseUrl(),
        options_.upstreamOrigin
    );
    return true;
}

asio::awaitable<void>
    HttpRecorder::handle(utilxx::HttpServer::Request& req, utilxx::HttpServer::Response& resp) {
    namespace http = boost::beast::http;
    const std::string method{req.method_string()};
    const std::string path{utilxx::requestPath(req.target())};
    const std::string body = req.body();

    HttpInteraction it;
    it.method         = method;
    it.path           = path;
    it.requestBytes   = body.size();
    it.requestDigest  = httpRequestDigest(method, path, body);
    it.requestBody    = detail::sanitizeText(body, options_.secrets);
    it.requestHeaders = detail::sanitizeHeaders(req);

    // 转发: 头逐一原样转发 (排除逐跳头), 路径按对端原样
    utilxx::HeaderMap headers;
    for (const auto& field : req) {
        const std::string name = utilxx_base::toLower(std::string{field.name_string()});
        if (name == "host" || name == "content-length" || name == "connection"
            || name == "transfer-encoding" || name == "accept-encoding") {
            continue;
        }
        headers.set(std::string{field.name_string()}, std::string{field.value()});
    }
    const std::string url         = options_.upstreamOrigin + path;
    const std::string contentType = std::string{headers.getSingle("content-type")};

    bool forwardedOk = false;
    co_await agentxx::util::catchErrorAsync<bool>(
        [&]() -> asio::awaitable<bool> {
            auto result = co_await utilxx::HttpClient::postAsync(
                url,
                body,
                contentType.empty() ? std::string_view{"application/json"}
                                    : std::string_view{contentType},
                headers,
                utilxx::HttpClient::RequestConfig{}
            );
            if (result.has_value()) {
                it.status       = result->status;
                it.contentType  = std::string{result->headers.getSingle("content-type")};
                it.responseBody = detail::sanitizeText(result->body, options_.secrets);
                forwardedOk     = true;
            } else {
                it.status      = 502;
                it.contentType = "application/json";
                it.responseBody = utilxx_base::Json{
                    {"error",   "http_recorder upstream failed"},
                    {"message", detail::sanitizeText(result.error(), options_.secrets)},
                }
                                      .dump();
            }
            co_return true;
        },
        [&](std::string errmsg) -> asio::awaitable<bool> {
            it.status      = 502;
            it.contentType = "application/json";
            it.responseBody = utilxx_base::Json{
                {"error",   "http_recorder upstream threw"},
                {"message", detail::sanitizeText(errmsg, options_.secrets)},
            }
                                  .dump();
            co_return false;
        }
    );

    {
        std::lock_guard<std::mutex> lock(mutex_);
        interactions_.push_back(it);
    }
    XX_LOGD(
        "[http_recorder] recorded #{} {} {} (upstream ok={})",
        count(),
        method,
        path,
        forwardedOk
    );

    // 回给调用方 (provider) 的响应: 原样搬运状态码/类型/正文
    resp.result(static_cast<http::status>(it.status == 0 ? 502 : it.status));
    resp.set(
        http::field::content_type,
        it.contentType.empty() ? std::string{"application/json"} : it.contentType
    );
    resp.body() = it.responseBody;
    resp.prepare_payload();
    co_return;
}

std::shared_ptr<HttpPlayer> HttpPlayer::start(HttpFixture fixture) {
    return start(std::move(fixture), Options{});
}

std::shared_ptr<HttpPlayer> HttpPlayer::start(HttpFixture fixture, Options options) {
    auto player
        = std::shared_ptr<HttpPlayer>(new HttpPlayer(std::move(fixture), std::move(options)));
    if (!player->setup()) {
        return nullptr;
    }
    return player;
}

HttpPlayer::~HttpPlayer() {
    stop();
}

void HttpPlayer::stop() {
    if (server_) {
        server_->stop();
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    server_.reset();
}

uint16_t HttpPlayer::port() const {
    return port_;
}

std::string HttpPlayer::baseUrl() const {
    return fmt::format("http://127.0.0.1:{}", port_);
}

size_t HttpPlayer::servedCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return served_;
}

bool HttpPlayer::allServed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return served_ >= fixture_.interactions.size();
}

std::vector<std::string> HttpPlayer::mismatches() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mismatches_;
}

HttpPlayer::HttpPlayer(HttpFixture fixture, Options options) :
    fixture_(std::move(fixture)),
    options_(std::move(options)) {}

bool HttpPlayer::setup() {
    server_ = std::make_shared<utilxx::HttpServer>(
        utilxx::HttpServer::Config{.address = "127.0.0.1", .port = 0, .ioThreads = 1}
    );
    auto self    = this;
    auto handler = std::make_shared<utilxx::HttpServer::Handler>(
        [self](
            utilxx::HttpServer::Request&  req,
            utilxx::HttpServer::Response& resp,
            std::string_view
        ) -> asio::awaitable<void> {
            self->handle(req, resp);
            co_return;
        }
    );
    registerOnLlmPaths(server_, handler);
    port_ = startServerInThread(server_, thread_);
    if (port_ == 0) {
        server_->stop();
        if (thread_.joinable()) {
            thread_.join();
        }
        server_.reset();
        return false;
    }
    XX_LOGI(
        "[http_player] replaying {} interaction(s) at {}",
        fixture_.interactions.size(),
        baseUrl()
    );
    return true;
}

void HttpPlayer::handle(utilxx::HttpServer::Request& req, utilxx::HttpServer::Response& resp) {
    namespace http = boost::beast::http;
    const std::string method{req.method_string()};
    const std::string path{utilxx::requestPath(req.target())};
    const std::string digest = httpRequestDigest(method, path, req.body());

    std::lock_guard<std::mutex> lock(mutex_);
    if (served_ >= fixture_.interactions.size()) {
        mismatches_.push_back(fmt::format(
            "unexpected extra request: {} {} (fixture has {} interaction(s))",
            method,
            path,
            fixture_.interactions.size()
        ));
        resp.result(http::status::bad_request);
        resp.set(http::field::content_type, "application/json");
        resp.body() = utilxx_base::Json{
            {"error",   "http_player: no more recorded interaction"},
            {"message", mismatches_.back()},
        }
                          .dump();
        resp.prepare_payload();
        return;
    }

    const auto& expected = fixture_.interactions[served_];
    bool        match    = expected.method == method && expected.path == path;
    if (match && options_.matchBody) {
        match = expected.requestDigest == digest;
    }
    if (!match) {
        mismatches_.push_back(fmt::format(
            "request #{} mismatch: expected {} {} digest={} ({} bytes), got {} {} digest={} "
            "({} bytes)",
            served_,
            expected.method,
            expected.path,
            expected.requestDigest,
            expected.requestBytes,
            method,
            path,
            digest,
            req.body().size()
        ));
        resp.result(http::status::bad_request);
        resp.set(http::field::content_type, "application/json");
        resp.body() = utilxx_base::Json{
            {"error",          "http_player: request does not match fixture"},
            {"expectedIndex",  served_                          },
            {"expectedDigest", expected.requestDigest           },
            {"actualDigest",   digest                           },
            {"message",        mismatches_.back()               },
        }
                          .dump();
        resp.prepare_payload();
        return;
    }

    resp.result(static_cast<http::status>(expected.status == 0 ? 200 : expected.status));
    resp.set(
        http::field::content_type,
        expected.contentType.empty() ? std::string{"application/json"} : expected.contentType
    );
    resp.body() = expected.responseBody;
    resp.prepare_payload();
    ++served_;
}

} // namespace test
} // namespace agentxx
