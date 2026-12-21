#include "agentxx-client/config_loader.h"
#include "config_loader_sections.h"
#include "config_loader_yaml.h"

#include "agentxx/agent/config_static.h"
#include "agentxx/agent/conversation_types.h"
#include "agentxx/util/exception.h"
#include "utilxx_base/container_util.h"
#include "utilxx_base/env.h"
#include "utilxx_base/string_util.h"
#include "yaml-cpp/yaml.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <vector>

namespace agentxx {
namespace client {

using namespace agentxx::client::cfg_detail;

// ---------------------------------------------------------------------------
// .env 加载
// ---------------------------------------------------------------------------

std::map<std::string, std::string> loadDotEnv(std::string_view path) {
    std::map<std::string, std::string> vars;
    auto                               file = openFileForRead(path);
    if (!file.is_open()) {
        return vars;
    }

    std::string line;
    while (std::getline(file, line)) {
        std::string key, value;
        if (!parseEnvLine(line, key, value)) {
            continue;
        }
        // .env 文件变量直接生效 (不查询系统环境变量):
        // 查找顺序为 内置 > --env > .env > 系统环境变量, .env 优先于系统环境变量
        vars[key] = value;
    }
    return vars;
}

std::map<std::string, std::string> loadOverrideEnv(std::string_view path) {
    std::map<std::string, std::string> vars;
    auto                               file = openFileForRead(path);
    if (!file.is_open()) {
        return vars;
    }

    std::string line;
    while (std::getline(file, line)) {
        std::string key, value;
        if (!parseEnvLine(line, key, value)) {
            continue;
        }
        vars[key] = value;
    }
    return vars;
}

std::map<std::string, std::string> loadDotEnv(const std::vector<std::string>& paths) {
    std::map<std::string, std::string> merged;
    for (const auto& p : paths) {
        auto vars = loadDotEnv(p);
        for (const auto& kv : vars) {
            merged[kv.first] = kv.second;
        }
    }
    return merged;
}

// ---------------------------------------------------------------------------
// 程序内置环境变量 (main 启动时注入; yaml ${VAR} 展开时优先解析)
// ---------------------------------------------------------------------------
// 内置变量存储已迁移至 utilxx_base::ApplicationEnv 单例 (全局预设变量, 优先级高于系统环境变量)
// - main 启动时经 setBuiltinEnvVar (= ApplicationEnv::instance().set) 注入 AGENTXX_WORK_DIR /
// AGENTXX_EXEC_DIR
// - 此处保留兼容层, 避免直接暴露 ApplicationEnv 细节给上层调用方

void setBuiltinEnvVar(std::string_view name, std::string value) {
    if (value.empty()) {
        utilxx_base::ApplicationEnv::instance().remove(name);
    } else {
        utilxx_base::ApplicationEnv::instance().set(name, std::move(value));
    }
}

// ---------------------------------------------------------------------------
// ${VAR} resolution
// ---------------------------------------------------------------------------

std::string resolveEnvVars(
    std::string_view                          input,
    const std::map<std::string, std::string>& dotEnvVars,
    const std::map<std::string, std::string>& overrideEnvVars
) {
    std::string result;
    result.reserve(input.size());
    size_t pos = 0;

    while (pos < input.size()) {
        auto start = input.find("${", pos);
        if (start == std::string::npos) {
            result.append(input, pos, std::string::npos);
            break;
        }
        result.append(input, pos, start - pos);

        auto close = input.find('}', start + 2);
        if (close == std::string::npos) {
            result.append(input, start, std::string::npos);
            break;
        }

        std::string varName{input.substr(start + 2, close - start - 2)};
        pos = close + 1;

        // 程序内置环境变量优先 (如 AGENTXX_WORK_DIR: 程序启动后的工作目录)
        // - 内置变量由程序自身定义, 值恒定, 不应被环境变量/.env 覆盖
        if (auto builtinVal = resolveBuiltinEnvVar(varName)) {
            result.append(*builtinVal);
            continue;
        }
        // --env 覆盖式文件变量 (命令行显式指定, 最高优先级)
        auto ovIt = overrideEnvVars.find(varName);
        if (ovIt != overrideEnvVars.end()) {
            result.append(ovIt->second);
            continue;
        }
        // .env 文件变量 (优先于系统环境变量)
        auto dotIt = dotEnvVars.find(varName);
        if (dotIt != dotEnvVars.end()) {
            result.append(dotIt->second);
            continue;
        }
        // 系统环境变量 (经全局单例 ApplicationEnv 统一封装: 预设 -> 系统, Windows 使用 _dupenv_s
        // 消除 C4996)
        if (auto envVal = utilxx_base::ApplicationEnv::instance().get(varName)) {
            result.append(*envVal);
            continue;
        }
        // 均未找到: 保留 ${VAR} 原样
        XX_LOGW("[config] model.key with `${{}}` but not value in .env: {}", varName);
        result.append(input, start, close - start + 1);
    }

    return result;
}

// ---------------------------------------------------------------------------
// YAML 配置加载
// ---------------------------------------------------------------------------

/// 解析 yaml 根节点为应用配置 (单层; 分层合并见 loadYamlConfigLayered)
/// - 各配置段由 config_loader_sections.cpp 的 parse* 函数负责, 这里只按固定顺序调用
static YamlAppConfig parseYamlConfigNode(
    const YAML::Node&                         root,
    const std::map<std::string, std::string>& dotEnvVars,
    const std::map<std::string, std::string>& overrideEnvVars
) {
    YamlAppConfig cfg;

    cfg_sections::parseModelSection(cfg, root, dotEnvVars, overrideEnvVars);
    cfg_sections::parseMcpSection(cfg, root, dotEnvVars, overrideEnvVars);
    cfg_sections::parsePathListSections(cfg, root, dotEnvVars, overrideEnvVars);
    cfg_sections::parseBasicOptions(cfg, root, dotEnvVars, overrideEnvVars);
    // CodeGraph 参数已迁移到插件配置 (yaml `plugin.list` 段 agentxx_codegraph
    // 条目的 args): 主程序不解析其字段语义, 整体原样传递给插件
    cfg_sections::parseServerSection(cfg, root, dotEnvVars, overrideEnvVars);
    cfg_sections::parseEventSection(cfg, root, dotEnvVars, overrideEnvVars);
    cfg_sections::parseSessionSection(cfg, root, dotEnvVars, overrideEnvVars);
    cfg_sections::parseAsyncWorkSection(cfg, root, dotEnvVars, overrideEnvVars);
    cfg_sections::parseDevModeOption(cfg, root, dotEnvVars, overrideEnvVars);
    cfg_sections::parsePermissionSection(cfg, root, dotEnvVars, overrideEnvVars);
    cfg_sections::parsePluginSections(cfg, root, dotEnvVars, overrideEnvVars);

    return cfg;
}

// ---------------------------------------------------------------------------
// 配置段合并 (列表段 `list:` + `overwrite:` 策略)
// ---------------------------------------------------------------------------
// 在 YAML 节点层合并 (而非 YamlAppConfig 结构层) 的原因: 节点层能区分
// "该层未配置此键" 与 "显式配置为默认值", 合并后再统一解析, 结构层的
// 默认值 (如 permissionMode 默认 Ask / enableSubagent 默认 true) 不会
// 误判为 overlay 已配置的值。

/// 列表段合并策略 (段内 `overwrite:` 块)
struct ListMergePolicy {
    bool replace = false;            ///< true: 整段替换 (不继承 base); false: 合并
    std::vector<std::string> remove; ///< 从合并结果中剔除的条目身份串
};

/// 规范化后的列表段读取结果
struct ListSection {
    ListMergePolicy policy;
    YAML::Node      items{YAML::NodeType::Sequence}; ///< 本层条目
    bool            present = false;                 ///< 本段在本层是否存在
};

/// 读取 `overwrite` 策略块 (非法写法记警告并回退默认: merge + 不删除)
static ListMergePolicy
    readListMergePolicy(const YAML::Node& overwriteNode, std::string_view sectionPath) {
    ListMergePolicy policy;
    if (!isNodePresent(overwriteNode)) {
        return policy;
    }
    if (!overwriteNode.IsMap()) {
        XX_LOGW(
            "[Config] Warning: `{}.overwrite` must be a map (`mode`/`remove`), ignored",
            sectionPath
        );
        return policy;
    }
    const auto modeNode = mapChild(overwriteNode, kSectionModeKey);
    if (isNodePresent(modeNode)) {
        auto mode = nodeScalarText(modeNode);
        if (mode == "replace") {
            policy.replace = true;
        } else if (mode == "merge" || mode.empty()) {
            policy.replace = false;
        } else {
            XX_LOGW(
                "[Config] Warning: unknown `{}.overwrite.mode` '{}', fallback to merge",
                sectionPath,
                mode
            );
        }
    }
    const auto removeNode = mapChild(overwriteNode, kSectionRemoveKey);
    if (isNodePresent(removeNode)) {
        if (!removeNode.IsSequence()) {
            XX_LOGW("[Config] Warning: `{}.overwrite.remove` must be a list, ignored", sectionPath);
        } else {
            for (const auto& item : removeNode) {
                auto text = nodeScalarText(item);
                if (!text.empty()) {
                    policy.remove.push_back(std::move(text));
                }
            }
        }
    }
    return policy;
}

/// 读取列表段 (段值必须是映射: `list:` 条目 + 可选 `overwrite:` 策略)
/// - 旧写法 (段值直接是列表, 如 `skill: [a, b]`) 与标量写法 (如 `skill: ""`)
///   已不再支持: 记警告并忽略该段
/// - `extraAllowedKeys`: 该段额外允许的键 (如 model 段的 `use`)
static ListSection readListSection(
    const YAML::Node&                    sectionNode,
    std::string_view                     sectionPath,
    const std::vector<std::string_view>& extraAllowedKeys = {}
) {
    ListSection section;
    if (!isNodePresent(sectionNode)) {
        return section;
    }
    if (!sectionNode.IsMap()) {
        XX_LOGW(
            "[Config] Warning: `{}` must be a map with `list:` (`overwrite:` optional); "
            "the plain list / scalar form is no longer supported, section ignored",
            sectionPath
        );
        return section;
    }
    section.present = true;
    section.policy  = readListMergePolicy(mapChild(sectionNode, kSectionOverwriteKey), sectionPath);

    // 未识别的键记警告 (帮助发现拼写错误, 如 `lis:`)
    for (const auto& kv : sectionNode) {
        auto key = nodeScalarText(kv.first);
        if (key == kSectionItemsKey || key == kSectionOverwriteKey) {
            continue;
        }
        bool allowed = false;
        for (const auto& extra : extraAllowedKeys) {
            if (key == extra) {
                allowed = true;
                break;
            }
        }
        if (!allowed) {
            XX_LOGW("[Config] Warning: unknown key `{}.{}`, ignored", sectionPath, key);
        }
    }

    const auto itemsNode = mapChild(sectionNode, kSectionItemsKey);
    if (!isNodePresent(itemsNode)) {
        section.items = YAML::Node{YAML::NodeType::Sequence};
    } else if (itemsNode.IsSequence()) {
        section.items = itemsNode;
    } else {
        XX_LOGW("[Config] Warning: `{}.list` must be a list, treated as empty", sectionPath);
        section.items = YAML::Node{YAML::NodeType::Sequence};
    }
    return section;
}

/// 条目的身份标识串 (按键归并用): 第一个非空身份字段的值;
/// `builtinNameFallback` 时 `name` 视为 `builtin://<name>` (插件条目简写)
/// - 非映射条目 (如列表里的数字) 无法归并, 返回空串
static std::string nodeEntryId(
    const YAML::Node&               entry,
    const std::vector<std::string>& idKeys,
    bool                            builtinNameFallback
) {
    if (!entry.IsMap() || idKeys.empty()) {
        return {};
    }
    for (const auto& idKey : idKeys) {
        auto id = nodeScalarText(mapChild(entry, idKey));
        if (!id.empty()) {
            return id;
        }
    }
    if (builtinNameFallback) {
        auto name = nodeScalarText(mapChild(entry, "name"));
        if (!name.empty()) {
            return std::string{"builtin://"} + name;
        }
    }
    return {};
}

/// 条目的身份候选串 (用于 `overwrite.remove` 匹配): 标量条目取文本本身,
/// 映射条目取各身份字段值 (插件另接受 `builtin://<name>` 写法)
static std::vector<std::string> itemIdentities(
    const YAML::Node&               item,
    const std::vector<std::string>& idKeys,
    bool                            builtinNameFallback
) {
    std::vector<std::string> ids;
    if (item.IsScalar()) {
        ids.push_back(nodeScalarText(item));
        return ids;
    }
    if (!item.IsMap()) {
        return ids;
    }
    for (const auto& idKey : idKeys) {
        auto v = nodeScalarText(mapChild(item, idKey));
        if (!v.empty()) {
            ids.push_back(std::move(v));
        }
    }
    if (builtinNameFallback) {
        auto name = nodeScalarText(mapChild(item, "name"));
        if (!name.empty()) {
            // 插件条目: name 与 `builtin://<name>` 写法都能匹配到该条目
            ids.push_back(name);
            ids.push_back(std::string{"builtin://"} + name);
        }
    }
    return ids;
}

/// 通用节点合并 (标量/映射/列表): 映射逐键递归合并 (同键 overlay 覆盖),
/// 列表与标量整体覆盖
static YAML::Node mergeGenericNode(const YAML::Node& base, const YAML::Node& overlay) {
    if (!isNodePresent(overlay)) {
        return base;
    }
    if (!isNodePresent(base)) {
        return overlay;
    }
    if (base.IsMap() && overlay.IsMap()) {
        YAML::Node out{YAML::NodeType::Map};
        for (const auto& kv : base) {
            out[kv.first.as<std::string>()] = kv.second;
        }
        for (const auto& kv : overlay) {
            auto k = kv.first.as<std::string>();
            if (isNodePresent(out[k])) {
                out[k] = mergeGenericNode(out[k], kv.second);
            } else {
                out[k] = kv.second;
            }
        }
        return out;
    }
    return overlay;
}

/// 追加合并路径列表: base 项在前, overlay 中未出现过的项按原顺序追加在后
/// (按原始文本去重, 不展开 `${VAR}`)
static YAML::Node mergePathList(const YAML::Node& base, const YAML::Node& overlay) {
    YAML::Node               out{YAML::NodeType::Sequence};
    std::vector<std::string> seen;
    auto                     append = [&](const YAML::Node& item) {
        auto fp = nodeFingerprint(item);
        if (std::find(seen.begin(), seen.end(), fp) != seen.end()) {
            return;
        }
        seen.push_back(std::move(fp));
        out.push_back(item);
    };
    for (const auto& item : base) {
        append(item);
    }
    for (const auto& item : overlay) {
        append(item);
    }
    return out;
}

/// 按键归并列表: base 条目在前 (同键条目与 overlay 条目递归合并),
/// overlay 中未被取用的条目按原顺序追加在后
/// - 无标识的条目 (非映射/身份字段为空) 不参与归并, 各自保留原样
/// - overlay 自身出现重复键时全部保留 (与单层解析行为一致)
static YAML::Node mergeKeyedSequence(
    const YAML::Node&               base,
    const YAML::Node&               overlay,
    const std::vector<std::string>& idKeys,
    bool                            builtinNameFallback
) {
    std::vector<YAML::Node>  overlayItems;
    std::vector<std::string> overlayIds;
    std::vector<bool>        consumed;
    overlayItems.reserve(overlay.size());
    for (const auto& item : overlay) {
        overlayItems.push_back(item);
        overlayIds.push_back(nodeEntryId(item, idKeys, builtinNameFallback));
        consumed.push_back(false);
    }

    YAML::Node out{YAML::NodeType::Sequence};
    for (const auto& baseItem : base) {
        auto   bid = nodeEntryId(baseItem, idKeys, builtinNameFallback);
        size_t hit = overlayItems.size();
        if (!bid.empty()) {
            for (size_t i = 0; i < overlayItems.size(); ++i) {
                if (!consumed[i] && overlayIds[i] == bid) {
                    hit = i;
                    break;
                }
            }
        }
        if (hit == overlayItems.size()) {
            // overlay 无同键条目 (或无标识条目): 保留 base 条目
            out.push_back(baseItem);
            continue;
        }
        consumed[hit] = true;
        out.push_back(mergeGenericNode(baseItem, overlayItems[hit]));
    }
    for (size_t i = 0; i < overlayItems.size(); ++i) {
        if (!consumed[i]) {
            out.push_back(overlayItems[i]);
        }
    }
    return out;
}

/// 合并两个列表段的条目 (base 为底, overlay 覆盖) 并应用 overlay 的删除列表
/// - overlay 策略 `replace`: 只用 overlay 条目 (不继承 base)
/// - 否则按键归并 (idKeys 非空) 或追加去重 (idKeys 为空)
/// - `remove` 在两种模式下都从最终结果中剔除匹配项, 未匹配到的记警告
static YAML::Node mergeListSection(
    const ListSection&              base,
    const ListSection&              overlay,
    const std::vector<std::string>& idKeys,
    bool                            builtinNameFallback,
    std::string_view                sectionPath
) {
    YAML::Node merged{YAML::NodeType::Sequence};
    if (overlay.policy.replace) {
        for (const auto& item : overlay.items) {
            merged.push_back(item);
        }
        if (base.present && base.items.size() > 0) {
            XX_LOGI(
                "[Config] section `{}`: overwrite.mode=replace, {} inherited item(s) ignored",
                sectionPath,
                base.items.size()
            );
        }
    } else if (idKeys.empty()) {
        merged = mergePathList(base.items, overlay.items);
    } else {
        merged = mergeKeyedSequence(base.items, overlay.items, idKeys, builtinNameFallback);
    }

    const auto& remove = overlay.policy.remove;
    if (remove.empty()) {
        return merged;
    }

    YAML::Node        out{YAML::NodeType::Sequence};
    std::vector<bool> matched(remove.size(), false);
    for (const auto& item : merged) {
        auto   ids = itemIdentities(item, idKeys, builtinNameFallback);
        size_t hit = remove.size();
        for (size_t i = 0; i < remove.size() && hit == remove.size(); ++i) {
            for (const auto& id : ids) {
                if (id == remove[i]) {
                    hit = i;
                    break;
                }
            }
        }
        if (hit == remove.size()) {
            out.push_back(item);
            continue;
        }
        matched[hit] = true;
    }
    for (size_t i = 0; i < matched.size(); ++i) {
        if (!matched[i]) {
            XX_LOGW(
                "[Config] Warning: `{}.overwrite.remove` entry '{}' matched nothing",
                sectionPath,
                remove[i]
            );
        }
    }
    XX_LOGI(
        "[Config] section `{}`: remove applied, {} item(s) removed",
        sectionPath,
        merged.size() - out.size()
    );
    return out;
}

/// 列表段的合并 (返回规范化节点 `{list: [...]}`; 两层均无该段时返回空节点)
static YAML::Node mergeListSectionNode(
    const YAML::Node&                    baseSection,
    const YAML::Node&                    overlaySection,
    const std::vector<std::string>&      idKeys,
    bool                                 builtinNameFallback,
    std::string_view                     sectionPath,
    const std::vector<std::string_view>& extraAllowedKeys = {}
) {
    auto base    = readListSection(baseSection, sectionPath, extraAllowedKeys);
    auto overlay = readListSection(overlaySection, sectionPath, extraAllowedKeys);
    if (!base.present && !overlay.present) {
        return YAML::Node{};
    }
    YAML::Node out{YAML::NodeType::Map};
    out[std::string{kSectionItemsKey}]
        = mergeListSection(base, overlay, idKeys, builtinNameFallback, sectionPath);
    return out;
}

/// `model` 段合并: `list` 为模型列表 (按 `name` 归并), `use` 为各用途模型名 (逐键合并)
static YAML::Node
    mergeModelSection(const YAML::Node& baseSection, const YAML::Node& overlaySection) {
    const std::vector<std::string_view> extraAllowed{kSectionUseKey};
    auto                                base = readListSection(baseSection, "model", extraAllowed);
    auto       overlay    = readListSection(overlaySection, "model", extraAllowed);
    const auto baseUse    = mapChild(baseSection, kSectionUseKey);
    const auto overlayUse = mapChild(overlaySection, kSectionUseKey);
    if (!base.present && !overlay.present && !isNodePresent(baseUse)
        && !isNodePresent(overlayUse)) {
        return YAML::Node{};
    }
    YAML::Node out{YAML::NodeType::Map};
    if (base.present || overlay.present) {
        out[std::string{kSectionItemsKey}]
            = mergeListSection(base, overlay, {"name"}, false, "model");
    }
    auto use = mergeGenericNode(baseUse, overlayUse);
    if (isNodePresent(use)) {
        out[std::string{kSectionUseKey}] = use;
    }
    return out;
}

/// `permission` 段合并: `whitelist`/`blacklist` 走列表段规则, 其余键逐键合并
static YAML::Node
    mergePermissionSection(const YAML::Node& baseSection, const YAML::Node& overlaySection) {
    if (!isNodePresent(baseSection) && !isNodePresent(overlaySection)) {
        return YAML::Node{};
    }
    std::vector<std::string> keys;
    auto                     collectKeys = [&keys](const YAML::Node& node) {
        if (!isNodePresent(node) || !node.IsMap()) {
            return;
        }
        for (const auto& kv : node) {
            auto k = nodeScalarText(kv.first);
            if (!k.empty() && std::find(keys.begin(), keys.end(), k) == keys.end()) {
                keys.push_back(std::move(k));
            }
        }
    };
    collectKeys(baseSection);
    collectKeys(overlaySection);

    YAML::Node out{YAML::NodeType::Map};
    for (const auto& key : keys) {
        const auto baseChild    = mapChild(baseSection, key);
        const auto overlayChild = mapChild(overlaySection, key);
        YAML::Node merged;
        if (key == "whitelist" || key == "blacklist") {
            merged = mergeListSectionNode(
                baseChild,
                overlayChild,
                {},
                false,
                std::string{"permission."} + key
            );
        } else {
            merged = mergeGenericNode(baseChild, overlayChild);
        }
        if (isNodePresent(merged)) {
            out[key] = merged;
        }
    }
    return out;
}

/// 顶层配置段是否仍是受支持的键 (旧键 models/plugins/use_model 已删除)
static bool isKnownTopLevelKey(std::string_view key) {
    static constexpr std::string_view kKnown[] = {
        "model",      "plugin", "mcp",        "skill",  "memory",
        "permission", "data_dir", "work_dir", "language", "subagent",
        "worktree",   "server", "event",      "session", "async_work",
        "dev_mode",
    };
    for (const auto known : kKnown) {
        if (key == known) {
            return true;
        }
    }
    return false;
}

/// 顶层键合并分派 (base 为底, overlay 覆盖)
static YAML::Node
    mergeTopLevelNode(std::string_view key, const YAML::Node& base, const YAML::Node& overlay) {
    if (key == "model") {
        return mergeModelSection(base, overlay);
    }
    if (key == "plugin") {
        // 列表段 (`list`) + 挂载策略 (`mount`) / 工作池线程数: 后两者按通用规则逐键合并
        auto merged = mergeListSectionNode(
            base,
            overlay,
            {"path"},
            true,
            "plugin",
            {"mount", "thread_pool_workers"}
        );
        if (!merged.IsMap()) {
            merged = YAML::Node{YAML::NodeType::Map};
        }
        const auto mergedMount
            = mergeGenericNode(mapChild(base, "mount"), mapChild(overlay, "mount"));
        if (isNodePresent(mergedMount)) {
            merged["mount"] = mergedMount;
        }
        const auto mergedWorkers = mergeGenericNode(
            mapChild(base, "thread_pool_workers"),
            mapChild(overlay, "thread_pool_workers")
        );
        if (isNodePresent(mergedWorkers)) {
            merged["thread_pool_workers"] = mergedWorkers;
        }
        return merged;
    }
    if (key == "mcp") {
        return mergeListSectionNode(base, overlay, {"namespace"}, false, "mcp");
    }
    if (key == "skill") {
        return mergeListSectionNode(base, overlay, {}, false, "skill");
    }
    if (key == "memory") {
        return mergeListSectionNode(base, overlay, {}, false, "memory");
    }
    if (key == "permission") {
        return mergePermissionSection(base, overlay);
    }
    return mergeGenericNode(base, overlay);
}

/// 合并两个配置文件的根节点 (base 为底, overlay 覆盖), 输出规范化节点
/// - 列表段统一为 `{list: [...]}` (model 段另含 `use`), `overwrite` 策略不再保留
/// - 未识别的顶层键按通用规则合并 (标量覆盖 / 映射逐键合并 / 列表覆盖)
static YAML::Node mergeConfigRoots(const YAML::Node& base, const YAML::Node& overlay) {
    std::vector<std::string> keys;
    auto                     collectKeys = [&keys](const YAML::Node& node) {
        if (!isNodePresent(node) || !node.IsMap()) {
            return;
        }
        for (const auto& kv : node) {
            auto k = nodeScalarText(kv.first);
            if (!k.empty() && std::find(keys.begin(), keys.end(), k) == keys.end()) {
                keys.push_back(std::move(k));
            }
        }
    };
    collectKeys(base);
    collectKeys(overlay);

    YAML::Node out{YAML::NodeType::Map};
    for (const auto& key : keys) {
        if (!isKnownTopLevelKey(key)) {
            XX_LOGW("[Config] Warning: unknown top-level key `{}`, ignored", key);
            continue;
        }
        auto merged = mergeTopLevelNode(key, mapChild(base, key), mapChild(overlay, key));
        if (isNodePresent(merged)) {
            out[key] = merged;
        }
    }
    return out;
}

YamlAppConfig loadYamlConfig(
    std::string_view                          path,
    const std::map<std::string, std::string>& dotEnvVars,
    const std::map<std::string, std::string>& overrideEnvVars
) {
    // 单层加载: 与分层加载共用同一条规范化/合并路径 (base 层为空)
    return parseYamlConfigNode(
        mergeConfigRoots(YAML::Node{}, loadYamlFile(path)),
        dotEnvVars,
        overrideEnvVars
    );
}

YamlAppConfig loadYamlConfigLayered(
    std::string_view                          basePath,
    std::string_view                          overlayPath,
    const std::map<std::string, std::string>& dotEnvVars,
    const std::map<std::string, std::string>& overrideEnvVars
) {
    YAML::Node baseNode;
    YAML::Node overlayNode;
    if (!basePath.empty()) {
        baseNode = loadYamlFile(basePath);
    }
    if (!overlayPath.empty()) {
        overlayNode = loadYamlFile(overlayPath);
    }
    return parseYamlConfigNode(
        mergeConfigRoots(baseNode, overlayNode),
        dotEnvVars,
        overrideEnvVars
    );
}

// ---------------------------------------------------------------------------
// 分层配置加载 (base: data_dir 下的配置 + overlay: 工作目录/--config 指定的配置)
// ---------------------------------------------------------------------------

/// 判断路径是否指向已存在的文件
static bool pathIsFile(std::string_view path) {
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(utilxx_base::utf8ToPath(path), ec);
}

/// 判断两个路径是否指向同一位置 (展开 `~`、绝对化并词法规范化后比较;
/// 不解析符号链接, 对不存在的路径也安全)
static bool isSamePath(std::string_view a, std::string_view b) {
    if (a.empty() || b.empty()) {
        return false;
    }
    auto na = utilxx_base::toCurrentSystemAbsolutePath(a);
    auto nb = utilxx_base::toCurrentSystemAbsolutePath(b);
    return !na.empty() && na == nb;
}

std::string resolveDataDirValue(std::string_view raw) {
    if (raw.empty()) {
        return {};
    }
    if (raw == agent::AgentConfigStatic::kDefaultDataDirKey) {
        return agent::AgentConfigStatic::systemDataDir();
    }
    return utilxx_base::toCurrentSystemAbsolutePath(raw);
}

std::string readYamlDataDirValue(
    std::string_view                          path,
    const std::map<std::string, std::string>& dotEnvVars,
    const std::map<std::string, std::string>& overrideEnvVars
) {
    if (!pathIsFile(path)) {
        return {};
    }
    auto root = loadYamlFile(path);
    // 空文件/非映射根 (null、标量等) 视为未配置 data_dir
    if (!root.IsMap() || !root["data_dir"]) {
        return {};
    }
    return resolveEnvVars(root["data_dir"].as<std::string>(""), dotEnvVars, overrideEnvVars);
}

/// 记录 `model.use.*` 的**生效层** (overlay 优先, 未配置才用 base)
/// - 只看两层原始节点, 与 `model.use` 的合并规则一致 (逐键 overlay 覆盖 base)
/// - 用于回答"我改的那层到底生效了没有": 启动日志里直接能看到来源层与值
static void logModelUseSources(const YAML::Node& base, const YAML::Node& overlay) {
    const auto baseUse    = mapChild(mapChild(base, "model"), kSectionUseKey);
    const auto overlayUse = mapChild(mapChild(overlay, "model"), kSectionUseKey);
    if (!isNodePresent(baseUse) && !isNodePresent(overlayUse)) {
        return;
    }
    std::vector<std::string> keys;
    auto                     collect = [&keys](const YAML::Node& node) {
        if (!isNodePresent(node) || !node.IsMap()) {
            return;
        }
        for (const auto& kv : node) {
            auto key = nodeScalarText(kv.first);
            if (!key.empty() && std::find(keys.begin(), keys.end(), key) == keys.end()) {
                keys.push_back(std::move(key));
            }
        }
    };
    collect(baseUse);
    collect(overlayUse);

    for (const auto& key : keys) {
        const auto overlayValue = nodeScalarText(mapChild(overlayUse, key));
        const auto baseValue    = nodeScalarText(mapChild(baseUse, key));
        if (!overlayValue.empty()) {
            if (!baseValue.empty() && baseValue != overlayValue) {
                XX_LOGI(
                    "[Config] model.use.{}: '{}' (overlay overrides base '{}')",
                    key,
                    overlayValue,
                    baseValue
                );
            } else {
                XX_LOGI("[Config] model.use.{}: '{}' (overlay)", key, overlayValue);
            }
        } else if (!baseValue.empty()) {
            XX_LOGI("[Config] model.use.{}: '{}' (base)", key, baseValue);
        }
    }
}

LayeredConfigLoad loadLayeredConfig(const LayeredConfigOptions& opts) {
    LayeredConfigLoad out;
    out.overlayConfigPath = opts.overlayConfigPath;

    // 1. --env 覆盖式环境变量 (最高优先级)
    if (!opts.overrideEnvPath.empty()) {
        out.overrideEnvVars = loadOverrideEnv(opts.overrideEnvPath);
    }
    // 2. overlay 的 .env (程序工作目录/配置所在目录; 后者覆盖前者)
    out.dotEnvVars = loadDotEnv(opts.overlayEnvPaths);

    // 3. 由 overlay 的 data_dir 定位 base 目录
    // - 此处只能用 overlay 自身的环境变量展开 (base .env 尚未加载);
    //   合并环境变量后的最终值在下面重新解析时生效
    // - 未配置 data_dir 或 overlay 配置不存在时使用系统数据目录:
    //   即"程序工作目录没有配置时, 加载数据目录下的配置"
    const bool  overlayExists = pathIsFile(opts.overlayConfigPath);
    std::string overlayDataDir;
    if (overlayExists) {
        overlayDataDir
            = readYamlDataDirValue(opts.overlayConfigPath, out.dotEnvVars, out.overrideEnvVars);
    }
    out.baseDir = overlayDataDir.empty() ? agent::AgentConfigStatic::systemDataDir()
                                         : resolveDataDirValue(overlayDataDir);
    // 路径拼接统一经 utf8ToPath/pathToUtf8Generic (Windows 下非 ASCII 路径安全),
    // 输出正斜杠格式
    out.baseConfigPath = utilxx_base::pathToUtf8Generic(
        utilxx_base::utf8ToPath(out.baseDir) / utilxx_base::utf8ToPath(kDefaultConfigFileName)
    );
    out.baseEnvPath = utilxx_base::pathToUtf8Generic(
        utilxx_base::utf8ToPath(out.baseDir) / utilxx_base::utf8ToPath(kDefaultEnvFileName)
    );

    // 4. base 与 overlay 指向同一文件时只加载一次 (如 --config <data_dir>/agentxx-config.yaml,
    //    或 data_dir 恰好指向 overlay 配置所在目录), 避免同一配置被当成两层重复合并
    const bool baseIsOverlay = isSamePath(out.baseConfigPath, opts.overlayConfigPath);

    // 5. base .env: 与 overlay .env 路径重叠时跳过 (已加载), 其余变量并入
    //    (同名变量舍弃 base 值, 保证 overlay 优先)
    if (!baseIsOverlay && pathIsFile(out.baseEnvPath)) {
        bool envAlreadyLoaded = false;
        for (const auto& p : opts.overlayEnvPaths) {
            if (isSamePath(p, out.baseEnvPath)) {
                envAlreadyLoaded = true;
                break;
            }
        }
        if (!envAlreadyLoaded) {
            auto baseEnv     = loadDotEnv(out.baseEnvPath);
            out.baseEnvTotal = baseEnv.size();
            for (auto& kv : baseEnv) {
                if (!out.dotEnvVars.try_emplace(kv.first, std::move(kv.second)).second) {
                    ++out.baseEnvDropped;
                }
            }
        }
    }

    // 6. 加载并合并配置: base 为底 (base 损坏时仅告警并忽略), overlay 覆盖
    const std::string basePath
        = (!baseIsOverlay && pathIsFile(out.baseConfigPath)) ? out.baseConfigPath : std::string{};
    out.baseLoaded    = !basePath.empty();
    out.overlayLoaded = overlayExists;

    YAML::Node baseNode;
    if (out.baseLoaded) {
        baseNode = agentxx::util::catchError<YAML::Node>(
            [&]() -> YAML::Node {
                return loadYamlFile(basePath);
            },
            [&](std::string errmsg) -> YAML::Node {
                // base 为可选层: 加载失败仅告警并跳过该层, 不影响 overlay 启动
                XX_LOGE(
                    "[Config] Failed to load base config: {}, {} (base layer skipped)",
                    basePath,
                    errmsg
                );
                out.baseLoaded = false;
                return YAML::Node{};
            }
        );
    }
    YAML::Node overlayNode;
    if (out.overlayLoaded) {
        // overlay 加载失败视为致命错误 (由调用方处理): 显式指定的配置不能用时
        // 不应静默回退到 base, 否则用户会误以为配置已生效
        overlayNode = loadYamlFile(opts.overlayConfigPath);
    }
    out.cfg = parseYamlConfigNode(
        mergeConfigRoots(baseNode, overlayNode),
        out.dotEnvVars,
        out.overrideEnvVars
    );
    // 用途模型的实际来源层 (overlay 优先): 启动日志可自查"改的是哪一层生效了"
    logModelUseSources(baseNode, overlayNode);
    return out;
}

// ---------------------------------------------------------------------------
// 模型配置辅助函数
// ---------------------------------------------------------------------------

agent::ModelConfig resolveModelConfig(
    const std::map<std::string, agent::ModelConfig>& models,
    std::string_view                                 modelName
) {
    if (modelName.empty()) {
        return agent::ModelConfig{};
    }
    auto it = models.find(std::string{modelName});
    if (it == models.end()) {
        XX_LOGE("[Config] Warning: model '{}' not found in config", modelName);
        return agent::ModelConfig{};
    }
    return it->second;
}

void applyModelToConfig(
    std::shared_ptr<agent::AgentConfig>              agentConfig,
    const std::map<std::string, agent::ModelConfig>& models,
    std::string_view                                 modelName
) {
    auto mc = resolveModelConfig(models, modelName);
    if (mc.isValid()) {
        agentConfig->model = std::move(mc);
    }
}

void applySubagentModelToConfig(
    std::shared_ptr<agent::AgentConfig>              agentConfig,
    const std::map<std::string, agent::ModelConfig>& models,
    std::string_view                                 modelName
) {
    auto mc = resolveModelConfig(models, modelName);
    if (mc.isValid()) {
        agentConfig->subagentModel = std::move(mc);
    }
}

void applyAvailableModelsToConfig(
    std::shared_ptr<agent::AgentConfig>              agentConfig,
    const std::map<std::string, agent::ModelConfig>& models,
    std::string_view                                 currentModelName
) {
    for (const auto& [name, entry] : models) {
        auto mc = resolveModelConfig(models, name);
        if (mc.isValid()) {
            agentConfig->availableModels[name] = std::move(mc);
        }
    }
    agentConfig->currentModelName = currentModelName;
}

} // namespace client
} // namespace agentxx
