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

/// 共享库的求值提示接到本项目的日志（每条前面带 `what`）
pluginxx::ui::ValueLog logFor(std::string_view what) {
    return [prefix = std::string{"[client_plugin] "} + std::string{what} + " binding: "](
               std::string_view message
           ) { XX_LOGW("{}{}", prefix, message); };
}

} // namespace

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
    const auto                 adapter = readerOf(reader);
    pluginxx::ui::ValueContext context;
    context.reader = &adapter;
    context.scope  = &scope.shared();
    // 读文档的 `broadcasts` 表、求值、把告警与缺值记日志都由共享库的同名入口做
    return pluginxx::ui::applyDocumentValuesLogging(parsed, context, inherited, logFor(what));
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
    const auto                 adapter = readerOf(reader);
    pluginxx::ui::ValueContext context;
    context.reader = &adapter;
    context.scope  = &scope.shared();
    return pluginxx::ui::applyValuesLogging(
        blocks,
        context,
        pluginxx::ui::mergeBroadcasts({}, broadcasts),
        logFor(what)
    );
}

pluginxx::ui::ValueRefs refsOfDocument(
    const std::string_view              json,
    const pluginxx::ui::BroadcastTable& inherited
) {
    const Json parsed = parseOrNull(json);
    if (parsed.is_null()) {
        return {};
    }
    return pluginxx::ui::collectDocumentValueRefs(parsed, inherited, logFor("content"));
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
    std::vector<std::string>           notes;
    const pluginxx::ui::BroadcastTable table = pluginxx::ui::broadcastTableOfJson(payload, &notes);
    for (const std::string& note : notes) {
        XX_LOGW("[client_plugin] {} {}", what, note);
    }
    return table;
}

} // namespace ui
} // namespace plugin
} // namespace agentxx
