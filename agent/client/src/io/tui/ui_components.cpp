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

} // namespace

namespace ui_detail {

bool isFormSubmitAction(std::string_view id) {
    return id == kFormSubmitActionId || id == kFormCancelActionId;
}

bool isActionable(std::string_view actionId, bool disabled, const UiRenderCtx& ctx) {
    if (actionId.empty() || disabled) {
        return false;
    }
    if (isFormSubmitAction(actionId)) {
        return ctx.form != nullptr;
    }
    return ctx.registry == nullptr || hasPluginBinding(ctx.plugin, ctx.registry);
}

RowSink::RowSink(const UiRenderCtx& renderCtx, UiRenderResult& result) :
    ctx(renderCtx),
    theme(*renderCtx.theme),
    out(result),
    pad(spaces(renderCtx.indent)),
    padCols(static_cast<int>(pad.size())) {}

Element RowSink::padRow(Element el) const {
    return pad.empty() ? std::move(el) : hbox({text(pad), std::move(el)});
}

void RowSink::push(Element el, size_t lines, std::vector<UiHitRegion> regions) {
    Row row;
    row.element = padRow(std::move(el));
    row.lines   = std::max<size_t>(1, lines);
    for (auto& region : regions) {
        region.x += padCols;
        row.regions.push_back(std::move(region));
    }
    rows.push_back(std::move(row));
}

std::vector<UiHitRegion> RowSink::actionRegion(
    const pluginxx::ui::Action& action,
    int                         lines
) const {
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
    std::string_view   text0
) {
    const std::string fallback = text0.empty() ? item.fallback : std::string{text0};
    if (fallback.empty()) {
        return {};
    }
    auto  textItem = pluginxx::ui::build::caption(fallback);
    auto* text     = pluginxx::ui::as<pluginxx::ui::TextItem>(*textItem);
    text->dim      = true;
    text->wrap     = true;
    return renderItemRows(*textItem, ctx, out);
}

/// 相邻的 Text 与 Button 渲染成同一行 (返回空表示不能合并, 调用方按普通顺序渲染)
///
/// 触发条件: 两项分别是 Text 与 Button, 各自都只产出一行, 且 Text 左对齐。
/// 居中/靠右对齐的 Text 会先补空白到可用宽度, 按钮位置无法再用文本宽度推算。
std::optional<std::pair<Element, std::vector<UiHitRegion>>> renderTextWithButton(
    const ItemPtr&     textItem,
    const ItemPtr&     buttonItem,
    const UiRenderCtx& ctx,
    UiRenderResult&    out
) {
    const auto* text = pluginxx::ui::as<pluginxx::ui::TextItem>(*textItem);
    if (text == nullptr) {
        return std::nullopt;
    }
    if (!text->align.empty() && text->align != "start") {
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
    const int prefixCols = ctx.indent + pluginxx::ui::displayWidth(textOf(text->text, ctx));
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

/// 相邻的 Text 与 Button 合成一行 (成功时把 index 推进一位, 合并结果写进 row)
///
/// 面板分组里的“标题 + 按钮”靠这条规则落在同一行; 纵向排列的子项列表与面板顶层
/// ([renderItems]) 用同一份判断。
bool mergeAdjacentTextButton(
    const std::vector<ItemPtr>& items,
    size_t&                     index,
    const UiRenderCtx&          ctx,
    UiRenderResult&             out,
    Row&                        row
) {
    if (index + 1 >= items.size()) {
        return false;
    }
    const ItemPtr& textItem   = items[index];
    const ItemPtr& buttonItem = items[index + 1];
    if (textItem == nullptr || buttonItem == nullptr
        || textItem->kind != pluginxx::ui::BlockKind::Text || !textItem->visible
        || buttonItem->kind != pluginxx::ui::BlockKind::Button || !buttonItem->visible) {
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
Rows renderChildren(const std::vector<ItemPtr>& items, const UiRenderCtx& ctx, UiRenderResult& out) {
    Rows rows;
    for (size_t i = 0; i < items.size(); ++i) {
        Row merged;
        if (mergeAdjacentTextButton(items, i, ctx, out, merged)) {
            rows.push_back(std::move(merged));
            continue;
        }
        auto sub = renderItemRows(*items[i], ctx, out);
        rows.insert(
            rows.end(),
            std::make_move_iterator(sub.begin()),
            std::make_move_iterator(sub.end())
        );
    }
    return rows;
}

/// 文本 + 按钮合并为一行 (返回 false 表示无法合并, 调用方按普通顺序渲染)
bool mergeTextButton(
    const ItemPtr&     textItem,
    const ItemPtr&     buttonItem,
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

FramedBlock frameBlock(
    Row              inner,
    const Insets&    pad,
    bool             border,
    const TUITheme&  theme,
    std::string_view title,
    int              leftInset
) {
    Element el = std::move(inner.element);
    if (leftInset > 0) {
        el = hbox({text(spaces(leftInset)), std::move(el)});
    }
    if (pad.left > 0 || pad.right > 0) {
        el = hbox({
            text(spaces(pad.left)),
            std::move(el),
            text(spaces(std::max(0, pad.right))),
        });
    }
    for (int i = 0; i < pad.top; ++i) {
        el = vbox({text(" "), std::move(el)});
    }
    for (int i = 0; i < pad.bottom; ++i) {
        el = vbox({std::move(el), text(" ")});
    }
    if (border) {
        if (title.empty()) {
            el = std::move(el) | borderStyled(BorderStyle::LIGHT) | color(theme.hintColor);
        } else {
            el = window(
                     text(std::string{title}) | color(theme.accentColor) | bold,
                     std::move(el),
                     BorderStyle::LIGHT
                 )
                 | color(theme.hintColor);
        }
    }
    FramedBlock framed;
    framed.element = std::move(el);
    framed.lines
        = inner.lines + static_cast<size_t>(pad.top + pad.bottom) + (border ? 2U : 0U);
    const int dx = (border ? 1 : 0) + pad.left + leftInset;
    const int dy = (border ? 1 : 0) + pad.top;
    for (const auto& region : inner.regions) {
        framed.regions.push_back(region.offsetBy(dx, dy));
    }
    return framed;
}

namespace {

/// 一种组件的渲染函数
struct BlockEntry {
    std::string_view kind;
    BlockRenderer    render;
};

/// 按 kind 查渲染函数 (表项只有二十几个, 线性扫描足够)
constexpr BlockEntry kBlockRenderers[] = {
    {"Text", renderTextBlock},
    {"Markdown", renderMarkdownBlock},
    {"agentxx.Diff", renderDiffBlock},
    {"Divider", renderDividerBlock},
    {"Gap", renderGapBlock},
    {"Badge", renderBadgeBlock},
    {"agentxx.Diagram", renderDiagramBlock},
    {"Icon", renderIconBlock},
    {"Button", renderButtonBlock},
    {"Progress", renderProgressBlock},
    {"Sparkline", renderSparklineBlock},
    {"KV", renderKeyValueBlock},
    {"Table", renderTableBlock},
    {"Tree", renderTreeBlock},
    {"ListViewBase", renderListViewBlock},
    {"ListView", renderListViewBlock},
    {"Row", renderRowBlock},
    {"Column", renderColumnBlock},
    {"Expanded", renderExpandedBlock},
    {"Spacer", renderSpacerBlock},
    {"SizedBox", renderSizedBoxBlock},
    {"Padding", renderPaddingBlock},
    {"Align", renderAlignBlock},
    {"Block", renderContentBlock},
    {"Spinner", renderSpinnerBlock},
    {"Collapse", renderCollapseBlock},
    {"Control", renderControlBlock},
};

BlockRenderer blockRendererOf(std::string_view kind) {
    for (const auto& entry : kBlockRenderers) {
        if (entry.kind == kind) {
            return entry.render;
        }
    }
    return nullptr;
}

} // namespace

Rows renderItemRows(const Item& item, const UiRenderCtx& ctx, UiRenderResult& out) {
    if (ctx.theme == nullptr) {
        return {};
    }
    // 未知 kind: 降级为 fallback 文本 (无 fallback 则跳过)
    if (!item.isKnown()) {
        return fallbackRows(item, ctx, out);
    }
    // 公共字段 visible 为假: 不画这一块 (也不占位)
    if (!item.visible) {
        return {};
    }
    const BlockRenderer render = blockRendererOf(item.kindName());
    if (render == nullptr) {
        return fallbackRows(item, ctx, out);
    }
    RowSink sink(ctx, out);
    render(item, sink);
    return sink.rows;
}

} // namespace ui_detail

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
        // 值写法: 构建期求值 `var` / `$bind` / 插值, 每帧节点由渲染前的
        // `UiValueRuntime` 求值写回字段, 见 ui_value_runtime.h
        out.bind                  = true;
        out.values.var            = true;
        out.values.bind           = true;
        out.values.interpolation  = true;
        out.values.expressions    = false;
        // 插槽: 插件可自建插槽 insert / replace，不支持给插槽传参数与回退块
        out.slots.args       = false;
        out.slots.fallback   = false;
        out.slots.declare    = true;
        out.slots.maxNesting = 0;
        return out;
    }();
    return caps;
}

std::vector<pluginxx::ui::ItemPtr> adaptItems(const std::vector<pluginxx::ui::ItemPtr>& items) {
    pluginxx::ui::AdaptReport report;
    auto                      out = pluginxx::ui::adaptBlocks(items, tuiUiCapabilities(), &report);
    for (const auto& note : report.notes) {
        XX_LOGD("[tui] ui adapt: {}", note);
    }
    return out;
}

pluginxx::ui::ItemPtr adaptItem(const pluginxx::ui::ItemPtr& item) {
    if (item == nullptr) {
        return pluginxx::ui::build::text("");
    }
    pluginxx::ui::AdaptReport report;
    auto                      out = pluginxx::ui::adaptItem(*item, tuiUiCapabilities(), &report);
    for (const auto& note : report.notes) {
        XX_LOGD("[tui] ui adapt: {}", note);
    }
    return out.empty() ? pluginxx::ui::build::text("") : std::move(out.front());
}

std::string resolveText(const pluginxx::ui::TextValue& text, const UiRenderCtx& ctx) {
    return textOf(text, ctx);
}

ftxui::Color itemColor(std::string_view color, const TUITheme& theme) {
    return uiRoleColor(color, theme);
}

pluginxx::ui::ItemPtr itemFromInterruptBlock(const middleware::InterruptUiBlock& block
) {
    // 唯一实现在 lib (`agentxx::middleware::itemOf`): 中断描述 → 组件项的映射
    // 由 TUI 渲染、纯文本降级与"构建器拼中断"共用, 避免各接入点各写一份
    return middleware::itemOf(block);
}

// ---------------------------------------------------------------------------
// 对外入口
// ---------------------------------------------------------------------------

void renderItems(
    const std::vector<pluginxx::ui::ItemPtr>& items,
    const UiRenderCtx&                        ctx,
    UiRenderResult&                           out
) {
    // 按本客户端能力适配 (适配结果只含本客户端支持的组件; 已经适配过的内容再过
    // 一次是幂等的)
    auto adapted = adaptItems(items);
    // 每帧值: 把这一帧算出的值写回适配后的副本。写回是必须的，渲染层只看字段
    uiValueRuntime().applyFrame(adapted, uiFrameNowMs());
    for (size_t i = 0; i < adapted.size(); ++i) {
        if (adapted[i] == nullptr) {
            continue;
        }
        // 文本 + 按钮的隐式同行合并: 面板/Info 段落常用 `Text` + `Button` 表达
        // "前缀 + 按钮" (按钮渲染在文本之后), 此处保持该外观, 各接入点行为一致
        // (隐藏的块不参与合并: 否则可见性由 visible 控制时仍会把两个块画出来)
        if (adapted[i]->kind == pluginxx::ui::BlockKind::Text && adapted[i]->visible
            && i + 1 < adapted.size() && adapted[i + 1] != nullptr
            && adapted[i + 1]->kind == pluginxx::ui::BlockKind::Button && adapted[i + 1]->visible) {
            if (mergeTextButton(adapted[i], adapted[i + 1], ctx, out)) {
                ++i;
                continue;
            }
        }
        renderItem(adapted[i], ctx, out);
    }
}

void renderItem(const pluginxx::ui::ItemPtr& item, const UiRenderCtx& ctx, UiRenderResult& out) {
    if (item == nullptr) {
        return;
    }
    auto rows = renderItemRows(*item, ctx, out);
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

size_t measureItem(const pluginxx::ui::ItemPtr& item, const UiRenderCtx& ctx) {
    // 与渲染同源: 渲染一次并统计行数 (不做第二套判定, 避免估算与渲染不一致)
    UiRenderResult out;
    renderItem(adaptItem(item), ctx, out);
    size_t lines = 0;
    for (const auto& row : out.rows) {
        lines += std::max<size_t>(1, row.lines);
    }
    return lines;
}

size_t measureItems(const std::vector<pluginxx::ui::ItemPtr>& items, const UiRenderCtx& ctx) {
    size_t lines = 0;
    for (const auto& item : items) {
        lines += measureItem(item, ctx);
    }
    return lines;
}

} // namespace client
} // namespace agentxx
