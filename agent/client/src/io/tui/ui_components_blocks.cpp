#include "agentxx-client/io/tui/ui_components.h"
#include "ui_components_internal.h"

#include "agentxx-client/io/tui/framework/owned_reflect.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/markdown_block.h"
#include "agentxx-client/io/tui/text_layout.h"
#include "agentxx-client/io/tui/ui_value_runtime.h"
#include "fmt/format.h"
#include "ftxui/screen/terminal.hpp"
#include "markdown/state_diagram.hpp"
#include "utilxx/diff_util.h"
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

size_t diffBlockLines(const Item& item, const UiRenderCtx& ctx) {
    const auto   diff =
        utilxx::computeLineDiff(std::string(item.clientString("oldStr")),
                                std::string(item.clientString("newStr")));
    const int    sw         = (ctx.width > 0) ? ctx.width : Terminal::Size().dimx;
    const bool   sideBySide = sw >= 100;
    const size_t pathLines  = item.clientString("path").empty() ? 0 : 1;
    if (diff.empty()) {
        return pathLines + 1; // "(no changes)"
    }
    if (!sideBySide) {
        return pathLines + diff.size();
    }
    size_t rows = 0;
    size_t i    = 0;
    while (i < diff.size()) {
        if (diff[i].type == utilxx::DiffLineType::Context) {
            ++rows;
            ++i;
            continue;
        }
        size_t dels = 0;
        size_t adds = 0;
        while (i < diff.size() && diff[i].type == utilxx::DiffLineType::Delete) {
            ++dels;
            ++i;
        }
        while (i < diff.size() && diff[i].type == utilxx::DiffLineType::Add) {
            ++adds;
            ++i;
        }
        rows += (dels > adds) ? dels : adds;
    }
    return pathLines + rows;
}

std::pair<Element, size_t> buildDiagram(const Item& item, const UiRenderCtx& ctx) {
    const std::string_view mermaid = item.clientString("mermaid");
    if (mermaid.empty()) {
        return {text(""), 0};
    }
    auto diagram = markdown::parseMermaidStateDiagram(std::string(mermaid));
    if (diagram.nodes.empty()) {
        return {text(""), 0};
    }
    size_t srcLines = 1;
    for (char ch : mermaid) {
        if (ch == '\n') {
            ++srcLines;
        }
    }
    // 图形宽度预算: 可用宽度扣除缩进与边界余量, 下限保底可读
    const int   avail  = (ctx.width > 0) ? std::max(20, ctx.width - ctx.indent - 6) : 0;
    const auto& theme  = *ctx.theme;
    auto        diagEl = markdown::renderMermaidStateDiagram(
        diagram,
        avail,
        theme.normalColor,
        markdown::diagramNodeColor(theme.markdownTheme)
    );
    return {std::move(diagEl), srcLines * 3 + 3};
}

// ---------------------------------------------------------------------------
// 按钮
// ---------------------------------------------------------------------------

PluginButtonRole buttonRoleOf(std::string_view color) {
    if (color == "accent" || color == "title" || color == "tool") {
        return PluginButtonRole::Accent;
    }
    if (color == "error" || color == "danger") {
        return PluginButtonRole::Danger;
    }
    return PluginButtonRole::Normal;
}

std::string buttonCaption(
    std::string_view label,
    std::string_view glyph,
    std::string_view icon
) {
    if (!label.empty()) {
        return std::string{label};
    }
    if (!glyph.empty()) {
        return std::string{glyph};
    }
    if (!icon.empty()) {
        return std::string{icon};
    }
    return std::string{"Button"};
}

int buttonWidth(std::string_view caption) {
    return pluginxx::ui::displayWidth(caption) + 4;
}

Element buttonElement(
    std::string_view caption,
    std::string_view roleColor,
    std::string_view variant,
    const TUITheme&  theme,
    bool             disabled,
    bool             highlight
) {
    if (variant == "simple") {
        Element el = text(caption);
        if (highlight) {
            el = el | bold;
        }
        if (roleColor == "error" || roleColor == "danger") {
            el = el | color(theme.errorColor);
        } else if (roleColor == "hint") {
            el = el | color(theme.hintColor);
        } else {
            el = el | color(theme.accentColor);
        }
        return disabled ? el | theme.dim() : el;
    }
    PluginButtonDesc desc;
    desc.label = caption;
    desc.role
        = (highlight || variant == "full") ? PluginButtonRole::Accent : buttonRoleOf(roleColor);
    Element el = renderPluginButton(desc, theme);
    return disabled ? el | theme.dim() : el;
}

std::string actionIdOf(const pluginxx::ui::Action& action) {
    if (action.empty()) {
        return {};
    }
    return action.name.empty() ? action.route : action.name;
}

// ---------------------------------------------------------------------------
// 列宽分配 (表格/横排共用; 纯计算)
// ---------------------------------------------------------------------------

std::vector<int> layoutColumnWidths(
    const std::vector<int>& fixed,
    const std::vector<int>& weights,
    int                     avail,
    int                     gap,
    bool                    stretchAll
) {
    constexpr int    kMinColumn = 4;
    const size_t     n          = fixed.size();
    std::vector<int> widths(n, kMinColumn);
    if (n == 0) {
        return widths;
    }
    const int gapTotal = gap * static_cast<int>(n - 1);
    int       budget   = (avail > 0) ? (avail - gapTotal) : static_cast<int>(n) * 8;
    budget             = std::max(static_cast<int>(n) * kMinColumn, budget);

    int    fixedSum  = 0;
    size_t flexCount = 0;
    for (size_t i = 0; i < n; ++i) {
        if (fixed[i] > 0) {
            fixedSum += fixed[i];
        } else {
            ++flexCount;
        }
    }
    const int flexReserve = static_cast<int>(flexCount) * kMinColumn;
    if (fixedSum + flexReserve > budget) {
        const int room = budget - flexReserve;
        if (room < static_cast<int>(n) * kMinColumn) {
            const int each = std::max(1, budget / static_cast<int>(n));
            std::fill(widths.begin(), widths.end(), each);
            return widths;
        }
        const double scale = static_cast<double>(room) / static_cast<double>(fixedSum);
        int          used  = 0;
        for (size_t i = 0; i < n; ++i) {
            if (fixed[i] > 0) {
                widths[i]
                    = std::max(kMinColumn, static_cast<int>(static_cast<double>(fixed[i]) * scale));
                used += widths[i];
            }
        }
        // 收缩产生的舍入余量: 从后往前扣到下限为止
        int over = used - room;
        for (size_t i = n; i-- > 0 && over > 0;) {
            if (fixed[i] <= 0) {
                continue;
            }
            const int delta  = std::min(over, widths[i] - kMinColumn);
            widths[i]       -= delta;
            over            -= delta;
        }
    } else {
        for (size_t i = 0; i < n; ++i) {
            widths[i] = (fixed[i] > 0) ? fixed[i] : kMinColumn;
        }
    }

    int assigned = 0;
    for (int w : widths) {
        assigned += w;
    }
    const int leftover = budget - assigned;
    if (leftover > 0) {
        if (flexCount > 0) {
            int weightSum = 0;
            for (size_t i = 0; i < n; ++i) {
                if (fixed[i] > 0) {
                    continue;
                }
                weightSum += (i < weights.size() && weights[i] > 0) ? weights[i] : 1;
            }
            int given = 0;
            for (size_t i = 0; i < n; ++i) {
                if (fixed[i] > 0) {
                    continue;
                }
                const int weight  = (i < weights.size() && weights[i] > 0) ? weights[i] : 1;
                const int share   = (i + 1 == n) ? (leftover - given)
                                                 : (leftover * weight / std::max(1, weightSum));
                widths[i]        += share;
                given            += share;
            }
        } else if (stretchAll) {
            // 横向铺满: 剩余宽度均分给所有列 (含声明了固定宽度的列)
            const int each = leftover / static_cast<int>(n);
            int       rest = leftover - each * static_cast<int>(n);
            for (size_t i = 0; i < n; ++i) {
                widths[i] += each;
                if (rest > 0) {
                    widths[i] += 1;
                    --rest;
                }
            }
        } else {
            widths[n - 1] += leftover;
        }
    }
    return widths;
}

std::string cellPadded(std::string_view content, int width, std::string_view align) {
    const std::string trimmed = pluginxx::ui::truncateToWidth(content, width);
    const int         used    = pluginxx::ui::displayWidth(trimmed);
    const int         pad     = std::max(0, width - used);
    if (align == "end" || align == "right") {
        return spaces(pad) + trimmed;
    }
    if (align == "center") {
        const int left = pad / 2;
        return spaces(left) + trimmed + spaces(pad - left);
    }
    return trimmed + spaces(pad);
}

// ---------------------------------------------------------------------------
// 表格 / 键值对 / 层级列表
// ---------------------------------------------------------------------------

Row renderTable(const Item& item, const UiRenderCtx& ctx) {
    constexpr int kGap  = 2;
    const auto&   theme = *ctx.theme;
    const int     avail = std::max(1, contentWidth(ctx));
    const size_t  n     = item.columns.size();

    // 各列自然宽度 (表头与单元格里最宽的一个), 供 auto 列按比例分配
    std::vector<int> natural(n, 0);
    for (size_t c = 0; c < n; ++c) {
        natural[c] = pluginxx::ui::displayWidth(textOf(item.columns[c].title, ctx));
    }
    for (const auto& rowCells : item.rows) {
        for (size_t c = 0; c < n && c < rowCells.size(); ++c) {
            natural[c]
                = std::max(natural[c], pluginxx::ui::displayWidth(textOf(rowCells[c].text, ctx)));
        }
    }

    std::vector<int> fixed(n, 0);
    for (size_t c = 0; c < n; ++c) {
        const auto& width = item.columns[c].width;
        if (width.isValue() || width.isPercent()) {
            // 数值列与比例列都直接换算成列数; 省略/auto 列保持 0, 由下面按权重分配
            fixed[c] = std::max(1, colsOf(width, avail, true));
        }
    }
    // auto 列按自然宽度作权重 (内容越长分得越多), 都没有内容时等分
    std::vector<int> weights(n, 0);
    for (size_t c = 0; c < n; ++c) {
        if (fixed[c] > 0) {
            continue;
        }
        weights[c] = std::max(1, natural[c]);
    }
    const auto widths = layoutColumnWidths(fixed, weights, avail, kGap);

    Elements                 lines;
    std::vector<UiHitRegion> regions;
    int                      y = 0;

    auto emit = [&](const std::vector<std::string>& cells,
                    const std::vector<Color>&       colors,
                    const std::vector<std::string>& actions,
                    const std::vector<std::string>& args) {
        Elements chunks;
        int      x = 0;
        for (size_t c = 0; c < n; ++c) {
            if (c > 0) {
                chunks.push_back(text(spaces(kGap)));
                x += kGap;
            }
            const std::string cell = (c < cells.size()) ? cells[c] : std::string{};
            chunks.push_back(text(cell) | color(colors[c]));
            if (c < actions.size() && !actions[c].empty()) {
                UiHitRegion region;
                region.x       = x;
                region.y       = y;
                region.w       = widths[c];
                region.h       = 1;
                region.id      = actions[c];
                region.arg     = (c < args.size() && !args[c].empty()) ? args[c] : "{}";
                region.plugin  = ctx.plugin;
                region.ownerId = ctx.ownerId;
                regions.push_back(std::move(region));
            }
            x += widths[c];
        }
        lines.push_back(hbox(std::move(chunks)));
        ++y;
    };

    if (item.header && n > 0) {
        std::vector<std::string> cells;
        std::vector<Color>       colors;
        for (size_t c = 0; c < n; ++c) {
            cells.push_back(
                cellPadded(textOf(item.columns[c].title, ctx), widths[c], item.columns[c].align)
            );
            colors.push_back(theme.accentColor);
        }
        emit(cells, colors, std::vector<std::string>(n), std::vector<std::string>(n));
        std::string sepLine;
        for (size_t c = 0; c < n; ++c) {
            if (c > 0) {
                sepLine += spaces(kGap);
            }
            sepLine += std::string(static_cast<size_t>(std::max(0, widths[c])), '-');
        }
        lines.push_back(text(sepLine) | color(theme.hintColor) | theme.dim());
        ++y;
    }

    for (const auto& rowCells : item.rows) {
        std::vector<std::string> cells;
        std::vector<Color>       colors;
        std::vector<std::string> actions;
        std::vector<std::string> args;
        for (size_t c = 0; c < n; ++c) {
            const pluginxx::ui::TableCell* cell = (c < rowCells.size()) ? &rowCells[c] : nullptr;
            const std::string raw = (cell != nullptr) ? textOf(cell->text, ctx) : std::string{};
            cells.push_back(cellPadded(raw, widths[c], item.columns[c].align));
            const std::string color
                = (cell != nullptr && !cell->color.empty()) ? cell->color : item.columns[c].color;
            colors.push_back(itemColor(color, theme));
            actions.push_back((cell != nullptr) ? actionIdOf(cell->action) : std::string{});
            args.push_back((cell != nullptr) ? cell->action.argsJson : std::string{});
        }
        emit(cells, colors, actions, args);
    }

    Row row;
    if (lines.empty()) {
        row.element = text(" ");
        return row;
    }
    row.element = vbox(std::move(lines));
    row.lines   = static_cast<size_t>(std::max(1, y));
    row.regions = std::move(regions);
    return row;
}

Row renderKeyValue(const Item& item, const UiRenderCtx& ctx) {
    const auto& theme = *ctx.theme;
    const int   avail = std::max(1, contentWidth(ctx));
    int         keyW  = item.keyWidth.isValue()     ? colsOf(item.keyWidth, avail, true)
                        : item.keyWidth.isPercent() ? colsOf(item.keyWidth, avail, true)
                                                    : 0;
    if (keyW <= 0) {
        for (const auto& p : item.pairs) {
            keyW = std::max(keyW, pluginxx::ui::displayWidth(textOf(p.key, ctx)));
        }
    }
    const int sepW   = pluginxx::ui::displayWidth(item.sep);
    const int valueW = std::max(1, avail - keyW - sepW);

    Elements lines;
    for (const auto& p : item.pairs) {
        lines.push_back(hbox({
            text(pluginxx::ui::padRightToWidth(textOf(p.key, ctx), keyW))
                | color(itemColor(p.kColor, theme)),
            text(item.sep) | color(theme.hintColor),
            text(pluginxx::ui::truncateToWidth(textOf(p.value, ctx), valueW))
                | color(itemColor(p.vColor, theme)),
        }));
    }
    Row row;
    if (lines.empty()) {
        row.element = text(" ");
        return row;
    }
    row.lines   = lines.size(); // 注意: 须在 move 之前取行数
    row.element = vbox(std::move(lines));
    return row;
}

Row renderTree(const Item& item, const UiRenderCtx& ctx) {
    const auto&              theme = *ctx.theme;
    Elements                 lines;
    std::vector<UiHitRegion> regions;
    int                      y = 0;

    std::function<
        void(const std::vector<pluginxx::ui::TreeNode>&, const std::string&, const std::string&)>
        emit = [&](const std::vector<pluginxx::ui::TreeNode>& nodes,
                   const std::string&                         prefix,
                   const std::string&                         path) {
            for (size_t i = 0; i < nodes.size(); ++i) {
                const auto&       node  = nodes[i];
                const bool        last  = (i + 1 == nodes.size());
                const std::string label = textOf(node.label, ctx);
                // 节点路径 (折叠状态键; 结尾带 '/' 便于与 id 型键区分)
                const std::string nodePath = path + label + "/";
                const bool foldable = !node.children.empty() && ctx.collapseExpanded != nullptr;
                const bool expanded = !foldable || ctx.collapseExpanded(nodePath, true);

                std::string line = item.connector ? prefix + (last ? "└─ " : "├─ ") : prefix;
                if (foldable) {
                    line += expanded ? "- " : "+ ";
                }
                line += label;
                lines.push_back(text(line) | color(itemColor(node.color, theme)));
                const std::string actionId = actionIdOf(node.action);
                if (!actionId.empty()) {
                    UiHitRegion region;
                    region.x       = 0;
                    region.y       = y;
                    region.w       = 0; // 整行可点
                    region.h       = 1;
                    region.id      = actionId;
                    region.arg     = node.action.argsJson.empty() ? "{}" : node.action.argsJson;
                    region.plugin  = ctx.plugin;
                    region.ownerId = ctx.ownerId;
                    regions.push_back(std::move(region));
                } else if (foldable) {
                    // 无动作节点: 整行登记为折叠区域 (点击切换展开状态)
                    UiHitRegion region;
                    region.kind    = UiHitRegionKind::Collapse;
                    region.x       = 0;
                    region.y       = y;
                    region.w       = 0; // 整行可点
                    region.h       = 1;
                    region.id      = nodePath;
                    region.plugin  = ctx.plugin;
                    region.ownerId = ctx.ownerId;
                    regions.push_back(std::move(region));
                }
                ++y;
                if (expanded && !node.children.empty()) {
                    emit(
                        node.children,
                        item.connector ? prefix + (last ? "   " : "│  ") : prefix,
                        nodePath
                    );
                }
            }
        };
    emit(item.nodes, "", "");

    Row row;
    if (lines.empty()) {
        row.element = text(" ");
        return row;
    }
    row.element = vbox(std::move(lines));
    row.lines   = static_cast<size_t>(std::max(1, y));
    row.regions = std::move(regions);
    return row;
}

// ---------------------------------------------------------------------------
// 图表
// ---------------------------------------------------------------------------

const char* const kSparkBlocks[8] = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
const char* const kBarBlocks[8]   = {"▏", "▎", "▍", "▌", "▋", "▊", "▉", "█"};

std::vector<double> bucketize(const std::vector<double>& data, int buckets) {
    if (buckets <= 0 || data.size() <= static_cast<size_t>(buckets)) {
        return data;
    }
    std::vector<double> out;
    out.reserve(static_cast<size_t>(buckets));
    const double step = static_cast<double>(data.size()) / static_cast<double>(buckets);
    for (int b = 0; b < buckets; ++b) {
        const size_t from = static_cast<size_t>(static_cast<double>(b) * step);
        size_t       to   = static_cast<size_t>(static_cast<double>(b + 1) * step);
        if (to <= from) {
            to = from + 1;
        }
        to         = std::min(to, data.size());
        double sum = 0.0;
        for (size_t i = from; i < to; ++i) {
            sum += data[i];
        }
        out.push_back(sum / static_cast<double>(std::max<size_t>(1, to - from)));
    }
    return out;
}

Row renderSparkline(const Item& item, const UiRenderCtx& ctx) {
    const auto&       theme  = *ctx.theme;
    const int         avail  = std::max(1, contentWidth(ctx));
    const std::string label  = textOf(item.label, ctx);
    const int         labelW = label.empty() ? 0 : pluginxx::ui::displayWidth(label) + 1;
    const int         height = std::clamp(item.glyphHeight, 1, 8);

    Row row;
    if (item.data.empty()) {
        Elements els;
        if (!label.empty()) {
            els.push_back(text(label + " ") | color(theme.hintColor));
        }
        els.push_back(text("[sparkline]") | color(theme.hintColor) | theme.dim());
        row.element = hbox(std::move(els));
        return row;
    }

    const bool hasSuffix = item.showLast;
    const int suffixW = hasSuffix ? (pluginxx::ui::displayWidth(numText(item.data.back())) + 1) : 0;
    const int plotW   = std::max(4, avail - labelW - suffixW);
    const auto   data = bucketize(item.data, plotW);
    const auto   minIt = std::min_element(data.begin(), data.end());
    const auto   maxIt = std::max_element(data.begin(), data.end());
    const double lo    = item.hasMin ? item.minValue : *minIt;
    const double hi    = item.hasMax ? item.maxValue : *maxIt;
    const double span  = (hi > lo) ? (hi - lo) : 0.0;
    const double last  = item.data.back();

    auto colorAt = [&](size_t i) -> Color {
        const double r = (span > 0) ? ((data[i] - lo) / span) : 0.5;
        if (!item.colors.empty()) {
            const size_t idx = std::min(
                item.colors.size() - 1,
                static_cast<size_t>(
                    std::clamp(r, 0.0, 0.9999) * static_cast<double>(item.colors.size())
                )
            );
            return itemColor(item.colors[idx], theme);
        }
        return itemColor(item.color, theme);
    };

    constexpr int kLevelsPerRow = 8;
    const int     totalLevels   = height * kLevelsPerRow;
    const bool    barStyle      = (item.glyphStyle == "bar");
    Elements      lines;
    for (int rowIdx = 0; rowIdx < height; ++rowIdx) {
        Elements chunks;
        if (rowIdx == 0) {
            if (!label.empty()) {
                chunks.push_back(text(label + " ") | color(theme.hintColor));
            }
        } else if (labelW > 0) {
            chunks.push_back(text(spaces(labelW)));
        }
        for (size_t i = 0; i < data.size(); ++i) {
            const double r     = (span > 0) ? std::clamp((data[i] - lo) / span, 0.0, 1.0) : 0.5;
            const int    level = std::clamp(
                static_cast<int>(r * static_cast<double>(totalLevels - 1) + 0.5),
                0,
                totalLevels - 1
            );
            const int inRow
                = std::clamp(level - (height - 1 - rowIdx) * kLevelsPerRow + 1, 0, kLevelsPerRow);
            if (inRow <= 0) {
                chunks.push_back(text(" "));
                continue;
            }
            const int idx = std::min(7, inRow - 1);
            chunks.push_back(
                text(barStyle ? kBarBlocks[idx] : kSparkBlocks[idx]) | color(colorAt(i))
            );
        }
        if (rowIdx == 0 && hasSuffix) {
            chunks.push_back(text(" " + numText(last)) | color(theme.hintColor));
        }
        lines.push_back(hbox(std::move(chunks)));
    }
    row.lines   = static_cast<size_t>(height);
    row.element = (lines.size() == 1) ? std::move(lines[0]) : vbox(std::move(lines));
    return row;
}

Row renderProgress(const Item& item, const UiRenderCtx& ctx) {
    const auto&       theme    = *ctx.theme;
    const int         avail    = std::max(1, contentWidth(ctx));
    const std::string label    = textOf(item.label, ctx);
    const int         labelW   = label.empty() ? 0 : pluginxx::ui::displayWidth(label) + 1;
    const int         declared = colsOf(item.width, avail, true);
    const int    barW   = (declared > 0) ? declared : std::max(6, std::min(24, avail - labelW - 8));
    const double total  = (item.total != 0.0) ? item.total : 100.0;
    const double ratio  = std::clamp(item.value / total, 0.0, 1.0);
    const int    filled = static_cast<int>(ratio * static_cast<double>(barW) + 0.5);

    // 阈值配色: 由高到低匹配首个满足项 (解析时已按阈值降序)
    std::string fillColor = item.color.empty() ? "accent" : item.color;
    for (const auto& th : item.thresholds) {
        if (item.value >= th.at) {
            fillColor = th.color;
            break;
        }
    }

    Elements els;
    if (!label.empty()) {
        els.push_back(text(label + " ") | color(theme.hintColor));
    }
    Elements barChunks;
    barChunks.push_back(text("▕") | color(theme.hintColor));
    if (filled > 0) {
        barChunks.push_back(
            text(std::string(static_cast<size_t>(filled), ' '))
            | bgcolor(itemColor(fillColor, theme))
        );
    }
    if (filled < barW) {
        barChunks.push_back(
            text(std::string(static_cast<size_t>(barW - filled), ' ')) | bgcolor(theme.blockColor)
            | theme.dim()
        );
    }
    barChunks.push_back(text("▏") | color(theme.hintColor));
    els.push_back(hbox(std::move(barChunks)));
    if (item.showValue) {
        std::string valueText  = numText(ratio * 100.0);
        valueText             += item.unit.empty() ? "%" : item.unit;
        els.push_back(text(" " + valueText) | color(theme.normalColor));
    }
    Row row;
    row.element = hbox(std::move(els));
    return row;
}

} // namespace ui_detail
} // namespace client
} // namespace agentxx
