/// 进程、模型、工具、后台任务、事件、局域网命令
///
/// 进程级命令不经会话控制器: 它们读的是 `AgentContext` / `AgentHost` / 事件中心 /
/// 发现表, 与具体会话无关。
#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/control/discovery.h"
#include "agentxx/control/identity.h"
#include "agentxx/control/json_util.h"
#include "agentxx/control/net_peer.h"
#include "agentxx/control/peer_store.h"
#include "agentxx/event/hub.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/tools/tool.h"
#include "agentxx/util/diagnostics.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/name_match.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "agentxx/util/tool_args_fix.h"
#include "agentxx/util/tool_result.h"
#include "agentxx/version.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx/http_client.h"
#include <algorithm>
#include <chrono>
#include <csignal>
#include <map>

namespace agentxx {
namespace control {

namespace {

std::string argString(const utilxx_base::Json& args, std::string_view key) {
    auto it = args.is_object() ? args.find(std::string{key}) : args.end();
    if (it == args.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

int64_t argInt(const utilxx_base::Json& args, std::string_view key, int64_t fallback = 0) {
    auto it = args.is_object() ? args.find(std::string{key}) : args.end();
    if (it == args.end() || !it->is_number()) {
        return fallback;
    }
    return it->get<int64_t>();
}

bool argBool(const utilxx_base::Json& args, std::string_view key, bool fallback = false) {
    auto it = args.is_object() ? args.find(std::string{key}) : args.end();
    if (it == args.end() || !it->is_boolean()) {
        return fallback;
    }
    return it->get<bool>();
}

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

/// 身份信息 (不含令牌) —— `/cli/ping`、`app.info`、`/active` 共用同一份字段
utilxx_base::Json identityJson(const RuntimeIdentity& identity, uint16_t port) {
    utilxx_base::Json out  = utilxx_base::Json::object();
    const int         http = static_cast<int>(port != 0 ? port : identity.httpPort);
    out["app"]             = std::string{kAppName};
    out["runtimeId"]       = identity.runtimeId;
    out["deviceId"]        = identity.deviceId;
    out["displayName"]     = identity.displayName;
    out["workDir"]         = identity.workDir;
    out["mode"]            = identity.mode;
    out["platform"]        = identity.platform;
    out["appVersion"]      = identity.appVersion;
    out["appType"]         = identity.appTypeId;
    out["controlProtocol"] = identity.controlProtocol;
    out["pid"]             = identity.pid;
    out["startedAtMs"]     = identity.startedAtMs;
    out["uiActiveMs"]      = identity.uiActiveMs;
    out["hasUi"]           = identity.hasUi;
    out["httpAddress"]     = identity.httpAddress;
    out["httpPort"]        = http;
    out["port"]            = http;
    out["capabilities"]    = utilxx_base::Json::array();
    for (const auto& cap : identity.capabilities) {
        out["capabilities"].push_back(cap);
    }
    return out;
}

/// 命令行参数声明 (命令表自描述用)
std::vector<CommandParam> params(std::initializer_list<CommandParam> list) {
    return std::vector<CommandParam>{list};
}

} // namespace

// ---------------------------------------------------------------------------
// app.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlPlane::cmdAppPing(CommandCall& call) {
    (void)call;
    const auto        identity = this->identity();
    utilxx_base::Json data     = identityJson(identity, port());
    data["ready"]              = started_.load(std::memory_order_acquire);
    data["defaultSession"]     = defaultSessionId_;
    data["sessionCount"]       = static_cast<int>(sessions_.size());
    utilxx_base::Json lan      = utilxx_base::Json::object();
    lan["advertising"]         = discovery_ != nullptr && discovery_->advertising();
    lan["browseAvailable"]     = discovery_ != nullptr && discovery_->browseAvailable();
    lan["httpPort"]            = static_cast<int>(port());
    data["lan"]                = std::move(lan);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdAppInfo(CommandCall& call) {
    (void)call;
    const auto identity = this->identity();
    co_return CommandOutcome::success(identityJson(identity, port()));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdAppCommands(CommandCall& call) {
    (void)call;
    utilxx_base::Json data  = utilxx_base::Json::object();
    data["controlProtocol"] = kControlProtocolVersion;
    data["commands"]        = commands_.describeAll();
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdAppStop(CommandCall& call) {
    (void)call;
    // 先回话再退出: 调用方要知道这次调用已经被受理
    asio::post(executor(), []() {
        XX_LOGI("[control] app.stop requested, shutting down");
#if XX_IS_WIN_D
        std::raise(SIGTERM);
#else
        std::raise(SIGTERM);
#endif
    });
    utilxx_base::Json data = utilxx_base::Json::object();
    data["stopping"]       = true;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdAppLog(CommandCall& call) {
    const auto limit   = static_cast<size_t>(std::max<int64_t>(1, argInt(call.args, "limit", 100)));
    const auto keyword = argString(call.args, "keyword");
    auto       lines   = agentxx::util::recentLogLines(0);
    utilxx_base::Json out   = utilxx_base::Json::array();
    size_t            taken = 0;
    for (auto it = lines.rbegin(); it != lines.rend() && taken < limit; ++it) {
        if (!keyword.empty() && it->find(keyword) == std::string::npos) {
            continue;
        }
        out.push_back(agentxx::util::redactSecrets(*it));
        ++taken;
    }
    // 取的是尾部, 反转回来按时间顺序展示
    utilxx_base::Json ordered = utilxx_base::Json::array();
    for (auto i = out.size(); i > 0; --i) {
        ordered.push_back(out[i - 1]);
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["lines"]          = std::move(ordered);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdAppPlugins(CommandCall& call) {
    (void)call;
    auto ctx = agentContext();
    if (!ctx || !ctx->pluginManager) {
        co_return CommandOutcome::failure(CommandError::Unsupported, "本进程没有插件管理器");
    }
    // 插件清单直接取管理器现成的那份 JSON: 字段与界面上的插件页一致, 不在这里另拼一套
    auto              plugins = parseJsonSafe(ctx->pluginManager->listPluginsJson());
    utilxx_base::Json data    = utilxx_base::Json::object();
    data["count"]             = plugins.is_array() ? static_cast<int>(plugins.size()) : 0;
    data["plugins"] = plugins.is_array() ? std::move(plugins) : utilxx_base::Json::array();
    // 每条插件命令的来源是 `plugin.<插件名>`: 按它归到各自插件下, 这样能直接从
    // `app.plugins` 看到插件命令有没有注册成功 (命令表本身由 `app.commands` 给出)
    if (data["plugins"].is_array()) {
        std::map<std::string, std::vector<std::string>, std::less<>> bySource;
        for (const auto& name : commands().names()) {
            const auto* spec = commands().find(name);
            if (spec == nullptr || !spec->source.starts_with("plugin.")) {
                continue;
            }
            bySource[spec->source].push_back(name);
        }
        for (auto& item : data["plugins"]) {
            if (!item.is_object()) {
                continue;
            }
            utilxx_base::Json names = utilxx_base::Json::array();
            auto              found = bySource.find("plugin." + item.value("name", std::string{}));
            if (found != bySource.end()) {
                for (const auto& name : found->second) {
                    names.push_back(name);
                }
            }
            item["command_count"] = static_cast<int>(names.size());
            item["commands"]      = std::move(names);
        }
    }
    co_return CommandOutcome::success(std::move(data));
}

// ---------------------------------------------------------------------------
// model.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlPlane::cmdModelList(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t      reqId = target->io->nextRequestId();
    agent::WireGetModel request;
    request.sessionId = target->sessionId;
    request.reqId     = reqId;
    auto reply        = co_await target->io->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "查询模型超时");
    }
    auto* info = std::get_if<agent::WireModelInfo>(&*reply);
    if (info == nullptr) {
        co_return CommandOutcome::failure(CommandError::Internal, "模型信息应答类型不符");
    }
    utilxx_base::Json models = utilxx_base::Json::array();
    for (const auto& name : info->models) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["name"]           = name;
        item["current"]        = name == info->currentModel;
        models.push_back(std::move(item));
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["current"]        = info->currentModel;
    data["models"]         = std::move(models);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdModelSelect(CommandCall& call) {
    const auto name = argString(call.args, "name");
    if (name.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少模型名", "name");
    }
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t         reqId = target->io->nextRequestId();
    agent::WireSelectModel request;
    request.sessionId = target->sessionId;
    request.model     = name;
    request.reqId     = reqId;
    auto reply        = co_await target->io->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "切换模型超时");
    }
    if (auto* ack = std::get_if<agent::WireAck>(&*reply); ack != nullptr && !ack->ok) {
        co_return CommandOutcome::failure(
            ack->reason.empty() ? std::string{CommandError::Internal} : ack->reason,
            ack->error
        );
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["name"]           = name;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdModelAdd(CommandCall& call) {
    const auto name = argString(call.args, "name");
    if (name.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少模型名", "name");
    }
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t      reqId = target->io->nextRequestId();
    agent::WireAddModel request;
    request.sessionId = target->sessionId;
    request.name      = name;
    request.modelType = argString(call.args, "modelType");
    request.baseUrl   = argString(call.args, "baseUrl");
    request.apiPath   = argString(call.args, "apiPath");
    request.apiKey    = argString(call.args, "apiKey");
    request.modelName = argString(call.args, "modelName");
    request.modelContextMaxToken
        = static_cast<uint64_t>(std::max<int64_t>(0, argInt(call.args, "modelContextMaxToken", 0)));
    request.maxConcurrentConnections = static_cast<uint64_t>(
        std::max<int64_t>(0, argInt(call.args, "maxConcurrentConnections", 5))
    );
    request.connectTimeoutSeconds
        = static_cast<int32_t>(argInt(call.args, "connectTimeoutSeconds", 16));
    request.readChunkTimeoutSeconds
        = static_cast<int32_t>(argInt(call.args, "readChunkTimeoutSeconds", 60));
    request.sendThinking            = argBool(call.args, "sendThinking", false);
    request.requestReasoningSummary = argBool(call.args, "requestReasoningSummary", true);
    request.imageInput              = argBool(call.args, "imageInput", false);
    request.audioInput              = argBool(call.args, "audioInput", false);
    request.videoInput              = argBool(call.args, "videoInput", false);
    // sslVerify 是三态: 没给就留 -1 让服务端按模型类型取默认值; 显式给 false
    // 表示不校验证书 (自签证书的自建服务常用)
    if (call.args.is_object()) {
        if (auto it = call.args.find(std::string{"sslVerify"});
            it != call.args.end() && it->is_boolean()) {
            request.sslVerify = it->get<bool>() ? 1 : 0;
        }
    }
    if (auto it = call.args.find("extraApiConfig");
        call.args.is_object() && it != call.args.end() && it->is_object()) {
        request.extraApiConfig = *it;
    }
    if (auto it = call.args.find("extraHeaders");
        call.args.is_object() && it != call.args.end() && it->is_object()) {
        request.extraHeaders = *it;
    }
    request.reqId = reqId;

    auto reply = co_await target->io->request(agent::WireMessage{request}, reqId, 20000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "新增模型超时");
    }
    auto* result = std::get_if<agent::WireAddModelResult>(&*reply);
    if (result == nullptr) {
        co_return CommandOutcome::failure(CommandError::Internal, "新增模型应答类型不符");
    }
    if (!result->ok) {
        co_return CommandOutcome::failure(
            CommandError::Internal,
            result->error.empty() ? std::string{"新增模型失败"} : result->error
        );
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["name"]           = result->name.empty() ? name : result->name;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdModelRemove(CommandCall& call) {
    const auto name = argString(call.args, "name");
    if (name.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少模型名", "name");
    }
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t         reqId = target->io->nextRequestId();
    agent::WireRemoveModel request;
    request.sessionId = target->sessionId;
    request.name      = name;
    request.reqId     = reqId;
    auto reply        = co_await target->io->request(agent::WireMessage{request}, reqId, 20000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "删除模型超时");
    }
    auto* result = std::get_if<agent::WireRemoveModelResult>(&*reply);
    if (result == nullptr) {
        co_return CommandOutcome::failure(CommandError::Internal, "删除模型应答类型不符");
    }
    if (!result->ok) {
        co_return CommandOutcome::failure(
            CommandError::Internal,
            result->error.empty() ? std::string{"删除模型失败"} : result->error
        );
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["name"]           = name;
    co_return CommandOutcome::success(std::move(data));
}

// ---------------------------------------------------------------------------
// tool.* / async.* / event.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlPlane::cmdToolList(CommandCall& call) {
    (void)call;
    utilxx_base::Json tools = utilxx_base::Json::array();
    if (auto ctx = agentContext()) {
        for (const auto& name : ctx->toolNames) {
            utilxx_base::Json item = utilxx_base::Json::object();
            item["name"]           = name;
            if (auto hint = ctx->toolSourceHints.find(name); hint != ctx->toolSourceHints.end()) {
                item["source"] = hint->second;
            }
            tools.push_back(std::move(item));
        }
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["tools"]          = std::move(tools);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdToolCall(CommandCall& call) {
    const auto name = argString(call.args, "name");
    if (name.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少工具名", "name");
    }
    auto ctx = agentContext();
    if (!ctx) {
        co_return CommandOutcome::failure(CommandError::Internal, "agent 未就绪");
    }
    // 找执行体 (与 ToolcallWrapNode 同一顺序): 内置工具归执行图引擎持有,
    // 插件与动态注册的工具在 toolRegistry, 用 shared_ptr 保活
    neograph::Tool*                               tool = nullptr;
    std::shared_ptr<tools::XXToolBase>            keepAlive;
    std::shared_ptr<neograph::graph::GraphEngine> engine;
    if ((engine = ctx->engine.lock())) {
        // 名字先精确匹配, 未命中时忽略大小写找唯一一个 (与 ToolcallWrapNode 一致)
        if (auto it = util::findByNameIgnoreCase(ctx->builtinToolIndex, name);
            it != ctx->builtinToolIndex.end()) {
            tool = it->second;
        }
    }
    if (tool == nullptr && ctx->toolRegistry) {
        if (auto registered = ctx->toolRegistry->find(name)) {
            tool      = registered.get();
            keepAlive = std::move(registered);
        }
    }
    if (tool == nullptr) {
        co_return CommandOutcome::failure(
            CommandError::UnknownCmd,
            fmt::format("工具不存在: {}", name)
        );
    }

    utilxx_base::Json args = utilxx_base::Json::object();
    if (auto it = call.args.find(std::string{"args"}); it != call.args.end() && it->is_object()) {
        args = *it;
    }
    // 会话与调用 id 由执行层补齐 (与前台 ToolcallWrapNode 一致), 下游工具会读它们
    const auto sessionId = effectiveSessionId(call);
    if (!sessionId.empty()) {
        args["sessionId"]    = sessionId;
        args["tool_call_id"] = fmt::format("control-{}", sessionId);
    }
    // 参数类型按工具自己的 schema 修正 (命令行里手写的数字/布尔容易写成字符串)
    try {
        const auto parameters = util::fromNeographJson(tool->get_definition().parameters);
        util::autoFixToolArgsTypes(parameters, args, name);
    } catch (const std::exception& e) {
        XX_LOGW("[control] tool.call auto-fix args failed: {}", e.what());
    }

    auto text = co_await util::catchErrorAsync<util::ToolResult>(
        [&]() -> asio::awaitable<util::ToolResult> {
            if (auto* xxTool = dynamic_cast<tools::XXToolBase*>(tool)) {
                co_return co_await xxTool->execute_async(args);
            }
            // 原生 neograph::Tool (如原样转发的 MCP 工具): 经桥接调用, 没有状态通道
            co_return util::ToolResult::ok(co_await tool->execute_async(util::toNeographJson(args))
            );
        },
        [](std::string errmsg) -> asio::awaitable<util::ToolResult> {
            co_return util::ToolResult::fail(std::move(errmsg));
        }
    );

    utilxx_base::Json data = utilxx_base::Json::object();
    data["name"]           = name;
    data["status"]         = util::toolStatusName(text.status);
    data["text"]           = text.text;
    if (text.status != util::ToolStatus::Ok) {
        auto outcome = CommandOutcome::failure(
            CommandError::Internal,
            text.text.empty() ? std::string{"工具执行失败"} : text.text
        );
        outcome.data = std::move(data);
        co_return outcome;
    }
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdAsyncList(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    auto              stats = co_await target->io->waitContextStats(3000);
    utilxx_base::Json works = utilxx_base::Json::array();
    if (stats.has_value()) {
        for (const auto& work : stats->asyncWorks) {
            utilxx_base::Json item = utilxx_base::Json::object();
            item["id"]             = work.id;
            item["kind"]           = work.kind;
            item["name"]           = work.name;
            item["state"]          = work.state;
            item["elapsedMs"]      = work.elapsedMs;
            works.push_back(std::move(item));
        }
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["tasks"]          = std::move(works);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdAsyncCancel(CommandCall& call) {
    const auto id = argString(call.args, "id");
    if (id.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少任务 id", "id");
    }
    auto ctx  = agentContext();
    auto host = ctx ? ctx->host.lock() : nullptr;
    if (!host) {
        co_return CommandOutcome::failure(CommandError::Unsupported, "本进程没有后台任务管理器");
    }
    if (!host->cancelAsyncWork(id)) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "任务不存在或已结束", "id");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlPlane::cmdEventRead(CommandCall& call) {
    auto ctx = agentContext();
    if (!ctx || !ctx->eventHub) {
        co_return CommandOutcome::failure(CommandError::Unsupported, "本进程没有事件中心");
    }
    const auto        prefix = argString(call.args, "name");
    utilxx_base::Json data   = utilxx_base::Json::object();
    data["events"]           = ctx->eventHub->listEventsJson(prefix);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdEventPublish(CommandCall& call) {
    const auto name = argString(call.args, "name");
    if (name.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少事件名", "name");
    }
    auto ctx = agentContext();
    if (!ctx || !ctx->eventHub) {
        co_return CommandOutcome::failure(CommandError::Unsupported, "本进程没有事件中心");
    }
    utilxx_base::Json value = utilxx_base::Json::object();
    if (call.args.is_object()) {
        auto it = call.args.find("value");
        if (it != call.args.end()) {
            value = *it;
        }
    }
    std::string error;
    if (!ctx->eventHub->publishValue(name, std::move(value), &error)) {
        co_return CommandOutcome::failure(CommandError::Internal, std::move(error));
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

// ---------------------------------------------------------------------------
// lan.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlPlane::cmdLanDevices(CommandCall& call) {
    if (!discovery_) {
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
        constexpr int64_t kSettleMs = 150;
        constexpr int64_t kMaxWaitMs = 1200;
        constexpr int64_t kPollMs    = 50;
        discovery_->refresh();
        auto ex        = co_await asio::this_coro::executor;
        auto lastCount = discovery_->devices().size();
        int64_t waitedMs = 0;
        int64_t stableMs = 0;
        while (waitedMs < kMaxWaitMs && stableMs < kSettleMs) {
            asio::steady_timer timer(ex);
            timer.expires_after(std::chrono::milliseconds{kPollMs});
            utilxx_base::AsioErrorCode ec;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                break;
            }
            waitedMs += kPollMs;
            const auto count = discovery_->devices().size();
            if (count == lastCount) {
                stableMs += kPollMs;
                continue;
            }
            lastCount = count;
            stableMs  = 0;
        }
    }
    utilxx_base::Json devices = utilxx_base::Json::array();
    for (const auto& device : discovery_->devices()) {
        if (device.offline && !device.manual) {
            continue;
        }
        devices.push_back(device.toJson());
    }
    utilxx_base::Json data  = utilxx_base::Json::object();
    data["devices"]         = std::move(devices);
    data["advertising"]     = discovery_->advertising();
    data["browseAvailable"] = discovery_->browseAvailable();
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdLanStatus(CommandCall& call) {
    (void)call;
    utilxx_base::Json data  = utilxx_base::Json::object();
    data["advertising"]     = discovery_ != nullptr && discovery_->advertising();
    data["browseAvailable"] = discovery_ != nullptr && discovery_->browseAvailable();
    data["port"]            = static_cast<int>(port());
    data["peers"] = discovery_ == nullptr ? 0 : static_cast<int>(discovery_->devices().size());
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdLanSend(CommandCall& call) {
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
        if (!discovery_) {
            co_return CommandOutcome::failure(
                CommandError::InvalidArgs,
                "目标设备不可达",
                "target"
            );
        }
        std::string found;
        for (const auto& device : discovery_->devices()) {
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

asio::awaitable<CommandOutcome> ControlPlane::cmdLanInfo(CommandCall& call) {
    const auto target = argString(call.args, "target");
    if (target.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "需要 target", "target");
    }
    const auto address = deviceAddress(discovery_, target);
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

asio::awaitable<CommandOutcome> ControlPlane::cmdLanHelp(CommandCall& call) {
    const auto target = argString(call.args, "target");
    if (target.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "需要 target", "target");
    }
    const auto address = deviceAddress(discovery_, target);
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

asio::awaitable<CommandOutcome> ControlPlane::cmdLanTokenList(CommandCall& call) {
    (void)call;
    utilxx_base::Json tokens = utilxx_base::Json::array();
    if (tokenStore_) {
        for (const auto& token : tokenStore_->list()) {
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

asio::awaitable<CommandOutcome> ControlPlane::cmdLanTokenIssue(CommandCall& call) {
    const auto name  = argString(call.args, "name");
    const auto scope = argString(call.args, "scope");
    if (!tokenStore_) {
        co_return CommandOutcome::failure(CommandError::Unsupported, "没有令牌存储");
    }
    const auto        token = tokenStore_->issue(name, scope.empty() ? std::string{"chat"} : scope);
    utilxx_base::Json data  = utilxx_base::Json::object();
    data["id"]              = token.id;
    data["name"]            = token.name;
    data["scope"]           = token.scope;
    data["token"]           = token.token;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdLanTokenRevoke(CommandCall& call) {
    const auto id = argString(call.args, "id");
    if (!id.empty() && tokenStore_ && tokenStore_->revoke(id)) {
        co_return CommandOutcome::success(utilxx_base::Json::object());
    }
    co_return CommandOutcome::failure(CommandError::InvalidArgs, "令牌不存在", "id");
}

asio::awaitable<CommandOutcome> ControlPlane::cmdLanPeersAdd(CommandCall& call) {
    const auto address = argString(call.args, "address");
    if (address.empty() || !peerStore_) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少地址", "address");
    }
    peerStore_->addManualPeer(address, argString(call.args, "name"));
    if (discovery_) {
        discovery_->setManualPeers(peerStore_->manualPeers());
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlPlane::cmdLanPeersRemove(CommandCall& call) {
    const auto address = argString(call.args, "address");
    if (address.empty() || !peerStore_) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少地址", "address");
    }
    peerStore_->removeManualPeer(address);
    if (discovery_) {
        discovery_->setManualPeers(peerStore_->manualPeers());
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

// ---------------------------------------------------------------------------
// 命令注册
// ---------------------------------------------------------------------------

void ControlPlane::registerBuiltinCommands() {
    auto self = weak_from_this();
    auto bind = [self](asio::awaitable<CommandOutcome> (ControlPlane::*handler)(CommandCall&)) {
        return [self, handler](CommandCall& call) -> asio::awaitable<CommandOutcome> {
            auto plane = self.lock();
            if (!plane) {
                co_return CommandOutcome::failure(CommandError::Internal, "控制面已关闭");
            }
            co_return co_await ((*plane).*handler)(call);
        };
    };
    auto add = [this, &bind](
                   std::string               name,
                   std::string               summary,
                   CommandSafety             safety,
                   std::vector<CommandParam> params,
                   asio::awaitable<CommandOutcome> (ControlPlane::*handler)(CommandCall&),
                   uint32_t faces = CommandFace::BuiltinDefault
               ) {
        CommandSpec spec;
        spec.name    = std::move(name);
        spec.summary = std::move(summary);
        spec.safety  = safety;
        spec.params  = std::move(params);
        spec.faces   = faces;
        spec.handler = bind(handler);
        std::string error;
        if (!commands_.add(std::move(spec), &error)) {
            XX_LOGE("[control] register builtin command failed: {}", error);
        }
    };

    const uint32_t kAll = CommandFace::BuiltinDefault | CommandFace::Ffi | CommandFace::Plugin;

    // ---- app.* ----
    add("app.ping", "存活与就绪", CommandSafety::RemoteSafe, {}, &ControlPlane::cmdAppPing, kAll);
    add("app.info",
        "runtime 完整信息",
        CommandSafety::RemoteSafe,
        {},
        &ControlPlane::cmdAppInfo,
        kAll);
    add("app.commands", "命令表", CommandSafety::RemoteSafe, {}, &ControlPlane::cmdAppCommands, kAll
    );
    add("app.stop",
        "停止本进程的 agent 侧",
        CommandSafety::Local,
        params({
            {"force", "boolean", false, "立即退出"}
    }),
        &ControlPlane::cmdAppStop,
        CommandFace::Http | CommandFace::Plugin);
    add("app.log",
        "日志尾部",
        CommandSafety::Local,
        params({
            {"limit",   "integer", false, "最多多少行 (默认 100)"     },
            {"keyword", "string",  false, "只保留包含该关键词的行"}
    }),
        &ControlPlane::cmdAppLog,
        kAll);
    add("app.plugins",
        "已加载插件与各自命令条数",
        CommandSafety::Local,
        {},
        &ControlPlane::cmdAppPlugins,
        kAll);

    // ---- session.* ----
    add("session.list",
        "会话列表",
        CommandSafety::RemoteSafe,
        params({
            {"limit",    "integer", false, "最多返回多少条"         },
            {"beforeMs", "integer", false, "分页游标 (毫秒时间戳)"}
    }),
        &ControlPlane::cmdSessionList,
        kAll);
    add("session.current",
        "当前默认会话",
        CommandSafety::RemoteSafe,
        {},
        &ControlPlane::cmdSessionCurrent,
        kAll);
    add("session.new",
        "新建会话",
        CommandSafety::RemoteSafe,
        params({
            {"title", "string", false, "会话标题"}
    }),
        &ControlPlane::cmdSessionNew,
        kAll);
    add("session.select",
        "改控制面的默认会话",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", true, "会话 id"}
    }),
        &ControlPlane::cmdSessionSelect,
        kAll);
    add("session.rename",
        "重命名会话",
        CommandSafety::RemoteSafe,
        params({
            {"id",    "string", false, "会话 id (空 = 当前会话)"},
            {"title", "string", true,  "新标题"                     }
    }),
        &ControlPlane::cmdSessionRename,
        kAll);
    add("session.compact",
        "压缩会话上下文",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", false, "会话 id"}
    }),
        &ControlPlane::cmdSessionCompact,
        kAll);
    add("session.context",
        "会话的 LLM 上下文消息",
        CommandSafety::RemoteSafe,
        params({
            {"id",    "string",  false, "会话 id"               },
            {"limit", "integer", false, "只回最近这么多条"}
    }),
        &ControlPlane::cmdSessionContext,
        kAll);
    add("session.stats",
        "上下文统计 (token / 用量 / 后台任务)",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", false, "会话 id"}
    }),
        &ControlPlane::cmdSessionStats,
        kAll);

    // ---- input.* ----
    add("input.send",
        "发一条输入并等待本轮结束",
        CommandSafety::RemoteSafe,
        params({
            {"text",        "string",  true,  "要发送的内容"                                     },
            {"sessionId",   "string",  false, "会话 id"                                              },
            {"model",       "string",  false, "本轮使用的模型"                                  },
            {"delivery",    "string",  false, "投递模式: next-turn / next-step / inject / collect" },
            {"attachments", "array",   false, "附件 (路径字符串, 或 {path, mime, name} 对象)"},
            {"wait",        "boolean", false, "是否等本轮结束 (默认 true)"                    }
    }),
        &ControlPlane::cmdInputSend,
        kAll);
    add("input.cancel",
        "取消当前轮次",
        CommandSafety::RemoteSafe,
        params({
            {"sessionId", "string", false, "会话 id"}
    }),
        &ControlPlane::cmdInputCancel,
        kAll);
    add("input.queue.list",
        "排队中的输入",
        CommandSafety::RemoteSafe,
        params({
            {"sessionId", "string", false, "会话 id"}
    }),
        &ControlPlane::cmdInputQueueList,
        kAll);
    add("input.queue.clear",
        "清空排队输入",
        CommandSafety::RemoteSafe,
        params({
            {"sessionId", "string", false, "会话 id"}
    }),
        &ControlPlane::cmdInputQueueClear,
        kAll);
    add("input.queue.remove",
        "删除一条排队输入",
        CommandSafety::RemoteSafe,
        params({
            {"sessionId", "string", false, "会话 id"      },
            {"itemId",    "string", true,  "排队条目 id"}
    }),
        &ControlPlane::cmdInputQueueRemove,
        kAll);
    add("input.queue.run_next",
        "打断当前轮次并立即执行队首",
        CommandSafety::RemoteSafe,
        params({
            {"sessionId", "string", false, "会话 id"}
    }),
        &ControlPlane::cmdInputQueueRunNext,
        kAll);

    // ---- model.* ----
    add("model.list",
        "模型清单",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", false, "会话 id"}
    }),
        &ControlPlane::cmdModelList,
        kAll);
    add("model.select",
        "切换会话模型",
        CommandSafety::RemoteSafe,
        params({
            {"name",      "string", true,  "模型名"},
            {"sessionId", "string", false, "会话 id"}
    }),
        &ControlPlane::cmdModelSelect,
        kAll);
    add("model.add",
        "运行时新增模型",
        CommandSafety::Local,
        params({
            {"name",                     "string",  true,  "模型名"                            },
            {"sessionId",                "string",  false, "会话 id"                            },
            {"modelType",                "string",  false, "openai / openai-responses / anthropic"},
            {"baseUrl",                  "string",  false, "API 地址"                           },
            {"apiPath",                  "string",  false, "自定义 API 路径"                 },
            {"apiKey",                   "string",  false, "API Key"                              },
            {"modelName",                "string",  false, "请求体里的 model 字段"         },
            {"modelContextMaxToken",     "integer", false, "上下文 token 上限"               },
            {"maxConcurrentConnections", "integer", false, "最大并发连接 (默认 5)"        },
            {"connectTimeoutSeconds",    "integer", false, "连接超时秒数"                   },
            {"readChunkTimeoutSeconds",  "integer", false, "读块超时秒数"                   },
            {"sslVerify",                "boolean", false, "是否校验 TLS 证书"              },
            {"sendThinking",             "boolean", false, "是否发送 thinking"                },
            {"requestReasoningSummary",  "boolean", false, "是否请求推理摘要"             },
            {"imageInput",               "boolean", false, "支持图片输入"                   },
            {"audioInput",               "boolean", false, "支持音频输入"                   },
            {"videoInput",               "boolean", false, "支持视频输入"                   },
            {"extraApiConfig",           "object",  false, "额外请求体参数"                },
            {"extraHeaders",             "object",  false, "额外请求头"                      }
    }),
        &ControlPlane::cmdModelAdd,
        kAll);
    add("model.remove",
        "运行时删除模型",
        CommandSafety::Local,
        params({
            {"name", "string", true, "模型名"}
    }),
        &ControlPlane::cmdModelRemove,
        kAll);

    // ---- permission.* / interrupt.* ----
    add("permission.get_state",
        "权限状态 (是否完全授权)",
        CommandSafety::RemoteSafe,
        {},
        &ControlPlane::cmdPermissionGetState,
        kAll);
    add("permission.set_full_auth",
        "切换完全授权",
        CommandSafety::Local,
        params({
            {"enable", "boolean", true, "true = 完全授权"}
    }),
        &ControlPlane::cmdPermissionSetFullAuth,
        kAll);
    add("interrupt.list",
        "等待中的询问",
        CommandSafety::RemoteSafe,
        {},
        &ControlPlane::cmdInterruptList,
        kAll);
    add("interrupt.respond",
        "回答一条等待中的询问",
        CommandSafety::RemoteConfirm,
        params({
            {"id",     "integer", true,  "询问 id"   },
            {"result", "object",  false, "回答内容"}
    }),
        &ControlPlane::cmdInterruptRespond,
        kAll);

    // ---- tool.* / async.* / event.* ----
    add("tool.list",
        "本进程加载的工具",
        CommandSafety::RemoteSafe,
        {},
        &ControlPlane::cmdToolList,
        kAll);
    add("tool.call",
        "直接执行一个工具",
        CommandSafety::Local,
        params({
            {"name", "string", true,  "工具名"   },
            {"args", "object", false, "工具参数"}
    }),
        &ControlPlane::cmdToolCall,
        kAll);
    add("async.list",
        "后台任务列表",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", false, "会话 id"}
    }),
        &ControlPlane::cmdAsyncList,
        kAll);
    add("async.cancel",
        "取消一个后台任务",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", true, "任务 id"}
    }),
        &ControlPlane::cmdAsyncCancel,
        kAll);
    add("event.read",
        "事件中心的记录",
        CommandSafety::RemoteSafe,
        params({
            {"name",  "string",  false, "事件名前缀"},
            {"limit", "integer", false, "最多条数"   }
    }),
        &ControlPlane::cmdEventRead,
        kAll);
    add("event.publish",
        "发布一个事件值",
        CommandSafety::Local,
        params({
            {"name",  "string", true,  "事件名"},
            {"value", "object", false, "值"      }
    }),
        &ControlPlane::cmdEventPublish,
        kAll);

    // ---- lan.* ----
    add("lan.devices",
        "局域网设备列表",
        CommandSafety::RemoteSafe,
        params({
            {"refresh", "boolean", false, "先发一轮查询"}
    }),
        &ControlPlane::cmdLanDevices,
        kAll);
    add("lan.status",
        "广播与浏览状态",
        CommandSafety::RemoteSafe,
        {},
        &ControlPlane::cmdLanStatus,
        kAll);
    add("lan.send",
        "向别的设备发一条命令",
        CommandSafety::RemoteConfirm,
        params({
            {"target",   "string", true,  "设备 id 或 ip:port"},
            {"cmd",      "string", true,  "命令名"            },
            {"args",     "object", false, "命令参数"         },
            {"password", "string", false, "对方的凭据"      }
    }),
        &ControlPlane::cmdLanSend,
        kAll);
    add("lan.info",
        "取一台局域网设备的 /info",
        CommandSafety::RemoteSafe,
        params({
            {"target",   "string", true,  "设备 id 或 ip:port"},
            {"password", "string", false, "对方的凭据"      }
    }),
        &ControlPlane::cmdLanInfo,
        kAll);
    add("lan.help",
        "取一台局域网设备的 /help",
        CommandSafety::RemoteSafe,
        params({
            {"target",   "string", true,  "设备 id 或 ip:port"                              },
            {"topic",    "string", false, "http / info / cli / mcp / deeplink / commands / all"},
            {"password", "string", false, "对方的凭据"                                    }
    }),
        &ControlPlane::cmdLanHelp,
        kAll);
    add("lan.token.list",
        "已签发的远程令牌",
        CommandSafety::Local,
        {},
        &ControlPlane::cmdLanTokenList,
        kAll);
    add("lan.token.issue",
        "签发一枚远程令牌",
        CommandSafety::Local,
        params({
            {"name",  "string", false, "给谁用"         },
            {"scope", "string", false, "read / chat / full"}
    }),
        &ControlPlane::cmdLanTokenIssue,
        kAll);
    add("lan.token.revoke",
        "撤销一枚远程令牌",
        CommandSafety::Local,
        params({
            {"id", "string", true, "令牌 id"}
    }),
        &ControlPlane::cmdLanTokenRevoke,
        kAll);
    add("lan.peers.add",
        "手工添加一台设备",
        CommandSafety::Local,
        params({
            {"address", "string", true,  "ip:port"  },
            {"name",    "string", false, "显示名"}
    }),
        &ControlPlane::cmdLanPeersAdd,
        kAll);
    add("lan.peers.remove",
        "移除手工添加的设备",
        CommandSafety::Local,
        params({
            {"address", "string", true, "ip:port"}
    }),
        &ControlPlane::cmdLanPeersRemove,
        kAll);

    // ---- ui.* ----
    add("ui.switch_session",
        "让本机界面切到指定会话",
        CommandSafety::Local,
        params({
            {"id", "string", true, "会话 id"}
    }),
        &ControlPlane::cmdUiSwitchSession,
        CommandFace::Http | CommandFace::Plugin);

    XX_LOGI("[control] {} builtin command(s) registered", commands_.size());
}

std::string ControlPlane::registerPluginCommand(CommandSpec spec) {
    std::string error;
    if (!commands_.add(std::move(spec), &error)) {
        return error;
    }
    return {};
}

bool ControlPlane::unregisterPluginCommand(std::string_view name) {
    const auto* spec = commands_.find(name);
    if (spec == nullptr || spec->source == "builtin") {
        return false;
    }
    return commands_.remove(name);
}

} // namespace control
} // namespace agentxx
