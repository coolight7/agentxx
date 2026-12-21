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
using pluginxx::ui::Edges;
using pluginxx::ui::Item;
using pluginxx::ui::SizeValue;
using pluginxx::ui::TextValue;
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

/// 紧凑 JSON 文本 → JSON (空/非法时返回 null; 描述里的 `valueJson` 按这个规则解析)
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
/// 字符与消息列表的加载动画（`components/spinner.h` 的 `kDefaultFrames`）一致；
/// 渲染层不能依赖那个组件（两边分层），所以这里自己留一份。按墙上时间取帧，
/// 同一帧里多次渲染得到同一个字，避免界面因重绘而乱跳。
///
/// - `frameMs`：每帧时长（描述里的 `Spinner.intervalMs`，`<= 0` 用缺省的 90 毫秒）
std::string_view tuiSpinnerFrame(int64_t frameMs = 90);

/// 加载动画元素 (1 列宽; `frameMs` 为描述里的 `intervalMs`, `<= 0` 用缺省值)
Element spinnerGlyph(int64_t frameMs);

/// 内边距/外边距 → 列 (左右) 与行 (上下); 终端不做像素级留白, 小于半格即消失
struct Insets {    int left   = 0;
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
std::vector<std::string> textLines(const Item& item, const UiRenderCtx& ctx);

/// diff 块渲染行数 (与 renderPluginDiff 的 side-by-side/统一两种形态一致)
/// - 统一形态: 每条差异行占一行
/// - 并排形态: 上下文行一行; 连续的"删除 + 新增"按较多的一侧占行 (与渲染时的
///   左右配对方式一致) —— 多段替换时各段的估算都与实际渲染一致, 不会多留空行
size_t diffBlockLines(const Item& item, const UiRenderCtx& ctx);

/// mermaid 状态图解析 + 渲染 (解析失败返回空元素与 0 行)
std::pair<Element, size_t> buildDiagram(const Item& item, const UiRenderCtx& ctx);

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
Row renderTable(const Item& item, const UiRenderCtx& ctx);

/// 键值对 (键列宽度: auto = 按最长键; 数值/percent 按声明; 值列按剩余宽度截断)
Row renderKeyValue(const Item& item, const UiRenderCtx& ctx);

/// 层级列表 (连接线 + 缩进; 节点可点则登记整行区域)
///
/// 折叠态由**主程序**维护 (键 = 从根到该节点的兄弟下标路径, 如 `0/1/`; 不用显示
/// 文本, 切换语言或同级同名节点不会影响展开状态): 提供
/// [UiRenderCtx::collapseExpanded] 时, 有子节点的行可点击展开/收起 (行首标记
/// `-`/`+`), 收起后子树不渲染且不占点击区域; 未提供时按全展开渲染 (行式前端与
/// 不关心折叠的调用方行为不变)。
Row renderTree(const Item& item, const UiRenderCtx& ctx);

// ---------------------------------------------------------------------------
// 图表
// ---------------------------------------------------------------------------
/// 按目标宽度对数据做分桶平均 (数据点多于宽度时压缩)
std::vector<double> bucketize(const std::vector<double>& data, int buckets);

/// 迷你趋势图 (高度 1 = 单行块字符; 高度 > 1 = 多行纵向分辨率)
Row renderSparkline(const Item& item, const UiRenderCtx& ctx);

/// 进度/计量条 (填充块 + 背景块 + 数值文本; 阈值配色)
Row renderProgress(const Item& item, const UiRenderCtx& ctx);

// ---------------------------------------------------------------------------
// 交互控件与表单
// ---------------------------------------------------------------------------
/// 数值控件命中区域的 sub: 减 / 加 / 输入区
inline constexpr int kControlSubDec  = 0;
inline constexpr int kControlSubInc  = 1;
inline constexpr int kControlSubEdit = 2;

/// 控件编辑文本 (表单状态已初始化时优先, 否则取描述缺省值)
std::string controlEditText(const Item& item, const UiFormState* form);

/// 控件选中下标
int controlSelected(const Item& item, const UiFormState* form);

/// 控件勾选状态
bool controlChecked(const Item& item, const UiFormState* form);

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
    const std::string& value,
    const std::string& placeholder,
    const Item&        item,
    const UiRenderCtx& ctx
);

/// 数值控件的步进按钮 ("[ - ]" / "[ + ]")
Element inputStepButton(std::string_view label, const TUITheme& theme);

/// 追加控件区域
void addControlRegion(
    std::vector<UiHitRegion>& regions,
    const UiRenderCtx&        ctx,
    const Item&               item,
    int                       x,
    int                       y,
    int                       w,
    int                       sub
);

/// 在组件树内按 id 找控件 (含容器内; 找不到返回 nullptr)
const Item* findControl(const std::vector<Item>& items, std::string_view id);

/// 按描述取缺省编辑文本
std::string defaultEditText(const Item& item);

/// 数值文本 → 数值 (解析失败返回缺省值)
double parseNumber(const std::string& text, bool integer, double fallback);

/// 删除一个 UTF-8 码点 (末尾可能为多字节字符)
void popCodePoint(std::string& text);

/// 校验单个数值控件 (写 tip; 返回是否通过)
bool validateNumber(const Item& item, UiFormControlState& state);

/// 数值控件的步进量 (缺省 1)
double stepOf(const Item& item);

} // namespace ui_detail
} // namespace client
} // namespace agentxx
