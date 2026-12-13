#include "agentxx/plugin/ui_variables.h"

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

/// 作用域 `values` 里的一个键（`scope:agentxx.<名字>`）
std::string scopeKey(std::string_view name) {
    std::string key{kUiScopePrefix};
    key += name;
    return key;
}

/// 生成函数的上下文对象（`local`）：只放有值的字段，与旧行为一致
Json contextObject(
    std::string_view            surface,
    const std::string&          plugin,
    const std::string&          id,
    const std::string&          slot,
    const std::string&          title,
    bool                        hasOrder,
    std::int32_t                order,
    const std::string&          part,
    const Json&                 tool,
    const Json&                 data
) {
    Json out = Json::object();
    if (surface.empty()) {
        return out;
    }
    out["surface"] = std::string{surface};
    out["plugin"]  = plugin;
    if (!id.empty()) {
        out["id"] = id;
    }
    if (!slot.empty()) {
        out["slot"] = slot;
    }
    if (!title.empty()) {
        out["title"] = title;
    }
    if (hasOrder) {
        out["order"] = order;
    }
    if (!part.empty()) {
        out["part"] = part;
    }
    if (!tool.is_null()) {
        out["tool"] = tool;
    }
    out["data"] = data.is_null() ? Json::object() : data;
    return out;
}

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
    scope.surface_              = std::string{kUiSurfaceContent};
    scope.shared_.slot          = slot;
    scope.shared_.data          = data;
    scope.shared_.values        = Json::object();
    scope.shared_.values[scopeKey("surface")] = scope.surface_;
    scope.shared_.values[scopeKey("plugin")]  = plugin;
    scope.shared_.values[scopeKey("id")]      = id;
    scope.shared_.values[scopeKey("slot")]    = slot;
    scope.shared_.values[scopeKey("title")]   = title;
    scope.shared_.values[scopeKey("order")]   = order;
    scope.context_              = contextObject(
        scope.surface_,
        plugin,
        id,
        slot,
        title,
        true,
        order,
        {},
        Json{},
        data
    );
    return scope;
}

UiScope UiScope::overlay(std::string plugin, std::string title, utilxx_base::Json data) {
    UiScope scope;
    scope.surface_                            = std::string{kUiSurfaceOverlay};
    scope.shared_.slot                        = scope.surface_;
    scope.shared_.data                        = data;
    scope.shared_.values                      = Json::object();
    scope.shared_.values[scopeKey("surface")] = scope.surface_;
    scope.shared_.values[scopeKey("plugin")]  = plugin;
    scope.shared_.values[scopeKey("title")]   = title;
    scope.context_                            = contextObject(
        scope.surface_,
        plugin,
        {},
        {},
        title,
        false,
        0,
        {},
        Json{},
        data
    );
    return scope;
}

UiScope UiScope::decor(std::string plugin, std::string id, utilxx_base::Json data) {
    UiScope scope;
    scope.surface_                            = std::string{kUiSurfaceDecor};
    scope.shared_.slot                        = scope.surface_;
    scope.shared_.data                        = data;
    scope.shared_.values                      = Json::object();
    scope.shared_.values[scopeKey("surface")] = scope.surface_;
    scope.shared_.values[scopeKey("plugin")]  = plugin;
    scope.shared_.values[scopeKey("id")]      = id;
    scope.context_                            = contextObject(
        scope.surface_,
        plugin,
        id,
        {},
        {},
        false,
        0,
        {},
        Json{},
        data
    );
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
    scope.surface_                            = std::string{kUiSurfaceTool};
    scope.shared_.slot                        = scope.surface_;
    scope.shared_.data                        = data;
    scope.shared_.args                        = Json::object();
    scope.shared_.args["tool"]                = tool;
    scope.shared_.values                      = Json::object();
    scope.shared_.values[scopeKey("surface")] = scope.surface_;
    scope.shared_.values[scopeKey("plugin")]  = plugin;
    scope.shared_.values[scopeKey("id")]      = id;
    scope.shared_.values[scopeKey("part")]    = part;
    scope.context_                            = contextObject(
        scope.surface_,
        plugin,
        id,
        {},
        {},
        false,
        0,
        part,
        tool,
        data
    );
    return scope;
}

} // namespace plugin
} // namespace agentxx
