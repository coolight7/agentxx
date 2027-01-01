///
/// 客户端命令服务: 命令注册 / 注销 / 查找 / 执行与动作分发
///
/// 命令表在界面注册表快照里 (`ClientUiRegistry::commands`, io 线程写, 任意线程读),
/// 实例注册记录在 `ClientPluginInstance::commandRegs` (禁用时保留, 启用由 start 重新
/// 声明)。命令 execute 回调在插件执行线程上跑, 它交回的动作 JSON 由 io 线程解析后
/// 分发到 UI 适配器。
#include "client_plugin_services.h"
#include "client_reply_slot.h"

#include "pluginxx/runtime/op_driver.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <algorithm>
#include <memory>
#include <string>

namespace agentxx {
namespace plugin {

namespace {

/// 解析 action 动作 JSON: {"action": "send"|"toast"|"none", ...}
/// 返回 true 表示 action 字段可识别 (含 none); false 表示非法/空
bool parseCommandAction(const std::string& jsonText, std::string& action) {
    action.clear();
    if (jsonText.empty() || jsonText == "{}") {
        return false; // 空结果 = 已处理完毕, 无动作
    }
    try {
        auto j = utilxx_base::Json::parse(jsonText);
        if (!j.is_object()) {
            return false;
        }
        action = j.value("action", "");
        if (action.empty()) {
            return false;
        }
        if (action != "send" && action != "toast" && action != "none") {
            XX_LOGW("[client_plugin] unknown command action `{}`", action);
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        XX_LOGE(
            "[client_plugin] invalid command action json: {} (input {} bytes: {})",
            e.what(),
            jsonText.size(),
            jsonText.substr(0, 120)
        );
        return false;
    }
}

} // namespace

int32_t ClientCommandService::registerCommand(
    ClientPluginInstance*        inst,
    std::string_view             name,
    std::string_view             description,
    AgentxxClientCommandExecuteFn exec,
    void*                        ud
) {
    if (!inst || !exec || name.empty()) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (!mgr_->acceptsRegistration(inst)) {
        XX_LOGW("[client_plugin] `{}` registerCommand rejected: closing or disabled", inst->name);
        return AGENTXX_RESULT_ERROR_STATE;
    }
    std::string nameStr{name};
    std::string descStr{description};
    // 命令输入管线接口 (agentxx.client.command): 无命令输入面的主程序拒绝注册 ——
    // 与其他 register_* 的接口限制行为一致
    if (!mgr_->hostSupportedInterfaces().contains(std::string{plugin_interfaces::ClientCommand})) {
        XX_LOGW(
            "[client_plugin] command `{}` rejected: interface agentxx.client.command unsupported",
            nameStr
        );
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    {
        std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
        for (const auto& c : mgr_->uiRegistry_->commands) {
            if (c.name == nameStr) {
                XX_LOGW("[client_plugin] command `{}` already registered", nameStr);
                return AGENTXX_RESULT_ERROR_CONFLICT;
            }
        }
    }
    ClientCommand reg;
    reg.plugin      = inst->name;
    reg.name        = nameStr;
    reg.description = descStr;
    reg.execute     = exec;
    reg.ud          = ud;
    {
        std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
        auto                        cur = std::make_shared<ClientUiRegistry>(*mgr_->uiRegistry_);
        cur->commands.push_back(reg);
        mgr_->uiRegistry_ = std::move(cur);
    }
    inst->commandRegs.push_back(std::move(reg));
    return AGENTXX_RESULT_OK;
}

int32_t ClientCommandService::unregisterCommand(
    ClientPluginInstance* inst,
    std::string_view      name
) {
    if (!inst || name.empty()) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    std::string nameStr{name};
    {
        std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
        auto                        cur = std::make_shared<ClientUiRegistry>(*mgr_->uiRegistry_);
        auto&                       vec = cur->commands;
        for (auto it = vec.begin(); it != vec.end(); ++it) {
            if (it->name == nameStr && it->plugin == inst->name) {
                vec.erase(it);
                break;
            }
        }
        mgr_->uiRegistry_ = std::move(cur);
    }
    auto& regs = inst->commandRegs;
    regs.erase(
        std::remove_if(
            regs.begin(),
            regs.end(),
            [&](const auto& c) {
                return c.name == nameStr && c.plugin == inst->name;
            }
        ),
        regs.end()
    );
    return AGENTXX_RESULT_OK;
}

bool ClientCommandService::hasCommand(std::string_view name) const {
    std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
    for (const auto& c : mgr_->uiRegistry_->commands) {
        if (c.name == name) {
            return true;
        }
    }
    return false;
}

void ClientCommandService::postCommandInvocation(std::string name, std::string argsJson) {
    auto self = mgr_->shared_from_this();
    mgr_->postToIo([self, name = std::move(name), args = std::move(argsJson)]() mutable {
        self->invokeCommand(name, args);
    });
}

void ClientCommandService::invokeCommand(
    const std::string& name,
    const std::string& argsJson
) {
    // 查表 (io 线程)
    const ClientCommand*                  cmd = nullptr;
    std::shared_ptr<ClientPluginInstance> inst;
    {
        std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
        for (const auto& c : mgr_->uiRegistry_->commands) {
            if (c.name == name) {
                cmd  = &c;
                inst = mgr_->find(c.plugin);
                break;
            }
        }
    }
    if (!cmd || !cmd->execute || !inst || !inst->enabled) {
        XX_LOGW("[client_plugin] command `{}` not found or plugin disabled", name);
        return;
    }

    /// 收尾: 解析动作 JSON 并分发到 UI 适配器 (可能稍后才到)
    auto finish = [this](int32_t status, std::string_view text) {
        if (status != PLUGINXX_OPERATOR_OK) {
            if (!text.empty()) {
                XX_LOGW("[client_plugin] command failed: {}", text);
            }
            return;
        }
        dispatchCommandAction(std::string{text});
    };

    ClientReplySlot* raw = ClientReplySlot::create(
        mgr_->weak_from_this(),
        std::string{"client.ui.command:"} + name,
        std::move(finish)
    );
    auto notify = raw->notify();
    auto owner  = inst->self.lock();
    if (!owner) {
        ClientReplySlot::onDone(raw, PLUGINXX_OPERATOR_FAILED, nullptr);
        return;
    }
    // 插件回调只能在它的执行器上跑: 受理结论 (rc/err) 也在那里得出
    //
    // `cmd` 指向当前注册表快照, 不能跨投递持有 (快照可能被替换释放): 只捕回调与它的
    // userData。
    AgentxxClientCommandExecuteFn execute = cmd->execute;
    void*                          cmdUd   = cmd->ud;
    const bool                     queued  = pluginxx::dispatchToPlugin(
        owner,
        "client command " + name,
        [execute, cmdUd, name, argsJson, notify, owner, raw]() mutable {
            auto           argsSv = agentxx::plugin::PluginStringView::from(argsJson);
            PluginxxString err{nullptr, 0};
            int32_t        rc = AGENTXX_RESULT_ERROR_INTERNAL;
            try {
                rc = execute(cmdUd, &argsSv, &notify, &err);
            } catch (const std::exception& e) {
                XX_LOGW("[client_plugin] command `{}` execute threw: {}", name, e.what());
            } catch (...) {
                XX_LOGW("[client_plugin] command `{}` execute threw unknown exception", name);
            }
            if (err.data) {
                XX_LOGW(
                    "[client_plugin] command `{}` not accepted: {}",
                    name,
                    std::string{err.data, static_cast<size_t>(err.size)}
                );
                if (auto hostView = owner->hostView(); hostView != nullptr) {
                    agentxx::plugin::PluginString::free(hostView, &err);
                }
            }
            if (rc != 0) {
                // 未受理: 本次命令什么也不做 (旧实现的“输出留空”)
                ClientReplySlot::onDone(raw, PLUGINXX_OPERATOR_FAILED, nullptr);
            }
        },
        pluginxx::PluginDispatchOptions{.allowClosing = true, .measure = false}
    );
    if (!queued) {
        ClientReplySlot::onDone(raw, PLUGINXX_OPERATOR_FAILED, nullptr);
    }
}

void ClientCommandService::dispatchCommandAction(const std::string& actionJson) {
    if (!mgr_->uiAdapter_) {
        return;
    }
    std::string action;
    if (!parseCommandAction(actionJson, action)) {
        return; // 空/非法 = 已处理完毕
    }
    if (action == "none") {
        return;
    }
    if (action == "toast") {
        try {
            auto j = utilxx_base::Json::parse(actionJson);
            mgr_->uiAdapter_->onToast(j.value("text", ""), j.value("level", 0));
        } catch (...) {
            mgr_->uiAdapter_->onToast("(plugin toast)", 0);
        }
        return;
    }
    if (action == "send") {
        try {
            auto j = utilxx_base::Json::parse(actionJson);
            mgr_->uiAdapter_->sendPluginMessage(j.value("text", ""));
        } catch (const std::exception& e) {
            XX_LOGE("[client_plugin] invalid send action: {}", e.what());
        }
        return;
    }
}

// ==================== 管理器对外入口 (转发给命令服务) ====================

int32_t ClientPluginManager::registerCommand(
    ClientPluginInstance*        inst,
    PluginxxStringView           name,
    PluginxxStringView           description,
    AgentxxClientCommandExecuteFn exec,
    void*                        ud
) {
    return commands_->registerCommand(inst, svToStr(name), svToStr(description), exec, ud);
}

int32_t ClientPluginManager::unregisterCommand(
    ClientPluginInstance* inst,
    PluginxxStringView    name
) {
    return commands_->unregisterCommand(inst, svToStr(name));
}

bool ClientPluginManager::hasCommand(std::string_view name) const {
    return commands_->hasCommand(name);
}

void ClientPluginManager::postCommandInvocation(std::string name, std::string argsJson) {
    commands_->postCommandInvocation(std::move(name), std::move(argsJson));
}

void ClientPluginManager::invokeCommand(
    const std::string& name,
    const std::string& argsJson
) {
    commands_->invokeCommand(name, argsJson);
}

} // namespace plugin
} // namespace agentxx
