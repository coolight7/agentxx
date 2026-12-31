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

/// Expanded 不在 flex 容器内时的退化形态: 直接渲染子项
void renderExpandedBlock(const Item& item, RowSink& sink) {
    const UiRenderCtx& ctx   = sink.ctx;
    UiRenderResult&    out   = sink.out;
    sink.rows = renderChildren(item.children, ctx, out);
}

/// Spacer 不在 flex 容器内时的退化形态: 占一行空白
void renderSpacerBlock(const Item&, RowSink& sink) {
    sink.push(text(" "), 1);
}

/// 横向组合块 (固定宽/权重分配列宽; 支持 cross 纵向对齐与 main=spaceBetween)
void renderRowBlock(const Item& rawItem, RowSink& sink) {
    const auto* rowItem = pluginxx::ui::as<pluginxx::ui::RowItem>(rawItem);
    if (rowItem == nullptr) {
        return;
    }
    const RowItem&     item  = *rowItem;
    const UiRenderCtx& ctx   = sink.ctx;
    UiRenderResult&    out   = sink.out;
    const int n = static_cast<int>(item.children.size());
    if (n == 0) {
        return;
    }
    const int        avail = std::max(1, contentWidth(ctx));
    const int        gap   = item.hasGap ? gapCols(item.gap) : 0;
    std::vector<int> fixed(static_cast<size_t>(n), 0);
    std::vector<int> weights(static_cast<size_t>(n), 0);
    for (int i = 0; i < n; ++i) {
        const auto& child = item.children[static_cast<size_t>(i)];
        if (child == nullptr) {
            continue;
        }
        if (const auto* box = pluginxx::ui::as<pluginxx::ui::SizedBoxItem>(*child);
            box != nullptr && box->width.isValue()) {
            fixed[static_cast<size_t>(i)] = std::max(1, colsOf(box->width, avail, true));
        } else if (const auto* expanded = pluginxx::ui::as<pluginxx::ui::ExpandedItem>(*child);
                   expanded != nullptr) {
            weights[static_cast<size_t>(i)] = std::max(1, expanded->flex);
        } else if (const auto* spacer = pluginxx::ui::as<pluginxx::ui::SpacerItem>(*child);
                   spacer != nullptr) {
            weights[static_cast<size_t>(i)] = std::max(1, spacer->flex);
        } else if (const auto* button = pluginxx::ui::as<pluginxx::ui::ButtonItem>(*child);
                   button != nullptr) {
            // 按钮按自身显示宽度占一列，剩下的宽度留给同一行的文字：
            // 两列平分会把 `|- 硬件: … [更换]` 的文字截掉一半
            const std::string caption = buttonCaption(
                textOf(button->label, ctx),
                button->glyph,
                button->icon
            );
            fixed[static_cast<size_t>(i)] = std::max(1, buttonWidth(caption));
        }
    }
    // cross = stretch 在终端里没有含义，子块本来就占自己那一行，宽度分配不拿它当依据
    const auto widths = layoutColumnWidths(fixed, weights, avail, gap, false);

    /// 一列渲染好的内容: 纵向对齐要看到全部列的行数，所以先存起来再组装
    struct RenderedColumn {
        Element                  element;
        size_t                   lines = 1;
        std::vector<UiHitRegion> regions;
    };
    std::vector<RenderedColumn> columns;
    size_t                      maxLines = 1;
    for (int i = 0; i < n; ++i) {
        const int w = std::max(1, widths[static_cast<size_t>(i)]);
        if (item.children[static_cast<size_t>(i)] == nullptr) {
            continue;
        }
        const Item& child = *item.children[static_cast<size_t>(i)];
        // 列内子项按列宽渲染 (indent = 0: 本行的基础缩进由 RowSink::push 叠加)
        Rows subRows;
        if (child.kind == pluginxx::ui::BlockKind::Spacer) {
            Row blank;
            blank.element = text(" ");
            subRows.push_back(std::move(blank));
        } else {
            subRows = renderItemRows(child, childCtx(ctx, w, 0), out);
        }
        Row columnRow = stackRows(subRows);
        RenderedColumn rendered;
        rendered.element = std::move(columnRow.element);
        rendered.lines   = columnRow.lines;
        rendered.regions = std::move(columnRow.regions);
        maxLines         = std::max(maxLines, rendered.lines);
        columns.push_back(std::move(rendered));
    }

    // main = spaceBetween: 把剩余的宽度摊到列间隙上；只有一列时无意义
    int usedWidth = gap * (n - 1);
    for (int i = 0; i < n; ++i) {
        usedWidth += widths[static_cast<size_t>(i)];
    }
    const int extraGap
        = (item.main == "spaceBetween" && n > 1 && avail > usedWidth)
              ? (avail - usedWidth) / (n - 1)
              : 0;
    const int stepX = gap + extraGap;

    // cross = start / center / end: 列与列之间的纵向对齐，终端里补空行
    const bool crossCenter = (item.cross == "center");
    const bool crossEnd    = (item.cross == "end");
    Elements   columnEls;
    std::vector<UiHitRegion> regions;
    int                      offsetX = 0;
    for (int i = 0; i < n; ++i) {
        RenderedColumn& column = columns[static_cast<size_t>(i)];
        const int       pad    = static_cast<int>(maxLines - column.lines);
        const int padTop = (pad <= 0) ? 0 : (crossEnd ? pad : (crossCenter ? pad / 2 : 0));
        const int padBottom = std::max(0, pad - padTop);
        Element   el        = std::move(column.element);
        // main = spaceBetween: 末列内容靠右，即两端对齐的右端，其余列保持左对齐
        if (item.main == "spaceBetween" && i + 1 == n) {
            el = hbox({filler(), std::move(el)});
        }
        if (pad > 0) {
            Elements stack;
            for (int k = 0; k < padTop; ++k) {
                stack.push_back(text(" "));
            }
            stack.push_back(std::move(el));
            for (int k = 0; k < padBottom; ++k) {
                stack.push_back(text(" "));
            }
            el = vbox(std::move(stack));
        }
        columnEls.push_back(std::move(el) | size(WIDTH, EQUAL, widths[static_cast<size_t>(i)]));
        for (const auto& region : column.regions) {
            regions.push_back(region.offsetBy(offsetX, padTop));
        }
        offsetX += widths[static_cast<size_t>(i)] + stepX;
        if (i + 1 < n && stepX > 0) {
            columnEls.push_back(text(spaces(stepX)));
        }
    }

    // main = center / end: 整行留白；spaceBetween 已在列间隙里摊掉
    Element rowEl = hbox(std::move(columnEls));
    if (item.main == "center") {
        rowEl = hbox({filler(), std::move(rowEl), filler()});
    } else if (item.main == "end") {
        rowEl = hbox({filler(), std::move(rowEl)});
    }
    sink.push(std::move(rowEl), maxLines, std::move(regions));
}

/// 纵向组合块 (按内容顺序排列; cross=center/end 时无命中区域的子项用 filler 对齐)
void renderColumnBlock(const Item& rawItem, RowSink& sink) {
    const auto* columnItem = pluginxx::ui::as<pluginxx::ui::ColumnItem>(rawItem);
    if (columnItem == nullptr) {
        return;
    }
    const ColumnItem&  item  = *columnItem;
    const UiRenderCtx& ctx   = sink.ctx;
    UiRenderResult&    out   = sink.out;
    const int gap = item.hasGap ? gapCols(item.gap) : 0;
    Rows      childrenRows;
    bool      first = true;
    for (size_t i = 0; i < item.children.size(); ++i) {
        if (!first && gap > 0) {
            for (int k = 0; k < gap; ++k) {
                Row blank;
                blank.element = text(" ");
                childrenRows.push_back(std::move(blank));
            }
        }
        first = false;
        Row merged;
        if (mergeAdjacentTextButton(item.children, i, ctx, out, merged)) {
            childrenRows.push_back(std::move(merged));
            continue;
        }
        if (item.children[i] == nullptr) {
            continue;
        }
        auto sub = renderItemRows(*item.children[i], ctx, out);
        childrenRows.insert(
            childrenRows.end(),
            std::make_move_iterator(sub.begin()),
            std::make_move_iterator(sub.end())
        );
    }
    // main 的纵向分布要求“父容器有界高度”, 终端没有该信息: 纵向按内容顺序排列
    // (即 main = start), 命中区域保持子项自身坐标。
    // cross 是子项的水平对齐, 不依赖父容器高度, 这里能按声明做。
    const bool crossCenter = (item.cross == "center");
    const bool crossEnd    = (item.cross == "end");
    for (auto& row : childrenRows) {
        if ((crossCenter || crossEnd) && row.regions.empty() && row.element) {
            // 子项自身宽度未知: 交给 FTXUI 的 filler 居中/靠右 (有命中区域时
            // 位置无法预测, 保持左对齐以保证命中正确)
            row.element = crossCenter
                              ? hbox({filler(), std::move(row.element), filler()})
                              : hbox({filler(), std::move(row.element)});
        }
        sink.rows.push_back(std::move(row));
    }
}

/// 固定尺寸块 (宽度固定, 高度只保证下限; 未填满时补空行)
void renderSizedBoxBlock(const Item& rawItem, RowSink& sink) {
    const auto* box = pluginxx::ui::as<pluginxx::ui::SizedBoxItem>(rawItem);
    if (box == nullptr) {
        return;
    }
    const SizedBoxItem& item  = *box;
    const UiRenderCtx& ctx   = sink.ctx;
    UiRenderResult&    out   = sink.out;
    const int avail  = std::max(1, contentWidth(ctx));
    const int width  = colsOf(item.width, avail, true);
    int       height = rowsOf(item.height, true);
    if (item.aspect > 0.0 && width > 0) {
        // 终端按字符格比例近似: rows = ceil(列数 × 格宽 / (比例 × 格高))
        const double cellW
            = tuiUiCapabilities().cell.width > 0.0 ? tuiUiCapabilities().cell.width : 8.0;
        const double cellH
            = tuiUiCapabilities().cell.height > 0.0 ? tuiUiCapabilities().cell.height : 20.0;
        height = std::max(
            1,
            static_cast<int>(
                std::ceil(static_cast<double>(width) * cellW / (item.aspect * cellH))
            )
        );
    }
    if (item.children.empty()) {
        const int lines = std::max(1, height);
        for (int i = 0; i < lines; ++i) {
            sink.push(text(spaces(width > 0 ? width : 1)), 1);
        }
        return;
    }
    const int childWidth = (width > 0) ? width : avail;
    auto      sub        = renderChildren(item.children, childCtx(ctx, childWidth, 0), out);
    for (auto& row : sub) {
        Element el = std::move(row.element);
        if (width > 0) {
            el = std::move(el) | size(WIDTH, EQUAL, width);
        }
        sink.push(std::move(el), row.lines, std::move(row.regions));
    }
    // 高度只保证下限 (超出时按内容渲染, 终端不做裁剪)
    int rendered = 0;
    for (const auto& row : sub) {
        rendered += static_cast<int>(std::max<size_t>(1, row.lines));
    }
    for (int i = rendered; i < height; ++i) {
        sink.push(text(" "), 1);
    }
}

/// 内边距块 (子项向内缩进, 上下补空行)
void renderPaddingBlock(const Item& rawItem, RowSink& sink) {
    const auto* paddingItem = pluginxx::ui::as<pluginxx::ui::PaddingItem>(rawItem);
    if (paddingItem == nullptr) {
        return;
    }
    const PaddingItem& item  = *paddingItem;
    const UiRenderCtx& ctx   = sink.ctx;
    UiRenderResult&    out   = sink.out;
    const Insets insets = insetsOf(item.padding);
    for (int i = 0; i < insets.top; ++i) {
        sink.push(text(" "), 1);
    }
    const int innerW = std::max(1, contentWidth(ctx) - insets.left - insets.right);
    auto      sub
        = renderChildren(item.children, childCtx(ctx, innerW, ctx.indent + insets.left), out);
    for (auto& row : sub) {
        if (insets.right > 0 && row.element) {
            row.element = hbox({std::move(row.element), text(spaces(insets.right))});
        }
        sink.rows.push_back(std::move(row));
    }
    for (int i = 0; i < insets.bottom; ++i) {
        sink.push(text(" "), 1);
    }
}

/// 对齐块 (子项无命中区域时用 filler 居中/靠右)
void renderAlignBlock(const Item& rawItem, RowSink& sink) {
    const auto* alignItem = pluginxx::ui::as<pluginxx::ui::AlignItem>(rawItem);
    if (alignItem == nullptr) {
        return;
    }
    const AlignItem&   item  = *alignItem;
    const UiRenderCtx& ctx   = sink.ctx;
    UiRenderResult&    out   = sink.out;
    const bool center = (item.align == "center");
    const bool end    = (item.align == "end");
    auto       sub    = renderChildren(item.children, ctx, out);
    for (auto& row : sub) {
        if ((center || end) && row.regions.empty() && row.element) {
            // 子项自身宽度未知: 交给 FTXUI 的 filler 居中/靠右 (有命中区域时
            // 位置无法预测, 保持左对齐以保证命中正确)
            row.element = center ? hbox({filler(), std::move(row.element), filler()})
                                 : hbox({filler(), std::move(row.element)});
        }
        sink.rows.push_back(std::move(row));
    }
}

/// 内容块 (卡片边框 / inset 缩进 / 外边距)
void renderContentBlock(const Item& rawItem, RowSink& sink) {
    const auto* blockItem = pluginxx::ui::as<pluginxx::ui::BlockItem>(rawItem);
    if (blockItem == nullptr) {
        return;
    }
    const BlockItem&   item  = *blockItem;
    const UiRenderCtx& ctx     = sink.ctx;
    const std::string  variant = item.variant.empty() ? "card" : item.variant;
    const bool         border  = (variant == "card");
    // inset: 左右各缩进 1 列 (终端没有背景块时用缩进表达"内容区")
    const int   insetCols = (variant == "inset") ? 1 : 0;
    Insets      blockPad  = insetsOf(item.padding);
    if (blockPad.empty()) {
        blockPad.left  = border ? 1 : 0;
        blockPad.right = border ? 1 : 0;
    }
    const Insets margin = insetsOf(item.margin);
    const int    frame  = (border ? 2 : 0) + blockPad.left + blockPad.right + insetCols * 2;
    const int    innerW = std::max(1, contentWidth(ctx) - frame);

    for (int i = 0; i < margin.top; ++i) {
        sink.push(text(" "), 1);
    }
    Row inner = stackRows(renderChildren(item.children, childCtx(ctx, innerW, 0), sink.out));
    const std::string title = border ? textOf(item.title, ctx) : std::string{};
    FramedBlock framed
        = frameBlock(std::move(inner), blockPad, border, sink.theme, title, insetCols);
    sink.push(std::move(framed.element), framed.lines, std::move(framed.regions));
    for (int i = 0; i < margin.bottom; ++i) {
        sink.push(text(" "), 1);
    }
}

} // namespace ui_detail
} // namespace client
} // namespace agentxx
