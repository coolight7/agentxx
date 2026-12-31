#include "agentxx-client/io/tui/tui_plugin_ui_adapter.h"

#include "agentxx-client/io/tui/components/sidebar.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/scrollable.h"
#include "agentxx-client/io/tui/ui_components.h"
#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/client/client_plugin_manager.h"
#include "agentxx/plugin/client/client_ui_content.h"
#include "asio/as_tuple.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "ftxui/component/event.hpp"
#include "pluginxx/ui.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "agent_tui_internal.h"

namespace agentxx::client {

using namespace ftxui;
using namespace agentxx::client::tui_detail;

namespace {

/// 描述里某个折叠分组的缺省展开状态 (找不到返回空)
std::optional<bool> findCollapseDefault(
    const std::vector<pluginxx::ui::ItemPtr>& items,
    const std::string&                         id
) {
    for (const auto& item : items) {
        if (item == nullptr) {
            continue;
        }
        if (const auto* collapse = pluginxx::ui::as<pluginxx::ui::CollapseItem>(*item);
            collapse != nullptr && collapse->id == id) {
            return collapse->expanded;
        }
        if (auto found = findCollapseDefault(item->children, id); found.has_value()) {
            return found;
        }
    }
    return std::nullopt;
}

} // namespace

TuiPluginUiAdapter::TuiPluginUiAdapter(TuiPluginUiHost host, TuiPluginUiState& state) :
    host_(std::move(host)),
    state_(state) {}


void TuiPluginUiAdapter::reportSidebarRegionVisibility() {
    auto mgr = host_.pluginManager();
    if (!mgr || !host_.sidebar()) {
        return;
    }
    bool panelActive = false;
    // 面板: 只有当前激活 tab 的内容被渲染 (其余"不可见" → 关联定时器暂停)
    if (auto uiSnap = mgr->uiContentSnapshot()) {
        for (const auto& content : uiSnap->contentsOn(agentxx::plugin::kClientUiSlotPanel)) {
            const bool active = host_.sidebar()->isTabActive(content->id);
            mgr->reportRegionVisible(content->id, active);
            panelActive = panelActive || active;
        }
        // Info 段落: 侧边栏 Info tab 激活时整体可见
        const bool infoVisible = host_.sidebar()->isTabActive(kSidebarInfoTabId);
        for (const auto& content : uiSnap->contentsOn(agentxx::plugin::kClientUiSlotInfo)) {
            mgr->reportRegionVisible(content->id, infoVisible);
        }
    }
    // 面板打开才请插件生成内容，关掉后撤下；没有面板 tab 被激活时一并撤下
    syncPluginPanelSlotMount(panelActive);
}

void TuiPluginUiAdapter::syncPluginPanelSlotMount(bool mounted) {
    if (state_.panelSlotMounted == mounted) {
        return;
    }
    state_.panelSlotMounted = mounted;
    auto mgr                = host_.pluginManager();
    if (!mgr) {
        return;
    }
    // 管理器把调用投到 client io 线程，内容运行时只在那边用
    if (mounted) {
        mgr->attachUiSlot(agentxx::plugin::kClientUiSlotPanel);
    } else {
        mgr->detachUiSlot(agentxx::plugin::kClientUiSlotPanel);
    }
}

void TuiPluginUiAdapter::reportOverlayVisible(bool visible) {
    auto mgr = host_.pluginManager();
    if (!mgr) {
        return;
    }
    mgr->reportRegionVisible(std::string{AGENTXX_CLIENT_OVERLAY_OWNER}, visible);
}

void TuiPluginUiAdapter::addPluginPanelTab(const std::string& id, const std::string& title) {
    // UI 线程调用 (适配器经 postToUi 投递); 侧边栏组件为 UI 线程独占组件
    if (!host_.sidebar() || host_.sidebar()->hasTab(id)) {
        return;
    }
    host_.sidebar()->addTab(id, title, [this, id]() {
        return renderPluginPanel(id);
    });
    host_.postRedraw();
}

void TuiPluginUiAdapter::removePluginPanelTab(const std::string& id) {
    // UI 线程调用 (适配器经 postToUi 投递); 侧边栏组件为 UI 线程独占组件
    if (!host_.sidebar()) {
        return;
    }
    host_.sidebar()->removeTab(id);
    // 内容已不存在: 连同它的渲染缓存一起释放 (元素与 markdown 渲染器)
    state_.dropContent(
        TuiPluginUiState::contentKeyOf(agentxx::plugin::kClientUiSlotPanel, id)
    );
    host_.postRedraw();
}

const UiContentRender& TuiPluginUiAdapter::pluginContentRender(
    const agentxx::plugin::ClientUiContentView& content,
    int                                         width,
    const agentxx::plugin::ClientUiRegistry*    registry
) {
    // 缓存键: 插槽 + 内容 id (同一短名可能同时出现在面板与 Info 两个插槽上)
    const std::string contentKey = TuiPluginUiState::contentKeyOf(content.slot, content.id);

    UiContentKey inputs;
    inputs.rev         = content.rev;
    // 文档变了也要重建，比如版本相同但引用到的值变了：快照按值记忆化，
    // 同一份输入是同一个文档版本；这里不用指针，地址会被新文档重用
    inputs.documentVersion = content.documentVersion;
    inputs.width           = width;
    inputs.uiVersion       = state_.contentVersion;
    // 折叠展开状态等只影响本归属的输入变化: 只让这一份重建
    inputs.ownerVersion    = state_.ownerVersionOf(content.id);
    // 注册表快照按版本号比 (快照每次替换 +1), 不存快照指针
    inputs.registryVersion = registry ? registry->version : 0;
    // 表单状态版本要在判定缓存前读: 用户改了控件值/勾选/选中项或焦点移动,
    // 下一帧就要按新状态重建 (控件值由主程序维护, 内容版本不会因此变化)
    const auto formIt  = state_.forms.find(content.id);
    inputs.formVersion = (formIt == state_.forms.end()) ? 0 : formIt->second.state.version;
    // 有每帧值的内容每帧重建一次: 否则值定格在构建时的那一帧
    const auto framesIt = state_.frameValues.find(contentKey);
    if (framesIt != state_.frameValues.end() && framesIt->second) {
        inputs.frame = ++state_.frameSerial;
    }

    bool  rebuilt = false;
    auto& render  = state_.contentCache.get(
        contentKey,
        inputs,
        [&](UiContentRender& out) {
            // 表单状态: 按最新描述初始化并保留用户已编辑的值 (含控件状态清理)
            // 表单自己持有一份组件树 (描述层文档可能被别处共享, 而组件项只能有一个所有者)
            std::vector<pluginxx::ui::ItemPtr> blocks
                = content.document ? pluginxx::ui::cloneItems(content.document->blocks)
                                   : std::vector<pluginxx::ui::ItemPtr>{};
            auto& form = formFor(content.id, content.plugin, std::move(blocks));

            agentxx::client::UiRenderCtx rc;
            rc.theme    = &host_.theme();
            rc.width    = width;
            rc.indent   = 0;
            rc.plugin   = content.plugin;
            rc.ownerId  = content.id;
            rc.registry = registry;
            rc.form     = &form.state;
            rc.collapseExpanded
                = [this, ownerId = content.id](const std::string& id, bool defaultValue) {
                      return collapseExpanded(ownerId, id, defaultValue);
                  };

            agentxx::client::UiRenderResult res;
            renderItems(form.items, rc, res);

            size_t lines = 0;
            out.builders = std::move(res.builders);
            out.items.reserve(res.rows.size());
            for (auto& row : res.rows) {
                lines += std::max<size_t>(1, row.lines);
                ScrollItem item;
                item.element = std::move(row.element);
                item.hits    = std::move(row.regions);
                out.items.push_back(std::move(item));
            }
            out.lines             = static_cast<int>(lines);
            out.hasPerFrameValues = pluginxx::ui::hasPerFrameValues(form.items);
        },
        &rebuilt
    );
    if (rebuilt) {
        // 记下这份内容要不要每帧重建 (下一次求缓存键时用)
        state_.frameValues[contentKey] = render.hasPerFrameValues;
        // 上报可用尺寸: 值变化时主程序向插件投递 UI_LAYOUT 事件 (插件按宽度重排)。
        // 尺寸由内容与宽度决定, 两者都在缓存键里, 所以只在重建后上报。
        if (auto mgr = host_.pluginManager()) {
            mgr->reportRegionSize(content.id, width, render.lines);
        }
    }
    return render;
}

std::vector<ScrollItem> TuiPluginUiAdapter::renderPluginPanel(const std::string& panelId) {
    // UI 线程调用 (侧边栏 tab render 回调); 读取注册表快照 (短锁拷贝 shared_ptr)
    // 内容渲染统一走共享组件层 (ui_components.h): 面板与 Info 段落/装饰/overlay/
    // 中断内容块使用同一实现, 新增组件只需改那一处
    auto mgr = host_.pluginManager();
    if (!mgr) {
        return {};
    }
    auto reg = mgr->uiRegistrySnapshot();
    // 内容来源: 声明式注册表 (面板 tab 按同一个内容 id 建)
    std::shared_ptr<const agentxx::plugin::ClientUiSnapshot> uiSnap = mgr->uiContentSnapshot();
    const agentxx::plugin::ClientUiContentView* content
        = uiSnap ? uiSnap->contentOf(agentxx::plugin::kClientUiSlotPanel, panelId) : nullptr;
    if (content == nullptr) {
        return {};
    }

    // 可用宽度: 内容区宽度 (已扣除侧边栏内边距与滚动条占位)
    int avail = 0;
    if (host_.sidebar()) {
        if (auto* scroll = host_.sidebar()->contentScrollable(); scroll != nullptr) {
            avail = scroll->contentWidth();
        }
    }
    if (avail <= 0) {
        avail = host_.sidebar() ? host_.sidebar()->width() - 4 : 40;
    }

    // 复制一份子项: 元素指针是与缓存共用的同一批 (元素本身不重建), 滚动容器的
    // 高度缓存因此保持有效
    return pluginContentRender(*content, avail, reg.get()).items;
}

bool TuiPluginUiAdapter::collapseExpanded(
    const std::string& ownerId,
    const std::string& id,
    bool               defaultValue
) {
    // 渲染只读: 未点击过的分组直接用描述缺省值, 不往状态表里写 (点击才写)
    auto it = state_.collapseStates.find(ownerId + ":" + id);
    return it == state_.collapseStates.end() ? defaultValue : it->second;
}

TuiPluginUiState::FormData& TuiPluginUiAdapter::formFor(
    const std::string&                 ownerId,
    const std::string&                 plugin,
    std::vector<pluginxx::ui::ItemPtr> items
) {
    auto& data  = state_.forms[ownerId];
    data.plugin = plugin;
    data.items  = std::move(items);
    // 按描述补齐控件状态 (已初始化的控件保留用户输入)
    agentxx::client::initFormState(data.state, data.items);
    // 清理描述中已不存在的控件状态 (内容更新后不残留)
    const auto ids = agentxx::client::collectControlIds(data.items);
    for (auto it = data.state.controls.begin(); it != data.state.controls.end();) {
        const bool exists = std::find(ids.begin(), ids.end(), it->first) != ids.end();
        it                = exists ? std::next(it) : data.state.controls.erase(it);
    }
    if (!data.state.focusedId.empty()
        && std::find(ids.begin(), ids.end(), data.state.focusedId) == ids.end()) {
        data.state.focusedId.clear();
    }
    return data;
}

bool TuiPluginUiAdapter::submitSidebarForm(const std::string& ownerId, const std::string& plugin) {
    auto it = state_.forms.find(ownerId);
    if (it == state_.forms.end()) {
        return false;
    }
    auto& form = it->second;
    if (!agentxx::client::validateForm(form.items, form.state)) {
        host_.postRedraw();
        return true;
    }
    const std::string values = agentxx::client::formValues(form.items, form.state).dump();
    if (auto mgr = host_.pluginManager()) {
        auto           reg = mgr->uiRegistrySnapshot();
        const uint64_t gen = reg ? reg->generationOf(plugin) : 0;
        mgr->dispatchAction(
            plugin,
            ownerId,
            std::string{agentxx::client::kFormSubmitActionId},
            values,
            gen
        );
    }
    return true;
}

bool TuiPluginUiAdapter::cancelSidebarForm(const std::string& ownerId, const std::string& plugin) {
    if (auto mgr = host_.pluginManager()) {
        auto           reg = mgr->uiRegistrySnapshot();
        const uint64_t gen = reg ? reg->generationOf(plugin) : 0;
        mgr->dispatchAction(
            plugin,
            ownerId,
            std::string{agentxx::client::kFormCancelActionId},
            "{}",
            gen
        );
    }
    return true;
}

bool TuiPluginUiAdapter::handleSidebarFormKey(const ftxui::Event& event) {
    if (state_.formFocusedOwner.empty()) {
        return false;
    }
    auto it = state_.forms.find(state_.formFocusedOwner);
    if (it == state_.forms.end() || it->second.state.focusedId.empty()) {
        state_.formFocusedOwner.clear();
        return false;
    }
    auto& form = it->second;
    // 回车: 焦点在控件上时视为提交整份表单
    if (event == Event::Return) {
        const std::string owner  = state_.formFocusedOwner;
        const std::string plugin = form.plugin;
        state_.formFocusedOwner.clear();
        submitSidebarForm(owner, plugin);
        host_.postRedraw();
        return true;
    }
    if (agentxx::client::handleFormKeyInput(form.items, form.state, event)) {
        if (form.state.focusedId.empty()) {
            state_.formFocusedOwner.clear();
        }
        host_.postRedraw();
        return true;
    }
    return false;
}

bool TuiPluginUiAdapter::handleSidebarRegionClick(const ftxui::Mouse& mouse) {
    if (!host_.sidebar()) {
        return false;
    }
    auto* scroll = host_.sidebar()->contentScrollable();
    if (scroll == nullptr) {
        return false;
    }
    size_t index  = 0;
    int    localX = 0;
    int    localY = 0;
    if (!scroll->hitTestItem(mouse.x, mouse.y, index, localX, localY)) {
        return false;
    }
    const auto& items = scroll->items();
    if (index >= items.size()) {
        return false;
    }
    const auto* region = matchUiHitRegion(items[index].hits, localX, localY);
    if (region == nullptr) {
        return false;
    }
    if (region->kind == UiHitRegionKind::Collapse) {
        // 折叠标题: 翻转主程序维护的展开状态, 下一帧按新状态渲染
        const std::string key = region->ownerId + ":" + region->id;
        auto              it  = state_.collapseStates.find(key);
        bool              cur = true;
        if (it != state_.collapseStates.end()) {
            cur = it->second;
        } else if (auto formIt = state_.forms.find(region->ownerId);
                   formIt != state_.forms.end()) {
            // 没点击过时以描述里的缺省值为当前值
            cur = findCollapseDefault(formIt->second.items, region->id).value_or(true);
        }
        state_.collapseStates[key] = !cur;
        // 展开状态是这一个归属内容的一项渲染输入: 只让它重建
        state_.bumpOwnerVersion(region->ownerId);
        host_.postRedraw();
        return true;
    }
    if (region->kind == UiHitRegionKind::Action) {
        if (auto mgr = host_.pluginManager()) {
            // 实例代次从当前快照复查: 插件重载后旧点击被丢弃
            auto           reg = mgr->uiRegistrySnapshot();
            const uint64_t gen = reg ? reg->generationOf(region->plugin) : 0;
            mgr->dispatchAction(region->plugin, region->ownerId, region->id, region->arg, gen);
        }
        return true;
    }
    // 表单控件与提交行: 状态由主程序维护, 结果经动作通道回传
    auto formIt = state_.forms.find(region->ownerId);
    if (formIt == state_.forms.end()) {
        return false;
    }
    auto& form = formIt->second;
    if (region->kind == UiHitRegionKind::Form) {
        const auto action = agentxx::client::handleFormControlHit(
            form.items,
            form.state,
            region->id,
            region->sub
        );
        if (action == agentxx::client::UiFormAction::None) {
            return false;
        }
        state_.formFocusedOwner = region->ownerId;
        if (action == agentxx::client::UiFormAction::Submit) {
            // 点击即提交 (commitOnPick): 先校验再回传
            submitSidebarForm(region->ownerId, region->plugin);
        }
        host_.postRedraw();
        return true;
    }
    if (region->kind == UiHitRegionKind::FormSubmit) {
        const auto action = agentxx::client::handleFormSubmitHit(region->id);
        state_.formFocusedOwner.clear();
        if (action == agentxx::client::UiFormAction::Submit) {
            submitSidebarForm(region->ownerId, region->plugin);
        } else if (action == agentxx::client::UiFormAction::Cancel) {
            cancelSidebarForm(region->ownerId, region->plugin);
        }
        host_.postRedraw();
        return true;
    }
    return false;
}

void TuiPluginUiAdapter::startUiAnimationTicker() {
    auto weak = weak_from_this();
    asio::co_spawn(
        host_.executor(),
        [weak]() -> asio::awaitable<void> {
            asio::steady_timer timer(co_await asio::this_coro::executor);
            for (;;) {
                timer.expires_after(kUiAnimationTick);
                co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
                auto self = weak.lock();
                if (!self || !self->host_.running()) {
                    co_return;
                }
                // 动画等级关闭时不白耗 CPU，与插件定时器的门控一致
                if (!TUISettings::instance().isAnimationEnabled(AnimationLevel::Low)) {
                    continue;
                }
                if (!self->hasUiAnimation()) {
                    continue;
                }
                self->host_.postRedraw();
            }
        },
        asio::detached
    );
}

bool TuiPluginUiAdapter::hasUiAnimation() const {
    const auto mgr = host_.pluginManager();
    if (!mgr) {
        return false;
    }
    // 弹窗里的加载动画，即 Spinner 或 Collapse.loading，也要按帧重绘
    if (mgr->uiOverlayHasAnimation()) {
        return true;
    }
    const auto snapshot = mgr->uiContentSnapshot();
    if (!snapshot) {
        return false;
    }
    // 内容在推快照时已按块树算好这个标记, 这里只看标志
    for (const auto& content : snapshot->contents) {
        if (content->hasAnimation) {
            return true;
        }
    }
    return false;
}

} // namespace agentxx::client
