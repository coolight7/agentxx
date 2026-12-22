#pragma once

#include "agentxx-client/io/tui/framework/tui_context.h"
#include "agentxx-client/io/tui/scrollable.h"
#include "agentxx-client/io/tui/surface.h"
#include "agentxx-client/io/tui/tui_theme.h"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"
#include "utilxx_base/json.h"
#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace agentxx::client {
/// 弹窗源文件共用的小函数 (overlays.cpp / overlays_model.cpp / overlays_settings.cpp / overlays_panels.cpp)
namespace overlay_detail {

/// 解析 JSON 文本 (不抛异常); 失败时记一条警告并返回空
/// - `what`: 日志里的来源说明 (哪份 JSON)
std::optional<utilxx_base::Json> tryParseJson(std::string_view text, std::string_view what);

/// 弹窗尺寸规则 (弹窗几何只按这一处算)
struct OverlayPopupRule {
    /// 目标宽高占终端宽高的比例
    double widthFrac  = 0.8;
    double heightFrac = 0.8;
    /// 目标宽高的下限 (终端再小也按它算, 最后再夹进可用空间)
    int minWidth  = 40;
    int minHeight = 10;
    /// 目标宽高的上限 (0 = 不设上限)
    int maxWidth  = 0;
    int maxHeight = 0;
    /// 弹窗与终端边缘的留白
    int margin = 2;
};

/// 按规则算弹窗宽高: 按屏占比取目标值 (夹在最小/最大之间), 再夹进终端可用空间
inline std::pair<int, int> overlayPopupBox(const TUICtx& ctx, const OverlayPopupRule& rule) {
    const auto termSize = ctx.terminalSize();
    const int  termW    = std::max(1, termSize.dimx);
    const int  termH    = std::max(1, termSize.dimy);
    int        wantW    = std::max(rule.minWidth, static_cast<int>(termW * rule.widthFrac));
    int        wantH    = std::max(rule.minHeight, static_cast<int>(termH * rule.heightFrac));
    if (rule.maxWidth > 0) {
        wantW = std::min(wantW, rule.maxWidth);
    }
    if (rule.maxHeight > 0) {
        wantH = std::min(wantH, rule.maxHeight);
    }
    const int availW = std::max(1, termW - rule.margin * 2);
    const int availH = std::max(1, termH - rule.margin * 2);
    return {std::min(wantW, availW), std::min(wantH, availH)};
}

/// 弹窗外框: 面性风格 + 标题 + 可滚动内容 + 底部提示 (提示为空则不画底栏)
/// - 宽高同时给 GREATER_THAN / LESS_THAN 双向约束: 惰性 viewport 的自然高度会
///   塌缩成单行, 只给上限不行
inline ftxui::Element overlayPopupFrame(
    const TUICtx&           ctx,
    const TUITheme&         theme,
    std::string_view        title,
    std::string_view        hint,
    Scrollable&             scrollable,
    const OverlayPopupRule& rule
) {
    const auto [popupW, popupH] = overlayPopupBox(ctx, rule);
    const auto style            = TuiSurfaceStyle::fromTheme(theme);
    return tuiSurfacePopup(style, title, scrollable.Render() | ftxui::flex, hint)
           | ftxui::size(ftxui::WIDTH, ftxui::GREATER_THAN, popupW)
           | ftxui::size(ftxui::WIDTH, ftxui::LESS_THAN, popupW)
           | ftxui::size(ftxui::HEIGHT, ftxui::GREATER_THAN, popupH)
           | ftxui::size(ftxui::HEIGHT, ftxui::LESS_THAN, popupH);
}

/// 弹窗内容区的滚动键: Up/Down 一行, PageUp/PageDown 一页, Home/End 首尾
/// - 向上滚 (含 Home) 取消吸附; End 恢复吸附; 向下滚到底部时恢复吸附
/// - 返回 true 表示已消费这次按键 (调用方不再继续处理)
inline bool overlayScrollByKey(
    TUICtx&                             ctx,
    const std::shared_ptr<Scrollable>& scrollable,
    ftxui::Event                       event
) {
    const bool isUp     = event == ftxui::Event::ArrowUp || event == ftxui::Event::PageUp
                          || event == ftxui::Event::Home;
    const bool isDown   = event == ftxui::Event::ArrowDown || event == ftxui::Event::PageDown;
    const bool isEnd    = event == ftxui::Event::End;
    if (!isUp && !isDown && !isEnd) {
        return false;
    }
    const int viewH = std::max(1, scrollable->viewportHeight());
    int       offset = scrollable->scrollOffset();
    if (event == ftxui::Event::ArrowUp) {
        offset -= 1;
    } else if (event == ftxui::Event::ArrowDown) {
        offset += 1;
    } else if (event == ftxui::Event::PageUp) {
        offset -= viewH;
    } else if (event == ftxui::Event::PageDown) {
        offset += viewH;
    } else if (event == ftxui::Event::Home) {
        offset = 0;
    } else { // End: 滚到末尾
        offset = scrollable->totalHeight();
    }
    scrollable->setScrollOffset(offset);
    if (isUp) {
        scrollable->setStickToBottom(false);
    } else if (isEnd) {
        scrollable->setStickToBottom(true);
    } else if (scrollable->totalHeight() - scrollable->viewportHeight()
               <= scrollable->scrollOffset()) {
        scrollable->setStickToBottom(true);
    }
    ctx.postRedraw();
    return true;
}

} // namespace overlay_detail
} // namespace agentxx::client
