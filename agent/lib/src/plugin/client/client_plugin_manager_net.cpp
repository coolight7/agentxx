///
/// 客户端插件的网络能力: 由 `ClientNetService` 负责 (`<应用名>.net` 表的实现位置)
///
/// - 与 agent 侧同一个 [PluginNetService] (`utilxx::NetHub`), 属主 id = client 插件实例名;
/// - 网络事件发到 `plugin.<插件 id>.net` 频道 (主程序以插件身份代发), 插件订阅即可;
/// - 插件禁用/卸载时 [ClientNetService::shutdownPlugin] 收掉它的服务、连接与
///   未完成请求, 未完成的按"已取消"结算。
#include "client_plugin_services.h"

#include "utilxx/net_hub.h"

#include "fmt/format.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

namespace agentxx {
namespace plugin {

std::shared_ptr<PluginNetService> ClientNetService::service() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (service_) {
        return service_;
    }
    std::weak_ptr<ClientPluginManager> weakSelf = mgr_->weak_from_this();
    PluginNetService::Hooks            hooks;
    hooks.publishEvent = [weakSelf](std::string_view owner, std::string_view payloadJson) {
        if (auto self = weakSelf.lock()) {
            self->net_->publishEvent(owner, payloadJson);
        }
    };
    hooks.postToCaller = [weakSelf](std::function<void()> fn) {
        auto self = weakSelf.lock();
        if (!self) {
            return;
        }
        self->postToIo(std::move(fn));
    };
    service_ = PluginNetService::create(std::move(hooks), std::string{});
    return service_;
}

void ClientNetService::publishEvent(std::string_view owner, std::string_view payloadJson) {
    if (owner.empty() || payloadJson.empty()) {
        return;
    }
    // 频道归插件 (`plugin.<插件名>.net`), 由主程序以该插件身份代发
    // (与 agent 侧同一份写法; 名单以 `kind` 区分事件类型)
    const std::string topic = fmt::format("plugin.{}.net", owner);
    mgr_->publishClientChannel(topic, std::string{payloadJson});
}

int32_t ClientNetService::call(
    std::string_view owner,
    std::string_view op,
    std::string_view argsJson,
    std::string*     outJson
) {
    auto service = this->service();
    if (!service) {
        return utilxx::net::ErrState;
    }
    return service->call(owner, op, argsJson, outJson);
}

int32_t ClientNetService::callAsync(
    std::string_view                    owner,
    std::string_view                    op,
    std::string_view                    argsJson,
    PluginxxOperatorCallback            cb,
    void*                               ud,
    std::string*                        outJson,
    int64_t*                            outRequestId,
    std::weak_ptr<ClientPluginInstance> guard
) {
    auto service = this->service();
    if (!service) {
        return utilxx::net::ErrState;
    }
    std::weak_ptr<void> voidGuard;
    if (auto instance = guard.lock()) {
        voidGuard = std::weak_ptr<void>(instance);
    }
    return service->callAsync(owner, op, argsJson, cb, ud, outJson, outRequestId, voidGuard);
}

int32_t ClientNetService::cancel(
    std::string_view owner,
    int64_t          requestId,
    std::string*     outJson
) {
    auto service = this->service();
    if (!service) {
        return utilxx::net::ErrState;
    }
    return service->cancel(owner, requestId, outJson);
}

void ClientNetService::shutdownPlugin(std::string_view owner) {
    std::shared_ptr<PluginNetService> service;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        service = service_;
    }
    if (service) {
        service->shutdownOwner(owner);
    }
}

void ClientNetService::shutdownAll() {
    std::shared_ptr<PluginNetService> service;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        service = service_;
        service_.reset();
    }
    if (service) {
        service->stop();
    }
}

// ==================== 管理器对外入口 (转发给网络服务) ====================

std::shared_ptr<PluginNetService> ClientPluginManager::netService() {
    return net_->service();
}

void ClientPluginManager::publishNetEvent(std::string_view owner, std::string_view payloadJson) {
    net_->publishEvent(owner, payloadJson);
}

int32_t ClientPluginManager::netCall(
    std::string_view owner,
    std::string_view op,
    std::string_view argsJson,
    std::string*     outJson,
    std::weak_ptr<ClientPluginInstance>
) {
    return net_->call(owner, op, argsJson, outJson);
}

int32_t ClientPluginManager::netCallAsync(
    std::string_view                    owner,
    std::string_view                    op,
    std::string_view                    argsJson,
    PluginxxOperatorCallback            cb,
    void*                               ud,
    std::string*                        outJson,
    int64_t*                            outRequestId,
    std::weak_ptr<ClientPluginInstance> guard
) {
    return net_->callAsync(owner, op, argsJson, cb, ud, outJson, outRequestId, std::move(guard));
}

int32_t ClientPluginManager::netCancel(
    std::string_view owner,
    int64_t          requestId,
    std::string*     outJson
) {
    return net_->cancel(owner, requestId, outJson);
}

void ClientPluginManager::netShutdownPlugin(std::string_view owner) {
    net_->shutdownPlugin(owner);
}

void ClientPluginManager::netShutdownAll() {
    net_->shutdownAll();
}

} // namespace plugin
} // namespace agentxx
