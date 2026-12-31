#pragma once

/// ui_components 的内部件 (只给 ui_components*.cpp 使用): 行模型, 尺寸换算,
/// 文案解析, 各块渲染器与表单控件助手; 对外入口见 ui_components.h
#include "agentxx-client/io/tui/framework/ui_hit.h"
#include "agentxx-client/io/tui/ui_components.h"
#include "ftxui/dom/elements.hpp"
#include "pluginxx/ui.h"
#include "utilxx_base/json.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx {
namespace client {
namespace ui_detail {

using ftxui::Element;
using pluginxx::ui::AlignItem;
using pluginxx::ui::BadgeItem;
using pluginxx::ui::BlockItem;
using pluginxx::ui::ButtonItem;
using pluginxx::ui::ClientItem;
using pluginxx::ui::CollapseItem;
using pluginxx::ui::ColumnItem;
using pluginxx::ui::ControlItem;
using pluginxx::ui::DividerItem;
using pluginxx::ui::Edges;
using pluginxx::ui::ExpandedItem;
using pluginxx::ui::GapItem;
using pluginxx::ui::IconItem;
using pluginxx::ui::Item;
using pluginxx::ui::ItemPtr;
using pluginxx::ui::KVItem;
using pluginxx::ui::ListViewBaseItem;
using pluginxx::ui::ListViewItem;
using pluginxx::ui::MarkdownItem;
using pluginxx::ui::PaddingItem;
using pluginxx::ui::ProgressItem;
using pluginxx::ui::RowItem;
using pluginxx::ui::SizeValue;
using pluginxx::ui::SizedBoxItem;
using pluginxx::ui::SpacerItem;
using pluginxx::ui::SparklineItem;
using pluginxx::ui::SpinnerItem;
using pluginxx::ui::TableItem;
using pluginxx::ui::TextItem;
using pluginxx::ui::TextValue;
using pluginxx::ui::TreeItem;
using utilxx_base::Json;

// ---------------------------------------------------------------------------
// 基础 helper
// ---------------------------------------------------------------------------
/// 缩进空格串
std::string spaces(int cols);

/// 内容可用宽度 (扣除当前缩进; <=0 表示不限宽)
///
/// 注意: 组件描述里没有"缩进"字段 (终端专有概念), 缩进由容器表达
/// (`Padding` / `Block.padding`), 渲染时逐层并入 [UiRenderCtx::indent]。
int contentWidth(const UiRenderCtx& ctx);

/// 数值显示文本 (整数不带小数点)
std::string numText(double v);

/// JSON 值 → 文本
std::string jsonText(const Json& v);

/// 紧凑 JSON 文本 → JSON (空/非法时返回 null; 描述里的 `value` 按这个规则解析)
Json jsonOf(const std::string& text);

/// 候选项原值下标 → 选中下标 (按规范化文本比较, 生产者不必与候选项值严格同型)
int optionIndex(const std::vector<pluginxx::ui::ControlOption>& options, const std::string& value);

// ---------------------------------------------------------------------------
// 尺寸换算 (u → 列/行)
// ---------------------------------------------------------------------------
/// 长度 u → 列数 (`SizeValue::Auto` 返回 0, 由调用方决定)
int colsOf(const SizeValue& size, int avail, bool atLeastOne = false);

/// 长度 u → 行数 (`SizeValue::Auto` 返回 0, 由调用方决定)
int rowsOf(const SizeValue& size, bool atLeastOne = false);

/// 间距尺寸 (缺省取能力段的默认行距)
int gapCols(const SizeValue& size);

/// 加载动画的当前帧
///
/// 帧序列直接取消息列表加载动画的共用帧表，即 `components/spinner.h` 的
/// `kDefaultFrames`，两边不再各存一份。按墙上时间取帧，同一帧里多次渲染得到
/// 同一个字，避免界面因重绘而乱跳。
///
/// - `frameMs`：每帧时长，取描述里的 `Spinner.intervalMs`，`<= 0` 时用缺省的 90 毫秒
std::string_view tuiSpinnerFrame(int64_t frameMs = 90);

/// 加载动画元素 (1 列宽; `frameMs` 为描述里的 `intervalMs`, `<= 0` 用缺省值)
Element spinnerGlyph(int64_t frameMs);

/// 内边距/外边距 → 列 (左右) 与行 (上下); 终端不做像素级留白, 小于半格即消失
struct Insets {
    int left   = 0;
    int right  = 0;
    int top    = 0;
    int bottom = 0;

    bool empty() const {
        return left == 0 && right == 0 && top == 0 && bottom == 0;
    }
};

Insets insetsOf(const Edges& edges);

/// 文案: 先按键查语言表 (缺键用 fallback), 最后替换 `args` 里的命名占位
std::string textOf(const TextValue& value, const UiRenderCtx& ctx);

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
Row stackRows(const Rows& rows, int dx = 0, int dy = 0);

// ---------------------------------------------------------------------------
// 文本与富文本
// ---------------------------------------------------------------------------
/// 文本项折行结果 (与渲染结果一致: 空内容 = 空列表)
std::vector<std::string> textLines(const pluginxx::ui::TextItem& item, const UiRenderCtx& ctx);

/// mermaid 状态图解析 + 渲染 (解析失败返回空元素与 0 行)
std::pair<Element, size_t> buildDiagram(const pluginxx::ui::ClientItem& item, const UiRenderCtx& ctx);

// ---------------------------------------------------------------------------
// 按钮
// ---------------------------------------------------------------------------
/// 按钮语义色 → 按钮样式
PluginButtonRole buttonRoleOf(std::string_view color);

/// 按钮显示的文字
///
/// 描述层允许纯图标按钮: `label` 为空时用 `glyph` 当文字; 终端没有图标表, `icon`
/// 只能退回成它的名字; 三者都没有就是 `Button`。
std::string buttonCaption(
    std::string_view label,
    std::string_view glyph,
    std::string_view icon
);

/// 按钮显示宽度 ("[ 文字 ]")
int buttonWidth(std::string_view caption);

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
);

/// 行为动作 id (TUI 只把动作原样转给动作通道: `call` 用名字, `route` 用目标)
std::string actionIdOf(const pluginxx::ui::Action& action);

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
);

/// 单元格文本按列宽补齐/截断 (显示列宽算法; 宽字符安全)
std::string cellPadded(std::string_view content, int width, std::string_view align);

// ---------------------------------------------------------------------------
// 表格 / 键值对 / 层级列表
// ---------------------------------------------------------------------------
/// 渲染表格为多行元素 (表头 + 分隔线 + 数据行; 单元格可点则登记区域)
///
/// 列宽三态 (见描述层文档 §4.6): 省略/auto = 按内容比例分剩余空间; 数值 = 固定;
/// `{percent:n}` = 占可用宽度的比例。
Row renderTable(const pluginxx::ui::TableItem& item, const UiRenderCtx& ctx);

/// 键值对 (键列宽度: auto = 按最长键; 数值/percent 按声明; 值列按剩余宽度截断)
Row renderKeyValue(const pluginxx::ui::KVItem& item, const UiRenderCtx& ctx);

/// 层级列表 (连接线 + 缩进; 节点可点则登记整行区域)
///
/// 折叠态由**主程序**维护 (键 = 从根到该节点的兄弟下标路径, 如 `0/1/`; 不用显示
/// 文本, 切换语言或同级同名节点不会影响展开状态): 提供
/// [UiRenderCtx::collapseExpanded] 时, 有子节点的行可点击展开/收起 (行首标记
/// `-`/`+`), 收起后子树不渲染且不占点击区域; 未提供时按全展开渲染 (行式前端与
/// 不关心折叠的调用方行为不变)。
Row renderTree(const pluginxx::ui::TreeItem& item, const UiRenderCtx& ctx);

// ---------------------------------------------------------------------------
// 图表
// ---------------------------------------------------------------------------
/// 按目标宽度对数据做分桶平均 (数据点多于宽度时压缩)
std::vector<double> bucketize(const std::vector<double>& data, int buckets);

/// 迷你趋势图 (高度 1 = 单行块字符; 高度 > 1 = 多行纵向分辨率)
Row renderSparkline(const pluginxx::ui::SparklineItem& item, const UiRenderCtx& ctx);

/// 进度/计量条 (填充块 + 背景块 + 数值文本; 阈值配色)
Row renderProgress(const pluginxx::ui::ProgressItem& item, const UiRenderCtx& ctx);

// ---------------------------------------------------------------------------
// 交互控件与表单
// ---------------------------------------------------------------------------
/// 数值控件命中区域的 sub: 减 / 加 / 输入区
inline constexpr int kControlSubDec  = 0;
inline constexpr int kControlSubInc  = 1;
inline constexpr int kControlSubEdit = 2;

/// 控件编辑文本 (表单状态已初始化时优先, 否则取描述缺省值)
std::string controlEditText(const pluginxx::ui::ControlItem& item, const UiFormState* form);

/// 控件选中下标
int controlSelected(const pluginxx::ui::ControlItem& item, const UiFormState* form);

/// 控件勾选状态
bool controlChecked(const pluginxx::ui::ControlItem& item, const UiFormState* form);

/// 输入框显示宽度 (" " + 值 + 右侧补齐 + " "; 最小 4 列; 仅用于宽度不可知时的默认命中区域)
int inputFieldWidth(std::string_view value);

/// 密码控件的显示文本: 每个码点换成一个圆点 (不回显内容, 与纯文本降级的打码意图一致)
std::string maskedText(std::string_view text);

/// 输入框行 (整行: 左右各 1 格内边距 + 输入框底色, 与主消息输入框同一形态)
///
/// - 占位文本取控件 help: 与主消息输入框一致 —— 值为空时显示, 一输入就隐藏
/// - 值为空时文字用弱化色 (占位), 有值时用输入文字色
/// - 获得键盘焦点时加粗加下划线 (与既有控件一致)
/// - 文字元素水平撑满 (`xflex`): 视觉上是一条整行输入框, 命中区域也按整行登记
Element inputFieldRow(
    const std::string&                 value,
    const std::string&                 placeholder,
    const pluginxx::ui::ControlItem&   item,
    const UiRenderCtx&                 ctx
);

/// 数值控件的步进按钮 ("[ - ]" / "[ + ]")
Element inputStepButton(std::string_view label, const TUITheme& theme);

/// 追加控件区域
void addControlRegion(
    std::vector<UiHitRegion>&        regions,
    const UiRenderCtx&               ctx,
    const pluginxx::ui::ControlItem& item,
    int                              x,
    int                              y,
    int                              w,
    int                              sub
);

/// 在组件树内按 id 找控件 (含容器内; 找不到返回 nullptr)
const pluginxx::ui::ControlItem* findControl(const std::vector<ItemPtr>& items, std::string_view id);

/// 按描述取缺省编辑文本
std::string defaultEditText(const pluginxx::ui::ControlItem& item);

/// 数值文本 → 数值 (解析失败返回缺省值)
double parseNumber(const std::string& text, bool integer, double fallback);

/// 删除一个 UTF-8 码点 (末尾可能为多字节字符)
void popCodePoint(std::string& text);

/// 校验单个数值控件 (写 tip; 返回是否通过)
bool validateNumber(const pluginxx::ui::ControlItem& item, UiFormControlState& state);

/// 数值控件的步进量 (缺省 1)
double stepOf(const pluginxx::ui::ControlItem& item);

// ---------------------------------------------------------------------------
// 组件项渲染 (ui_components*.cpp 共用)
// ---------------------------------------------------------------------------

/// 单块渲染的公共输出: 缩进、行模型与命中区域坐标平移
struct RowSink {
    const UiRenderCtx& ctx;
    const TUITheme&    theme;
    UiRenderResult&    out;
    Rows               rows;
    /// 每行前面补的缩进空格 (按 ctx.indent)
    std::string pad;
    int         padCols = 0;

    RowSink(const UiRenderCtx& renderCtx, UiRenderResult& result);

    /// 给元素补上当前缩进
    Element padRow(Element el) const;

    /// 追加一行: 元素补缩进, 命中区域 x 坐标按缩进列数平移
    void push(Element el, size_t lines, std::vector<UiHitRegion> regions = {});

    /// 整行可点区域 (文本/容器类组件的 action; 空动作时返回空列表)
    std::vector<UiHitRegion> actionRegion(const pluginxx::ui::Action& action, int lines) const;
};

/// 动作 id 是否为域内的提交/取消 (中断提交行的按钮由描述层表达为普通按钮,
/// 点击语义仍是"提交/取消整份表单", 命中类型要按提交行登记)
bool isFormSubmitAction(std::string_view id);

/// 动作是否可点 (按钮、可点文本、列表项与菜单项共用同一判据)
/// - 域内的提交/取消由主程序处理, 只要求提供了表单状态 (插件不必绑定动作处理器)
/// - 其余动作要求快照里存在该插件的绑定; 未提供注册表快照时按可点处理
///   (离屏渲染 / 测试场景没有快照)
bool isActionable(std::string_view actionId, bool disabled, const UiRenderCtx& ctx);

/// 子项渲染上下文 (指定可用宽度与缩进层数)
UiRenderCtx childCtx(const UiRenderCtx& ctx, int width, int indent);

/// 渲染一项为行模型 (按 kind 分发; 未知组件降级为 fallback 文本)
Rows renderItemRows(const Item& item, const UiRenderCtx& ctx, UiRenderResult& out);

/// 渲染子项列表 (相邻 Text 与 Button 并成一行)
Rows renderChildren(const std::vector<ItemPtr>& items, const UiRenderCtx& ctx, UiRenderResult& out);

/// 相邻的 Text 与 Button 合成一行 (成功时把 index 推进一位, 合并结果写进 row)
bool mergeAdjacentTextButton(
    const std::vector<ItemPtr>& items,
    size_t&                     index,
    const UiRenderCtx&          ctx,
    UiRenderResult&             out,
    Row&                        row
);

/// 相邻的 Text 与 Button 渲染成同一行 (返回空表示不能合并)
std::optional<std::pair<Element, std::vector<UiHitRegion>>> renderTextWithButton(
    const ItemPtr&     textItem,
    const ItemPtr&     buttonItem,
    const UiRenderCtx& ctx,
    UiRenderResult&    out
);

/// 相邻的 Text 与 Button 合并为一行并追加到 out (返回是否合并)
bool mergeTextButton(
    const ItemPtr&     textItem,
    const ItemPtr&     buttonItem,
    const UiRenderCtx& ctx,
    UiRenderResult&    out
);

/// 文本类降级行 (fallback / 描述层未支持的组件降级)
Rows fallbackRows(
    const Item&        item,
    const UiRenderCtx& ctx,
    UiRenderResult&    out,
    std::string_view   text0 = {}
);

/// 给内容套上内边距与可选卡片边框 (Block 与列表块共用)
/// - `leftInset`: 边框外的左侧额外缩进列数 (Block inset 形态)
/// - `title`: 非空且带边框时画带标题的窗口
/// 命中区域按返回结果里的坐标平移
struct FramedBlock {
    Element                  element;
    size_t                   lines = 1;
    std::vector<UiHitRegion> regions;
};

FramedBlock frameBlock(
    Row              inner,
    const Insets&    pad,
    bool             border,
    const TUITheme&  theme,
    std::string_view title     = {},
    int              leftInset = 0
);

/// 单块渲染函数 (按 kind 查表分发)
using BlockRenderer = void (*)(const Item& item, RowSink& sink);

/// 各块渲染函数 (按 kind 引用; 定义在 item_blocks / item_containers / list_block / form)
void renderTextBlock(const Item& item, RowSink& sink);
void renderMarkdownBlock(const Item& item, RowSink& sink);
void renderDiffBlock(const Item& item, RowSink& sink);
void renderDividerBlock(const Item& item, RowSink& sink);
void renderGapBlock(const Item& item, RowSink& sink);
void renderBadgeBlock(const Item& item, RowSink& sink);
void renderDiagramBlock(const Item& item, RowSink& sink);
void renderIconBlock(const Item& item, RowSink& sink);
void renderButtonBlock(const Item& item, RowSink& sink);
void renderProgressBlock(const Item& item, RowSink& sink);
void renderSparklineBlock(const Item& item, RowSink& sink);
void renderKeyValueBlock(const Item& item, RowSink& sink);
void renderTableBlock(const Item& item, RowSink& sink);
void renderTreeBlock(const Item& item, RowSink& sink);
void renderListViewBlock(const Item& item, RowSink& sink);
void renderRowBlock(const Item& item, RowSink& sink);
void renderColumnBlock(const Item& item, RowSink& sink);
void renderExpandedBlock(const Item& item, RowSink& sink);
void renderSpacerBlock(const Item& item, RowSink& sink);
void renderSizedBoxBlock(const Item& item, RowSink& sink);
void renderPaddingBlock(const Item& item, RowSink& sink);
void renderAlignBlock(const Item& item, RowSink& sink);
void renderContentBlock(const Item& item, RowSink& sink);
void renderSpinnerBlock(const Item& item, RowSink& sink);
void renderCollapseBlock(const Item& item, RowSink& sink);
void renderControlBlock(const Item& item, RowSink& sink);

/// 列表块 (ListViewBase / ListView)
Row renderListBlock(const Item& item, const UiRenderCtx& ctx, UiRenderResult& out);

} // namespace ui_detail
} // namespace client
} // namespace agentxx
