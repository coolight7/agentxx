///
/// 客户端交互类服务: 定时器 / 区域可见性与尺寸 / 全局快捷键 / 通用 overlay
///
/// - 定时器服务挂在 client io 执行器上, 到点经 `dispatchToPlugin` 投到插件执行线程;
/// - 区域可见性与尺寸由界面线程上报, 任意线程查询; 定时器 `pause_when_hidden` 与
///   插件 `is_visible` 都读同一份可见性; 尺寸变化发 `agentxx.client.regions` 广播;
/// - 快捷键表与 overlay 登记在界面注册表快照 / 本服务里, 按键与广播变化经 io 线程处理。
#include "client_plugin_services.h"

#include "client_plugin_ui_binding.h"
#include "client_ui_surface.h"

#include "agentxx/plugin/api/agentxx_broadcast_ids.h"
#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/plugin_interfaces.h"
#include "pluginxx/runtime/op_driver.h"
#include "pluginxx/ui/parse.h"
#include "pluginxx/ui/value.h"
#include "asio/post.hpp"
#include "asio/steady_timer.hpp"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace agentxx {
namespace plugin {

namespace {

/// 定时器间隔下限 (更小值按此限制, 避免插件把 io 线程打满)
constexpr int32_t kTimerMinIntervalMs = 50;
/// 单实例定时器数量上限
constexpr size_t kTimerMaxPerInstance = 8;
/// 单实例快捷键数量上限
constexpr size_t kKeybindMaxPerInstance = 16;

/// 安全解析一份 JSON 文本 (失败给 null)
utilxx_base::Json parseJsonOrNull(std::string_view text) {
    if (text.empty()) {
        return utilxx_base::Json{};
    }
    try {
        return utilxx_base::Json::parse(text);
    } catch (...) {
        return utilxx_base::Json{};
    }
}

} // namespace

// =====================================================================
// 定时器与区域状态
// =====================================================================

void ClientTimerService::armTimer(const std::shared_ptr<ClientTimerImpl>& timer) {
    if (!timer || !timer->alive) {
        return;
    }
    timer->armedAt = std::chrono::steady_clock::now();
    timer->timer.expires_after(std::chrono::milliseconds{std::max<int32_t>(1, timer->intervalMs)});
    std::weak_ptr<ClientPluginManager> weakSelf = mgr_->weak_from_this();
    timer->timer.async_wait([weakSelf, timer](const utilxx_base::AsioErrorCode& ec) {
        if (ec || !timer->alive) {
            return; // 已取消 (operation_aborted) 或实例关闭: 静默结束
        }
        auto manager = weakSelf.lock();
        if (!manager) {
            return;
        }
        manager->timers_->fireTimerTick(timer);
    });
}

void ClientTimerService::fireTimerTick(const std::shared_ptr<ClientTimerImpl>& timer) {
    if (!timer->alive || !timer->cb) {
        return;
    }
    auto inst = timer->inst.lock();
    if (!inst) {
        timer->alive = false;
        return;
    }
    // 门控: 关联区域不可见时跳过本次回调并顺延 (计时继续; 可见后自然恢复)
    // - 一次性定时器在暂停期间不消耗 (区域可见后的下一次到时触发)
    // - 周期定时器在暂停期间不减计数 (触发次数上限只统计真正回调的次数)
    const bool hidden
        = timer->pauseHidden && !timer->ownerId.empty() && !isRegionVisible(timer->ownerId);
    // 同帧合并: 续期后已过去两个及以上周期说明 io 线程被占住 (回调积压), 本次
    // 到期与后续到期落在同一批事件里 —— 只回调一次, 丢弃已错过的周期, 避免插件
    // 被"追赶式"连续回调打满 (周期定时器才有意义; 一次性定时器照常触发)
    // 注意: 只用"续期时刻到现在"判定, 回调自身耗时导致的下一次到期不算迟到
    const bool stale = timer->repeatMode && timer->armedAt.time_since_epoch().count() != 0
                       && std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - timer->armedAt
                          )
                                  .count()
                              >= 2 * static_cast<int64_t>(timer->intervalMs);
    // 回调还在插件执行线程上跑 (耗时超过 interval): 本次到期直接跳过, 不排队追补 ——
    // 否则回调一返回就会连续补跑积压的那几次 (插件被自己的回调打满)
    const bool busy = timer->inFlight->load(std::memory_order_acquire);
    const bool usable = inst->enabled && inst->lifetime && inst->lifetime->acceptsOperations();
    if (stale || busy) {
        ++timer->dropped;
    }
    if (usable && !hidden && !stale && !busy) {
        // 插件回调在它的执行器上跑 (周期/次数记账仍在本线程, 与回调耗时无关)
        auto inFlight = timer->inFlight;
        inFlight->store(true, std::memory_order_release);
        if (!pluginxx::dispatchToPlugin(
                inst,
                "client timer",
                [cb = timer->cb, ud = timer->ud, inFlight] {
                    // 不论回调怎么结束都要放开标志, 否则这个定时器会一直停在"跳过"
                    struct Clear {
                        std::shared_ptr<std::atomic<bool>> flag;
                        ~Clear() {
                            flag->store(false, std::memory_order_release);
                        }
                    } clear{inFlight};
                    cb(ud);
                },
                pluginxx::PluginDispatchOptions{.allowClosing = true, .measure = false}
            )) {
            inFlight->store(false, std::memory_order_release);
            XX_LOGD("[client_plugin] timer callback dropped (instance closing)");
        }
        // 次数递减: 一次性定时器触发后结束, 周期定时器按 repeat 上限限制
        if (timer->repeatMode) {
            if (timer->repeat > 0) {
                --timer->repeat;
            }
            if (timer->repeat <= 0) {
                timer->alive = false;
            }
        } else {
            timer->alive = false;
        }
    }
    if (!timer->alive) {
        // 结束（一次性触发完 / 周期次数用完）就从实例表里移出：句柄是编号，旧句柄
        // 按编号查不到任何定时器，不需要留着对象占住地址
        inst->timers.erase(timer->handleId);
        return;
    }
    armTimer(timer);
}

AgentxxTimer*
    ClientTimerService::setTimer(ClientPluginInstance* inst, const AgentxxTimerSpec* spec) {
    if (!inst || !spec || !spec->on_timer || spec->version != 1
        || !agentxx::plugin::specSizeOk<AgentxxTimerSpec>(spec->struct_size)) {
        return nullptr;
    }
    if (!mgr_->acceptsRegistration(inst)) {
        XX_LOGW("[client_plugin] `{}` set_timer rejected: closing or disabled", inst->name);
        return nullptr;
    }
    if (!animationEnabled_.load(std::memory_order_relaxed)) {
        // 动画等级 Disabled: 拒绝注册 (插件据此降级为静态展示)
        XX_LOGD("[client_plugin] `{}` set_timer rejected: animation disabled", inst->name);
        return nullptr;
    }
    // 能力门控: 与其它 register_* 入口一致 (主程序未声明定时器能力时拒绝)
    if (!mgr_->hostSupportedInterfaces().contains(
            std::string{plugin_interfaces::ClientTimer}
        )) {
        XX_LOGW(
            "[client_plugin] `{}` set_timer rejected: interface agentxx.client.timer unsupported",
            inst->name
        );
        return nullptr;
    }
    // 表内只有还活着的定时器（结束 / 取消即移出），个数就是当前占用
    if (inst->timers.size() >= kTimerMaxPerInstance) {
        XX_LOGW(
            "[client_plugin] `{}` set_timer rejected: too many timers ({})",
            inst->name,
            inst->timers.size()
        );
        return nullptr;
    }
    const auto& executor = mgr_->ioExecutor();
    if (!executor) {
        return nullptr;
    }
    auto impl         = std::make_shared<ClientTimerImpl>(executor);
    impl->inst        = inst->self;
    impl->ownerId     = svToStr(spec->owner_id);
    impl->intervalMs  = std::max<int32_t>(kTimerMinIntervalMs, spec->interval_ms);
    impl->repeatMode  = spec->repeat > 0;
    impl->repeat      = spec->repeat;
    impl->pauseHidden = spec->pause_when_hidden != 0;
    impl->cb          = spec->on_timer;
    impl->ud          = spec->user_data;
    impl->handleId    = ++mgr_->nextClientHandleId_;
    inst->timers.emplace(impl->handleId, impl);
    armTimer(impl);
    return reinterpret_cast<AgentxxTimer*>(static_cast<std::uintptr_t>(impl->handleId));
}

void ClientTimerService::cancelTimer(ClientPluginInstance* inst, AgentxxTimer* timer) {
    if (!inst || !timer) {
        return;
    }
    // 句柄值就是编号：只接受仍在本实例表内的编号（重复取消 / 跨实例 / 已结束的忽略）
    const auto handleId = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(timer));
    const auto it       = inst->timers.find(handleId);
    if (it == inst->timers.end()) {
        return;
    }
    const auto impl = std::move(it->second);
    inst->timers.erase(it);
    if (impl) {
        impl->alive = false;
        impl->timer.cancel();
    }
}

void ClientTimerService::detachInstance(ClientPluginInstance& inst) {
    // 定时器全部取消 (运行时资源; enable 后由插件 start 事务重新注册)
    for (auto& [id, timer] : inst.timers) {
        (void)id;
        if (timer) {
            timer->alive = false;
            timer->timer.cancel();
        }
    }
    inst.timers.clear();
}

bool ClientTimerService::isRegionVisible(std::string_view ownerId) const {
    if (ownerId.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(regionMutex_);
    auto                        it = regionVisibility_.find(std::string{ownerId});
    return (it == regionVisibility_.end()) ? false : it->second;
}

void ClientTimerService::reportRegionVisible(const std::string& id, bool visible) {
    if (id.empty()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(regionMutex_);
        auto [it, inserted] = regionVisibility_.try_emplace(id, visible);
        if (!inserted && it->second == visible) {
            return; // 值未变化: 不产生任何开销
        }
        it->second = visible;
    }
    publishRegionBroadcast();
}

std::map<std::string, bool, std::less<>> ClientTimerService::regionVisibility() const {
    std::lock_guard<std::mutex> lock(regionMutex_);
    return regionVisibility_;
}

void ClientTimerService::reportRegionSize(const std::string& id, int width, int height) {
    if (id.empty() || width <= 0) {
        return;
    }
    // 值未变化时直接返回 (布局每帧都会上报, 只有变化才通知插件)
    {
        std::lock_guard<std::mutex> lock(regionMutex_);
        auto&                       entry = regionSizes_[id];
        entry.id                          = id;
        if (entry.width == width && entry.height == height) {
            return;
        }
        entry.width  = width;
        entry.height = height;
    }
    // 区域尺寸快照先投回 io 线程 (注册表状态只在 io 线程上读写), 由 io 侧的发布路径
    // 再派发到插件执行线程通知订阅者，同时作为 `agentxx.client.regions` 的新值
    publishRegionBroadcast();
}

std::string ClientTimerService::regionBroadcastJson() const {
    auto payload = utilxx_base::Json::object();
    auto regions = utilxx_base::Json::array();
    {
        std::lock_guard<std::mutex> lock(regionMutex_);
        for (const auto& [id, size] : regionSizes_) {
            auto item       = utilxx_base::Json::object();
            item["id"]      = id;
            item["w"]       = size.width;
            item["h"]       = size.height;
            const auto it    = regionVisibility_.find(id);
            item["visible"] = it != regionVisibility_.end() && it->second;
            regions.push_back(std::move(item));
        }
    }
    payload["regions"] = std::move(regions);
    return payload.dump();
}

void ClientTimerService::publishRegionBroadcast() {
    auto executor = mgr_->ioExecutor();
    if (!executor) {
        return;
    }
    const std::string text = regionBroadcastJson();
    auto              self = mgr_->shared_from_this();
    asio::post(executor, [self, text]() {
        self->publishClientChannel(agentxx::plugin::broadcasts::ClientRegions, text);
    });
}

std::vector<ClientRegionSize> ClientTimerService::regionSizes() const {
    std::lock_guard<std::mutex>   lock(regionMutex_);
    std::vector<ClientRegionSize> out;
    out.reserve(regionSizes_.size());
    for (const auto& entry : regionSizes_) {
        out.push_back(entry.second);
    }
    return out;
}

// =====================================================================
// 全局快捷键
// =====================================================================

AgentxxKeybind* ClientKeybindService::registerKeybind(
    ClientPluginInstance*     inst,
    const AgentxxKeybindSpec* spec
) {
    if (!inst || !spec || !spec->on_keybind || spec->version != 1
        || !agentxx::plugin::specSizeOk<AgentxxKeybindSpec>(spec->struct_size)) {
        return nullptr;
    }
    if (!mgr_->acceptsRegistration(inst)) {
        XX_LOGW("[client_plugin] `{}` register_keybind rejected: closing or disabled", inst->name);
        return nullptr;
    }
    const std::string rawKeys = svToStr(spec->keys);
    const std::string keys    = normalizeKeybindSpec(rawKeys);
    if (keys.empty()) {
        XX_LOGW(
            "[client_plugin] `{}` register_keybind rejected: invalid keys `{}`",
            inst->name,
            rawKeys
        );
        return nullptr;
    }
    // 能力门控: 与其它 register_* 入口一致 (主程序未声明快捷键能力时拒绝)
    if (!mgr_->hostSupportedInterfaces().contains(
            std::string{plugin_interfaces::ClientKeybind}
        )) {
        XX_LOGW(
            "[client_plugin] `{}` register_keybind rejected: interface agentxx.client.keybind unsupported",
            inst->name
        );
        return nullptr;
    }
    if (inst->keybindRegs.size() >= kKeybindMaxPerInstance) {
        XX_LOGW("[client_plugin] `{}` register_keybind rejected: too many keybinds", inst->name);
        return nullptr;
    }
    ClientKeybind reg;
    reg.plugin      = inst->name;
    reg.keys        = keys;
    reg.description = svToStr(spec->description);
    reg.handler     = spec->on_keybind;
    reg.ud          = spec->user_data;
    {
        std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
        for (const auto& k : mgr_->uiRegistry_->keybinds) {
            if (k.keys == keys) {
                XX_LOGW("[client_plugin] keybind `{}` rejected: occupied by `{}`", keys, k.plugin);
                // 记录冲突 (供设置弹窗展示"为什么这个快捷键没生效"): 只针对跨插件
                // 占用, 同插件重复注册同一键位属插件自身行为, 不入表
                if (k.plugin != inst->name) {
                    const bool recorded = std::any_of(
                        mgr_->uiRegistry_->keybindConflicts.begin(),
                        mgr_->uiRegistry_->keybindConflicts.end(),
                        [&](const ClientKeybindConflict& c) {
                            return c.keys == keys && c.plugin == inst->name;
                        }
                    );
                    if (!recorded) {
                        auto cur = std::make_shared<ClientUiRegistry>(*mgr_->uiRegistry_);
                        cur->keybindConflicts.push_back(
                            ClientKeybindConflict{keys, inst->name, k.plugin}
                        );
                        mgr_->uiRegistry_ = std::move(cur);
                    }
                }
                return nullptr;
            }
        }
        auto cur = std::make_shared<ClientUiRegistry>(*mgr_->uiRegistry_);
        cur->keybinds.push_back(reg);
        mgr_->uiRegistry_ = std::move(cur);
    }
    inst->keybindRegs.push_back(std::move(reg));

    const std::uint64_t handle = ++mgr_->nextClientHandleId_;
    inst->keybindHandles.emplace(handle, keys);
    return reinterpret_cast<AgentxxKeybind*>(static_cast<std::uintptr_t>(handle));
}

void ClientKeybindService::unregisterKeybind(
    ClientPluginInstance* inst,
    AgentxxKeybind*       bind
) {
    if (!inst || !bind) {
        return;
    }
    // 句柄值就是编号：只接受仍在本实例表内的编号（跨实例 / 已注销 / 已被移除的忽略）
    const auto handleId = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(bind));
    const auto hit      = inst->keybindHandles.find(handleId);
    if (hit == inst->keybindHandles.end()) {
        return;
    }
    const std::string keys = hit->second;
    inst->keybindHandles.erase(hit);
    {
        std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
        auto                        cur = std::make_shared<ClientUiRegistry>(*mgr_->uiRegistry_);
        std::erase_if(cur->keybinds, [&](const ClientKeybind& k) {
            return k.plugin == inst->name && k.keys == keys;
        });
        // 键位空出后相关冲突不再成立 (请求方下次注册可以成功);
        // 请求方自己注销时其记录一并作废
        std::erase_if(cur->keybindConflicts, [&](const ClientKeybindConflict& c) {
            return c.keys == keys || c.plugin == inst->name;
        });
        mgr_->uiRegistry_ = std::move(cur);
    }
    std::erase_if(inst->keybindRegs, [&](const ClientKeybind& k) {
        return k.plugin == inst->name && k.keys == keys;
    });
}

bool ClientKeybindService::hasKeybind(std::string_view keys) const {
    if (keys.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
    for (const auto& k : mgr_->uiRegistry_->keybinds) {
        if (k.keys == keys) {
            return true;
        }
    }
    return false;
}

std::vector<ClientKeybind> ClientKeybindService::keybinds() const {
    std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
    auto                        out = mgr_->uiRegistry_->keybinds;
    std::sort(out.begin(), out.end(), [](const ClientKeybind& a, const ClientKeybind& b) {
        if (a.keys != b.keys) {
            return a.keys < b.keys;
        }
        return a.plugin < b.plugin;
    });
    return out;
}

void ClientKeybindService::postKeybindInvocation(std::string keys) {
    auto self = mgr_->shared_from_this();
    mgr_->postToIo([self, keys = std::move(keys)]() mutable {
        ClientKeybind                         hit;
        bool                                  found = false;
        std::shared_ptr<ClientPluginInstance> inst;
        {
            std::lock_guard<std::mutex> lock(self->uiMutex_);
            for (const auto& k : self->uiRegistry_->keybinds) {
                if (k.keys == keys) {
                    hit   = k;
                    inst  = self->find(k.plugin);
                    found = true;
                    break;
                }
            }
        }
        if (!found || !hit.handler || !inst || !inst->enabled) {
            XX_LOGD("[client_plugin] keybind `{}` not dispatched (unregistered or disabled)", keys);
            return;
        }
        auto instKeep = inst;
        // 插件回调在它的执行器上跑 (按键事件本身已在这条 io 线程上完成查表与代次校验)
        if (!pluginxx::dispatchToPlugin(
                instKeep,
                "client keybind " + keys,
                [handler = hit.handler, ud = hit.ud] {
                    handler(ud);
                },
                pluginxx::PluginDispatchOptions{.allowClosing = true, .measure = false}
            )) {
            XX_LOGD("[client_plugin] keybind `{}` not dispatched (instance closing)", keys);
        }
    });
}

// =====================================================================
// 通用 overlay
// =====================================================================

int32_t
    ClientOverlayService::openOverlay(ClientPluginInstance* inst, const AgentxxOverlaySpec* spec) {
    if (!inst || !spec || spec->version != 1
        || !agentxx::plugin::specSizeOk<AgentxxOverlaySpec>(spec->struct_size)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (!mgr_->acceptsRegistration(inst)) {
        XX_LOGW("[client_plugin] `{}` openOverlay rejected: closing or disabled", inst->name);
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (spec->kind < AGENTXX_OVERLAY_MERMAID || spec->kind > AGENTXX_OVERLAY_CUSTOM) {
        return AGENTXX_RESULT_ERROR_ARG;
    }
    if (!mgr_->hostSupportedInterfaces().contains(
            std::string{plugin_interfaces::ClientOverlay}
        )) {
        XX_LOGW(
            "[client_plugin] open_overlay rejected: interface agentxx.client.overlay unsupported"
        );
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    if (!mgr_->uiAdapter_) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    const std::string title   = svToStr(spec->title);
    const std::string payload = svToStr(spec->payload);
    const std::string options = agentxx::plugin::PluginStringView::empty(&spec->options_json)
                                    ? std::string{"{}"}
                                    : svToStr(spec->options_json);
    if (!acceptUiJsonSize(payload, "open_overlay payload", inst->name)
        || !acceptUiJsonSize(options, "open_overlay options_json", inst->name)) {
        return AGENTXX_RESULT_ERROR_ARG;
    }

    // 非 CUSTOM 类型的 payload 不是块树，不支持绑定
    if (spec->kind != AGENTXX_OVERLAY_CUSTOM) {
        overlay_.reset();
        animation_.store(false, std::memory_order_relaxed);
        mgr_->rebuildWatchDemand();
        mgr_->uiAdapter_->onOverlayOpen(inst->name, spec->kind, title, payload, options);
        return AGENTXX_RESULT_OK;
    }

    // CUSTOM：payload 是界面文档，先按当前广播值求值一次再交出去
    const utilxx_base::Json parsed = parseJsonOrNull(payload);
    if (!parsed.is_object() && !parsed.is_array()) {
        XX_LOGW("[client_plugin] `{}` open_overlay: payload is not a JSON object/array", inst->name);
        return AGENTXX_RESULT_ERROR_JSON;
    }
    UiOverlaySurface surface;
    surface.plugin      = inst->name;
    surface.rawPayload  = payload;
    surface.kind        = spec->kind;
    surface.optionsJson = options;
    surface.data        = pluginxx::ui::dataOf(parsed);
    surface.title       = title;
    if (surface.title.empty()) {
        // 规格没给标题时用文档里的（`{"title": …}`）
        surface.title = pluginxx::ui::parseDocument(parsed).title.resolve();
    }
    surface.topics = ui::refsOfDocument(surface.rawPayload);
    // 打开时的那份内容就是第一个版本
    ui::ClientUiSurfaceValue first = ui::evaluateUiSurfaceDocument(
        mgr_->uiVariables(),
        surface.rawPayload,
        UiScope::overlay(surface.plugin, surface.title, surface.data),
        "overlay"
    );
    surface.resolved     = std::move(first.resolved);
    surface.hasAnimation = first.hasAnimation;
    surface.rev          = 1;
    const std::string finalTitle = surface.title;
    animation_.store(surface.hasAnimation, std::memory_order_relaxed);
    // 依赖换了一批: 旧登记已随 `overlay_` 替换消失, 需求集合全量重算
    overlay_ = std::move(surface);
    mgr_->rebuildWatchDemand();
    // 拷贝字符串后直调 adapter (TUI 实现内部 postToUi, 不阻塞插件)
    mgr_->uiAdapter_->onOverlayOpen(inst->name, spec->kind, finalTitle, first.text, options);
    return AGENTXX_RESULT_OK;
}

void ClientOverlayService::closeOverlay(ClientPluginInstance* inst) {
    if (!inst || !mgr_->uiAdapter_) {
        return;
    }
    // 只清自己的登记：别的插件打开的弹窗不归本插件管
    if (overlay_ && overlay_->plugin == inst->name) {
        overlay_.reset();
        animation_.store(false, std::memory_order_relaxed);
        mgr_->rebuildWatchDemand();
    }
    mgr_->uiAdapter_->onOverlayClose(inst->name);
}

void ClientOverlayService::notifyOverlayDismissed(std::string_view plugin) {
    if (plugin.empty()) {
        return;
    }
    auto        self = mgr_->shared_from_this();
    std::string name{plugin};
    mgr_->postToIo([self, name = std::move(name)]() {
        if (!self->overlay_->overlay_ || self->overlay_->overlay_->plugin != name) {
            return;
        }
        XX_LOGD("[client_plugin] `{}` overlay closed by the client, dropping its bindings", name);
        self->overlay_->overlay_.reset();
        self->overlay_->animation_.store(false, std::memory_order_relaxed);
        self->rebuildWatchDemand();
    });
}

void ClientOverlayService::refreshOverlay() {
    if (!overlay_ || !mgr_->uiAdapter_) {
        return;
    }
    UiOverlaySurface&      surface = *overlay_;
    ui::ClientUiSurfaceValue next   = ui::evaluateUiSurfaceDocument(
        mgr_->uiVariables(),
        surface.rawPayload,
        UiScope::overlay(surface.plugin, surface.title, surface.data),
        "overlay"
    );
    // 值没变就不打扰界面（比较对象是快照本身，不参与下次求值）
    if (!ui::commitUiSurfaceValue(next, surface.resolved, &surface.hasAnimation)) {
        return;
    }
    animation_.store(surface.hasAnimation, std::memory_order_relaxed);
    ++surface.rev;
    mgr_->uiAdapter_->onOverlayUpdated(surface.plugin, next.text, surface.rev);
}

bool ClientOverlayService::detachInstance(std::string_view name) {
    if (!overlay_ || overlay_->plugin != name) {
        return false;
    }
    overlay_.reset();
    animation_.store(false, std::memory_order_relaxed);
    return true;
}

bool ClientOverlayService::hasLiveTopic(std::string_view id) const {
    if (!overlay_) {
        return false;
    }
    const auto& live = overlay_->topics.live;
    return std::find(live.begin(), live.end(), id) != live.end();
}

void ClientOverlayService::appendTopics(std::vector<std::string>& topics) const {
    if (!overlay_) {
        return;
    }
    for (const auto& id : overlay_->topics.all) {
        if (!id.empty() && std::find(topics.begin(), topics.end(), id) == topics.end()) {
            topics.push_back(id);
        }
    }
}

// =====================================================================
// 管理器对外入口 (转发给各服务)
// =====================================================================

AgentxxTimer*
    ClientPluginManager::setTimer(ClientPluginInstance* inst, const AgentxxTimerSpec* spec) {
    return timers_->setTimer(inst, spec);
}

void ClientPluginManager::cancelTimer(ClientPluginInstance* inst, AgentxxTimer* timer) {
    timers_->cancelTimer(inst, timer);
}

bool ClientPluginManager::isRegionVisible(std::string_view ownerId) const {
    return timers_->isRegionVisible(ownerId);
}

void ClientPluginManager::reportRegionVisible(const std::string& id, bool visible) {
    timers_->reportRegionVisible(id, visible);
}

std::map<std::string, bool, std::less<>> ClientPluginManager::regionVisibility() const {
    return timers_->regionVisibility();
}

void ClientPluginManager::setAnimationEnabled(bool enabled) {
    timers_->setAnimationEnabled(enabled);
}

bool ClientPluginManager::animationEnabled() const {
    return timers_->animationEnabled();
}

AgentxxKeybind* ClientPluginManager::registerKeybind(
    ClientPluginInstance*     inst,
    const AgentxxKeybindSpec* spec
) {
    return keybinds_->registerKeybind(inst, spec);
}

void ClientPluginManager::unregisterKeybind(ClientPluginInstance* inst, AgentxxKeybind* bind) {
    keybinds_->unregisterKeybind(inst, bind);
}

bool ClientPluginManager::hasKeybind(std::string_view keys) const {
    return keybinds_->hasKeybind(keys);
}

std::vector<ClientKeybind> ClientPluginManager::keybinds() const {
    return keybinds_->keybinds();
}

void ClientPluginManager::postKeybindInvocation(std::string keys) {
    keybinds_->postKeybindInvocation(std::move(keys));
}

int32_t
    ClientPluginManager::openOverlay(ClientPluginInstance* inst, const AgentxxOverlaySpec* spec) {
    return overlay_->openOverlay(inst, spec);
}

void ClientPluginManager::closeOverlay(ClientPluginInstance* inst) {
    overlay_->closeOverlay(inst);
}

void ClientPluginManager::notifyOverlayDismissed(std::string_view plugin) {
    overlay_->notifyOverlayDismissed(plugin);
}

bool ClientPluginManager::uiOverlayHasAnimation() const {
    return overlay_->hasAnimation();
}

void ClientPluginManager::reportRegionSize(const std::string& id, int width, int height) {
    timers_->reportRegionSize(id, width, height);
}

void ClientPluginManager::publishRegionBroadcast() {
    timers_->publishRegionBroadcast();
}

std::string ClientPluginManager::regionBroadcastJson() const {
    return timers_->regionBroadcastJson();
}

std::vector<ClientRegionSize> ClientPluginManager::regionSizes() const {
    return timers_->regionSizes();
}

} // namespace plugin
} // namespace agentxx
