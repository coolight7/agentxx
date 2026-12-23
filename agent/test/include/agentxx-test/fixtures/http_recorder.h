#pragma once

/// HTTP 录制/回放夹具
///
/// 目的: 让 provider 层的行为 (请求加载 + 响应/SSE 解析) 能在**没有真实上游、
/// 也没有手工写死响应**时重复验证:
///
/// ```
///   录制: provider ──▶ HttpRecorder (本地服务) ──▶ 真实/模拟上游
///                              └──▶ 记录请求摘要 + 响应 → 固定装置文件
///   回放: provider ──▶ HttpPlayer (本地服务) ──▶ 按顺序回放固定装置里的响应
/// ```
///
/// 与现有测试夹具的分工:
/// - 假 provider (`fake_provider.h`): 在 provider **之上**, 覆盖重试/压缩/取消/工具循环;
/// - 本夹具: 在 provider **之下**, 覆盖真实 HTTP 编解码与 SSE 解析, 固定装置可入库;
/// - 手工 mock (各 provider 测试里的 Mock*Server): 覆盖个别响应形态, 保留不变。
///
/// 脱敏 (固定装置要能提交进仓库):
/// - 请求头只落白名单 (`content-type` / `accept` / `anthropic-version` / `user-agent`),
///   凭据类头 (`authorization` / `x-api-key` / `api-key` / `cookie`) 只记
///   `*_present: bool`, **不记取值**;
/// - 请求体与响应体都过 [agentxx::util::redactSecrets] 与调用方补充的
///   `secrets` 列表 (按字面替换); 请求摘要基于**原始**请求体计算, 不受脱敏影响。
///
/// 只用于测试: 不进生产代码, 也不进 lib。
/// 实现位于 `agent/test/fixtures/http_recorder.cpp`。
#include "utilxx/http_server.h"
#include "utilxx_base/json.h"
#include <asio/awaitable.hpp>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace agentxx {
namespace test {

/// 一次 HTTP 交互 (请求摘要 + 响应)
struct HttpInteraction {
    std::string method;        ///< 请求方法 (目前录制/回放都按 POST/GET 处理)
    std::string path;          ///< 请求路径 (不含查询串)
    std::string requestDigest; ///< 请求摘要 (method + path + 原始请求体)
    size_t      requestBytes = 0;
    /// 脱敏后的请求体 (仅供人工核对/断言; 匹配时用摘要)
    std::string requestBody;
    /// 白名单请求头 + 凭据头的 "是否出现" 标记
    utilxx_base::Json requestHeaders = utilxx_base::Json::object();
    int               status         = 0;
    std::string       contentType;
    std::string       responseBody;
};

/// 请求摘要: `fnv1a64(method + " " + path + "\n" + body)` 的十六进制
/// - 只用于"同一请求"的稳定比对 (测试夹具), 不是安全用途
std::string
    httpRequestDigest(std::string_view method, std::string_view path, std::string_view body);

/// 固定装置文件格式版本 (当前写入的版本)
/// - 1: 初版 (字段名散在读写两侧, 读不到的字段直接用默认值)
/// - 2: 字段名集中到 [http_fixture_fields] 一份; 读到 1 版时升级为 2
inline constexpr int kHttpFixtureVersion = 2;

/// 固定装置 JSON 的字段名 (读写共用一份, 改名只改这里)
namespace http_fixture_fields {
inline constexpr std::string_view kVersion        = "version";
inline constexpr std::string_view kNote           = "note";
inline constexpr std::string_view kInteractions   = "interactions";
inline constexpr std::string_view kMethod         = "method";
inline constexpr std::string_view kPath           = "path";
inline constexpr std::string_view kRequestDigest  = "requestDigest";
inline constexpr std::string_view kRequestBytes   = "requestBytes";
inline constexpr std::string_view kRequestHeaders = "requestHeaders";
inline constexpr std::string_view kRequestBody    = "requestBody";
inline constexpr std::string_view kStatus         = "status";
inline constexpr std::string_view kContentType    = "contentType";
inline constexpr std::string_view kResponseBody   = "responseBody";
} // namespace http_fixture_fields

/// 把旧版固定装置 JSON 升到当前版本 (逐版本迁移)
/// - 1 → 2: 字段未变, 只把版本号写成当前值 (以后改字段在这里逐级补齐或改名)
/// - 版本小于 1 或大于 [kHttpFixtureVersion] 时抛出 (不再按默认值硬读)
utilxx_base::Json migrateHttpFixtureJson(utilxx_base::Json json, int version);

/// 固定装置: 一组按时间顺序的交互 (可写入 JSON 文件入库)
struct HttpFixture {
    int                          version = kHttpFixtureVersion;
    std::string                  note;
    std::vector<HttpInteraction> interactions;

    utilxx_base::Json toJson() const;

    static HttpFixture fromJson(const utilxx_base::Json& json);

    /// 写入文件 (JSON 缩进 2; 父目录不存在时自动创建)
    bool saveToFile(const std::string& path, std::string* error = nullptr) const;

    /// 从文件读取 (不存在/非法 JSON 抛 std::runtime_error)
    static HttpFixture loadFromFile(const std::string& path);
};

namespace detail {

/// 文本脱敏: 先屏调用方给的取值, 再过通用凭据形态
std::string sanitizeText(std::string_view text, const std::vector<std::string>& secrets);

/// 请求头快照 (白名单取值 + 凭据存在标记)
utilxx_base::Json sanitizeHeaders(const utilxx::HttpServer::Request& req);

} // namespace detail

/// 录制器: 把请求转发给上游, 同时把 (请求摘要 + 响应) 记入固定装置
class HttpRecorder {
public:

    struct Options {
        /// 上游来源 (只取 origin, 如 `http://127.0.0.1:1234`; 路径按对端原样转发)
        std::string upstreamOrigin;
        /// 额外需要屏掉的取值 (如测试用的 API key 文本)
        std::vector<std::string> secrets;
    };

    /// 启动录制服务; 端口分配失败返回 nullptr
    static std::shared_ptr<HttpRecorder> start(Options options);

    ~HttpRecorder();

    void stop();

    uint16_t port() const;

    /// 本服务的来源 (`http://127.0.0.1:<port>`; provider 的 base_url 用它拼版本前缀)
    std::string baseUrl() const;

    size_t count() const;

    HttpFixture fixture() const;

private:

    explicit HttpRecorder(Options options);

    bool setup();

    asio::awaitable<void>
        handle(utilxx::HttpServer::Request& req, utilxx::HttpServer::Response& resp);

    Options                             options_;
    std::shared_ptr<utilxx::HttpServer> server_;
    std::thread                         thread_;
    uint16_t                            port_ = 0;
    mutable std::mutex                  mutex_;
    std::vector<HttpInteraction>        interactions_;
};

/// 回放器: 按顺序把固定装置里的响应回给调用方 (provider)
class HttpPlayer {
public:

    struct Options {
        /// 严格顺序: 请求必须与固定装置里下一条完全一致 (方法 + 路径 + 请求摘要)
        /// - false = 只比方法与路径, 允许同一路径的请求连续回放
        bool strictOrder = true;
        /// 是否比对请求体摘要 (关闭后只看方法 + 路径)
        bool matchBody = true;
    };

    /// 用默认选项 (严格顺序 + 比对请求体) 启动回放服务; 端口分配失败返回 nullptr
    /// - 默认值经重载给出, 不用默认参数: clang 不允许在类定义内的默认参数里取
    ///   内嵌类的默认成员初始值 (报 "default member initializer ... outside of
    ///   member functions"), 而函数体内构造是允许的
    static std::shared_ptr<HttpPlayer> start(HttpFixture fixture);

    /// 启动回放服务; 端口分配失败返回 nullptr
    static std::shared_ptr<HttpPlayer> start(HttpFixture fixture, Options options);

    ~HttpPlayer();

    void stop();

    uint16_t port() const;

    std::string baseUrl() const;

    size_t servedCount() const;

    bool allServed() const;

    /// 回放过程中的不匹配记录 (空 = 全部按预期命中)
    std::vector<std::string> mismatches() const;

private:

    HttpPlayer(HttpFixture fixture, Options options);

    bool setup();

    void handle(utilxx::HttpServer::Request& req, utilxx::HttpServer::Response& resp);

    HttpFixture                         fixture_;
    Options                             options_;
    std::shared_ptr<utilxx::HttpServer> server_;
    std::thread                         thread_;
    uint16_t                            port_ = 0;
    mutable std::mutex                  mutex_;
    size_t                              served_ = 0;
    std::vector<std::string>            mismatches_;
};

} // namespace test
} // namespace agentxx
