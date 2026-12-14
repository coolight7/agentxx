#include "client_plugin_ui_binding.h"

#include "pluginxx/ui/parse.h"
#include "pluginxx/ui/resolve.h"
#include "pluginxx/ui/value_node.h"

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

/// 把主程序的变量来源接成共享库的取值接口（转换在共享库里，不在这里重写）
pluginxx::ui::JsonCallbackValueReader readerOf(const UiVariableReader& reader) {
    return pluginxx::ui::JsonCallbackValueReader(
        [&reader](std::string_view id, const pluginxx::ui::UiScope*) { return reader.read(id); }
    );
}

/// 文本里有没有任何值位置（`$bind` / `{"var": …}` / `{<值 id>}` 插值）
///
/// 没有时求值只是把文档重新序列化一遍，没必要改原文（保持字段顺序与未知字段）。
bool hasValuePosition(const Json& node) {
    if (node.is_string()) {
        const std::string_view text = node.get_string_view();
        std::size_t            index = 0;
        while ((index = text.find('{', index)) != std::string_view::npos) {
            const std::size_t close = text.find('}', index + 1);
            if (close == std::string_view::npos) {
                return false;
            }
            const std::string_view name = text.substr(index + 1, close - index - 1);
            if (pluginxx::ui::isValueId(name)) {
                return true;
            }
            index = close + 1;
        }
        return false;
    }
    if (node.is_array()) {
        for (const Json& child : node) {
            if (hasValuePosition(child)) {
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
    // 变量写法：`{"var": "<id>"}`
    if (node.contains("var") && node["var"].is_string()) {
        return true;
    }
    for (auto it = node.begin(); it != node.end(); ++it) {
        if (hasValuePosition(it.value())) {
            return true;
        }
    }
    return false;
}

/// 求值结果按原文形态返回：文档对象去掉广播表（它是输入，不是展示内容）
Json shapeOf(const Json& original, Json resolved) {
    if (original.is_array() || !resolved.is_object()) {
        return resolved;
    }
    resolved.erase("broadcasts");
    resolved.erase("vars");
    return resolved;
}

/// 文档顶层的广播表（含旧键 `vars`）
pluginxx::ui::BroadcastTable tableOfDocument(const Json& doc, std::string_view what) {
    if (doc.contains("broadcasts")) {
        return broadcastsOf(doc, what);
    }
    if (doc.contains("vars")) {
        Json wrapped = Json::object();
        wrapped["broadcasts"] = doc["vars"];
        return broadcastsOf(wrapped, what);
    }
    return {};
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
    if (!hasValuePosition(parsed)) {
        // 没有值位置：原文直接交给界面（与加绑定之前的行为一致）
        return parsed;
    }

    const pluginxx::ui::BroadcastTable table
        = pluginxx::ui::mergeBroadcasts(inherited, tableOfDocument(parsed, what));

    const auto                   adapter = readerOf(reader);
    pluginxx::ui::ValueContext   context;
    context.reader = &adapter;
    context.scope  = &scope.shared();
    pluginxx::ui::ValueReport report;
    Json                      resolved = pluginxx::ui::applyValues(parsed, context, table, &report);
    logBindWarnings(what, report.warnings);
    if (!report.missing.empty()) {
        XX_LOGW(
            "[client_plugin] {} binding: {} 个名字取不到值（{}）",
            what,
            report.missing.size(),
            report.missing.front()
        );
    }
    return shapeOf(parsed, std::move(resolved));
}

Json resolveUiBlocks(
    const UiVariableReader&             reader,
    const Json&                         blocks,
    const pluginxx::ui::BroadcastTable& broadcasts,
    const UiScope&                      scope,
    const std::string_view              what
) {
    if (!hasValuePosition(blocks)) {
        return blocks;
    }
    const pluginxx::ui::BroadcastTable table = pluginxx::ui::mergeBroadcasts({}, broadcasts);

    const auto                 adapter = readerOf(reader);
    pluginxx::ui::ValueContext context;
    context.reader = &adapter;
    context.scope  = &scope.shared();
    pluginxx::ui::ValueReport report;
    Json                      resolved = pluginxx::ui::applyValues(blocks, context, table, &report);
    logBindWarnings(what, report.warnings);
    return resolved;
}

pluginxx::ui::ValueRefs refsOfDocument(
    const std::string_view              json,
    const pluginxx::ui::BroadcastTable& inherited
) {
    const Json parsed = parseOrNull(json);
    if (parsed.is_null()) {
        return {};
    }
    const pluginxx::ui::BroadcastTable table
        = pluginxx::ui::mergeBroadcasts(inherited, tableOfDocument(parsed, "content"));
    return pluginxx::ui::collectValueRefs(parsed, table);
}

pluginxx::ui::ValueRefs refsOfBlocks(
    const Json&                         blocks,
    const pluginxx::ui::BroadcastTable& broadcasts
) {
    if (!blocks.is_array() && !blocks.is_object()) {
        return {};
    }
    const pluginxx::ui::BroadcastTable table = pluginxx::ui::mergeBroadcasts({}, broadcasts);
    return pluginxx::ui::collectValueRefs(blocks, table);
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
        // 每帧值：`tween` / `lfo` / `smooth` 会随时间变，其它节点只看广播
        if (pluginxx::ui::isPerFrameKindName(node["kind"].get_string_view())) {
            return true;
        }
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
    // 每帧值可以写在任意值位置（`visible` / `width` / `value` …）：把剩下的成员也看一眼
    for (auto it = node.begin(); it != node.end(); ++it) {
        const Json& value = it.value();
        if (value.is_object() || value.is_array()) {
            if (hasUiAnimation(value)) {
                return true;
            }
        }
    }
    return false;
}

namespace {

/// 块树里有没有随时间变化的内容（每帧值 / 加载动画）
bool itemHasAnimation(const pluginxx::ui::Item& item) {
    if (!item.valueNodes.empty()) {
        return true; // 每帧值（tween / lfo / smooth…）
    }
    if (item.kind == "Spinner" && item.active) {
        return true;
    }
    if (item.kind == "Collapse" && item.loading) {
        return true;
    }
    for (const auto& child : item.children) {
        if (itemHasAnimation(child)) {
            return true;
        }
    }
    for (const auto& child : item.headerBlocks) {
        if (itemHasAnimation(child)) {
            return true;
        }
    }
    for (const auto& child : item.footerBlocks) {
        if (itemHasAnimation(child)) {
            return true;
        }
    }
    for (const auto& child : item.toolbar) {
        if (itemHasAnimation(child)) {
            return true;
        }
    }
    for (const auto& child : item.slotFallback) {
        if (itemHasAnimation(child)) {
            return true;
        }
    }
    for (const auto& listItem : item.items) {
        for (const auto& child : listItem.custom) {
            if (itemHasAnimation(child)) {
                return true;
            }
        }
    }
    for (const auto& entry : item.client) {
        for (const auto& child : entry.second.blocks) {
            if (itemHasAnimation(child)) {
                return true;
            }
        }
        for (const auto& listItem : entry.second.listItems) {
            for (const auto& child : listItem.custom) {
                if (itemHasAnimation(child)) {
                    return true;
                }
            }
        }
    }
    return false;
}

} // namespace

bool hasUiAnimation(const pluginxx::ui::Document& document) {
    for (const auto& block : document.blocks) {
        if (itemHasAnimation(block)) {
            return true;
        }
    }
    return false;
}

std::optional<pluginxx::ui::Document> ContentRenderPipeline::render(
    const Json&                  json,
    const Json&                  values,
    const pluginxx::ui::UiScope* scope,
    std::vector<std::string>*    missing
) {
    resolvedText_.clear();
    ++calls_;
    if (json.is_null()) {
        return std::nullopt;
    }
    // 值已由内容运行时按这条内容读好（声明的输入 + 它引用到的值），这里只查表
    const pluginxx::ui::JsonCallbackValueReader reader(
        [&values](std::string_view id, const pluginxx::ui::UiScope*) -> std::optional<Json> {
            if (!values.is_object()) {
                return std::nullopt;
            }
            const auto it = values.find(std::string(id));
            if (it == values.end() || it->is_null()) {
                return std::nullopt;
            }
            return *it;
        }
    );
    pluginxx::ui::ValueContext context;
    context.reader           = &reader;
    context.scope            = scope;
    pluginxx::ui::ValueReport report;
    Json                      resolved = json;
    if (hasValuePosition(json)) {
        const pluginxx::ui::BroadcastTable table = pluginxx::ui::broadcastTableOfJson(json);
        resolved = pluginxx::ui::applyValues(json, context, table, &report);
        logBindWarnings("content", report.warnings);
        resolved = shapeOf(json, std::move(resolved));
        // 原文与求值结果不同时才留文本（相同时快照用原文本，字节不变）
        if (resolved.dump() != json.dump()) {
            resolvedText_ = resolved.dump();
        }
    }
    if (missing != nullptr) {
        for (const auto& id : report.missing) {
            missing->push_back(id);
        }
    }
    return pluginxx::ui::parseDocument(resolved);
}

} // namespace ui
} // namespace plugin
} // namespace agentxx
