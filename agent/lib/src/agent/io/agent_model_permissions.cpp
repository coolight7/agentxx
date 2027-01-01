#include "agentxx/agent/io/agent_model_permissions.h"

#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/model_wire.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/config_writer.h"
#include "agentxx/agent/context.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/middlewares/permission.h"
#include "asio/post.hpp"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <set>

namespace agentxx {
namespace agent {

agentxx::middleware::PermissionMiddlewareHandle*
    AgentModelPermissions::permissionMiddleware() const {
    auto a = owner_.agent();
    if (!a || !a->agentContext || !a->agentContext->middlewareHandleContext) {
        return nullptr;
    }
    for (auto& handle : a->agentContext->middlewareHandleContext->handles) {
        if (auto* permission
            = dynamic_cast<agentxx::middleware::PermissionMiddlewareHandle*>(handle.get())) {
            return permission;
        }
    }
    return nullptr;
}

bool AgentModelPermissions::hasPermissionMiddleware() const {
    return permissionMiddleware() != nullptr;
}

WirePermissionState AgentModelPermissions::permissionStateSnapshot() const {
    WirePermissionState state;
    state.agentId          = owner_.agentId();
    auto* permission       = permissionMiddleware();
    state.accessPolicy     = permission != nullptr
                                 ? std::string{agentxx::base::accessPolicyText(permission->rootAccessPolicy())}
                                 : std::string{"ask"};
    return state;
}

ServiceResult
    AgentModelPermissions::setAccessPolicy(const std::string& accessPolicy, const std::string& sessionId) {
    auto* permission = permissionMiddleware();
    if (permission == nullptr) {
        XX_LOGW("[agent_endpoint] permission_set ignored: permission middleware not assembled");
        return ServiceResult::failure(
            WireReplyReason::NoPermissionMiddleware,
            "permission middleware is not assembled"
        );
    }
    const bool clear = accessPolicy.empty() || accessPolicy == "inherit";
    if (sessionId.empty()) {
        // 根默认: 整棵树生效, 不接受“清掉”
        agentxx::base::AccessPolicy policy{};
        if (clear || !agentxx::base::parseAccessPolicy(accessPolicy, &policy)) {
            return ServiceResult::failure(
                WireReplyReason::InvalidArgs,
                fmt::format(
                    "accessPolicy must be one of [ask, allow, deny] (got `{}`)",
                    accessPolicy
                )
            );
        }
        permission->setRootAccessPolicy(policy);
        XX_LOGI("[agent_endpoint] root access policy set to {}", accessPolicy);
    } else if (clear) {
        permission->setSessionAccessPolicy(sessionId, std::nullopt);
        XX_LOGI("[agent_endpoint] session `{}` access policy override cleared", sessionId);
    } else {
        agentxx::base::AccessPolicy policy{};
        if (!agentxx::base::parseAccessPolicy(accessPolicy, &policy)) {
            return ServiceResult::failure(
                WireReplyReason::InvalidArgs,
                fmt::format(
                    "accessPolicy must be one of [ask, allow, deny, inherit] (got `{}`)",
                    accessPolicy
                )
            );
        }
        permission->setSessionAccessPolicy(sessionId, policy);
        XX_LOGI(
            "[agent_endpoint] session `{}` access policy set to {}",
            sessionId,
            accessPolicy
        );
    }
    const auto root = std::string{agentxx::base::accessPolicyText(permission->rootAccessPolicy())};
    return ServiceResult::success(io::replyDataPermissionToJson(WireDataPermission{
        .accessPolicy = root,
    }));
}

std::optional<agentxx::base::AccessPolicy>
    AgentModelPermissions::sessionAccessPolicy(const std::string& sessionId) const {
    auto* permission = permissionMiddleware();
    if (permission == nullptr) {
        return std::nullopt;
    }
    return permission->sessionAccessPolicy(sessionId);
}

agentxx::base::AccessPolicy
    AgentModelPermissions::effectiveAccessPolicy(const std::string& sessionId) const {
    auto* permission = permissionMiddleware();
    if (permission == nullptr) {
        return agentxx::base::AccessPolicy::Ask;
    }
    return permission->effectiveAccessPolicy(sessionId);
}

void AgentModelPermissions::publishPermissionState(const std::string& accessPolicy) {
    owner_.publishAgent(WirePermissionState{
        .agentId      = owner_.agentId(),
        .accessPolicy = accessPolicy,
    });
}

void AgentModelPermissions::subscribePermissionEvents(
    const std::shared_ptr<AgentEndpoint>&    self,
    const std::shared_ptr<events::EventBus>& bus
) {
    if (!bus) {
        return;
    }
    fullAuthSubId_
        = bus->get<events::EventAccessPolicyChanged>(events::Topic::PermissionAccessPolicy)
              .subscribe(
                  [weakSelf = std::weak_ptr<AgentEndpoint>{self}](
                      const events::EventAccessPolicyChanged& evt
                  ) -> asio::awaitable<void> {
                      auto sp = weakSelf.lock();
                      if (!sp) {
                          co_return;
                      }
                      auto hostEndpoint = sp->endpoint();
                      if (!hostEndpoint) {
                          co_return;
                      }
                      asio::post(
                          hostEndpoint->executor(),
                          [sp,
                           accessPolicy = std::string{
                               agentxx::base::accessPolicyText(evt.accessPolicy)
                           }] {
                              sp->modelPermissions_.publishPermissionState(accessPolicy);
                          }
                      );
                      co_return;
                  }
              );
}

void AgentModelPermissions::unsubscribePermissionEvents(
    const std::shared_ptr<events::EventBus>& bus
) {
    if (bus && fullAuthSubId_ != 0) {
        bus->get<events::EventAccessPolicyChanged>(events::Topic::PermissionAccessPolicy)
            .unsubscribe(fullAuthSubId_);
    }
    fullAuthSubId_ = 0;
}

WireModelList AgentModelPermissions::modelListSnapshot() const {
    WireModelList list;
    list.agentId = owner_.agentId();
    auto a       = owner_.agent();
    if (a && a->agentContext && a->agentContext->agentConfig) {
        for (const auto& [name, mc] : a->agentContext->agentConfig->availableModels) {
            list.models.push_back(name);
            list.capabilities.push_back(ModelCapabilityInfo{
                .name       = name,
                .imageInput = mc.imageInput,
                .audioInput = mc.audioInput,
                .videoInput = mc.videoInput,
            });
        }
    }
    return list;
}

std::string AgentModelPermissions::currentModelOf(const std::string& sessionId) const {
    auto a = owner_.agent();
    return a ? a->getCurrentModelName(sessionId) : std::string{};
}

void AgentModelPermissions::sendModelList(
    const std::shared_ptr<AgentIOTransportBase>& transport
) {
    auto list = modelListSnapshot();
    if (transport) {
        if (auto ep = owner_.endpoint()) {
            ep->sendOnConnection(transport, WireMessage{std::move(list)});
        }
        return;
    }
    owner_.publishAgent(WireMessage{std::move(list)});
}

void AgentModelPermissions::sendAgentState(
    const std::shared_ptr<AgentIOTransportBase>& transport
) {
    sendModelList(transport);
    if (hasPermissionMiddleware()) {
        auto state = permissionStateSnapshot();
        if (auto ep = owner_.endpoint(); ep && transport) {
            ep->sendOnConnection(transport, WireMessage{state});
        }
    }
}

ServiceResult AgentModelPermissions::addModel(const ModelConfig& mc, const std::string& sessionId) {
    auto a = owner_.agent();
    if (!a || !a->agentContext || !a->agentContext->agentConfig) {
        return ServiceResult::failure(WireReplyReason::InvalidState, "agent is not ready");
    }
    auto                               cfg = a->agentContext->agentConfig;
    std::set<std::string, std::less<>> existing;
    for (const auto& entry : cfg->availableModels) {
        existing.insert(entry.first);
    }
    if (auto check = validateNewModelConfig(mc, existing); !check.has_value()) {
        return ServiceResult::failure(WireReplyReason::InvalidArgs, check.error());
    }
    // 先写入磁盘再注册: 写盘失败时不注册, 避免"本次可用、重启后消失"的半生效状态
    const std::string configPath = modelConfigYamlPath(cfg->dataDir);
    if (auto written = appendModelConfigToYamlFile(configPath, mc); !written.has_value()) {
        XX_LOGE("[model] add model '{}' failed: {}", mc.name, written.error());
        return ServiceResult::failure(WireReplyReason::IoError, written.error());
    }
    cfg->availableModels[mc.name] = mc;
    if (a->agentContext->modelRegistry) {
        a->agentContext->modelRegistry->registerModel(mc.name, mc);
    }
    if (!sessionId.empty()) {
        a->selectModel(sessionId, mc.name);
        if (auto rt = owner_.findSession(sessionId)) {
            rt->handleModelChanged();
        }
    }
    sendModelList();
    XX_LOGI("[model] added model '{}' (config: {})", mc.name, configPath);
    return ServiceResult::success(io::replyDataNameToJson(WireDataName{.name = mc.name}));
}

ServiceResult
    AgentModelPermissions::removeModel(const std::string& name, const std::string& sessionId) {
    auto a = owner_.agent();
    if (!a || !a->agentContext || !a->agentContext->agentConfig) {
        return ServiceResult::failure(WireReplyReason::InvalidState, "agent is not ready");
    }
    auto cfg = a->agentContext->agentConfig;
    if (!cfg->availableModels.contains(name)) {
        return ServiceResult::failure(
            WireReplyReason::ModelNotFound,
            fmt::format("模型不存在: {}", name)
        );
    }
    // 不能删除当前正在使用的模型 (含会话级选择与配置默认模型两种情况)
    const std::string curModel
        = sessionId.empty() ? std::string{} : a->getCurrentModelName(sessionId);
    if (curModel == name || cfg->currentModelName == name
        || (!cfg->model.name.empty() && cfg->model.name == name)) {
        return ServiceResult::failure(
            WireReplyReason::ModelInUse,
            fmt::format("无法删除当前正在使用的模型: {}", name)
        );
    }
    const std::string configPath = modelConfigYamlPath(cfg->dataDir);
    auto              removed    = removeModelConfigFromYamlFile(configPath, name);
    if (!removed.has_value()) {
        XX_LOGE("[model] remove model '{}' failed: {}", name, removed.error());
        return ServiceResult::failure(WireReplyReason::IoError, removed.error());
    }
    if (!removed.value()) {
        XX_LOGD(
            "[model] model '{}' not in yaml config ({}), removing runtime registration only",
            name,
            configPath
        );
    }
    cfg->availableModels.erase(name);
    if (a->agentContext->modelRegistry) {
        a->agentContext->modelRegistry->removeModel(name);
    }
    sendModelList();
    XX_LOGI(
        "[model] removed model '{}' (yaml: {}, config: {})",
        name,
        removed.value() ? "updated" : "unchanged",
        configPath
    );
    return ServiceResult::success(io::replyDataNameToJson(WireDataName{.name = name}));
}

} // namespace agent
} // namespace agentxx
