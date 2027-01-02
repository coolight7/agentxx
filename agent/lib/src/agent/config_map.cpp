#include "agentxx/agent/config_map.h"

#include "agentxx/agent/config_fragments.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <chrono>
#include <climits>

namespace agentxx {
namespace agent {

namespace {

/// 取对象里的一个子值; 不是对象、键不存在或值为 null 都返回 nullptr
const utilxx_base::Json* childOf(const utilxx_base::Json& node, std::string_view key) {
    if (!node.is_object()) {
        return nullptr;
    }
    const auto it = node.find(key);
    if (it == node.end()) {
        return nullptr;
    }
    const auto& value = *it;
    if (value.is_null()) {
        return nullptr;
    }
    return &value;
}

/// 按点分路径下钻 (每段都必须是对象)
const utilxx_base::Json* pathOf(const utilxx_base::Json& doc, std::string_view path) {
    if (path.empty()) {
        return nullptr;
    }
    const utilxx_base::Json* cur = &doc;
    size_t                   pos = 0;
    while (true) {
        const size_t     dot = path.find('.', pos);
        const auto       seg = path.substr(
            pos,
            dot == std::string_view::npos ? std::string_view::npos : dot - pos
        );
        cur = childOf(*cur, seg);
        if (cur == nullptr) {
            return nullptr;
        }
        if (dot == std::string_view::npos) {
            return cur;
        }
        pos = dot + 1;
    }
}

/// 标量转文本 (对象 / 数组给空串)
std::string scalarTextOf(const utilxx_base::Json& v) {
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_bool()) {
        return v.get<bool>() ? "true" : "false";
    }
    if (v.is_number()) {
        return v.dump();
    }
    return {};
}

/// 警告里的键名: what 为空时用键的 yaml 名
std::string_view labelOf(std::string_view what, const ConfigKeyName& key) {
    return what.empty() ? key.yaml : what;
}

int clampToInt(int64_t value) {
    return static_cast<int>(std::clamp<int64_t>(value, INT_MIN, INT_MAX));
}

} // namespace

const utilxx_base::Json*
    findConfigValue(const utilxx_base::Json& doc, const ConfigKeyName& key, ConfigKeyStyle style) {
    if (style == ConfigKeyStyle::Yaml) {
        return pathOf(doc, key.yaml);
    }
    if (!key.json.empty()) {
        if (const auto* found = pathOf(doc, key.json); found != nullptr) {
            return found;
        }
    }
    // 驼峰名没写时接受 yaml 名 (旧调用方写 image_input 这类下划线名也能读到)
    if (!key.yaml.empty() && key.yaml != key.json) {
        return pathOf(doc, key.yaml);
    }
    return nullptr;
}

std::optional<std::string>
    configString(const utilxx_base::Json& doc, const ConfigKeyName& key, ConfigKeyStyle style) {
    const auto* value = findConfigValue(doc, key, style);
    if (value == nullptr || !value->is_primitive()) {
        return std::nullopt;
    }
    return scalarTextOf(*value);
}

std::optional<bool> configBool(
    const utilxx_base::Json& doc,
    const ConfigKeyName&     key,
    ConfigKeyStyle           style,
    ConfigBoolRule           rule,
    std::string_view         what
) {
    const auto* value = findConfigValue(doc, key, style);
    if (value == nullptr) {
        return std::nullopt;
    }
    if (value->is_bool()) {
        return value->get<bool>();
    }
    if (value->is_string()) {
        const auto low = utilxx_base::toLower(value->get<std::string>());
        if (low == "true") {
            return true;
        }
        if (low == "false") {
            return false;
        }
        if (rule == ConfigBoolRule::Lenient) {
            if (low == "1" || low == "yes" || low == "on") {
                return true;
            }
            if (low == "0" || low == "no" || low == "off" || low.empty()) {
                return false;
            }
        }
    } else if (rule == ConfigBoolRule::Lenient && value->is_number()) {
        const auto text = value->dump();
        if (text == "1") {
            return true;
        }
        if (text == "0") {
            return false;
        }
    }
    if (!what.empty()) {
        XX_LOGW(
            "[Config] Warning: unknown {} '{}', ignored",
            what,
            scalarTextOf(*value)
        );
    }
    return std::nullopt;
}

std::optional<int64_t> configInt(
    const utilxx_base::Json& doc,
    const ConfigKeyName&     key,
    ConfigKeyStyle           style,
    std::string_view         what,
    int64_t                  minValue
) {
    const auto* value = findConfigValue(doc, key, style);
    if (value == nullptr) {
        return std::nullopt;
    }
    int64_t parsed = 0;
    bool    ok     = false;
    if (value->is_number_integer() || value->is_number_unsigned()) {
        parsed = value->get<long long>();
        ok     = true;
    } else if (value->is_string()) {
        const auto text = value->get<std::string>();
        auto       result = utilxx_base::parseNumberFromString(text, parsed);
        if (result.ec == std::errc{} && result.ptr == text.data() + text.size()) {
            ok = true;
        }
    }
    if (!ok) {
        XX_LOGW(
            "[Config] Warning: invalid {} '{}', ignored",
            labelOf(what, key),
            scalarTextOf(*value)
        );
        return std::nullopt;
    }
    if (parsed < minValue) {
        XX_LOGW(
            "[Config] Warning: invalid {} '{}' (needs >= {}), ignored",
            labelOf(what, key),
            scalarTextOf(*value),
            minValue
        );
        return std::nullopt;
    }
    return parsed;
}

std::vector<std::string>
    configStringList(const utilxx_base::Json& doc, const ConfigKeyName& key, ConfigKeyStyle style) {
    std::vector<std::string> out;
    const auto*              value = findConfigValue(doc, key, style);
    if (value == nullptr || !value->is_array()) {
        return out;
    }
    for (const auto& item : *value) {
        if (item.is_string()) {
            out.push_back(item.get<std::string>());
        } else if (item.is_primitive() && !item.is_null()) {
            out.push_back(scalarTextOf(item));
        }
    }
    return out;
}

std::map<std::string, std::string>
    configStringMap(const utilxx_base::Json& doc, const ConfigKeyName& key, ConfigKeyStyle style) {
    std::map<std::string, std::string> out;
    const auto*                        value = findConfigValue(doc, key, style);
    if (value == nullptr || !value->is_object()) {
        return out;
    }
    for (const auto& [k, v] : value->items()) {
        if (k.empty() || !v.is_primitive() || v.is_null()) {
            continue;
        }
        out[std::string{k}] = scalarTextOf(v);
    }
    return out;
}

std::optional<PermissionMode> permissionModeFromText(std::string_view text) {
    if (utilxx_base::isIgnoreCaseEqual(text, "ask")) {
        return PermissionMode::Ask;
    }
    if (utilxx_base::isIgnoreCaseEqual(text, "all_ask")) {
        return PermissionMode::AllAsk;
    }
    if (utilxx_base::isIgnoreCaseEqual(text, "pass")) {
        return PermissionMode::Pass;
    }
    if (utilxx_base::isIgnoreCaseEqual(text, "deny")) {
        return PermissionMode::Deny;
    }
    return std::nullopt;
}

AgentBasicKeys readAgentBasicKeys(const utilxx_base::Json& doc, ConfigKeyStyle style) {
    AgentBasicKeys out;
    out.dataDir  = configString(doc, config_keys::kDataDir, style);
    out.workDir  = configString(doc, config_keys::kWorkDir, style);
    out.language = configString(doc, config_keys::kLanguage, style);
    out.devMode
        = configBool(doc, config_keys::kDevMode, style, ConfigBoolRule::Lenient, "dev_mode");
    return out;
}

AgentPermissionKeys readAgentPermissionKeys(const utilxx_base::Json& doc, ConfigKeyStyle style) {
    AgentPermissionKeys out;
    if (const auto* modeValue = findConfigValue(doc, config_keys::kPermissionMode, style);
        modeValue != nullptr && modeValue->is_string()) {
        const auto mode = permissionModeFromText(modeValue->get<std::string>());
        if (mode.has_value()) {
            out.mode = mode;
        } else {
            XX_LOGW(
                "[Config] Warning: unknown permission.mode '{}', ignored",
                modeValue->get<std::string>()
            );
        }
    }
    out.allowPaths = configStringList(doc, config_keys::kPermissionAllowPaths, style);
    out.denyPaths  = configStringList(doc, config_keys::kPermissionDenyPaths, style);
    return out;
}

AgentPathKeys readAgentPathKeys(const utilxx_base::Json& doc, ConfigKeyStyle style) {
    AgentPathKeys out;
    for (auto& item : configStringList(doc, config_keys::kSkillDirs, style)) {
        if (!item.empty()) {
            out.skillDirs.push_back(std::move(item));
        }
    }
    for (auto& item : configStringList(doc, config_keys::kMemoryFiles, style)) {
        if (!item.empty()) {
            out.memoryFiles.push_back(std::move(item));
        }
    }
    return out;
}

bool readPluginEntry(PluginConfig& pc, const utilxx_base::Json& entry, ConfigKeyStyle style) {
    if (!entry.is_object()) {
        XX_LOGW("[Config] Warning: plugin entry must be an object, skipped");
        return false;
    }
    auto path = configString(entry, config_keys::kPluginPath, style).value_or("");
    if (path.empty()) {
        // 内置插件简写: 只写 name 时等价于 path: builtin://<name>
        const auto name = configString(entry, config_keys::kPluginName, style).value_or("");
        if (!name.empty()) {
            path = "builtin://" + name;
        }
    }
    if (path.empty()) {
        XX_LOGW(
            "[Config] Warning: plugin entry missing required `path` (or `name` for builtin), "
            "skipped"
        );
        return false;
    }
    pc.path = std::move(path);
    if (const auto enabled = configBool(entry, config_keys::kPluginEnabled, style);
        enabled.has_value()) {
        pc.enabled = *enabled;
    }
    // sides: 运行端列表 (agent / client, 不区分大小写); 写错按未声明处理 (两端都允许)
    if (const auto* sides = findConfigValue(entry, config_keys::kPluginSides, style);
        sides != nullptr) {
        if (!sides->is_array()) {
            XX_LOGW(
                "[Config] Warning: plugin `{}` `sides` must be a list of `agent` / `client` "
                "(e.g. [\"agent\"]), ignored; mount all sides",
                pc.path
            );
        } else {
            std::vector<std::string> names;
            for (const auto& item : *sides) {
                if (item.is_string()) {
                    names.push_back(item.get<std::string>());
                } else if (item.is_primitive() && !item.is_null()) {
                    names.push_back(scalarTextOf(item));
                } else {
                    XX_LOGW(
                        "[Config] Warning: plugin `{}` `sides` item must be `agent` or "
                        "`client`, ignored",
                        pc.path
                    );
                }
            }
            std::vector<std::string> unknown;
            pc.sides = parsePluginSides(names, &unknown);
            for (const auto& bad : unknown) {
                XX_LOGW(
                    "[Config] Warning: plugin `{}` invalid sides value `{}` (expected agent "
                    "/ client), ignored",
                    pc.path,
                    bad
                );
            }
        }
    }
    if (const auto* args = findConfigValue(entry, config_keys::kPluginArgs, style);
        args != nullptr) {
        pc.args = *args;
    }
    if (const auto configPath = configString(entry, config_keys::kPluginConfig, style);
        configPath.has_value() && !configPath->empty()) {
        pc.configPath = *configPath;
    }
    return true;
}

std::vector<PluginConfig> readAgentPlugins(const utilxx_base::Json& doc, ConfigKeyStyle style) {
    std::vector<PluginConfig> out;
    const auto*               list = findConfigValue(doc, config_keys::kPluginList, style);
    if (list == nullptr || !list->is_array()) {
        return out;
    }
    for (const auto& item : *list) {
        PluginConfig pc;
        if (readPluginEntry(pc, item, style)) {
            out.push_back(std::move(pc));
        }
    }
    return out;
}

void readMcpEntry(
    McpServerConfig&         mc,
    const utilxx_base::Json& entry,
    ConfigKeyStyle           style,
    std::string_view         ns
) {
    if (!entry.is_object()) {
        return;
    }
    if (const auto url = configString(entry, config_keys::kMcpUrl, style); url.has_value()) {
        mc.url = *url;
    }
    // url 非空 = http 传输, 不再读 stdio 用的 command / args
    if (mc.url.empty()) {
        if (const auto command = configString(entry, config_keys::kMcpCommand, style);
            command.has_value()) {
            mc.command = *command;
        }
        if (const auto* args = findConfigValue(entry, config_keys::kMcpArgs, style);
            args != nullptr) {
            if (!args->is_array()) {
                XX_LOGW(
                    "[Config] Warning: mcp `args` must be a list of strings (namespace `{}`), "
                    "ignored",
                    ns
                );
            }
            mc.args = configStringList(entry, config_keys::kMcpArgs, style);
        }
    }
    if (findConfigValue(entry, config_keys::kMcpHeaders, style) != nullptr) {
        mc.headers = configStringMap(entry, config_keys::kMcpHeaders, style);
    }
    if (findConfigValue(entry, config_keys::kMcpTimeout, style) != nullptr) {
        const auto seconds
            = configInt(entry, config_keys::kMcpTimeout, style, "mcp.timeout");
        if (seconds.has_value()) {
            mc.toolTimeout = std::chrono::seconds{std::max<int64_t>(0, *seconds)};
        }
    }
}

std::map<std::string, McpServerConfig>
    readAgentMcpServers(const utilxx_base::Json& doc, ConfigKeyStyle style) {
    std::map<std::string, McpServerConfig> out;
    const auto*                            list = findConfigValue(doc, config_keys::kMcpList, style);
    if (list == nullptr) {
        return out;
    }
    if (style == ConfigKeyStyle::Json) {
        // FFI: 对象, 键就是命名空间
        if (!list->is_object()) {
            return out;
        }
        for (const auto& [ns, value] : list->items()) {
            if (ns.empty() || !value.is_object()) {
                continue;
            }
            std::string nsErr;
            const auto  nsText = normalizeMcpNamespace(ns, &nsErr);
            if (nsText.empty()) {
                XX_LOGW(
                    "[Config] Warning: mcp namespace '{}' ignored: {}",
                    std::string{ns},
                    nsErr
                );
                continue;
            }
            McpServerConfig mc;
            readMcpEntry(mc, value, style, nsText);
            out[nsText] = std::move(mc);
        }
        return out;
    }
    // yaml: 列表, 命名空间取条目的 namespace 字段
    if (!list->is_array()) {
        return out;
    }
    for (const auto& item : *list) {
        if (!item.is_object()) {
            continue;
        }
        const auto rawNs   = configString(item, config_keys::kMcpNamespace, style).value_or("");
        const auto url     = configString(item, config_keys::kMcpUrl, style).value_or("");
        const auto command = configString(item, config_keys::kMcpCommand, style).value_or("");
        if (rawNs.empty() || (url.empty() && command.empty())) {
            XX_LOGW(
                "[Config] Warning: mcp entry missing `namespace`, or both `url` and "
                "`command`, skipped"
            );
            continue;
        }
        std::string nsErr;
        const auto  ns = normalizeMcpNamespace(rawNs, &nsErr);
        if (ns.empty()) {
            XX_LOGW("[Config] Warning: mcp namespace '{}' ignored: {}", rawNs, nsErr);
            continue;
        }
        if (!url.empty() && !command.empty()) {
            XX_LOGW(
                "[Config] Warning: mcp entry has both `url` and `command` (namespace "
                "`{}`), `url` wins (HTTP transport)",
                ns
            );
        }
        McpServerConfig mc;
        readMcpEntry(mc, item, style, ns);
        if (out.contains(ns)) {
            XX_LOGW(
                "[Config] Warning: duplicate mcp namespace '{}', overriding its config",
                ns
            );
        }
        out[ns] = std::move(mc);
    }
    return out;
}

void readModelEntry(ModelConfig& mc, const utilxx_base::Json& entry, ConfigKeyStyle style) {
    if (!entry.is_object()) {
        return;
    }
    if (auto v = configString(entry, config_keys::kModelName, style); v.has_value()) {
        mc.name = *v;
    }
    if (auto v = configString(entry, config_keys::kModelType, style); v.has_value()) {
        mc.type = *v;
    }
    if (auto v = configString(entry, config_keys::kModelBaseUrl, style); v.has_value()) {
        mc.baseUrl = *v;
    }
    if (auto v = configString(entry, config_keys::kModelApiKey, style); v.has_value()) {
        mc.apiKey = *v;
    }
    if (auto v = configString(entry, config_keys::kModelModelName, style); v.has_value()) {
        mc.modelName = *v;
    }
    if (auto v = configString(entry, config_keys::kModelApiPath, style); v.has_value()) {
        mc.apiPath = *v;
    }
    if (auto v = configString(entry, config_keys::kModelAnthropicVersion, style);
        v.has_value()) {
        mc.anthropicVersion = *v;
    }
    if (auto v = configBool(entry, config_keys::kModelSendThinking, style); v.has_value()) {
        mc.sendThinking = *v;
    }
    if (auto v = configBool(entry, config_keys::kModelRequestReasoningSummary, style);
        v.has_value()) {
        mc.requestReasoningSummary = *v;
    }
    if (auto v = configBool(entry, config_keys::kModelCacheControl, style); v.has_value()) {
        mc.cacheControl = *v;
    }
    if (auto v = configInt(
            entry,
            config_keys::kModelConnectTimeout,
            style,
            "model.connect_timeout"
        );
        v.has_value()) {
        mc.connectTimeoutSeconds = clampToInt(*v);
    }
    if (auto v = configInt(
            entry,
            config_keys::kModelReadChunkTimeout,
            style,
            "model.read_chunk_timeout"
        );
        v.has_value()) {
        mc.readChunkTimeoutSeconds = clampToInt(*v);
    }
    if (auto v = configInt(
            entry,
            config_keys::kModelOutputIdleTimeout,
            style,
            "model.output_idle_timeout"
        );
        v.has_value()) {
        mc.outputIdleTimeoutSeconds = clampToInt(*v);
    }
    if (auto v = configBool(entry, config_keys::kModelSslVerify, style); v.has_value()) {
        mc.sslVerify = *v;
    }
    if (auto v = configInt(
            entry,
            config_keys::kModelMaxConcurrentConnections,
            style,
            "model.max_concurrent_connections",
            0
        );
        v.has_value()) {
        mc.maxConcurrentConnections = static_cast<size_t>(*v);
    }
    if (auto v = configInt(
            entry,
            config_keys::kModelContextMaxToken,
            style,
            "model.model_context_max_token",
            0
        );
        v.has_value()) {
        mc.modelContextMaxToken = static_cast<size_t>(*v);
    }
    if (auto v = configBool(entry, config_keys::kModelImageInput, style); v.has_value()) {
        mc.imageInput = *v;
    }
    if (auto v = configBool(entry, config_keys::kModelAudioInput, style); v.has_value()) {
        mc.audioInput = *v;
    }
    if (auto v = configBool(entry, config_keys::kModelVideoInput, style); v.has_value()) {
        mc.videoInput = *v;
    }
    if (findConfigValue(entry, config_keys::kModelExtraHeaders, style) != nullptr) {
        mc.extraHeaders = configStringMap(entry, config_keys::kModelExtraHeaders, style);
    }
    if (const auto* extraConfig = findConfigValue(entry, config_keys::kModelExtraConfig, style);
        extraConfig != nullptr) {
        mc.extraConfig = *extraConfig;
    }
}

} // namespace agent
} // namespace agentxx
