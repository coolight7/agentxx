#include "agentxx/plugin/client/ui_variables.h"

#include "utilxx_base/log.h"

#include <utility>

namespace agentxx {
namespace plugin {

std::optional<utilxx_base::Json> BroadcastVariableReader::read(std::string_view id) const {
    if (id.empty() || !registry_) {
        return std::nullopt;
    }
    std::string payload;
    if (!registry_->read(id, &payload)) {
        // 没声明 / 事件类（cache: none）/ 流已结束：绑定读到 null
        return std::nullopt;
    }
    try {
        return utilxx_base::Json::parse(payload);
    } catch (const std::exception& e) {
        XX_LOGW("[client_plugin] broadcast `{}` payload is not JSON: {}", id, e.what());
        return std::nullopt;
    }
}

namespace {

using utilxx_base::Json;

} // namespace

UiScope UiScope::content(
    std::string       plugin,
    std::string       id,
    std::string       slot,
    std::string       title,
    utilxx_base::Json data,
    const std::int32_t order
) {
    UiScope scope;
    scope.surface_ = std::string{kUiSurfaceContent};
    // 三段（args / data / values）与变量 id 的拼法在共享库（ScopeBuilder），
    // 这里只定键名
    pluginxx::ui::ScopeBuilder builder{kUiScopeNamespace};
    builder.slot(slot)
        .data(std::move(data))
        .value("surface", scope.surface_)
        .value("plugin", plugin)
        .value("id", id)
        .value("slot", slot)
        .value("title", title)
        .value("order", order);
    scope.shared_ = builder.scope();
    return scope;
}

UiScope UiScope::overlay(std::string plugin, std::string title, utilxx_base::Json data) {
    UiScope scope;
    scope.surface_ = std::string{kUiSurfaceOverlay};
    pluginxx::ui::ScopeBuilder builder{kUiScopeNamespace};
    builder.slot(scope.surface_)
        .data(std::move(data))
        .value("surface", scope.surface_)
        .value("plugin", plugin)
        .value("title", title);
    scope.shared_ = builder.scope();
    return scope;
}

UiScope UiScope::decor(std::string plugin, std::string id, utilxx_base::Json data) {
    UiScope scope;
    scope.surface_ = std::string{kUiSurfaceDecor};
    pluginxx::ui::ScopeBuilder builder{kUiScopeNamespace};
    builder.slot(scope.surface_)
        .data(std::move(data))
        .value("surface", scope.surface_)
        .value("plugin", plugin)
        .value("id", id);
    scope.shared_ = builder.scope();
    return scope;
}

UiScope UiScope::tool(
    std::string       plugin,
    std::string       id,
    std::string       part,
    utilxx_base::Json tool,
    utilxx_base::Json data
) {
    UiScope scope;
    scope.surface_ = std::string{kUiSurfaceTool};
    Json args      = Json::object();
    args["tool"]   = std::move(tool);
    pluginxx::ui::ScopeBuilder builder{kUiScopeNamespace};
    builder.slot(scope.surface_)
        .args(std::move(args))
        .data(std::move(data))
        .value("surface", scope.surface_)
        .value("plugin", plugin)
        .value("id", id)
        .value("part", part);
    scope.shared_ = builder.scope();
    return scope;
}

} // namespace plugin
} // namespace agentxx
