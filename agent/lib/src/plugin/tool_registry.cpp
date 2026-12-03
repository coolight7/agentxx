#include "agentxx/plugin/tool_registry.h"

#include "agentxx/util/name_match.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "utilxx_base/container_util.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <optional>
#include <string_view>

namespace agentxx {
namespace plugin {

bool ToolRegistry::registerTool(
    std::string                                 name,
    std::shared_ptr<agentxx::tools::XXToolBase> tool
) {
    if (name.empty() || !tool) {
        XX_LOGW("ToolRegistry: register with empty name or null tool");
        return false;
    }
    // 名称冲突: 表内 或 静态工具
    if (tools_.contains(name)) {
        XX_LOGW("ToolRegistry: tool `{}` already registered", name);
        return false;
    }
    if (std::find(staticToolNames_.begin(), staticToolNames_.end(), name)
        != staticToolNames_.end()) {
        XX_LOGW("ToolRegistry: tool `{}` conflicts with built-in tool", name);
        return false;
    }
    // 只差大小写的名字同样拒绝: 查找忽略大小写, 两个只差大小写的名字会让查词变成歧义
    // (见 [findByNameIgnoreCase])
    if (auto existing = findEntry(name); existing != tools_.end()) {
        XX_LOGW(
            "ToolRegistry: tool `{}` differs only in case from registered tool `{}`",
            name,
            existing->first
        );
        return false;
    }
    for (const auto& staticName : staticToolNames_) {
        if (agentxx::util::isSameNameIgnoreCase(staticName, name)) {
            XX_LOGW(
                "ToolRegistry: tool `{}` differs only in case from built-in tool `{}`",
                name,
                staticName
            );
            return false;
        }
    }
    // 同名旧缓存 (仅在先移除后重注册时有值) 必须清掉: 定义可能已变
    dynamicSchemaCache_.erase(name);
    utilxx_base::insertHeterogeneous(tools_, std::move(name), std::move(tool));
    return true;
}

std::shared_ptr<agentxx::tools::XXToolBase> ToolRegistry::unregisterTool(std::string_view name) {
    auto it = findEntry(name);
    if (it == tools_.end()) {
        return nullptr;
    }
    auto tool = std::move(it->second);
    // 缓存键是登记时的名字, 先按它清掉再移除登记项
    dynamicSchemaCache_.erase(it->first);
    tools_.erase(it);
    return tool;
}

std::shared_ptr<agentxx::tools::XXToolBase> ToolRegistry::find(std::string_view name) const {
    auto it = findEntry(name);
    if (it == tools_.end() || !nameAllowed(it->first)) {
        return nullptr;
    }
    return it->second;
}

bool ToolRegistry::contains(std::string_view name) const {
    auto it = findEntry(name);
    return it != tools_.end() && nameAllowed(it->first);
}

ToolRegistry::ToolMap::const_iterator ToolRegistry::findEntry(std::string_view name) const {
    return agentxx::util::findByNameIgnoreCase(tools_, name);
}

ToolRegistry::SchemaMap::const_iterator
    ToolRegistry::findSchemaEntry(std::string_view name) const {
    return agentxx::util::findByNameIgnoreCase(staticToolSchemas_, name);
}

void ToolRegistry::appendDefinitions(std::vector<neograph::ChatTool>& defs) const {
    defs.reserve(defs.size() + tools_.size());
    for (const auto& [name, tool] : tools_) {
        if (!nameAllowed(name)) {
            continue;
        }
        defs.push_back(tool->get_definition());
    }
}

size_t ToolRegistry::size() const {
    return tools_.size();
}

std::vector<std::string> ToolRegistry::names() const {
    std::vector<std::string> out;
    out.reserve(tools_.size());
    for (const auto& [name, tool] : tools_) {
        (void)tool;
        if (!nameAllowed(name)) {
            continue;
        }
        out.push_back(name);
    }
    return out;
}

void ToolRegistry::setNameFilter(std::optional<std::vector<std::string>> names) {
    nameFilter_ = std::move(names);
}

bool ToolRegistry::nameAllowed(std::string_view name) const {
    if (!nameFilter_.has_value()) {
        return true;
    }
    const auto& filter = *nameFilter_;
    return std::find(filter.begin(), filter.end(), name) != filter.end();
}

void ToolRegistry::setStaticToolNames(std::vector<std::string> names) {
    staticToolNames_ = std::move(names);
}

void ToolRegistry::setStaticToolSchemas(
    std::vector<std::pair<std::string, utilxx_base::Json>> schemas
) {
    staticToolSchemas_.clear();
    for (auto& [name, parameters] : schemas) {
        if (name.empty()) {
            continue;
        }
        utilxx_base::insertHeterogeneous(
            staticToolSchemas_,
            std::move(name),
            std::move(parameters)
        );
    }
}

bool ToolRegistry::parametersOf(std::string_view name, utilxx_base::Json& out) const {
    if (name.empty()) {
        return false;
    }
    if (auto it = findSchemaEntry(name); it != staticToolSchemas_.end()) {
        out = it->second;
        return true;
    }
    auto tool = find(name);
    if (!tool) {
        return false;
    }
    // 缓存键用工具自己的名字: 查询名的大小写可能与登记时不同
    const auto canonical = tool->get_name();
    if (auto it = dynamicSchemaCache_.find(canonical); it != dynamicSchemaCache_.end()) {
        out = it->second;
        return true;
    }
    // 插件工具: 定义里的 parameters 是图边界类型 (neograph::json), 转成业务 Json 后缓存
    auto params = agentxx::util::fromNeographJson(tool->get_definition().parameters);
    if (!params.is_object()) {
        params = utilxx_base::Json::object();
    }
    out = params;
    utilxx_base::insertHeterogeneous(dynamicSchemaCache_, canonical, std::move(params));
    return true;
}

} // namespace plugin
} // namespace agentxx
