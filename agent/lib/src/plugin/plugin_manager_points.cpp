/// 功能埋点 (point) 的声明与分发 —— 主程序侧入口
///
/// 一个功能埋点 = 一个 id, 但只承担一个角色:
/// - 取值型 (`kValuePoints`): 声明成一条应用能力, 插件登记实现行给它值;
/// - 通知型 (`kNotifyPoints`): 只声明同名广播频道, 插件订阅它收通知。
/// 两侧不再同时打开 (见 `declareAppPoints`)。具体调用点 (轮次/模型/工具/压缩) 在
/// 各自的加载代码里接。
///
/// 另有几个官方能力 (不属于功能埋点, 主程序只声明、不代发), 清单在
/// `agentxx/plugin/api/agentxx_capability_ids.h`。
#include "agentxx/plugin/plugin_manager.h"

#include "agentxx/plugin/api/agentxx_capability_ids.h"
#include "agentxx/plugin/api/agentxx_point_ids.h"

#include "fmt/format.h"

#include <asio/async_result.hpp>
#include <asio/post.hpp>

#include <memory>
#include <optional>

namespace agentxx {
namespace plugin {

namespace {

/// 一次 `emitPoint` 的完成状态: 持有 `use_awaitable` 的完成回调与归属输出位置
///
/// 平台保证完成回调**恰好一次**; 这里再用 `completed` 兜一层, 避免重复收尾。
template <typename Handler>
struct PointEmitState {
    Handler      handler;
    std::string* by        = nullptr;
    bool         completed = false;

    PointEmitState(Handler h, std::string* byOut)
        : handler(std::move(h))
        , by(byOut) {}

    /// 把结果投递回等待方 (不在这里直接 resume, 交给 asio 的完成语义)
    void complete(std::optional<std::string> value) {
        if (completed) {
            return;
        }
        completed = true;
        // 等待方拿到结果后随时可能离开, 归属位置不再写
        by = nullptr;
        auto exec = asio::get_associated_executor(handler);
        asio::post(
            exec,
            [h = std::move(handler), v = std::move(value)]() mutable {
                std::move(h)(std::move(v));
            }
        );
    }

    /// 完成回调: 记下产出方的真实归属; 只有 `OK` 且确实带了结果才算"有人给了值"
    void onResult(int32_t status, std::string_view payload, std::string_view provider) {
        if (completed) {
            return;
        }
        if (!provider.empty() && by != nullptr) {
            *by = "plugin:" + std::string{provider};
        }
        std::optional<std::string> value;
        if (status == PLUGINXX_OPERATOR_OK && !payload.empty() && payload != "null") {
            value = std::string{payload};
        }
        complete(std::move(value));
    }
};

} // namespace

void PluginManager::declareAppPoints() {
    // 通知频道: 只开频道面, 没有实现行 (订阅方只关心"发生了", 不缓存)
    for (const auto id : points::kNotifyPoints) {
        pluginxx::PluginPointDecl decl;
        decl.id     = std::string{id};
        decl.impl   = false;
        decl.notify = true;
        decl.cache  = pluginxx::BroadcastCache_e::None;
        std::string error;
        if (!declarePoint(decl, &error)) {
            XX_LOGW("point `{}` could not be declared: {}", id, error);
        }
    }
    // 取值点: 只开能力面, 没有频道 (插件登记实现行给它值)
    for (const auto id : points::kValuePoints) {
        pluginxx::PluginPointDecl decl;
        decl.id     = std::string{id};
        decl.impl   = true;
        decl.notify = false;
        std::string error;
        if (!declarePoint(decl, &error)) {
            XX_LOGW("point `{}` could not be declared: {}", id, error);
        }
    }
}

void PluginManager::declareAppCapabilities() {
    // 官方 id (`agentxx.agent.*`) 的声明由主程序给: 插件按名给它登记实现行,
    // 没声明时框架直接拒绝 (`... is not declared by the application`)。
    // 形状取 `impls: many` + `merge: first`: 多个实现行并存, 第一个给出结果的生效,
    // 与功能埋点的取值语义一致 (后来的实现不会把前面的顶掉, 只多一个候选)。
    // 用全名: 类里有个同名的成员函数 `capabilities()`, 短名会先找到它
    for (const auto id : agentxx::plugin::capabilities::kAgentAppCapabilities) {
        pluginxx::CapabilityDecl decl;
        decl.id     = std::string{id};
        decl.impls  = pluginxx::CapabilityImpls_e::Many;
        decl.merge  = pluginxx::CapabilityMerge_e::First;
        decl.phases = pluginxx::kCapabilityPhaseMaskImpl;
        std::string error;
        if (!declareCapability(decl, &error)) {
            XX_LOGW("capability `{}` could not be declared: {}", id, error);
        }
    }
}

PluginxxOperatorHandle* PluginManager::emitPointAsync(
    std::string_view         pointId,
    std::string_view         agentId,
    std::string_view         payloadJson,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error
) {
    // 作用域 = 挂载时的 agent_id: 实现行按它过滤 (空 = 不按作用域过滤, 只发通知面)
    PluginxxScopeRef scope{};
    scope.struct_size = sizeof(PluginxxScopeRef);
    scope.flags       = 0;
    scope.id          = PluginStringView::from(agentId.data(), agentId.size());
    scope.seq         = 0; ///< 0 = 不校验序号; 作用域隔离只按 id
    auto* handle      = pluginxx::PluginHostCore<PluginInstance>::emitPointAsync(
        agentId.empty() ? nullptr : &scope,
        pointId,
        payloadJson,
        /*timeoutMs=*/0,
        cb,
        ud,
        error
    );
    if (handle == nullptr && error != nullptr && error->data != nullptr) {
        XX_LOGW(
            "point `{}` could not be emitted: {}",
            pointId,
            std::string{error->data, static_cast<size_t>(error->size)}
        );
    }
    return handle;
}

PluginxxOperatorHandle* PluginManager::emitPointWithHandlerAsync(
    std::string_view                                            pointId,
    std::string_view                                            agentId,
    std::string_view                                            payloadJson,
    pluginxx::PluginHostCore<PluginInstance>::PointResultHandler handler,
    PluginxxString*                                             error
) {
    // 作用域 = 挂载时的 agent_id: 实现行按它过滤 (空 = 不按作用域过滤, 只发通知面)
    PluginxxScopeRef scope{};
    scope.struct_size = sizeof(PluginxxScopeRef);
    scope.flags       = 0;
    scope.id          = PluginStringView::from(agentId.data(), agentId.size());
    scope.seq         = 0; ///< 0 = 不校验序号; 作用域隔离只按 id
    auto* handle      = pluginxx::PluginHostCore<PluginInstance>::emitPointWithHandlerAsync(
        agentId.empty() ? nullptr : &scope,
        pointId,
        payloadJson,
        /*timeoutMs=*/0,
        std::move(handler),
        error
    );
    if (handle == nullptr && error != nullptr && error->data != nullptr) {
        XX_LOGW(
            "point `{}` could not be emitted: {}",
            pointId,
            std::string{error->data, static_cast<size_t>(error->size)}
        );
    }
    return handle;
}

void PluginManager::publishPoint(std::string_view pointId, std::string_view payloadJson) {
    // 通知点只有频道: 直接发到频道, 不走能力链 (没有实现面)
    // - 载荷由调用点自己组好 (含 agentId / sessionId), 这里不再加工
    auto registry = broadcasts();
    if (nullptr == registry) {
        return;
    }
    const std::string payload = payloadJson.empty() ? std::string{"{}"} : std::string{payloadJson};
    std::string       error;
    if (!registry->publish(pointId, payload, std::string{}, &error)) {
        XX_LOGW("point `{}` could not be published: {}", pointId, error);
    }
}

asio::awaitable<std::optional<std::string>> PluginManager::emitPoint(
    std::string_view agentId,
    std::string_view pointId,
    std::string_view payloadJson,
    std::string*     by
) {
    // 三份入参都要活到回调, 拷贝进发起函数的捕获里
    std::string agent{agentId};
    std::string point{pointId};
    std::string payload{payloadJson};
    // `async_initiate` 的完成令牌按非 const 引用收: 单独拿出来
    asio::use_awaitable_t<> token;
    co_return co_await asio::async_initiate<
        asio::use_awaitable_t<>,
        void(std::optional<std::string>)>(
        [this, agent = std::move(agent), point = std::move(point), payload = std::move(payload), by](
            auto handler
        ) {
            using Handler = decltype(handler);
            using State   = PointEmitState<Handler>;
            auto state    = std::make_shared<State>(std::move(handler), by);
            // 完成处理器由 `emitPointWithHandlerAsync` 接管; 失败就是"没人给值",
            // 原因已经在里面记过日志
            auto* handle = this->emitPointWithHandlerAsync(
                point,
                agent,
                payload,
                [state](int32_t status, std::string_view text, std::string_view provider) {
                    state->onResult(status, text, provider);
                },
                nullptr
            );
            if (handle == nullptr) {
                // 受理失败: 回调不会再来, 这里自己收尾
                state->complete(std::nullopt);
            }
        },
        token
    );
}

} // namespace plugin
} // namespace agentxx
