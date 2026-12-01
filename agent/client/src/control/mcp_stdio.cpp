#include "agentxx-client/control/mcp_stdio.h"

#include "agentxx-client/control/cli_client.h"
#include "agentxx/control/constants.h"
#include "agentxx/control/json_util.h"
#include "agentxx/control/mcp_bridge.h"
#include "agentxx/version.h"
#include "fmt/format.h"
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace agentxx {
namespace client {

namespace {

/// stdio 模式的选项
struct McpOptions {
    std::string target;
    std::string password;
    std::string registryDir;
    int         timeoutSeconds = 60;
};

McpOptions parseOptions(int argc, char** argv) {
    McpOptions options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i] != nullptr ? argv[i] : "";
        const bool        hasNext = i + 1 < argc;
        if (arg == "--target" && hasNext) {
            options.target = argv[++i];
        } else if ((arg == "--password" || arg == "--token") && hasNext) {
            options.password = argv[++i];
        } else if (arg == "--registry" && hasNext) {
            options.registryDir = argv[++i];
        } else if (arg == "--timeout" && hasNext) {
            try {
                options.timeoutSeconds = std::stoi(argv[++i]);
            } catch (...) {
                // 取值非法时保留默认值
            }
        }
    }
    return options;
}

utilxx_base::Json errorResponse(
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

utilxx_base::Json resultResponse(const utilxx_base::Json& id, utilxx_base::Json result) {
    utilxx_base::Json out = utilxx_base::Json::object();
    out["jsonrpc"]        = "2.0";
    out["id"]             = id;
    out["result"]         = std::move(result);
    return out;
}

void writeLine(const utilxx_base::Json& message) {
    std::cout << message.dump() << "\n" << std::flush;
}

/// 从 `/cli/list` 的应答里挑出可用的工具
utilxx_base::Json buildTools(const utilxx_base::Json& listBody) {
    utilxx_base::Json tools = utilxx_base::Json::array();
    const auto        data  = listBody.value("data", utilxx_base::Json::object());
    for (const auto& command : data.value("commands", utilxx_base::Json::array())) {
        const auto name = command.value("name", std::string{});
        if (name.empty()) {
            continue;
        }
        // 只暴露声明了 mcp 出口的命令
        bool mcpFace = false;
        for (const auto& face : command.value("faces", utilxx_base::Json::array())) {
            if (face.is_string() && face.get<std::string>() == "mcp") {
                mcpFace = true;
                break;
            }
        }
        if (!mcpFace) {
            continue;
        }
        utilxx_base::Json item = utilxx_base::Json::object();
        item["name"]            = control::McpBridge::toolNameOf(name);
        item["title"]           = name;
        item["description"]     = command.value("summary", std::string{});
        item["inputSchema"] = command.value("params", utilxx_base::Json::object());
        tools.push_back(std::move(item));
    }
    utilxx_base::Json result = utilxx_base::Json::object();
    result["tools"]          = std::move(tools);
    return result;
}

/// 工具名 → 命令名 (按 `/cli/list` 的清单反查)
std::string commandForTool(const utilxx_base::Json& listBody, std::string_view toolName) {
    const auto data = listBody.value("data", utilxx_base::Json::object());
    for (const auto& command : data.value("commands", utilxx_base::Json::array())) {
        const auto name = command.value("name", std::string{});
        if (!name.empty() && control::McpBridge::toolNameOf(name) == toolName) {
            return name;
        }
    }
    return {};
}

/// 一条请求的处理结果 (空 = 通知, 不需要应答)
std::optional<utilxx_base::Json> handleRequest(
    const CliTarget&         target,
    const utilxx_base::Json& request,
    int                      timeoutSeconds,
    std::string&             diagnostic
) {
    if (!request.is_object()) {
        return errorResponse(utilxx_base::Json{}, -32600, "请求必须是 JSON 对象");
    }
    const auto  idIt         = request.find("id");
    const bool  isNotification = idIt == request.end() || idIt->is_null();
    const auto  id = isNotification ? utilxx_base::Json{} : *idIt;
    const auto  methodIt = request.find("method");
    if (methodIt == request.end() || !methodIt->is_string()) {
        return errorResponse(id, -32600, "缺少 method");
    }
    const auto        method = methodIt->get<std::string>();
    utilxx_base::Json params = utilxx_base::Json::object();
    if (auto it = request.find("params"); it != request.end() && it->is_object()) {
        params = *it;
    }

    if (method == "initialize") {
        std::string version{"2025-06-18"};
        if (auto it = params.find("protocolVersion"); it != params.end() && it->is_string()) {
            version = it->get<std::string>();
        }
        utilxx_base::Json capabilities = utilxx_base::Json::object();
        capabilities["tools"]          = utilxx_base::Json::object();
        utilxx_base::Json serverInfo   = utilxx_base::Json::object();
        serverInfo["name"]             = "agentxx-control";
        serverInfo["version"]          = std::string{agentxx::kVersion};
        serverInfo["target"]           = target.runtimeId.empty() ? target.baseUrl : target.runtimeId;

        utilxx_base::Json result  = utilxx_base::Json::object();
        result["protocolVersion"] = std::move(version);
        result["capabilities"]    = std::move(capabilities);
        result["serverInfo"]      = std::move(serverInfo);
        return resultResponse(id, std::move(result));
    }
    if (method.starts_with("notifications/")) {
        return std::nullopt;
    }
    if (method == "ping") {
        return resultResponse(id, utilxx_base::Json::object());
    }

    if (method != "tools/list" && method != "tools/call") {
        return errorResponse(id, -32601, fmt::format("未实现的方法: {}", method));
    }

    // 工具清单每次现取: 控制面的命令表会随插件加载/卸载变化
    auto listReply = callCliGet(target, control::kRouteCliList, timeoutSeconds);
    if (!listReply.ok()) {
        diagnostic = fmt::format("[mcp] 读取命令表失败: {}", listReply.errorMessage());
        return errorResponse(id, -32603, "控制面不可用 (见 stderr)");
    }
    if (method == "tools/list") {
        return resultResponse(id, buildTools(listReply.body));
    }

    auto nameIt = params.find("name");
    if (nameIt == params.end() || !nameIt->is_string()) {
        return errorResponse(id, -32602, "缺少工具名 name");
    }
    const auto toolName = nameIt->get<std::string>();
    const auto command  = commandForTool(listReply.body, toolName);
    if (command.empty()) {
        return errorResponse(id, -32602, fmt::format("未知工具: {}", toolName));
    }
    utilxx_base::Json arguments = utilxx_base::Json::object();
    if (auto it = params.find("arguments"); it != params.end() && it->is_object()) {
        arguments = *it;
    }
    auto reply = callCliCommand(target, command, std::move(arguments), {}, timeoutSeconds);
    if (!reply.transportOk) {
        diagnostic = fmt::format("[mcp] {} 调用失败: {}", command, reply.error);
        return errorResponse(id, -32603, "请求控制面失败 (见 stderr)");
    }
    utilxx_base::Json text = utilxx_base::Json::object();
    text["cmd"]            = command;
    text["ok"]             = reply.ok();
    text["data"]           = reply.body.value("data", utilxx_base::Json::object());
    if (!reply.ok()) {
        utilxx_base::Json error = utilxx_base::Json::object();
        error["code"]           = reply.errorCode();
        error["message"]        = reply.errorMessage();
        text["error"]           = std::move(error);
    }
    utilxx_base::Json contentItem = utilxx_base::Json::object();
    contentItem["type"]           = "text";
    contentItem["text"]           = text.dump();

    utilxx_base::Json result    = utilxx_base::Json::object();
    result["content"]           = utilxx_base::Json::array();
    result["content"].push_back(std::move(contentItem));
    result["isError"]           = !reply.ok();
    result["structuredContent"] = std::move(text);
    return resultResponse(id, std::move(result));
}

} // namespace

int runControlMcpStdio(int argc, char** argv) {
    const auto options = parseOptions(argc, argv);

    // 目标解析失败时不要立刻退出: MCP 客户端会先把 initialize 发过来, 那时再报错
    std::string                           resolveError;
    std::vector<control::RuntimeIdentity> candidates;
    auto target = resolveCliTarget(
        options.registryDir,
        options.target,
        options.password,
        resolveError,
        candidates
    );

    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.find_first_not_of(" \t\r\n") == std::string::npos) {
            continue;
        }
        auto request = control::parseJsonSafe(line);
        if (request.is_null()) {
            writeLine(errorResponse(utilxx_base::Json{}, -32700, "无法解析这一行 JSON"));
            continue;
        }
        if (!target.has_value()) {
            // 每次读文件重试: 客户端可能先启动, 目标进程稍后才起来
            target = resolveCliTarget(
                options.registryDir,
                options.target,
                options.password,
                resolveError,
                candidates
            );
            if (!target.has_value()) {
                writeLine(
                    errorResponse(
                        request.value("id", utilxx_base::Json{}),
                        -32603,
                        fmt::format("找不到目标: {}", resolveError)
                    )
                );
                continue;
            }
        }

        std::string diagnostic;
        auto        reply = handleRequest(*target, request, options.timeoutSeconds, diagnostic);
        if (!diagnostic.empty()) {
            std::cerr << diagnostic << "\n";
        }
        if (reply.has_value()) {
            writeLine(*reply);
        }
    }
    return 0;
}

} // namespace client
} // namespace agentxx
