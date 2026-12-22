#include "agentxx-client/io/tui/tui_theme.h"

#include "ftxui/dom/node.hpp"
#include "ftxui/screen/box.hpp"
#include "ftxui/screen/screen.hpp"
#include "ftxui/screen/terminal.hpp"
#include <memory>
#include <utility>

namespace agentxx::client {

namespace {

/// 浅色主题弱化文字时, 前景色向背景色混合的比例 (0 = 不变, 1 = 完全变背景色)
constexpr float kSubduedMix = 0.45F;

/// 把整块元素的前景色向背景色混合的元素 (浅色主题的"弱化文字"实现)
///
/// 与终端 `dim` 属性的区别: 终端按"前景色亮度减半"实现 `dim`, 在浅色背景上
/// 会让深色文字更黑、对比更强; 本元素改为把前景色向背景色靠拢, 对比降低后才
/// 是真正的"弱化"。
///
/// 混合目标逐个单元格取:
/// - 单元格自身背景色 (例如选中行的深色底色) 优先, 这样底色上的文字也是向自己
///   的底色靠拢, 而不是一味向主题背景色变浅
/// - 未设置背景色时取主题背景色 ([TUITheme::backgroundColor])
///
/// 未设置前景色的单元格 (跟随终端默认前景色, 无法参与混合计算) 以
/// [TUITheme::normalColor] 为基准色, 即"变淡的正文色"。
class SubduedNode : public ftxui::Node {
public:

    SubduedNode(ftxui::Element child, ftxui::Color background, ftxui::Color baseColor) :
        Node({std::move(child)}),
        background_(background),
        baseColor_(baseColor) {}

    // 盒子必须转发给子元素 (基类 Node::SetBox 只记录自身盒子)
    void SetBox(ftxui::Box box) override {
        box_ = box;
        children_[0]->SetBox(box);
    }

    void Render(ftxui::Screen& screen) override {
        Node::Render(screen);
        for (int y = box_.y_min; y <= box_.y_max; ++y) {
            for (int x = box_.x_min; x <= box_.x_max; ++x) {
                auto& cell = screen.CellAt(x, y);
                // 清掉子元素带上的 dim 标记: 浅色终端下该标记只会让文字更深
                cell.dim                      = false;
                const ftxui::Color background = (cell.background_color == ftxui::Color::Default)
                                                    ? background_
                                                    : cell.background_color;
                const ftxui::Color foreground = (cell.foreground_color == ftxui::Color::Default)
                                                    ? baseColor_
                                                    : cell.foreground_color;
                cell.foreground_color
                    = ftxui::Color::Interpolate(kSubduedMix, foreground, background);
            }
        }
    }

private:

    ftxui::Color background_;
    ftxui::Color baseColor_;
};

/// 配色表里的一个值: 只存分量或调色板下标, 生成 Color 时按当前终端能力构造
///
/// ftxui::Color 的构造函数会按当前终端颜色能力降级 (真彩 → 调色板), 所以不能
/// 在静态初始化时就建好 Color 对象, 必须等到建主题的那一刻再构造。
struct ThemeColorValue {
    enum class Kind : uint8_t { Rgb, Rgba, Palette16, Palette256 };
    Kind    kind  = Kind::Rgb;
    uint8_t red   = 0;
    uint8_t green = 0;
    uint8_t blue  = 0;
    uint8_t alpha = 255;

    static constexpr ThemeColorValue rgb(uint8_t r, uint8_t g, uint8_t b) {
        return {Kind::Rgb, r, g, b, 255};
    }
    static constexpr ThemeColorValue rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        return {Kind::Rgba, r, g, b, a};
    }
    static constexpr ThemeColorValue palette16(ftxui::Color::Palette16 index) {
        return {Kind::Palette16, static_cast<uint8_t>(index), 0, 0, 255};
    }
    static constexpr ThemeColorValue palette256(ftxui::Color::Palette256 index) {
        return {Kind::Palette256, static_cast<uint8_t>(index), 0, 0, 255};
    }
};

ftxui::Color toColor(const ThemeColorValue& value) {
    switch (value.kind) {
        case ThemeColorValue::Kind::Rgba:
            return ftxui::Color::RGBA(value.red, value.green, value.blue, value.alpha);
        case ThemeColorValue::Kind::Palette16:
            return ftxui::Color(static_cast<ftxui::Color::Palette16>(value.red));
        case ThemeColorValue::Kind::Palette256:
            return ftxui::Color(static_cast<ftxui::Color::Palette256>(value.red));
        case ThemeColorValue::Kind::Rgb:
        default:
            return ftxui::Color::RGB(value.red, value.green, value.blue);
    }
}

/// 主题配色表的一行: 颜色字段 + 深色值 + 浅色值
struct ThemeColorRow {
    ftxui::Color TUITheme::*field;
    ThemeColorValue          dark;
    ThemeColorValue          light;
};

/// 深色 / 浅色两套主题共用的配色表 (字段只在这里赋值一次)
///
/// - 深色主题: 弹窗内容区比整体背景 (#000) 稍亮, 标题栏再亮一档并带强调色色调,
///   底栏介于两者之间, 使同一弹窗内三个区域可仅凭背景色区分 (无边框/分割线);
///   表面与蒙版的明度差同时决定圆角的可见度
/// - 浅色主题: 以灰色蒙版衬托白色弹窗表面, 标题栏带强调色浅色调
/// - 两套主题的 `buttonTextColor` 都是黑色 (#000), 按钮文字落在蓝底上
constexpr ThemeColorValue rgb(uint8_t r, uint8_t g, uint8_t b) {
    return ThemeColorValue::rgb(r, g, b);
}
constexpr ThemeColorValue rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return ThemeColorValue::rgba(r, g, b, a);
}

const ThemeColorRow kThemeColors[] = {
    {&TUITheme::userColor, rgb(102, 204, 255), rgb(60, 80, 130)},
    {&TUITheme::assistantColor, rgb(220, 220, 220), rgb(50, 50, 50)},
    {&TUITheme::thinkingColor,
     rgb(245, 245, 52),
     ThemeColorValue::palette256(ftxui::Color::Yellow4)},
    {&TUITheme::toolColor, rgb(140, 140, 140), rgb(120, 122, 125)},
    {&TUITheme::systemColor, rgb(140, 140, 140), rgb(120, 122, 125)},
    {&TUITheme::errorColor, rgb(255, 85, 85), rgb(200, 30, 30)},
    {&TUITheme::accentColor, rgb(102, 204, 255), rgb(102, 204, 255)},
    {&TUITheme::normalColor, rgb(220, 220, 220), rgb(50, 50, 50)},
    {&TUITheme::hintColor, rgb(140, 140, 140), rgb(120, 122, 125)},
    {&TUITheme::backgroundColor, rgb(0, 0, 0), rgb(255, 255, 255)},
    {&TUITheme::blockColor, rgb(25, 30, 35), rgb(246, 247, 252)},
    {&TUITheme::inputBgColor, rgb(25, 30, 35), rgb(246, 247, 252)},
    {&TUITheme::inputTextColor, rgb(220, 220, 220), rgb(50, 50, 50)},
    {&TUITheme::buttonBgColor, rgba(102, 204, 255, 100), rgba(102, 204, 255, 128)},
    {&TUITheme::buttonTextColor, rgb(0, 0, 0), rgb(0, 0, 0)},
    {&TUITheme::buttonActiveBgColor, rgb(102, 204, 255), rgb(60, 80, 130)},
    {&TUITheme::buttonActiveTextColor,
     rgb(0, 0, 0),
     ThemeColorValue::palette16(ftxui::Color::White)},
    {&TUITheme::surfaceColor, rgb(27, 30, 36), rgb(255, 255, 255)},
    {&TUITheme::surfaceHeaderColor, rgb(40, 50, 66), rgb(223, 233, 245)},
    {&TUITheme::surfaceFooterColor, rgb(33, 37, 44), rgb(238, 242, 247)},
    {&TUITheme::surfaceTitleColor, rgb(102, 204, 255), rgb(60, 80, 130)},
    {&TUITheme::surfaceErrorHeaderColor, rgb(58, 22, 24), rgb(252, 233, 233)},
    {&TUITheme::surfaceScrimColor, rgb(0, 0, 0), rgb(232, 236, 241)},
};

markdown::Theme lightMarkdownTheme() {
    return markdown::Theme{
        .name        = "Light",
        .syntax      = ftxui::color(ftxui::Color::Yellow4),
        .gutter      = ftxui::color(ftxui::Color::Grey53),
        .heading1    = ftxui::Decorator(ftxui::bold) | ftxui::underlined
                    | ftxui::color(ftxui::Color::Blue3),
        .heading2    = ftxui::bold | ftxui::color(ftxui::Color::Blue3),
        .heading3    = ftxui::Decorator(ftxui::bold) | ftxui::color(ftxui::Color::Grey37),
        .link        = ftxui::color(ftxui::Color::Blue3),
        .code_inline = ftxui::color(ftxui::Color::RGB(150, 80, 0)),
        .code_block  = ftxui::bgcolor(ftxui::Color::RGB(246, 247, 252)) // blockColor #f6f7fc
                    | ftxui::color(ftxui::Color::RGB(50, 50, 50)),
        .blockquote  = ftxui::color(ftxui::Color::RGB(120, 122, 125)), // 引用
        .table_header = ftxui::color(ftxui::Color::RGB(50, 50, 50)) | ftxui::bold, // 表格
        .table_border = ftxui::color(ftxui::Color::RGB(50, 50, 50)),
        // 自绘折行文本节点用的逐格样式 (与上面的装饰器保持一致):
        // 链接带下划线 + 链接色, 焦点链接反色, 行内代码用棕色
        .link_style        = {.fg = ftxui::Color::Blue3, .underline = true},
        .link_focus_style  = {.underline = true, .inverted = true},
        .code_inline_style = {.fg = ftxui::Color::RGB(150, 80, 0)},
        .diagram_pending  = ftxui::Color::RGB(120, 122, 125), // hintColor
        .diagram_running  = ftxui::Color::Yellow4,            // thinkingColor
        .diagram_done     = ftxui::Color::RGB(102, 204, 255), // accentColor
        .diagram_failed   = ftxui::Color::RGB(200, 30, 30),   // errorColor
    };
}

markdown::Theme darkMarkdownTheme() {
    return markdown::Theme{
        .name        = "Dark",
        .syntax      = ftxui::color(ftxui::Color::RGB(245, 245, 52)),
        .gutter      = ftxui::color(ftxui::Color::RGB(140, 140, 140)),
        .heading1    = ftxui::Decorator(ftxui::bold) | ftxui::underlined
                    | ftxui::color(ftxui::Color::RGB(102, 204, 255)),
        .heading2    = ftxui::color(ftxui::Color::RGB(102, 204, 255)) | ftxui::bold,
        .heading3    = ftxui::Decorator(ftxui::bold),
        .link        = ftxui::color(ftxui::Color::RGB(102, 204, 255)),
        .code_inline = ftxui::color(ftxui::Color::RGB(245, 245, 52)),
        .code_block  = ftxui::bgcolor(ftxui::Color::RGB(25, 30, 35)) // blockColor #191e23
                    | ftxui::color(ftxui::Color::RGB(180, 180, 180)),
        .blockquote  = ftxui::color(ftxui::Color::RGB(140, 140, 140)),
        .table_header = ftxui::color(ftxui::Color::RGB(220, 220, 220)) | ftxui::bold,
        .table_border = ftxui::color(ftxui::Color::RGB(220, 220, 220)),
        // 自绘折行文本节点用的逐格样式 (与上面的装饰器保持一致):
        // 链接带下划线 + 链接色, 焦点链接反色, 行内代码用黄色
        .link_style        = {.fg = ftxui::Color::RGB(102, 204, 255), .underline = true},
        .link_focus_style  = {.underline = true, .inverted = true},
        .code_inline_style = {.fg = ftxui::Color::RGB(245, 245, 52)},
        .diagram_pending  = ftxui::Color::RGB(140, 140, 140), // hintColor
        .diagram_running  = ftxui::Color::RGB(245, 245, 52),  // thinkingColor
        .diagram_done     = ftxui::Color::RGB(102, 204, 255), // accentColor
        .diagram_failed   = ftxui::Color::RGB(255, 85, 85),   // errorColor
    };
}

/// 按配色表生成一套主题 (`light` 选浅色列)
TUITheme buildTheme(bool light) {
    TUITheme theme;
    theme.name            = light ? "Light" : "Dark";
    theme.lightBackground = light;
    for (const auto& row : kThemeColors) {
        theme.*(row.field) = toColor(light ? row.light : row.dark);
    }
    theme.markdownTheme = light ? lightMarkdownTheme() : darkMarkdownTheme();
    return theme;
}

} // namespace

ftxui::Decorator TUITheme::dim() const {
    // 深色主题: 终端 `dim` 属性在深色背景上就是"变淡", 保持原有表现
    //
    // 浅色主题但终端不报告颜色支持 (如终端设了 NO_COLOR): 主题各色都会被降级成
    // 终端默认色, 没有可参与混合的颜色, 这种情况同样退回终端 `dim` 属性
    if (!lightBackground || ftxui::Terminal::ColorSupport() == ftxui::Terminal::Color::Palette1) {
        return ftxui::dim;
    }
    // 颜色按值捕获: 装饰器产出的元素可能被跨帧缓存 (如 LazyScrollable 的
    // 已闭合块), 不能持有主题对象的引用
    const ftxui::Color background = backgroundColor;
    const ftxui::Color baseColor  = normalColor;
    return [background, baseColor](ftxui::Element child) -> ftxui::Element {
        return std::make_shared<SubduedNode>(std::move(child), background, baseColor);
    };
}

TUITheme TUITheme::lightTheme() {
    return buildTheme(true);
}

TUITheme TUITheme::darkTheme() {
    return buildTheme(false);
}

} // namespace agentxx::client
