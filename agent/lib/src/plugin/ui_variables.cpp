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

UiScope UiScope::content(
    std::string       plugin,
    std::string       id,
    std::string       slot,
    std::string       title,
    utilxx_base::Json data,
    const std::int32_t order
) {
    UiScope scope;
    scope.surface_  = std::string{kUiSurfaceContent};
    scope.plugin_   = std::move(plugin);
    scope.id_       = std::move(id);
    scope.slot_     = std::move(slot);
    scope.title_    = std::move(title);
    scope.data_     = std::move(data);
    scope.order_    = order;
    scope.hasOrder_ = true;
    return scope;
}

UiScope UiScope::overlay(std::string plugin, std::string title, utilxx_base::Json data) {
    UiScope scope;
    scope.surface_ = std::string{kUiSurfaceOverlay};
    scope.plugin_  = std::move(plugin);
    scope.title_   = std::move(title);
    scope.data_    = std::move(data);
    return scope;
}

UiScope UiScope::decor(std::string plugin, std::string id, utilxx_base::Json data) {
    UiScope scope;
    scope.surface_ = std::string{kUiSurfaceDecor};
    scope.plugin_  = std::move(plugin);
    scope.id_      = std::move(id);
    scope.data_    = std::move(data);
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
    scope.plugin_  = std::move(plugin);
    scope.id_      = std::move(id);
    scope.part_    = std::move(part);
    scope.tool_    = std::move(tool);
    scope.data_    = std::move(data);
    return scope;
}

utilxx_base::Json UiScope::toJson() const {
    utilxx_base::Json out = utilxx_base::Json::object();
    if (surface_.empty()) {
        return out;
    }
    out["surface"] = surface_;
    out["plugin"]  = plugin_;
    if (!id_.empty()) {
        out["id"] = id_;
    }
    if (!slot_.empty()) {
        out["slot"] = slot_;
    }
    if (!title_.empty()) {
        out["title"] = title_;
    }
    if (hasOrder_) {
        out["order"] = order_;
    }
    if (!part_.empty()) {
        out["part"] = part_;
    }
    if (!tool_.is_null()) {
        out["tool"] = tool_;
    }
    out["data"] = data_.is_null() ? utilxx_base::Json::object() : data_;
    return out;
}

std::optional<utilxx_base::Json> UiScope::read(std::string_view name) const {
    if (name == "local") {
        return toJson();
    }
    return std::nullopt;
}

} // namespace plugin
} // namespace agentxx
