#include "agentxx/agent/config_fragments.h"
#include "agentxx/event/naming.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include "fmt/format.h"
#include <utility>

namespace agentxx {
namespace agent {

std::optional<PluginMountPolicy> pluginMountPolicyFromText(std::string_view text) {
    if (utilxx_base::isIgnoreCaseEqual(text, "none")) {
        return PluginMountPolicy::None;
    }
    if (utilxx_base::isIgnoreCaseEqual(text, "all")) {
        return PluginMountPolicy::All;
    }
    if (utilxx_base::isIgnoreCaseEqual(text, "listed")
        || utilxx_base::isIgnoreCaseEqual(text, "list")) {
        return PluginMountPolicy::Listed;
    }
    return std::nullopt;
}

bool applyPluginMountJson(
    AgentConfig&             cfg,
    const utilxx_base::Json& mount,
    bool                     strict,
    std::string*             error
) {
    auto fail = [&](std::string msg) {
        if (error) {
            *error = std::move(msg);
        }
        return false;
    };
    if (!mount.is_object()) {
        return fail("挂载声明必须是对象 {\"mode\":...,\"list\":[...],\"args\":{...}}");
    }
    const std::string mode = mount.value("mode", std::string{"none"});
    PluginMountPolicy policy = PluginMountPolicy::None;
    if (mode == "all") {
        policy = PluginMountPolicy::All;
    } else if (mode == "listed" || (!strict && mode == "list")) {
        policy = PluginMountPolicy::Listed;
    } else if (mode == "none") {
        policy = PluginMountPolicy::None;
    } else if (strict) {
        return fail(fmt::format("mode 取值非法: '{}' (只支持 none/all/listed)", mode));
    } else {
        // 宽松解析: 无法识别的模式按 none
        policy = PluginMountPolicy::None;
    }
    cfg.pluginMountPolicy = policy;
    cfg.pluginMountList.clear();
    if (policy == PluginMountPolicy::Listed) {
        if (mount.contains("list") && mount["list"].is_array()) {
            for (const auto& item : mount["list"]) {
                if (item.is_string() && !item.get<std::string>().empty()) {
                    cfg.pluginMountList.push_back(item.get<std::string>());
                }
            }
        }
        if (strict && cfg.pluginMountList.empty()) {
            return fail("mode=listed 时必须给非空 list");
        }
    }
    // 剔除名单: All / Listed 都生效
    cfg.overrides.pluginMountExclude.clear();
    if (mount.contains("exclude") && mount["exclude"].is_array()) {
        for (const auto& item : mount["exclude"]) {
            if (item.is_string() && !item.get<std::string>().empty()) {
                cfg.overrides.pluginMountExclude.push_back(item.get<std::string>());
            }
        }
    }
    if (mount.contains("args")) {
        if (!mount["args"].is_object()) {
            if (strict) {
                return fail("args 必须是对象 (键 = 插件名)");
            }
        } else {
            cfg.pluginMountArgs = mount["args"];
        }
    }
    return true;
}

std::string normalizeMcpNamespace(std::string_view raw, std::string* err) {
    auto fail = [&](std::string msg) {
        if (err) {
            *err = std::move(msg);
        }
        return std::string{};
    };
    if (raw.empty()) {
        return fail("mcp namespace is empty");
    }
    std::string full
        = raw.starts_with(events::naming::kBuiltinRoot)
              ? std::string{raw}
              : std::string{events::naming::kBuiltinRoot} + std::string{raw};
    if (full.size() == events::naming::kBuiltinRoot.size()) {
        return fail("mcp namespace needs a name after `agentxx.`");
    }
    // 保留段下的名字不许外部使用; 末尾只写 `agentxx.protect.` 也一并拒绝
    if (full.starts_with(events::naming::kProtectRoot)) {
        return fail(
            fmt::format("mcp namespace `{}` is inside the reserved `agentxx.protect.*` segment", full)
        );
    }
    return full;
}

bool parseMcpServerEntry(std::string_view raw, std::string& ns, McpServerConfig& server) {
    ns.clear();
    server = McpServerConfig{};
    if (raw.empty()) {
        return false;
    }
    std::string url{raw};
    if (const auto eq = raw.find('='); eq != std::string_view::npos && eq > 0) {
        ns  = std::string{raw.substr(0, eq)};
        url = std::string{raw.substr(eq + 1)};
    } else {
        // 从 url 尾巴推一个可用命名空间 (工具名前缀要能过名字校验)
        std::string tail{raw};
        if (const auto schemeEnd = tail.find("//"); schemeEnd != std::string::npos) {
            tail = tail.substr(schemeEnd + 2);
        }
        while (!tail.empty() && tail.back() == '/') {
            tail.pop_back();
        }
        for (const char ch : tail) {
            const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                            || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
            ns.push_back(ok ? ch : '_');
        }
    }
    if (ns.empty() || url.empty()) {
        return false;
    }
    std::string nsErr;
    ns = normalizeMcpNamespace(ns, &nsErr);
    if (ns.empty()) {
        XX_LOGW("[Config] mcp entry `{}` ignored: {}", std::string{raw}, nsErr);
        return false;
    }
    server.url = std::move(url);
    return true;
}

} // namespace agent
} // namespace agentxx
