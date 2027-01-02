/// 插件挂载: 提示词贡献的实现 (agentxx.agent.prompt)
///
/// 插件对提示词的修改记录为 (owner, key, sequence, value) 贡献, 有效值 = 首次贡献前
/// 的基础值 ⊕ 按 sequence 顺序的全部存活贡献; 主程序之外改过的值在下次合成时成为新基础。
#include "agentxx/plugin/plugin_mount.h"
#include "agentxx/plugin/plugin_manager.h"

#include "agentxx/agent/context.h"
#include "agentxx/agent/prompt.h"
#include "agentxx/plugin/plugin_framework.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

namespace agentxx {
namespace plugin {

std::string PluginMount::getPromptJson() {
    auto c = agent_.lock();
    if (!c || !c->agentConfig) {
        return {};
    }
    return c->agentConfig->prompt.toJson().dump();
}

namespace {

/// prompt 贡献模型内部工具（见 [PluginMount::PromptKeyState]）。
///
/// 键名约定：
/// - `system`          -> agentConfig->prompt.systemPrompt
/// - `append:<key>`    -> appendSystemPrompts[key]
/// - `tool:<toolName>` -> toolPrompt[toolName]（结构化值：depict + args）
std::string promptSystemKey() {
    return "system";
}

std::string promptAppendKey(const std::string& key) {
    return "append:" + key;
}

std::string promptToolKey(const std::string& toolName) {
    return "tool:" + toolName;
}

/// 读取键当前值（`nullopt` = 键不存在）。
std::optional<PluginMount::PromptValue>
    readPromptKey(const agentxx::agent::AgentPrompt& prompt, const std::string& key) {
    PluginMount::PromptValue value;
    if (key == promptSystemKey()) {
        // systemPrompt 始终存在（空串表示没有系统提示词）。
        value.isTool = false;
        value.text   = prompt.systemPrompt;
        return value;
    }
    if (key.size() > 7 && key.compare(0, 7, "append:") == 0) {
        const std::string name = key.substr(7);
        auto              it   = prompt.appendSystemPrompts.find(name);
        if (it == prompt.appendSystemPrompts.end()) {
            return std::nullopt;
        }
        value.isTool = false;
        value.text   = it->second;
        return value;
    }
    if (key.size() > 5 && key.compare(0, 5, "tool:") == 0) {
        const std::string name = key.substr(5);
        auto              it   = prompt.toolPrompt.find(name);
        if (it == prompt.toolPrompt.end()) {
            return std::nullopt;
        }
        value.isTool = true;
        value.tool   = it->second;
        return value;
    }
    return std::nullopt;
}

/// 写入键值（`nullopt` = 删除该键；systemPrompt 视为写空串）。
void writePromptKey(
    agentxx::agent::AgentPrompt&                     prompt,
    const std::string&                               key,
    const std::optional<PluginMount::PromptValue>& value
) {
    if (key == promptSystemKey()) {
        prompt.systemPrompt = (value && !value->isTool) ? value->text : std::string{};
        return;
    }
    if (key.size() > 7 && key.compare(0, 7, "append:") == 0) {
        const std::string name = key.substr(7);
        if (value && !value->isTool) {
            prompt.appendSystemPrompts[name] = value->text;
        } else {
            prompt.appendSystemPrompts.erase(name);
        }
        return;
    }
    if (key.size() > 5 && key.compare(0, 5, "tool:") == 0) {
        const std::string name = key.substr(5);
        if (value && value->isTool && value->tool.has_value()) {
            prompt.toolPrompt[name] = *value->tool;
        } else {
            prompt.toolPrompt.erase(name);
        }
    }
}

/// 两次取值是否相同（用于发现"主程序之外"的修改并 rebase 基础值）。
bool samePromptValue(
    const std::optional<PluginMount::PromptValue>& a,
    const std::optional<PluginMount::PromptValue>& b
) {
    if (a.has_value() != b.has_value()) {
        return false;
    }
    if (!a) {
        return true;
    }
    if (a->isTool != b->isTool) {
        return false;
    }
    if (a->isTool) {
        if (a->tool.has_value() != b->tool.has_value()) {
            return false;
        }
        if (!a->tool) {
            return true;
        }
        return a->tool->depict == b->tool->depict && a->tool->args == b->tool->args;
    }
    return a->text == b->text;
}

/// 把 toolPrompt JSON 子对象合并到已有值上（与 AgentPrompt::mergeFromJson 的
/// 部分覆盖语义一致：只覆盖出现的 depict/args 子字段）。
PluginMount::PromptValue mergeToolPromptValue(
    const std::optional<PluginMount::PromptValue>& current,
    const utilxx_base::Json&                         spec
) {
    PluginMount::PromptValue value;
    value.isTool = true;
    agentxx::agent::ToolPrompt tool;
    if (current && current->isTool && current->tool.has_value()) {
        tool = *current->tool;
    }
    if (spec.is_object()) {
        if (spec.contains("depict") && spec["depict"].is_string()) {
            tool.depict = spec["depict"].get<std::string>();
        }
        if (spec.contains("args") && spec["args"].is_object()) {
            for (const auto& [argName, argValue] : spec["args"].items()) {
                if (argValue.is_string()) {
                    tool.args[std::string{argName}] = argValue.get<std::string>();
                }
            }
        }
    }
    value.tool = std::move(tool);
    return value;
}

} // namespace

/// 重新合成单个 prompt 键的有效值：
///   基础值（首次贡献前；被外部修改时 rebase）⊕ 按 sequence 顺序的全部存活贡献
void PluginMount::recomposePromptKey(const std::string& key) {
    auto c = agent_.lock();
    if (!c || !c->agentConfig) {
        return;
    }
    auto&      prompt  = c->agentConfig->prompt;
    auto&      state   = promptKeys_[key];
    const auto current = readPromptKey(prompt, key);

    if (!state.base.has_value() && state.contributions.empty() && !state.applied.has_value()) {
        // 首次接触该键：记录基础值
        state.base = current;
    } else if (!samePromptValue(current, state.applied)) {
        // 主程序之外（用户或其他代码）改过：以当前值为新基础，贡献在其上重新应用
        state.base = current;
    }

    std::vector<std::pair<uint64_t, const PromptValue*>> ordered;
    ordered.reserve(state.contributions.size());
    for (const auto& [owner, entry] : state.contributions) {
        (void)owner;
        ordered.emplace_back(entry.first, &entry.second);
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });

    std::optional<PromptValue> effective = state.base;
    for (const auto& [sequence, value] : ordered) {
        (void)sequence;
        effective = *value;
    }
    writePromptKey(prompt, key, effective);
    state.applied = effective;
}

void PluginMount::removePromptContributions(std::string_view owner) {
    const std::string        ownerName{owner};
    std::vector<std::string> touched;
    for (auto& [key, state] : promptKeys_) {
        if (state.contributions.erase(ownerName) > 0) {
            touched.push_back(key);
        }
    }
    for (const auto& key : touched) {
        recomposePromptKey(key);
    }
}

int PluginMount::setPromptJson(PluginInstance* inst, PluginxxStringView prompt_json) {
    if (!inst || agentxx::plugin::PluginStringView::empty(&prompt_json)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (!acceptsRegistration(inst)) {
        XX_LOGW("Plugin `{}` setPromptJson rejected: instance is closing or disabled", inst->name);
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto c = agent_.lock();
    if (!c || !c->agentConfig) {
        return AGENTXX_RESULT_ERROR_STATE;
    }
    try {
        auto j = utilxx_base::Json::parse(
            std::string_view{prompt_json.data, static_cast<size_t>(prompt_json.size)}
        );
        if (!j.is_object()) {
            return AGENTXX_RESULT_ERROR_JSON;
        }

        // 附加段的键由插件写: 只接受 `plugin.` 开头, 内置段 (`agentxx.*`) 归主程序写
        // - 先整体检查再登记, 返回错误时不会已经写进去一部分贡献
        if (j.contains("appendSystemPrompts") && j["appendSystemPrompts"].is_object()) {
            for (const auto& [key, value] : j["appendSystemPrompts"].items()) {
                if (!value.is_string()) {
                    continue;
                }
                if (!agentxx::agent::AgentPrompt::isPluginSectionKey(key)) {
                    XX_LOGW(
                        "Plugin `{}` setPromptJson rejected: appendSystemPrompts key `{}` must "
                        "start with `{}`",
                        inst->name,
                        std::string{key},
                        agentxx::agent::AgentPrompt::kPluginSectionPrefix
                    );
                    return AGENTXX_RESULT_ERROR_ARG;
                }
            }
        }

        std::vector<std::string> touched;
        /// 记录/更新本 owner 对某个键的贡献，并登记待重新合成。
        auto record = [&](const std::string& key, PromptValue value) {
            auto& state                     = promptKeys_[key];
            state.contributions[inst->name] = {++promptSequence_, std::move(value)};
            touched.push_back(key);
        };

        if (j.contains("systemPrompt") && j["systemPrompt"].is_string()) {
            PromptValue value;
            value.isTool = false;
            value.text   = j["systemPrompt"].get<std::string>();
            record(promptSystemKey(), std::move(value));
        }
        if (j.contains("appendSystemPrompts") && j["appendSystemPrompts"].is_object()) {
            for (const auto& [key, value] : j["appendSystemPrompts"].items()) {
                if (!value.is_string()) {
                    continue;
                }
                PromptValue contribution;
                contribution.isTool = false;
                contribution.text   = value.get<std::string>();
                record(promptAppendKey(std::string{key}), std::move(contribution));
            }
        }
        if (j.contains("toolPrompt") && j["toolPrompt"].is_object()) {
            for (const auto& [toolName, spec] : j["toolPrompt"].items()) {
                if (!spec.is_object()) {
                    continue;
                }
                const std::string key = promptToolKey(std::string{toolName});
                // 与 mergeFromJson 一致：在"当前有效值"上做部分覆盖
                record(key, mergeToolPromptValue(readPromptKey(c->agentConfig->prompt, key), spec));
            }
        }

        for (const auto& key : touched) {
            recomposePromptKey(key);
        }
        extensionNoteRegistration(inst);
        return AGENTXX_RESULT_OK;
    } catch (...) {
        return AGENTXX_RESULT_ERROR_JSON;
    }
}

} // namespace plugin
} // namespace agentxx
