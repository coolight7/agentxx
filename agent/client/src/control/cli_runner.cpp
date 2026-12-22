#include "agentxx-client/control/cli_runner.h"

#include "agentxx-client/control/cli_client.h"
#include "agentxx/control/constants.h"
#include "agentxx/control/deeplink.h"
#include "agentxx/control/identity.h"
#include "agentxx/control/json_util.h"
#include "agentxx/control/uri_scheme.h"
#include "agentxx/version.h"
#include "fmt/format.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace agentxx {
namespace client {

namespace {

namespace fs = std::filesystem;

/// 整数取值: 整段文本都必须是数字 (像 `12abc` 这样带尾巴的不算)
bool parseWholeNumber(std::string_view text, int& out) {
    int        parsed = 0;
    const auto result = utilxx_base::parseNumberFromString(text, parsed);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) {
        return false;
    }
    out = parsed;
    return true;
}

/// 布尔开关的取值 (`--json=true` / `--quiet=false`)
/// - 认 true/false 以及常用的 1/0、yes/no、on/off (不分大小写)
std::optional<bool> parseBooleanText(std::string_view text) {
    const auto lowered = utilxx_base::toLower(text);
    if (lowered == "true" || lowered == "1" || lowered == "yes" || lowered == "on") {
        return true;
    }
    if (lowered == "false" || lowered == "0" || lowered == "no" || lowered == "off") {
        return false;
    }
    return std::nullopt;
}

/// 一次调用的参数解析结果
///
/// 选项的取值只存 `options`, 布尔开关只存 `flags`: 常用选项用成员函数读, 不另存一份。
struct Invocation {
    std::string                        command;
    std::vector<std::string>           positionals;
    /// 取值选项: 键是去掉 `--` 的名字 (`--token` 与 `--password` 归到同一个 `password`)
    std::map<std::string, std::string> options;
    /// 取值为真的布尔开关, 名字带 `--` 前缀 (如 `--json`)
    std::set<std::string>              flags;

    bool has(std::string_view name) const {
        return flags.contains(std::string{name}) || options.contains(std::string{name});
    }

    std::string option(std::string_view name, std::string fallback = {}) const {
        auto it = options.find(std::string{name});
        return it == options.end() ? std::move(fallback) : it->second;
    }

    int optionInt(std::string_view name, int fallback) const {
        auto it = options.find(std::string{name});
        if (it == options.end() || it->second.empty()) {
            return fallback;
        }
        int parsed = 0;
        return parseWholeNumber(it->second, parsed) ? parsed : fallback;
    }

    /// 目标: runtime ID / 显示名 / `ip:port` / 局域网设备 id
    std::string target() const { return option("target"); }
    /// 凭据 (`--password`, 旧别名 `--token`)
    std::string password() const { return option("password"); }
    /// 覆盖注册目录; 空 = 用默认目录
    std::string registryDir() const { return option("registry"); }
    /// 单次请求超时 (秒), 默认 30
    int timeoutSeconds() const { return optionInt("timeout", 30); }
    /// 是否显式给了 `--timeout`
    bool timeoutExplicit() const { return options.contains("timeout"); }
    /// 原样打印应答 JSON
    bool json() const { return flags.contains("--json"); }
    /// 只输出结果
    bool quiet() const { return flags.contains("--quiet"); }
};

const std::set<std::string>& valueOptions() {
    static const std::set<std::string> names = {
        "--target", "--password", "--token", "--timeout", "--registry", "--session", "--model",
        "--types",  "--for",      "--count", "--limit",   "--args",     "--attach",  "--id",
        "--name",   "--scope",    "--cmd",   "--text",    "--level",    "--keyword", "--address",
        "--title",  "--path",     "--host",  "--port",    "--uri",
    };
    return names;
}

const std::set<std::string>& booleanFlags() {
    static const std::set<std::string> names = {
        "--json",
        "--quiet",
        "--local",
        "--lan",
        "--all",
        "--stream",
        "--no-wait",
        "--refresh",
        "--wait",
        "--force",
        "--help",
        "-h",
    };
    return names;
}

void printUsage(std::ostream& os) {
    os << R"(Usage: agentxx cli <command> [options]

本机命令 (不需要连进程)
  list [--json] [--lan]            列出本机运行中的 runtime (--lan 连局域网设备一起列)
  doctor                           诊断注册目录、连接、版本
  version                          版本 (本进程 + 控制面协议版本)
  help                             本机用法 (带 --target 时问对端的 /help)

控制命令 (连到指定 runtime)
  ping                             存活与就绪
  info                             对方信息 (/info: 可执行文件、版本、路由)
  help [topic] --target <目标>     对方的 /help
                                    topic: http/info/cli/mcp/deeplink/commands/all
  commands                         命令表 (/cli/list)
  status                           当前会话与上下文摘要
  send <文本> [--session ID] [--model 名] [--no-wait]
                                   发一条输入; 默认等本轮结束并打印回复
  watch [--session ID] [--types a,b] [--for 秒]
                                   跟随事件流
  cancel [--session ID]            取消当前轮次
  sessions [list|new|select <id>|rename <标题>|compact] [...]
  context [--session ID] [--limit N]
                                   会话的 LLM 上下文消息
  models [list|use <名>]           模型清单与切换
  tools                            工具清单
  queue <clear|remove <id>|run-next> [...]
  interrupt <list|respond <id> [--args JSON]>
  ui switch-session <id>           让本机界面切到这个会话
  devices [--refresh]              局域网设备 (lan.devices)
  devices add <ip:port> / remove <ip:port>
  token <list|issue <名> [--scope read|chat|full]|fetch|revoke <id>>
                                   本机令牌清单 / 签发 / 向目标要一枚 / 撤销
  call <命令> [--args JSON] [--session ID]
                                   通用转发: 任何命令名都能调
  open "<链接>" [--wait]          执行一条 agentxx:// 链接 (系统打开链接时调用)
  scheme [status|install|uninstall]
                                   查看、注册或移除 agentxx:// 链接处理器

选项
  --target <值>       目标 runtime ID / 显示名 / 局域网设备 id / ip:port
  --password <凭据>   远程密码或令牌 (--token 为旧别名); 本机目标不需要
  --json              原样打印响应 JSON (脚本用)
  --timeout <秒>      单次请求超时, 默认 30
  --registry <目录>   覆盖注册目录 (等同 AGENTXX_RUNTIME_DIR)
  --quiet             只输出结果
  --                  后面的参数都当位置参数 (用来传以 `-` 开头的文本)
开关选项也可以写 `--json=true` / `--json=false`; 不认识的选项报参数错误 (退出码 1)。

退出码
  0 成功   1 参数错误   2 找不到唯一目标   3 等待超时
  4 命令执行失败   5 协议版本不匹配   6 鉴权失败   7 目标不支持该命令

原来的 stdio 交互模式已改名为 `agentxx stdio`。
)";
}

bool parseInvocation(const std::vector<std::string>& args, Invocation& out, std::string& error) {
    // 非选项参数: 第一个是子命令, 其余是位置参数
    const auto addPositional = [&out](const std::string& arg) {
        if (out.command.empty()) {
            out.command = arg;
        } else {
            out.positionals.push_back(arg);
        }
    };
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg.empty()) {
            continue;
        }
        if (arg == "--") {
            // 终止选项解析: 后面的参数都按位置参数收, 用于传以 `-` 开头的文本
            for (++i; i < args.size(); ++i) {
                if (!args[i].empty()) {
                    addPositional(args[i]);
                }
            }
            break;
        }
        if (arg[0] != '-') {
            addPositional(arg);
            continue;
        }
        std::string name = arg;
        std::string value;
        bool        hasEq = false;
        if (auto eq = arg.find('='); eq != std::string::npos) {
            name  = arg.substr(0, eq);
            value = arg.substr(eq + 1);
            hasEq = true;
        }
        if (booleanFlags().contains(name)) {
            if (!hasEq) {
                out.flags.insert(name);
                continue;
            }
            // `--flag=值` 与 `--flag` 是同一种表示: 值解析成真假后收进 flags
            const auto enabled = parseBooleanText(value);
            if (!enabled.has_value()) {
                error = fmt::format("选项 `{}` 的取值不是布尔值: `{}`", name, value);
                return false;
            }
            if (*enabled) {
                out.flags.insert(name);
            } else {
                out.flags.erase(name);
            }
            continue;
        }
        if (!valueOptions().contains(name)) {
            error = fmt::format("未知选项 `{}`", name);
            return false;
        }
        if (!hasEq) {
            if (i + 1 >= args.size()) {
                error = fmt::format("选项 `{}` 缺少取值", name);
                return false;
            }
            value = args[++i];
        }
        if (name == "--timeout") {
            int seconds = 0;
            if (!parseWholeNumber(value, seconds) || seconds < 0) {
                error = fmt::format("`--timeout` 取值不是非负整数: `{}`", value);
                return false;
            }
            value = std::to_string(seconds);
        }
        // `--token` 是 `--password` 的旧别名: 两者归到同一个选项, 后给的生效
        const std::string key = name == "--token"
                                    ? std::string{"password"}
                                    : (name.starts_with("--") ? name.substr(2) : name);
        out.options[key] = value;
    }
    return true;
}

std::string formatAge(int64_t ageMs) {
    if (ageMs <= 0) {
        return "刚刚";
    }
    if (ageMs < 60 * 1000) {
        return fmt::format("{} 秒前", ageMs / 1000);
    }
    if (ageMs < 60 * 60 * 1000) {
        return fmt::format("{} 分钟前", ageMs / (60 * 1000));
    }
    if (ageMs < 24LL * 60 * 60 * 1000) {
        return fmt::format("{} 小时前", ageMs / (60LL * 60 * 1000));
    }
    return fmt::format("{} 天前", ageMs / (24LL * 60 * 60 * 1000));
}

/// 设备的应用名: TXT 里的 `app` 优先, 没有时按 `appType` 说 (音乐系不写 `app`)
std::string deviceApp(const utilxx_base::Json& device) {
    auto app = device.value("app", std::string{});
    if (!app.empty()) {
        return app;
    }
    return device.value("appName", std::string{});
}

std::string currentWorkDir() {
    std::error_code ec;
    auto            path = fs::current_path(ec);
    if (ec) {
        return {};
    }
    return path.lexically_normal().generic_string();
}

int exitCodeForReply(const CliReply& reply) {
    if (reply.transportOk && reply.status == 200 && reply.ok()) {
        return static_cast<int>(CliExitCode::Ok);
    }
    if (!reply.transportOk) {
        return static_cast<int>(CliExitCode::Timeout);
    }
    // 426 Upgrade Required: 对端要求用另一种协议版本说话
    if (reply.status == 426) {
        return static_cast<int>(CliExitCode::Protocol);
    }
    if (reply.status == 401 || reply.status == 403) {
        return static_cast<int>(CliExitCode::Auth);
    }
    const auto code = reply.errorCode();
    if (code == "unsupported") {
        return static_cast<int>(CliExitCode::Unsupported);
    }
    if (code == "timeout") {
        return static_cast<int>(CliExitCode::Timeout);
    }
    return static_cast<int>(CliExitCode::CommandError);
}

void printFailure(const CliReply& reply, bool json) {
    if (json) {
        std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                  << "\n";
        return;
    }
    if (!reply.transportOk) {
        std::cerr << "[cli] 连接失败: " << reply.error << "\n";
        return;
    }
    std::cerr << fmt::format(
        "[cli] {} (HTTP {}){}\n",
        reply.errorMessage().empty() ? std::string{"命令执行失败"} : reply.errorMessage(),
        reply.status,
        reply.errorCode().empty() ? std::string{} : fmt::format(" [{}]", reply.errorCode())
    );
}

/// 解析目标; 失败时填 `error`
/// - `requireCredential = false` 用于 `/info` `/help` 这类公开端点
bool prepareTarget(
    const Invocation& inv,
    CliTarget&        target,
    std::string&      error,
    bool              requireCredential = true
) {
    std::vector<control::RuntimeIdentity> candidates;
    const std::string                     wanted = inv.target();
    auto resolved
        = resolveCliTarget(inv.registryDir(), wanted, inv.password(), error, candidates);
    if (!resolved.has_value() && !wanted.empty() && wanted.find(':') == std::string::npos
        && !wanted.starts_with("ax-")) {
        // 既不是本机 runtime ID 也不是 `ip:port`: 当成局域网设备 id, 用发现表换地址
        resolved = resolveLanTarget(inv.registryDir(), wanted, inv.password(), error);
    }
    if (!resolved.has_value()) {
        return false;
    }
    target = std::move(*resolved);
    // 需要凭据的命令: 远程目标没有凭据就不发, 直接告诉用户怎么给
    if (requireCredential && !target.local && target.credential.empty()) {
        error = "目标是远程设备, 需要 --password <凭据>";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// 本机命令
// ---------------------------------------------------------------------------

int commandList(const Invocation& inv) {
    const auto cwd     = currentWorkDir();
    const auto entries = enumerateRuntimeFiles(inv.registryDir());
    if (entries.empty()) {
        if (!inv.quiet()) {
            std::cerr << "[cli] 没有运行中的 agentxx (注册目录: "
                      << control::runtimeDirPath(inv.registryDir()) << ")\n";
        }
        return static_cast<int>(CliExitCode::NoTarget);
    }
    if (inv.json()) {
        utilxx_base::Json out = utilxx_base::Json::array();
        for (const auto& [path, identity] : entries) {
            (void)path;
            utilxx_base::Json item   = utilxx_base::Json::object();
            item["runtimeId"]        = identity.runtimeId;
            item["mode"]             = identity.mode;
            item["pid"]              = identity.pid;
            item["workDir"]          = identity.workDir;
            item["httpPort"]         = static_cast<int>(identity.httpPort);
            item["isCurrentWorkDir"] = (!cwd.empty() && identity.workDir == cwd);
            out.push_back(std::move(item));
        }
        if (!inv.flags.contains("--lan")) {
            std::cout << out.dump() << "\n";
            return static_cast<int>(CliExitCode::Ok);
        }
        // 两个部分一起输出: 一份 JSON 文档比两段拼接好处理
        utilxx_base::Json combined = utilxx_base::Json::object();
        combined["runtimes"]       = std::move(out);
        std::string error;
        auto        data = queryLanDevices(inv.registryDir(), error);
        if (data.has_value()) {
            combined["lan"] = std::move(*data);
        } else {
            combined["lanError"] = error;
        }
        std::cout << combined.dump() << "\n";
        return static_cast<int>(CliExitCode::Ok);
    }
    std::cout
        << fmt::format("   {:<12} {:<7} {:<7} {:<40} {}\n", "ID", "MODE", "PID", "WORKDIR", "状态");
    for (const auto& [path, identity] : entries) {
        (void)path;
        const bool sameDir  = !cwd.empty() && !identity.workDir.empty() && identity.workDir == cwd;
        const int64_t last  = identity.uiActiveMs > 0 ? identity.uiActiveMs : identity.startedAtMs;
        const int64_t ageMs = control::nowUnixMs() - last;
        std::cout << fmt::format(
            "{} {:<12} {:<7} {:<7} {:<40} {}{}\n",
            sameDir ? '*' : ' ',
            identity.runtimeId,
            identity.mode.empty() ? std::string{"?"} : identity.mode,
            identity.pid,
            identity.workDir.empty() ? std::string{"?"} : identity.workDir,
            identity.httpPort == 0 ? std::string{"(未监听) "} : std::string{},
            formatAge(ageMs)
        );
    }
    if (!inv.quiet()) {
        std::cerr << "[cli] 注册目录: " << control::runtimeDirPath(inv.registryDir()) << "\n";
    }
    // `--lan`: 再列一遍局域网里看到的设备 (需要本机有一个 runtime 帮我们查)
    if (inv.flags.contains("--lan")) {
        std::string error;
        auto        data = queryLanDevices(inv.registryDir(), error);
        if (!data.has_value()) {
            std::cerr << "[cli] " << error << "\n";
            return static_cast<int>(CliExitCode::NoTarget);
        }
        const auto devices = data->value("devices", utilxx_base::Json::array());
        if (devices.empty()) {
            if (!inv.quiet()) {
                std::cerr << "[cli] 局域网里还没看到设备"
                          << (data->value("advertising", false) ? ""
                                                                : " (本机未广播: 绑定了回环地址)")
                          << "\n";
            }
            return static_cast<int>(CliExitCode::Ok);
        }
        std::cout << fmt::format("\n   {:<12} {:<10} {:<24} {}\n", "CID", "APP", "ADDRESS", "NAME");
        for (const auto& device : devices) {
            std::cout << fmt::format(
                "   {:<12} {:<10} {}:{:<18} {}\n",
                device.value("cid", std::string{}),
                deviceApp(device),
                device.value("address", std::string{}),
                device.value("port", 0),
                device.value("name", std::string{})
            );
        }
    }
    return static_cast<int>(CliExitCode::Ok);
}

int commandDoctor(const Invocation& inv) {
    const auto dir = control::runtimeDirPath(inv.registryDir());
    std::cout << "agentxx 版本      : " << kVersion << "\n";
    std::cout << "控制面协议版本    : " << control::kControlProtocolVersion << "\n";
    std::cout << "注册目录          : " << dir << "\n";
    std::error_code ec;
    const bool      dirExists = fs::is_directory(dir, ec);
    std::cout << "注册目录可用      : " << (dirExists ? "是" : "否 (还没启动过带控制面的进程)")
              << "\n";
    std::cout << "工作目录          : " << currentWorkDir() << "\n";

    const auto entries = enumerateRuntimeFiles(inv.registryDir());
    std::cout << "运行中的 runtime  : " << entries.size() << "\n";
    for (const auto& [path, identity] : entries) {
        (void)path;
        std::string                           error;
        std::vector<control::RuntimeIdentity> candidates;
        auto                                  resolved
            = resolveCliTarget(inv.registryDir(), identity.runtimeId, {}, error, candidates);
        std::string reach = "不可达";
        if (resolved.has_value()) {
            auto ping = callCliGet(*resolved, control::kRouteCliPing, 5);
            reach = ping.ok() ? std::string{"可连"} : fmt::format("连接失败 ({})", ping.status);
        }
        std::cout << fmt::format(
            "  {} {} mode={} pid={} 端口={} 启动={} {} workDir={}\n",
            identity.runtimeId,
            identity.displayName,
            identity.mode,
            identity.pid,
            identity.httpPort,
            formatAge(control::nowUnixMs() - identity.startedAtMs),
            reach,
            identity.workDir
        );
    }
    if (entries.empty()) {
        std::cout << "  提示: 先启动 `agentxx tui` 或 `agentxx server`\n";
    }
    return static_cast<int>(CliExitCode::Ok);
}

int commandVersion(const Invocation& inv) {
    (void)inv;
    std::cout << "agentxx " << kVersion << " (控制面协议 " << control::kControlProtocolVersion
              << ")\n";
    return static_cast<int>(CliExitCode::Ok);
}

// ---------------------------------------------------------------------------
// 控制命令
// ---------------------------------------------------------------------------

int runSimple(const Invocation& inv, std::string_view cmd, utilxx_base::Json args = {}) {
    CliTarget   target;
    std::string error;
    if (!prepareTarget(inv, target, error)) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }
    auto reply
        = callCliCommand(target, cmd, std::move(args), inv.option("session"), inv.timeoutSeconds());
    if (inv.json()) {
        std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                  << "\n";
        return exitCodeForReply(reply);
    }
    if (!reply.ok()) {
        printFailure(reply, false);
        return exitCodeForReply(reply);
    }
    auto data = reply.body.is_object() ? reply.body.value("data", utilxx_base::Json::object())
                                       : utilxx_base::Json::object();
    std::cout << data.dump() << "\n";
    return static_cast<int>(CliExitCode::Ok);
}

/// `/cli/ping` 的字段可能在根上 (agentxx / lumenxx), 也可能在 `data` 里 (musicxx)
/// - 两处都找, 取到就用: 这是三家唯一的差别, 不为某一家写分支
utilxx_base::Json pingValue(const utilxx_base::Json& body, std::string_view key) {
    if (!body.is_object()) {
        return {};
    }
    if (auto it = body.find(std::string{key}); it != body.end()) {
        return *it;
    }
    if (auto it = body.find("data"); it != body.end() && it->is_object()) {
        if (auto nested = it->find(std::string{key}); nested != it->end()) {
            return *nested;
        }
    }
    return {};
}

/// ping 字段显示成文本: 布尔写“是/否”, 数字原样, 缺失给空串
std::string pingText(const utilxx_base::Json& body, std::string_view key) {
    const auto value = pingValue(body, key);
    if (value.is_string()) {
        return value.get<std::string>();
    }
    if (value.is_boolean()) {
        return value.get<bool>() ? "是" : "否";
    }
    if (value.is_number()) {
        return value.dump();
    }
    return {};
}

/// 对端声明的控制面协议版本与本进程是否不一致
/// - 对端没有声明 (别的应用或旧版本) 时返回 false, 不按它判断
/// - 返回 true 时 `peerVersion` 是对端的版本号
bool protocolMismatch(const utilxx_base::Json& reported, int& peerVersion) {
    if (!reported.is_number_integer() && !reported.is_number_unsigned()) {
        return false;
    }
    peerVersion = static_cast<int>(reported.get<int64_t>());
    return peerVersion != control::kControlProtocolVersion;
}

/// 告诉用户两边的控制面协议版本对不上, 并返回退出码 5
int reportProtocolMismatch(int peerVersion) {
    std::cerr << fmt::format(
        "[cli] 对端的控制面协议版本是 {}, 本进程是 {}: 版本不匹配, 需要两边的程序版本能说同一种协议\n",
        peerVersion,
        control::kControlProtocolVersion
    );
    return static_cast<int>(CliExitCode::Protocol);
}

int commandPing(const Invocation& inv) {
    CliTarget   target;
    std::string error;
    if (!prepareTarget(inv, target, error)) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }
    // `/cli/ping` 是三家共用的存活接口: 对端没有就是没有, 不再去试别的路径
    auto reply = callCliGet(target, control::kRouteCliPing, inv.timeoutSeconds());
    if (inv.json()) {
        std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                  << "\n";
        if (reply.status == 404) {
            return static_cast<int>(CliExitCode::Unsupported);
        }
        if (!reply.ok()) {
            return exitCodeForReply(reply);
        }
        int peerVersion = 0;
        if (protocolMismatch(pingValue(reply.body, "controlProtocol"), peerVersion)) {
            return reportProtocolMismatch(peerVersion);
        }
        return 0;
    }
    if (!reply.ok()) {
        printFailure(reply, false);
        if (reply.status == 404) {
            std::cerr << "[cli] 对端没有 /cli/ping; 它可能是不带这个接口的旧版本\n";
            return static_cast<int>(CliExitCode::Unsupported);
        }
        return exitCodeForReply(reply);
    }

    const auto show = [](std::string text) {
        return text.empty() ? std::string{"-"} : text;
    };
    const auto protocol = pingText(reply.body, "controlProtocol");
    std::cout << fmt::format(
        "{} {} pid={} 端口={} 协议={} 就绪={}\n",
        show(pingText(reply.body, "app")),
        show(pingText(reply.body, "appVersion")),
        show(pingText(reply.body, "pid")),
        show(pingText(reply.body, "port")),
        show(protocol.empty() ? pingText(reply.body, "protocol") : protocol),
        show(pingText(reply.body, "ready"))
    );
    // 只有对端明确给出了 agentxx 的控制面协议版本时才判断: 别的应用的 `protocol`
    // 字段含义不同, 不拿它和本进程的协议版本比较
    int peerVersion = 0;
    if (protocolMismatch(pingValue(reply.body, "controlProtocol"), peerVersion)) {
        return reportProtocolMismatch(peerVersion);
    }
    return 0;
}

/// `/info` 的 `protocol` 是对外协议版本: 对端是 agentxx 时它就是控制面协议版本;
/// 别的应用的数字含义不同, 不拿它和本进程比较
int infoProtocolExit(const utilxx_base::Json& data) {
    if (data.value("app", std::string{}) != std::string{control::kAppName}) {
        return static_cast<int>(CliExitCode::Ok);
    }
    int peerVersion = 0;
    if (protocolMismatch(data.value("protocol", utilxx_base::Json{}), peerVersion)) {
        return reportProtocolMismatch(peerVersion);
    }
    return static_cast<int>(CliExitCode::Ok);
}

int commandInfo(const Invocation& inv) {
    CliTarget   target;
    std::string error;
    // `/info` 是公开端点: 远程目标不要求凭据
    if (!prepareTarget(inv, target, error, false)) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }
    auto reply = peerInfo(target, inv.timeoutSeconds());
    if (inv.json()) {
        std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                  << "\n";
        if (!reply.ok()) {
            return exitCodeForReply(reply);
        }
        return infoProtocolExit(reply.body.value("data", utilxx_base::Json::object()));
    }
    if (!reply.ok()) {
        printFailure(reply, false);
        if (reply.status == 404) {
            std::cerr << "[cli] 对端没有 /info; 它可能是不带这个接口的旧版本\n";
        }
        return exitCodeForReply(reply);
    }
    const auto data    = reply.body.value("data", utilxx_base::Json::object());
    const auto process = data.value("process", utilxx_base::Json::object());
    const auto device  = data.value("device", utilxx_base::Json::object());
    const auto runtime = data.value("runtime", utilxx_base::Json::object());
    const auto commit  = data.value("commit", std::string{});
    std::cout << fmt::format(
        "{} {}{}\n",
        data.value("app", std::string{"?"}),
        data.value("version", std::string{}),
        commit.empty() ? std::string{} : fmt::format(" (commit {})", commit)
    );
    std::cout << fmt::format(
        "exe    : {} (pid {})\n",
        process.value("path", std::string{}),
        process.value("pid", 0)
    );
    std::cout << fmt::format(
        "device : {} ({}) id={}\n",
        device.value("displayName", std::string{}),
        device.value("platform", std::string{}),
        device.value("id", std::string{})
    );
    std::cout << fmt::format(
        "runtime: {} ({})\n",
        runtime.value("id", std::string{}),
        runtime.value("mode", std::string{})
    );
    std::cout << fmt::format("port   : {}\n", data.value("port", 0));
    if (auto repo = data.value("repo", std::string{}); !repo.empty()) {
        std::cout << fmt::format("repo   : {}\n", repo);
    }
    if (auto docs = data.value("docs", std::string{}); !docs.empty()) {
        std::cout << fmt::format("docs   : {}\n", docs);
    }
    const auto endpoints = data.value("endpoints", utilxx_base::Json::array());
    if (endpoints.is_array() && !endpoints.empty()) {
        std::string joined;
        for (const auto& item : endpoints) {
            if (!item.is_string()) {
                continue;
            }
            if (!joined.empty()) {
                joined += " ";
            }
            joined += item.get<std::string>();
        }
        std::cout << fmt::format("routes : {}\n", joined);
    }
    return infoProtocolExit(data);
}

int commandHelp(const Invocation& inv) {
    // 不带 --target 时是本机用法; 带上它才去问对端的 `/help`
    if (inv.target().empty()) {
        printUsage(std::cout);
        return static_cast<int>(CliExitCode::Ok);
    }
    CliTarget   target;
    std::string error;
    if (!prepareTarget(inv, target, error, false)) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }
    const std::string topic = inv.positionals.empty() ? std::string{} : inv.positionals.front();
    auto              reply = peerHelp(target, topic, inv.timeoutSeconds());
    if (inv.json()) {
        std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                  << "\n";
        return reply.ok() ? 0 : exitCodeForReply(reply);
    }
    if (!reply.ok()) {
        printFailure(reply, false);
        return exitCodeForReply(reply);
    }
    std::cout << reply.body.value("data", utilxx_base::Json::object()).value("text", std::string{});
    return 0;
}

int commandCommands(const Invocation& inv) {
    CliTarget   target;
    std::string error;
    if (!prepareTarget(inv, target, error)) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }
    auto reply = callCliGet(target, control::kRouteCliList, inv.timeoutSeconds());
    // 自描述里的 `controlProtocol` 是 agentxx 的控制面协议版本
    const auto protocolExit = [&reply]() {
        int peerVersion = 0;
        if (protocolMismatch(pingValue(reply.body, "controlProtocol"), peerVersion)) {
            return reportProtocolMismatch(peerVersion);
        }
        return static_cast<int>(CliExitCode::Ok);
    };
    if (inv.json()) {
        std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                  << "\n";
        if (!reply.ok()) {
            return exitCodeForReply(reply);
        }
        return protocolExit();
    }
    if (!reply.ok()) {
        printFailure(reply, false);
        return exitCodeForReply(reply);
    }
    for (const auto& item : reply.body.value("commands", utilxx_base::Json::array())) {
        std::cout << fmt::format(
            "{:<26} {:<14} {}\n",
            item.value("name", std::string{}),
            item.value("safety", std::string{}),
            item.value("summary", std::string{})
        );
    }
    return protocolExit();
}

int commandSend(const Invocation& inv) {
    if (inv.positionals.empty()) {
        std::cerr << "[cli] send 需要一段文本\n";
        return static_cast<int>(CliExitCode::Usage);
    }
    std::string text;
    for (const auto& part : inv.positionals) {
        if (!text.empty()) {
            text += " ";
        }
        text += part;
    }
    CliTarget   target;
    std::string error;
    if (!prepareTarget(inv, target, error)) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }
    utilxx_base::Json args = utilxx_base::Json::object();
    args["text"]           = text;
    if (auto model = inv.option("model"); !model.empty()) {
        args["model"] = model;
    }
    if (inv.flags.contains("--no-wait")) {
        args["wait"] = false;
    }
    // `send` 默认等本轮结束; 这一侧不设超时, 由服务端行为决定
    const int timeout = inv.flags.contains("--no-wait") ? inv.timeoutSeconds() : 0;
    auto      reply
        = callCliCommand(target, "input.send", std::move(args), inv.option("session"), timeout);
    if (inv.json()) {
        std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                  << "\n";
        return exitCodeForReply(reply);
    }
    if (!reply.ok()) {
        printFailure(reply, false);
        return exitCodeForReply(reply);
    }
    const auto data = reply.body.value("data", utilxx_base::Json::object());
    if (data.value("ack", std::string{}) == "queued" && !inv.quiet()) {
        std::cerr << "[cli] 已排队, 等前面的轮次结束\n";
    }
    if (inv.flags.contains("--no-wait")) {
        // 不等本轮: 没有回答可打印, 只报告受理结果 (会话与队列条目 id)
        if (!inv.quiet()) {
            std::cout << fmt::format(
                "已提交 session={} item={}\n",
                data.value("session", std::string{"-"}),
                data.value("itemId", std::string{"-"})
            );
        }
        return 0;
    }
    const auto message = data.value("message", std::string{});
    if (!message.empty()) {
        std::cout << message << "\n";
    } else if (!inv.quiet()) {
        std::cout << "(本轮没有文本回复)\n";
    }
    return 0;
}

int commandSessions(const Invocation& inv) {
    const auto action = inv.positionals.empty() ? std::string{"list"} : inv.positionals[0];
    if (action == "list") {
        utilxx_base::Json args = utilxx_base::Json::object();
        args["limit"]          = inv.optionInt("limit", 50);
        CliTarget   target;
        std::string error;
        if (!prepareTarget(inv, target, error)) {
            std::cerr << "[cli] " << error << "\n";
            return static_cast<int>(CliExitCode::NoTarget);
        }
        auto reply
            = callCliCommand(target, "session.list", std::move(args), {}, inv.timeoutSeconds());
        if (inv.json()) {
            std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                      << "\n";
            return exitCodeForReply(reply);
        }
        if (!reply.ok()) {
            printFailure(reply, false);
            return exitCodeForReply(reply);
        }
        const auto data     = reply.body.value("data", utilxx_base::Json::object());
        const auto sessions = data.value("sessions", utilxx_base::Json::array());
        for (const auto& item : sessions) {
            std::cout << fmt::format(
                "{} {:<32} {}\n",
                item.value("current", false) ? '*' : ' ',
                item.value("id", std::string{}),
                item.value("title", std::string{})
            );
        }
        return 0;
    }
    if (action == "new") {
        utilxx_base::Json args = utilxx_base::Json::object();
        if (inv.positionals.size() > 1) {
            args["title"] = inv.positionals[1];
        }
        return runSimple(inv, "session.new", std::move(args));
    }
    if (action == "select") {
        if (inv.positionals.size() < 2) {
            std::cerr << "[cli] sessions select 需要会话 id\n";
            return static_cast<int>(CliExitCode::Usage);
        }
        utilxx_base::Json args = utilxx_base::Json::object();
        args["id"]             = inv.positionals[1];
        return runSimple(inv, "session.select", std::move(args));
    }
    if (action == "rename") {
        if (inv.positionals.size() < 2) {
            std::cerr << "[cli] sessions rename 需要标题\n";
            return static_cast<int>(CliExitCode::Usage);
        }
        utilxx_base::Json args = utilxx_base::Json::object();
        args["title"]          = inv.positionals[1];
        // 要重命名的会话经请求体的 sessionId 指定 (`--session`), 不再放进命令参数
        return runSimple(inv, "session.rename", std::move(args));
    }
    if (action == "compact") {
        return runSimple(inv, "session.compact", utilxx_base::Json::object());
    }
    std::cerr << "[cli] 不认识的 sessions 子命令: " << action << "\n";
    return static_cast<int>(CliExitCode::Usage);
}

int commandModels(const Invocation& inv) {
    const auto action = inv.positionals.empty() ? std::string{"list"} : inv.positionals[0];
    if (action == "use") {
        if (inv.positionals.size() < 2) {
            std::cerr << "[cli] models use 需要模型名\n";
            return static_cast<int>(CliExitCode::Usage);
        }
        utilxx_base::Json args = utilxx_base::Json::object();
        args["name"]           = inv.positionals[1];
        return runSimple(inv, "model.select", std::move(args));
    }
    CliTarget   target;
    std::string error;
    if (!prepareTarget(inv, target, error)) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }
    auto reply = callCliCommand(
        target,
        "model.list",
        utilxx_base::Json::object(),
        inv.option("session"),
        inv.timeoutSeconds()
    );
    if (inv.json()) {
        std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                  << "\n";
        return exitCodeForReply(reply);
    }
    if (!reply.ok()) {
        printFailure(reply, false);
        return exitCodeForReply(reply);
    }
    const auto data = reply.body.value("data", utilxx_base::Json::object());
    for (const auto& item : data.value("models", utilxx_base::Json::array())) {
        std::cout << fmt::format(
            "{} {}\n",
            item.value("current", false) ? '*' : ' ',
            item.value("name", std::string{})
        );
    }
    return 0;
}

int commandStatus(const Invocation& inv) {
    CliTarget   target;
    std::string error;
    if (!prepareTarget(inv, target, error)) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }
    auto current = callCliCommand(
        target,
        "session.current",
        utilxx_base::Json::object(),
        inv.option("session"),
        inv.timeoutSeconds()
    );
    auto stats = callCliCommand(
        target,
        "session.stats",
        utilxx_base::Json::object(),
        inv.option("session"),
        inv.timeoutSeconds()
    );
    if (inv.json()) {
        utilxx_base::Json out = utilxx_base::Json::object();
        out["current"]        = current.body;
        out["stats"]          = stats.body;
        std::cout << out.dump() << "\n";
        return exitCodeForReply(current);
    }
    if (!current.ok()) {
        printFailure(current, false);
        return exitCodeForReply(current);
    }
    const auto currentData = current.body.value("data", utilxx_base::Json::object());
    std::cout << fmt::format("会话      : {}\n", currentData.value("id", std::string{}));
    if (stats.ok()) {
        const auto data = stats.body.value("data", utilxx_base::Json::object());
        std::cout << fmt::format("标题      : {}\n", data.value("title", std::string{}));
        std::cout << fmt::format(
            "上下文    : {}/{} token\n",
            data.value("contextTokens", int64_t{0}),
            data.value("maxContextTokens", int64_t{0})
        );
        std::cout << fmt::format("累计用量  : {} token\n", data.value("totalTokens", int64_t{0}));
        const auto works = data.value("asyncWorks", utilxx_base::Json::array());
        std::cout << fmt::format("后台任务  : {}\n", works.size());
        for (const auto& work : works) {
            std::cout << fmt::format(
                "  {} {} {} {}\n",
                work.value("id", std::string{}),
                work.value("kind", std::string{}),
                work.value("state", std::string{}),
                work.value("name", std::string{})
            );
        }
    }
    return 0;
}

int commandContext(const Invocation& inv) {
    utilxx_base::Json args = utilxx_base::Json::object();
    if (inv.has("limit")) {
        args["limit"] = inv.optionInt("limit", 0);
    }
    CliTarget   target;
    std::string error;
    if (!prepareTarget(inv, target, error)) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }
    auto reply = callCliCommand(
        target,
        "session.context",
        std::move(args),
        inv.option("session"),
        inv.timeoutSeconds()
    );
    if (inv.json()) {
        std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                  << "\n";
        return exitCodeForReply(reply);
    }
    if (!reply.ok()) {
        printFailure(reply, false);
        return exitCodeForReply(reply);
    }
    const auto data = reply.body.value("data", utilxx_base::Json::object());
    for (const auto& message : data.value("messages", utilxx_base::Json::array())) {
        std::cout << fmt::format(
            "[{}] {}\n",
            message.value("role", std::string{}),
            message.value("content", std::string{})
        );
    }
    return 0;
}

int commandWatch(const Invocation& inv) {
    CliTarget   target;
    std::string error;
    if (!prepareTarget(inv, target, error)) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }
    const int64_t maxSeconds = inv.has("for") ? std::max<int64_t>(1, inv.optionInt("for", 0)) : 0;
    streamEvents(
        target,
        inv.option("session"),
        inv.option("types"),
        maxSeconds,
        [&](std::string_view event, std::string_view data) -> bool {
            if (event == "heartbeat") {
                return true;
            }
            std::cout << fmt::format("{:<16} {}\n", event, data) << std::flush;
            return true;
        }
    );
    return 0;
}

int commandDevices(const Invocation& inv) {
    const auto action = inv.positionals.empty() ? std::string{"list"} : inv.positionals[0];
    if (action == "add" || action == "remove") {
        if (inv.positionals.size() < 2) {
            std::cerr << "[cli] devices " << action << " 需要 ip:port\n";
            return static_cast<int>(CliExitCode::Usage);
        }
        utilxx_base::Json args = utilxx_base::Json::object();
        args["address"]        = inv.positionals[1];
        return runSimple(
            inv,
            action == "add" ? "lan.peers.add" : "lan.peers.remove",
            std::move(args)
        );
    }
    utilxx_base::Json args = utilxx_base::Json::object();
    if (inv.flags.contains("--refresh")) {
        args["refresh"] = true;
    }
    CliTarget   target;
    std::string error;
    if (!prepareTarget(inv, target, error)) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }
    auto reply = callCliCommand(target, "lan.devices", std::move(args), {}, inv.timeoutSeconds());
    if (inv.json()) {
        std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                  << "\n";
        return exitCodeForReply(reply);
    }
    if (!reply.ok()) {
        printFailure(reply, false);
        return exitCodeForReply(reply);
    }
    const auto data = reply.body.value("data", utilxx_base::Json::object());
    std::cout << fmt::format(
        "广播={} 浏览={}\n",
        data.value("advertising", false) ? "开" : "关",
        data.value("browseAvailable", false) ? "可用" : "不可用"
    );
    for (const auto& device : data.value("devices", utilxx_base::Json::array())) {
        std::cout << fmt::format(
            "  {:<12} {:<10} {}:{} {}\n",
            device.value("cid", std::string{}),
            deviceApp(device),
            device.value("address", std::string{}),
            device.value("port", 0),
            device.value("name", std::string{})
        );
    }
    return 0;
}

int commandToken(const Invocation& inv) {
    const auto        action = inv.positionals.empty() ? std::string{"list"} : inv.positionals[0];
    utilxx_base::Json args   = utilxx_base::Json::object();
    std::string       cmd;
    if (action == "issue") {
        cmd = "lan.token.issue";
        if (inv.positionals.size() > 1) {
            args["name"] = inv.positionals[1];
        }
        if (auto scope = inv.option("scope"); !scope.empty()) {
            args["scope"] = scope;
        }
    } else if (action == "revoke") {
        cmd = "lan.token.revoke";
        if (inv.positionals.size() < 2) {
            std::cerr << "[cli] token revoke 需要令牌 id\n";
            return static_cast<int>(CliExitCode::Usage);
        }
        args["id"] = inv.positionals[1];
    } else if (action == "fetch") {
        cmd = "";
    } else {
        cmd = "lan.token.list";
    }
    if (action == "fetch") {
        // 向目标要一枚远程令牌 (`GET /auth/token`): 本机目标直接给; 远程目标
        // 要对方界面同意, 没有确认卡片时对方回 askUnavailable
        CliTarget   target;
        std::string error;
        if (!prepareTarget(inv, target, error)) {
            std::cerr << "[cli] " << error << "\n";
            return static_cast<int>(CliExitCode::NoTarget);
        }
        auto reply = callCliGet(target, control::kRouteAuthToken, inv.timeoutSeconds());
        if (inv.json()) {
            std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                      << "\n";
            return exitCodeForReply(reply);
        }
        if (!reply.ok()) {
            printFailure(reply, false);
            if (reply.errorCode() == "askUnavailable") {
                std::cerr << "[cli] 对方没有界面可以确认: 在对方机器的终端里运行 "
                             "`agentxx cli token issue --name 本机名`, 再用那枚令牌作 --password\n";
            }
            return exitCodeForReply(reply);
        }
        const auto data = reply.body.value("data", utilxx_base::Json::object());
        std::cout << fmt::format(
            "令牌    : {}\n用途    : {}\n",
            data.value("token", std::string{}),
            data.value("peer", std::string{})
        );
        std::cout << "用法    : agentxx cli --target <地址> ping --password <上面的令牌>\n";
        return static_cast<int>(CliExitCode::Ok);
    }
    return runSimple(inv, cmd, std::move(args));
}

int commandQueue(const Invocation& inv) {
    const auto        action = inv.positionals.empty() ? std::string{"list"} : inv.positionals[0];
    utilxx_base::Json args   = utilxx_base::Json::object();
    std::string       cmd;
    if (action == "clear") {
        cmd = "input.queue.clear";
    } else if (action == "run-next") {
        cmd = "input.queue.run_next";
    } else if (action == "remove") {
        cmd = "input.queue.remove";
        if (inv.positionals.size() < 2) {
            std::cerr << "[cli] queue remove 需要条目 id\n";
            return static_cast<int>(CliExitCode::Usage);
        }
        args["itemId"] = inv.positionals[1];
    } else {
        cmd = "input.queue.list";
    }
    return runSimple(inv, cmd, std::move(args));
}

int commandInterrupt(const Invocation& inv) {
    const auto action = inv.positionals.empty() ? std::string{"list"} : inv.positionals[0];
    if (action == "respond") {
        if (inv.positionals.size() < 2) {
            std::cerr << "[cli] interrupt respond 需要询问 id\n";
            return static_cast<int>(CliExitCode::Usage);
        }
        utilxx_base::Json args = utilxx_base::Json::object();
        try {
            args["id"] = std::stoll(inv.positionals[1]);
        } catch (...) {
            std::cerr << "[cli] 询问 id 不是数字\n";
            return static_cast<int>(CliExitCode::Usage);
        }
        if (auto raw = inv.option("args"); !raw.empty()) {
            args["result"] = control::parseJsonObject(raw);
        }
        return runSimple(inv, "interrupt.respond", std::move(args));
    }
    return runSimple(inv, "interrupt.list", utilxx_base::Json::object());
}

int commandUi(const Invocation& inv) {
    const auto action = inv.positionals.empty() ? std::string{} : inv.positionals[0];
    if (action != "switch-session" || inv.positionals.size() < 2) {
        std::cerr << "[cli] 用法: agentxx cli ui switch-session <id>\n";
        return static_cast<int>(CliExitCode::Usage);
    }
    utilxx_base::Json args = utilxx_base::Json::object();
    args["id"]             = inv.positionals[1];
    return runSimple(inv, "ui.switch_session", std::move(args));
}

int commandCall(const Invocation& inv) {
    if (inv.positionals.empty()) {
        std::cerr << "[cli] call 需要命令名\n";
        return static_cast<int>(CliExitCode::Usage);
    }
    utilxx_base::Json args = control::parseJsonObject(inv.option("args"));
    return runSimple(inv, inv.positionals[0], std::move(args));
}

/// `cli open "<url>"`: 系统打开链接时启动的接收进程
/// - 只解析、选目标、转发一次: 不加载配置、不建模型、不起监听
/// - 链接默认不等执行结果 (系统打开时没有窗口); `--wait` 时才等
int commandOpen(const Invocation& inv) {
    std::string uri = inv.positionals.empty() ? std::string{} : inv.positionals.front();
    if (uri.empty()) {
        uri = inv.option("uri");
    }
    if (uri.empty()) {
        std::cerr << "[cli] 用法: agentxx cli open \"agentxx://send/?text=hi\"\n";
        return static_cast<int>(CliExitCode::Usage);
    }

    std::string error;
    auto        link = control::deeplink::parse(uri, error);
    if (!link.has_value()) {
        std::cerr << "[cli] " << error << "\n";
        return static_cast<int>(CliExitCode::Usage);
    }

    // 命令行 --target 优先于链接里自带的 target
    const auto        targetOption = inv.target();
    const std::string wanted       = targetOption.empty() ? link->target : targetOption;
    std::vector<control::RuntimeIdentity> candidates;
    for (const auto& [path, identity] : enumerateRuntimeFiles(inv.registryDir())) {
        (void)path;
        candidates.push_back(identity);
    }
    auto choice
        = control::deeplink::chooseTarget(std::move(candidates), wanted, control::nowUnixMs());
    if (!choice.runtime.has_value()) {
        std::cerr << "[cli] " << choice.error << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }

    // 目标在本机: 凭据用注册文件里的本机令牌, 链接不需要带密码
    std::string                           resolveError;
    std::vector<control::RuntimeIdentity> ignored;
    auto                                  target = resolveCliTarget(
        inv.registryDir(),
        choice.runtime->runtimeId,
        inv.password(),
        resolveError,
        ignored
    );
    if (!target.has_value()) {
        std::cerr << "[cli] " << resolveError << "\n";
        return static_cast<int>(CliExitCode::NoTarget);
    }

    bool wait = link->wait;
    if (inv.has("--wait")) {
        wait = true;
    }
    if (inv.flags.contains("--no-wait")) {
        wait = false;
    }
    const int timeout = inv.timeoutExplicit() ? inv.timeoutSeconds() : (wait ? 0 : 10);

    auto reply = forwardDeepLink(*target, uri, wait, timeout);
    if (inv.json()) {
        std::cout << (reply.body.is_null() ? utilxx_base::Json::object() : reply.body).dump()
                  << "\n";
        return reply.ok() ? 0 : exitCodeForReply(reply);
    }
    if (!reply.ok()) {
        printFailure(reply, false);
        return exitCodeForReply(reply);
    }
    const auto data = reply.body.value("data", utilxx_base::Json::object());
    if (!wait) {
        std::cout << fmt::format("已交给 {}: {}", choice.runtime->runtimeId, link->cmd);
        if (data.is_object()) {
            if (auto session = data.value("session", std::string{}); !session.empty()) {
                std::cout << fmt::format(
                    " (会话 {}, 受理 {})",
                    session,
                    data.value("ack", std::string{})
                );
            }
        }
        std::cout << "\n";
        return static_cast<int>(CliExitCode::Ok);
    }
    if (auto message = data.value("message", std::string{}); !message.empty()) {
        std::cout << message << "\n";
    } else {
        std::cout << fmt::format("{} 已执行\n", link->cmd);
    }
    return static_cast<int>(CliExitCode::Ok);
}

/// `cli scheme status|install|uninstall`: 查看、修复、移除系统链接处理器
int commandScheme(const Invocation& inv) {
    const auto action = inv.positionals.empty() ? std::string{"status"} : inv.positionals[0];
    if (action == "status") {
        const auto status = control::schemeStatus();
        if (inv.json()) {
            utilxx_base::Json out    = utilxx_base::Json::object();
            out["supported"]         = status.supported;
            out["installed"]         = status.installed;
            out["registeredCommand"] = status.registeredCommand;
            out["expectedCommand"]   = status.expectedCommand;
            out["detail"]            = status.detail;
            std::cout << out.dump() << "\n";
            return static_cast<int>(CliExitCode::Ok);
        }
        std::cout << "平台支持      : " << (status.supported ? "是" : "否") << "\n";
        std::cout << "已注册        : " << (status.installed ? "是" : "否") << "\n";
        std::cout << "期望命令行    : " << status.expectedCommand << "\n";
        if (!status.registeredCommand.empty()) {
            std::cout << "当前注册      : " << status.registeredCommand << "\n";
        }
        std::cout << "说明          : " << status.detail << "\n";
        return static_cast<int>(CliExitCode::Ok);
    }
    if (action == "install") {
        std::string error;
        if (!control::installScheme(error)) {
            std::cerr << "[cli] 注册失败: " << error << "\n";
            return static_cast<int>(CliExitCode::Unsupported);
        }
        std::cout << "已注册 agentxx:// 链接处理器\n";
        return static_cast<int>(CliExitCode::Ok);
    }
    if (action == "uninstall") {
        std::string error;
        if (!control::uninstallScheme(error)) {
            std::cerr << "[cli] 取消注册失败: " << error << "\n";
            return static_cast<int>(CliExitCode::Unsupported);
        }
        std::cout << "已取消 agentxx:// 链接处理器注册\n";
        return static_cast<int>(CliExitCode::Ok);
    }
    std::cerr << "[cli] 用法: agentxx cli scheme status|install|uninstall\n";
    return static_cast<int>(CliExitCode::Usage);
}

} // namespace

int runControlCli(int argc, char** argv) {
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc > 1 ? argc - 1 : 0));
    for (int i = 1; i < argc; ++i) {
#if XX_IS_WIN_D
        // Windows 的 `char** argv` 用的是控制台代码页 (简体中文系统上是 GBK)。
        // 非 UTF-8 的正文直接当 JSON 发出去会让服务端回 `invalid_json`, 所以先转一次;
        // 已经是合法 UTF-8 的内容原样保留。
        args.push_back(utilxx_base::autoTryConvertToUtf8(argv[i]));
#else
        args.emplace_back(argv[i]);
#endif
    }

    Invocation  inv;
    std::string parseError;
    if (!parseInvocation(args, inv, parseError)) {
        std::cerr << "[cli] " << parseError << "\n";
        printUsage(std::cerr);
        return static_cast<int>(CliExitCode::Usage);
    }

    // `help` 带 `--target` 时是去问对端的 `/help`，不在这里拦
    if (inv.flags.contains("--help") || inv.flags.contains("-h")
        || (inv.command == "help" && inv.target().empty())) {
        printUsage(std::cout);
        return static_cast<int>(CliExitCode::Ok);
    }
    if (inv.command.empty()) {
        // 没有子命令
        printUsage(std::cerr);
        return static_cast<int>(CliExitCode::Usage);
    }

    if (inv.command == "list") {
        return commandList(inv);
    }
    if (inv.command == "doctor") {
        return commandDoctor(inv);
    }
    if (inv.command == "version") {
        return commandVersion(inv);
    }
    if (inv.command == "ping") {
        return commandPing(inv);
    }
    if (inv.command == "info") {
        return commandInfo(inv);
    }
    if (inv.command == "help") {
        return commandHelp(inv);
    }
    if (inv.command == "commands") {
        return commandCommands(inv);
    }
    if (inv.command == "status") {
        return commandStatus(inv);
    }
    if (inv.command == "send") {
        return commandSend(inv);
    }
    if (inv.command == "watch") {
        return commandWatch(inv);
    }
    if (inv.command == "cancel") {
        return runSimple(inv, "input.cancel", utilxx_base::Json::object());
    }
    if (inv.command == "sessions") {
        return commandSessions(inv);
    }
    if (inv.command == "context") {
        return commandContext(inv);
    }
    if (inv.command == "models") {
        return commandModels(inv);
    }
    if (inv.command == "tools") {
        return runSimple(inv, "tool.list");
    }
    if (inv.command == "queue") {
        return commandQueue(inv);
    }
    if (inv.command == "interrupt") {
        return commandInterrupt(inv);
    }
    if (inv.command == "ui") {
        return commandUi(inv);
    }
    if (inv.command == "devices") {
        return commandDevices(inv);
    }
    if (inv.command == "token") {
        return commandToken(inv);
    }
    if (inv.command == "call") {
        return commandCall(inv);
    }
    if (inv.command == "open") {
        return commandOpen(inv);
    }
    if (inv.command == "scheme") {
        return commandScheme(inv);
    }

    std::cerr << fmt::format("[cli] 不认识的子命令: `{}`\n", inv.command);
    printUsage(std::cerr);
    return static_cast<int>(CliExitCode::Usage);
}

} // namespace client
} // namespace agentxx
