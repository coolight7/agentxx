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
// LogMenuOverlay
// ---------------------------------------------------------------------------

LogMenuOverlay::LogMenuOverlay(TUICtx& ctx) :
    ctx_(ctx) {}

void LogMenuOverlay::buildItems() {
    list_.setItems({
        {.id    = "llm-context",
         .label = std::string{tr("menu.llmContext")},
         .onActivate =
             [this] {
                 if (onLlmContext_) {
                     onLlmContext_();
                 }
             }},
        {.id    = "summary-context",
         .label = std::string{tr("menu.summaryContext")},
         .onActivate =
             [this] {
                 if (onSummyContext_) {
                     onSummyContext_();
                 }
             }},
        {.id    = "clear-logs",
         .label = std::string{tr("menu.clearLogs")},
         .onActivate =
             [this] {
                 if (onClearLogs_) {
                     onClearLogs_();
                 }
             }},
    });
}

Element LogMenuOverlay::OnRender() {
    const auto& theme = *ctx_.theme;

    style_          = UiActionStyle::fromTheme(theme);
    style_.normalBg = theme.buttonBgColor;
    style_.normalFg = theme.buttonTextColor;
    hits_.beginFrame();
    buildItems();
    // 菜单项: 整行背景色块 (面性风格: 不用 [] 括号描边, 选中态换高亮背景)
    list_.setRowGap(1);

    const auto surface = TuiSurfaceStyle::fromTheme(theme);
    return tuiSurfacePopup(surface, tr("menu.title"), list_.render(hits_, style_), tr("menu.hint"))
           | size(WIDTH, EQUAL, 36);
}

bool LogMenuOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    // 上下键选择, Enter/鼠标点击命中激活 (LLM Context / 压缩上下文 / 清空日志)
    const bool handled
        = event.is_mouse() ? list_.onMouseEvent(event.mouse(), hits_) : list_.onKeyEvent(event);
    if (handled) {
        ctx_.postRedraw();
        return true;
    }
    // 弹窗忽略其余事件
    return true;
}

} // namespace agentxx::client
