/// 控制面的 HTTP 部分: 路由、鉴权、事件流
///
/// 用兜底处理器而不是逐个注册路由: 处理过程要拿到对端地址 (本机免密与审计),
/// 而普通路由处理函数的签名里没有它。SSE 例外 (只有 GET 流), 那里凭据必须有效
/// ——本机命令行会从注册文件里带本机令牌。
#include "agentxx/control/control_plane.h"

#include "agentxx/agent/context.h"
#include "agentxx/control/deeplink.h"
#include "agentxx/control/discovery.h"
#include "agentxx/control/net_peer.h"
#include "agentxx/control/peer_store.h"
#include "agentxx/control/json_util.h"
#include "agentxx/control/mcp_bridge.h"
#include "agentxx/control/peer_compat.h"
#include "agentxx/util/exception.h"
#include "agentxx/version.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx/http_client.h"
#include "utilxx/http_server.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <chrono>

namespace agentxx {
namespace control {

namespace {

namespace http = boost::beast::http;

std::string queryParam(std::string_view target, std::string_view name) {
    const auto q = target.find('?');
    if (q == std::string_view::npos) {
        return {};
    }
    auto   query = target.substr(q + 1);
    size_t pos   = 0;
    while (pos <= query.size()) {
        auto amp = query.find('&', pos);
        auto kv  = query.substr(
            pos,
            amp == std::string_view::npos ? std::string_view::npos : amp - pos
        );
        auto eq = kv.find('=');
        if (eq != std::string_view::npos && kv.substr(0, eq) == name) {
            return utilxx::HttpClient::urlDecode(kv.substr(eq + 1));
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return {};
}

std::string_view headerOf(const http::request<http::string_body>& req, std::string_view name) {
    auto it = req.find(name);
    if (it == req.end()) {
        return {};
    }
    return {it->value().data(), it->value().size()};
}

/// 本机/令牌的鉴权结论
struct AuthDecision {
    bool        ok = false;
    int         httpStatus = 200;
    std::string code;     ///< 失败时的错误码 (needToken / badToken / ...)
    std::string message;
    AuthResult  result;
};

} // namespace

// ---------------------------------------------------------------------------
// 路由安装
// ---------------------------------------------------------------------------

void ControlPlane::installRoutes(utilxx::HttpServer& server) {
    auto self = weak_from_this();
    // 事件流: GET + SSE
    server.addSseRoute(
        std::string{kRouteCliStream},
        [self](
            utilxx::HttpServer::Request&                   req,
            std::shared_ptr<utilxx::HttpServer::SseWriter> writer
        ) -> asio::awaitable<void> {
            if (auto plane = self.lock()) {
                co_await plane->handleStream(req, std::move(writer));
            }
            co_return;
        }
    );
    // 其余全部走兜底: 需要拿到对端地址
    server.setFallbackHandler(
        [self](
            utilxx::HttpServer::Request&  req,
            utilxx::HttpServer::Response& resp,
            std::string_view              path,
            std::string_view              peer
        ) -> asio::awaitable<void> {
            if (auto plane = self.lock()) {
                co_await plane->handleFallback(req, resp, path, peer);
            } else {
                resp.result(http::status::service_unavailable);
                resp.body() = "control plane is gone";
                resp.prepare_payload();
            }
            co_return;
        }
    );
}

void ControlPlane::writeJsonResponse(
    utilxx::HttpServer::Response& resp,
    int                           status,
    const utilxx_base::Json&      body,
    std::string_view              extraHeaderName,
    std::string_view              extraHeaderValue
) {
    resp.result(static_cast<http::status>(status));
    resp.set(http::field::content_type, "application/json; charset=utf-8");
    if (!extraHeaderName.empty()) {
        resp.set(extraHeaderName, extraHeaderValue);
    }
    resp.body() = body.dump();
    resp.prepare_payload();
}

// ---------------------------------------------------------------------------
// 鉴权
// ---------------------------------------------------------------------------

ControlPlane::PeerAuth ControlPlane::parsePeerAuth(
    const utilxx::HttpServer::Request& req,
    std::string_view                   peer
) const {
    PeerAuth auth;
    auth.peer  = std::string{peer};
    auth.local = isLocalPeer(peer);

    // 凭据位置: Authorization: Bearer / X-Agentxx-Password / 旧写法 / 查询串
    const auto authorization = headerOf(req, "Authorization");
    constexpr std::string_view kBearer = "Bearer ";
    if (authorization.size() > kBearer.size() && authorization.starts_with(kBearer)) {
        auth.credential = std::string{authorization.substr(kBearer.size())};
    }
    if (auth.credential.empty()) {
        auth.credential = std::string{headerOf(req, "X-Agentxx-Password")};
    }
    if (auth.credential.empty()) {
        auth.credential = std::string{headerOf(req, "X-Agentxx-Token")};
    }
    if (auth.credential.empty()) {
        auth.credential = std::string{headerOf(req, "Token")};
    }
    if (auth.credential.empty()) {
        auth.credential = queryParam(req.target(), "password");
    }
    if (auth.credential.empty()) {
        auth.credential = queryParam(req.target(), "token");
    }
    return auth;
}

// ---------------------------------------------------------------------------
// 兜底处理器
// ---------------------------------------------------------------------------

asio::awaitable<void> ControlPlane::handleFallback(
    utilxx::HttpServer::Request&  req,
    utilxx::HttpServer::Response& resp,
    std::string_view              path,
    std::string_view              peer
) {
    const bool isGet  = req.method() == http::verb::get;
    const bool isPost = req.method() == http::verb::post;

    // `/active` 与 `/help` 不检查令牌: 前者只是身份与存活, 后者只是怎么调用的说明
    if (path == kRouteActive) {
        if (!isGet) {
            writeJsonResponse(resp, 405, utilxx_base::Json{{"error", "method_not_allowed"}});
            co_return;
        }
        const auto identity = this->identity();
        utilxx_base::Json data = utilxx_base::Json::object();
        data["clientId"]      = identity.runtimeId;
        data["appType"]       = identity.appTypeId;
        data["version"]       = identity.controlProtocol;
        data["httpPort"]      = static_cast<int>(port());
        data["uid"]           = -1;
        data["name"]          = identity.displayName;
        data["viewName"]      = identity.displayName;
        data["platform"]      = identity.platform;
        data["lanServerType"] = 2;
        data["acceptRemoteCtrl"] = 2;
        data["runtimeId"]        = identity.runtimeId;
        data["deviceId"]         = identity.deviceId;
        data["mode"]             = config_.mode;
        data["app"]              = std::string{kAppName};
        data["appVersion"]       = identity.appVersion;
        data["startedAtMs"]      = identity.startedAtMs;
        data["capabilities"]     = utilxx_base::Json::array();
        for (const auto& cap : identity.capabilities) {
            data["capabilities"].push_back(cap);
        }
        utilxx_base::Json body = utilxx_base::Json::object();
        body["code"]           = 2000;
        body["tip"]            = "";
        body["data"]           = std::move(data);
        writeJsonResponse(resp, 200, body);
        co_return;
    }

    if (path == kRouteHelp) {
        std::string help;
        help += "agentxx control plane\n\n";
        help += fmt::format("runtime : {}\n", runtimeId());
        help += fmt::format("version : {} (control protocol {})\n", kVersion, kControlProtocolVersion);
        help += fmt::format("port    : {}\n\n", port());
        help += "Endpoints\n";
        help += "  GET  /active        device info + liveness (musicxx compatible)\n";
        help += "  GET  /help          this text (no token needed)\n";
        help += "  GET  /cli/ping      liveness + runtime summary\n";
        help += "  GET  /cli/list      command table (self describing)\n";
        help += "  POST /cli           run a command\n";
        help += "  GET  /cli/stream    event stream (SSE; credential required)\n";
        help += "  GET  /auth/token    request a remote token\n\n";
        help += "Credential (any of)\n";
        help += "  Authorization: Bearer <credential>\n";
        help += "  X-Agentxx-Password: <credential>\n";
        help += "  ?password=<credential>\n";
        help += "  legacy: X-Agentxx-Token / Token / ?token=\n\n";
        help += "Requests to /cli\n";
        help += "  {\"cmd\":\"session.list\",\"args\":{},\"sessionId\":\"...\",\"timeoutMs\":30000}\n";
        help += "  {\"uri\":\"agentxx://send/?text=hello\"}\n";
        help += "  {\"argv\":[\"--cmd\",\"app.ping\"]}\n\n";
        help += "Response\n";
        help += "  {\"ok\":true,\"cmd\":\"...\",\"runtimeId\":\"...\",\"elapsedMs\":9,\"data\":{}}\n";
        help += "  {\"ok\":false,\"cmd\":\"...\",\"error\":{\"code\":\"...\",\"message\":\"...\"}}\n";
        help += "  Command failures are still HTTP 200; only transport problems use 4xx/5xx.\n\n";
        help += "Notes\n";
        help += "  - Requests from this machine (loopback or a local interface) need no credential.\n";
        help += "  - The event stream always needs a credential (the local CLI reads it from the\n";
        help += "    runtime registry file).\n";
        help += "  - Plain HTTP: do not use this over an untrusted network.\n";
        resp.result(http::status::ok);
        resp.set(http::field::content_type, "text/plain; charset=utf-8");
        resp.body() = std::move(help);
        resp.prepare_payload();
        co_return;
    }

    if (path != kRouteCli && path != kRouteCliPing && path != kRouteCliList
        && path != kRouteAuthToken && path != kRouteMcp && path != kRouteControl) {
        // `WS /connectEvent` 是音乐系的播放状态推送: 没有对应功能, 按它的错误码回 4024
        if (path == kRouteConnectEvent) {
            writeJsonResponse(
                resp,
                200,
                peer_compat::reply(
                    peer_compat::kCodeUnsupported,
                    {},
                    "agentxx 不提供播放状态事件"
                )
            );
            co_return;
        }
        writeJsonResponse(resp, 404, utilxx_base::Json{{"error", "not_found"}});
        co_return;
    }

    // 鉴权 (远程确认类命令在 runCommand 里另判)
    const auto peerAuth = parsePeerAuth(req, peer);
    AuthRequest authRequest;
    authRequest.peer       = peerAuth.peer;
    authRequest.local      = peerAuth.local;
    authRequest.credential = peerAuth.credential;
    authRequest.allowAsk   = false; // 界面上的询问卡片另列任务
    authRequest.safety     = CommandSafety::RemoteSafe;
    const auto authResult  = auth_.authorize(authRequest);
    if (!authResult.ok) {
        utilxx_base::Json body = utilxx_base::Json::object();
        body["ok"]             = false;
        body["error"]          = utilxx_base::Json::object();
        body["error"]["code"]  = authResult.reason == "scopeInsufficient" ? "permission_denied"
                                                                            : "need_token";
        body["error"]["message"] = authResult.reason == "badToken"
                                       ? "凭据无效"
                                       : (authResult.reason == "scopeInsufficient"
                                              ? "令牌范围不够"
                                              : "需要凭据 (本机来源不需要)");
        writeJsonResponse(resp, authResult.reason == "badToken" ? 403 : 401, body);
        co_return;
    }

    // 频率限制: 每个来源地址每分钟
    // - MCP 的工具调用比命令行密 (一个代理一次会话可能几十次), 上限放宽
    const std::string rateKey = peerAuth.local ? "local" : peerAuth.peer;
    const int         rateLimit
        = path == kRouteMcp ? kCliRateLimitPerMinute * 4 : kCliRateLimitPerMinute;
    if (!auth_.allowRateLimited(rateKey, rateLimit)) {
        resp.set("Retry-After", "1");
        writeJsonResponse(resp, 429, utilxx_base::Json{{"error", "rate_limited"}});
        co_return;
    }

    // ---- /cli/ping ----
    if (path == kRouteCliPing) {
        if (!isGet) {
            writeJsonResponse(resp, 405, utilxx_base::Json{{"error", "method_not_allowed"}});
            co_return;
        }
        const auto identity = this->identity();
        utilxx_base::Json body = utilxx_base::Json::object();
        body["ok"]              = true;
        body["runtimeId"]       = identity.runtimeId;
        body["pid"]             = identity.pid;
        body["ready"]           = started_.load(std::memory_order_acquire);
        body["mode"]            = config_.mode;
        body["appVersion"]      = identity.appVersion;
        body["controlProtocol"] = identity.controlProtocol;
        body["startedAtMs"]     = identity.startedAtMs;
        body["displayName"]     = identity.displayName;
        body["hasUi"]           = identity.hasUi;
        body["defaultSession"]  = defaultSessionId_;
        body["workDir"]         = identity.workDir;
        utilxx_base::Json lan   = utilxx_base::Json::object();
        lan["advertising"]      = discovery_ != nullptr && discovery_->advertising();
        lan["httpPort"]         = static_cast<int>(port());
        body["lan"]             = std::move(lan);
        writeJsonResponse(resp, 200, body);
        co_return;
    }

    // ---- /cli/list ----
    if (path == kRouteCliList) {
        if (!isGet) {
            writeJsonResponse(resp, 405, utilxx_base::Json{{"error", "method_not_allowed"}});
            co_return;
        }
        utilxx_base::Json body = utilxx_base::Json::object();
        body["ok"]              = true;
        body["runtimeId"]       = runtimeId();
        body["controlProtocol"] = kControlProtocolVersion;
        body["commands"]        = commands_.describeAll();
        writeJsonResponse(resp, 200, body);
        co_return;
    }

    // ---- /auth/token ----
    if (path == kRouteAuthToken) {
        if (!isGet) {
            writeJsonResponse(resp, 405, utilxx_base::Json{{"error", "method_not_allowed"}});
            co_return;
        }
        if (!peerAuth.local) {
            // 远程来源要本机同意才能签发; 询问卡片另列任务, 现在明确拒绝
            utilxx_base::Json body = utilxx_base::Json::object();
            body["ok"]             = false;
            body["error"]          = utilxx_base::Json::object();
            body["error"]["code"]  = "askUnavailable";
            body["error"]["message"] = "本机没人能确认这次授权申请";
            writeJsonResponse(resp, 403, body);
            co_return;
        }
        utilxx_base::Json data = utilxx_base::Json::object();
        data["token"]          = auth_.localToken();
        data["peer"]           = "local";
        utilxx_base::Json body = utilxx_base::Json::object();
        body["ok"]             = true;
        body["data"]           = std::move(data);
        writeJsonResponse(resp, 200, body);
        co_return;
    }

    // ---- /control (musicxx / lumenxx 的私有指令号; 应答用它们的 {code, tip, data}) ----
    if (path == kRouteControl) {
        if (!isPost) {
            writeJsonResponse(
                resp,
                200,
                peer_compat::reply(peer_compat::kCodeBadArgs, {}, "只接受 POST")
            );
            co_return;
        }
        auto body = parseJsonSafe(req.body());
        if (!body.is_object()) {
            writeJsonResponse(
                resp,
                200,
                peer_compat::reply(
                    peer_compat::kCodeBadArgs,
                    {},
                    "请求体必须是 JSON 对象"
                )
            );
            co_return;
        }
        const int64_t id    = body.value("id", int64_t{0});
        auto          entry = peer_compat::lookup(id);
        if (!entry.has_value()) {
            writeJsonResponse(
                resp,
                200,
                peer_compat::reply(
                    peer_compat::kCodeUnknownCommand,
                    {},
                    fmt::format("agentxx 不支持指令 {}", id)
                )
            );
            co_return;
        }

        CommandCall call;
        call.face       = CommandFace::Http;
        call.fromLocal  = peerAuth.local;
        call.peer       = peerAuth.peer;
        call.source     = peerAuth.local ? std::string{"local"} : std::string{"remote"};
        call.tokenId    = authResult.tokenId;
        call.tokenScope = authResult.scope;
        call.sessionId  = peer_compat::sessionIdOf(body);
        call.args       = peer_compat::argsFor(*entry, body);

        uint64_t httpStatus = 200;
        auto     envelope   = co_await runCommandEnvelope(
            std::string{entry->cmd},
            std::move(call),
            &httpStatus
        );
        const bool ok = envelope.value("ok", false);
        if (ok) {
            writeJsonResponse(
                resp,
                200,
                peer_compat::reply(
                    peer_compat::kCodeOk,
                    envelope.value("data", utilxx_base::Json::object())
                )
            );
            co_return;
        }
        const auto error    = envelope.value("error", utilxx_base::Json::object());
        const auto codeText = error.value("code", std::string{});
        const auto message  = error.value("message", std::string{});
        const int  code     = (codeText == "permission_denied" || codeText == "need_token")
                                  ? peer_compat::kCodeAuth
                                  : peer_compat::kCodeBadArgs;
        writeJsonResponse(resp, 200, peer_compat::reply(code, {}, message));
        co_return;
    }

    // ---- /mcp (MCP 客户端; 工具即命令) ----
    if (path == kRouteMcp) {
        if (!isPost) {
            // 本桥不推送通知, 所以没有 GET 的 SSE 通道
            writeJsonResponse(resp, 405, utilxx_base::Json{{"error", "method_not_allowed"}});
            co_return;
        }
        auto payload = parseJsonSafe(req.body());
        if (payload.is_null()) {
            writeJsonResponse(
                resp,
                200,
                McpBridge::errorResponse(utilxx_base::Json{}, -32700, "请求体不是合法 JSON")
            );
            co_return;
        }

        CommandCall call;
        call.face       = CommandFace::Mcp;
        call.fromLocal  = peerAuth.local;
        call.peer       = peerAuth.peer;
        call.source     = "mcp";
        call.tokenId    = authResult.tokenId;
        call.tokenScope = authResult.scope;

        if (payload.is_array()) {
            utilxx_base::Json replies = utilxx_base::Json::array();
            for (const auto& one : payload) {
                auto reply = co_await mcp_->handle(*this, one, call);
                if (!reply.is_null()) {
                    replies.push_back(std::move(reply));
                }
            }
            writeJsonResponse(resp, 200, replies);
            co_return;
        }
        auto reply = co_await mcp_->handle(*this, payload, call);
        if (reply.is_null()) {
            // 通知不需要应答: 回 202 表示已受理
            resp.result(http::status::accepted);
            resp.prepare_payload();
            co_return;
        }
        writeJsonResponse(resp, 200, reply);
        co_return;
    }

    // ---- /cli (POST 执行命令; GET 传 uri/argv 也可) ----
    if (path == kRouteCli) {
        std::string bodyText = req.body();
        if (isGet) {
            // GET 便于浏览器/脚本直接触发: /cli?uri=... 或 /cli?argv=...
            utilxx_base::Json wrapper = utilxx_base::Json::object();
            if (auto uri = queryParam(req.target(), "uri"); !uri.empty()) {
                wrapper["uri"] = uri;
            } else if (auto argv = queryParam(req.target(), "argv"); !argv.empty()) {
                wrapper["argv"] = parseJsonSafe(argv);
            } else {
                writeJsonResponse(resp, 400, utilxx_base::Json{{"error", "empty_request"}});
                co_return;
            }
            bodyText = wrapper.dump();
        } else if (!isPost) {
            writeJsonResponse(resp, 405, utilxx_base::Json{{"error", "method_not_allowed"}});
            co_return;
        }

        auto wrapper = parseJsonSafe(bodyText);
        if (!wrapper.is_object()) {
            writeJsonResponse(resp, 400, utilxx_base::Json{{"error", "invalid_json"}});
            co_return;
        }

        CommandCall call;
        call.fromLocal = peerAuth.local;
        call.peer      = peerAuth.peer;
        call.source    = peerAuth.local ? std::string{"local"} : std::string{"remote"};
        call.tokenId   = authResult.tokenId;
        call.tokenScope = authResult.scope;
        if (auto session = wrapper.value("sessionId", std::string{}); !session.empty()) {
            call.sessionId = session;
        }
        if (auto clientKind = headerOf(req, kHeaderClientKind);
            clientKind == "deeplink") {
            call.deeplink = true;
            call.source   = "deeplink";
        }

        // 三种请求体归一到一次命令调用
        std::string cmdName;
        if (wrapper.find("cmd") != wrapper.end()) {
            cmdName        = wrapper.value("cmd", std::string{});
            call.args      = wrapper.value("args", utilxx_base::Json::object());
        } else if (wrapper.find("argv") != wrapper.end() && wrapper["argv"].is_array()) {
            std::vector<std::string> argvList;
            for (const auto& item : wrapper["argv"]) {
                if (item.is_string()) {
                    argvList.push_back(item.get<std::string>());
                }
            }
            for (size_t i = 0; i + 1 < argvList.size(); ++i) {
                if (argvList[i] == "--cmd") {
                    cmdName = argvList[i + 1];
                } else if (argvList[i] == "--args") {
                    call.args = parseJsonSafe(argvList[i + 1]);
                } else if (argvList[i] == "--session") {
                    call.sessionId = argvList[i + 1];
                }
            }
        } else if (wrapper.find("uri") != wrapper.end() && wrapper["uri"].is_string()) {
            // 链接原样转发到目标 runtime, 在这里解析成一次命令调用: 接收进程
            // 不需要加载配置与命令表, 只负责选目标 (见 control-plane.md 深链接)
            const auto  uri = wrapper.value("uri", std::string{});
            std::string linkError;
            auto        link = deeplink::parse(uri, linkError);
            if (!link.has_value()) {
                utilxx_base::Json body = utilxx_base::Json::object();
                body["ok"]             = false;
                body["error"]          = utilxx_base::Json::object();
                body["error"]["code"]    = "invalid_args";
                body["error"]["message"] = linkError;
                writeJsonResponse(resp, 200, body);
                co_return;
            }
            cmdName   = link->cmd;
            call.args = link->args;
            if (!link->sessionId.empty()) {
                call.sessionId = link->sessionId;
            }
            // 链接触发的调用一律按深链接处理: 只放行 remote_safe 命令
            call.deeplink = true;
            call.source   = "deeplink";
            // 链接默认不等结果 (系统打开链接时没有窗口); 接收进程可用 wrapper
            // 的 wait 覆盖, 链接自己写 wait=true 也认
            bool wait = link->wait;
            if (auto it = wrapper.find("wait");
                it != wrapper.end() && it->is_boolean()) {
                wait = it->get<bool>();
            }
            if (cmdName == "input.send") {
                call.args["wait"] = wait;
            }
        }
        if (cmdName.empty()) {
            writeJsonResponse(resp, 400, utilxx_base::Json{{"error", "missing_cmd"}});
            co_return;
        }

        uint64_t                  httpStatus = 200;
        auto                      envelope   = co_await runCommandEnvelope(
            cmdName,
            std::move(call),
            &httpStatus
        );
        writeJsonResponse(resp, static_cast<int>(httpStatus), envelope);
        co_return;
    }

    writeJsonResponse(resp, 404, utilxx_base::Json{{"error", "not_found"}});
    co_return;
}

// ---------------------------------------------------------------------------
// 事件流
// ---------------------------------------------------------------------------

asio::awaitable<void> ControlPlane::handleStream(
    utilxx::HttpServer::Request&                   req,
    std::shared_ptr<utilxx::HttpServer::SseWriter> writer
) {
    if (!writer) {
        co_return;
    }
    // SSE 路由拿不到对端地址, 因此这里必须凭据有效 (本机命令行从注册文件带令牌)
    AuthRequest authRequest;
    authRequest.local      = false;
    authRequest.credential = queryParam(req.target(), "password");
    if (authRequest.credential.empty()) {
        authRequest.credential = queryParam(req.target(), "token");
    }
    if (authRequest.credential.empty()) {
        const auto authorization = headerOf(req, "Authorization");
        constexpr std::string_view kBearer = "Bearer ";
        if (authorization.size() > kBearer.size() && authorization.starts_with(kBearer)) {
            authRequest.credential = std::string{authorization.substr(kBearer.size())};
        }
    }
    if (authRequest.credential.empty()) {
        authRequest.credential = std::string{headerOf(req, "X-Agentxx-Password")};
    }
    authRequest.allowAsk = false;
    const auto authResult = auth_.authorize(authRequest);
    if (!authResult.ok) {
        utilxx_base::Json body = utilxx_base::Json::object();
        body["ok"]             = false;
        body["error"]          = utilxx_base::Json::object();
        body["error"]["code"]  = "need_token";
        body["error"]["message"] = "事件流必须带凭据";
        co_await writer->writeResponse(
            http::status::unauthorized,
            "application/json; charset=utf-8",
            body.dump()
        );
        co_return;
    }

    std::set<std::string> types;
    if (auto typesText = queryParam(req.target(), "types"); !typesText.empty()) {
        size_t pos = 0;
        while (pos <= typesText.size()) {
            auto comma = typesText.find(',', pos);
            auto item  = typesText.substr(
                pos,
                comma == std::string::npos ? std::string::npos : comma - pos
            );
            if (!item.empty()) {
                types.insert(item);
            }
            if (comma == std::string::npos) {
                break;
            }
            pos = comma + 1;
        }
    }
    const auto sessionFilter = queryParam(req.target(), "session");
    const auto until         = queryParam(req.target(), "until");
    int64_t    maxMs         = 0;
    if (auto timeoutText = queryParam(req.target(), "timeoutMs"); !timeoutText.empty()) {
        try {
            maxMs = std::stoll(timeoutText);
        } catch (...) {
            maxMs = 0;
        }
    }

    using Queue = asio::experimental::concurrent_channel<
        void(utilxx_base::AsioErrorCode, std::pair<std::string, std::string>)>;
    auto queue = std::make_shared<Queue>(co_await asio::this_coro::executor, 1024);
    const size_t subscription = subscribeStream(sessionFilter, types, queue);
    if (subscription == 0) {
        co_await writer->close();
        co_return;
    }

    utilxx_base::Json ready = utilxx_base::Json::object();
    ready["runtimeId"]      = runtimeId();
    ready["session"]        = sessionFilter;
    ready["seq"]            = 0;
    if (!co_await writer->writeEvent("ready", ready.dump())) {
        unsubscribeStream(subscription);
        co_return;
    }

    const auto startMs = std::chrono::steady_clock::now();
    auto       ex      = co_await asio::this_coro::executor;
    bool       closing = false;
    while (!closing) {
        auto received = co_await agentxx::util::catchErrorAsync<
            std::optional<std::pair<std::string, std::string>>>(
            [&]() -> asio::awaitable<std::optional<std::pair<std::string, std::string>>> {
                asio::steady_timer timer(ex);
                timer.expires_after(std::chrono::milliseconds{kStreamHeartbeatMs});
                timer.async_wait([queue](const utilxx_base::AsioErrorCode& ec) {
                    if (ec) {
                        return;
                    }
                    queue->try_send(
                        utilxx_base::AsioErrorCode{},
                        std::pair<std::string, std::string>{"heartbeat", "{}"}
                    );
                });
                auto value = co_await queue->async_receive(asio::use_awaitable);
                timer.cancel();
                co_return value;
            },
            [&](std::string) -> asio::awaitable<
                std::optional<std::pair<std::string, std::string>>> {
                co_return std::nullopt;
            }
        );
        if (!received.has_value()) {
            break;
        }
        const auto& [event, data] = *received;
        if (!co_await writer->writeEvent(event, data)) {
            break;
        }
        if (until == "turn_end" && event == "turn_result") {
            break;
        }
        if (event == "heartbeat") {
            if (maxMs > 0) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - startMs
                )
                                         .count();
                if (elapsed >= maxMs) {
                    break;
                }
            }
        }
    }
    unsubscribeStream(subscription);
    co_await writer->close();
    co_return;
}

} // namespace control
} // namespace agentxx
