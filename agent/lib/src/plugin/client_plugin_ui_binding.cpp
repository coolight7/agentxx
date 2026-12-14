#include "client_plugin_ui_binding.h"

#include "pluginxx/ui/resolve.h"

#include "utilxx_base/log.h"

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
    if (!pluginxx::ui::hasValuePositions(parsed)) {
        // 没有值位置：原文直接交给界面（与加绑定之前的行为一致）
        return parsed;
    }

    const pluginxx::ui::BroadcastTable table
        = pluginxx::ui::mergeBroadcasts(inherited, tableOfDocument(parsed, what));

    const auto                 adapter = readerOf(reader);
    pluginxx::ui::ValueContext context;
    context.reader = &adapter;
    context.scope  = &scope.shared();
    pluginxx::ui::ValueReport report;
    Json resolved
        = pluginxx::ui::applyDocumentValues(parsed, context, table, &report);
    logBindWarnings(what, report.warnings);
    if (!report.missing.empty()) {
        XX_LOGW(
            "[client_plugin] {} binding: {} 个名字取不到值（{}）",
            what,
            report.missing.size(),
            report.missing.front()
        );
    }
    return resolved;
}

Json resolveUiBlocks(
    const UiVariableReader&             reader,
    const Json&                         blocks,
    const pluginxx::ui::BroadcastTable& broadcasts,
    const UiScope&                      scope,
    const std::string_view              what
) {
    if (!pluginxx::ui::hasValuePositions(blocks)) {
        return blocks;
    }
    const pluginxx::ui::BroadcastTable table = pluginxx::ui::mergeBroadcasts({}, broadcasts);

    const auto                 adapter = readerOf(reader);
    pluginxx::ui::ValueContext context;
    context.reader = &adapter;
    context.scope  = &scope.shared();
    pluginxx::ui::ValueReport report;
    Json                      resolved
        = pluginxx::ui::applyDocumentValues(blocks, context, table, &report);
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

} // namespace ui
} // namespace plugin
} // namespace agentxx
