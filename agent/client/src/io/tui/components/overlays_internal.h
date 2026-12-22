#pragma once

#include "agentxx-client/io/tui/framework/tui_context.h"
#include "agentxx-client/io/tui/scrollable.h"
#include "ftxui/component/event.hpp"
#include "utilxx_base/json.h"
#include <memory>
#include <optional>
#include <string_view>

namespace agentxx::client {
/// 弹窗源文件共用的小函数 (overlays.cpp / overlays_model.cpp / overlays_settings.cpp / overlays_panels.cpp)
namespace overlay_detail {

/// 解析 JSON 文本 (不抛异常); 失败时记一条警告并返回空
/// - `what`: 日志里的来源说明 (哪份 JSON)
std::optional<utilxx_base::Json> tryParseJson(std::string_view text, std::string_view what);

/// 未处理的上/下方向键用于滚动弹窗内容区
/// - 返回 true 表示已消费这次按键 (调用方不再继续处理)
inline bool overlayScrollByKey(
    TUICtx&                             ctx,
    const std::shared_ptr<Scrollable>& scrollable,
    ftxui::Event                       event
) {
    if (event == ftxui::Event::ArrowUp) {
        scrollable->setScrollOffset(scrollable->scrollOffset() - 1);
        scrollable->setStickToBottom(false);
        ctx.postRedraw();
        return true;
    }
    if (event == ftxui::Event::ArrowDown) {
        scrollable->setScrollOffset(scrollable->scrollOffset() + 1);
        if (scrollable->totalHeight() - scrollable->viewportHeight()
            <= scrollable->scrollOffset()) {
            scrollable->setStickToBottom(true);
        }
        ctx.postRedraw();
        return true;
    }
    return false;
}

} // namespace overlay_detail
} // namespace agentxx::client
