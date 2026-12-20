#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx-client/io/tui/components/input_bar.h"
#include "agentxx-client/io/tui/components/message_list.h"
#include "agentxx-client/io/tui/components/overlays.h"
#include "agentxx-client/io/tui/components/sidebar.h"
#include "agentxx-client/io/tui/components/status_bar.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/plugin_ui_items.h"
#include "agentxx-client/io/tui/surface.h"
#include "agentxx-client/io/tui/tui_keybind.h"
#include "agentxx-client/mode_runners.h"
#include "agentxx-client/update_check.h"
#include "agentxx-client/util/clipboard.h"
#include "agentxx-client/util/console_state.h"
#include "agentxx-client/util/open_url.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/agent/config_writer.h"
#include "agentxx/agent/io/model_wire.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/model_registry.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/util/exception.h"
#include "pluginxx/ui/value.h"
#include "asio/as_tuple.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "ftxui/component/event.hpp"
#include "ftxui/component/loop.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/terminal.hpp"
#include "neograph/graph/cancel.h"
#include "utilxx/crypto.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <tuple>

#include "agent_tui_internal.h"

namespace agentxx::client {

using namespace ftxui;
using namespace agentxx::client::tui_detail;

// 插件 UI 适配 (UI 线程): 声明式内容的渲染缓存与面板/Info 段落、插件表单的
// 控件状态与提交、侧边栏区域点击与折叠态、插件面板的增删与可见性上报; 协议与
// 请求应答在 agent_tui_endpoint.cpp, 界面动作在 agent_tui_ui_actions.cpp, 更新检查在
// agent_tui_update.cpp, 线程与组件树生命周期在 agent_tui.cpp

void TUIClientAgentIO::reportSidebarRegionVisibility() {
    auto mgr = pluginManager_;
    if (!mgr || !sidebar_) {
        return;
    }
    bool panelActive = false;
    // 面板: 只有当前激活 tab 的内容被渲染 (其余"不可见" → 关联定时器暂停)
    if (auto uiSnap = mgr->uiContentSnapshot()) {
        for (const auto& content : uiSnap->contentsOn(agentxx::plugin::kClientUiSlotPanel)) {
            const bool active = sidebar_->isTabActive(content->id);
            mgr->reportRegionVisible(content->id, active);
            panelActive = panelActive || active;
        }
        // Info 段落: 侧边栏 Info tab 激活时整体可见
        const bool infoVisible = sidebar_->isTabActive(kInfoTabId);
        for (const auto& content : uiSnap->contentsOn(agentxx::plugin::kClientUiSlotInfo)) {
            mgr->reportRegionVisible(content->id, infoVisible);
        }
    }
    // 面板打开才请插件生成内容（关掉后撤下）；没有面板 tab 被激活时一并撤下
    syncPluginPanelSlotMount(panelActive);
}

void TUIClientAgentIO::syncPluginPanelSlotMount(bool mounted) {
    if (pluginUi_.panelSlotMounted == mounted) {
        return;
    }
    pluginUi_.panelSlotMounted = mounted;
    auto mgr                = pluginManager_;
    if (!mgr) {
        return;
    }
    // 管理器把调用投到 client io 线程（内容运行时只在那边用）
    if (mounted) {
        mgr->attachUiSlot(agentxx::plugin::kClientUiSlotPanel);
    } else {
        mgr->detachUiSlot(agentxx::plugin::kClientUiSlotPanel);
    }
}

void TUIClientAgentIO::refreshRenderContext() {
    ctx_.state      = &sharedState_;
    ctx_.frameState = sharedState_.readSnapshot();
    if (ctx_.frameState) {
        // client 插件 UI 注册表快照 (命令/快捷键/动作绑定/工具消息装饰; 渲染期无锁读)
        ctx_.frameState->pluginRegistry
            = pluginManager_ ? pluginManager_->uiRegistrySnapshot() : nullptr;
        // 声明式界面快照 (状态栏 / 面板 / Info 段落的内容)
        ctx_.frameState->uiContent
            = pluginManager_ ? pluginManager_->uiContentSnapshot() : nullptr;
    }
}

void TUIClientAgentIO::reportOverlayVisible(bool visible) {
    auto mgr = pluginManager_;
    if (!mgr) {
        return;
    }
    mgr->reportRegionVisible(std::string{AGENTXX_CLIENT_OVERLAY_OWNER}, visible);
}

void TUIClientAgentIO::addPluginPanelTab(const std::string& id, const std::string& title) {
    // UI 线程调用 (适配器经 postToUi 投递); sidebar_ 为 UI 线程独占组件
    if (!sidebar_ || sidebar_->hasTab(id)) {
        return;
    }
    sidebar_->addTab(id, title, [this, id]() {
        return renderPluginPanel(id);
    });
    postRedraw();
}

void TUIClientAgentIO::removePluginPanelTab(const std::string& id) {
    // UI 线程调用 (适配器经 postToUi 投递); sidebar_ 为 UI 线程独占组件
    if (!sidebar_) {
        return;
    }
    sidebar_->removeTab(id);
    // 内容已不存在: 连同它的渲染缓存一起释放 (元素与 markdown 渲染器)
    pluginUi_.contentCache.erase(std::string{agentxx::plugin::kClientUiSlotPanel} + "|" + id);
    pluginUi_.frameValues.erase(std::string{agentxx::plugin::kClientUiSlotPanel} + "|" + id);
    postRedraw();
}

const UiContentRender& TUIClientAgentIO::pluginContentRender(
    const agentxx::plugin::ClientUiContentView& content,
    int                                         width,
    const agentxx::plugin::ClientUiRegistry*    registry
) {
    // 缓存键: 插槽 + 内容 id (同一短名可能同时出现在面板与 Info 两个插槽上)
    const std::string contentKey = content.slot + "|" + content.id;

    UiContentKey inputs;
    inputs.rev         = content.rev;
    // 文档变了（同版本但引用到的值变了）也要重建：快照按值记忆化，
    // 同一份输入是同一个文档版本（不用指针，地址会被新文档重用）
    inputs.documentVersion = content.documentVersion;
    inputs.width       = width;
    inputs.uiVersion   = pluginUi_.contentVersion;
    inputs.registry    = registry;
    // 表单状态版本要在判定缓存前读: 用户改了控件值/勾选/选中项或焦点移动,
    // 下一帧就要按新状态重建 (控件值由主程序维护, 内容版本不会因此变化)
    const auto formIt  = pluginUi_.forms.find(content.id);
    inputs.formVersion = (formIt == pluginUi_.forms.end()) ? 0 : formIt->second.state.version;
    // 有每帧值的内容每帧重建一次: 否则值定格在构建时的那一帧
    const auto framesIt = pluginUi_.frameValues.find(contentKey);
    if (framesIt != pluginUi_.frameValues.end() && framesIt->second) {
        inputs.frame = ++pluginUi_.frameSerial;
    }

    return pluginUi_.contentCache.get(contentKey, inputs, [&](UiContentRender& out) {
        // 表单状态: 按最新描述初始化并保留用户已编辑的值 (含控件状态清理)
        static const std::vector<pluginxx::ui::Item> kNoBlocks;
        const std::vector<pluginxx::ui::Item>& blocks
            = content.document ? content.document->blocks : kNoBlocks;
        auto& form = formFor(content.id, content.plugin, blocks);
        // 记下这份内容要不要每帧重建 (下一次求缓存键时用)
        pluginUi_.frameValues[contentKey] = pluginxx::ui::hasPerFrameValues(form.items);

        agentxx::client::UiRenderCtx rc;
        rc.theme            = &theme_;
        rc.width            = width;
        rc.indent           = 0;
        rc.plugin           = content.plugin;
        rc.ownerId          = content.id;
        rc.registry         = registry;
        rc.form             = &form.state;
        rc.collapseExpanded = [this, ownerId = content.id](const std::string& id, bool defaultValue) {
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
        // 上报可用尺寸: 值变化时主程序向插件投递 UI_LAYOUT 事件 (插件按宽度重排)。
        // 只在重建时上报 —— 尺寸由内容与宽度决定, 两者都在缓存键里。
        if (auto mgr = pluginManager_) {
            mgr->reportRegionSize(content.id, width, static_cast<int>(lines));
        }
    });
}

std::vector<ScrollItem> TUIClientAgentIO::renderPluginPanel(const std::string& panelId) {
    // UI 线程调用 (侧边栏 tab render 回调); 读取注册表快照 (短锁拷贝 shared_ptr)
    // 内容渲染统一走共享组件层 (ui_components.h): 面板与 Info 段落/装饰/overlay/
    // 中断内容块使用同一实现, 新增组件只需改那一处
    auto mgr = pluginManager_;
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
    if (sidebar_) {
        if (auto* scroll = sidebar_->contentScrollable(); scroll != nullptr) {
            avail = scroll->contentWidth();
        }
    }
    if (avail <= 0) {
        avail = sidebar_ ? sidebar_->width() - 4 : 40;
    }

    // 复制一份子项: 元素指针是与缓存共用的同一批 (元素本身不重建), 滚动容器的
    // 高度缓存因此保持有效
    return pluginContentRender(*content, avail, reg.get()).items;
}

bool TUIClientAgentIO::collapseExpanded(
    const std::string& ownerId,
    const std::string& id,
    bool               defaultValue
) {
    const std::string key = ownerId + ":" + id;
    auto              it  = pluginUi_.collapseStates.find(key);
    if (it != pluginUi_.collapseStates.end()) {
        return it->second;
    }
    // 首次渲染时按描述缺省值登记 (点击切换后以登记值为准)
    pluginUi_.collapseStates.emplace(key, defaultValue);
    return defaultValue;
}

TuiPluginUiState::FormData& TUIClientAgentIO::formFor(
    const std::string&              ownerId,
    const std::string&              plugin,
    std::vector<pluginxx::ui::Item> items
) {
    auto& data  = pluginUi_.forms[ownerId];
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

bool TUIClientAgentIO::submitSidebarForm(const std::string& ownerId, const std::string& plugin) {
    auto it = pluginUi_.forms.find(ownerId);
    if (it == pluginUi_.forms.end()) {
        return false;
    }
    auto& form = it->second;
    if (!agentxx::client::validateForm(form.items, form.state)) {
        postRedraw();
        return true;
    }
    const std::string values = agentxx::client::formValues(form.items, form.state).dump();
    if (auto mgr = pluginManager_) {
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

bool TUIClientAgentIO::cancelSidebarForm(const std::string& ownerId, const std::string& plugin) {
    if (auto mgr = pluginManager_) {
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

bool TUIClientAgentIO::handleSidebarFormKey(const ftxui::Event& event) {
    if (pluginUi_.formFocusedOwner.empty()) {
        return false;
    }
    auto it = pluginUi_.forms.find(pluginUi_.formFocusedOwner);
    if (it == pluginUi_.forms.end() || it->second.state.focusedId.empty()) {
        pluginUi_.formFocusedOwner.clear();
        return false;
    }
    auto& form = it->second;
    // 回车: 焦点在控件上时视为提交整份表单
    if (event == Event::Return) {
        const std::string owner  = pluginUi_.formFocusedOwner;
        const std::string plugin = form.plugin;
        pluginUi_.formFocusedOwner.clear();
        submitSidebarForm(owner, plugin);
        postRedraw();
        return true;
    }
    if (agentxx::client::handleFormKeyInput(form.items, form.state, event)) {
        if (form.state.focusedId.empty()) {
            pluginUi_.formFocusedOwner.clear();
        }
        postRedraw();
        return true;
    }
    return false;
}

bool TUIClientAgentIO::handleSidebarRegionClick(const ftxui::Mouse& mouse) {
    if (!sidebar_) {
        return false;
    }
    auto* scroll = sidebar_->contentScrollable();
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
        auto              it  = pluginUi_.collapseStates.find(key);
        const bool        cur = (it == pluginUi_.collapseStates.end()) ? true : it->second;
        pluginUi_.collapseStates[key]  = !cur;
        // 展开状态是插件内容渲染的一项输入 (内容版本与表单版本都不会变)
        touchUiContentVersion();
        postRedraw();
        return true;
    }
    if (region->kind == UiHitRegionKind::Action) {
        if (auto mgr = pluginManager_) {
            // 实例代次从当前快照复查: 插件重载后旧点击被丢弃
            auto           reg = mgr->uiRegistrySnapshot();
            const uint64_t gen = reg ? reg->generationOf(region->plugin) : 0;
            mgr->dispatchAction(region->plugin, region->ownerId, region->id, region->arg, gen);
        }
        return true;
    }
    // 表单控件与提交行: 状态由主程序维护, 结果经动作通道回传
    auto formIt = pluginUi_.forms.find(region->ownerId);
    if (formIt == pluginUi_.forms.end()) {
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
        pluginUi_.formFocusedOwner = region->ownerId;
        if (action == agentxx::client::UiFormAction::Submit) {
            // 点击即提交 (commitOnPick): 先校验再回传
            submitSidebarForm(region->ownerId, region->plugin);
        }
        postRedraw();
        return true;
    }
    if (region->kind == UiHitRegionKind::FormSubmit) {
        const auto action = agentxx::client::handleFormSubmitHit(region->id);
        pluginUi_.formFocusedOwner.clear();
        if (action == agentxx::client::UiFormAction::Submit) {
            submitSidebarForm(region->ownerId, region->plugin);
        } else if (action == agentxx::client::UiFormAction::Cancel) {
            cancelSidebarForm(region->ownerId, region->plugin);
        }
        postRedraw();
        return true;
    }
    return false;
}

void TUIClientAgentIO::startUiAnimationTicker() {
    auto weak = weak_from_this();
    asio::co_spawn(
        ex_,
        [weak]() -> asio::awaitable<void> {
            asio::steady_timer timer(co_await asio::this_coro::executor);
            for (;;) {
                timer.expires_after(kUiAnimationTick);
                co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
                auto self = weak.lock();
                if (!self || !self->running()) {
                    co_return;
                }
                // 动画等级关闭时不白耗 CPU（与插件定时器的门控一致）
                if (!TUISettings::instance().isAnimationEnabled(AnimationLevel::Low)) {
                    continue;
                }
                if (!self->hasUiAnimation()) {
                    continue;
                }
                self->postRedraw();
            }
        },
        asio::detached
    );
}

bool TUIClientAgentIO::hasUiAnimation() const {
    const auto mgr = pluginManager_;
    if (!mgr) {
        return false;
    }
    // 弹窗里的加载动画（Spinner / Collapse.loading）也要按帧重绘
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
