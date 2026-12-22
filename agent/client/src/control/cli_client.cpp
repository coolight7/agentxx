#include "agentxx-client/control/cli_client.h"

#include "agentxx/control/constants.h"
#include "agentxx/control/identity.h"
#include "agentxx/control/json_util.h"
#include "agentxx/control/net_peer.h"
#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/post.hpp"
#include "asio/steady_timer.hpp"
#include "fmt/format.h"
#include "utilxx/http_client.h"
#include "asio/redirect_error.hpp"
#include "asio/use_awaitable.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>

namespace agentxx {
namespace client {

namespace {

namespace fs = std::filesystem;

std::string currentWorkDir() {
    std::error_code ec;
    auto            path = fs::current_path(ec);
    if (ec) {
        return {};
    }
    return path.lexically_normal().generic_string();
}

/// 把监听地址变成可连的地址 (绑定 0.0.0.0 时连回环)
std::string connectHost(std::string_view listenAddress) {
    if (listenAddress.empty() || listenAddress == "0.0.0.0" || listenAddress == "::") {
        return "127.0.0.1";
    }
    if (listenAddress == "::1") {
        return "[::1]";
    }
    return std::string{listenAddress};
}

utilxx::HeaderMap buildHeaders(std::string_view credential, std::string_view clientKind) {
    utilxx::HeaderMap headers;
    if (!credential.empty()) {
        headers.set("Authorization", "Bearer " + std::string{credential});
    }
    if (!clientKind.empty()) {
        headers.set(std::string{control::kHeaderClientKind}, std::string{clientKind});
    }
    return headers;
}

/// 命令行进程内共用的 io_context
/// - 命令行一次只跑一个请求 (`doRequest` / `streamEvents` 都同步跑完才返回), 共用一个即可
/// - 上一次 `run()` 返回后 context 已停住, 下次用前要 `restart()`
asio::io_context& cliIoContext() {
    static asio::io_context ctx;
    return ctx;
}

CliReply doRequest(
    std::string_view method,
    std::string_view url,
    std::string_view body,
    utilxx::HeaderMap headers,
    int              timeoutSeconds
) {
    auto& ioCtx = cliIoContext();
    ioCtx.restart();

    CliReply reply;
    bool     done = false;
    asio::co_spawn(
        ioCtx,
        [&]() -> asio::awaitable<void> {
            utilxx::RequestConfig config;
            // 小于等于 0 表示“这次调用不设上限” (`cli send` 等一整轮回答就是这种):
            // 连接仍按 10 秒失败, 读数据间隔给一小时兑底, 不能按 30 秒默认值断掉长回答
            const auto timeout = timeoutSeconds > 0 ? std::chrono::seconds{timeoutSeconds}
                                                    : std::chrono::seconds{3600};
            config.connectTimeout   = std::min(timeout, std::chrono::seconds{10});
            config.readChunkTimeout = timeout;
            auto result             = co_await agentxx::util::catchErrorAsync<
                std::expected<utilxx::HttpResponse, std::string>>(
                [&]() -> asio::awaitable<std::expected<utilxx::HttpResponse, std::string>> {
                    co_return co_await utilxx::HttpClient::requestAsync(
                        method,
                        url,
                        body,
                        "application/json",
                        headers,
                        config
                    );
                },
                [&](std::string errmsg)
                    -> asio::awaitable<std::expected<utilxx::HttpResponse, std::string>> {
                    co_return std::unexpected(std::move(errmsg));
                }
            );
            if (!result.has_value()) {
                reply.error       = result.error();
                reply.transportOk = false;
            } else {
                reply.transportOk = true;
                reply.status      = result->status;
                reply.rawBody     = result->body;
                reply.body        = control::parseJsonSafe(result->body);
            }
            co_return;
        },
        [&done](std::exception_ptr) {
            done = true;
        }
    );
    ioCtx.run();
    if (!done && reply.status == 0 && reply.error.empty()) {
        reply.error = "请求未完成";
    }
    return reply;
}

/// 把一个扁平 JSON 应答包成 CLI 信封 (`/info` 不带信封)
CliReply wrapFlat(const CliReply& raw, std::string_view cmd) {
    CliReply reply;
    reply.transportOk = raw.transportOk;
    reply.status      = raw.status;
    reply.error       = raw.error;
    reply.rawBody     = raw.rawBody;
    utilxx_base::Json out = utilxx_base::Json::object();
    out["cmd"]            = std::string{cmd};
    if (raw.transportOk && raw.status == 200 && raw.body.is_object()) {
        out["ok"]   = true;
        out["data"] = raw.body;
        reply.body  = std::move(out);
        return reply;
    }
    out["ok"]            = false;
    out["error"]         = utilxx_base::Json::object();
    out["error"]["code"] = raw.status == 404 ? "unsupported" : "internal";
    out["error"]["message"] = raw.error.empty()
                                   ? fmt::format("对端返回 HTTP {}", raw.status)
                                   : raw.error;
    reply.body = std::move(out);
    return reply;
}

} // namespace

CliTarget makeRemoteTarget(std::string_view address, std::string_view credential) {
    CliTarget target;
    std::string text{address};
    if (!text.starts_with("http://") && !text.starts_with("https://")) {
        text = "http://" + text;
    }
    target.baseUrl    = std::move(text);
    target.credential = std::string{credential};
    // 本机地址 (回环或本机网卡) 与服务端同一套判定: 服务端免密, 这里也就不要求凭据
    std::string_view hostPort = target.baseUrl;
    if (auto pos = hostPort.find("://"); pos != std::string_view::npos) {
        hostPort.remove_prefix(pos + 3);
    }
    if (auto pos = hostPort.find('/'); pos != std::string_view::npos) {
        hostPort = hostPort.substr(0, pos);
    }
    target.local = control::isLocalPeer(hostPort);
    return target;
}

std::vector<std::pair<std::string, control::RuntimeIdentity>>
enumerateRuntimeFiles(std::string_view registryDir) {
    auto          entries = control::listRuntimeFiles(registryDir);
    const int64_t now     = control::nowUnixMs();
    std::vector<std::pair<std::string, control::RuntimeIdentity>> alive;
    for (auto& [path, identity] : entries) {
        if (control::isRuntimeFileStale(identity, now)) {
            std::error_code ec;
            fs::remove(path, ec);
            continue;
        }
        alive.emplace_back(std::move(path), std::move(identity));
    }
    return alive;
}

std::optional<CliTarget> resolveCliTarget(
    std::string_view                       registryDir,
    std::string_view                       explicitTarget,
    std::string_view                       credential,
    std::string&                           error,
    std::vector<control::RuntimeIdentity>& candidates
) {
    candidates.clear();
    auto alive = enumerateRuntimeFiles(registryDir);
    for (const auto& [path, identity] : alive) {
        (void)path;
        candidates.push_back(identity);
    }

    auto makeLocal = [&](const control::RuntimeIdentity& identity) {
        CliTarget target;
        target.runtimeId  = identity.runtimeId;
        target.identity   = identity;
        target.local      = true;
        // 本机命令行的凭据用注册文件里的本机令牌: 事件流这类拿不到对端地址的
        // 入口必须带凭据
        target.credential = identity.token;
        target.baseUrl    = fmt::format(
            "http://{}:{}",
            connectHost(identity.httpAddress),
            identity.httpPort
        );
        return target;
    };

    if (!explicitTarget.empty()) {
        const std::string wanted{explicitTarget};
        // `ip:port` 形式
        if (wanted.find(':') != std::string::npos && !wanted.starts_with("ax-")) {
            return makeRemoteTarget(wanted, credential);
        }
        for (const auto& [path, identity] : alive) {
            (void)path;
            if (identity.runtimeId == wanted || identity.displayName == wanted) {
                return makeLocal(identity);
            }
        }
        error = fmt::format("找不到目标: {}", wanted);
        return std::nullopt;
    }

    // 当前工作目录匹配
    const auto cwd = currentWorkDir();
    std::vector<control::RuntimeIdentity> sameDir;
    for (const auto& [path, identity] : alive) {
        (void)path;
        if (!cwd.empty() && identity.workDir == cwd) {
            sameDir.push_back(identity);
        }
    }
    if (sameDir.size() == 1) {
        return makeLocal(sameDir.front());
    }
    if (alive.size() == 1) {
        return makeLocal(alive.front().second);
    }
    if (alive.empty()) {
        error = "没有运行中的 agentxx (先启动 `agentxx tui` 或 `agentxx server`)";
        return std::nullopt;
    }
    std::string list;
    for (const auto& [path, identity] : alive) {
        (void)path;
        list += fmt::format(
            "  {} {} {}\n",
            identity.runtimeId,
            identity.mode.empty() ? std::string{"?"} : identity.mode,
            identity.workDir
        );
    }
    error = fmt::format("本机有 {} 个 agentxx, 请用 --target 指定:\n{}", alive.size(), list);
    return std::nullopt;
}

std::optional<utilxx_base::Json>
    queryLanDevices(std::string_view registryDir, std::string& error) {
    // 发现表在 agent 端, 所以先找一个本机 runtime 帮我们查一次
    const auto                              cwd = currentWorkDir();
    std::optional<control::RuntimeIdentity> pick;
    for (const auto& [path, identity] : enumerateRuntimeFiles(registryDir)) {
        (void)path;
        if (identity.httpPort == 0) {
            continue;
        }
        if (!cwd.empty() && identity.workDir == cwd) {
            pick = identity;
            break;
        }
        if (!pick.has_value()) {
            pick = identity;
        }
    }
    if (!pick.has_value()) {
        error = "没有运行中的 agentxx, 无法查局域网设备 (先启动 `agentxx tui` 或 `agentxx server`)";
        return std::nullopt;
    }
    CliTarget local;
    local.runtimeId  = pick->runtimeId;
    local.identity   = *pick;
    local.local      = true;
    local.credential = pick->token;
    local.baseUrl    = fmt::format(
        "http://{}:{}",
        connectHost(pick->httpAddress),
        pick->httpPort
    );
    utilxx_base::Json args  = utilxx_base::Json::object();
    args["refresh"]         = true;
    auto reply              = callCliCommand(local, "lan.devices", std::move(args), {}, 10);
    if (!reply.ok()) {
        error = reply.errorMessage().empty() ? std::string{"查不到局域网设备"} : reply.errorMessage();
        return std::nullopt;
    }
    return reply.body.value("data", utilxx_base::Json::object());
}

std::optional<CliTarget> resolveLanTarget(
    std::string_view registryDir,
    std::string_view deviceId,
    std::string_view credential,
    std::string&     error
) {
    auto data = queryLanDevices(registryDir, error);
    if (!data.has_value()) {
        return std::nullopt;
    }
    std::string list;
    for (const auto& device : data->value("devices", utilxx_base::Json::array())) {
        const auto cid     = device.value("cid", std::string{});
        const auto name    = device.value("name", std::string{});
        std::string address = device.value("address", std::string{});
        int         port    = device.value("port", 0);
        if (port <= 0) {
            // 手工添加的设备把 `ip:port` 整串放进 address, 这里拆分
            if (auto colon = address.rfind(':'); colon != std::string::npos) {
                port = std::atoi(address.c_str() + colon + 1);
                address.resize(colon);
            }
        }
        if (address.empty() || port <= 0) {
            continue;
        }
        if (cid == deviceId || (!name.empty() && name == deviceId)) {
            auto target       = makeRemoteTarget(fmt::format("{}:{}", address, port), credential);
            target.runtimeId  = cid;
            target.appType    = device.value("appType", 0);
            target.deviceName = name;
            return target;
        }
        list += fmt::format(
            "  {:<12} {:<10} {}:{} {}\n",
            cid,
            device.value("app", std::string{}).empty()
                ? device.value("appName", std::string{})
                : device.value("app", std::string{}),
            address,
            port,
            name
        );
    }
    if (list.empty()) {
        error = fmt::format("局域网里还没看到设备 {} (对方要开着, 且在同一网段)", std::string{deviceId});
    } else {
        error = fmt::format("局域网里没有设备 {}，当前看到:\n{}", std::string{deviceId}, list);
    }
    return std::nullopt;
}

CliReply callCliCommand(
    const CliTarget&  target,
    std::string_view  cmd,
    utilxx_base::Json args,
    std::string_view  sessionId,
    int               timeoutSeconds,
    std::string_view  clientKind
) {
    // 一律走 agentxx 自己的 `/cli`; 对方的身份与用法由 `/info` 与 `/help` 回答
    utilxx_base::Json body = utilxx_base::Json::object();
    body["cmd"]            = std::string{cmd};
    body["args"]           = args.is_object() ? std::move(args) : utilxx_base::Json::object();
    if (!sessionId.empty()) {
        body["sessionId"] = std::string{sessionId};
    }
    return doRequest(
        "POST",
        target.baseUrl + std::string{control::kRouteCli},
        body.dump(),
        buildHeaders(target.credential, clientKind),
        timeoutSeconds
    );
}

CliReply callCliGet(const CliTarget& target, std::string_view path, int timeoutSeconds) {
    return doRequest(
        "GET",
        target.baseUrl + std::string{path},
        "",
        buildHeaders(target.credential, {}),
        timeoutSeconds
    );
}

CliReply peerInfo(const CliTarget& target, int timeoutSeconds) {
    auto raw = doRequest(
        "GET",
        target.baseUrl + std::string{control::kRouteInfo},
        "",
        buildHeaders(target.credential, {}),
        timeoutSeconds
    );
    return wrapFlat(raw, "app.info");
}

CliReply peerHelp(const CliTarget& target, std::string_view topic, int timeoutSeconds) {
    std::string url = target.baseUrl + std::string{control::kRouteHelp};
    if (!topic.empty()) {
        url += "?topic=" + std::string{topic};
    }
    auto raw = doRequest("GET", url, "", buildHeaders(target.credential, {}), timeoutSeconds);

    CliReply reply;
    reply.transportOk = raw.transportOk;
    reply.status      = raw.status;
    reply.error       = raw.error;
    reply.rawBody     = raw.rawBody;

    utilxx_base::Json out = utilxx_base::Json::object();
    out["cmd"]            = "help";
    if (raw.transportOk && raw.status == 200) {
        utilxx_base::Json data = utilxx_base::Json::object();
        data["text"]           = raw.rawBody;
        out["ok"]              = true;
        out["data"]            = std::move(data);
        reply.body             = std::move(out);
        return reply;
    }
    out["ok"]               = false;
    out["error"]            = utilxx_base::Json::object();
    out["error"]["code"]    = raw.status == 404 ? "unknown_topic" : "internal";
    out["error"]["message"] = raw.error.empty() ? raw.rawBody : raw.error;
    reply.body              = std::move(out);
    return reply;
}

CliReply forwardDeepLink(
    const CliTarget& target,
    std::string_view uri,
    bool             wait,
    int              timeoutSeconds
) {
    utilxx_base::Json body = utilxx_base::Json::object();
    body["uri"]            = std::string{uri};
    body["wait"]           = wait;
    return doRequest(
        "POST",
        target.baseUrl + std::string{control::kRouteCli},
        body.dump(),
        buildHeaders(target.credential, "deeplink"),
        timeoutSeconds
    );
}

bool streamEvents(
    const CliTarget&                                                          target,
    std::string_view                                                          sessionId,
    std::string_view                                                          types,
    int64_t                                                                   maxSeconds,
    const std::function<bool(std::string_view event, std::string_view data)>& onEvent
) {
    std::string url = target.baseUrl + std::string{control::kRouteCliStream};
    std::string query;
    if (!sessionId.empty()) {
        query += "session=" + utilxx::HttpClient::urlEncode(sessionId);
    }
    if (!types.empty()) {
        if (!query.empty()) {
            query += "&";
        }
        query += "types=" + utilxx::HttpClient::urlEncode(types);
    }
    if (!query.empty()) {
        url += "?" + query;
    }

    auto& ioCtx = cliIoContext();
    ioCtx.restart();

    bool finished = false;
    asio::co_spawn(
        ioCtx,
        [&]() -> asio::awaitable<void> {
            utilxx::RequestConfig config;
            config.keepAlive      = false;
            config.connectTimeout = std::chrono::seconds{10};
            // 服务端每 kStreamHeartbeatMs 发一条心跳; 读数据间隔给心跳的几倍,
            // 连续几次没收到新数据才判断开
            config.readChunkTimeout = maxSeconds > 0
                                          ? std::chrono::milliseconds{std::chrono::seconds{maxSeconds}}
                                          : std::chrono::milliseconds{control::kStreamHeartbeatMs * 4};
            auto headers = buildHeaders(target.credential, {});
            // 半个帧要留到下一段再拼: buffer 存未处理的字节, 两个字段存跨段累积的值
            std::string buffer;
            std::string frameEvent;
            std::string frameData;
            co_await agentxx::util::catchErrorAsync<bool>(
                [&]() -> asio::awaitable<bool> {
                    co_await utilxx::HttpClient::requestSseAsync(
                        "GET",
                        url,
                        std::string{},
                        std::string{},
                        headers,
                        config,
                        [&](std::string_view chunk) -> bool {
                            // SSE 帧可能被 TCP 拆成多段到达: 半帧必须留在 buffer 里,
                            // 只有读到空行 (帧结束) 才派发。按段解析会把半帧当成空事件,
                            // 首帧之后就再没有事件送达。
                            buffer.append(chunk);
                            bool   stop = false;
                            size_t pos  = 0;
                            while (true) {
                                const auto lineEnd = buffer.find('\n', pos);
                                if (lineEnd == std::string::npos) {
                                    break;
                                }
                                auto line = std::string_view{buffer}.substr(pos, lineEnd - pos);
                                pos       = lineEnd + 1;
                                if (!line.empty() && line.back() == '\r') {
                                    line.remove_suffix(1);
                                }
                                if (line.empty()) {
                                    // 空行分隔帧: 派发上一帧 (没有字段的空帧直接跳过)
                                    if (!frameEvent.empty() || !frameData.empty()) {
                                        stop = !onEvent(frameEvent, frameData);
                                    }
                                    frameEvent.clear();
                                    frameData.clear();
                                    if (stop) {
                                        break;
                                    }
                                    continue;
                                }
                                if (line.starts_with("event:")) {
                                    line.remove_prefix(6);
                                    if (!line.empty() && line.front() == ' ') {
                                        line.remove_prefix(1);
                                    }
                                    frameEvent.assign(line);
                                } else if (line.starts_with("data:")) {
                                    line.remove_prefix(5);
                                    if (!line.empty() && line.front() == ' ') {
                                        line.remove_prefix(1);
                                    }
                                    frameData.assign(line);
                                }
                            }
                            // 没凑满一行的尾巴留到下一段接着拼
                            buffer.erase(0, pos);
                            // 回调返回 true 表示“流已结束”: 这里只在调用方要求停时返回 true
                            return stop;
                        }
                    );
                    co_return true;
                },
                [&](std::string errmsg) -> asio::awaitable<bool> {
                    if (!errmsg.empty()) {
                        std::cerr << "[cli] 事件流中断: " << errmsg << "\n";
                    }
                    co_return false;
                }
            );
            finished = true;
            co_return;
        },
        asio::detached
    );
    if (maxSeconds > 0) {
        asio::co_spawn(
            ioCtx,
            [&]() -> asio::awaitable<void> {
                asio::steady_timer timer(co_await asio::this_coro::executor);
                timer.expires_after(std::chrono::seconds{maxSeconds});
                utilxx_base::AsioErrorCode ec;
                co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                ioCtx.stop();
                co_return;
            },
            asio::detached
        );
    }
    ioCtx.run();
    return finished;
}

} // namespace client
} // namespace agentxx
