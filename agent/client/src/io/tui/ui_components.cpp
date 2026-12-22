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

using namespace agentxx::client::ui_detail;

namespace {

// ---------------------------------------------------------------------------
// 能力段 (如实上报; adapt 按它决定降级结果)
// ---------------------------------------------------------------------------

/// TUI 实际支持的组件 (未列出的由 adapt 降级: Stack → 最后一个子节点 /
/// Image → alt 文本；别的客户端的块整块忽略)
constexpr std::string_view kTuiBlockNames[] = {
    "Text",     "Divider",  "Gap",     "Button",  "Block",    "Row",   "Column",
    "Expanded", "Spacer",   "SizedBox", "Padding", "Align",    "Collapse", "Spinner", "KV",
    "Table",    "Tree",     "Progress", "Badge",   "Control",  "Markdown", "Icon",
    "Sparkline", "ListViewBase", "ListView", "agentxx.Diff", "agentxx.Diagram",
};

/// 动作 id 是否为域内的提交/取消 (中断提交行的按钮由描述层表达为普通按钮,
/// 点击语义仍是"提交/取消整份表单", 命中类型要按提交行登记)
bool isFormSubmitAction(std::string_view id) {
    return id == kFormSubmitActionId || id == kFormCancelActionId;
}

/// 动作是否可点 (按钮、可点文本、列表项与菜单项共用同一判据)
/// - 域内的提交/取消由主程序处理, 只要求提供了表单状态 (插件不必绑定动作处理器)
/// - 其余动作要求快照里存在该插件的绑定; 未提供注册表快照时按可点处理
///   (离屏渲染 / 测试场景没有快照)
bool isActionable(std::string_view actionId, bool disabled, const UiRenderCtx& ctx) {
    if (actionId.empty() || disabled) {
        return false;
    }
    if (isFormSubmitAction(actionId)) {
        return ctx.form != nullptr;
    }
    return ctx.registry == nullptr || hasPluginBinding(ctx.plugin, ctx.registry);
}

// ---------------------------------------------------------------------------
// 主渲染分发
// ---------------------------------------------------------------------------

Rows renderItemRows(const Item& item, const UiRenderCtx& ctx, UiRenderResult& out);

/// 相邻的 Text 与 Button 并成一行 (返回空表示不能合并, 调用方按普通顺序渲染)
///
/// 条件: 两项分别是 Text 与 Button, 且各自都只产出一行。返回值是本行的元素与
/// 命中区域 (按钮侧的区域已按文本宽度右移, 仍是本行的局部坐标)。
std::optional<std::pair<Element, std::vector<UiHitRegion>>> renderTextWithButton(
    const Item&        textItem,
    const Item&        buttonItem,
    const UiRenderCtx& ctx,
    UiRenderResult&    out
);

/// 相邻的 Text 与 Button 合成一行 (成功时把 index 推进一位, 合并结果写进 row)
///
/// 面板分组里的“标题 + 按钮”靠这条规则落在同一行; 纵向排列的子项列表与面板顶层
/// ([renderItems]) 用同一份判断。
bool mergeAdjacentTextButton(
    const std::vector<Item>& items,
    size_t&                  index,
    const UiRenderCtx&       ctx,
    UiRenderResult&          out,
    Row&                     row
) {
    if (index + 1 >= items.size()) {
        return false;
    }
    const Item& textItem   = items[index];
    const Item& buttonItem = items[index + 1];
    if (textItem.kind != "Text" || !textItem.visible || buttonItem.kind != "Button"
        || !buttonItem.visible) {
        return false;
    }
    auto merged = renderTextWithButton(textItem, buttonItem, ctx, out);
    if (!merged) {
        return false;
    }
    row.element = std::move(merged->first);
    row.regions = std::move(merged->second);
    ++index;
    return true;
}

/// 渲染子项列表 (返回中间行模型; 容器统一偏移区域坐标并附加命中框)
///
/// 相邻的 Text 与 Button 在子项列表里也并成一行: 面板分组里“标题 + 按钮”就是
/// 这样写的, 与面板顶层 ([renderItems]) 的规则一致。
Rows renderChildren(const std::vector<Item>& items, const UiRenderCtx& ctx, UiRenderResult& out) {
    Rows rows;
    for (size_t i = 0; i < items.size(); ++i) {
        Row merged;
        if (mergeAdjacentTextButton(items, i, ctx, out, merged)) {
            rows.push_back(std::move(merged));
            continue;
        }
        auto sub = renderItemRows(items[i], ctx, out);
        rows.insert(
            rows.end(),
            std::make_move_iterator(sub.begin()),
            std::make_move_iterator(sub.end())
        );
    }
    return rows;
}

/// 子项渲染上下文 (指定可用宽度与缩进层数)
UiRenderCtx childCtx(const UiRenderCtx& ctx, int width, int indent) {
    UiRenderCtx sub = ctx;
    sub.width       = width;
    sub.indent      = indent;
    return sub;
}

/// 文本类降级行 (fallback / 描述层未支持的组件降级)
Rows fallbackRows(
    const Item&        item,
    const UiRenderCtx& ctx,
    UiRenderResult&    out,
    std::string_view   text0 = {}
) {
    const std::string fallback = text0.empty() ? item.fallback : std::string{text0};
    if (fallback.empty()) {
        return {};
    }
    Item textItem = pluginxx::ui::build::caption(fallback);
    textItem.dim  = true;
    textItem.wrap = true;
    return renderItemRows(textItem, ctx, out);
}

/// 相邻的 Text 与 Button 渲染成同一行 (返回空表示不能合并, 调用方按普通顺序渲染)
///
/// 触发条件: 两项分别是 Text 与 Button, 各自都只产出一行, 且 Text 左对齐。
/// 居中/靠右对齐的 Text 会先补空白到可用宽度, 按钮位置无法再用文本宽度推算。
std::optional<std::pair<Element, std::vector<UiHitRegion>>> renderTextWithButton(
    const Item&        textItem,
    const Item&        buttonItem,
    const UiRenderCtx& ctx,
    UiRenderResult&    out
) {
    if (!textItem.align.empty() && textItem.align != "start") {
        return std::nullopt;
    }
    UiRenderResult left;
    renderItem(textItem, ctx, left);
    if (left.rows.size() != 1) {
        return std::nullopt;
    }
    UiRenderCtx buttonCtx = ctx;
    buttonCtx.indent      = 0; // 按钮紧跟文本之后, 不再重复基础缩进
    UiRenderResult right;
    renderItem(buttonItem, buttonCtx, right);
    if (right.rows.size() != 1) {
        return std::nullopt;
    }

    // 合并后各区域仍用合并行的局部坐标: 按钮侧区域按文本宽度右移
    // (文本自己已经按 ctx.indent 缩进, 所以这里带上它)
    const int prefixCols = ctx.indent + pluginxx::ui::displayWidth(textOf(textItem.text, ctx));
    auto      regions    = std::move(left.rows[0].regions);
    for (auto& region : right.rows[0].regions) {
        regions.push_back(region.offsetBy(prefixCols, 0));
    }
    for (auto& builder : left.builders) {
        out.builders.push_back(std::move(builder));
    }
    for (auto& builder : right.builders) {
        out.builders.push_back(std::move(builder));
    }
    Element element = hbox({std::move(left.rows[0].element), std::move(right.rows[0].element)});
    return std::make_pair(std::move(element), std::move(regions));
}

/// 文本 + 按钮合并为一行 (返回 false 表示无法合并, 调用方按普通顺序渲染)
bool mergeTextButton(
    const Item&        textItem,
    const Item&        buttonItem,
    const UiRenderCtx& ctx,
    UiRenderResult&    out
) {
    auto merged = renderTextWithButton(textItem, buttonItem, ctx, out);
    if (!merged) {
        return false;
    }
    UiRow row;
    row.lines   = 1;
    row.element = std::move(merged->first);
    row.regions = std::move(merged->second);
    if (!row.regions.empty()) {
        // 反射框必须由元素自持: 本函数直接把 UiRow 交给调用方, 调用方通常只搬走
        // Element (ScrollItem/面板缓存) —— UiRow::box 随局部 UiRenderResult 析构,
        // 用 FTXUI 的 reflect(Box&) (只存引用) 时元素后续布局会写已释放内存
        // (见 [OwnedReflect]; 该路径不过 renderItem, 需在此自行包装)
        auto box    = std::make_shared<ftxui::Box>(kNoBox);
        row.box     = box;
        row.element = std::make_shared<OwnedReflect>(std::move(row.element), std::move(box));
    }
    out.rows.push_back(std::move(row));
    return true;
}

// ---------------------------------------------------------------------------
// 列表块 (ListViewBase / ListView)
// ---------------------------------------------------------------------------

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

/// 布局取值: 显式声明的直接用, `auto` 按内容挑
/// - 有副标题或右侧文字 → 列表 (一行一项才放得下)
/// - 否则项够多且宽度够 → 网格; 其余为列表
ListLayoutKind resolveListLayout(const Item& item, int avail, size_t count) {
    if (item.layout == "grid") {
        return ListLayoutKind::Grid;
    }
    if (item.layout == "multiList") {
        return ListLayoutKind::MultiList;
    }
    if (item.layout == "list") {
        return ListLayoutKind::List;
    }
    for (const auto& entry : item.items) {
        if (!entry.subtitle.empty() || !entry.trailing.empty()) {
            return ListLayoutKind::List;
        }
    }
    if (count >= 6 && avail >= 40) {
        return ListLayoutKind::Grid;
    }
    return ListLayoutKind::List;
}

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
    const auto&       theme      = *ctx.theme;
    const int         avail      = std::max(1, contentWidth(ctx));
    const bool        card       = (item.variant != "plain");
    const Insets      pad        = item.hasPadding ? insetsOf(item.padding) : Insets{};
    const int         frame      = (card ? 2 : 0) + pad.left + pad.right;
    const int         innerW     = std::max(1, avail - frame);
    const bool        isListView = (item.kind == "ListView");
    const UiRenderCtx childView  = childCtx(ctx, innerW, 0);

    Rows body;
    auto append = [&body](Rows sub) {
        for (auto& row : sub) {
            body.push_back(std::move(row));
        }
    };
    // 头部块 (任意组件; 逐行渲染): 与子块一样在描述层适配时已降级, 这里不再补适配
    append(renderChildren(item.headerBlocks, childView, out));

    // 工具条: 自定义块逐行显示, 菜单排成一排按钮 (终端没有"更多"弹出层)
    if (isListView) {
        append(renderChildren(item.toolbar, childView, out));
        std::vector<ListButton> menuButtons;
        for (const auto& entry : item.menu) {
            const std::string label = textOf(entry.title, ctx);
            if (label.empty()) {
                continue;
            }
            menuButtons.push_back(
                ListButton{label, actionIdOf(entry.action), entry.action.argsJson}
            );
        }
        append(listButtonRows(menuButtons, ctx, innerW));
        if (item.showCount) {
            Row row;
            row.element = text(trf("ui.listCount", item.items.size())) | color(theme.hintColor)
                          | theme.dim();
            body.push_back(std::move(row));
        }
    }

    if (item.items.empty()) {
        std::string hint = textOf(item.emptyText, ctx);
        if (hint.empty()) {
            hint = std::string{tr("ui.listEmpty")};
        }
        Row row;
        row.element = text(hint) | color(theme.hintColor) | theme.dim();
        body.push_back(std::move(row));
    } else {
        // 一项的动作: 自己的优先, 否则用列表声明的 itemAction
        auto actionOfItem = [&item](size_t index) -> const pluginxx::ui::Action& {
            const auto& entry = item.items[index];
            return entry.action.empty() ? item.itemAction : entry.action;
        };
        // 一项的命中区域 (w <= 0 = 延伸到行右边界)
        auto itemRegions = [&](size_t index, int x, int w) {
            std::vector<UiHitRegion> regions;
            const auto&              action   = actionOfItem(index);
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
            region.arg     = listItemArgs(action, item.items[index], index);
            region.plugin  = ctx.plugin;
            region.ownerId = ctx.ownerId;
            regions.push_back(std::move(region));
            return regions;
        };
        // 列表布局: 一行一项
        auto listLine = [&](size_t index) {
            const auto&       entry = item.items[index];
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
            row.regions = itemRegions(index, 0, 0);
            return row;
        };
        // 网格/多列的一行: `indices` 按从左到右排
        auto cellLine = [&](const std::vector<size_t>& indices, int cols) {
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
                const auto&  entry   = item.items[index];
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
                for (auto& region : itemRegions(index, x, w)) {
                    regions.push_back(std::move(region));
                }
                x += w;
            }
            Row row;
            row.element = hbox(std::move(cells));
            row.lines   = 1;
            row.regions = std::move(regions);
            return row;
        };

        // 每行显示的项数 (`items = 0` 表示菜单行等不占项的位置)
        struct ItemLine {
            Row    row;
            size_t items = 0;
        };
        std::vector<ItemLine> itemLines;
        const ListLayoutKind  layout = resolveListLayout(item, innerW, item.items.size());
        if (layout == ListLayoutKind::List) {
            for (size_t i = 0; i < item.items.size(); ++i) {
                itemLines.push_back(ItemLine{listLine(i), 1});
                // 选中项的每项菜单 (终端没有长按/右键, 只在选中项下面展开)
                if (!isListView || item.itemMenu.empty() || !item.items[i].selected) {
                    continue;
                }
                std::vector<ListButton> menuButtons;
                for (const auto& entry : item.itemMenu) {
                    const std::string label = textOf(entry.title, ctx);
                    if (label.empty()) {
                        continue;
                    }
                    menuButtons.push_back(ListButton{
                        label,
                        actionIdOf(entry.action),
                        listItemArgs(entry.action, item.items[i], i)
                    });
                }
                for (auto& row : listButtonRows(menuButtons, ctx, innerW, 2)) {
                    itemLines.push_back(ItemLine{std::move(row), 0});
                }
            }
        } else {
            const size_t count = item.items.size();
            if (layout == ListLayoutKind::Grid) {
                const int maxCols = std::max(1, innerW / 16);
                const int cols
                    = static_cast<int>(std::min<size_t>(count, static_cast<size_t>(maxCols)));
                for (size_t start = 0; start < count; start += static_cast<size_t>(cols)) {
                    std::vector<size_t> indices;
                    for (int c = 0; c < cols && start + static_cast<size_t>(c) < count; ++c) {
                        indices.push_back(start + static_cast<size_t>(c));
                    }
                    itemLines.push_back(ItemLine{cellLine(indices, cols), indices.size()});
                }
            } else {
                const int maxCols = std::max(1, innerW / 20);
                const int cols
                    = static_cast<int>(std::min<size_t>(count, static_cast<size_t>(maxCols)));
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
                    itemLines.push_back(ItemLine{cellLine(indices, cols), indices.size()});
                }
            }
        }

        // 高度上限: height 表示列表最多占几行, 超出时截断 (预留一行放提示)
        size_t capacity = std::numeric_limits<size_t>::max();
        if (!item.height.isAuto()) {
            const int declared = rowsOf(item.height, true);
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
            body.push_back(std::move(line.row));
        }
        if (shownItems < item.items.size() && used + 1 <= capacity) {
            Row row;
            row.element = text(trf("ui.listMore", item.items.size() - shownItems))
                          | color(theme.hintColor) | theme.dim();
            body.push_back(std::move(row));
        }
    }

    // 列表动作按钮 (声明了哪个出现哪个): 终端不维护"编辑态", 点击只派发动作
    if (isListView) {
        std::vector<ListButton> actions;
        auto addAction = [&](const pluginxx::ui::Action& action, std::string_view labelKey) {
            const std::string actionId = actionIdOf(action);
            if (actionId.empty()) {
                return;
            }
            actions.push_back(ListButton{std::string{tr(labelKey)}, actionId, action.argsJson});
        };
        addAction(item.editAction, "ui.edit");
        addAction(item.saveAction, "ui.save");
        addAction(item.addAction, "ui.add");
        addAction(item.removeAction, "ui.remove");
        addAction(item.removeCheckedAction, "ui.removeChecked");
        addAction(item.positionAction, "ui.locate");
        addAction(item.refreshAction, "ui.refresh");
        addAction(item.loadMoreAction, "ui.loadMore");
        append(listButtonRows(actions, ctx, innerW));
    }

    // 尾部块
    append(renderChildren(item.footerBlocks, childView, out));

    // 组合: 内边距 + 卡片边框 (与 Block 同一形态)
    Row     inner = stackRows(body);
    Element el    = std::move(inner.element);
    if (pad.left > 0 || pad.right > 0) {
        el = hbox({text(spaces(pad.left)), std::move(el), text(spaces(pad.right))});
    }
    for (int i = 0; i < pad.top; ++i) {
        el = vbox({text(" "), std::move(el)});
    }
    for (int i = 0; i < pad.bottom; ++i) {
        el = vbox({std::move(el), text(" ")});
    }
    if (card) {
        el = std::move(el) | borderStyled(BorderStyle::LIGHT) | color(theme.hintColor);
    }

    Row row;
    row.element = std::move(el);
    row.lines   = inner.lines + static_cast<size_t>(pad.top + pad.bottom) + (card ? 2U : 0U);
    const int dx = (card ? 1 : 0) + pad.left;
    const int dy = (card ? 1 : 0) + pad.top;
    for (const auto& region : inner.regions) {
        row.regions.push_back(region.offsetBy(dx, dy));
    }
    return row;
}

Rows renderItemRows(const Item& item, const UiRenderCtx& ctx, UiRenderResult& out) {
    Rows rows;
    if (ctx.theme == nullptr) {
        return rows;
    }
    const auto& theme = *ctx.theme;

    // 未知 kind: 降级为 fallback 文本 (无 fallback 则跳过)
    if (!item.known) {
        return fallbackRows(item, ctx, out);
    }

    // 公共字段 visible 为假: 不画这一块 (也不占位)
    if (!item.visible) {
        return rows;
    }

    const std::string pad     = spaces(ctx.indent);
    const int         padCols = static_cast<int>(pad.size());
    auto              padRow  = [&](Element el) -> Element {
        return pad.empty() ? std::move(el) : hbox({text(pad), std::move(el)});
    };
    auto pushPlain = [&](Element el, size_t lines, std::vector<UiHitRegion> regions = {}) {
        Row row;
        row.element = padRow(std::move(el));
        row.lines   = std::max<size_t>(1, lines);
        for (auto& region : regions) {
            region.x += padCols;
            row.regions.push_back(std::move(region));
        }
        rows.push_back(std::move(row));
    };
    /// 登记一个"整行可点"区域 (文本/容器类组件的 action)
    auto actionRegion
        = [&](const pluginxx::ui::Action& action, int lines) -> std::vector<UiHitRegion> {
        std::vector<UiHitRegion> regions;
        const std::string        id = actionIdOf(action);
        if (id.empty()) {
            return regions;
        }
        UiHitRegion region;
        region.x       = 0;
        region.y       = 0;
        region.w       = 0; // 整行可点
        region.h       = std::max(1, lines);
        region.id      = id;
        region.arg     = action.argsJson.empty() ? "{}" : action.argsJson;
        region.plugin  = ctx.plugin;
        region.ownerId = ctx.ownerId;
        regions.push_back(std::move(region));
        return regions;
    };

    // ---------------- Text ----------------
    if (item.kind == "Text") {
        std::string resolvedColor = item.color;
        if (item.textType == "title" && (resolvedColor.empty() || resolvedColor == "normal")) {
            resolvedColor = "accent";
        } else if (item.textType == "caption"
                   && (resolvedColor.empty() || resolvedColor == "normal")) {
            resolvedColor = "hint";
        }
        Color      textColor = itemColor(resolvedColor, theme);
        const auto lines     = textLines(item, ctx);
        if (lines.empty()) {
            return rows;
        }
        const int avail = std::max(1, contentWidth(ctx));
        for (size_t i = 0; i < lines.size(); ++i) {
            // 行内对齐 (start/center/end): 用空格补齐到可用宽度, 保证命中区域可计算
            int         leftPad = 0;
            std::string line    = lines[i];
            const int   used    = pluginxx::ui::displayWidth(line);
            if (item.align == "center" && used < avail) {
                leftPad = (avail - used) / 2;
            } else if (item.align == "end" && used < avail) {
                leftPad = avail - used;
            }
            if (leftPad > 0) {
                line = spaces(leftPad) + line;
            }
            Element el = text(line) | color(textColor);
            if (item.bold || item.textType == "title") {
                el = el | bold;
            }
            if (item.dim || item.textType == "caption") {
                el = el | theme.dim();
            }
            if (!item.wrap) {
                el = el | xflex_shrink;
            }
            std::vector<UiHitRegion> regions;
            if (i == 0) {
                regions = actionRegion(item.action, static_cast<int>(lines.size()));
                for (auto& region : regions) {
                    region.x += leftPad;
                }
            }
            pushPlain(std::move(el), 1, std::move(regions));
        }
        return rows;
    }

    // ---------------- Markdown ----------------
    if (item.kind == "Markdown") {
        if (item.markdown.empty()) {
            return rows;
        }
        const int width = contentWidth(ctx);
        auto [el, builder] = renderMarkdown(
            item.markdown,
            itemColor(item.color, theme),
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
        pushPlain(std::move(el), markdownLines);
        return rows;
    }

    // ---------------- Diff（客户端专属块：agentxx.Diff） ----------------
    if (item.kind == "agentxx.Diff") {
        size_t lines = 0;
        auto   el    = renderPluginDiff(
            std::string(item.clientString("path")),
            std::string(item.clientString("oldStr")),
            std::string(item.clientString("newStr")),
            theme,
            ctx.width,
            &lines
        );
        pushPlain(std::move(el), std::max<size_t>(1, lines));
        return rows;
    }

    // ---------------- Divider / Gap ----------------
    if (item.kind == "Divider") {
        if (ctx.separatorStyle == UiSeparatorStyle::Block) {
            // 面性风格: 分隔用整行浅色背景区块 (不画横线)
            // 背景色须施加在整行元素上 (元素被分配整行宽度, 装饰器按整框着色)
            Row row;
            row.element = padRow(text(" ")) | bgcolor(theme.surfaceFooterColor);
            rows.push_back(std::move(row));
        } else {
            pushPlain(text("─") | color(theme.hintColor) | theme.dim() | xflex_shrink, 1);
        }
        return rows;
    }
    if (item.kind == "Gap") {
        // 终端留白按格换算: 12u(默认) ≈ 1 行; 换算成 0 时该留白消失
        int rowsCount = rowsOf(item.size);
        if (rowsCount <= 0 && item.size.isAuto()) {
            rowsCount = tuiUiCapabilities().rowsOf(tuiUiCapabilities().gap);
        }
        for (int i = 0; i < std::max(0, rowsCount); ++i) {
            pushPlain(text(" "), 1);
        }
        return rows;
    }

    // ---------------- Badge ----------------
    if (item.kind == "Badge") {
        const std::string value = textOf(item.text, ctx);
        if (value.empty()) {
            return rows;
        }
        pushPlain(text("● " + value) | color(itemColor(item.color, theme)), 1);
        return rows;
    }

    // ---------------- Diagram（客户端专属块：agentxx.Diagram） ----------------
    if (item.kind == "agentxx.Diagram") {
        auto [el, lines] = buildDiagram(item, ctx);
        if (lines == 0) {
            return rows;
        }
        pushPlain(std::move(el) | flex, lines);
        return rows;
    }

    // ---------------- Icon (终端用 glyph; 没有 glyph 用 alt 文本; 都没有则跳过) ----------------
    if (item.kind == "Icon") {
        std::string mark = item.glyph;
        if (mark.empty()) {
            mark = textOf(item.alt, ctx);
        }
        if (mark.empty()) {
            return rows;
        }
        pushPlain(
            text(mark) | color(itemColor(item.color, theme)),
            1,
            actionRegion(item.action, 1)
        );
        return rows;
    }

    // ---------------- Button ----------------
    if (item.kind == "Button") {
        const std::string label   = textOf(item.label, ctx);
        const std::string caption = buttonCaption(label, item.glyph, item.icon);
        Element           el      = buttonElement(
            caption, item.color, item.variant, theme, item.disabled, item.highlight
        );
        const std::string actionId = actionIdOf(item.action);
        std::vector<UiHitRegion> regions;
        // 域内的表单提交/取消动作由主程序处理 (插件不需要绑定动作处理器), 其余动作要求
        // 快照里存在该插件的绑定; 未提供表单状态时提交行只是展示, 不登记命中区域
        const bool formSubmit = isFormSubmitAction(actionId);
        const bool actionable = isActionable(actionId, item.disabled, ctx);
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
        pushPlain(std::move(el) | xflex_shrink, 1, std::move(regions));
        return rows;
    }

    // ---------------- 结构化与图表组件 ----------------
    if (item.kind == "Progress") {
        pushPlain(renderProgress(item, ctx).element, 1);
        return rows;
    }
    if (item.kind == "Sparkline") {
        auto row = renderSparkline(item, ctx);
        pushPlain(row.element, row.lines);
        return rows;
    }
    if (item.kind == "KV") {
        auto row = renderKeyValue(item, ctx);
        pushPlain(row.element, row.lines);
        return rows;
    }
    if (item.kind == "Table") {
        auto row = renderTable(item, ctx);
        pushPlain(row.element, row.lines, std::move(row.regions));
        return rows;
    }
    if (item.kind == "Tree") {
        auto row = renderTree(item, ctx);
        pushPlain(row.element, row.lines, std::move(row.regions));
        return rows;
    }
    if (item.kind == "ListViewBase" || item.kind == "ListView") {
        auto row = renderListBlock(item, ctx, out);
        pushPlain(std::move(row.element), row.lines, std::move(row.regions));
        return rows;
    }

    // ---------------- Row (横向组合) ----------------
    if (item.kind == "Row") {
        const int n = static_cast<int>(item.children.size());
        if (n == 0) {
            return rows;
        }
        const int        avail = std::max(1, contentWidth(ctx));
        const int        gap   = item.hasGap ? gapCols(item.gap) : 0;
        std::vector<int> fixed(static_cast<size_t>(n), 0);
        std::vector<int> weights(static_cast<size_t>(n), 0);
        for (int i = 0; i < n; ++i) {
            const auto& child = item.children[static_cast<size_t>(i)];
            if (child.kind == "SizedBox" && child.width.isValue()) {
                fixed[static_cast<size_t>(i)] = std::max(1, colsOf(child.width, avail, true));
            } else if (child.kind == "Expanded" || child.kind == "Spacer") {
                weights[static_cast<size_t>(i)] = std::max(1, child.flex);
            } else if (child.kind == "Button") {
                // 按钮按自身显示宽度占一列，剩下的宽度留给同一行的文字：
                // 两列平分会把 `|- 硬件: … [更换]` 的文字截掉一半
                const std::string caption = buttonCaption(
                    textOf(child.label, ctx),
                    child.glyph,
                    child.icon
                );
                fixed[static_cast<size_t>(i)] = std::max(1, buttonWidth(caption));
            }
        }
        // cross = stretch 在终端里没有含义（子块本来就占自己那一行），宽度分配不拿它当依据
        const auto widths = layoutColumnWidths(fixed, weights, avail, gap, false);

        /// 一列渲染好的内容（纵向对齐要看到全部列的行数，所以先存起来再组装）
        struct RenderedColumn {
            Element                  element;
            size_t                   lines = 1;
            std::vector<UiHitRegion> regions;
        };
        std::vector<RenderedColumn> columns;
        size_t                      maxLines = 1;
        for (int i = 0; i < n; ++i) {
            const int   w     = std::max(1, widths[static_cast<size_t>(i)]);
            const Item& child = item.children[static_cast<size_t>(i)];
            // 列内子项按列宽渲染 (indent = 0: 本行的基础缩进由 pushPlain 叠加)
            Rows subRows;
            if (child.kind == "Spacer") {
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

        // main = spaceBetween: 把剩余的宽度摊到列间隙上（只有一列时无意义）
        int usedWidth = gap * (n - 1);
        for (int i = 0; i < n; ++i) {
            usedWidth += widths[static_cast<size_t>(i)];
        }
        const int extraGap
            = (item.main == "spaceBetween" && n > 1 && avail > usedWidth)
                  ? (avail - usedWidth) / (n - 1)
                  : 0;
        const int stepX = gap + extraGap;

        // cross = start / center / end: 列与列之间的纵向对齐（终端里补空行）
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
            // main = spaceBetween: 末列内容靠右（两端对齐的右端），其余列保持左对齐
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

        // main = center / end: 整行留白（spaceBetween 已在列间隙里摊掉）
        Element rowEl = hbox(std::move(columnEls));
        if (item.main == "center") {
            rowEl = hbox({filler(), std::move(rowEl), filler()});
        } else if (item.main == "end") {
            rowEl = hbox({filler(), std::move(rowEl)});
        }
        pushPlain(std::move(rowEl), maxLines, std::move(regions));
        return rows;
    }

    // ---------------- Column (纵向组合) ----------------
    if (item.kind == "Column") {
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
            auto sub = renderItemRows(item.children[i], ctx, out);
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
            rows.push_back(std::move(row));
        }
        return rows;
    }

    // ---------------- Expanded / Spacer (不在 flex 容器内时的退化形态) ----------------
    if (item.kind == "Expanded") {
        return renderChildren(item.children, ctx, out);
    }
    if (item.kind == "Spacer") {
        pushPlain(text(" "), 1);
        return rows;
    }

    // ---------------- SizedBox ----------------
    if (item.kind == "SizedBox") {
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
                pushPlain(text(spaces(width > 0 ? width : 1)), 1);
            }
            return rows;
        }
        const int childWidth = (width > 0) ? width : avail;
        auto      sub        = renderChildren(item.children, childCtx(ctx, childWidth, 0), out);
        for (auto& row : sub) {
            Element el = std::move(row.element);
            if (width > 0) {
                el = std::move(el) | size(WIDTH, EQUAL, width);
            }
            pushPlain(std::move(el), row.lines, std::move(row.regions));
        }
        // 高度只保证下限 (超出时按内容渲染, 终端不做裁剪)
        int rendered = 0;
        for (const auto& row : sub) {
            rendered += static_cast<int>(std::max<size_t>(1, row.lines));
        }
        for (int i = rendered; i < height; ++i) {
            pushPlain(text(" "), 1);
        }
        return rows;
    }

    // ---------------- Padding ----------------
    if (item.kind == "Padding") {
        const Insets insets = insetsOf(item.padding);
        for (int i = 0; i < insets.top; ++i) {
            pushPlain(text(" "), 1);
        }
        const int innerW = std::max(1, contentWidth(ctx) - insets.left - insets.right);
        auto      sub
            = renderChildren(item.children, childCtx(ctx, innerW, ctx.indent + insets.left), out);
        for (auto& row : sub) {
            if (insets.right > 0 && row.element) {
                row.element = hbox({std::move(row.element), text(spaces(insets.right))});
            }
            rows.push_back(std::move(row));
        }
        for (int i = 0; i < insets.bottom; ++i) {
            pushPlain(text(" "), 1);
        }
        return rows;
    }

    // ---------------- Align ----------------
    if (item.kind == "Align") {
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
            rows.push_back(std::move(row));
        }
        return rows;
    }

    // ---------------- Block (内容块) ----------------
    if (item.kind == "Block") {
        const std::string variant = item.variant.empty() ? "card" : item.variant;
        const bool        border  = (variant == "card");
        // inset: 左右各缩进 1 列 (终端没有背景块时用缩进表达"内容区")
        const int insetCols = (variant == "inset") ? 1 : 0;
        Insets    blockPad  = insetsOf(item.padding);
        if (blockPad.empty()) {
            blockPad.left  = border ? 1 : 0;
            blockPad.right = border ? 1 : 0;
        }
        const Insets margin = insetsOf(item.margin);
        const int    frame  = (border ? 2 : 0) + blockPad.left + blockPad.right + insetCols * 2;
        const int    innerW = std::max(1, contentWidth(ctx) - frame);

        for (int i = 0; i < margin.top; ++i) {
            pushPlain(text(" "), 1);
        }
        auto    inner   = stackRows(renderChildren(item.children, childCtx(ctx, innerW, 0), out));
        Element innerEl = std::move(inner.element);
        if (insetCols > 0) {
            innerEl = hbox({text(spaces(insetCols)), std::move(innerEl)});
        }
        if (blockPad.left > 0 || blockPad.right > 0) {
            innerEl = hbox({
                text(spaces(blockPad.left)),
                std::move(innerEl),
                text(spaces(std::max(0, blockPad.right))),
            });
        }
        Element boxEl = std::move(innerEl);
        for (int i = 0; i < blockPad.top; ++i) {
            boxEl = vbox({text(" "), std::move(boxEl)});
        }
        for (int i = 0; i < blockPad.bottom; ++i) {
            boxEl = vbox({std::move(boxEl), text(" ")});
        }
        if (border) {
            const std::string title = textOf(item.title, ctx);
            if (title.empty()) {
                boxEl
                    = std::move(boxEl) | borderStyled(BorderStyle::LIGHT) | color(theme.hintColor);
            } else {
                boxEl = window(
                            text(title) | color(theme.accentColor) | bold,
                            std::move(boxEl),
                            BorderStyle::LIGHT
                        )
                        | color(theme.hintColor);
            }
        }
        const int    dx = (border ? 1 : 0) + blockPad.left + insetCols;
        const int    dy = (border ? 1 : 0) + blockPad.top;
        const size_t lines
            = inner.lines + static_cast<size_t>(blockPad.top + blockPad.bottom)
              + (border ? 2u : 0u);
        std::vector<UiHitRegion> regions;
        for (const auto& region : inner.regions) {
            regions.push_back(region.offsetBy(dx, dy));
        }
        pushPlain(std::move(boxEl), lines, std::move(regions));
        for (int i = 0; i < margin.bottom; ++i) {
            pushPlain(text(" "), 1);
        }
        return rows;
    }

    // ---------------- Spinner (加载动画的一帧) ----------------
    if (item.kind == "Spinner") {
        if (!item.active) {
            return rows;
        }
        // intervalMs 是插件要求的帧间隔 (0 = 缺省值); 取帧在绘制阶段, 元素可复用
        pushPlain(
            spinnerGlyph(item.intervalMs) | color(itemColor(item.color, theme)),
            1
        );
        return rows;
    }

    // ---------------- Collapse (可折叠分组) ----------------
    if (item.kind == "Collapse") {
        bool expanded = item.expanded;
        if (ctx.collapseExpanded) {
            expanded = ctx.collapseExpanded(item.id, item.expanded);
        }
        const std::string title = textOf(item.title, ctx);
        // 正在跑（loading）时前导标记换成加载动画；仍然可点开/合上。
        // 动画帧后补一个空格，与 `+ ` / `- ` 同宽，标题不会左右跳
        // (动画帧在绘制阶段取, 元素被缓存复用时也继续转)
        Element marker = item.loading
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
        pushPlain(std::move(header), 1, std::move(regions));
        if (expanded) {
            // 子项自带缩进 (与标题右移 2 列对齐), 直接追加不额外补白
            auto sub = renderChildren(item.children, childCtx(ctx, ctx.width, ctx.indent + 2), out);
            for (auto& row : sub) {
                rows.push_back(std::move(row));
            }
        }
        return rows;
    }

    // ---------------- Control (交互控件) ----------------
    if (item.kind == "Control") {
        const bool        interactive = ctx.form != nullptr;
        // 禁用态: 不登记命中区域 (点不动) 且整行减淡
        const bool        disabled    = item.disabled;
        const std::string label       = textOf(item.label, ctx);
        const std::string help        = textOf(item.help, ctx);
        const bool        inlineLabel = (item.control == "checkbox" || item.control == "switch");
        /// 控件本体那一行（表头/说明行不走它）
        const auto        pushControl
            = [&](Element el, size_t lines, std::vector<UiHitRegion> regions) {
                  if (disabled) {
                      el = std::move(el) | theme.dim();
                      regions.clear();
                  }
                  pushPlain(std::move(el), lines, std::move(regions));
              };
        // 输入类控件 (text/number/password): help 作为输入框内的占位文本 (空值时显示),
        // 不再单起一行说明 (与主消息输入框的占位行为一致)
        const bool inputLike
            = (item.control == "text" || item.control == "number" || item.control == "password");
        if (!label.empty() && !inlineLabel) {
            pushPlain(text(label) | color(theme.accentColor) | bold, 1);
        }
        if (!help.empty() && !inputLike) {
            const int helpW = std::max(1, contentWidth(ctx));
            for (const auto& line : wrapTextToLines(help, helpW)) {
                pushPlain(text(line) | color(theme.hintColor) | theme.dim(), 1);
            }
        }
        const std::string caption = label.empty() ? item.id : label;
        if (inlineLabel) {
            const bool checked = controlChecked(item, ctx.form);
            Element    mark    = text(checked ? "[ ✓ ] " : "[   ] ")
                           | color(checked ? theme.accentColor : theme.hintColor);
            if (checked) {
                mark = mark | bold;
            }
            Element el = hbox({std::move(mark), text(caption) | color(theme.normalColor)});
            std::vector<UiHitRegion> regions;
            if (interactive && !disabled && !item.id.empty()) {
                addControlRegion(regions, ctx, item, 0, 0, 0, 0);
            }
            pushControl(std::move(el), 1, std::move(regions));
        } else if (item.control == "text" || item.control == "password") {
            // 整行输入框: 点击行内任意位置聚焦输入 (w = 0 表示延伸到行右边界)
            // 密码控件同样是输入框, 只是显示文本打码 (占位文本仍用 help)
            const std::string        value = controlEditText(item, ctx.form);
            std::vector<UiHitRegion> regions;
            if (interactive && !disabled && !item.id.empty()) {
                addControlRegion(regions, ctx, item, 0, 0, 0, 0);
            }
            pushControl(
                inputFieldRow(
                    item.control == "password" ? maskedText(value) : value,
                    help,
                    item,
                    ctx
                ),
                1,
                std::move(regions)
            );
        } else if (item.control == "number") {
            // 整行输入框 + 两端步进按钮 "[ - ]" / "[ + ]" (值区域撑满其余宽度)
            const std::string        value  = controlEditText(item, ctx.form);
            constexpr int            kStepW = 5; // "[ - ]" 与 "[ + ]" 的显示宽度
            const int                rowW   = contentWidth(ctx);
            Element                  el     = hbox({
                inputStepButton("[ - ]", theme),
                inputFieldRow(value, help, item, ctx) | flex,
                inputStepButton("[ + ]", theme),
            });
            std::vector<UiHitRegion> regions;
            if (interactive && !disabled && !item.id.empty()) {
                addControlRegion(regions, ctx, item, 0, 0, kStepW, kControlSubDec);
                if (rowW > kStepW * 2) {
                    // 宽度可知: "+" 贴右边界, 值区域延伸到 "+" 之前
                    // (顺序在 "+" 之后登记: 命中查询取第一个匹配项)
                    addControlRegion(regions, ctx, item, rowW - kStepW, 0, kStepW, kControlSubInc);
                    addControlRegion(regions, ctx, item, kStepW, 0, 0, kControlSubEdit);
                } else {
                    // 宽度未知 (不限宽渲染): 按内容宽度估算
                    const int valueW = inputFieldWidth(value.empty() ? help : value);
                    addControlRegion(regions, ctx, item, kStepW, 0, valueW, kControlSubEdit);
                    addControlRegion(regions, ctx, item, kStepW + valueW, 0, kStepW, kControlSubInc);
                }
            }
            pushControl(std::move(el), 1, std::move(regions));
        } else if (item.control == "buttons") {
            const int                selected = controlSelected(item, ctx.form);
            Elements                 els;
            std::vector<UiHitRegion> regions;
            int                      x = 0;
            for (size_t i = 0; i < item.options.size(); ++i) {
                const auto&       opt      = item.options[i];
                const std::string optLabel = textOf(opt.label, ctx);
                const std::string shown    = optLabel.empty() ? caption : optLabel;
                if (i > 0) {
                    els.push_back(text(" "));
                    ++x;
                }
                els.push_back(buttonElement(
                    shown,
                    (static_cast<int>(i) == selected) ? std::string{"accent"} : opt.color,
                    "normal",
                    theme,
                    false,
                    static_cast<int>(i) == selected
                ));
                if (interactive && !disabled && !item.id.empty()) {
                    addControlRegion(
                        regions,
                        ctx,
                        item,
                        x,
                        0,
                        buttonWidth(shown),
                        static_cast<int>(i)
                    );
                }
                x += buttonWidth(shown);
            }
            if (els.empty()) {
                els.push_back(text(tr("ui.none")) | color(theme.hintColor));
            }
            pushControl(hbox(std::move(els)), 1, std::move(regions));
        } else if (item.control == "select") {
            const int                selected = controlSelected(item, ctx.form);
            Elements                 els;
            std::vector<UiHitRegion> regions;
            int                      y = 0;
            for (size_t i = 0; i < item.options.size(); ++i) {
                const auto&       opt      = item.options[i];
                const std::string optLabel = textOf(opt.label, ctx);
                const std::string shown    = optLabel.empty() ? caption : optLabel;
                const bool        active   = (static_cast<int>(i) == selected);
                // 选中项: 指示符 + 反色底 (整行); 未选中: 同宽占位 + 普通色
                Element entry = hbox({
                    text(active ? "+ " : "  "),
                    text(shown) | color(itemColor(opt.color, theme)),
                });
                entry         = active ? entry | bgcolor(theme.buttonActiveBgColor)
                                     | color(theme.buttonActiveTextColor) | bold
                                       : entry;
                els.push_back(std::move(entry));
                if (interactive && !disabled && !item.id.empty()) {
                    addControlRegion(regions, ctx, item, 0, y, 0, static_cast<int>(i));
                }
                ++y;
            }
            if (els.empty()) {
                els.push_back(text(tr("ui.none")) | color(theme.hintColor));
            }
            pushControl(
                vbox(std::move(els)),
                static_cast<size_t>(std::max(1, y)),
                std::move(regions)
            );
        } else {
            pushPlain(text(fmt::format("[control: {}]", item.control)) | color(theme.hintColor), 1);
        }        if (ctx.form != nullptr) {
            if (const auto* state = ctx.form->find(item.id);
                state != nullptr && state->initialized && !state->tip.empty()) {
                pushPlain(text(state->tip) | color(theme.errorColor), 1);
            }
        }
        return rows;
    }

    // ---------------- 其他 (描述层未支持 / 未知组件): fallback 文本 ----------------
    return fallbackRows(item, ctx, out);
}

} // namespace

// ---------------------------------------------------------------------------
// 能力段与适配
// ---------------------------------------------------------------------------

bool tuiHardwareCursorSupported() {
    // FTXUI 在界面安装时探测终端特性: "现代终端"(支持 UTF-8/颜色/VT220+) 能正确
    // 隐藏并定位光标, 其余按不可靠处理。默认值 (尚未探测) 为可靠, 与 FTXUI 自身
    // 的默认行为一致; 探测到老终端后本端自动回退到自绘光标格。
    return ftxui::Terminal::GetQuirks().CursorHiding();
}

const pluginxx::ui::Capabilities& tuiUiCapabilities() {
    static const pluginxx::ui::Capabilities caps = [] {
        pluginxx::ui::Capabilities out;
        out.kind = "tui";
        for (const std::string_view name : kTuiBlockNames) {
            out.blocks.emplace_back(name);
        }
        for (const std::string_view name : pluginxx::ui::gen::kControlKinds) {
            out.controls.emplace_back(name);
        }
        // 每个字符格相当于多少 u / 默认行距: 取描述层常量 (终端可覆盖, 此处用默认值)
        out.cell    = pluginxx::ui::CellSize{};
        out.gap     = pluginxx::ui::gen::kDefaultGap;
        out.percent = true; // 终端可按可用宽度算比例
        out.aspect  = true; // 按字符宽高比近似 (见 SizedBox)
        // 值写法: 构建期求值（`var` / `$bind` / 插值）, 每帧节点由渲染前的
        // `UiValueRuntime` 求值写回字段（见 ui_value_runtime.h）
        out.bind                  = true;
        out.values.var            = true;
        out.values.bind           = true;
        out.values.interpolation  = true;
        out.values.expressions    = false;
        // 插槽: 插件可自建插槽（insert / replace），不支持给插槽传参数与回退块
        out.slots.args       = false;
        out.slots.fallback   = false;
        out.slots.declare    = true;
        out.slots.maxNesting = 0;
        return out;
    }();
    return caps;
}

std::vector<pluginxx::ui::Item> adaptItems(const std::vector<pluginxx::ui::Item>& items) {
    pluginxx::ui::AdaptReport report;
    auto                      out = pluginxx::ui::adaptBlocks(items, tuiUiCapabilities(), &report);
    for (const auto& note : report.notes) {
        XX_LOGD("[tui] ui adapt: {}", note);
    }
    return out;
}

pluginxx::ui::Item adaptItem(const pluginxx::ui::Item& item) {
    pluginxx::ui::AdaptReport report;
    auto                      out = pluginxx::ui::adaptItem(item, tuiUiCapabilities(), &report);
    for (const auto& note : report.notes) {
        XX_LOGD("[tui] ui adapt: {}", note);
    }
    return out.empty() ? pluginxx::ui::build::text("") : out.front();
}

std::string resolveText(const pluginxx::ui::TextValue& text, const UiRenderCtx& ctx) {
    return textOf(text, ctx);
}

ftxui::Color itemColor(std::string_view color, const TUITheme& theme) {
    return uiRoleColor(color, theme);
}

std::optional<pluginxx::ui::Item> itemFromInterruptBlock(const middleware::InterruptUiBlock& block
) {
    // 唯一实现在 lib (`agentxx::middleware::itemOf`): 中断描述 → 组件项的映射
    // 由 TUI 渲染、纯文本降级与"构建器拼中断"共用, 避免各接入点各写一份
    return middleware::itemOf(block);
}

// ---------------------------------------------------------------------------
// 对外入口
// ---------------------------------------------------------------------------

void renderItems(
    const std::vector<pluginxx::ui::Item>& items,
    const UiRenderCtx&                     ctx,
    UiRenderResult&                        out
) {
    // 按本客户端能力适配 (适配结果只含本客户端支持的组件; 已经适配过的内容再过
    // 一次是幂等的)
    auto adapted = adaptItems(items);
    // 每帧值: 把这一帧算出的值写回适配后的副本（写回是必须的，渲染层只看字段）
    uiValueRuntime().applyFrame(adapted, uiFrameNowMs());
    for (size_t i = 0; i < adapted.size(); ++i) {
        // 文本 + 按钮的隐式同行合并: 面板/Info 段落常用 `Text` + `Button` 表达
        // "前缀 + 按钮" (按钮渲染在文本之后), 此处保持该外观, 各接入点行为一致
        // (隐藏的块不参与合并: 否则可见性由 visible 控制时仍会把两个块画出来)
        if (adapted[i].kind == "Text" && adapted[i].visible && i + 1 < adapted.size()
            && adapted[i + 1].kind == "Button" && adapted[i + 1].visible) {
            if (mergeTextButton(adapted[i], adapted[i + 1], ctx, out)) {
                ++i;
                continue;
            }
        }
        renderItem(adapted[i], ctx, out);
    }
}

void renderItem(const pluginxx::ui::Item& item, const UiRenderCtx& ctx, UiRenderResult& out) {
    auto rows = renderItemRows(item, ctx, out);
    for (auto& row : rows) {
        UiRow outRow;
        outRow.lines = std::max<size_t>(1, row.lines);
        if (!row.regions.empty()) {
            // 顶层行附加反射框: 命中时先定位到行, 再按局部坐标判定具体区域
            // - 用 [OwnedReflect] 让元素自己持有 Box (元素可能被搬进滚动容器/
            //   消息块缓存并跨帧存活, 只存引用会悬空; 见该类说明)
            auto box       = std::make_shared<ftxui::Box>(kNoBox);
            outRow.box     = box;
            outRow.element = std::make_shared<OwnedReflect>(std::move(row.element), std::move(box));
            outRow.regions = std::move(row.regions);
        } else {
            outRow.element = std::move(row.element);
        }
        out.rows.push_back(std::move(outRow));
    }
}

void renderItemJson(const utilxx_base::Json& json, const UiRenderCtx& ctx, UiRenderResult& out) {
    pluginxx::ui::ParseReport report;
    renderItems(pluginxx::ui::parseBlocks(json, {}, &report), ctx, out);
    for (const auto& warning : report.warnings) {
        XX_LOGW("[tui] ui parse: {}", warning);
    }
}

size_t measureItem(const pluginxx::ui::Item& item, const UiRenderCtx& ctx) {
    // 与渲染同源: 渲染一次并统计行数 (不做第二套判定, 避免估算与渲染不一致)
    UiRenderResult out;
    renderItem(adaptItem(item), ctx, out);
    size_t lines = 0;
    for (const auto& row : out.rows) {
        lines += std::max<size_t>(1, row.lines);
    }
    return lines;
}

size_t measureItems(const std::vector<pluginxx::ui::Item>& items, const UiRenderCtx& ctx) {
    size_t lines = 0;
    for (const auto& item : items) {
        lines += measureItem(item, ctx);
    }
    return lines;
}

} // namespace client
} // namespace agentxx
