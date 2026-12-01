#include "agentxx-client/control/cli_client.h"

#include "agentxx/control/constants.h"
#include "agentxx/control/identity.h"
#include "agentxx/control/json_util.h"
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

CliReply doRequest(
    std::string_view method,
    std::string_view url,
    std::string_view body,
    utilxx::HeaderMap headers,
    int              timeoutSeconds
) {
    asio::io_context ioCtx;
    CliReply         reply;
    bool             done = false;
    asio::co_spawn(
        ioCtx,
        [&]() -> asio::awaitable<void> {
            utilxx::RequestConfig config;
            const auto            timeout
                = std::chrono::seconds{timeoutSeconds > 0 ? timeoutSeconds : 30};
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

} // namespace

CliTarget makeRemoteTarget(std::string_view address, std::string_view credential) {
    CliTarget target;
    std::string text{address};
    if (!text.starts_with("http://") && !text.starts_with("https://")) {
        text = "http://" + text;
    }
    target.baseUrl    = std::move(text);
    target.credential = std::string{credential};
    target.local      = false;
    return target;
}

std::optional<CliTarget> resolveCliTarget(
    std::string_view                       registryDir,
    std::string_view                       explicitTarget,
    std::string_view                       credential,
    std::string&                           error,
    std::vector<control::RuntimeIdentity>& candidates
) {
    candidates.clear();
    auto entries = control::listRuntimeFiles(registryDir);
    const int64_t now = control::nowUnixMs();

    std::vector<std::pair<std::string, control::RuntimeIdentity>> alive;
    for (auto& [path, identity] : entries) {
        if (control::isRuntimeFileStale(identity, now)) {
            std::error_code ec;
            fs::remove(path, ec);
            continue;
        }
        alive.emplace_back(std::move(path), std::move(identity));
    }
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
    auto                                    entries = control::listRuntimeFiles(registryDir);
    const int64_t                           now     = control::nowUnixMs();
    const auto                              cwd     = currentWorkDir();
    std::optional<control::RuntimeIdentity> pick;
    for (auto& [path, identity] : entries) {
        if (control::isRuntimeFileStale(identity, now)) {
            std::error_code ec;
            fs::remove(path, ec);
            continue;
        }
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
        const auto address = device.value("address", std::string{});
        const auto port    = device.value("port", 0);
        if (address.empty() || port <= 0) {
            continue;
        }
        if (cid == deviceId || (!name.empty() && name == deviceId)) {
            return makeRemoteTarget(fmt::format("{}:{}", address, port), credential);
        }
        list += fmt::format(
            "  {:<12} {:<10} {}:{} {}\n",
            cid,
            device.value("app", std::string{}),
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

    asio::io_context ioCtx;
    bool             finished = false;
    asio::co_spawn(
        ioCtx,
        [&]() -> asio::awaitable<void> {
            utilxx::RequestConfig config;
            config.keepAlive        = false;
            config.connectTimeout   = std::chrono::seconds{10};
            config.readChunkTimeout = std::chrono::seconds{
                maxSeconds > 0 ? maxSeconds : 120
            };
            auto headers = buildHeaders(target.credential, {});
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
                            // SSE 帧: `event: x\ndata: y\n\n`
                            std::string_view event;
                            std::string_view data;
                            size_t           pos = 0;
                            while (pos < chunk.size()) {
                                auto lineEnd = chunk.find('\n', pos);
                                auto line    = chunk.substr(
                                    pos,
                                    lineEnd == std::string_view::npos ? std::string_view::npos
                                                                      : lineEnd - pos
                                );
                                if (line.starts_with("event: ")) {
                                    event = line.substr(7);
                                } else if (line.starts_with("data: ")) {
                                    data = line.substr(6);
                                }
                                if (lineEnd == std::string_view::npos) {
                                    break;
                                }
                                pos = lineEnd + 1;
                            }
                            if (event.empty() && data.empty()) {
                                return false;
                            }
                            return onEvent(event, data);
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
