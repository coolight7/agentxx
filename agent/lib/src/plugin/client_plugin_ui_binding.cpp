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

/// 文档顶层的广播表（含旧键 `vars`）：无效项按 `what` 打日志后忽略
///
/// 取表和忽略规则在共享库（`pluginxx::ui::broadcastTableOfJson`），这里只管日志。
pluginxx::ui::BroadcastTable tableOf(const Json& doc, const std::string_view what) {
    std::vector<std::string>       notes;
    const pluginxx::ui::BroadcastTable table = pluginxx::ui::broadcastTableOfJson(doc, &notes);
    for (const std::string& note : notes) {
        XX_LOGW("[client_plugin] {} {}", what, note);
    }
    return table;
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
        = pluginxx::ui::mergeBroadcasts(inherited, tableOf(parsed, what));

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
        = pluginxx::ui::mergeBroadcasts(inherited, tableOf(parsed, "content"));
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

pluginxx::ui::BroadcastTable broadcastsOf(const Json& payload, const std::string_view what) {
    return tableOf(payload, what);
}

} // namespace ui
} // namespace plugin
} // namespace agentxx
