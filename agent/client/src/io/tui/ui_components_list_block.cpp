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

namespace {

/// 列表项的点击参数: 在插件声明的 `args` 上补 `index` / `itemId` (端侧约定)
/// - `itemId` 取 `ListItem.id` (为空时不写); 插件据此认出点了哪一项
std::string listItemArgs(
    const pluginxx::ui::Action&   action,
    const pluginxx::ui::ListItem& entry,
    size_t                        index
) {
    Json args = jsonOf(action.argsJson);
    if (!args.is_object()) {
        args = Json::object();
    }
    args["index"] = static_cast<int64_t>(index);
    if (!entry.id.empty()) {
        args["itemId"] = entry.id;
    }
    return args.dump();
}

/// 一排按钮的条目 (标签 + 动作; 动作 id 为空 = 只看不能点)
struct ListButton {
    std::string label;
    std::string actionId;
    std::string argsJson;
};

/// 渲染一排小按钮 (列表的菜单项 / 列表动作): 宽度不够时换行, 每行登记命中区域
/// - `indentCols`: 每行左侧缩进 (选中项的"每项菜单"与该项标题对齐)
Rows listButtonRows(
    const std::vector<ListButton>& buttons,
    const UiRenderCtx&             ctx,
    int                            avail,
    int                            indentCols = 0
) {
    Rows rows;
    if (buttons.empty() || ctx.theme == nullptr) {
        return rows;
    }
    const auto&              theme = *ctx.theme;
    const int                lead  = std::max(0, indentCols);
    std::vector<Element>     els;
    std::vector<UiHitRegion> regions;
    int                      x = lead;

    auto flush = [&]() {
        if (els.empty()) {
            return;
        }
        Row row;
        row.element = hbox(std::move(els));
        row.lines   = 1;
        row.regions = std::move(regions);
        rows.push_back(std::move(row));
        els     = {};
        regions = {};
        x       = lead;
        if (lead > 0) {
            els.push_back(text(spaces(lead)));
        }
    };
    if (lead > 0) {
        els.push_back(text(spaces(lead)));
    }

    for (const auto& button : buttons) {
        const std::string caption = buttonCaption(button.label, {}, {});
        const int          w     = buttonWidth(caption);
        // 换行判定: 本行已有按钮且放不下 (avail <= 0 = 不限宽, 不换行)
        if (avail > 0 && x > lead && x + 1 + w > avail) {
            flush();
        }
        if (x > lead) {
            els.push_back(text(" "));
            ++x;
        }
        els.push_back(buttonElement(caption, "", "normal", theme, false));
        if (isActionable(button.actionId, false, ctx)) {
            UiHitRegion region;
            region.kind    = UiHitRegionKind::Action;
            region.x       = x;
            region.y       = 0;
            region.w       = w;
            region.h       = 1;
            region.id      = button.actionId;
            region.arg     = button.argsJson.empty() ? "{}" : button.argsJson;
            region.plugin  = ctx.plugin;
            region.ownerId = ctx.ownerId;
            regions.push_back(std::move(region));
        }
        x += w;
    }
    flush();
    return rows;
}

/// 列表布局
enum class ListLayoutKind : uint8_t {
    List      = 0, ///< 每项一行: 标记 + 标题 + 副标题 + 右侧文字
    Grid      = 1, ///< 横向排格: 一格一项标题
    MultiList = 2, ///< 多列列表: 列优先排列 (先填满第一列)
};

/// 两种列表块共有的字段 (ListViewBase 与 ListView 有同名的成员)
struct ListViewFields {
    const std::vector<pluginxx::ui::ListItem>* items      = nullptr;
    std::string_view                           layout;
    std::string_view                           variant;
    const pluginxx::ui::SizeValue*             height     = nullptr;
    const pluginxx::ui::Edges*                 padding    = nullptr;
    bool                                       hasPadding = false;
    const std::vector<ItemPtr>*                header     = nullptr;
    const std::vector<ItemPtr>*                footer     = nullptr;
    const pluginxx::ui::TextValue*             emptyText  = nullptr;
    const pluginxx::ui::Action*                itemAction = nullptr;
};

/// 按块的实际类型取公共字段; 不是列表块时返回 false
bool listFieldsOf(const Item& item, ListViewFields& out) {
    if (const auto* list = pluginxx::ui::as<pluginxx::ui::ListViewItem>(item)) {
        out = ListViewFields{
            &list->items, list->layout, list->variant, &list->height, &list->padding,
            list->hasPadding, &list->header, &list->footer, &list->emptyText, &list->itemAction
        };
        return true;
    }
    if (const auto* base = pluginxx::ui::as<pluginxx::ui::ListViewBaseItem>(item)) {
        out = ListViewFields{
            &base->items, base->layout, base->variant, &base->height, &base->padding,
            base->hasPadding, &base->header, &base->footer, &base->emptyText, &base->itemAction
        };
        return true;
    }
    return false;
}

/// 布局取值: 显式声明的直接用, `auto` 按内容挑
/// - 有副标题或右侧文字 → 列表 (一行一项才放得下)
/// - 否则项够多且宽度够 → 网格; 其余为列表
ListLayoutKind resolveListLayout(const ListViewFields& fields, int avail, size_t count) {
    if (fields.layout == "grid") {
        return ListLayoutKind::Grid;
    }
    if (fields.layout == "multiList") {
        return ListLayoutKind::MultiList;
    }
    if (fields.layout == "list") {
        return ListLayoutKind::List;
    }
    for (const auto& entry : *fields.items) {
        if (!entry.subtitle.empty() || !entry.trailing.empty()) {
            return ListLayoutKind::List;
        }
    }
    if (count >= 6 && avail >= 40) {
        return ListLayoutKind::Grid;
    }
    return ListLayoutKind::List;
}

/// 列表项的动作: 自己的优先, 否则用列表声明的 itemAction
const pluginxx::ui::Action& listActionOfItem(const ListViewFields& fields, size_t index) {
    const auto& entry = (*fields.items)[index];
    return entry.action.empty() ? *fields.itemAction : entry.action;
}

/// 列表一项的命中区域 (w <= 0 = 延伸到行右边界)
std::vector<UiHitRegion> listItemRegions(
    const ListViewFields& fields,
    const UiRenderCtx&    ctx,
    size_t                index,
    int                   x,
    int                   w
) {
    std::vector<UiHitRegion> regions;
    const auto&              action   = listActionOfItem(fields, index);
    const std::string        actionId = actionIdOf(action);
    if (!isActionable(actionId, false, ctx)) {
        return regions;
    }
    UiHitRegion region;
    region.kind    = UiHitRegionKind::Action;
    region.x       = x;
    region.y       = 0;
    region.w       = w;
    region.h       = 1;
    region.id      = actionId;
    region.arg     = listItemArgs(action, (*fields.items)[index], index);
    region.plugin  = ctx.plugin;
    region.ownerId = ctx.ownerId;
    regions.push_back(std::move(region));
    return regions;
}

/// 列表布局的一行: 一行一项 (标记 + 标题 + 副标题 + 右侧文字)
Row renderListItemLine(
    const ListViewFields& fields, const UiRenderCtx& ctx, size_t index
) {
    const auto&       theme = *ctx.theme;
    const auto&       entry = (*fields.items)[index];
    const bool        sel   = entry.selected;
    const std::string title = textOf(entry.title, ctx);
    const std::string sub   = textOf(entry.subtitle, ctx);
    const std::string trail = textOf(entry.trailing, ctx);
    Elements          chunks;
    chunks.push_back(
        text(sel ? "▸ " : "  ") | color(sel ? theme.accentColor : theme.hintColor)
    );
    // 没有主标题时用副标题顶上 (终端不画封面)
    Element head = text(title.empty() ? sub : title)
                   | color(itemColor(sel ? "accent" : entry.color, theme));
    if (sel) {
        head = head | bold;
    }
    chunks.push_back(std::move(head));
    if (!title.empty() && !sub.empty()) {
        chunks.push_back(text("  " + sub) | color(theme.hintColor) | theme.dim());
    }
    if (!trail.empty()) {
        chunks.push_back(filler());
        chunks.push_back(text(trail) | color(theme.hintColor));
    }
    Row row;
    row.element = hbox(std::move(chunks));
    row.lines   = 1;
    row.regions = listItemRegions(fields, ctx, index, 0, 0);
    return row;
}

/// 网格/多列的一行: `indices` 按从左到右排
Row renderListCellLine(
    const ListViewFields&      fields,
    const UiRenderCtx&         ctx,
    const std::vector<size_t>& indices,
    int                        cols,
    int                        innerW
) {
    const auto&              theme = *ctx.theme;
    const int                cellW = std::max(4, innerW / std::max(1, cols));
    Elements                 cells;
    std::vector<UiHitRegion> regions;
    int                      x = 0;
    for (int c = 0; c < cols; ++c) {
        const int w = (c + 1 == cols) ? std::max(1, innerW - x) : cellW;
        if (c >= static_cast<int>(indices.size())) {
            cells.push_back(text(spaces(static_cast<size_t>(std::max(1, w)))));
            x += w;
            continue;
        }
        const size_t index   = indices[static_cast<size_t>(c)];
        const auto&  entry   = (*fields.items)[index];
        std::string  content = textOf(entry.title, ctx);
        if (content.empty()) {
            content = textOf(entry.subtitle, ctx);
        }
        Element el = text(cellPadded(content, std::max(1, w - 1), "start"))
                     | color(itemColor(entry.selected ? "accent" : entry.color, theme));
        if (entry.selected) {
            el = el | bold;
        }
        cells.push_back(std::move(el));
        cells.push_back(text(" "));
        for (auto& region : listItemRegions(fields, ctx, index, x, w)) {
            regions.push_back(std::move(region));
        }
        x += w;
    }
    Row row;
    row.element = hbox(std::move(cells));
    row.lines   = 1;
    row.regions = std::move(regions);
    return row;
}

/// 列表行: row 为渲染结果, items 为这一行占用的项数 (菜单行等不占项的位置为 0)
struct ListLine {
    Row    row;
    size_t items = 0;
};

/// 选中项的每项菜单 (终端没有长按/右键, 只在选中项下面展开成按钮行)
void appendItemMenuLines(
    std::vector<ListLine>& itemLines,
    const Item&            item,
    const ListViewFields&  fields,
    const UiRenderCtx&     ctx,
    size_t                 index,
    int                    innerW
) {
    const auto* list = pluginxx::ui::as<pluginxx::ui::ListViewItem>(item);
    if (list == nullptr || list->itemMenu.empty() || !(*fields.items)[index].selected) {
        return;
    }
    std::vector<ListButton> menuButtons;
    for (const auto& entry : list->itemMenu) {
        const std::string label = textOf(entry.title, ctx);
        if (label.empty()) {
            continue;
        }
        menuButtons.push_back(ListButton{
            label,
            actionIdOf(entry.action),
            listItemArgs(entry.action, (*fields.items)[index], index)
        });
    }
    for (auto& row : listButtonRows(menuButtons, ctx, innerW, 2)) {
        itemLines.push_back(ListLine{std::move(row), 0});
    }
}

/// 项行列表 (按布局排好, 尚未按高度截断)
std::vector<ListLine> buildListLines(
    const Item& item, const ListViewFields& fields, const UiRenderCtx& ctx, int innerW
) {
    std::vector<ListLine> itemLines;
    const size_t          count  = fields.items->size();
    const ListLayoutKind  layout = resolveListLayout(fields, innerW, count);
    if (layout == ListLayoutKind::List) {
        for (size_t i = 0; i < count; ++i) {
            itemLines.push_back(ListLine{renderListItemLine(fields, ctx, i), 1});
            appendItemMenuLines(itemLines, item, fields, ctx, i, innerW);
        }
        return itemLines;
    }
    if (layout == ListLayoutKind::Grid) {
        const int maxCols = std::max(1, innerW / 16);
        const int cols
            = static_cast<int>(std::min<size_t>(count, static_cast<size_t>(maxCols)));
        for (size_t start = 0; start < count; start += static_cast<size_t>(cols)) {
            std::vector<size_t> indices;
            for (int c = 0; c < cols && start + static_cast<size_t>(c) < count; ++c) {
                indices.push_back(start + static_cast<size_t>(c));
            }
            itemLines.push_back(
                ListLine{renderListCellLine(fields, ctx, indices, cols, innerW), indices.size()}
            );
        }
        return itemLines;
    }
    // 多列列表: 列优先排列 (先填满第一列)
    const int    maxCols = std::max(1, innerW / 20);
    const int    cols    = static_cast<int>(std::min<size_t>(count, static_cast<size_t>(maxCols)));
    const size_t perCol
        = (count + static_cast<size_t>(cols) - 1) / static_cast<size_t>(cols);
    for (size_t r = 0; r < perCol; ++r) {
        std::vector<size_t> indices;
        for (int c = 0; c < cols; ++c) {
            const size_t index = static_cast<size_t>(c) * perCol + r;
            if (index < count) {
                indices.push_back(index);
            }
        }
        if (indices.empty()) {
            continue;
        }
        itemLines.push_back(
            ListLine{renderListCellLine(fields, ctx, indices, cols, innerW), indices.size()}
        );
    }
    return itemLines;
}

/// 列表头部: 头部块 + (ListView) 工具条 / 菜单按钮 / 项数提示
Rows buildListHeader(
    const Item&           item,
    const ListViewFields& fields,
    const UiRenderCtx&    ctx,
    const UiRenderCtx&    childView,
    int                   innerW,
    const TUITheme&       theme,
    UiRenderResult&       out
) {
    Rows rows;
    auto append = [&rows](Rows sub) {
        for (auto& row : sub) {
            rows.push_back(std::move(row));
        }
    };
    // 头部块 (任意组件; 逐行渲染): 与子块一样在描述层适配时已降级, 这里不再补适配
    append(renderChildren(*fields.header, childView, out));

    const auto* list = pluginxx::ui::as<pluginxx::ui::ListViewItem>(item);
    if (list == nullptr) {
        return rows;
    }
    // 工具条: 自定义块逐行显示, 菜单排成一排按钮 (终端没有"更多"弹出层)
    append(renderChildren(list->toolbar, childView, out));
    std::vector<ListButton> menuButtons;
    for (const auto& entry : list->menu) {
        const std::string label = textOf(entry.title, ctx);
        if (label.empty()) {
            continue;
        }
        menuButtons.push_back(ListButton{label, actionIdOf(entry.action), entry.action.argsJson});
    }
    append(listButtonRows(menuButtons, ctx, innerW));
    if (list->showCount) {
        Row row;
        row.element = text(trf("ui.listCount", fields.items->size())) | color(theme.hintColor)
                      | theme.dim();
        rows.push_back(std::move(row));
    }
    return rows;
}

/// 列表内容: 空列表提示, 或项行 (按声明的 height 截断并补"还有 N 项")
Rows buildListItems(
    const Item&           item,
    const ListViewFields& fields,
    const UiRenderCtx&    ctx,
    int                   innerW,
    const TUITheme&       theme
) {
    Rows rows;
    if (fields.items->empty()) {
        std::string hint = textOf(*fields.emptyText, ctx);
        if (hint.empty()) {
            hint = std::string{tr("ui.listEmpty")};
        }
        Row row;
        row.element = text(hint) | color(theme.hintColor) | theme.dim();
        rows.push_back(std::move(row));
        return rows;
    }

    std::vector<ListLine> itemLines = buildListLines(item, fields, ctx, innerW);

    // 高度上限: height 表示列表最多占几行, 超出时截断 (预留一行放提示)
    size_t capacity = std::numeric_limits<size_t>::max();
    if (!fields.height->isAuto()) {
        const int declared = rowsOf(*fields.height, true);
        if (declared > 0) {
            capacity = static_cast<size_t>(declared);
        }
    }
    const size_t budget
        = (capacity != std::numeric_limits<size_t>::max() && capacity > 1) ? capacity - 1
                                                                          : capacity;
    size_t used       = 0;
    size_t shownItems = 0;
    for (auto& line : itemLines) {
        const size_t lines = std::max<size_t>(1, line.row.lines);
        if (used + lines > budget) {
            break;
        }
        used += lines;
        shownItems += line.items;
        rows.push_back(std::move(line.row));
    }
    if (shownItems < fields.items->size() && used + 1 <= capacity) {
        Row row;
        row.element = text(trf("ui.listMore", fields.items->size() - shownItems))
                      | color(theme.hintColor) | theme.dim();
        rows.push_back(std::move(row));
    }
    return rows;
}

/// 列表下方的一排动作按钮 (声明了哪个出现哪个)
std::vector<ListButton> listActionButtons(const Item& item) {
    std::vector<ListButton> actions;
    const auto*             list = pluginxx::ui::as<pluginxx::ui::ListViewItem>(item);
    if (list == nullptr) {
        return actions;
    }
    auto addAction = [&actions](const pluginxx::ui::Action& action, std::string_view labelKey) {
        const std::string actionId = actionIdOf(action);
        if (actionId.empty()) {
            return;
        }
        actions.push_back(ListButton{std::string{tr(labelKey)}, actionId, action.argsJson});
    };
    addAction(list->editAction, "ui.edit");
    addAction(list->saveAction, "ui.save");
    addAction(list->addAction, "ui.add");
    addAction(list->removeAction, "ui.remove");
    addAction(list->removeCheckedAction, "ui.removeChecked");
    addAction(list->positionAction, "ui.locate");
    addAction(list->refreshAction, "ui.refresh");
    addAction(list->loadMoreAction, "ui.loadMore");
    return actions;
}

} // namespace

/// 列表块 (ListViewBase / ListView) 的渲染
///
/// 终端表达方式 (与 GUI 的差别都在这里):
/// - 项的 `image` / `icon` 是封面与 svg 图标, 终端不画 (插件应把要显示的信息写进
///   `title` / `subtitle` / `trailing`)
/// - `menu` 没有弹出层: 排成列表上方的一排按钮
/// - `itemMenu` 只在 `selected` 的项下面展开成一排按钮 (终端没有长按/右键)
/// - 编辑 / 加删 / 定位 / 刷新 / 加载更多 排成列表下方的一排按钮 (声明了才出现):
///   终端不维护"编辑态", 点击只派发动作 (插件按自己的状态决定数据变化)
/// - `height` = 列表最多占几行: 超出时截断并补一行 "还有 N 项"
/// - `enableCheck` / `enableDrop` (多选与拖拽排序) 终端无法表达, 选中态只按
///   `ListItem.selected` 的配色显示
Row renderListBlock(const Item& item, const UiRenderCtx& ctx, UiRenderResult& out) {
    ListViewFields fields;
    if (!listFieldsOf(item, fields)) {
        return Row{};
    }
    const auto&       theme      = *ctx.theme;
    const int         avail      = std::max(1, contentWidth(ctx));
    const bool        card       = (fields.variant != "plain");
    const Insets      pad        = fields.hasPadding ? insetsOf(*fields.padding) : Insets{};
    const int         frame      = (card ? 2 : 0) + pad.left + pad.right;
    const int         innerW     = std::max(1, avail - frame);
    const bool        isListView = (item.kind == pluginxx::ui::BlockKind::ListView);
    const UiRenderCtx childView  = childCtx(ctx, innerW, 0);

    Rows body = buildListHeader(item, fields, ctx, childView, innerW, theme, out);
    auto append = [&body](Rows sub) {
        for (auto& row : sub) {
            body.push_back(std::move(row));
        }
    };
    append(buildListItems(item, fields, ctx, innerW, theme));
    if (isListView) {
        append(listButtonRows(listActionButtons(item), ctx, innerW));
    }
    // 尾部块
    append(renderChildren(*fields.footer, childView, out));

    // 组合: 内边距 + 卡片边框 (与 Block 同一形态)
    FramedBlock framed = frameBlock(stackRows(body), pad, card, theme);
    Row row;
    row.element = std::move(framed.element);
    row.lines   = framed.lines;
    row.regions = std::move(framed.regions);
    return row;
}

} // namespace ui_detail
} // namespace client
} // namespace agentxx
