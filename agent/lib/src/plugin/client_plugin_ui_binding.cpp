#include "client_plugin_ui_binding.h"

#include "pluginxx/ui/parse.h"

#include "utilxx_base/log.h"

#include <algorithm>
#include <utility>

namespace agentxx {
namespace plugin {
namespace ui {

namespace {

using utilxx_base::Json;

Json parseOrNull(std::string_view text) {
    if (text.empty()) {
        return Json{};
    }
    try {
        return Json::parse(text);
    } catch (...) {
        return Json{};
    }
}

/// 文本里有没有任何 `$bind`（含非块结构里的）
///
/// 没有绑定时求值只是把文档重新序列化一遍，没必要改原文（保持字段顺序与未知字段）。
bool hasBindValue(const Json& node) {
    if (node.is_array()) {
        for (const auto& child : node) {
            if (hasBindValue(child)) {
                return true;
            }
        }
        return false;
    }
    if (!node.is_object()) {
        return false;
    }
    if (node.contains("$bind")) {
        return true;
    }
    for (auto it = node.begin(); it != node.end(); ++it) {
        if (hasBindValue(it.value())) {
            return true;
        }
    }
    return false;
}

/// 求值上下文：广播表里的名字取当前值，再加一条 `local`
pluginxx::ui::BindEnv bindEnvOf(
    const UiVariableReader&             reader,
    const pluginxx::ui::BroadcastTable& table,
    const UiScope&                      scope,
    const std::vector<std::string>&     topics
) {
    pluginxx::ui::BindEnv env;
    env.enabled = true;
    for (const auto& [name, id] : table) {
        (void)name;
        env.vars.emplace_back(
            name,
            pluginxx::ui::ExprValue::fromJson(reader.read(id).value_or(Json{}))
        );
    }
    // `local` 是保留名：主程序填的这份界面的信息
    env.vars.emplace_back("local", pluginxx::ui::ExprValue::fromJson(scope.toJson()));
    // 旧写法（内联 `src`）在表达式里叫 `payload`
    for (const std::string& topic : topics) {
        env.topics.emplace_back(
            topic,
            pluginxx::ui::ExprValue::fromJson(reader.read(topic).value_or(Json{}))
        );
    }
    return env;
}

/// 求值后的文档按原文形态拼回去
Json shapeOf(const Json& original, const pluginxx::ui::Document& doc) {
    if (original.is_array()) {
        return pluginxx::ui::dumpBlocks(doc.blocks);
    }
    Json out = Json::object();
    if (!doc.title.empty()) {
        out["title"] = doc.title.fallback;
    }
    if (!doc.subtitle.empty()) {
        out["subtitle"] = doc.subtitle.fallback;
    }
    out["blocks"] = pluginxx::ui::dumpBlocks(doc.blocks);
    return out;
}

} // namespace

void logBindWarnings(const std::string_view what, const std::vector<std::string>& warnings) {
    for (const std::string& warning : warnings) {
        XX_LOGW("[client_plugin] {} binding: {}", what, warning);
    }
}

Json resolveUiDocument(
    const UiVariableReader&             reader,
    const std::string_view              json,
    const UiScope&                      scope,
    const pluginxx::ui::BroadcastTable& inherited,
    const std::string_view              what
) {
    const Json parsed = parseOrNull(json);
    if (parsed.is_null()) {
        return parsed;
    }
    if (!hasBindValue(parsed)) {
        // 没有绑定：原文直接交给界面（与加绑定之前的行为一致）
        return parsed;
    }

    pluginxx::ui::ParseReport parseReport;
    const pluginxx::ui::Document doc = pluginxx::ui::parseDocument(parsed, {}, &parseReport);
    logBindWarnings(what, parseReport.warnings);

    const pluginxx::ui::BroadcastTable table
        = pluginxx::ui::mergeBroadcasts(inherited, doc.broadcasts);
    const pluginxx::ui::BindTopics topics = pluginxx::ui::collectBindTopics(doc, inherited);

    pluginxx::ui::ResolveReport resolveReport;
    const pluginxx::ui::Document resolved = pluginxx::ui::resolveDocument(
        doc,
        bindEnvOf(reader, table, scope, topics.all),
        &resolveReport
    );
    logBindWarnings(what, resolveReport.warnings);
    return shapeOf(parsed, resolved);
}

Json resolveUiBlocks(
    const UiVariableReader&             reader,
    const Json&                         blocks,
    const pluginxx::ui::BroadcastTable& broadcasts,
    const UiScope&                      scope,
    const std::string_view              what
) {
    if (!hasBindValue(blocks)) {
        return blocks;
    }
    pluginxx::ui::ParseReport parseReport;
    const std::vector<pluginxx::ui::Item> items
        = pluginxx::ui::parseBlocks(blocks, {}, &parseReport);
    logBindWarnings(what, parseReport.warnings);

    const pluginxx::ui::BroadcastTable table = pluginxx::ui::mergeBroadcasts({}, broadcasts);
    const pluginxx::ui::BindTopics     topics = pluginxx::ui::collectBindTopics(items, broadcasts);

    pluginxx::ui::ResolveReport resolveReport;
    const std::vector<pluginxx::ui::Item> resolved = pluginxx::ui::resolveItems(
        items,
        bindEnvOf(reader, table, scope, topics.all),
        &resolveReport
    );
    logBindWarnings(what, resolveReport.warnings);
    return pluginxx::ui::dumpBlocks(resolved);
}

pluginxx::ui::BindTopics topicsOfDocument(
    const std::string_view              json,
    const pluginxx::ui::BroadcastTable& inherited
) {
    const Json parsed = parseOrNull(json);
    if (parsed.is_null()) {
        return {};
    }
    pluginxx::ui::ParseReport          parseReport;
    const pluginxx::ui::Document       doc = pluginxx::ui::parseDocument(parsed, {}, &parseReport);
    return pluginxx::ui::collectBindTopics(doc, inherited);
}

pluginxx::ui::BindTopics topicsOfBlocks(
    const Json&                         blocks,
    const pluginxx::ui::BroadcastTable& broadcasts
) {
    if (!blocks.is_array() && !blocks.is_object()) {
        return {};
    }
    const std::vector<pluginxx::ui::Item> items = pluginxx::ui::parseBlocks(blocks);
    return pluginxx::ui::collectBindTopics(items, broadcasts);
}

Json blocksOf(const Json& payload) {
    if (payload.is_array()) {
        return payload;
    }
    if (!payload.is_object()) {
        return Json::array();
    }
    if (payload.contains("blocks") && payload["blocks"].is_array()) {
        return payload["blocks"];
    }
    // 单个块对象也接受（等价于一块的数组）
    if (payload.contains("kind")) {
        Json one = Json::array();
        one.push_back(payload);
        return one;
    }
    return Json::array();
}

pluginxx::ui::BroadcastTable broadcastsOf(const Json& payload, const std::string_view what) {
    pluginxx::ui::BroadcastTable table;
    if (!payload.is_object() || !payload.contains("broadcasts")) {
        return table;
    }
    const Json& raw = payload["broadcasts"];
    if (!raw.is_object()) {
        XX_LOGW("[client_plugin] {} broadcasts must be an object", what);
        return table;
    }
    for (auto it = raw.begin(); it != raw.end(); ++it) {
        if (it.key() == "local") {
            XX_LOGW("[client_plugin] {} broadcasts.local is reserved, ignored", what);
            continue;
        }
        if (it.key().empty() || !it.value().is_string()
            || it.value().get_string_view().empty()) {
            XX_LOGW(
                "[client_plugin] {} broadcasts.{} must be a broadcast id (string), ignored",
                what,
                it.key()
            );
            continue;
        }
        table[it.key()] = std::string{it.value().get_string_view()};
    }
    return table;
}

Json dataOf(const Json& payload) {
    if (payload.is_object() && payload.contains("data") && payload["data"].is_object()) {
        return payload["data"];
    }
    return Json::object();
}

bool hasUiAnimation(const Json& node) {
    if (node.is_array()) {
        for (const auto& child : node) {
            if (hasUiAnimation(child)) {
                return true;
            }
        }
        return false;
    }
    if (!node.is_object()) {
        return false;
    }
    if (node.contains("kind") && node["kind"].is_string()) {
        const std::string kind = node["kind"].get<std::string>();
        if (kind == "Spinner") {
            // 没写 `active` 时按默认 true 算（与解析规则一致）
            if (!node.contains("active") || !node["active"].is_boolean()
                || node["active"].get<bool>()) {
                return true;
            }
        }
        if (kind == "Collapse" && node.contains("loading") && node["loading"].is_boolean()
            && node["loading"].get<bool>()) {
            return true;
        }
    }
    for (const char* key :
         {"blocks", "child", "children", "custom", "header", "footer", "toolbar", "fallback"}) {
        if (node.contains(key) && hasUiAnimation(node[key])) {
            return true;
        }
    }
    // 客户端专属块的块字段：字段名由客户端定义，类型为块数组，逐个值看
    if (node.contains("client")) {
        const auto& client = node["client"];
        if (client.is_object()) {
            for (auto it = client.begin(); it != client.end(); ++it) {
                if (hasUiAnimation(it.value())) {
                    return true;
                }
            }
        }
    }
    return false;
}

} // namespace ui
} // namespace plugin
} // namespace agentxx
