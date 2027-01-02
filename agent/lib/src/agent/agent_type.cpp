#include "agentxx/agent/agent_type.h"

#include "agentxx/event/naming.h"
#include "fmt/format.h"
#include <utility>

namespace agentxx {
namespace agent {

namespace {

/// 内置默认模板的说明 (出现在 `agent_type` 参数的 enum 描述里)
constexpr std::string_view kDefaultAgentTypeDepict
    = "Independent agent session with its own message context.";

} // namespace

bool validateAgentTypeName(std::string_view name, bool fromPlugin, std::string* err) {
    if (!events::naming::validateNameSyntax(name, err)) {
        return false;
    }
    if (fromPlugin) {
        // 只要求 `plugin.` 根, 不限定第二段是本插件名
        if (events::naming::isPluginTopic(name)) {
            return true;
        }
        if (err) {
            *err = "plugin agent type name must be inside `plugin.<segment>.<name>` "
                   "(the framework does not add the prefix for you)";
        }
        return false;
    }
    if (name.size() > events::naming::kBuiltinRoot.size()
        && name.starts_with(events::naming::kBuiltinRoot)) {
        return true;
    }
    if (err) {
        *err = "built-in agent type name must be `agentxx.<name>`";
    }
    return false;
}

AgentTypeRegistry::AgentTypeRegistry() {
    AgentTypeSpec builtin;
    builtin.name   = std::string{kDefaultAgentType};
    builtin.depict = std::string{kDefaultAgentTypeDepict};
    types_.emplace(builtin.name, std::move(builtin));
}

bool AgentTypeRegistry::registerType(AgentTypeSpec spec, std::string* err) {
    if (!validateAgentTypeName(spec.name, !spec.owner.empty(), err)) {
        return false;
    }
    if (types_.find(spec.name) != types_.end()) {
        if (err) {
            *err = fmt::format("agent type `{}` is already registered", spec.name);
        }
        return false;
    }
    auto name = spec.name;
    types_.emplace(std::move(name), std::move(spec));
    return true;
}

bool AgentTypeRegistry::unregisterType(
    std::string_view name,
    std::string_view owner,
    std::string*     err
) {
    auto it = types_.find(name);
    if (it == types_.end()) {
        if (err) {
            *err = fmt::format("agent type `{}` is not registered", name);
        }
        return false;
    }
    if (it->second.owner != owner) {
        if (err) {
            *err = fmt::format(
                "agent type `{}` belongs to `{}`",
                name,
                it->second.owner.empty() ? std::string_view{"built-in"} : it->second.owner
            );
        }
        return false;
    }
    types_.erase(it);
    return true;
}

const AgentTypeSpec* AgentTypeRegistry::find(std::string_view name) const {
    auto it = types_.find(name);
    return it == types_.end() ? nullptr : &it->second;
}

std::vector<AgentTypeSpec> AgentTypeRegistry::list() const {
    std::vector<AgentTypeSpec> out;
    out.reserve(types_.size());
    for (const auto& item : types_) {
        out.push_back(item.second);
    }
    return out;
}

std::vector<std::string> AgentTypeRegistry::names() const {
    std::vector<std::string> out;
    out.reserve(types_.size());
    for (const auto& item : types_) {
        out.push_back(item.first);
    }
    return out;
}

std::string AgentTypeRegistry::depicts() const {
    std::string out;
    for (const auto& item : types_) {
        out += fmt::format("`{}`: {}\n", item.first, item.second.depict);
    }
    return out;
}

size_t AgentTypeRegistry::removeByOwner(std::string_view owner) {
    if (owner.empty()) {
        return 0;
    }
    size_t removed = 0;
    for (auto it = types_.begin(); it != types_.end();) {
        if (it->second.owner == owner) {
            it = types_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

size_t AgentTypeRegistry::size() const {
    return types_.size();
}

} // namespace agent
} // namespace agentxx
