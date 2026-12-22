/// 进程级命令: app.* / model.* / tool.* / async.* / event.*
///
/// 这些命令读的是 `AgentContext` / `AgentHost` / 事件中心, 或经 host 端点的根服务
/// 直接改配置; 会话相关的部分落到具体会话运行时上。
#include "command_handlers.h"
#include "command_util.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/diagnostics.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/control/discovery.h"
#include "agentxx/control/identity.h"
#include "agentxx/control/json_util.h"
#include "agentxx/event/hub.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/tools/tool.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/name_match.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "agentxx/util/tool_args_fix.h"
#include "agentxx/util/tool_result.h"
#include "agentxx/version.h"
#include "asio/post.hpp"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <csignal>
#include <map>

namespace agentxx {
namespace control {

using detail::argBool;
using detail::argInt;
using detail::argString;
using detail::failureOf;

namespace {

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

} // namespace

// ---------------------------------------------------------------------------
// app.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlCommands::cmdAppPing(CommandCall& call) {
    (void)call;
    const auto        identity = plane_.identity();
    utilxx_base::Json data     = identityJson(identity, plane_.port());
    data["ready"]              = plane_.started();
    data["defaultSession"]     = plane_.defaultSessionId();
    auto endpoint              = hostEndpoint();
    data["sessionCount"]       = static_cast<int>(endpoint ? endpoint->sessionCount() : 0);
    auto              discovery = plane_.discovery();
    utilxx_base::Json lan       = utilxx_base::Json::object();
    lan["advertising"]          = discovery != nullptr && discovery->advertising();
    lan["browseAvailable"]      = discovery != nullptr && discovery->browseAvailable();
    lan["httpPort"]             = static_cast<int>(plane_.port());
    data["lan"]                 = std::move(lan);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdAppInfo(CommandCall& call) {
    (void)call;
    const auto identity = plane_.identity();
    co_return CommandOutcome::success(identityJson(identity, plane_.port()));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdAppCommands(CommandCall& call) {
    (void)call;
    utilxx_base::Json data  = utilxx_base::Json::object();
    data["controlProtocol"] = kControlProtocolVersion;
    data["commands"]        = plane_.commands().describeAll();
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdAppStop(CommandCall& call) {
    (void)call;
    // 先回话再退出: 调用方要知道这次调用已经被受理
    asio::post(plane_.executor(), []() {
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

asio::awaitable<CommandOutcome> ControlCommands::cmdAppLog(CommandCall& call) {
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

asio::awaitable<CommandOutcome> ControlCommands::cmdAppPlugins(CommandCall& call) {
    (void)call;
    auto ctx = plane_.agentContext();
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
        for (const auto& name : plane_.commands().names()) {
            const auto spec = plane_.commands().find(name);
            if (!spec || !spec->source.starts_with("plugin.")) {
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

asio::awaitable<CommandOutcome> ControlCommands::cmdModelList(CommandCall& call) {
    auto target = resolveSessionIfAny(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const auto current = target->agentEndpoint->currentModelOf(target->sessionId);
    utilxx_base::Json models = utilxx_base::Json::array();
    for (const auto& name : target->agentEndpoint->modelListSnapshot().models) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["name"]           = name;
        item["current"]        = name == current;
        models.push_back(std::move(item));
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["current"]        = current;
    data["models"]         = std::move(models);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdModelSelect(CommandCall& call) {
    const auto name = argString(call.args, "name");
    if (name.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少模型名", "name");
    }
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    auto result = target->session->selectModel(name);
    if (!result.ok) {
        co_return CommandOutcome::failure(
            result.reason.empty() ? std::string{CommandError::Internal} : result.reason,
            result.error
        );
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["name"]           = name;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdModelAdd(CommandCall& call) {
    const auto name = argString(call.args, "name");
    if (name.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少模型名", "name");
    }
    auto target = resolveSessionIfAny(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    // 字段默认值与 yaml `model.list` 条目一致
    agent::ModelConfig mc;
    mc.name     = name;
    mc.type     = argString(call.args, "modelType");
    if (mc.type.empty()) {
        mc.type = "openai";
    }
    mc.baseUrl   = argString(call.args, "baseUrl");
    mc.apiPath   = argString(call.args, "apiPath");
    mc.apiKey    = argString(call.args, "apiKey");
    if (mc.apiKey.empty()) {
        mc.apiKey = "EMPTY";
    }
    mc.modelName = argString(call.args, "modelName");
    mc.modelContextMaxToken
        = static_cast<size_t>(std::max<int64_t>(0, argInt(call.args, "modelContextMaxToken", 0)));
    mc.maxConcurrentConnections = static_cast<size_t>(
        std::max<int64_t>(0, argInt(call.args, "maxConcurrentConnections", 5))
    );
    mc.connectTimeoutSeconds
        = static_cast<int32_t>(argInt(call.args, "connectTimeoutSeconds", 16));
    mc.readChunkTimeoutSeconds
        = static_cast<int32_t>(argInt(call.args, "readChunkTimeoutSeconds", 60));
    // sslVerify 是三态: 没给就不设 (服务端按模型类型取默认值); 显式给 false
    // 表示不校验证书 (自签证书的自建服务常用)
    if (call.args.is_object()) {
        if (auto it = call.args.find(std::string{"sslVerify"});
            it != call.args.end() && it->is_boolean()) {
            mc.sslVerify = it->get<bool>();
        }
    }
    mc.sendThinking            = argBool(call.args, "sendThinking", false);
    mc.requestReasoningSummary = argBool(call.args, "requestReasoningSummary", true);
    mc.imageInput              = argBool(call.args, "imageInput", false);
    mc.audioInput              = argBool(call.args, "audioInput", false);
    mc.videoInput              = argBool(call.args, "videoInput", false);
    if (call.args.is_object()) {
        if (auto it = call.args.find("extraApiConfig");
            it != call.args.end() && it->is_object()) {
            mc.extraConfig = *it;
        }
        if (auto it = call.args.find("extraHeaders");
            it != call.args.end() && it->is_object()) {
            for (const auto& [key, value] : it->items()) {
                if (value.is_string()) {
                    mc.extraHeaders[std::string{key}] = value.get<std::string>();
                }
            }
        }
    }

    auto result = target->agentEndpoint->addModel(mc, target->sessionId);
    if (!result.ok) {
        co_return CommandOutcome::failure(
            CommandError::Internal,
            result.error.empty() ? std::string{"新增模型失败"} : result.error
        );
    }
    const auto        added = agent::io::replyDataNameFromJson(result.data);
    utilxx_base::Json data  = utilxx_base::Json::object();
    data["name"]            = added.name.empty() ? name : added.name;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdModelRemove(CommandCall& call) {
    const auto name = argString(call.args, "name");
    if (name.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少模型名", "name");
    }
    auto target = resolveSessionIfAny(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    auto result = target->agentEndpoint->removeModel(name, target->sessionId);
    if (!result.ok) {
        co_return CommandOutcome::failure(
            CommandError::Internal,
            result.error.empty() ? std::string{"删除模型失败"} : result.error
        );
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["name"]           = name;
    co_return CommandOutcome::success(std::move(data));
}

// ---------------------------------------------------------------------------
// tool.* / async.* / event.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlCommands::cmdToolList(CommandCall& call) {
    (void)call;
    utilxx_base::Json tools = utilxx_base::Json::array();
    if (auto ctx = plane_.agentContext()) {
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

asio::awaitable<CommandOutcome> ControlCommands::cmdToolCall(CommandCall& call) {
    const auto name = argString(call.args, "name");
    if (name.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少工具名", "name");
    }
    auto ctx = plane_.agentContext();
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

asio::awaitable<CommandOutcome> ControlCommands::cmdAsyncList(CommandCall& call) {
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    utilxx_base::Json works = utilxx_base::Json::array();
    for (const auto& work : target->session->asyncWorksSnapshot()) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["id"]             = work.id;
        item["kind"]           = work.kind;
        item["name"]           = work.name;
        item["state"]          = work.state;
        item["elapsedMs"]      = work.elapsedMs;
        works.push_back(std::move(item));
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["tasks"]          = std::move(works);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdAsyncCancel(CommandCall& call) {
    const auto id = argString(call.args, "id");
    if (id.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少任务 id", "id");
    }
    auto ctx  = plane_.agentContext();
    auto host = ctx ? ctx->host.lock() : nullptr;
    if (!host) {
        co_return CommandOutcome::failure(CommandError::Unsupported, "本进程没有后台任务管理器");
    }
    if (!host->asyncWork().cancel(id)) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "任务不存在或已结束", "id");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlCommands::cmdEventRead(CommandCall& call) {
    auto ctx = plane_.agentContext();
    if (!ctx || !ctx->eventHub) {
        co_return CommandOutcome::failure(CommandError::Unsupported, "本进程没有事件中心");
    }
    const auto        prefix = argString(call.args, "name");
    utilxx_base::Json data   = utilxx_base::Json::object();
    data["events"]           = ctx->eventHub->listEventsJson(prefix);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdEventPublish(CommandCall& call) {
    const auto name = argString(call.args, "name");
    if (name.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少事件名", "name");
    }
    auto ctx = plane_.agentContext();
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

} // namespace control
} // namespace agentxx
