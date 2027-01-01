#pragma once

/// 测试专用的「提交一次表调用并同步取结果」
///
/// 生产代码里插件侧不再有同步等待，一律协程 / 回调形态，见 `pluginxx::asyncTableOp`
/// 与 `pluginxx::tableOpCallback`。用例里仍有很多同步函数需要"当场拿到结果"，
/// 这个头提供同步等待的写法：提交、完成回调、条件变量等待，**只编进测试目标**。
///
/// 用法上的两条约束：
/// - **不能在插件执行线程上调用**：完成回调要投回那条线程，在那里等就是自己等自己。
///   生命周期入口这类跑在插件执行线程上的探针，请写成"提交 + 完成回调里 notify"
///   参考 `test_plugin_runtime.cpp` 的 `lifecycleCreateHook`；
/// - 主程序 IO 线程上可以调用：完成在插件执行线程派发，这边只是等一下通知。

#include "pluginxx/api/abi.h"
#include "pluginxx/api/broadcast_handle.h"
#include "pluginxx/kit/kit.h"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>

#if XX_IS_WIN_D
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif XX_IS_LINUX_D || XX_IS_MACOS_D || XX_IS_IOS_D
#include <pthread.h>
#if XX_IS_LINUX_D
#include <errno.h>
#else
#include <cstdlib>
#endif
#endif

namespace agentxx {
namespace test {

namespace detail {

/// 把 host / cancel / scheduler 收成 `tableOpCallback` 认得的上下文形状
struct TableCallCtx {
    const PluginxxHost* host = nullptr;

    struct Interfaces {
        const PluginxxCancelInterface*    cancel    = nullptr;
        const PluginxxSchedulerInterface* scheduler = nullptr;
    } iface;
};

/// 一次表调用的等待状态
struct TableCallWait {
    std::mutex                      mutex;
    std::condition_variable         cv;
    bool                            done = false;
    pluginxx::detail::TableOpResult result;
};

/// 当前线程是不是插件执行线程
///
/// 生产代码的插件执行线程由 `PluginExecutorThread` 创建并通过 `setCurrentThreadName`
/// 命名; 主程序线程与未命名的测试 io 线程沿用进程名。这里只比较线程名,
/// 不依赖生产库内部标记, 以便测试辅助头保持独立。
inline bool isPluginExecutorThread() noexcept {
#if XX_IS_WIN_D
    PWSTR desc = nullptr;
    if (FAILED(::GetThreadDescription(::GetCurrentThread(), &desc)) || !desc) {
        return false;
    }
    const bool named = desc[0] != L'\0';
    ::LocalFree(desc);
    return named;
#elif XX_IS_LINUX_D || XX_IS_MACOS_D || XX_IS_IOS_D
    char name[64] = {};
    if (::pthread_getname_np(::pthread_self(), name, sizeof(name)) != 0 || name[0] == '\0') {
        return false;
    }
#if XX_IS_LINUX_D
    const char* program = program_invocation_short_name;
#else
    const char* program = ::getprogname();
#endif
    if (!program || program[0] == '\0') {
        return true;
    }
    // setCurrentThreadName 会把名字截到 15 字节 (pthread 上限), 与进程名前缀对齐比较.
    size_t len = 0;
    while (program[len] != '\0' && len < 15) {
        ++len;
    }
    return std::strlen(name) != len || std::memcmp(name, program, len) != 0;
#else
    return false;
#endif
}

} // namespace detail

/// 提交一次表调用并等它完成
///
/// - 等超时返回 `accepted() == false`、`startError` 写明是测试等超时，不是主程序拒绝，
///   便于把"用例等太久"与"主程序没收"分开定位
template<typename StartFn>
pluginxx::detail::TableOpResult tableOpWait(
    const PluginxxHost*           host,
    const PluginxxCancelInterface*    cancel,
    const PluginxxSchedulerInterface* scheduler,
    StartFn&&                     start,
    std::chrono::milliseconds     timeout = std::chrono::seconds{15}
) {
    if (detail::isPluginExecutorThread()) {
        pluginxx::detail::TableOpResult r;
        r.startError = "test: tableOpWait called on the plugin executor thread; "
                       "use tableOpSubmit (the completion callback would wait on itself)";
        return r;
    }
    auto state = std::make_shared<detail::TableCallWait>();
    detail::TableCallCtx ctx;
    ctx.host            = host;
    ctx.iface.cancel    = cancel;
    ctx.iface.scheduler = scheduler;
    pluginxx::tableOpCallback(
        ctx,
        std::forward<StartFn>(start),
        [state](pluginxx::detail::TableOpResult r) {
            std::lock_guard lock(state->mutex);
            state->result = std::move(r);
            state->done   = true;
            state->cv.notify_all();
        }
    );
    std::unique_lock lock(state->mutex);
    if (!state->cv.wait_for(lock, timeout, [&state]() {
            return state->done;
        })) {
        pluginxx::detail::TableOpResult r;
        r.startError = "test: table call did not complete in time";
        return r;
    }
    return state->result;
}

/// 同上，从插件实例上下文取 host / cancel / scheduler
template<typename Ctx, typename StartFn>
pluginxx::detail::TableOpResult tableOpWait(
    const Ctx&                ctx,
    StartFn&&                 start,
    std::chrono::milliseconds timeout = std::chrono::seconds{15}
) {
    return tableOpWait(
        ctx.host,
        ctx.iface.cancel,
        ctx.iface.scheduler,
        std::forward<StartFn>(start),
        timeout
    );
}

/// 订阅一条广播并等句柄 (用例用: 生产代码没有同步等待)
///
/// 订阅句柄只能经完成回调的 `payload` 交回, 所以提交后由 [tableOpWait] 等它到; 
/// 失败/被拒/超时返回 `nullptr`。
inline PluginxxSubscription* subscribeBroadcastWait(
    const PluginxxHost*            host,
    const PluginxxBroadcastsInterface* broadcasts,
    const PluginxxScopeRef*        scope,
    std::string_view               id,
    void(PLUGINXX_CALL* handler)(const PluginxxStringView*, void*),
    void*                          ud
) {
    if (!host || !broadcasts || !broadcasts->subscribe_broadcast || id.empty() || !handler) {
        return nullptr;
    }
    const std::string idText = std::string{id};
    auto              result = tableOpWait(
        host,
        nullptr,
        nullptr,
        [&](PluginxxOperatorCallback cb, void* opUd, PluginxxString* err)
            -> PluginxxOperatorHandle* {
            auto idSv = pluginxx::PluginStringView::from(idText);
            return broadcasts
                ->subscribe_broadcast(host, scope, &idSv, handler, ud, nullptr, cb, opUd, err);
        }
    );
    if (!result.ok() || result.text().empty()) {
        return nullptr;
    }
    return pluginxx::pluginxxSubscriptionFromText(result.text());
}

/// 提交一次表调用, 完成时调 `done`，不等待
///
/// 插件执行线程上用这个 —— 那里不能等自己的完成回调。实际插件写法是
/// `tableOpCallback` + 全部完成后回答 `notify`，这里只是把 host/cancel/scheduler
/// 收成上下文形状的同一件事。
template<typename StartFn, typename DoneFn>
void tableOpSubmit(
    const PluginxxHost*           host,
    const PluginxxCancelInterface*    cancel,
    const PluginxxSchedulerInterface* scheduler,
    StartFn&&                     start,
    DoneFn&&                      done
) {
    detail::TableCallCtx ctx;
    ctx.host            = host;
    ctx.iface.cancel    = cancel;
    ctx.iface.scheduler = scheduler;
    pluginxx::tableOpCallback(
        ctx,
        std::forward<StartFn>(start),
        std::forward<DoneFn>(done)
    );
}

} // namespace test
} // namespace agentxx
