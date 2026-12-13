#include "agentxx-client/io/tui/ui_components.h"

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

namespace {

using pluginxx::ui::Edges;
using pluginxx::ui::Item;
using pluginxx::ui::SizeValue;
using pluginxx::ui::TextValue;
using utilxx_base::Json;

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

// ---------------------------------------------------------------------------
// 基础 helper
// ---------------------------------------------------------------------------

/// 缩进空格串
std::string spaces(int cols) {
    return (cols > 0) ? std::string(static_cast<size_t>(cols), ' ') : std::string{};
}

/// 内容可用宽度 (扣除当前缩进; <=0 表示不限宽)
///
/// 注意: 组件描述里没有"缩进"字段 (终端专有概念), 缩进由容器表达
/// (`Padding` / `Block.padding`), 渲染时逐层并入 [UiRenderCtx::indent]。
int contentWidth(const UiRenderCtx& ctx) {
    if (ctx.width <= 0) {
        return 0;
    }
    return std::max(1, ctx.width - ctx.indent);
}

/// 数值显示文本 (整数不带小数点)
std::string numText(double v) {
    if (!std::isfinite(v)) {
        return "0";
    }
    if (std::fabs(v - std::round(v)) < 1e-9) {
        return fmt::format("{:.0f}", v);
    }
    return fmt::format("{:.1f}", v);
}

/// JSON 值 → 文本
std::string jsonText(const Json& v) {
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_boolean()) {
        return v.get<bool>() ? "true" : "false";
    }
    return v.is_null() ? std::string{} : v.dump();
}

/// 紧凑 JSON 文本 → JSON (空/非法时返回 null; 描述里的 `valueJson` 按这个规则解析)
Json jsonOf(const std::string& text) {
    if (text.empty()) {
        return Json{};
    }
    try {
        return Json::parse(text);
    } catch (const std::exception&) {
        return Json{};
    }
}

/// 候选项原值下标 → 选中下标 (按规范化文本比较, 生产者不必与候选项值严格同型)
int optionIndex(const std::vector<pluginxx::ui::ControlOption>& options, const std::string& value) {
    if (options.empty()) {
        return 0;
    }
    const auto want = jsonText(jsonOf(value));
    for (size_t i = 0; i < options.size(); ++i) {
        if (jsonText(jsonOf(options[i].valueJson)) == want) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// 尺寸换算 (u → 列/行)
// ---------------------------------------------------------------------------

/// 长度 u → 列数 (`SizeValue::Auto` 返回 0, 由调用方决定)
int colsOf(const SizeValue& size, int avail, bool atLeastOne = false) {
    if (size.isValue()) {
        return tuiUiCapabilities().colsOf(size.value, atLeastOne);
    }
    if (size.isPercent()) {
        if (avail <= 0) {
            return 0;
        }
        const int cols = static_cast<int>(static_cast<double>(avail) * size.value / 100.0 + 0.5);
        return (atLeastOne && cols < 1 && size.value > 0.0) ? 1 : std::max(0, cols);
    }
    return 0;
}

/// 长度 u → 行数 (`SizeValue::Auto` 返回 0, 由调用方决定)
int rowsOf(const SizeValue& size, bool atLeastOne = false) {
    if (size.isValue()) {
        return tuiUiCapabilities().rowsOf(size.value, atLeastOne);
    }
    // 终端的高度基准无界, percent 退化为内容尺寸 (0 行)
    return 0;
}

/// 间距尺寸 (缺省取能力段的默认行距)
int gapCols(const SizeValue& size) {
    if (size.isAuto()) {
        const int u = static_cast<int>(tuiUiCapabilities().gap);
        return tuiUiCapabilities().colsOf(u);
    }
    return colsOf(size, 0);
}

/// 加载动画的当前帧
///
/// 字符与消息列表的加载动画（`components/spinner.h` 的 `kDefaultFrames`）一致；
/// 渲染层不能依赖那个组件（两边分层），所以这里自己留一份。按墙上时间取帧，
/// 同一帧里多次渲染得到同一个字，避免界面因重绘而乱跳。
///
/// - `frameMs`：每帧时长（描述里的 `Spinner.intervalMs`，`<= 0` 用缺省的 90 毫秒）
std::string_view tuiSpinnerFrame(int64_t frameMs = 90) {
    static constexpr std::string_view kFrames[] = {
        "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏",
    };
    const int64_t kFrameMs = (frameMs > 0) ? frameMs : 90;
    const auto        now      = std::chrono::steady_clock::now().time_since_epoch();
    const auto        index    = static_cast<std::size_t>(
        (std::chrono::duration_cast<std::chrono::milliseconds>(now).count() / kFrameMs)
        % static_cast<int64_t>(sizeof(kFrames) / sizeof(kFrames[0]))
    );
    return kFrames[index];
}

/// 加载动画的一格 (绘制阶段取帧)
///
/// 为什么不在建元素时取帧 (`text(tuiSpinnerFrame())`): 元素一旦被复用 (侧边栏
/// 的插件内容缓存会跨帧复用元素, 见 [content_cache.h]) 建元素时取的那一帧就会
/// 一直停在屏幕上, 动画看起来停住了。本节点每次绘制都按墙上时间重新取帧, 因此
/// 放进会被复用的元素里也能继续转。前景色由外层 `color` 装饰器铺到这一格上。
class SpinnerGlyphNode : public Node {
public:

    explicit SpinnerGlyphNode(int64_t frameMs) :
        frameMs_(frameMs) {}

    void ComputeRequirement() override {
        requirement_       = Requirement{};
        requirement_.min_x = 1;
        requirement_.min_y = 1;
    }

    void Render(Screen& screen) override {
        if (box_.IsEmpty()) {
            return;
        }
        screen.CellAt(box_.x_min, box_.y_min).character
            = std::string{tuiSpinnerFrame(frameMs_)};
    }

private:

    int64_t frameMs_ = 90;
};

/// 加载动画元素 (1 列宽; `frameMs` 为描述里的 `intervalMs`, `<= 0` 用缺省值)
Element spinnerGlyph(int64_t frameMs) {
    return std::make_shared<SpinnerGlyphNode>(frameMs);
}

/// 内边距/外边距 → 列 (左右) 与行 (上下); 终端不做像素级留白, 小于半格即消失
struct Insets {    int left   = 0;
    int right  = 0;
    int top    = 0;
    int bottom = 0;

    bool empty() const {
        return left == 0 && right == 0 && top == 0 && bottom == 0;
    }
};

Insets insetsOf(const Edges& edges) {
    Insets out;
    out.left   = tuiUiCapabilities().colsOf(edges.left);
    out.right  = tuiUiCapabilities().colsOf(edges.right);
    out.top    = tuiUiCapabilities().rowsOf(edges.top);
    out.bottom = tuiUiCapabilities().rowsOf(edges.bottom);
    return out;
}

/// 文案: 先按键查语言表 (缺键用 fallback), 最后替换 `args` 里的命名占位
std::string textOf(const TextValue& value, const UiRenderCtx& ctx) {
    const std::function<std::string(std::string_view)> lookup
        = ctx.translate != nullptr
              ? ctx.translate
              : std::function<std::string(std::string_view)>([](std::string_view key) {
                    if (key.empty()) {
                        return std::string{};
                    }
                    const std::string_view hit = tr(key);
                    // 语言表缺键时返回键本身 (见 tui_i18n): 视为缺键, 让 fallback 生效
                    if (hit.empty() || hit == key) {
                        return std::string{};
                    }
                    return std::string{hit};
                });
    return value.resolve(lookup);
}

// ---------------------------------------------------------------------------
// 行模型 (容器组合时的中间形态; 区域坐标相对该行元素的左上角)
// ---------------------------------------------------------------------------

struct Row {
    Element                  element;
    size_t                   lines = 1;
    std::vector<UiHitRegion> regions;
};

using Rows = std::vector<Row>;

/// 多行垂直堆叠为一个元素 (区域坐标自动按行偏移)
Row stackRows(const Rows& rows, int dx = 0, int dy = 0) {
    Row      out;
    Elements els;
    int      offsetY = dy;
    for (const auto& row : rows) {
        els.push_back(row.element);
        for (const auto& region : row.regions) {
            out.regions.push_back(region.offsetBy(dx, offsetY));
        }
        offsetY += static_cast<int>(std::max<size_t>(1, row.lines));
    }
    out.lines = static_cast<size_t>(std::max(0, offsetY - dy));
    if (els.size() == 1) {
        out.element = std::move(els[0]);
    } else if (!els.empty()) {
        out.element = vbox(std::move(els));
    }
    if (out.lines == 0 || !out.element) {
        out.lines   = 1;
        out.element = text(" ");
    }
    return out;
}

// ---------------------------------------------------------------------------
// 文本与富文本
// ---------------------------------------------------------------------------

/// 文本项折行结果 (与渲染结果一致: 空内容 = 空列表)
std::vector<std::string> textLines(const Item& item, const UiRenderCtx& ctx) {
    const std::string value = textOf(item.text, ctx);
    if (value.empty()) {
        return {};
    }
    std::vector<std::string> lines = item.wrap
                                         ? wrapTextToLines(value, std::max(1, contentWidth(ctx)))
                                         : std::vector<std::string>{value};
    if (item.maxLines > 0 && lines.size() > static_cast<size_t>(item.maxLines)) {
        lines.resize(static_cast<size_t>(item.maxLines));
    }
    return lines;
}

/// diff 块渲染行数 (与 renderPluginDiff 的 side-by-side/统一两种形态一致)
/// - 统一形态: 每条差异行占一行
/// - 并排形态: 上下文行一行; 连续的"删除 + 新增"按较多的一侧占行 (与渲染时的
///   左右配对方式一致) —— 多段替换时各段的估算都与实际渲染一致, 不会多留空行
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

/// mermaid 状态图解析 + 渲染 (解析失败返回空元素与 0 行)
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

/// 按钮语义色 → 按钮样式
PluginButtonRole buttonRoleOf(std::string_view color) {
    if (color == "accent" || color == "title" || color == "tool") {
        return PluginButtonRole::Accent;
    }
    if (color == "error" || color == "danger") {
        return PluginButtonRole::Danger;
    }
    return PluginButtonRole::Normal;
}

/// 按钮显示的文字
///
/// 描述层允许纯图标按钮: `label` 为空时用 `glyph` 当文字; 终端没有图标表, `icon`
/// 只能退回成它的名字; 三者都没有就是 `Button`。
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

/// 按钮显示宽度 ("[ 文字 ]")
int buttonWidth(std::string_view caption) {
    return pluginxx::ui::displayWidth(caption) + 4;
}

/// 渲染按钮元素
/// - `caption`: 已经算好的显示文字 (含纯图标按钮的回退, 见 [buttonCaption]);
///   命中宽度由 [buttonWidth] 按同一个字符串算
/// - `variant`: `normal` (默认按钮) / `full` (主要按钮，终端按强调色画) /
///   `simple` (纯文字，无边框)
/// - `highlight`: 选中态 (与 `full` 一样走强调色)
Element buttonElement(
    std::string_view caption,
    std::string_view roleColor,
    std::string_view variant,
    const TUITheme&  theme,
    bool             disabled,
    bool             highlight = false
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

/// 行为动作 id (TUI 只把动作原样转给动作通道: `call` 用名字, `route` 用目标)
std::string actionIdOf(const pluginxx::ui::Action& action) {
    if (action.empty()) {
        return {};
    }
    return action.name.empty() ? action.route : action.name;
}

// ---------------------------------------------------------------------------
// 列宽分配 (表格/横排共用; 纯计算)
// ---------------------------------------------------------------------------

/// 声明固定宽度的列按声明值, 其余列按权重分剩余宽度
/// - 总和超出可用宽度时先收缩固定列 (下限 4 列), 空间仍不足则全部等分
/// - `avail <= 0` 时按缺省宽度铺开 (不限宽场景)
/// - `weights[i] > 0` 表示该列按权重分剩余空间 (Expanded/Spacer 的 flex);
///   权重全为 0 时剩余空间给最后一列, `stretchAll = true` 时均分给各列
std::vector<int> layoutColumnWidths(
    const std::vector<int>& fixed,
    const std::vector<int>& weights,
    int                     avail,
    int                     gap,
    bool                    stretchAll = false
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

/// 单元格文本按列宽补齐/截断 (显示列宽算法; 宽字符安全)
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

/// 渲染表格为多行元素 (表头 + 分隔线 + 数据行; 单元格可点则登记区域)
///
/// 列宽三态 (见描述层文档 §4.6): 省略/auto = 按内容比例分剩余空间; 数值 = 固定;
/// `{percent:n}` = 占可用宽度的比例。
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

/// 键值对 (键列宽度: auto = 按最长键; 数值/percent 按声明; 值列按剩余宽度截断)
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

/// 层级列表 (连接线 + 缩进; 节点可点则登记整行区域)
///
/// 折叠态由**主程序**维护 (键 = 从根到该节点的路径, 如 `src/io/`): 提供
/// [UiRenderCtx::collapseExpanded] 时, 有子节点的行可点击展开/收起 (行首标记
/// `-`/`+`), 收起后子树不渲染且不占点击区域; 未提供时按全展开渲染 (行式前端与
/// 不关心折叠的调用方行为不变)。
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

/// 按目标宽度对数据做分桶平均 (数据点多于宽度时压缩)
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

/// 迷你趋势图 (高度 1 = 单行块字符; 高度 > 1 = 多行纵向分辨率)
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

/// 进度/计量条 (填充块 + 背景块 + 数值文本; 阈值配色)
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

// ---------------------------------------------------------------------------
// 交互控件与表单
// ---------------------------------------------------------------------------

/// 控件编辑文本 (表单状态已初始化时优先, 否则取描述缺省值)
std::string controlEditText(const Item& item, const UiFormState* form) {
    if (form != nullptr) {
        if (const auto* state = form->find(item.id);
            state != nullptr && state->initialized && state->edited) {
            return state->editText;
        }
    }
    const Json value = jsonOf(item.valueJson);
    if (value.is_string()) {
        return value.get<std::string>();
    }
    if (value.is_number()) {
        return numText(value.get<double>());
    }
    if (value.is_boolean()) {
        return value.get<bool>() ? "true" : "false";
    }
    return {};
}

/// 控件选中下标
int controlSelected(const Item& item, const UiFormState* form) {
    if (form != nullptr) {
        if (const auto* state = form->find(item.id); state != nullptr && state->initialized) {
            return state->selected;
        }
    }
    return optionIndex(item.options, item.valueJson);
}

/// 控件勾选状态
bool controlChecked(const Item& item, const UiFormState* form) {
    if (form != nullptr) {
        if (const auto* state = form->find(item.id); state != nullptr && state->initialized) {
            return state->checked;
        }
    }
    const Json value = jsonOf(item.valueJson);
    return value.is_boolean() && value.get<bool>();
}

/// 输入框显示宽度 (" " + 值 + 右侧补齐 + " "; 最小 4 列; 仅用于宽度不可知时的默认命中区域)
int inputFieldWidth(std::string_view value) {
    return std::max(4, pluginxx::ui::displayWidth(value) + 2);
}

/// 密码控件的显示文本: 每个码点换成一个圆点 (不回显内容, 与纯文本降级的打码意图一致)
std::string maskedText(std::string_view text) {
    size_t count = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        // 非 UTF-8 继续字节 (0b10xxxxxx) 不计入字符数
        if ((static_cast<unsigned char>(text[i]) & 0xC0U) != 0x80U) {
            ++count;
        }
    }
    std::string out;
    out.reserve(count * 3U); // "•" 在 UTF-8 里是 3 字节
    for (size_t i = 0; i < count; ++i) {
        out += "•";
    }
    return out;
}

/// 输入框行 (整行: 左右各 1 格内边距 + 输入框底色, 与主消息输入框同一形态)
///
/// - 占位文本取控件 help: 与主消息输入框一致 —— 值为空时显示, 一输入就隐藏
/// - 值为空时文字用弱化色 (占位), 有值时用输入文字色
/// - 获得键盘焦点时加粗加下划线 (与既有控件一致)
/// - 文字元素水平撑满 (`xflex`): 视觉上是一条整行输入框, 命中区域也按整行登记
Element inputFieldRow(
    const std::string& value,
    const std::string& placeholder,
    const Item&        item,
    const UiRenderCtx& ctx
) {
    const auto&        theme = *ctx.theme;
    const bool         empty = value.empty();
    const std::string& shown = empty ? placeholder : value;
    Element            el
        = text(" " + shown + " ") | color(empty ? theme.hintColor : theme.inputTextColor) | xflex;
    if (ctx.form != nullptr && ctx.form->focusedId == item.id) {
        el = el | bold | underlined;
    }
    return hbox({std::move(el)}) | bgcolor(theme.inputBgColor);
}

/// 数值控件的步进按钮 ("[ - ]" / "[ + ]")
Element inputStepButton(std::string_view label, const TUITheme& theme) {
    return text(label) | bgcolor(theme.buttonBgColor) | color(theme.buttonTextColor);
}

/// 追加控件区域
void addControlRegion(
    std::vector<UiHitRegion>& regions,
    const UiRenderCtx&        ctx,
    const Item&               item,
    int                       x,
    int                       y,
    int                       w,
    int                       sub
) {
    UiHitRegion region;
    region.kind    = UiHitRegionKind::Form;
    region.x       = x;
    region.y       = y;
    region.w       = w;
    region.h       = 1;
    region.id      = item.id;
    region.sub     = sub;
    region.plugin  = ctx.plugin;
    region.ownerId = ctx.ownerId;
    regions.push_back(std::move(region));
}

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
/// 触发条件: 两项分别是 Text 与 Button, 且各自都只产出一行。
std::optional<std::pair<Element, std::vector<UiHitRegion>>> renderTextWithButton(
    const Item&        textItem,
    const Item&        buttonItem,
    const UiRenderCtx& ctx,
    UiRenderResult&    out
) {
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
    // 子块适配: 库的 adapt 只下探 `children`, 列表的 header/footer/toolbar 在这里补一次
    // (重复适配是幂等的; 保证渲染层只处理本端声明支持的组件)
    auto adaptedBlocks = [](const std::vector<Item>& blocks) {
        return blocks.empty() ? std::vector<Item>{} : adaptItems(blocks);
    };

    // 头部块 (任意组件; 逐行渲染)
    append(renderChildren(adaptedBlocks(item.headerBlocks), childView, out));

    // 工具条: 自定义块逐行显示, 菜单排成一排按钮 (终端没有"更多"弹出层)
    if (isListView) {
        append(renderChildren(adaptedBlocks(item.toolbar), childView, out));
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
    append(renderChildren(adaptedBlocks(item.footerBlocks), childView, out));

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
        auto [el, builder] = renderMarkdown(
            item.markdown,
            itemColor(item.color, theme),
            theme.markdownTheme,
            contentWidth(ctx)
        );
        if (builder) {
            out.builders.push_back(std::move(builder));
        }
        pushPlain(
            std::move(el) | xflex_shrink,
            estimateMarkdownLines(item.markdown, contentWidth(ctx))
        );
        return rows;
    }

    // ---------------- Diff（客户端专属块：agentxx.Diff） ----------------
    if (item.kind == "agentxx.Diff") {
        pushPlain(
            renderPluginDiff(std::string(item.clientString("path")),
                             std::string(item.clientString("oldStr")),
                             std::string(item.clientString("newStr")),
                             theme,
                             ctx.width),
            diffBlockLines(item, ctx)
        );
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
            blockPad.top   = border ? 0 : 0;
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
                addControlRegion(regions, ctx, item, 0, 0, kStepW, 0);
                if (rowW > kStepW * 2) {
                    // 宽度可知: "+" 贴右边界, 值区域延伸到 "+" 之前
                    // (顺序在 "+" 之后登记: 命中查询取第一个匹配项)
                    addControlRegion(regions, ctx, item, rowW - kStepW, 0, kStepW, 1);
                    addControlRegion(regions, ctx, item, kStepW, 0, 0, 2);
                } else {
                    // 宽度未知 (不限宽渲染): 按内容宽度估算
                    const int valueW = inputFieldWidth(value.empty() ? help : value);
                    addControlRegion(regions, ctx, item, kStepW, 0, valueW, 2);
                    addControlRegion(regions, ctx, item, kStepW + valueW, 0, kStepW, 1);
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

/// 在组件树内按 id 找控件 (含容器内; 找不到返回 nullptr)
const Item* findControl(const std::vector<Item>& items, std::string_view id) {
    for (const auto& item : items) {
        if (item.kind == "Control" && item.id == id) {
            return &item;
        }
        if (!item.children.empty()) {
            if (const auto* hit = findControl(item.children, id); hit != nullptr) {
                return hit;
            }
        }
    }
    return nullptr;
}

/// 按描述取缺省编辑文本
std::string defaultEditText(const Item& item) {
    return controlEditText(item, nullptr);
}

/// 数值文本 → 数值 (解析失败返回缺省值)
double parseNumber(const std::string& text, bool integer, double fallback) {
    if (text.empty()) {
        return fallback;
    }
    char*  end = nullptr;
    double v   = std::strtod(text.c_str(), &end);
    if (end == nullptr || *end != '\0') {
        return fallback;
    }
    return integer ? std::round(v) : v;
}

/// 删除一个 UTF-8 码点 (末尾可能为多字节字符)
void popCodePoint(std::string& text) {
    if (text.empty()) {
        return;
    }
    size_t i = text.size();
    while (i > 0 && (static_cast<unsigned char>(text[i - 1]) & 0xC0) == 0x80) {
        --i;
    }
    if (i > 0) {
        --i;
    }
    text.erase(i);
}

/// 校验单个数值控件 (写 tip; 返回是否通过)
bool validateNumber(const Item& item, UiFormControlState& state) {
    const std::string text = state.edited ? state.editText : defaultEditText(item);
    if (text.empty()) {
        state.tip = tr("ui.invalidNumber");
        return false;
    }
    char*  end = nullptr;
    double v   = std::strtod(text.c_str(), &end);
    if (end == nullptr || *end != '\0') {
        state.tip = item.integer ? std::string{tr("ui.invalidInteger")}
                                 : std::string{tr("ui.invalidNumber")};
        return false;
    }
    if (item.integer && std::fabs(v - std::round(v)) > 1e-9) {
        state.tip = std::string{tr("ui.invalidInteger")};
        return false;
    }
    if (item.hasMin && v < item.minValue) {
        state.tip = trf("ui.outOfRange", numText(item.minValue));
        return false;
    }
    if (item.hasMax && v > item.maxValue) {
        state.tip = trf("ui.outOfRange", numText(item.maxValue));
        return false;
    }
    state.tip.clear();
    return true;
}

/// 数值控件的步进量 (缺省 1)
double stepOf(const Item& item) {
    return (item.hasStep && item.step > 0.0) ? item.step : 1.0;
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
        XX_LOGW("[tui] ui adapt: {}", note);
    }
    return out;
}

pluginxx::ui::Item adaptItem(const pluginxx::ui::Item& item) {
    pluginxx::ui::AdaptReport report;
    auto                      out = pluginxx::ui::adaptItem(item, tuiUiCapabilities(), &report);
    for (const auto& note : report.notes) {
        XX_LOGW("[tui] ui adapt: {}", note);
    }
    return out.empty() ? pluginxx::ui::build::text("") : out.front();
}

std::string resolveText(const pluginxx::ui::TextValue& text, const UiRenderCtx& ctx) {
    return textOf(text, ctx);
}

ftxui::Color itemColor(std::string_view color, const TUITheme& theme) {
    return uiRoleColor(color, theme);
}

// ---------------------------------------------------------------------------
// 表单状态
// ---------------------------------------------------------------------------

void initFormState(UiFormState& form, const std::vector<pluginxx::ui::Item>& items) {
    for (const auto& item : items) {
        if (item.kind == "Control" && !item.id.empty()) {
            auto& state = form.ensure(item.id);
            if (!state.initialized) {
                state.initialized = true;
                state.selected    = optionIndex(item.options, item.valueJson);
                const Json value  = jsonOf(item.valueJson);
                state.checked     = value.is_boolean() && value.get<bool>();
                state.editText    = controlEditText(item, nullptr);
                state.edited      = false;
            }
        }
        if (!item.children.empty()) {
            initFormState(form, item.children);
        }
    }
}

std::vector<std::string> collectControlIds(const std::vector<pluginxx::ui::Item>& items) {
    std::vector<std::string> out;
    for (const auto& item : items) {
        if (item.kind == "Control" && !item.id.empty()) {
            out.push_back(item.id);
        }
        if (!item.children.empty()) {
            auto sub = collectControlIds(item.children);
            out.insert(out.end(), sub.begin(), sub.end());
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// 表单交互
// ---------------------------------------------------------------------------

UiFormAction handleFormControlHit(
    const std::vector<pluginxx::ui::Item>& items,
    UiFormState&                           form,
    std::string_view                       controlId,
    int                                    sub,
    const UiRenderCtx&                     ctx
) {
    const pluginxx::ui::Item* item = findControl(items, controlId);
    if (item == nullptr || item->id.empty()) {
        return UiFormAction::None;
    }
    auto& state = form.ensure(item->id);
    if (!state.initialized) {
        UiFormState tmp;
        initFormState(tmp, items);
        if (const auto* init = tmp.find(item->id); init != nullptr) {
            state = *init;
        } else {
            state.initialized = true;
        }
    }
    form.focusedId = item->id;
    state.tip.clear();

    if (item->control == "checkbox" || item->control == "switch") {
        state.checked = !state.checked;
        ++form.version;
        return UiFormAction::Changed;
    }
    if (item->control == "buttons" || item->control == "select") {
        if (sub < 0 || sub >= static_cast<int>(item->options.size())) {
            return UiFormAction::None;
        }
        state.selected = sub;
        ++form.version;
        // "点击即提交"属中断表单的域内约定 (描述层只表达"值变化即派发")
        const bool commitOnPick = (ctx.commitOnPick != nullptr) && ctx.commitOnPick(item->id);
        return commitOnPick ? UiFormAction::Submit : UiFormAction::Changed;
    }
    if (item->control == "number") {
        if (sub == 2) {
            // 聚焦输入框 (首次聚焦时把缺省值填入编辑文本)
            if (!state.edited) {
                state.editText = defaultEditText(*item);
            }
            ++form.version;
            return UiFormAction::Changed;
        }
        const double step = stepOf(*item);
        const double base = parseNumber(
            state.edited ? state.editText : defaultEditText(*item),
            item->integer,
            0.0
        );
        double v = base + ((sub == 1) ? step : -step);
        if (item->hasMin) {
            v = std::max(v, item->minValue);
        }
        if (item->hasMax) {
            v = std::min(v, item->maxValue);
        }
        state.editText = numText(v);
        state.edited   = true;
        ++form.version;
        return UiFormAction::Changed;
    }
    if (item->control == "text" || item->control == "password") {
        if (!state.edited) {
            state.editText = defaultEditText(*item);
        }
        ++form.version;
        return UiFormAction::Changed;
    }
    return UiFormAction::None;
}

UiFormAction handleFormSubmitHit(std::string_view actionId) {
    if (actionId == kFormSubmitActionId) {
        return UiFormAction::Submit;
    }
    if (actionId == kFormCancelActionId) {
        return UiFormAction::Cancel;
    }
    return UiFormAction::None;
}

bool handleFormKeyInput(
    const std::vector<pluginxx::ui::Item>& items,
    UiFormState&                           form,
    const ftxui::Event&                    event
) {
    const auto ids = collectControlIds(items);
    if (ids.empty()) {
        return false;
    }
    // Escape: 释放焦点
    if (event == ftxui::Event::Escape) {
        if (form.focusedId.empty()) {
            return false;
        }
        form.focusedId.clear();
        ++form.version;
        return true;
    }
    // Tab / Shift+Tab: 在控件间移动焦点
    if (event == ftxui::Event::Tab || event == ftxui::Event::TabReverse) {
        const bool forward = (event == ftxui::Event::Tab);
        int        current = -1;
        for (size_t i = 0; i < ids.size(); ++i) {
            if (ids[i] == form.focusedId) {
                current = static_cast<int>(i);
                break;
            }
        }
        const int n    = static_cast<int>(ids.size());
        int       next = forward ? (current + 1) % n : ((current <= 0 ? n : current) - 1);
        form.focusedId = ids[static_cast<size_t>(std::max(0, next))];
        if (auto& state = form.ensure(form.focusedId); !state.initialized) {
            UiFormState tmp;
            initFormState(tmp, items);
            if (const auto* init = tmp.find(form.focusedId); init != nullptr) {
                state = *init;
            }
        }
        ++form.version;
        return true;
    }
    if (form.focusedId.empty()) {
        return false;
    }
    const pluginxx::ui::Item* item = findControl(items, form.focusedId);
    if (item == nullptr) {
        return false;
    }
    auto& state = form.ensure(item->id);
    if (!state.initialized) {
        state.initialized = true;
        state.editText    = defaultEditText(*item);
    }

    // 非输入类控件: 方向键/空格改变选中状态 (与中断表单同一套键盘语义)
    if (item->control == "buttons") {
        if (event == ftxui::Event::ArrowLeft || event == ftxui::Event::ArrowRight) {
            const int n = static_cast<int>(item->options.size());
            if (n > 0) {
                const int dir  = (event == ftxui::Event::ArrowRight) ? 1 : n - 1;
                state.selected = (state.selected + dir) % n;
            }
            state.tip.clear();
            ++form.version;
            return true;
        }
        return false;
    }
    if (item->control == "select") {
        if (event == ftxui::Event::ArrowUp || event == ftxui::Event::ArrowDown) {
            const int n     = static_cast<int>(item->options.size());
            const int delta = (event == ftxui::Event::ArrowUp) ? -1 : 1;
            state.selected  = std::clamp(state.selected + delta, 0, std::max(0, n - 1));
            state.tip.clear();
            ++form.version;
            return true;
        }
        return false;
    }
    if (item->control == "checkbox" || item->control == "switch") {
        if (event.is_character() && event.character() == " ") {
            state.checked = !state.checked;
            state.tip.clear();
            ++form.version;
            return true;
        }
        return false;
    }
    // 输入类控件 (text / number / password)
    if (item->control != "text" && item->control != "number" && item->control != "password") {
        return false;
    }
    if (item->control == "number"
        && (event == ftxui::Event::ArrowUp || event == ftxui::Event::ArrowDown)) {
        const double step = stepOf(*item);
        const double base = parseNumber(
            state.edited ? state.editText : defaultEditText(*item),
            item->integer,
            0.0
        );
        double v = base + ((event == ftxui::Event::ArrowUp) ? step : -step);
        if (item->hasMin) {
            v = std::max(v, item->minValue);
        }
        if (item->hasMax) {
            v = std::min(v, item->maxValue);
        }
        state.editText = numText(v);
        state.edited   = true;
        state.tip.clear();
        ++form.version;
        return true;
    }
    // 单行输入框无光标定位: 左右方向键处理掉, 避免落到其他组件 (如滚动)
    if (event == ftxui::Event::ArrowLeft || event == ftxui::Event::ArrowRight) {
        return true;
    }
    if (event.is_character()) {
        const std::string ch = event.character();
        if (item->control == "number") {
            // 数值框只接受数字与一个小数点/负号
            for (char c : ch) {
                const bool ok = std::isdigit(static_cast<unsigned char>(c)) != 0 || c == '.'
                                || c == '-' || c == '+';
                if (!ok) {
                    return true; // 处理但忽略
                }
            }
        }
        if (!state.edited) {
            // 首次输入: 替换缺省值 (与"点击输入框后直接输入"的语义一致)
            state.editText.clear();
            state.edited = true;
        }
        state.editText += ch;
        state.tip.clear();
        ++form.version;
        return true;
    }
    if (event == ftxui::Event::Backspace) {
        state.edited = true;
        popCodePoint(state.editText);
        state.tip.clear();
        ++form.version;
        return true;
    }
    if (event == ftxui::Event::Delete) {
        state.editText.clear();
        state.edited = true;
        state.tip.clear();
        ++form.version;
        return true;
    }
    return false;
}

bool validateForm(const std::vector<pluginxx::ui::Item>& items, UiFormState& form) {
    bool ok = true;
    for (const auto& item : items) {
        if (item.kind == "Control" && !item.id.empty()) {
            auto& state = form.ensure(item.id);
            if (!state.initialized) {
                state.initialized = true;
                state.editText    = defaultEditText(item);
                state.selected    = optionIndex(item.options, item.valueJson);
                const Json value  = jsonOf(item.valueJson);
                state.checked     = value.is_boolean() && value.get<bool>();
            }
            if (item.control == "number") {
                if (!validateNumber(item, state)) {
                    ok = false;
                }
            } else if ((item.control == "buttons" || item.control == "select")
                       && item.options.empty()) {
                // 无候选项: 该控件的值无法确定, 拒绝提交并提示 (与渲染诊断行一致)
                state.tip = std::string{tr("ui.noOptions")};
                ok        = false;
            }
        }
        if (!item.children.empty() && !validateForm(item.children, form)) {
            ok = false;
        }
    }
    ++form.version;
    return ok;
}

utilxx_base::Json formValues(const std::vector<pluginxx::ui::Item>& items, UiFormState& form) {
    utilxx_base::Json values = utilxx_base::Json::object();
    /// 递归收集控件值到同一层对象 (容器内的控件与顶层控件平级)
    std::function<void(const std::vector<pluginxx::ui::Item>&)> collect
        = [&](const std::vector<pluginxx::ui::Item>& list) {
              for (const auto& item : list) {
                  if (item.kind == "Control" && !item.id.empty()) {
                      auto& state = form.ensure(item.id);
                      if (!state.initialized) {
                          initFormState(form, {item});
                      }
                      if (item.control == "checkbox" || item.control == "switch") {
                          values[item.id] = state.checked;
                      } else if (item.control == "buttons" || item.control == "select") {
                          const int idx = std::clamp(
                              state.selected,
                              0,
                              std::max(0, static_cast<int>(item.options.size()) - 1)
                          );
                          if (!item.options.empty()) {
                              values[item.id]
                                  = jsonOf(item.options[static_cast<size_t>(idx)].valueJson);
                          }
                      } else if (item.control == "number") {
                          const std::string text
                              = state.edited ? state.editText : defaultEditText(item);
                          const double v = parseNumber(text, item.integer, 0.0);
                          // 整数控件写整数 (与声明一致), 浮点控件保留小数
                          if (item.integer) {
                              values[item.id] = utilxx_base::Json(static_cast<int64_t>(v));
                          } else {
                              values[item.id] = utilxx_base::Json(v);
                          }
                      } else if (item.control == "text" || item.control == "password") {
                          values[item.id] = state.edited ? state.editText : defaultEditText(item);
                      }
                      // 未知控件形态不参与结果 (渲染为不可交互的诊断行)
                  }
                  if (!item.children.empty()) {
                      collect(item.children);
                  }
              }
          };
    collect(items);
    utilxx_base::Json out = utilxx_base::Json::object();
    out["values"]         = std::move(values);
    return out;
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
