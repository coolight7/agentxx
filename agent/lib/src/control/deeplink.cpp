#include "agentxx/control/deeplink.h"
#include "agentxx/control/json_util.h"
#include "fmt/format.h"
#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace agentxx {
namespace control {
namespace deeplink {

namespace {

std::string toLower(std::string_view text) {
    std::string out{text};
    for (auto& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

bool isSpace(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && isSpace(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && isSpace(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

/// 按分隔符切段并丢掉空段 (`send/` 与 `send` 等价)
std::vector<std::string_view> splitPath(std::string_view path, char sep) {
    std::vector<std::string_view> out;
    size_t                        pos = 0;
    while (pos <= path.size()) {
        auto next = path.find(sep, pos);
        auto item = path.substr(pos, next == std::string_view::npos ? next : next - pos);
        if (!item.empty()) {
            out.push_back(item);
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 1;
    }
    return out;
}

/// `1` / `true` / `yes` / `on` 都当"是"
bool truthy(std::string_view text) {
    const auto lower = toLower(trim(text));
    return lower == "1" || lower == "true" || lower == "yes" || lower == "on";
}

std::string describeActivity(const RuntimeIdentity& identity, int64_t nowMs) {
    if (!identity.hasUi) {
        return "无界面";
    }
    if (identity.uiActiveMs <= 0) {
        return "界面还没收到输入";
    }
    const int64_t ageMs = nowMs - identity.uiActiveMs;
    if (ageMs <= 0) {
        return "刚刚有输入";
    }
    if (ageMs < 60 * 1000) {
        return fmt::format("最近活跃 {} 秒前", ageMs / 1000);
    }
    if (ageMs < 60 * 60 * 1000) {
        return fmt::format("最近活跃 {} 分钟前", ageMs / (60 * 1000));
    }
    return fmt::format("最近活跃 {} 小时前", ageMs / (60LL * 60 * 1000));
}

} // namespace

std::string percentDecode(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            auto hexValue = [](char ch) -> int {
                if (ch >= '0' && ch <= '9') {
                    return ch - '0';
                }
                if (ch >= 'a' && ch <= 'f') {
                    return ch - 'a' + 10;
                }
                if (ch >= 'A' && ch <= 'F') {
                    return ch - 'A' + 10;
                }
                return -1;
            };
            const int hi = hexValue(text[i + 1]);
            const int lo = hexValue(text[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(text[i]);
    }
    return out;
}

std::string_view supportedHosts() {
    return "send / call / open / session / devices";
}

std::optional<Request> parse(std::string_view uri, std::string& error) {
    error.clear();
    const auto trimmed = trim(uri);
    if (trimmed.empty()) {
        error = "链接为空";
        return std::nullopt;
    }
    if (trimmed.size() > kMaxLinkBytes) {
        error = fmt::format("链接过长: {} 字节 (上限 {} 字节)", trimmed.size(), kMaxLinkBytes);
        return std::nullopt;
    }
    constexpr std::string_view kScheme = "agentxx://";
    if (trimmed.size() <= kScheme.size()
        || std::string_view{toLower(trimmed.substr(0, kScheme.size()))} != kScheme) {
        error = "链接必须以 agentxx:// 开头 (例如 agentxx://send/?text=hi)";
        return std::nullopt;
    }

    auto rest  = trimmed.substr(kScheme.size());
    auto query = std::string_view{};
    if (auto mark = rest.find('?'); mark != std::string_view::npos) {
        query = rest.substr(mark + 1);
        rest  = rest.substr(0, mark);
    }
    // `#fragment` 不用, 但也不能当成 host 的一部分
    if (auto mark = rest.find('#'); mark != std::string_view::npos) {
        rest = rest.substr(0, mark);
    }
    const auto segments = splitPath(rest, '/');

    Request     request;
    std::string_view host;
    if (!segments.empty() && toLower(segments[0]) == "target") {
        if (segments.size() < 3) {
            error = "带目标的链接要写成 agentxx://target/ax-…/send/?text=…";
            return std::nullopt;
        }
        request.target = std::string{segments[1]};
        host           = segments[2];
    } else if (!segments.empty()) {
        host = segments[0];
    } else {
        error = fmt::format("链接里没有命令 (支持: {})", supportedHosts());
        return std::nullopt;
    }

    // 查询参数: 后出现的同名键覆盖前面的, 与多数 URL 解析器的做法一致
    std::map<std::string, std::string, std::less<>> params;
    size_t                                         pos = 0;
    while (pos <= query.size()) {
        auto next = query.find('&', pos);
        auto item = query.substr(pos, next == std::string_view::npos ? next : next - pos);
        if (!item.empty()) {
            auto eq = item.find('=');
            if (eq == std::string_view::npos) {
                params[std::string{item}] = std::string{};
            } else {
                params[std::string{item.substr(0, eq)}] = percentDecode(item.substr(eq + 1));
            }
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 1;
    }
    auto param = [&params](std::string_view key) -> std::string {
        auto it = params.find(std::string{key});
        return it == params.end() ? std::string{} : it->second;
    };

    if (auto explicitTarget = param("target"); !explicitTarget.empty()) {
        request.target = explicitTarget;
    }
    request.sessionId = param("session");
    request.wait      = truthy(param("wait"));

    const auto command = toLower(host);
    if (command == "send") {
        const auto text = param("text");
        if (text.empty()) {
            error = "链接缺少 text (例如 agentxx://send/?text=你好)";
            return std::nullopt;
        }
        request.cmd        = "input.send";
        request.args       = utilxx_base::Json::object();
        request.args["text"] = text;
        if (auto model = param("model"); !model.empty()) {
            request.args["model"] = model;
        }
        return request;
    }
    if (command == "call") {
        const auto name = param("cmd");
        if (name.empty()) {
            error = "链接缺少 cmd (例如 agentxx://call/?cmd=app.ping)";
            return std::nullopt;
        }
        request.cmd  = name;
        request.args = utilxx_base::Json::object();
        if (auto raw = param("args"); !raw.empty()) {
            auto args = parseJsonSafe(raw);
            if (!args.is_object()) {
                error = "args 不是 JSON 对象 (例如 args={\"name\":\"x\"})";
                return std::nullopt;
            }
            request.args = std::move(args);
        }
        return request;
    }
    if (command == "open") {
        const auto path = param("path");
        if (path.empty()) {
            error = "链接缺少 path (例如 agentxx://open/?path=D:/a.png)";
            return std::nullopt;
        }
        request.cmd               = "input.send";
        request.args               = utilxx_base::Json::object();
        request.args["text"]       = std::string{};
        request.args["attachments"] = utilxx_base::Json::array();
        request.args["attachments"].push_back(utilxx_base::Json::object());
        request.args["attachments"].back()["path"] = path;
        return request;
    }
    if (command == "session") {
        const auto id = param("id");
        if (id.empty()) {
            error = "链接缺少 id (例如 agentxx://session/?id=abc)";
            return std::nullopt;
        }
        request.cmd      = "session.select";
        request.args     = utilxx_base::Json::object();
        request.args["id"] = id;
        return request;
    }
    if (command == "devices") {
        request.cmd            = "lan.devices";
        request.args            = utilxx_base::Json::object();
        request.args["refresh"] = true;
        return request;
    }
    error = fmt::format("不认识的链接命令: {} (支持: {})", std::string{host}, supportedHosts());
    return std::nullopt;
}

TargetChoice
    chooseTarget(std::vector<RuntimeIdentity> candidates, std::string_view wanted, int64_t nowMs) {
    TargetChoice out;
    if (!wanted.empty()) {
        for (const auto& identity : candidates) {
            if (identity.runtimeId == wanted || identity.displayName == wanted) {
                out.runtime = identity;
                return out;
            }
        }
        out.error = fmt::format(
            "找不到目标 {} (先在那个终端里启动 `agentxx tui`, 或去掉 target 让命令行自己选)",
            std::string{wanted}
        );
        return out;
    }

    const RuntimeIdentity* best = nullptr;
    for (const auto& identity : candidates) {
        if (!identity.hasUi || identity.uiActiveMs <= 0) {
            continue;
        }
        if (nowMs - identity.uiActiveMs > kActiveWindowMs) {
            continue;
        }
        // 同一时刻收到输入的取先启动的那个: 结果稳定, 不随遍历顺序变化
        if (best == nullptr || identity.uiActiveMs > best->uiActiveMs
            || (identity.uiActiveMs == best->uiActiveMs
                && identity.startedAtMs > best->startedAtMs)) {
            best = &identity;
        }
    }
    if (best != nullptr) {
        out.runtime = *best;
        return out;
    }
    if (candidates.size() == 1) {
        out.runtime = candidates.front();
        return out;
    }
    if (candidates.empty()) {
        out.error = "没有运行中的 agentxx (先启动 `agentxx tui` 或 `agentxx server`)";
        return out;
    }

    std::string list;
    for (const auto& identity : candidates) {
        list += fmt::format(
            "  {}  {:<6} {:<28} {}\n",
            identity.runtimeId,
            identity.mode.empty() ? std::string{"?"} : identity.mode,
            identity.workDir.empty() ? std::string{"?"} : identity.workDir,
            describeActivity(identity, nowMs)
        );
    }
    out.error = fmt::format(
        "无法确定目标进程 (本机有 {} 个 agentxx):\n{}"
        "在链接里带上 target=ax-…, 或用 `agentxx cli open --target ax-… \"…\"`。",
        candidates.size(),
        list
    );
    return out;
}

} // namespace deeplink
} // namespace control
} // namespace agentxx
