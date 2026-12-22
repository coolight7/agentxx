#include "agentxx/control/help_text.h"

#include "agentxx/control/mcp_bridge.h"
#include "fmt/format.h"
#include <algorithm>

namespace agentxx {
namespace control {

namespace {

/// 命令表: 名字、安全级别、说明
void appendCommands(std::string& out, const HelpInputs& inputs) {
    if (inputs.commands == nullptr) {
        out += "  本进程没有命令表\n";
        return;
    }
    const auto names = inputs.commands->names();
    out += fmt::format("命令表 {} 条, 与 /cli/list 同源\n\n", names.size());
    for (const auto& name : names) {
        const auto spec = inputs.commands->find(name);
        if (!spec) {
            continue;
        }
        out += fmt::format(
            "  {:<28} {:<13} {}\n",
            spec->name,
            std::string{commandSafetyName(spec->safety)},
            spec->summary
        );
    }
}

/// MCP: 方法、工具入口与当前工具清单
void appendMcp(std::string& out, const HelpInputs& inputs) {
    out += "MCP\n\n";
    out += "  POST /mcp   JSON-RPC: initialize, ping, tools/list, tools/call\n";
    out += "  initialize 不需要会话头; 响应头 mcp-session-id 之后的请求必须携带\n\n";
    out += "工具入口\n";
    out += "  agentxx_command           固定存在, 参数 {\"command\":\"<命令名>\",\"args\":{...}}\n";
    out += "  agentxx_<命令名>          每条可经 MCP 调用的命令一个, 命令名中的点替换为下划线\n\n";
    out += "单独成工具的条件\n";
    out += "  安全级别为 remote_safe, 且命令声明了 mcp 出口;\n";
    out += "  插件命令还需插件设置 mcp_tool, 否则只能经 agentxx_command 调用。\n\n";
    out += "示例\n";
    out += "  {\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}\n";
    out += "  {\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":\n";
    out += "   {\"name\":\"agentxx_command\",\"arguments\":{\"command\":\"app.ping\"}}}\n\n";

    if (inputs.commands == nullptr) {
        out += "  本进程没有命令表\n";
        return;
    }
    std::vector<std::string> tools;
    for (const auto& name : inputs.commands->names()) {
        const auto spec = inputs.commands->find(name);
        if (spec && McpBridge::mcpExposed(*spec)) {
            tools.push_back(McpBridge::toolNameOf(name));
        }
    }
    std::sort(tools.begin(), tools.end());
    out += fmt::format("当前工具 {:d} 个, 不含通用入口\n\n", tools.size());
    for (const auto& tool : tools) {
        out += "  " + tool + "\n";
    }
}

/// `/cli` 接口: 路径、请求体、响应与错误码
void appendCliHttp(std::string& out) {
    out += "HTTP /cli 接口\n\n";
    out += "路径\n";
    out += "  GET  /cli                    自描述\n";
    out += "  GET  /cli/list               与 GET /cli 相同\n";
    out += "  GET  /cli/ping               存活与就绪\n";
    out += "  POST /cli                    执行命令\n";
    out += "  GET  /cli?uri=<链接>          按链接执行\n";
    out += "  GET  /cli?argv=<JSON 数组>    按启动参数执行\n\n";
    out += "请求体 (按顺序匹配)\n";
    out += "  {\"cmd\":\"session.list\",\"args\":{},\"sessionId\":\"...\",\"timeoutMs\":30000}\n";
    out += "  {\"argv\":[\"--cmd\",\"app.ping\",\"--args\",\"{}\"]}\n";
    out += "  {\"uri\":\"agentxx://send/?text=hello\"}\n\n";
    out += "响应\n";
    out += "  {\"ok\":true,\"cmd\":\"...\",\"runtimeId\":\"ax-...\",\"elapsedMs\":9,\"data\":{}}\n";
    out += "  {\"ok\":false,\"cmd\":\"...\",\"runtimeId\":\"ax-...\",\"elapsedMs\":3,\n";
    out += "   \"error\":{\"code\":\"...\",\"message\":\"...\",\"field\":\"...\"}}\n";
    out += "  field 仅在参数检查失败时出现\n\n";
    out += "错误码\n";
    {
        std::string line;
        size_t      count   = 0;
        const size_t perLine = 5;
        for (const auto code : kCommandErrorCodes) {
            if (count % perLine == 0) {
                line += "  ";
            } else {
                line += ", ";
            }
            line += std::string{code};
            ++count;
            if (count % perLine == 0) {
                line += "\n";
                out += line;
                line.clear();
            }
        }
        if (!line.empty()) {
            line += "\n";
            out += line;
        }
        out += "\n";
    }
    out += "自描述结构 (GET /cli)\n";
    out += "  {\"ok\":true,\"app\":\"agentxx\",\"appVersion\":\"...\",\"runtimeId\":\"ax-...\",\n";
    out += "   \"controlProtocol\":1,\"ready\":true,\"port\":7811,\"commandCount\":45,\n";
    out += "   \"commands\":[{\"name\":\"...\"}],\n";
    out += "   \"endpoints\":{\"ping\":\"/cli/ping\",\"list\":\"/cli/list\",\n";
    out += "                \"stream\":\"/cli/stream\",\"mcp\":\"/mcp\",\n";
    out += "                \"info\":\"/info\",\"help\":\"/help\"},\n";
    out += "   \"requests\":[...],\"errorCodes\":[...]}\n\n";
    out += "示例\n";
    out += "  curl -s http://127.0.0.1:7811/cli\n";
    out += "  curl -s -X POST http://127.0.0.1:7811/cli -d '{\"cmd\":\"app.ping\"}'\n";
    out += "  远程目标加请求头 Authorization: Bearer <凭据>\n\n";
}

} // namespace

std::vector<std::string_view> helpTopics() {
    return {"http", "info", "cli", "mcp", "deeplink", "commands"};
}

bool isHelpTopic(std::string_view topic) {
    if (topic == "all") {
        return true;
    }
    for (const auto candidate : helpTopics()) {
        if (candidate == topic) {
            return true;
        }
    }
    return false;
}

std::string helpOverview(const HelpInputs& inputs) {
    const auto& info = inputs.info;
    std::string out;
    out += fmt::format(
        "{} {} (commit {})\n",
        info.app,
        info.version,
        info.commit.empty() ? "-" : info.commit
    );
    out += fmt::format(
        "runtime  {}  mode {}  port {}\n",
        info.runtimeId.empty() ? "-" : info.runtimeId,
        info.mode.empty() ? "-" : info.mode,
        info.port
    );
    out += fmt::format("exe      {}\n", info.exePath);
    out += fmt::format("docs     {}\n", info.docs);
    out += "\n";
    out += "机器可读入口\n";
    out += "  GET /info   进程身份 (公开部分不含 process); 凭据有效或本机来源时含 process\n";
    out += "  GET /cli    命令表与请求格式自描述 (公开, 与 /cli/list 同一份)\n";
    out += "\n";
    out += "主题 (GET /help?topic=<名字>)\n";
    out += "  http        路由、凭据、限流、状态码、/cli 接口\n";
    out += "  info        /active 与 /info 的字段\n";
    out += "  cli         agentxx cli 的子命令、选项与退出码\n";
    out += "  mcp         POST /mcp 的方法与工具清单\n";
    out += "  deeplink    agentxx:// 链接形式与目标选择\n";
    out += fmt::format(
        "  commands    命令表 {} 条: 名字、安全级别、说明\n",
        inputs.commands == nullptr ? 0 : inputs.commands->size()
    );
    out += "  all         全部主题\n";
    out += "\n";
    out += "HTTP /cli 接口的细节见 topic=http; topic=cli 指命令行程序。\n";
    out += "/active 使用局域网发现协议的格式; /help 与命令表自描述 (/cli、/cli/list) 不需要凭据;\n";
    out += "/info 的公开部分同样不需要凭据, process 段需本机来源或有效凭据。\n";
    return out;
}

std::string helpTopic(const HelpInputs& inputs, std::string_view topic) {
    if (!isHelpTopic(topic)) {
        return {};
    }
    if (topic == "all") {
        std::string out;
        for (const auto name : helpTopics()) {
            out += fmt::format("===== {} =====\n", name);
            out += helpTopic(inputs, name);
            out += "\n";
        }
        return out;
    }

    std::string out;
    if (topic == "http") {
        out += "HTTP 接口\n\n";
        out += "公开\n";
        out += "  GET /active   设备信息与存活, 发现协议格式\n";
        out += "  GET /info     进程身份 (公开部分不含 process), 字段见 topic=info\n";
        out += "  GET /help     本说明, ?topic=<名字> 取单节\n";
        out += "  GET /cli      命令表与请求格式自描述 (无 uri/argv 时)\n";
        out += "  GET /cli/list 与 GET /cli 相同\n\n";
        out += "需要凭据 (本机回环免凭据)\n";
        out += "  GET  /cli/ping      存活与就绪\n";
        out += "  POST /cli           执行命令\n";
        out += "  GET  /cli?uri=...   按链接执行\n";
        out += "  GET  /cli?argv=...  按启动参数执行\n";
        out += "  GET  /cli/stream    SSE 事件流, 必须带凭据\n";
        out += "  GET  /auth/token    签发远程令牌, 仅回环来源\n";
        out += "  POST /mcp           MCP JSON-RPC, 见 topic=mcp\n\n";
        out += "凭据 (任选一种)\n";
        out += "  Authorization: Bearer <凭据>\n";
        out += "  X-Agentxx-Password: <凭据>\n";
        out += "  ?password=<凭据>\n";
        out += "  兼容旧名: X-Agentxx-Token, Token, ?token=\n\n";
        out += "限流\n";
        out += "  按来源地址计数: /cli 每分钟 60 次, /mcp 每分钟 240 次\n";
        out += "  超限回 429, Retry-After 为还需等待的秒数\n\n";
        out += "状态码\n";
        out += "  200  请求已受理; 命令失败同样返回 200, 看响应体 ok\n";
        out += "  400  请求体不合法或缺少 cmd\n";
        out += "  401  未提供凭据\n";
        out += "  403  凭据无效\n";
        out += "  404  路径不存在\n";
        out += "  405  方法不允许\n";
        out += "  429  超出频率限制\n";
        out += "  503  进程尚未就绪\n\n";
        appendCliHttp(out);
        out += "事件流 (GET /cli/stream)\n";
        out += "  session=<id>             只订阅一个会话\n";
        out += "  types=delta,turn_result  只订阅这些类型\n";
        out += "  until=turn_end           本轮结束后关闭\n";
        out += "  timeoutMs=<毫秒>         总时长上限\n";
        out += "  事件类型: ready, delta, turn_result, interrupt, interrupt_expired,\n";
        out += "            context_stats, heartbeat\n\n";
        out += "命令名与参数: topic=commands。命令行程序: topic=cli。\n";
        return out;
    }

    if (topic == "info") {
        out += "/active 与 /info\n\n";
        out += "GET /active (局域网发现协议)\n";
        out += "  {\"code\":2000,\"tip\":\"\",\"data\":{\"clientId\":\"...\",\"appType\":3,...}}\n";
        out += "  服务未开启时 data 为空字符串。\n\n";
        out += "GET /info (扁平 JSON, 字段固定, 缺失值给空字符串或 0)\n";
        out += "  app, appType, version, commit, repo, protocol\n";
        out += "  process{name, path, pid}\n";
        out += "  device{id, name, displayName, platform}\n";
        out += "  runtime{id, mode, startedAtMs}\n";
        out += "  port, endpoints, help, docs\n\n";
        out += "  appType: 0 未知, 1 musicxx, 2 lumenxx, 3 agentxx\n";
        out += "  process 只在凭据有效或本机来源时返回; 公开请求得到同一份 JSON 但去掉 process\n";
        out += "  process.path 为运行中可执行文件的绝对路径, process.name 为其末段\n";
        out += "  commit 在构建时写入, 无 git 时为空字符串\n";
        out += "  endpoints 列出本进程实际提供的路径\n";
        return out;
    }

    if (topic == "cli") {
        out += "agentxx cli\n\n";
        out += "用法\n";
        out += "  agentxx cli <子命令> [选项]\n\n";
        out += "本机命令 (不连接进程)\n";
        out += "  list [--json] [--lan]      列出运行中的 runtime; --lan 同时列出局域网设备\n";
        out += "  doctor                     检查注册目录、连接与版本\n";
        out += "  version                    版本与控制面协议版本\n";
        out += "  help                       本机用法\n\n";
        out += "控制命令 (连接指定 runtime)\n";
        out += "  ping                       存活与就绪, 取 /cli/ping\n";
        out += "  info                       进程身份, 取 /info\n";
        out += "  help [topic]               使用说明, 取 /help\n";
        out += "  commands                   命令表, 取 /cli/list\n";
        out += "  status                     当前会话与上下文摘要\n";
        out += "  send <文本>                发送输入, 默认等待本轮结束\n";
        out += "  watch [--for 秒]           跟随事件流\n";
        out += "  cancel                     取消当前轮次\n";
        out += "  sessions | context | models | tools | queue | interrupt | ui\n";
        out += "  devices [add|remove]       局域网设备与手工设备\n";
        out += "  token <list|issue|fetch|revoke>\n";
        out += "  call <命令> [--args JSON]  转发命令, 仅限 agentxx 目标\n";
        out += "  open \"<链接>\" [--wait]     执行 agentxx:// 链接\n";
        out += "  scheme [status|install|uninstall]\n\n";
        out += "选项\n";
        out += "  --target <值>       runtime ID、显示名、局域网设备 id 或 ip:port\n";
        out += "  --password <凭据>   远程凭据, 本机目标不需要\n";
        out += "  --json              输出原始响应 JSON\n";
        out += "  --timeout <秒>      单次请求超时, 默认 30\n";
        out += "  --registry <目录>   覆盖注册目录, 等价于 AGENTXX_RUNTIME_DIR\n";
        out += "  --quiet             只输出结果\n\n";
        out += "退出码\n";
        out += "  0 成功, 1 参数错误, 2 找不到唯一目标, 3 等待超时, 4 命令执行失败,\n";
        out += "  5 协议版本不匹配, 6 鉴权失败, 7 目标不支持\n\n";
        out += "目标解析顺序\n";
        out += "  --target, 工作目录匹配的 runtime, 本机唯一 runtime, 报错并列出候选\n\n";
        out += "子命令通过 HTTP 接口执行, 接口细节见 topic=http。\n";
        return out;
    }

    if (topic == "mcp") {
        appendMcp(out, inputs);
        return out;
    }

    if (topic == "deeplink") {
        out += "深链接\n\n";
        out += "  agentxx://send/?text=...                      发送输入\n";
        out += "  agentxx://call/?cmd=...&args=<JSON>           执行 remote_safe 命令\n";
        out += "  agentxx://open/?path=<文件>                   发送文件作为附件\n";
        out += "  agentxx://session/?id=...                     切换会话\n";
        out += "  agentxx://devices/                            列出局域网设备\n";
        out += "  agentxx://target/<runtimeId>/send/?text=...   指定目标\n\n";
        out += "规则\n";
        out += "  参数值做百分号解码, + 不视为空格; 链接总长度上限 8 KB\n";
        out += "  仅接受 remote_safe 命令, local 一律拒绝\n";
        out += "  目标选择: 链接中的 target, 最近活跃的带界面 runtime, 唯一 runtime, 报错\n";
        out += "  接收进程只解析与转发, 不加载配置、不执行命令\n";
        return out;
    }

    // commands
    appendCommands(out, inputs);
    return out;
}

} // namespace control
} // namespace agentxx
