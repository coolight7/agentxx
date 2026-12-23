#include "agentxx-client/io/tui/components/overlays.h"
#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/plugin_ui_items.h"
#include "agentxx-client/io/tui/surface.h"
#include "agentxx-client/io/tui/text_layout.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/plugin/builtin_plugins.h"
#include "agentxx/util/exception.h"
#include "ftxui/component/component.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/terminal.hpp"
#include "pluginxx/ui.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include "fmt/format.h"
#include <algorithm>
#include <filesystem>
#include <markdown/dom_builder.hpp>
#include <markdown/parser.hpp>
#include <markdown/state_diagram.hpp>
#include <markdown/text_utils.hpp>

#if XX_IS_WIN_D
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif XX_IS_MACOS_D || XX_IS_IOS_D
#include <mach-o/dyld.h> // _NSGetExecutablePath
#include <vector>
#endif

#include "overlays_internal.h"

namespace agentxx::client {

using namespace ftxui;

// ---------------------------------------------------------------------------
// 弹窗  面性风格外框见 [surface.h](/agent/client/include/agentxx-client/io/tui/surface.h):
// 标题栏/内容区/底部提示栏以不同背景色区分, 不使用边框与分割线。
// ---------------------------------------------------------------------------

using namespace agentxx::client::overlay_detail;

// ---------------------------------------------------------------------------
// KeybindListOverlay
// ---------------------------------------------------------------------------

namespace {

/// 键位列宽度上限 (键位描述通常很短; 超长时按显示列宽截断, 避免挤掉说明)
constexpr int kKeybindKeyColumnMax = 18;

/// 键位列宽度 (取最长键位, 受上限约束)
int keybindKeyColumnWidth(const std::vector<agentxx::plugin::ClientKeybind>& binds) {
    int width = 0;
    for (const auto& b : binds) {
        width = std::max(width, pluginxx::ui::displayWidth(b.keys));
    }
    return std::min(width, kKeybindKeyColumnMax);
}

} // namespace

KeybindListOverlay::KeybindListOverlay(TUICtx& ctx) :
    ctx_(ctx) {
    scrollable_ = std::make_shared<Scrollable>([this]() -> std::vector<ScrollItem> {
        ensureItems();
        return builtItems_;
    });
    scrollable_->setStickToBottom(false);
    Add(scrollable_);
}

#ifdef AGENTXX_TUI_TEST_ACCESS
size_t KeybindListOverlay::keybindCount() const {
    if (!ctx_.pluginManager) {
        return 0;
    }
    auto snapshot = ctx_.pluginManager->uiRegistrySnapshot();
    return snapshot ? snapshot->keybinds.size() : 0;
}
#endif

void KeybindListOverlay::ensureItems() {
    const auto& theme = *ctx_.theme;
    auto        snapshot = ctx_.pluginManager ? ctx_.pluginManager->uiRegistrySnapshot() : nullptr;
    const int   lang     = static_cast<int>(TUISettings::instance().effectiveLanguage());
    if (built_ && lang == builtLanguage_ && theme.name == builtThemeName_
        && snapshot == builtRegistry_) {
        return;
    }
    builtLanguage_  = lang;
    builtThemeName_ = theme.name;
    builtRegistry_  = std::move(snapshot);
    built_          = true;
    builtItems_     = buildItems();
}

std::vector<ScrollItem> KeybindListOverlay::buildItems() {
    const auto& theme = *ctx_.theme;

    // 快照读取 (UI 线程短锁; 未加载插件管理器时按"无注册"处理)
    std::vector<agentxx::plugin::ClientKeybind>         binds;
    std::vector<agentxx::plugin::ClientKeybindConflict> conflicts;
    if (ctx_.pluginManager) {
        auto snapshot = ctx_.pluginManager->uiRegistrySnapshot();
        if (snapshot) {
            binds     = snapshot->keybinds;
            conflicts = snapshot->keybindConflicts;
        }
    }
    // 按键位排序展示 (注册顺序随插件加载顺序变化, 排序后更稳定)
    std::sort(binds.begin(), binds.end(), [](const auto& a, const auto& b) {
        return a.keys < b.keys;
    });
    std::sort(conflicts.begin(), conflicts.end(), [](const auto& a, const auto& b) {
        if (a.keys != b.keys) {
            return a.keys < b.keys;
        }
        return a.plugin < b.plugin;
    });

    std::vector<ScrollItem> items;
    if (binds.empty()) {
        items.push_back(ScrollItem{text(std::string{tr("keybind.empty")}) | theme.dim(), false});
        items.push_back(ScrollItem{text(""), false});
    }

    const int keyWidth = keybindKeyColumnWidth(binds);
    for (const auto& bind : binds) {
        // 键位列: 按显示列宽截断后补齐, 让后续列对齐 (宽字符安全)
        const std::string keyText = pluginxx::ui::padRightToWidth(
            pluginxx::ui::truncateToWidth(bind.keys, keyWidth),
            keyWidth
        );
        const std::string desc
            = bind.description.empty() ? std::string{tr("keybind.noDesc")} : bind.description;
        items.push_back(ScrollItem{
            hbox({
                text(keyText) | bold | color(theme.accentColor),
                text("  "),
                text(desc) | color(theme.normalColor),
                filler(),
                text(bind.plugin) | color(theme.hintColor),
            }),
            false,
        });
    }

    // 冲突段: 键位被占用导致注册失败 (跨插件); 帮用户解释"快捷键没生效"
    if (!conflicts.empty()) {
        items.push_back(ScrollItem{text(""), false});
        items.push_back(ScrollItem{
            text(trf("keybind.conflictTitle", conflicts.size())) | bold | color(theme.errorColor),
            false,
        });
        for (const auto& conflict : conflicts) {
            const std::string keyText = pluginxx::ui::padRightToWidth(
                pluginxx::ui::truncateToWidth(conflict.keys, keyWidth),
                keyWidth
            );
            items.push_back(ScrollItem{
                hbox({
                    text(keyText) | bold | color(theme.errorColor),
                    text("  "),
                    text(trf("keybind.conflictLine", conflict.plugin, conflict.owner))
                        | color(theme.hintColor),
                    filler(),
                }),
                false,
            });
        }
    }

    return items;
}

Element KeybindListOverlay::OnRender() {
    const auto& theme = *ctx_.theme;
    return overlayPopupFrame(
        ctx_,
        theme,
        tr("keybind.title"),
        tr("keybind.hint"),
        *scrollable_,
        OverlayPopupRule{
            .widthFrac  = 0.8,
            .heightFrac = 0.8,
            .minWidth   = 44,
            .minHeight  = 10,
            .maxWidth   = 78,
            .maxHeight  = 24,
        }
    );
}

bool KeybindListOverlay::OnEvent(Event event) {
    if (event == Event::Escape || event == Event::Return) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    if (event.is_mouse()) {
        if (scrollable_->OnEvent(event)) {
            ctx_.postRedraw();
            return true;
        }
        return true;
    }
    if (overlayScrollByKey(ctx_, scrollable_, event)) {
        return true;
    }
    // 只读弹窗: 其余按键忽略 (模态, 不得落到被遮挡的主界面)
    return true;
}

} // namespace agentxx::client
