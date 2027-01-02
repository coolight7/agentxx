/// 插件挂载: 声明式资源 (skill 目录 / memory 文件 / MCP 服务) 的实现
///
/// 注册与注销按实例名记到 agent 的资源应用器上; 资源在挂载期间允许登记,
/// 挂载收尾后冻结。已在主程序 IO 线程调用 (由 vtable 层投递)。
#include "agentxx/plugin/plugin_mount.h"
#include "agentxx/plugin/plugin_manager.h"

#include "agentxx/agent/config_fragments.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/resource_applier.h"
#include "agentxx/util/exception.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <algorithm>
#include <chrono>
#include <string>

namespace agentxx {
namespace plugin {

// ==================== 主程序状态访问辅助实现 ====================

static std::shared_ptr<agentxx::agent::AgentResourceApplier> getResourceApplier(
    const std::weak_ptr<agentxx::agent::AgentContext>& ctxWeak,
    std::string_view                                   opLabel
) {
    auto ctx = ctxWeak.lock();
    if (!ctx) {
        return nullptr;
    }
    if (!ctx->resourceApplier) {
        XX_LOGW(
            "Plugin resource op `{}` ignored: no resource applier installed (BaseAgent?)",
            opLabel
        );
        return nullptr;
    }
    return ctx->resourceApplier;
}

int PluginMount::registerSkillDir(PluginInstance* inst, PluginxxStringView path) {
    if (!inst || agentxx::plugin::PluginStringView::empty(&path)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (!acceptsRegistration(inst)) {
        XX_LOGW(
            "Plugin `{}` registerSkillDir rejected: instance is closing or disabled",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    if (resourcesFrozen(inst)) {
        XX_LOGW(
            "Plugin `{}` registerSkillDir rejected: resources frozen (immutable after init)",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto ap = getResourceApplier(agent_, "register_skill_dir");
    if (!ap) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    std::string pathStr = svToStr(path);
    std::string err;
    if (!ap->addSkillDir(inst->name, pathStr, err)) {
        XX_LOGW("Plugin `{}` register skill dir failed: {}", inst->name, err);
        return AGENTXX_RESULT_ERROR_FAILED;
    }
    XX_LOGI("Plugin `{}` registered skill dir `{}`", inst->name, pathStr);
    extensionNoteRegistration(inst);
    return AGENTXX_RESULT_OK;
}

int PluginMount::unregisterSkillDir(PluginInstance* inst, PluginxxStringView path) {
    if (!inst || agentxx::plugin::PluginStringView::empty(&path)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (resourcesFrozen(inst)) {
        XX_LOGW(
            "Plugin `{}` unregisterSkillDir rejected: resources frozen (immutable after init)",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto ap = getResourceApplier(agent_, "unregister_skill_dir");
    if (!ap) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    std::string pathStr = svToStr(path);
    if (!ap->removeSkillDir(inst->name, pathStr)) {
        return AGENTXX_RESULT_ERROR_NOT_FOUND;
    }
    XX_LOGI("Plugin `{}` unregistered skill dir `{}`", inst->name, pathStr);
    return AGENTXX_RESULT_OK;
}

int PluginMount::registerMemoryFile(PluginInstance* inst, PluginxxStringView path) {
    if (!inst || agentxx::plugin::PluginStringView::empty(&path)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (!acceptsRegistration(inst)) {
        XX_LOGW(
            "Plugin `{}` registerMemoryFile rejected: instance is closing or disabled",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    if (resourcesFrozen(inst)) {
        XX_LOGW(
            "Plugin `{}` registerMemoryFile rejected: resources frozen (immutable after init)",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto ap = getResourceApplier(agent_, "register_memory_file");
    if (!ap) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    std::string pathStr = svToStr(path);
    std::string err;
    if (!ap->addMemoryFile(inst->name, pathStr, err)) {
        XX_LOGW("Plugin `{}` register memory file failed: {}", inst->name, err);
        return AGENTXX_RESULT_ERROR_FAILED;
    }
    XX_LOGI("Plugin `{}` registered memory file `{}`", inst->name, pathStr);
    extensionNoteRegistration(inst);
    return AGENTXX_RESULT_OK;
}

int PluginMount::unregisterMemoryFile(PluginInstance* inst, PluginxxStringView path) {
    if (!inst || agentxx::plugin::PluginStringView::empty(&path)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (resourcesFrozen(inst)) {
        XX_LOGW(
            "Plugin `{}` unregisterMemoryFile rejected: resources frozen (immutable after init)",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto ap = getResourceApplier(agent_, "unregister_memory_file");
    if (!ap) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    std::string pathStr = svToStr(path);
    if (!ap->removeMemoryFile(inst->name, pathStr)) {
        return AGENTXX_RESULT_ERROR_NOT_FOUND;
    }
    XX_LOGI("Plugin `{}` unregistered memory file `{}`", inst->name, pathStr);
    return AGENTXX_RESULT_OK;
}

int PluginMount::registerMcpServer(PluginInstance* inst, PluginxxStringView specJson) {
    if (!inst || agentxx::plugin::PluginStringView::empty(&specJson)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (!acceptsRegistration(inst)) {
        XX_LOGW(
            "Plugin `{}` registerMcpServer rejected: instance is closing or disabled",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    if (resourcesFrozen(inst)) {
        XX_LOGW(
            "Plugin `{}` registerMcpServer rejected: resources frozen (immutable after init)",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto ap = getResourceApplier(agent_, "register_mcp_server");
    if (!ap) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    try {
        auto j = utilxx_base::Json::parse(
            std::string_view{specJson.data, static_cast<size_t>(specJson.size)}
        );
        auto ns         = j.value("namespace", std::string{});
        auto url        = j.value("url", std::string{});
        int  timeoutSec = 120;
        if (j.contains("timeout")) {
            timeoutSec = j.value("timeout", 120);
        }
        if (ns.empty() || url.empty()) {
            XX_LOGW("Plugin `{}` register_mcp_server failed: namespace/url required", inst->name);
            return AGENTXX_RESULT_ERROR_ARG;
        }
        agentxx::agent::McpServerConfig cfg;
        cfg.url         = url;
        cfg.toolTimeout = std::chrono::seconds{std::max(timeoutSec, 0)};
        std::string err;
        if (!ap->addMcpServer(inst->name, ns, cfg, err)) {
            XX_LOGW("Plugin `{}` register mcp server failed: {}", inst->name, err);
            return AGENTXX_RESULT_ERROR_FAILED;
        }
        XX_LOGI(
            "Plugin `{}` registered mcp server `{}` ({})",
            inst->name,
            agentxx::agent::normalizeMcpNamespace(ns),
            url
        );
        extensionNoteRegistration(inst);
        return AGENTXX_RESULT_OK;
    } catch (const std::exception& e) {
        XX_LOGE("Plugin `{}` register_mcp_server invalid json: {}", inst->name, e.what());
        return AGENTXX_RESULT_ERROR_JSON;
    }
}

int PluginMount::unregisterMcpServer(PluginInstance* inst, PluginxxStringView nameSpace) {
    if (!inst || agentxx::plugin::PluginStringView::empty(&nameSpace)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (resourcesFrozen(inst)) {
        XX_LOGW(
            "Plugin `{}` unregisterMcpServer rejected: resources frozen (immutable after init)",
            inst->name
        );
        return AGENTXX_RESULT_ERROR_STATE;
    }
    auto ap = getResourceApplier(agent_, "unregister_mcp_server");
    if (!ap) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    std::string nsStr = svToStr(nameSpace);
    if (!ap->removeMcpServer(inst->name, nsStr)) {
        return AGENTXX_RESULT_ERROR_NOT_FOUND;
    }
    XX_LOGI(
        "Plugin `{}` unregistered mcp server `{}`",
        inst->name,
        agentxx::agent::normalizeMcpNamespace(nsStr)
    );
    return AGENTXX_RESULT_OK;
}

std::string PluginMount::ownResourcesJson(const PluginInstance* inst) {
    if (!inst) {
        return {};
    }
    auto c = agent_.lock();
    if (!c || !c->resourceApplier) {
        return {};
    }
    auto snap    = c->resourceApplier->ownedBy(inst->name);
    auto toArray = [](const std::vector<std::string>& v) {
        utilxx_base::Json a = utilxx_base::Json::array();
        for (const auto& s : v) {
            a.push_back(s);
        }
        return a;
    };
    utilxx_base::Json out;
    out["skills"] = toArray(snap.skillDirs);
    out["memory"] = toArray(snap.memoryFiles);
    out["mcp"]    = toArray(snap.mcpNamespaces);
    return out.dump();
}

void PluginManager::applyDeclaredResources(
    PluginInstance&                        inst,
    const plugin::PluginManifestResources& resources
) {
    // 加载阶段只记下来: 资源是 agent 级实体, 由 [mountOneAsync] 在每个挂载上应用一次
    // (MCP 每个挂载各一条连接), 拆挂载时由同一路径移除
    inst.manifestResources = resources;
}

} // namespace plugin
} // namespace agentxx
