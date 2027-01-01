/// 插件网络能力: `utilxx::NetHub` 的插件面适配 (实现)
///
/// 这里只做"属主 id 换名 / 事件换频道 / 状态位同步"三件事; 真正的网络实现在
/// `cxx_utilxx` 的 `utilxx::NetHub` (HTTP / TCP / WebSocket / UDP, 自有网络线程)。
#include "agentxx/plugin/net_service.h"

#include "pluginxx/api/result.h"

#include "utilxx/net_hub.h"

#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <algorithm>
#include <mutex>
#include <unordered_set>

namespace agentxx {
namespace plugin {

namespace {

/// 把网络完成状态换成插件 ABI 的操作状态位
int32_t operatorStatusOf(utilxx::NetDoneStatus status) {
    switch (status) {
    case utilxx::NetDoneStatus::Ok:
        return PLUGINXX_OPERATOR_OK;
    case utilxx::NetDoneStatus::Canceled:
        return PLUGINXX_OPERATOR_CANCELED;
    default:
        return PLUGINXX_OPERATOR_FAILED;
    }
}

/// 网络实现的入口码 → 插件面的入口码
///
/// 插件面 (`<应用名>.net`) 的入口码就取 `pluginxx/api/result.h` 的通用段; `utilxx::net::*` 的取值
/// 与通用段一一对应 (`Ok` 0 / `ErrArg` -1 / … / `ErrNoMemory` -8), 只把实现内部错误
/// (-99) 换成结果码表的 `PLUGINXX_RESULT_ERROR_INTERNAL`, 其余原样传递。
int32_t pluginNetCode(int32_t netCode) {
    if (netCode == utilxx::net::ErrInternal) {
        return PLUGINXX_RESULT_ERROR_INTERNAL;
    }
    return netCode;
}

} // namespace

/// 服务内部状态: 在飞请求集合 + 与调用方的接口
struct PluginNetService::State {
    Hooks hooks;
    /// 在飞请求 (受理成功加入; 结算或按取消收尾时移除)
    std::mutex               mutex;
    std::unordered_set<int64_t> liveRequests;
};

PluginNetService::PluginNetService() : state_(std::make_shared<State>()) {}

std::shared_ptr<PluginNetService>
    PluginNetService::create(Hooks hooks, const std::string& dataDir) {
    auto service             = std::shared_ptr<PluginNetService>(new PluginNetService());
    service->state_->hooks   = std::move(hooks);

    // 事件: 网络线程上产出 → 投递回调用方线程再分发
    auto weakState = std::weak_ptr<State>(service->state_);
    utilxx::NetHub::PublishFn publish
        = [weakState](const std::string& owner, const std::string& payloadJson) {
              auto state = weakState.lock();
              if (!state || !state->hooks.publishEvent) {
                  return;
              }
              std::string ownerCopy   = owner;
              std::string payloadCopy = payloadJson;
              auto        emit        = [weakState, ownerCopy, payloadCopy]() {
                  auto alive = weakState.lock();
                  if (alive && alive->hooks.publishEvent) {
                      alive->hooks.publishEvent(ownerCopy, payloadCopy);
                  }
              };
              if (state->hooks.postToCaller) {
                  state->hooks.postToCaller(std::move(emit));
              } else {
                  emit();
              }
          };
    // 完成回调: 同样回到调用方线程执行
    utilxx::NetHub::PostFn post
        = [weakState](std::function<void()> fn) {
              auto state = weakState.lock();
              if (!state) {
                  return;
              }
              if (state->hooks.postToCaller) {
                  state->hooks.postToCaller(std::move(fn));
              } else {
                  fn();
              }
          };

    service->hub_ = utilxx::NetHub::create(std::move(publish), std::move(post));
    if (!dataDir.empty()) {
        service->hub_->setDataDir(dataDir);
    }
    service->hub_->start();
    return service;
}

PluginNetService::~PluginNetService() {
    stop();
}

void PluginNetService::stop() {
    if (hub_) {
        hub_->stop();
    }
    std::lock_guard lock(state_->mutex);
    state_->liveRequests.clear();
}

int32_t PluginNetService::call(
    std::string_view owner,
    std::string_view op,
    std::string_view argsJson,
    std::string*     outJson
) {
    if (!hub_) {
        return utilxx::net::ErrState;
    }
    std::string result;
    const int32_t rc = hub_->call(
        std::string{owner},
        std::string{op},
        std::string{argsJson},
        result
    );
    if (rc == utilxx::net::Ok && outJson != nullptr) {
        *outJson = std::move(result);
    }
    return pluginNetCode(rc);
}

int32_t PluginNetService::callAsync(
    std::string_view         owner,
    std::string_view         op,
    std::string_view         argsJson,
    PluginxxOperatorCallback cb,
    void*                    ud,
    std::string*             outJson,
    int64_t*                 outRequestId,
    std::weak_ptr<void>      guard
) {
    if (!hub_) {
        return utilxx::net::ErrState;
    }
    auto weakState = std::weak_ptr<State>(state_);
    // 空弱引用 = "不检查实例死活" (owner_before 两向都为假判它是空)
    const std::weak_ptr<void> emptyWeak{};
    const bool                hasGuard = guard.owner_before(emptyWeak)
                        || emptyWeak.owner_before(guard);
    auto done = [weakState, cb, ud, guard, hasGuard](
                    utilxx::NetDoneStatus status,
                    const std::string&    payloadJson
                ) {
        auto state = weakState.lock();
        if (!state) {
            return;
        }
        // 插件实例已经销毁: 不再回到插件代码, 但这次操作仍必须有终态 —— 按"已取消"
        // 交回完成回调 (它只碰 OpCore, 不会进入插件)。直接 return 会让 OpCore 永不
        // 提交终态: `runtime->operations` 里留一项, 且 OpCore 与句柄/完成端点互相
        // 强引用, 整块泄漏, 插件卸载的 idle 等待也会等到截止时间
        if (hasGuard && guard.expired()) {
            if (cb != nullptr) {
                cb(ud, PLUGINXX_OPERATOR_CANCELED, nullptr);
            }
            return;
        }
        if (cb == nullptr) {
            return;
        }
        PluginxxStringView view{};
        if (!payloadJson.empty()) {
            view.data = payloadJson.data();
            view.size = static_cast<uint64_t>(payloadJson.size());
        }
        cb(ud, operatorStatusOf(status), payloadJson.empty() ? nullptr : &view);
    };

    std::string   accepted;
    int64_t       requestId = 0;
    const int32_t rc        = hub_->callAsync(
        std::string{owner},
        std::string{op},
        std::string{argsJson},
        std::move(done),
        accepted,
        &requestId
    );
    if (rc != utilxx::net::Ok
        && accepted.find("\"unsupported_op\"") != std::string::npos) {
        // 立即完成的 op (`net.info` / `http.serve` / `http.route` / `ws.send` …) 在网络层
        // 只有同步形态; 插件面只有异步入口, 所以在这里跑一次同步调用, 再按完成回调交回。
        // 这些 op 不碰网络, 只是把快照 / 套接字表改一笔, 等待时长在微秒级;
        // 受不了这点等待就用后台任务 (`agentxx_async_run`) 包一层。
        std::string   result;
        const int32_t syncRc
            = hub_->call(std::string{owner}, std::string{op}, std::string{argsJson}, result);
        if (syncRc == utilxx::net::Ok && cb != nullptr) {
            PluginxxStringView view{};
            if (!result.empty()) {
                view.data = result.data();
                view.size = static_cast<uint64_t>(result.size());
            }
            cb(ud, PLUGINXX_OPERATOR_OK, result.empty() ? nullptr : &view);
        }
        if (syncRc == utilxx::net::Ok) {
            // 立即完成: 没有可取消的请求号
            if (outRequestId != nullptr) {
                *outRequestId = 0;
            }
            if (outJson != nullptr) {
                *outJson = std::move(result);
            }
        } else if (outJson != nullptr) {
            *outJson = std::move(result);
        }
        return pluginNetCode(syncRc);
    }
    if (rc == utilxx::net::Ok) {
        {
            std::lock_guard lock(state_->mutex);
            state_->liveRequests.insert(requestId);
        }
        if (outRequestId != nullptr) {
            *outRequestId = requestId;
        }
        if (outJson != nullptr) {
            *outJson = std::move(accepted);
        }
    } else if (outJson != nullptr) {
        *outJson = std::move(accepted);
    }
    return pluginNetCode(rc);
}

int32_t PluginNetService::cancel(
    std::string_view owner,
    int64_t          requestId,
    std::string*     outJson
) {
    if (!hub_) {
        return utilxx::net::ErrState;
    }
    std::string   result;
    int32_t       rc = hub_->cancel(std::string{owner}, requestId, result);
    if (rc == utilxx::net::Ok) {
        // 取消后由网络侧给出 Canceled 完成回调, 这里只记一笔"已不可再取消"
        {
            std::lock_guard lock(state_->mutex);
            state_->liveRequests.erase(requestId);
        }
        // 网络侧把"没有这个请求"写在结果 JSON 里; 插件面约定是参数层错误码
        try {
            auto parsed = utilxx_base::Json::parse(result);
            if (parsed.is_object() && parsed.contains("ok") && !parsed["ok"].get<bool>()
                && parsed.value("error", std::string{}) == "not_found") {
                rc = utilxx::net::ErrNotFound;
            }
        } catch (...) {
            // 结果不是 JSON: 保持原状态码
        }
    }
    if (outJson != nullptr) {
        *outJson = std::move(result);
    }
    return pluginNetCode(rc);
}

void PluginNetService::shutdownOwner(std::string_view owner) {
    if (!hub_) {
        return;
    }
    const std::string ownerId{owner};
    auto              pendings = hub_->shutdownOwner(ownerId);
    {
        std::lock_guard lock(state_->mutex);
        state_->liveRequests.clear();
    }
    // 未完成的请求按"已取消"结算: 回调就在这里 (调用方线程) 执行
    for (auto& done : pendings) {
        if (done) {
            done(utilxx::NetDoneStatus::Canceled, std::string{});
        }
    }
    if (!pendings.empty()) {
        XX_LOGI("Plugin `{}` net: {} pending request(s) canceled on shutdown", ownerId, pendings.size());
    }
}

} // namespace plugin
} // namespace agentxx
