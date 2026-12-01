#include "agentxx/control/mcp_bridge.h"

#include "agentxx/control/control_plane.h"
#include "agentxx/util/exception.h"
#include "agentxx/version.h"
#include "fmt/format.h"
#include "utilxx_base/log.h"

namespace agentxx {
namespace control {

namespace {

/// MCP 工具名前缀
constexpr std::string_view kToolPrefix = "agentxx_";

/// JSON-RPC 标准错误码
constexpr int kParseError     = -32700;
constexpr int kInvalidRequest = -32600;
constexpr int kMethodNotFound = -32601;
constexpr int kInvalidParams  = -32602;

utilxx_base::Json resultResponse(const utilxx_base::Json& id, utilxx_base::Json result) {
    utilxx_base::Json out = utilxx_base::Json::object();
    out["jsonrpc"]        = "2.0";
    out["id"]             = id;
    out["result"]         = std::move(result);
    return out;
}

/// 请求是否带 id (带 id 才需要应答)
bool hasId(const utilxx_base::Json& request) {
    auto it = request.find("id");
    return it != request.end() && !it->is_null();
}

} // namespace

std::string McpBridge::toolNameOf(std::string_view command) {
    std::string out{kToolPrefix};
    out.reserve(out.size() + command.size());
    for (const char c : command) {
        out.push_back(c == '.' ? '_' : c);
    }
    return out;
}

std::string McpBridge::commandOf(const CommandRegistry& registry, std::string_view toolName) {
    for (const auto& name : registry.names()) {
        if (toolNameOf(name) == toolName) {
            return name;
        }
    }
    return {};
}

utilxx_base::Json McpBridge::listTools(const CommandRegistry& registry) {
    utilxx_base::Json tools = utilxx_base::Json::array();
    for (const auto& name : registry.names()) {
        const auto* spec = registry.find(name);
        if (spec == nullptr || !spec->hasFace(CommandFace::Mcp)) {
            continue;
        }
        utilxx_base::Json item = utilxx_base::Json::object();
        item["name"]            = toolNameOf(name);
        item["title"]           = name;
        item["description"]     = spec->summary;
        item["inputSchema"]     = spec->paramsSchema();
        tools.push_back(std::move(item));
    }
    utilxx_base::Json result = utilxx_base::Json::object();
    result["tools"]          = std::move(tools);
    return result;
}

utilxx_base::Json McpBridge::errorResponse(
    const utilxx_base::Json& id,
    int                      code,
    std::string_view         message
) {
    utilxx_base::Json error = utilxx_base::Json::object();
    error["code"]           = code;
    error["message"]        = std::string{message};

    utilxx_base::Json out = utilxx_base::Json::object();
    out["jsonrpc"]        = "2.0";
    out["id"]             = id;
    out["error"]          = std::move(error);
    return out;
}

asio::awaitable<utilxx_base::Json> McpBridge::handle(
    ControlPlane&            plane,
    const utilxx_base::Json& request,
    CommandCall              call
) {
    if (!request.is_object()) {
        co_return errorResponse(utilxx_base::Json{}, kInvalidRequest, "请求必须是 JSON 对象");
    }
    const auto idIt = request.find("id");
    const utilxx_base::Json id
        = (idIt == request.end() || idIt->is_null()) ? utilxx_base::Json{} : *idIt;
    const bool isNotification = id.is_null();

    auto methodIt = request.find("method");
    if (methodIt == request.end() || !methodIt->is_string()) {
        co_return errorResponse(id, kInvalidRequest, "缺少 method");
    }
    const auto method = methodIt->get<std::string>();
    utilxx_base::Json params = utilxx_base::Json::object();
    if (auto paramsIt = request.find("params");
        paramsIt != request.end() && paramsIt->is_object()) {
        params = *paramsIt;
    }

    // ---- 生命周期 ----
    if (method == "initialize") {
        std::string version{kMcpBridgeProtocolVersion};
        if (auto it = params.find("protocolVersion"); it != params.end() && it->is_string()) {
            version = it->get<std::string>();
        }
        utilxx_base::Json toolsCapability = utilxx_base::Json::object();
        toolsCapability["listChanged"]    = false;
        utilxx_base::Json capabilities    = utilxx_base::Json::object();
        capabilities["tools"]             = std::move(toolsCapability);
        utilxx_base::Json serverInfo      = utilxx_base::Json::object();
        serverInfo["name"]                = "agentxx-control";
        serverInfo["version"]             = std::string{agentxx::kVersion};
        serverInfo["runtimeId"]           = plane.runtimeId();

        utilxx_base::Json result = utilxx_base::Json::object();
        result["protocolVersion"] = std::move(version);
        result["capabilities"]    = std::move(capabilities);
        result["serverInfo"]      = std::move(serverInfo);
        co_return resultResponse(id, std::move(result));
    }
    if (method == "notifications/initialized" || method.starts_with("notifications/")) {
        // 通知不需要应答; 未知通知同样静默(规范允许)
        co_return utilxx_base::Json{};
    }
    if (method == "ping") {
        co_return resultResponse(id, utilxx_base::Json::object());
    }

    // ---- 工具 ----
    if (method == "tools/list") {
        co_return resultResponse(id, listTools(plane.commands()));
    }
    if (method == "tools/call") {
        auto nameIt = params.find("name");
        if (nameIt == params.end() || !nameIt->is_string()) {
            co_return errorResponse(id, kInvalidParams, "缺少工具名 name");
        }
        const auto toolName = nameIt->get<std::string>();
        const auto command  = commandOf(plane.commands(), toolName);
        if (command.empty()) {
            co_return errorResponse(
                id,
                kInvalidParams,
                fmt::format("未知工具: {} (先调 tools/list)", toolName)
            );
        }
        utilxx_base::Json arguments = utilxx_base::Json::object();
        if (auto argsIt = params.find("arguments");
            argsIt != params.end() && argsIt->is_object()) {
            arguments = *argsIt;
        }
        // 工具名里已经指定了命令: 参数整体作为命令参数
        call.face   = CommandFace::Mcp;
        call.source = "mcp";
        call.args   = std::move(arguments);

        auto outcome = co_await agentxx::util::catchErrorAsync<CommandOutcome>(
            [&]() -> asio::awaitable<CommandOutcome> {
                co_return co_await plane.runCommand(command, call);
            },
            [](std::string errmsg) -> asio::awaitable<CommandOutcome> {
                co_return CommandOutcome::failure(CommandError::Internal, std::move(errmsg));
            }
        );
        // 命令自己的结果一律放进 content: MCP 客户端据此展示, isError 只表示命令失败
        utilxx_base::Json text = utilxx_base::Json::object();
        text["cmd"]  = command;
        text["ok"]   = outcome.ok;
        text["data"] = outcome.data;
        if (!outcome.ok) {
            utilxx_base::Json error = utilxx_base::Json::object();
            error["code"]           = outcome.code;
            error["message"]        = outcome.message;
            if (!outcome.field.empty()) {
                error["field"] = outcome.field;
            }
            text["error"] = std::move(error);
        }
        utilxx_base::Json contentItem = utilxx_base::Json::object();
        contentItem["type"]           = "text";
        contentItem["text"]           = text.dump();

        utilxx_base::Json result = utilxx_base::Json::object();
        result["content"]        = utilxx_base::Json::array();
        result["content"].push_back(std::move(contentItem));
        result["isError"]        = !outcome.ok;
        result["structuredContent"] = std::move(text);
        co_return resultResponse(id, std::move(result));
    }

    if (isNotification) {
        co_return utilxx_base::Json{};
    }
    XX_LOGD("[control] mcp unknown method: {}", method);
    co_return errorResponse(id, kMethodNotFound, fmt::format("未实现的方法: {}", method));
}

} // namespace control
} // namespace agentxx
