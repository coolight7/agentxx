#include "agentxx-client/io/tui/ui_components.h"
#include "ui_components_internal.h"

#include "agentxx-client/io/tui/framework/owned_reflect.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/markdown_block.h"
#include "agentxx-client/io/tui/scroll_common.h"
#include "agentxx-client/io/tui/text_layout.h"
#include "agentxx-client/io/tui/ui_value_runtime.h"
#include "fmt/format.h"
#include "ftxui/screen/terminal.hpp"
#include "markdown/state_diagram.hpp"
#include "utilxx_base/log.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <limits>
#include <string>
#include <tuple>
#include <utility>

using namespace ftxui;

namespace agentxx {
namespace client {
namespace ui_detail {

/// 文本块: 行内对齐补齐到可用宽度, 首行登记整行可点区域
void renderTextBlock(const Item& item, RowSink& sink) {
    const auto* textItem = pluginxx::ui::as<pluginxx::ui::TextItem>(item);
    if (textItem == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    const TUITheme&    theme = sink.theme;
    std::string resolvedColor = textItem->color;
    if (textItem->type == "title" && (resolvedColor.empty() || resolvedColor == "normal")) {
        resolvedColor = "accent";
    } else if (textItem->type == "caption"
               && (resolvedColor.empty() || resolvedColor == "normal")) {
        resolvedColor = "hint";
    }
    Color      textColor = itemColor(resolvedColor, theme);
    const auto lines     = textLines(*textItem, ctx);
    if (lines.empty()) {
        return;
    }
    const int avail = std::max(1, contentWidth(ctx));
    for (size_t i = 0; i < lines.size(); ++i) {
        // 行内对齐 (start/center/end): 用空格补齐到可用宽度, 保证命中区域可计算
        int         leftPad = 0;
        std::string line    = lines[i];
        const int   used    = pluginxx::ui::displayWidth(line);
        if (textItem->align == "center" && used < avail) {
            leftPad = (avail - used) / 2;
        } else if (textItem->align == "end" && used < avail) {
            leftPad = avail - used;
        }
        if (leftPad > 0) {
            line = spaces(leftPad) + line;
        }
        Element el = text(line) | color(textColor);
        if (textItem->bold || textItem->type == "title") {
            el = el | bold;
        }
        if (textItem->dim || textItem->type == "caption") {
            el = el | theme.dim();
        }
        if (!textItem->wrap) {
            el = el | xflex_shrink;
        }
        std::vector<UiHitRegion> regions;
        if (i == 0) {
            regions = sink.actionRegion(item.action, static_cast<int>(lines.size()));
            for (auto& region : regions) {
                region.x += leftPad;
            }
        }
        sink.push(std::move(el), 1, std::move(regions));
    }
}

/// Markdown 块: 行数按同一个元素实测 (折行行数要等节点拿到宽度后才算得出来)
void renderMarkdownBlock(const Item& item, RowSink& sink) {
    const auto* markdown = pluginxx::ui::as<pluginxx::ui::MarkdownItem>(item);
    if (markdown == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    const TUITheme&    theme = sink.theme;
    UiRenderResult&    out   = sink.out;
    if (markdown->text.empty()) {
        return;
    }
    const int width = contentWidth(ctx);
    auto [el, builder] = renderMarkdown(
        markdown->text,
        itemColor("normal", theme),
        theme.markdownTheme,
        width
    );
    if (builder) {
        out.builders.push_back(std::move(builder));
    }
    el = std::move(el) | xflex_shrink;
    // 行数按同一个元素实测: Markdown 的折行行数要等节点拿到宽度后才算得出来
    // - 不限宽 (width <= 0) 时给一个足够大的宽度, 不触发折行
    const int layoutWidth = width > 0 ? width : kTallHeight;
    const auto markdownLines = static_cast<size_t>(
        layoutAndMeasure(el, ftxui::Box{0, layoutWidth - 1, 0, kTallHeight})
    );
    sink.push(std::move(el), markdownLines);
}

/// 客户端专属 diff 块 (agentxx.Diff)
void renderDiffBlock(const Item& item, RowSink& sink) {
    const auto* client = pluginxx::ui::as<pluginxx::ui::ClientItem>(item);
    if (client == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    const TUITheme&    theme = sink.theme;
    size_t lines = 0;
    auto   el    = renderPluginDiff(
        std::string(client->clientString("path")),
        std::string(client->clientString("oldStr")),
        std::string(client->clientString("newStr")),
        theme,
        ctx.width,
        &lines
    );
    sink.push(std::move(el), std::max<size_t>(1, lines));
}

/// 分隔线: 面性风格用整行浅色区块, 其余画细横线
void renderDividerBlock(const Item&, RowSink& sink) {
    const UiRenderCtx& ctx   = sink.ctx;
    const TUITheme&    theme = sink.theme;
    if (ctx.separatorStyle == UiSeparatorStyle::Block) {
        // 面性风格: 分隔用整行浅色背景区块 (不画横线)
        // 背景色须施加在整行元素上 (元素被分配整行宽度, 装饰器按整框着色)
        Row row;
        row.element = sink.padRow(text(" ")) | bgcolor(theme.surfaceFooterColor);
        sink.rows.push_back(std::move(row));
    } else {
        sink.push(text("─") | color(theme.hintColor) | theme.dim() | xflex_shrink, 1);
    }
}

/// 留白块: 按行换算, 缺省取能力段的默认行距
void renderGapBlock(const Item& item, RowSink& sink) {
    const auto* gap = pluginxx::ui::as<pluginxx::ui::GapItem>(item);
    if (gap == nullptr) {
        return;
    }
    // 终端留白按格换算: 12u(默认) ≈ 1 行; 换算成 0 时该留白消失
    int rowsCount = rowsOf(gap->size);
    if (rowsCount <= 0 && gap->size.isAuto()) {
        rowsCount = tuiUiCapabilities().rowsOf(tuiUiCapabilities().gap);
    }
    for (int i = 0; i < std::max(0, rowsCount); ++i) {
        sink.push(text(" "), 1);
    }
}

/// 徽标块
void renderBadgeBlock(const Item& item, RowSink& sink) {
    const auto* badge = pluginxx::ui::as<pluginxx::ui::BadgeItem>(item);
    if (badge == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    const TUITheme&    theme = sink.theme;
    const std::string value = textOf(badge->text, ctx);
    if (value.empty()) {
        return;
    }
    sink.push(text("● " + value) | color(itemColor(badge->color, theme)), 1);
}

/// 客户端专属图表块 (agentxx.Diagram)
void renderDiagramBlock(const Item& item, RowSink& sink) {
    const auto* client = pluginxx::ui::as<pluginxx::ui::ClientItem>(item);
    if (client == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    auto [el, lines] = buildDiagram(*client, ctx);
    if (lines == 0) {
        return;
    }
    sink.push(std::move(el) | flex, lines);
}

/// 图标块: 终端用 glyph, 没有 glyph 用 alt 文本
void renderIconBlock(const Item& item, RowSink& sink) {
    const auto* icon = pluginxx::ui::as<pluginxx::ui::IconItem>(item);
    if (icon == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    const TUITheme&    theme = sink.theme;
    std::string mark = icon->glyph;
    if (mark.empty()) {
        mark = textOf(icon->alt, ctx);
    }
    if (mark.empty()) {
        return;
    }
    sink.push(
        text(mark) | color(itemColor(icon->color, theme)),
        1,
        sink.actionRegion(item.action, 1)
    );
}

/// 按钮块 (提交/取消动作登记为 FormSubmit 命中)
void renderButtonBlock(const Item& item, RowSink& sink) {
    const auto* button = pluginxx::ui::as<pluginxx::ui::ButtonItem>(item);
    if (button == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    const TUITheme&    theme = sink.theme;
    const std::string label   = textOf(button->label, ctx);
    const std::string caption = buttonCaption(label, button->glyph, button->icon);
    Element           el      = buttonElement(
        caption, button->color, button->variant, theme, button->disabled, button->highlight
    );
    const std::string actionId = actionIdOf(item.action);
    std::vector<UiHitRegion> regions;
    // 域内的表单提交/取消动作由主程序处理 (插件不需要绑定动作处理器), 其余动作要求
    // 快照里存在该插件的绑定; 未提供表单状态时提交行只是展示, 不登记命中区域
    const bool formSubmit = isFormSubmitAction(actionId);
    const bool actionable = isActionable(actionId, button->disabled, ctx);
    if (actionable) {
        UiHitRegion region;
        region.kind    = formSubmit ? UiHitRegionKind::FormSubmit : UiHitRegionKind::Action;
        region.x       = 0;
        region.y       = 0;
        region.w       = buttonWidth(caption);
        region.h       = 1;
        region.id      = actionId;
        region.arg     = item.action.argsJson.empty() ? "{}" : item.action.argsJson;
        region.plugin  = ctx.plugin;
        region.ownerId = ctx.ownerId;
        regions.push_back(std::move(region));
    }
    sink.push(std::move(el) | xflex_shrink, 1, std::move(regions));
}

/// 进度块
void renderProgressBlock(const Item& item, RowSink& sink) {
    const auto* progress = pluginxx::ui::as<pluginxx::ui::ProgressItem>(item);
    if (progress == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    sink.push(renderProgress(*progress, ctx).element, 1);
}

/// 迷你趋势图块
void renderSparklineBlock(const Item& item, RowSink& sink) {
    const auto* sparkline = pluginxx::ui::as<pluginxx::ui::SparklineItem>(item);
    if (sparkline == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    auto row = renderSparkline(*sparkline, ctx);
    sink.push(row.element, row.lines);
}

/// 键值对块
void renderKeyValueBlock(const Item& item, RowSink& sink) {
    const auto* kv = pluginxx::ui::as<pluginxx::ui::KVItem>(item);
    if (kv == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    auto row = renderKeyValue(*kv, ctx);
    sink.push(row.element, row.lines);
}

/// 表格块
void renderTableBlock(const Item& item, RowSink& sink) {
    const auto* table = pluginxx::ui::as<pluginxx::ui::TableItem>(item);
    if (table == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    auto row = renderTable(*table, ctx);
    sink.push(row.element, row.lines, std::move(row.regions));
}

/// 层级列表块
void renderTreeBlock(const Item& item, RowSink& sink) {
    const auto* tree = pluginxx::ui::as<pluginxx::ui::TreeItem>(item);
    if (tree == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    auto row = renderTree(*tree, ctx);
    sink.push(row.element, row.lines, std::move(row.regions));
}

/// 列表块 (ListViewBase / ListView)
void renderListViewBlock(const Item& item, RowSink& sink) {
    const UiRenderCtx& ctx   = sink.ctx;
    UiRenderResult&    out   = sink.out;
    auto row = renderListBlock(item, ctx, out);
    sink.push(std::move(row.element), row.lines, std::move(row.regions));
}

/// 加载动画块 (未激活时不占位)
void renderSpinnerBlock(const Item& item, RowSink& sink) {
    const auto* spinner = pluginxx::ui::as<pluginxx::ui::SpinnerItem>(item);
    if (spinner == nullptr) {
        return;
    }
    const TUITheme&    theme = sink.theme;
    if (!spinner->active) {
        return;
    }
    // intervalMs 是插件要求的帧间隔 (0 = 缺省值); 取帧在绘制阶段, 元素可复用
    sink.push(
        spinnerGlyph(spinner->intervalMs) | color(itemColor(spinner->color, theme)),
        1
    );
}

/// 可折叠分组块 (标题行整行可点; 展开时子项缩进 2 列)
void renderCollapseBlock(const Item& item, RowSink& sink) {
    const auto* collapse = pluginxx::ui::as<pluginxx::ui::CollapseItem>(item);
    if (collapse == nullptr) {
        return;
    }
    const UiRenderCtx& ctx   = sink.ctx;
    const TUITheme&    theme = sink.theme;
    UiRenderResult&    out   = sink.out;
    bool expanded = collapse->expanded;
    if (ctx.collapseExpanded) {
        expanded = ctx.collapseExpanded(item.id, collapse->expanded);
    }
    const std::string title = textOf(collapse->title, ctx);
    // collapse->loading 为真时前导标记换成加载动画；仍然可点开/合上。
    // 动画帧后补一个空格，与 `+ ` / `- ` 同宽，标题不会左右跳
    // (动画帧在绘制阶段取, 元素被缓存复用时也继续转)
    Element marker = collapse->loading
                         ? hbox({spinnerGlyph(0), text(" ")})
                         : text(std::string{expanded ? "- " : "+ "});
    Element header = hbox({
        std::move(marker) | color(theme.accentColor),
        text(title) | color(theme.accentColor) | bold,
    });
    std::vector<UiHitRegion> regions;
    if (!item.id.empty()) {
        UiHitRegion region;
        region.kind    = UiHitRegionKind::Collapse;
        region.x       = 0;
        region.y       = 0;
        region.w       = 0; // 整行可点
        region.h       = 1;
        region.id      = item.id;
        region.plugin  = ctx.plugin;
        region.ownerId = ctx.ownerId;
        regions.push_back(std::move(region));
    }
    sink.push(std::move(header), 1, std::move(regions));
    if (expanded) {
        // 子项自带缩进 (与标题右移 2 列对齐), 直接追加不额外补白
        auto sub = renderChildren(item.children, childCtx(ctx, ctx.width, ctx.indent + 2), out);
        for (auto& row : sub) {
            sink.rows.push_back(std::move(row));
        }
    }
}

} // namespace ui_detail
} // namespace client
} // namespace agentxx
