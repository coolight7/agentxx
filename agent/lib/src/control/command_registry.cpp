#include "agentxx/control/command_registry.h"

#include "agentxx/control/constants.h"
#include <algorithm>
#include <cctype>
#include <mutex>

namespace agentxx {
namespace control {

namespace {

bool isLowerAlnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

} // namespace

bool CommandRegistry::isValidCommandName(std::string_view name) {
    if (name.empty() || name.size() > kCommandNameMaxLength) {
        return false;
    }
    if (!(name.front() >= 'a' && name.front() <= 'z')) {
        return false;
    }
    for (char c : name) {
        if (!isLowerAlnum(c) && c != '_' && c != '.') {
            return false;
        }
    }
    return true;
}

bool CommandRegistry::isValidPluginShortName(std::string_view shortName) {
    if (shortName.empty() || shortName.starts_with("plugin.")) {
        return false;
    }
    for (char c : shortName) {
        if (!isLowerAlnum(c) && c != '_' && c != '.') {
            return false;
        }
    }
    // 短名不能以 `.` 开头或结尾 (拼成全名后会出现连续点或空段)
    return shortName.front() != '.' && shortName.back() != '.';
}

bool CommandRegistry::add(CommandSpec spec, std::string* error) {
    auto fail = [&](std::string reason) {
        if (error != nullptr) {
            *error = std::move(reason);
        }
        return false;
    };
    if (!isValidCommandName(spec.name)) {
        return fail("命令名不合法: 只允许小写字母、数字、下划线、点, 且以字母开头");
    }
    if (!spec.handler) {
        return fail("命令缺少处理函数");
    }
    std::unique_lock lock{mutex_};
    if (commands_.contains(spec.name)) {
        return fail("命令已存在: " + spec.name);
    }
    const std::string name = spec.name;
    commands_.emplace(name, std::make_shared<CommandSpec>(std::move(spec)));
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

bool CommandRegistry::remove(std::string_view name) {
    std::unique_lock lock{mutex_};
    return commands_.erase(std::string{name}) > 0;
}

size_t CommandRegistry::removeBySource(std::string_view source) {
    std::unique_lock lock{mutex_};
    size_t           removed = 0;
    for (auto it = commands_.begin(); it != commands_.end();) {
        if (it->second->source == source) {
            it = commands_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

std::shared_ptr<const CommandSpec> CommandRegistry::find(std::string_view name) const {
    std::shared_lock lock{mutex_};
    auto             it = commands_.find(std::string{name});
    return it == commands_.end() ? nullptr : it->second;
}

utilxx_base::Json CommandRegistry::describeAll() const {
    std::shared_lock lock{mutex_};
    utilxx_base::Json out = utilxx_base::Json::array();
    for (const auto& [name, spec] : commands_) {
        (void)name;
        out.push_back(spec->describe());
    }
    return out;
}

std::vector<std::string> CommandRegistry::names() const {
    std::shared_lock lock{mutex_};
    std::vector<std::string> out;
    out.reserve(commands_.size());
    for (const auto& [name, spec] : commands_) {
        (void)spec;
        out.push_back(name);
    }
    return out;
}

size_t CommandRegistry::size() const {
    std::shared_lock lock{mutex_};
    return commands_.size();
}

} // namespace control
} // namespace agentxx
