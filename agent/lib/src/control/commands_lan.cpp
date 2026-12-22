/// 局域网命令: 发现表、对端查询、远程令牌与手工设备
#include "command_handlers.h"
#include "command_util.h"

#include "agentxx/control/control_plane.h"
#include "agentxx/control/discovery.h"
#include "agentxx/control/json_util.h"
#include "agentxx/control/peer_store.h"
#include "agentxx/util/exception.h"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx/http_client.h"
#include <chrono>

namespace agentxx {
namespace control {

using detail::argBool;
using detail::argInt;
using detail::argString;

namespace {

/// 把 `ip:port` 或发现表里的设备 id 解成可连地址 (空 = 找不到)
std::string deviceAddress(const std::shared_ptr<Discovery>& discovery, std::string_view target) {
    std::string text{target};
    if (text.find(':') != std::string::npos) {
        return text;
    }
    if (!discovery) {
        return {};
    }
    for (const auto& device : discovery->devices()) {
        if (device.cid == target) {
            return fmt::format("{}:{}", device.address, device.port);
        }
    }
    return {};
}

/// 对 Peer 发一个 GET (`/info`、`/help` 这类公开端点用)
asio::awaitable<std::expected<utilxx::HttpResponse, std::string>> peerGet(
    std::string        address,
    std::string        path,
    const std::string& credential,
    int                timeoutSeconds
) {
    utilxx::HeaderMap headers;
    if (!credential.empty()) {
        headers.set("Authorization", "Bearer " + credential);
    }
    utilxx::RequestConfig config;
    config.connectTimeout   = std::chrono::seconds{5};
    config.readChunkTimeout = std::chrono::seconds{timeoutSeconds};
    co_return co_await agentxx::util::catchErrorToUnexpectedAsync<utilxx::HttpResponse>(
        [&]() -> asio::awaitable<std::expected<utilxx::HttpResponse, std::string>> {
            co_return co_await utilxx::HttpClient::requestAsync(
                "GET",
                "http://" + address + path,
                "",
                "application/json",
                headers,
                config
            );
        }
    );
}

} // namespace

// ---------------------------------------------------------------------------
// lan.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlCommands::cmdLanDevices(CommandCall& call) {
    auto discovery = plane_.discovery();
    if (!discovery) {
        utilxx_base::Json data = utilxx_base::Json::object();
        data["devices"]        = utilxx_base::Json::array();
        data["advertising"]    = false;
        data["note"]           = "局域网发现未启动 (绑定回环地址或 5353 被占用)";
        co_return CommandOutcome::success(std::move(data));
    }
    // `refresh` 是布尔参数 (命令表里声明的类型), 传数字会在参数检查处就被回 invalidArgs
    const bool refresh = argBool(call.args, "refresh", false);
    if (refresh) {
        // 主动查一轮后等应答: mDNS 应答是异步的, 不等就返回拿到的是上一轮的快照,
        // 刚启动或刚换网时命令行会看到空表
        // - 不等固定时长: 表里设备数一旦停止变化 (静默 kSettleMs) 就返回, 固定等
        //   一两秒会让每次调用都卡在那里
        // - 封顶 kMaxWaitMs: 对端慢或丢包时不让调用方一直挂着
        constexpr int64_t kSettleMs  = 150;
        constexpr int64_t kMaxWaitMs = 1200;
        constexpr int64_t kPollMs    = 50;
        discovery->refresh();
        auto    ex        = co_await asio::this_coro::executor;
        auto    lastCount = discovery->devices().size();
        int64_t waitedMs  = 0;
        int64_t stableMs  = 0;
        while (waitedMs < kMaxWaitMs && stableMs < kSettleMs) {
            asio::steady_timer timer(ex);
            timer.expires_after(std::chrono::milliseconds{kPollMs});
            utilxx_base::AsioErrorCode ec;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                break;
            }
            waitedMs += kPollMs;
            const auto count = discovery->devices().size();
            if (count == lastCount) {
                stableMs += kPollMs;
                continue;
            }
            lastCount = count;
            stableMs  = 0;
        }
    }
    utilxx_base::Json devices = utilxx_base::Json::array();
    for (const auto& device : discovery->devices()) {
        if (device.offline && !device.manual) {
            continue;
        }
        devices.push_back(device.toJson());
    }
    utilxx_base::Json data  = utilxx_base::Json::object();
    data["devices"]         = std::move(devices);
    data["advertising"]     = discovery->advertising();
    data["browseAvailable"] = discovery->browseAvailable();
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdLanStatus(CommandCall& call) {
    (void)call;
    auto              discovery = plane_.discovery();
    utilxx_base::Json data      = utilxx_base::Json::object();
    data["advertising"]         = discovery != nullptr && discovery->advertising();
    data["browseAvailable"]     = discovery != nullptr && discovery->browseAvailable();
    data["port"]                = static_cast<int>(plane_.port());
    data["peers"]
        = discovery == nullptr ? 0 : static_cast<int>(discovery->devices().size());
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdLanSend(CommandCall& call) {
    const auto target = argString(call.args, "target");
    const auto cmd    = argString(call.args, "cmd");
    if (target.empty() || cmd.empty()) {
        co_return CommandOutcome::failure(
            CommandError::InvalidArgs,
            "需要 target 与 cmd",
            target.empty() ? "target" : "cmd"
        );
    }
    // 目标可以是 `ip:port`, 也可以是发现表里的设备 id
    std::string address = target;
    if (address.find(':') == std::string::npos) {
        auto discovery = plane_.discovery();
        if (!discovery) {
            co_return CommandOutcome::failure(
                CommandError::InvalidArgs,
                "目标设备不可达",
                "target"
            );
        }
        std::string found;
        for (const auto& device : discovery->devices()) {
            if (device.cid == target) {
                found = fmt::format("{}:{}", device.address, device.port);
                break;
            }
        }
        if (found.empty()) {
            co_return CommandOutcome::failure(
                CommandError::InvalidArgs,
                "目标设备不在列表里",
                "target"
            );
        }
        address = found;
    }

    utilxx_base::Json request = utilxx_base::Json::object();
    request["cmd"]            = cmd;
    request["args"] = call.args.is_object() ? call.args.value("args", utilxx_base::Json::object())
                                            : utilxx_base::Json::object();
    utilxx::HeaderMap headers;
    if (auto credential = argString(call.args, "password"); !credential.empty()) {
        headers.set("Authorization", "Bearer " + credential);
    }
    utilxx::RequestConfig httpConfig;
    httpConfig.connectTimeout   = std::chrono::seconds{5};
    httpConfig.readChunkTimeout = std::chrono::seconds{30};
    auto response = co_await agentxx::util::catchErrorToUnexpectedAsync<utilxx::HttpResponse>(
        [&]() -> asio::awaitable<std::expected<utilxx::HttpResponse, std::string>> {
            co_return co_await utilxx::HttpClient::requestAsync(
                "POST",
                "http://" + address + "/cli",
                request.dump(),
                "application/json",
                headers,
                httpConfig
            );
        }
    );
    if (!response.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, response.error());
    }
    auto              body = parseJsonSafe(response->body);
    utilxx_base::Json data = utilxx_base::Json::object();
    data["status"]         = response->status;
    data["reply"]          = body;
    if (response->status != 200) {
        co_return CommandOutcome::failure(
            CommandError::Internal,
            fmt::format("目标返回 HTTP {}", response->status)
        );
    }
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdLanInfo(CommandCall& call) {
    const auto target = argString(call.args, "target");
    if (target.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "需要 target", "target");
    }
    const auto address = deviceAddress(plane_.discovery(), target);
    if (address.empty()) {
        co_return CommandOutcome::failure(
            CommandError::InvalidArgs,
            "目标设备不在列表里",
            "target"
        );
    }
    // 远程来源只允许按发现表里的设备 id 查: 否则就成了“让运行时去请求任意地址”
    if (!call.fromLocal && target.find(':') != std::string::npos) {
        co_return CommandOutcome::failure(
            CommandError::PermissionDenied,
            "远程来源只能按局域网发现表里的设备 id 查",
            "target"
        );
    }
    const auto credential = argString(call.args, "password");

    auto response = co_await peerGet(address, std::string{kRouteInfo}, credential, 10);
    if (!response.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, response.error());
    }
    // 只问 `/info`: 没有就是没有, 不拿另一种格式的数据冒充回答
    if (response->status != 200) {
        co_return CommandOutcome::failure(
            response->status == 404 ? CommandError::Unsupported : CommandError::Internal,
            response->status == 404 ? std::string{"目标没有 /info"}
                                    : fmt::format("目标返回 HTTP {}", response->status)
        );
    }
    auto body = parseJsonSafe(response->body);
    if (!body.is_object()) {
        co_return CommandOutcome::failure(CommandError::Internal, "/info 返回的不是 JSON 对象");
    }

    utilxx_base::Json data = utilxx_base::Json::object();
    data["target"]         = address;
    data["source"]         = "info";
    data["info"]           = std::move(body);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdLanHelp(CommandCall& call) {
    const auto target = argString(call.args, "target");
    if (target.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "需要 target", "target");
    }
    const auto address = deviceAddress(plane_.discovery(), target);
    if (address.empty()) {
        co_return CommandOutcome::failure(
            CommandError::InvalidArgs,
            "目标设备不在列表里",
            "target"
        );
    }
    // 与 lan.info 同一条限制: 远程来源不能用 ip:port 让运行时探任意地址
    if (!call.fromLocal && target.find(':') != std::string::npos) {
        co_return CommandOutcome::failure(
            CommandError::PermissionDenied,
            "远程来源只能按局域网发现表里的设备 id 查",
            "target"
        );
    }
    const auto topic = argString(call.args, "topic");
    // topic 只允许字母/数字/下划线/短横线: 它要拼进查询串, 不做 URL 编码
    for (const char ch : topic) {
        const bool ok
            = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) {
            co_return CommandOutcome::failure(
                CommandError::InvalidArgs,
                "topic 只能用小写字母、数字、下划线、短横线",
                "topic"
            );
        }
    }

    std::string path{kRouteHelp};
    if (!topic.empty()) {
        path += "?topic=" + topic;
    }
    auto response = co_await peerGet(address, path, argString(call.args, "password"), 10);
    if (!response.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, response.error());
    }
    if (response->status != 200) {
        co_return CommandOutcome::failure(
            CommandError::Unsupported,
            fmt::format("目标返回 HTTP {}", response->status)
        );
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["target"]         = address;
    data["topic"]          = topic;
    // 说明文本可能很长, 设一个上限以免一次回几十 MB
    data["text"] = response->body.substr(0, 64 * 1024);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdLanTokenList(CommandCall& call) {
    (void)call;
    utilxx_base::Json tokens = utilxx_base::Json::array();
    if (auto tokenStore = plane_.tokenStore()) {
        for (const auto& token : tokenStore->list()) {
            utilxx_base::Json item = utilxx_base::Json::object();
            item["id"]             = token.id;
            item["name"]           = token.name;
            item["scope"]          = token.scope;
            item["issuedAtMs"]     = token.issuedAtMs;
            tokens.push_back(std::move(item));
        }
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["tokens"]         = std::move(tokens);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdLanTokenIssue(CommandCall& call) {
    const auto name  = argString(call.args, "name");
    const auto scope = argString(call.args, "scope");
    auto       tokenStore = plane_.tokenStore();
    if (!tokenStore) {
        co_return CommandOutcome::failure(CommandError::Unsupported, "没有令牌存储");
    }
    const auto        token = tokenStore->issue(name, scope.empty() ? std::string{"chat"} : scope);
    if (token.id.empty() || token.token.empty()) {
        co_return CommandOutcome::failure(CommandError::Internal, "令牌存储不可用或写入失败");
    }
    utilxx_base::Json data  = utilxx_base::Json::object();
    data["id"]              = token.id;
    data["name"]            = token.name;
    data["scope"]           = token.scope;
    data["token"]           = token.token;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdLanTokenRevoke(CommandCall& call) {
    const auto id         = argString(call.args, "id");
    auto       tokenStore = plane_.tokenStore();
    if (!id.empty() && tokenStore && tokenStore->revoke(id)) {
        co_return CommandOutcome::success(utilxx_base::Json::object());
    }
    co_return CommandOutcome::failure(CommandError::InvalidArgs, "令牌不存在", "id");
}

asio::awaitable<CommandOutcome> ControlCommands::cmdLanPeersAdd(CommandCall& call) {
    const auto address  = argString(call.args, "address");
    auto       peerStore = plane_.peerStore();
    if (address.empty() || !peerStore) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少地址", "address");
    }
    peerStore->addManualPeer(address, argString(call.args, "name"));
    if (auto discovery = plane_.discovery()) {
        discovery->setManualPeers(peerStore->manualPeers());
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlCommands::cmdLanPeersRemove(CommandCall& call) {
    const auto address   = argString(call.args, "address");
    auto       peerStore = plane_.peerStore();
    if (address.empty() || !peerStore) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少地址", "address");
    }
    peerStore->removeManualPeer(address);
    if (auto discovery = plane_.discovery()) {
        discovery->setManualPeers(peerStore->manualPeers());
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

} // namespace control
} // namespace agentxx
