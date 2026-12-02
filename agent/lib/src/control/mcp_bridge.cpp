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
    // 通用入口放第一条: 新命令不必新增工具, 客户端可以只认这一个入口
    utilxx_base::Json generic = utilxx_base::Json::object();
    generic["name"]          = std::string{kGenericToolName};
    generic["title"]         = "控制命令通用入口";
    generic["description"]   = "调用一条控制命令; 只有 remote_safe 的命令能这样调"
                               " (命令名与参数见 app.commands)";
    utilxx_base::Json genericSchema = utilxx_base::Json::object();
    genericSchema["type"]           = "object";
    utilxx_base::Json genericProps  = utilxx_base::Json::object();
    utilxx_base::Json commandProp   = utilxx_base::Json::object();
    commandProp["type"]             = "string";
    commandProp["description"]      = "命令全名, 例如 session.list";
    utilxx_base::Json argsProp      = utilxx_base::Json::object();
    argsProp["type"]                = "object";
    argsProp["description"]         = "命令参数 (没有参数时省略)";
    genericProps["command"]         = std::move(commandProp);
    genericProps["args"]            = std::move(argsProp);
    genericSchema["properties"]     = std::move(genericProps);
    genericSchema["required"]       = utilxx_base::Json::array({"command"});
    generic["inputSchema"]          = std::move(genericSchema);
    tools.push_back(std::move(generic));

    for (const auto& name : registry.names()) {
        const auto* spec = registry.find(name);
        if (spec == nullptr || !mcpExposed(*spec)) {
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

bool McpBridge::mcpExposed(const CommandSpec& spec) {
    if (!spec.hasFace(CommandFace::Mcp)) {
        return false;
    }
    // MCP 里没有确认交互: `local` 与 `remote_confirm` 一律不暴露
    if (spec.safety != CommandSafety::RemoteSafe) {
        return false;
    }
    return spec.mcpTool;
}

std::string
    McpBridge::checkGenericTarget(const CommandRegistry& registry, std::string_view command) {
    const auto* spec = registry.find(command);
    if (spec == nullptr) {
        return fmt::format("未知命令: {} (先调 app.commands 看命令表)", std::string{command});
    }
    if (!spec->hasFace(CommandFace::Mcp)) {
        return fmt::format("命令 {} 没有 mcp 出口", std::string{command});
    }
    if (spec->safety == CommandSafety::Local) {
        return fmt::format("命令 {} 只接受本机来源, 不能经 MCP 调用", std::string{command});
    }
    if (spec->safety == CommandSafety::RemoteConfirm) {
        return fmt::format("命令 {} 需要本机逐次确认, 不能经 MCP 调用", std::string{command});
    }
    return {};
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
        utilxx_base::Json arguments = utilxx_base::Json::object();
        if (auto argsIt = params.find("arguments");
            argsIt != params.end() && argsIt->is_object()) {
            arguments = *argsIt;
        }
        // 通用入口: `{command, args}` 指定要调的命令; 单独工具: 工具名就是命令
        std::string command;
        if (toolName == kGenericToolName) {
            auto cmdIt = arguments.find("command");
            if (cmdIt == arguments.end() || !cmdIt->is_string()) {
                co_return errorResponse(id, kInvalidParams, "缺少 command");
            }
            command = cmdIt->get<std::string>();
            if (auto rejection = checkGenericTarget(plane.commands(), command); !rejection.empty()) {
                co_return errorResponse(id, kInvalidParams, rejection);
            }
            utilxx_base::Json inner = utilxx_base::Json::object();
            if (auto argsIt = arguments.find("args");
                argsIt != arguments.end() && argsIt->is_object()) {
                inner = *argsIt;
            }
            arguments = std::move(inner);
        } else {
            command = commandOf(plane.commands(), toolName);
            if (command.empty()) {
                co_return errorResponse(
                    id,
                    kInvalidParams,
                    fmt::format("未知工具: {} (先调 tools/list)", toolName)
                );
            }
            const auto* spec = plane.commands().find(command);
            if (spec == nullptr || !mcpExposed(*spec)) {
                co_return errorResponse(
                    id,
                    kInvalidParams,
                    fmt::format(
                        "工具 {} 不能用: 命令可能只接受本机来源或需要逐次确认, "
                        "插件命令还要声明 mcp_tool",
                        toolName
                    )
                );
            }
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
