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
// UpdateNoticeOverlay
// ---------------------------------------------------------------------------

UpdateNoticeOverlay::UpdateNoticeOverlay(
    TUICtx&     ctx,
    std::string currentVersion,
    std::string latestTag,
    std::string url
) :
    ctx_(ctx),
    currentVersion_(std::move(currentVersion)),
    latestTag_(std::move(latestTag)),
    url_(std::move(url)) {}

Element UpdateNoticeOverlay::OnRender() {
    const auto& theme = *ctx_.theme;

    // 帧首清空命中表: 未渲染出来的按钮不参与命中 (见 ui_hit.h)
    hits_.beginFrame();

    const auto surface = TuiSurfaceStyle::fromTheme(theme);

    // 版本行: "新版本 {当前版本} -> {新版本}" (新版本标签用强调色突出)
    Element versionLine = text(trf("update.versionLine", currentVersion_, latestTag_)) | bold
                          | color(theme.accentColor);
    // 链接行: "· {发布页链接}"; 链接可能很长, 用 paragraph 按可用宽度换行 (不截断,
    // 用户可用鼠标拖选复制)
    Element linkLine = paragraph(fmt::format("· {}", url_)) | color(theme.normalColor);
    // 下载按钮 (面性风格色块, 与其它弹窗按钮一致): 点击/Enter 打开浏览器
    Element button = hits_.add(
        text(tr("update.download")) | bgcolor(theme.buttonBgColor) | color(theme.buttonTextColor)
            | bold,
        std::string{kDownloadHitId}
    );

    Element content = vbox({
        std::move(versionLine),
        std::move(linkLine),
        text(""),
        hbox({filler(), std::move(button), filler()}),
    });
    return tuiSurfacePopup(surface, tr("update.title"), std::move(content), tr("update.hint"))
           | size(WIDTH, LESS_THAN, 74);
}

bool UpdateNoticeOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    // Enter 等价点击 [ 前往下载 ]
    if (event == Event::Return) {
        activateDownload();
        return true;
    }
    if (event.is_mouse()) {
        if (hits_.findClick(event.mouse()) != nullptr) {
            activateDownload();
            return true;
        }
        // 模态: 其余鼠标事件被忽略 (不下发给被遮挡的主界面)
        return true;
    }
    return true;
}

void UpdateNoticeOverlay::activateDownload() {
    ctx_.postRedraw();
    if (onDownload_) {
        // 打开浏览器与"是否关闭弹窗"由外部决定: 关闭动作在外部延后到本次事件
        // 处理返回后执行 (在自身事件处理里关闭弹窗会析构正在执行的弹窗对象)
        onDownload_();
    }
}

#ifdef AGENTXX_TUI_TEST_ACCESS
ftxui::Box UpdateNoticeOverlay::downloadButtonBox() const {
    for (const auto& entry : hits_.entries()) {
        if (std::string_view{entry.payload.id} == kDownloadHitId) {
            return *entry.box;
        }
    }
    return agentxx::client::kNoBox;
}
#endif

} // namespace agentxx::client
