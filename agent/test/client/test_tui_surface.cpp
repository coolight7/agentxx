// TUI 弹窗  面性风格测试 (离屏渲染)
//
// 覆盖场景:
// - [区域背景色] 标题栏 / 内容区 / 底部提示栏分别使用主题的
//   surfaceHeaderColor / surfaceColor / surfaceFooterColor
//   (错误类弹窗标题栏改用 surfaceErrorHeaderColor)
// - [角标与外框] 四角为 "+" 角标 (前景=内容区背景色, 背景=弹窗外部色), 且不含边框/
//   分割线字符
// - [外框留白] 上下左右各 2 格内边距 + 三区域之间各 1 行间距, 全部由外框提供:
//   标题/内容行都不再自带首尾留白 (文字直接贴外框留白左边界)
// - [区域顺序] 标题栏位于弹窗顶部, 底部提示栏位于弹窗底部, 之间为内容区
// - [整行高亮] 列表类弹窗选中项背景覆盖整行 (面性风格的选中表达)
// - [主题配色] Dark/Light 下三个区域背景色两两不同, 且区别于整体背景与蒙版色
// - [插件 items separator 项] 渲染为浅色背景区块而非横线
// - [diff 弹窗] 单段 / 多段 (`edits` 数组) / `edits` 单对象 / 裸数组 的 payload 解析与
//   渲染 (多段: 每段一份差异, 段间分隔行, 路径只出现一次)
#include "agentxx-test/client/test_tui_surface.h"

#include "agentxx-client/io/tui/components/overlays.h"
#include "agentxx-client/io/tui/framework/tui_context.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/framework/tui_state.h"
#include "agentxx-client/io/tui/plugin_ui_items.h"
#include "agentxx-client/io/tui/surface.h"
#include "agentxx-client/io/tui/tui_theme.h"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/screen.hpp"
#include "ftxui/screen/string.hpp"
#include "utilxx_base/json.h"
#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_tui_surface_passed = 0;
int g_tui_surface_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_tui_surface_passed
#define XX_TEST_FAILED g_tui_surface_failed

namespace agentxx {
namespace test {

using namespace agentxx::client;

namespace {

/// 边框字符集 (面性风格弹窗不应出现)
/// - 仅列**边框/角/交叉**字符与**水平分割线**字符 (含 ftxui border 的 │ ─ ┌ ┐ └ ┘)
/// - 不含滚动条 thumb 字符 (┃ ╹ ╻): 滚动条是交互控件而非分割线,
///   由 Scrollable::drawScrollbar / ftxui vscroll_indicator 绘制
/// - 不含插件/消息内容自身的图形字符 (表格/代码块等由内容决定)
const char* const kFrameGlyphs[] = {
    "─", "│", "┌", "┐", "└", "┘", "├", "┤", "┬", "┴", "┼", "═", "║", "╔",
    "╗", "╚", "╝", "╠", "╣", "╦", "╩", "╬", "╭", "╮", "╰", "╯", "━", "┏",
    "┓", "┗", "┛", "┣", "┫", "┳", "┻", "╋", "▁", "▔", "┄", "┅", "┈", "┉",
};

/// 剥离 ANSI CSI 转义序列, 仅保留可见字符 (与 test_tui_context_overlay 同款)
std::string stripAnsi(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size();) {
        if (raw[i] == '\x1B') {
            size_t j = i + 1;
            if (j < raw.size() && raw[j] == '[') {
                ++j;
                while (j < raw.size() && !isalpha(static_cast<unsigned char>(raw[j]))) {
                    ++j;
                }
                if (j < raw.size()) {
                    ++j;
                }
            } else if (j < raw.size()) {
                ++j;
            }
            i = j;
            continue;
        }
        out += raw[i++];
    }
    return out;
}

/// 弹窗离屏渲染结果 (屏幕 + 可见文本 + 弹窗区域包围盒)
struct ProbeResult {
    ftxui::Screen screen;
    std::string   text; ///< 剥离 ANSI 的可见文本 (整屏, 含弹窗外空白)
    /// 非默认背景色单元格的包围盒 = 弹窗实际占据区域 (空 Box = 未渲染出弹窗)
    ftxui::Box bounds{0, -1, 0, -1};

    ProbeResult(int w, int h) :
        screen(w, h) {}

    ftxui::Color bgAt(int x, int y) const {
        return screen.CellAt(x, y).background_color;
    }

    bool isEmpty() const {
        return bounds.IsEmpty();
    }

    int midX() const {
        return (bounds.x_min + bounds.x_max) / 2;
    }

    /// 在可见文本中定位 needle 首次出现的 (x, y); 未找到返回 false
    bool findText(std::string_view needle, int& outX, int& outY) const {
        int    y     = 0;
        size_t start = 0;
        while (start <= text.size()) {
            const size_t end = text.find('\n', start);
            const auto   line
                = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
            const size_t pos = line.find(needle);
            if (pos != std::string::npos) {
                outX = static_cast<int>(pos);
                outY = y;
                return true;
            }
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
            ++y;
        }
        return false;
    }
};

/// 渲染弹窗组件到固定尺寸屏幕
/// - 弹窗按自身逻辑决定尺寸 (未被弹窗覆盖的区域保持默认背景, 用于包围盒扫描)
ProbeResult renderProbe(ftxui::Component comp, int w, int h) {
    ProbeResult result(w, h);
    // 与 ModalContainer 一致: 弹窗按**自然尺寸**居中 (center = hcenter|vcenter,
    // 由 filler 吸收多余空间), 弹窗自身不随屏幕尺寸被拉伸
    auto el = comp->Render() | ftxui::center;
    ftxui::Render(result.screen, el);
    result.text = stripAnsi(result.screen.ToString());

    int xMin = w, xMax = -1, yMin = h, yMax = -1;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (result.bgAt(x, y) == ftxui::Color::Default) {
                continue;
            }
            xMin = std::min(xMin, x);
            xMax = std::max(xMax, x);
            yMin = std::min(yMin, y);
            yMax = std::max(yMax, y);
        }
    }
    if (xMax >= 0) {
        result.bounds = ftxui::Box{xMin, xMax, yMin, yMax};
    }
    return result;
}

/// 单元格是否为空白填充 (无可见字符; 内边距区域应为纯填充)
bool isBlankCell(const ProbeResult& r, int x, int y) {
    const auto& ch = r.screen.CellAt(x, y).character;
    return ch.empty() || ch == " ";
}

/// 四角角标检查: 角格为 "+" 角标, 前景=内容区背景色, 背景=弹窗外部色 (蒙版色)
void checkCornerCells(const ProbeResult& r, const TUITheme& theme, int line) {
    struct Corner {
        int x;
        int y;
    };

    const Corner corners[4] = {
        {r.bounds.x_min, r.bounds.y_min},
        {r.bounds.x_max, r.bounds.y_min},
        {r.bounds.x_min, r.bounds.y_max},
        {r.bounds.x_max, r.bounds.y_max},
    };
    for (const auto& c : corners) {
        const auto& cell = r.screen.CellAt(c.x, c.y);
        XX_TEST_EXPECT_EQ(cell.character, std::string("+"));
        XX_TEST_EXPECT_EQ(cell.foreground_color, theme.surfaceColor);
        XX_TEST_EXPECT_EQ(cell.background_color, theme.surfaceScrimColor);
    }
    (void)line;
}

/// 面性风格外框检查:
/// - 纵向: 上内边距 (角标行) / 标题栏 / 间距 / 内容区 / 间距 / 底部提示栏 / 下内边距 (角标行)
/// - 横向: 左右各 2 格内边距 (标题栏与底栏背景色不越界到内边距列)
void checkSurfaceRegions(
    const ProbeResult&  r,
    const TUITheme&     theme,
    const ftxui::Color& headerBg,
    int                 line,
    bool                headerTrailingControl = false
) {
    if (r.isEmpty()) {
        XX_TEST_FAILED++;
        TEST_FAIL << "line " << line << ": no popup rendered (empty surface bounds)" << std::endl;
        return;
    }
    XX_TEST_PASSED++; // 弹窗已渲染出面性区域

    const int midX = r.midX();
    // 上/下内边距 (角标行) 为内容区背景色; 标题栏/底栏各在其内侧一行, 与内容区之间各 1 行间距
    XX_TEST_EXPECT_EQ(r.bgAt(midX, r.bounds.y_min), theme.surfaceColor);
    XX_TEST_EXPECT_EQ(r.bgAt(midX, r.bounds.y_min + 1), headerBg);
    XX_TEST_EXPECT_EQ(r.bgAt(midX, r.bounds.y_min + 2), theme.surfaceColor);
    XX_TEST_EXPECT_EQ(r.bgAt(midX, r.bounds.y_max - 2), theme.surfaceColor);
    XX_TEST_EXPECT_EQ(r.bgAt(midX, r.bounds.y_max - 1), theme.surfaceFooterColor);
    XX_TEST_EXPECT_EQ(r.bgAt(midX, r.bounds.y_max), theme.surfaceColor);
    // 左右各 2 格内边距为内容区背景色 (区域背景不越界到内边距列)
    for (int dx = 0; dx <= 1; ++dx) {
        XX_TEST_EXPECT_EQ(r.bgAt(r.bounds.x_min + dx, r.bounds.y_min + 1), theme.surfaceColor);
        XX_TEST_EXPECT_EQ(r.bgAt(r.bounds.x_max - dx, r.bounds.y_min + 1), theme.surfaceColor);
        XX_TEST_EXPECT_EQ(r.bgAt(r.bounds.x_min + dx, r.bounds.y_max - 1), theme.surfaceColor);
        XX_TEST_EXPECT_EQ(r.bgAt(r.bounds.x_max - dx, r.bounds.y_max - 1), theme.surfaceColor);
    }
    // 区域背景铺满整行 (内容区宽度内的左端/右端同样为区域背景色), 即"整行色带"
    XX_TEST_EXPECT_EQ(r.bgAt(r.bounds.x_min + 2, r.bounds.y_min + 1), headerBg);
    if (!headerTrailingControl) { // 标题栏右端有控件时该列被控件背景占用
        XX_TEST_EXPECT_EQ(r.bgAt(r.bounds.x_max - 2, r.bounds.y_min + 1), headerBg);
    }
    XX_TEST_EXPECT_EQ(r.bgAt(r.bounds.x_min + 2, r.bounds.y_max - 1), theme.surfaceFooterColor);
    XX_TEST_EXPECT_EQ(r.bgAt(r.bounds.x_max - 2, r.bounds.y_max - 1), theme.surfaceFooterColor);
    // 四角角标
    checkCornerCells(r, theme, line);
    // 内边距为纯填充 (四角角标格除外): 上下内边距行与左右内边距列不含任何字符,
    // 即各区域文字/控件都被外框挡在内边距之内
    int padChars = 0;
    for (int x = r.bounds.x_min + 1; x < r.bounds.x_max; ++x) {
        if (!isBlankCell(r, x, r.bounds.y_min)) {
            ++padChars;
        }
        if (!isBlankCell(r, x, r.bounds.y_max)) {
            ++padChars;
        }
    }
    for (int y = r.bounds.y_min + 1; y < r.bounds.y_max; ++y) {
        if (!isBlankCell(r, r.bounds.x_min, y)) {
            ++padChars;
        }
        if (!isBlankCell(r, r.bounds.x_max, y)) {
            ++padChars;
        }
    }
    XX_TEST_EXPECT_EQ(padChars, 0);
    // 弹窗表面完整: 内部每一行都落在某个区域背景上 (无镂空/断口)
    int hollowRows = 0;
    for (int y = r.bounds.y_min; y <= r.bounds.y_max; ++y) {
        if (r.bgAt(midX, y) == ftxui::Color::Default) {
            ++hollowRows;
        }
    }
    XX_TEST_EXPECT_EQ(hollowRows, 0);
    // 区域间以背景色区分, 不需要边框: 三个区域背景两两不同
    XX_TEST_EXPECT_TRUE(headerBg != theme.surfaceColor);
    XX_TEST_EXPECT_TRUE(headerBg != theme.surfaceFooterColor);
    XX_TEST_EXPECT_TRUE(theme.surfaceColor != theme.surfaceFooterColor);
}

/// 弹窗内不应出现边框/分割线字符 (四角角标除外, 由 checkCornerCells 检查)
void checkNoFrameGlyphs(const ProbeResult& r, int line) {
    for (int y = r.bounds.y_min; y <= r.bounds.y_max; ++y) {
        for (int x = r.bounds.x_min; x <= r.bounds.x_max; ++x) {
            const bool isCorner = (x == r.bounds.x_min || x == r.bounds.x_max)
                                  && (y == r.bounds.y_min || y == r.bounds.y_max);
            if (isCorner) {
                continue;
            }
            const auto& ch = r.screen.CellAt(x, y).character;
            for (const char* glyph : kFrameGlyphs) {
                if (ch == glyph) {
                    XX_TEST_FAILED++;
                    TEST_FAIL << "line " << line << ": popup contains frame/divider glyph '"
                              << glyph << "' at (" << x << "," << y << ")" << std::endl;
                    return;
                }
            }
        }
    }
    XX_TEST_PASSED++;
}

/// 测试夹具: 最小 TUICtx (视图尺寸固定, 避免随真实终端变化)
struct SurfaceFixture {
    TUISharedState sharedState;
    TUITheme       theme = TUITheme::darkTheme();

    TUICtx ctx;

    static constexpr int kScreenW = 100;
    static constexpr int kScreenH = 34;

    SurfaceFixture() {
        ctx.state          = &sharedState;
        ctx.frameState     = sharedState.readSnapshot();
        ctx.postRedraw     = [] {};
        ctx.theme          = &theme;
        ctx.sessionId      = "s1";
        ctx.remoteUrl      = "";
        ctx.viewportWidth  = 100;
        ctx.viewportHeight = 30;
    }

    /// 渲染探针: 渲染前刷新本帧状态快照 (与主渲染器每帧 readSnapshot 一致),
    /// 使 fixture 中 mutate 写入的状态对本次渲染可见
    ProbeResult probe(const ftxui::Component& comp) {
        ctx.frameState = sharedState.readSnapshot();
        return renderProbe(comp, kScreenW, kScreenH);
    }
};

} // namespace

TestResult testTuiSurface() {
    g_tui_surface_passed = 0;
    g_tui_surface_failed = 0;

    // 颜色断言按具体 RGB 值比较: 测试进程无终端色彩能力探测 (无 COLORTERM) 时
    // FTXUI 会把主题各色降级为终端默认色, 断言随之失真 (区分度的断言全部落空);
    // 固定声明真彩色支持, 结束时恢复原探测值 (与 test_tui_theme 同一做法)
    const auto savedColorSupport = ftxui::Terminal::ColorSupport();
    ftxui::Terminal::SetColorSupport(ftxui::Terminal::Color::TrueColor);

    auto savedLang = TUISettings::instance().language();
    TUISettings::instance().setLanguage(TuiLanguage::ZhCn);

    // ---- 主题配色: 面性风格 token 齐备, 且各区域背景色可互相区分 (Dark/Light) ----
    for (const TUITheme& theme : {TUITheme::darkTheme(), TUITheme::lightTheme()}) {
        XX_TEST_EXPECT_TRUE(theme.surfaceColor != theme.surfaceHeaderColor); // 内容区/标题栏
        XX_TEST_EXPECT_TRUE(theme.surfaceColor != theme.surfaceFooterColor); // 内容区/底栏
        XX_TEST_EXPECT_TRUE(theme.surfaceHeaderColor != theme.surfaceFooterColor); // 标题栏/底栏
        XX_TEST_EXPECT_TRUE(
            theme.surfaceErrorHeaderColor != theme.surfaceHeaderColor
        ); // 错误标题栏
        // 弹窗/整体背景: 浅色主题下弹窗表面与整体背景同为白色, 由蒙版色衬托区分
        XX_TEST_EXPECT_TRUE(
            theme.surfaceColor != theme.backgroundColor
            || theme.surfaceScrimColor != theme.backgroundColor
        );
        XX_TEST_EXPECT_TRUE(theme.surfaceScrimColor != theme.surfaceColor); // 蒙版/弹窗
        XX_TEST_EXPECT_TRUE(theme.surfaceTitleColor != theme.surfaceColor); // 标题文字/内容区
    }

    // ---- 模型选择弹窗: 区域背景 + 选中项整行高亮 ----
    {
        SurfaceFixture fx;
        fx.sharedState.mutate([](TUIRenderState& st) {
            st.modelNames      = {"gpt-4o", "claude-3", "deepseek-v3"};
            st.cachedModelName = "claude-3";
            st.modelInfoLoaded = true;
        });
        auto comp = std::make_shared<ModelSelectorOverlay>(fx.ctx);
        auto r    = fx.probe(comp);

        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("选择模型") != std::string::npos);

        // 标题居中 (见 surface.h 的标题栏构建): 与外框左内边距之间留出弹性空白,
        // 文字不再贴左内边距; 左右两侧留白对称 (居中留白为奇数时会偏向一侧,
        // 故只断言两侧留白相差不超过 1 列)
        // - 汉字占 2 列, 标题占位宽度按显示宽度算 (不能用字数)
        int        tx = -1, ty = -1;
        const bool titleFound = r.findText("选择模型", tx, ty);
        XX_TEST_EXPECT_TRUE(titleFound);
        if (titleFound) {
            const int titleWidth = ftxui::string_width("选择模型");
            const int leftGap    = tx - (r.bounds.x_min + 2);
            const int rightGap   = (r.bounds.x_max - 2) - (tx + titleWidth - 1);
            XX_TEST_EXPECT_TRUE(leftGap > 0);                       // 不再贴左内边距
            XX_TEST_EXPECT_TRUE(std::abs(leftGap - rightGap) <= 1); // 左右留白对称
            XX_TEST_EXPECT_EQ(ty, r.bounds.y_min + 1); // 标题栏位于上内边距下一行
        }

        // 选中项 (cachedModelName 首帧对齐) 整行高亮: 行中与行尾皆为高亮背景色
        // —— 面性风格以整行色块表达选中; 列表行宽 = 内容区宽度 - 1 列滚动条
        // gutter, 故行尾为 x_max - 3 (内容区右端 x_max - 2 之内一列)
        int        sx = -1, sy = -1;
        const bool found = r.findText("claude-3", sx, sy);
        XX_TEST_EXPECT_TRUE(found);
        if (found) {
            XX_TEST_EXPECT_EQ(sx, r.bounds.x_min + 2);
            XX_TEST_EXPECT_EQ(r.bgAt(r.midX(), sy), fx.theme.buttonActiveBgColor);
            XX_TEST_EXPECT_EQ(r.bgAt(r.bounds.x_max - 3, sy), fx.theme.buttonActiveBgColor);
        }
        // 非选中项无高亮背景 (内容区背景色)
        int        ux = -1, uy = -1;
        const bool foundOthers = r.findText("gpt-4o", ux, uy);
        XX_TEST_EXPECT_TRUE(foundOthers);
        if (foundOthers) {
            XX_TEST_EXPECT_EQ(ux, r.bounds.x_min + 2);
            XX_TEST_EXPECT_EQ(r.bgAt(r.midX(), uy), fx.theme.surfaceColor);
        }
    }

    // ---- 会话选择弹窗 (列表 + 顶部新建入口) ----
    {
        SurfaceFixture fx;
        fx.sharedState.mutate([](TUIRenderState& st) {
            st.sessionListLoaded = true;
            st.sessionList       = {
                {"s1", "会话一", 1700000000000},
                {"s2", "会话二", 1700000001000},
            };
        });
        auto comp = std::make_shared<SessionSelectorOverlay>(fx.ctx);
        auto r    = fx.probe(comp);

        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("选择会话") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("新会话") != std::string::npos);
        int        ix = -1, iy = -1;
        const bool itemFound = r.findText("会话一", ix, iy);
        XX_TEST_EXPECT_TRUE(itemFound);
        if (itemFound) {
            XX_TEST_EXPECT_EQ(ix, r.bounds.x_min + 2); // 条目贴外框左内边距
        }
    }

    // ---- 会话选择弹窗: 取数失败时显示原因, 而不是“无已保存会话” ----
    {
        SurfaceFixture fx;
        fx.sharedState.mutate([](TUIRenderState& st) {
            st.sessionListLoaded = true;
            st.sessionListError  = "session store is broken";
        });
        auto comp = std::make_shared<SessionSelectorOverlay>(fx.ctx);
        auto r    = fx.probe(comp);

        XX_TEST_EXPECT_TRUE(r.text.find("会话列表读取失败") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("session store is broken") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("无已保存会话") == std::string::npos);
    }

    // ---- 会话选择弹窗: 当前会话标出 (自动选中 + 强调色) ----
    {
        SurfaceFixture fx;
        fx.sharedState.mutate([](TUIRenderState& st) {
            st.sessionListLoaded = true;
            st.sessionList       = {
                {"s1", "当前会话标题", 1700000000000},
                {"s2", "另一个会话", 1700000001000},
            };
        });
        auto comp = std::make_shared<SessionSelectorOverlay>(fx.ctx);
        auto r    = fx.probe(comp);

        // 首页到达后自动把选中项落到当前会话 (0 号是 "新会话" 入口)
        XX_TEST_EXPECT_EQ(comp->selectedIndex(), 1);
        XX_TEST_EXPECT_TRUE(r.text.find("( 当前 )") != std::string::npos);

        // 其他会话未选中时用普通色
        int        ox = -1, oy = -1;
        const bool otherFound = r.findText("另一个会话", ox, oy);
        XX_TEST_EXPECT_TRUE(otherFound);
        if (otherFound) {
            XX_TEST_EXPECT_EQ(
                r.screen.CellAt(ox, oy).foreground_color,
                fx.theme.normalColor
            );
        }

        // 选中项移到其他会话后: 当前会话名称行仍以强调色加粗标出
        comp->OnEvent(ftxui::Event::ArrowDown);
        XX_TEST_EXPECT_EQ(comp->selectedIndex(), 2);
        auto r2       = fx.probe(comp);
        int  cx = -1, cy = -1;
        const bool currentFound = r2.findText("当前会话标题", cx, cy);
        XX_TEST_EXPECT_TRUE(currentFound);
        if (currentFound) {
            XX_TEST_EXPECT_EQ(
                r2.screen.CellAt(cx, cy).foreground_color,
                fx.theme.accentColor
            );
        }
    }

    // ---- 会话选择弹窗: 改名 (Ctrl+R) 与关闭 (弹窗已无搜索行) ----
    {
        SurfaceFixture fx;
        fx.sharedState.mutate([](TUIRenderState& st) {
            st.sessionListLoaded = true;
            st.sessionList       = {
                {"s1", "编译优化", 1700000000000},
                {"s2", "部署记录", 1700000001000},
            };
        });
        // 弹窗构造时读取本帧快照 (真实渲染器每帧刷新), 这里手动同步一次
        fx.ctx.frameState = fx.sharedState.readSnapshot();
        std::vector<std::pair<std::string, std::string>> renamed;
        bool                                             closed = false;
        auto comp = std::make_shared<SessionSelectorOverlay>(fx.ctx);
        comp->onRename([&](std::string id, std::string title) {
            renamed.emplace_back(std::move(id), std::move(title));
        });
        comp->onClose([&] {
            closed = true;
        });

        // 无搜索行: 弹窗内不出现搜索提示; 输入普通字符不进入任何编辑态
        auto r = fx.probe(comp);
        XX_TEST_EXPECT_TRUE(r.text.find("搜索") == std::string::npos);
        comp->OnEvent(ftxui::Event::Character("译"));
        XX_TEST_EXPECT_FALSE(comp->renameMode());
        XX_TEST_EXPECT_FALSE(closed);

        // 重命名当前选中会话: 当前会话 (s1) 在首页到达后已自动选中 (下标 1;
        // 0 号是 "新会话" 入口), 不再需要先 Down 一次
        XX_TEST_EXPECT_EQ(comp->selectedIndex(), 1);
        comp->OnEvent(ftxui::Event::CtrlR);
        XX_TEST_EXPECT_TRUE(comp->renameMode());
        XX_TEST_EXPECT_EQ(comp->renameText(), std::string{"编译优化"});
        auto r2 = fx.probe(comp);
        XX_TEST_EXPECT_TRUE(r2.text.find("改名") != std::string::npos);
        // 编辑态独占键盘: 字符与退格只作用于编辑框
        comp->OnEvent(ftxui::Event::Character("v2"));
        XX_TEST_EXPECT_EQ(comp->renameText(), std::string{"编译优化v2"});
        comp->OnEvent(ftxui::Event::Backspace);
        XX_TEST_EXPECT_EQ(comp->renameText(), std::string{"编译优化v"});
        // Esc 取消编辑: 退出编辑态且不触发改名 (弹窗保持打开)
        comp->OnEvent(ftxui::Event::Escape);
        XX_TEST_EXPECT_FALSE(comp->renameMode());
        XX_TEST_EXPECT_TRUE(renamed.empty());
        XX_TEST_EXPECT_FALSE(closed);

        // 再次进入编辑并 Enter 提交 → 回调收到 (sessionId, 新标题)
        comp->OnEvent(ftxui::Event::CtrlR);
        XX_TEST_EXPECT_TRUE(comp->renameMode());
        comp->OnEvent(ftxui::Event::Return);
        XX_TEST_EXPECT_FALSE(comp->renameMode());
        XX_TEST_EXPECT_EQ(renamed.size(), size_t{1});
        if (!renamed.empty()) {
            XX_TEST_EXPECT_EQ(renamed[0].first, std::string{"s1"});
            XX_TEST_EXPECT_EQ(renamed[0].second, std::string{"编译优化"});
        }

        // Esc 关闭弹窗 (搜索词已移除, 不再需要"先清空关键词再关闭")
        comp->OnEvent(ftxui::Event::Escape);
        comp->flushClose();
        XX_TEST_EXPECT_TRUE(closed);
    }

    // ---- 设置弹窗 ----
    {
        SurfaceFixture fx;
        auto           comp = std::make_shared<SettingsOverlay>(fx.ctx);
        auto           r    = fx.probe(comp);

        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("设置") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("主题") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("动画等级") != std::string::npos);

        // 选中项 (第 0 项) 整行高亮: 文字起点 / 行中 / 行末 (右内边距之内) 皆为
        // 高亮背景色 —— 高亮色带铺满整行, 而不是只覆盖文字本身
        // (内容区右侧留 1 列给滚动条: 条目右边界 = 弹窗右内边距再往左 1 列)
        const int  rowRightEdge = r.bounds.x_max - 3;
        int        sx = -1, sy = -1;
        const bool selFound = r.findText("主题: ", sx, sy);
        XX_TEST_EXPECT_TRUE(selFound);
        if (selFound) {
            XX_TEST_EXPECT_EQ(r.bgAt(sx, sy), fx.theme.buttonActiveBgColor);
            XX_TEST_EXPECT_EQ(r.bgAt(r.midX(), sy), fx.theme.buttonActiveBgColor);
            XX_TEST_EXPECT_EQ(r.bgAt(rowRightEdge, sy), fx.theme.buttonActiveBgColor);
        }

        // 非选中项 (第 1 项): 同样为整行宽的浅色色带 (底色为半透明按钮底色,
        // 与内容区背景混合后成色); 行首与行末同色, 不再只覆盖文字本身
        int        ux = -1, uy = -1;
        const bool unselFound = r.findText("动画等级: ", ux, uy);
        XX_TEST_EXPECT_TRUE(unselFound);
        if (unselFound) {
            XX_TEST_EXPECT_TRUE(r.bgAt(ux, uy) != fx.theme.surfaceColor); // 值色带底色
            XX_TEST_EXPECT_EQ(r.bgAt(rowRightEdge, uy), r.bgAt(ux, uy));
        }
    }

    // ---- Logs 侧边栏菜单弹窗 ----
    {
        SurfaceFixture fx;
        auto           comp = std::make_shared<LogMenuOverlay>(fx.ctx);
        auto           r    = renderProbe(comp, 40, 16);

        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("菜单") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("LLM 上下文") != std::string::npos);

        // 默认选中项 (第 0 项) 整行高亮背景
        int        sx = -1, sy = -1;
        const bool found = r.findText("LLM 上下文", sx, sy);
        XX_TEST_EXPECT_TRUE(found);
        if (found) {
            XX_TEST_EXPECT_EQ(r.bgAt(r.midX(), sy), fx.theme.buttonActiveBgColor);
        }
    }

    // ---- 待发送消息队列弹窗 ----
    {
        SurfaceFixture fx;
        fx.sharedState.mutate([](TUIRenderState& st) {
            TUIPendingInput item;
            item.id   = "p1";
            item.text = "排队中的消息";
            st.pendingInputs.push_back(std::move(item));
        });
        auto comp = std::make_shared<PendingInputsOverlay>(fx.ctx);
        auto r    = fx.probe(comp);

        // 标题栏右端为"清空"按钮 (按钮背景色), 故不校验右端为标题栏背景色
        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__, true);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("待发送消息队列") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("排队中的消息") != std::string::npos);

        // 删除/清空只发请求 (回调), 不直接改本地队列: 内容等服务端推送快照更新
        bool        clearCalled = false;
        std::string deletedId;
        comp->onClear([&] {
            clearCalled = true;
        });
        comp->onDeleteItem([&](std::string id) {
            deletedId = std::move(id);
        });
        auto clickChar = [&](const ProbeResult& pr, const std::string& ch) -> bool {
            for (int y = 0; y < SurfaceFixture::kScreenH; ++y) {
                for (int x = 0; x < SurfaceFixture::kScreenW; ++x) {
                    if (pr.screen.CellAt(x, y).character != ch) {
                        continue;
                    }
                    ftxui::Mouse m;
                    m.button = ftxui::Mouse::Left;
                    m.motion = ftxui::Mouse::Released;
                    m.x      = x;
                    m.y      = y;
                    return comp->OnEvent(ftxui::Event::Mouse("", m));
                }
            }
            return false;
        };

        XX_TEST_EXPECT_TRUE(clickChar(r, "✕"));
        XX_TEST_EXPECT_EQ(deletedId, std::string{"p1"});
        XX_TEST_EXPECT_EQ(
            fx.sharedState.readSnapshot()->pendingInputs.size(),
            size_t{1}
        );

        auto r2 = fx.probe(comp);
        XX_TEST_EXPECT_TRUE(clickChar(r2, "清"));
        XX_TEST_EXPECT_TRUE(clearCalled);
        XX_TEST_EXPECT_EQ(
            fx.sharedState.readSnapshot()->pendingInputs.size(),
            size_t{1}
        );
    }

    // ---- 上下文弹窗 (LLM Context) ----
    {
        SurfaceFixture fx;
        fx.sharedState.mutate([](TUIRenderState& st) {
            st.contextMessages = std::make_shared<utilxx_base::Json>(utilxx_base::Json::parse(
                R"([{"role":"user","content":"你好"},{"role":"assistant","content":"在"}])"
            ));
        });
        auto comp = std::make_shared<ContextOverlay>(fx.ctx);
        auto r    = fx.probe(comp);

        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("LLM 上下文") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("+ [user]") != std::string::npos);
    }

    // ---- 关于弹窗 (About) ----
    {
        SurfaceFixture fx;
        fx.ctx.dataDir = "/tmp/data";
        fx.ctx.workDir = "/tmp/work";
        auto comp      = std::make_shared<AboutOverlay>(fx.ctx);
        auto r         = fx.probe(comp);

        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("关于") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("版本") != std::string::npos);
    }

    // ---- 插件快捷键列表弹窗 (只读; 无插件管理器时为空状态) ----
    {
        SurfaceFixture fx;
        auto           comp = std::make_shared<KeybindListOverlay>(fx.ctx);
        auto           r    = fx.probe(comp);

        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("插件快捷键") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("暂无插件注册的全局快捷键") != std::string::npos);
    }

    // ---- 通用 Text 弹窗 (open_overlay TEXT) ----
    {
        SurfaceFixture fx;
        auto comp = std::make_shared<TextOverlay>(fx.ctx, "自定义标题", "正文内容", false);
        auto r    = fx.probe(comp);

        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("自定义标题") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("正文内容") != std::string::npos);
    }

    // ---- 通用 Custom 弹窗: 插件 items 的 separator 项渲染为浅色区块 (无横线) ----
    {
        SurfaceFixture fx;
        auto           items = utilxx_base::Json::parse(R"([
            {"kind": "Text", "text": "第一项"},
            {"kind": "Divider"},
            {"kind": "Badge", "text": "状态"}
        ])");
        auto comp = std::make_shared<CustomOverlay>(fx.ctx, "插件弹窗", std::move(items), "test");
        auto r = fx.probe(comp);

        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("插件弹窗") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("第一项") != std::string::npos);

        // separator 项: 前一项下一行为浅色背景区块 (整行), 而不是 "─" 横线
        int        ix = -1, iy = -1;
        const bool found = r.findText("第一项", ix, iy);
        XX_TEST_EXPECT_TRUE(found);
        if (found) {
            XX_TEST_EXPECT_EQ(r.bgAt(r.midX(), iy + 1), fx.theme.surfaceFooterColor);
        }
    }

    // ---- 通用 Custom 弹窗: 就地换内容 (setDocument) ----
    //
    // 广播变化后主程序只换弹窗里的块数组: 不重建弹窗、不 pop/push,
    // 滚动位置、折叠状态与表单值都保持。
    {
        SurfaceFixture    fx;
        utilxx_base::Json items = utilxx_base::Json::parse(R"JSON([
            {"kind": "Text", "text": "旧内容"},
            {"kind": "Collapse", "id": "c1", "title": "分组", "expanded": true,
             "child": {"kind": "Text", "text": "折叠里的文字"}},
            {"kind": "Control", "control": "text", "id": "name", "label": "名字", "value": "abc"},
            {"kind": "Control", "control": "text", "id": "note", "label": "备注", "value": "n1"}
        ])JSON");
        auto comp = std::make_shared<CustomOverlay>(fx.ctx, "弹窗", std::move(items), "test");
        auto first = fx.probe(comp);
        XX_TEST_EXPECT_TRUE(first.text.find("旧内容") != std::string::npos);
        XX_TEST_EXPECT_TRUE(first.text.find("折叠里的文字") != std::string::npos);
        XX_TEST_EXPECT_TRUE(first.text.find("abc") != std::string::npos);
        XX_TEST_EXPECT_TRUE(first.text.find("n1") != std::string::npos);

        // 点击折叠标题收起
        int        ix = -1, iy = -1;
        const bool found = first.findText("分组", ix, iy);
        XX_TEST_EXPECT_TRUE(found);
        bool collapsed = false;
        if (found) {
            ftxui::Mouse mouse;
            mouse.x      = ix;
            mouse.y      = iy;
            mouse.button = ftxui::Mouse::Left;
            mouse.motion = ftxui::Mouse::Released;
            comp->OnEvent(ftxui::Event::Mouse(std::string{}, mouse));
            auto afterClick = fx.probe(comp);
            collapsed       = afterClick.text.find("折叠里的文字") == std::string::npos;
            XX_TEST_EXPECT_TRUE(collapsed);
        }

        // 点击输入框并输入: 已经动过的控件以表单状态为准
        const auto clickText = [&](std::string_view label) {
            int vx = -1, vy = -1;
            if (!fx.probe(comp).findText(label, vx, vy)) {
                return false;
            }
            ftxui::Mouse click;
            click.x      = vx;
            click.y      = vy;
            click.button = ftxui::Mouse::Left;
            click.motion = ftxui::Mouse::Released;
            comp->OnEvent(ftxui::Event::Mouse(std::string{}, click));
            return true;
        };
        XX_TEST_EXPECT_TRUE(clickText("abc"));
        comp->OnEvent(ftxui::Event::Character("Q"));
        comp->OnEvent(ftxui::Event::Character("Z"));
        auto typed = fx.probe(comp);
        XX_TEST_EXPECT_TRUE(typed.text.find("QZ") != std::string::npos);

        // 换内容: 新文本上屏, 旧文本消失
        //
        // 控件值分两种: 用户改过的 (`name`) 保留输入内容 —— 插件反复重发同一份
        // 描述时不能覆盖正在输入的文本; 没用动过的 (`note`) 跟随新的文档值。
        comp->setDocument(utilxx_base::Json::parse(R"JSON([
            {"kind": "Text", "text": "新内容"},
            {"kind": "Collapse", "id": "c1", "title": "分组", "expanded": true,
             "child": {"kind": "Text", "text": "折叠里的文字"}},
            {"kind": "Control", "control": "text", "id": "name", "label": "名字", "value": "xyz"},
            {"kind": "Control", "control": "text", "id": "note", "label": "备注", "value": "n2"}
        ])JSON"));
        auto second = fx.probe(comp);
        XX_TEST_EXPECT_TRUE(second.text.find("新内容") != std::string::npos);
        XX_TEST_EXPECT_TRUE(second.text.find("旧内容") == std::string::npos);
        XX_TEST_EXPECT_TRUE(second.text.find("QZ") != std::string::npos);
        XX_TEST_EXPECT_TRUE(second.text.find("xyz") == std::string::npos);
        XX_TEST_EXPECT_TRUE(second.text.find("n2") != std::string::npos);
        if (collapsed) {
            // 展开状态跟着组件 id 走: 换了内容也不会自己展开
            XX_TEST_EXPECT_TRUE(second.text.find("折叠里的文字") == std::string::npos);
        }

        // 空内容不崩
        comp->setDocument(utilxx_base::Json::array());
        auto third = fx.probe(comp);
        XX_TEST_EXPECT_TRUE(third.text.find("新内容") == std::string::npos);

        // 内容没变时不换: 同一个块数组重复上报不产生额外变化
        comp->setDocument(utilxx_base::Json::parse(R"JSON([{"kind": "Text", "text": "重复"}])JSON"));
        auto fourth = fx.probe(comp);
        XX_TEST_EXPECT_TRUE(fourth.text.find("重复") != std::string::npos);
        comp->setDocument(utilxx_base::Json::parse(R"JSON([{"kind": "Text", "text": "重复"}])JSON"));
        auto fifth = fx.probe(comp);
        XX_TEST_EXPECT_EQ(fifth.text, fourth.text);
    }

    // ---- 通用 Diff 弹窗 (open_overlay DIFF): 单段 / 多段 / `edits` 单对象 ----
    //
    // 段落形态与 edit 工具参数同一套"少写一层"规则: 工具参数的类型自动修正会把
    // 单个对象与单元素数组成对互转 (见 ToolcallWrapNode::autoFixArgsType), 因此
    // 界面层两种形态都要认: `edits` 是数组或单个对象都能渲染。
    {
        // 1. payload 解析: 多段 / `edits` 单对象 / 旧写法 / 裸数组
        {
            auto multi = parsePluginDiffPayload(
                R"({"path":"/a.cpp","edits":[{"old_str":"x1","new_str":"y1"},{"old_str":"x2","new_str":"y2"}]})"
            );
            XX_TEST_EXPECT_TRUE(multi.has_value());
            if (multi) {
                XX_TEST_EXPECT_EQ(multi->path, std::string{"/a.cpp"});
                XX_TEST_EXPECT_EQ(multi->segments.size(), size_t{2});
                if (multi->segments.size() == 2) {
                    XX_TEST_EXPECT_EQ(multi->segments[0].oldStr, std::string{"x1"});
                    XX_TEST_EXPECT_EQ(multi->segments[0].newStr, std::string{"y1"});
                    XX_TEST_EXPECT_EQ(multi->segments[1].oldStr, std::string{"x2"});
                    XX_TEST_EXPECT_EQ(multi->segments[1].newStr, std::string{"y2"});
                }
            }
            // `edits` 单个对象 (少写一层数组): 按单段处理
            auto singleObj = parsePluginDiffPayload(
                R"({"path":"/b.cpp","edits":{"old_str":"x","new_str":"y"}})"
            );
            XX_TEST_EXPECT_TRUE(singleObj.has_value());
            if (singleObj) {
                XX_TEST_EXPECT_EQ(singleObj->path, std::string{"/b.cpp"});
                XX_TEST_EXPECT_EQ(singleObj->segments.size(), size_t{1});
                if (!singleObj->segments.empty()) {
                    XX_TEST_EXPECT_EQ(singleObj->segments[0].oldStr, std::string{"x"});
                    XX_TEST_EXPECT_EQ(singleObj->segments[0].newStr, std::string{"y"});
                }
            }
            // 顶层 `old_str`/`new_str` 不再支持: 只认 `edits` (段列表为空)
            auto legacy
                = parsePluginDiffPayload(R"({"path":"/c.cpp","old_str":"x","new_str":"y"})");
            XX_TEST_EXPECT_TRUE(legacy.has_value());
            if (legacy) {
                XX_TEST_EXPECT_EQ(legacy->path, std::string{"/c.cpp"});
                XX_TEST_EXPECT_EQ(legacy->segments.size(), size_t{0});
            }
            // 裸数组: 无文件路径的多段
            auto bareArray = parsePluginDiffPayload(R"([{"old_str":"x","new_str":"y"}])");
            XX_TEST_EXPECT_TRUE(bareArray.has_value());
            if (bareArray) {
                XX_TEST_EXPECT_EQ(bareArray->path, std::string{});
                XX_TEST_EXPECT_EQ(bareArray->segments.size(), size_t{1});
            }
            // 给了 `edits` 就不再回退到 old_str/new_str (与工具参数的互斥规则一致)
            auto exclusive = parsePluginDiffPayload(
                R"({"edits":[{"old_str":"x","new_str":"y"}],"old_str":"ignored","new_str":"ignored"})"
            );
            XX_TEST_EXPECT_TRUE(exclusive.has_value());
            if (exclusive) {
                XX_TEST_EXPECT_EQ(exclusive->segments.size(), size_t{1});
                if (!exclusive->segments.empty()) {
                    XX_TEST_EXPECT_EQ(exclusive->segments[0].oldStr, std::string{"x"});
                }
            }
            // 空段 (两侧都空) 跳过; 缺 new_str 按空串 (删除整段)
            auto skipEmpty = parsePluginDiffPayload(
                R"({"edits":[{"old_str":"a","new_str":"b"},{},{"old_str":"c"}]})"
            );
            XX_TEST_EXPECT_TRUE(skipEmpty.has_value());
            if (skipEmpty) {
                XX_TEST_EXPECT_EQ(skipEmpty->segments.size(), size_t{2});
                if (skipEmpty->segments.size() == 2) {
                    XX_TEST_EXPECT_EQ(skipEmpty->segments[1].oldStr, std::string{"c"});
                    XX_TEST_EXPECT_EQ(skipEmpty->segments[1].newStr, std::string{});
                }
            }
            // 非法 payload: 非 JSON / 顶层既不是对象也不是数组
            XX_TEST_EXPECT_FALSE(parsePluginDiffPayload("{ not json").has_value());
            XX_TEST_EXPECT_FALSE(parsePluginDiffPayload("123").has_value());
            // 合法但没有可用段: 解析成功, 段列表为空
            auto noSegments = parsePluginDiffPayload(R"({"path":"/d.cpp"})");
            XX_TEST_EXPECT_TRUE(noSegments.has_value());
            if (noSegments) {
                XX_TEST_EXPECT_EQ(noSegments->segments.size(), size_t{0});
            }
        }

        // 2. 单段 (`edits` 一项) 上屏: 路径 + 两侧文本
        {
            SurfaceFixture fx;
            auto           comp = createUniversalOverlay(
                fx.ctx,
                AGENTXX_OVERLAY_DIFF,
                "文件改动",
                R"({"path":"/tmp/one.cpp","edits":[{"old_str":"int one = 1;","new_str":"int one = 2;"}]})",
                "{}",
                "test",
                [] {}
            );
            XX_TEST_EXPECT_TRUE(comp != nullptr);
            if (comp) {
                auto r = fx.probe(comp);
                checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
                checkNoFrameGlyphs(r, __LINE__);
                XX_TEST_EXPECT_TRUE(r.text.find("文件改动") != std::string::npos);
                XX_TEST_EXPECT_TRUE(r.text.find("/tmp/one.cpp") != std::string::npos);
                XX_TEST_EXPECT_TRUE(r.text.find("int one = 1;") != std::string::npos);
                XX_TEST_EXPECT_TRUE(r.text.find("int one = 2;") != std::string::npos);
            }
        }

        // 3. 多段 (edits 数组) 上屏: 每段各一份差异, 段间分隔行, 路径只出现一次
        {
            SurfaceFixture fx;
            auto           comp = createUniversalOverlay(
                fx.ctx,
                AGENTXX_OVERLAY_DIFF,
                "多段改动",
                R"({"path":"/tmp/multi.cpp","edits":[
                    {"old_str":"old_first();","new_str":"new_first();"},
                    {"old_str":"old_second();","new_str":"new_second();"}]})",
                "{}",
                "test",
                [] {}
            );
            XX_TEST_EXPECT_TRUE(comp != nullptr);
            if (comp) {
                auto r = fx.probe(comp);
                checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
                checkNoFrameGlyphs(r, __LINE__);
                // 两段都上屏
                XX_TEST_EXPECT_TRUE(r.text.find("old_first();") != std::string::npos);
                XX_TEST_EXPECT_TRUE(r.text.find("new_first();") != std::string::npos);
                XX_TEST_EXPECT_TRUE(r.text.find("old_second();") != std::string::npos);
                XX_TEST_EXPECT_TRUE(r.text.find("new_second();") != std::string::npos);
                // 路径只在首段展示一次
                size_t hits = 0;
                for (size_t pos = r.text.find("/tmp/multi.cpp"); pos != std::string::npos;
                     pos        = r.text.find("/tmp/multi.cpp", pos + 1)) {
                    ++hits;
                }
                XX_TEST_EXPECT_EQ(hits, size_t{1});
                // 段间为分隔行 (面性风格: 浅色背景区块, 与其它 overlay 的分隔一致)
                // 首段的删/增两行相邻, 其下一行即分隔行, 再下一行起是第二段
                int        o1x = -1, o1y = -1, n1x = -1, n1y = -1;
                const bool foundFirst = r.findText("old_first();", o1x, o1y);
                XX_TEST_EXPECT_TRUE(foundFirst);
                XX_TEST_EXPECT_TRUE(r.findText("new_first();", n1x, n1y));
                if (foundFirst) {
                    // 同一段的删/增两行紧挨着 (中间不插别的行)
                    XX_TEST_EXPECT_TRUE(o1y == n1y + 1 || n1y == o1y + 1);
                    const int segTop = std::min(o1y, n1y);
                    XX_TEST_EXPECT_EQ(r.bgAt(r.midX(), segTop + 2), fx.theme.surfaceFooterColor);
                    int sx = -1, sy = -1;
                    XX_TEST_EXPECT_TRUE(r.findText("old_second();", sx, sy));
                    XX_TEST_EXPECT_TRUE(sy >= segTop + 3);
                }
            }
        }

        // 4. `edits` 单个对象 (少写一层数组): 与单段写法表现一致
        {
            SurfaceFixture fx;
            auto           comp = createUniversalOverlay(
                fx.ctx,
                AGENTXX_OVERLAY_DIFF,
                "单对象改动",
                R"({"path":"/tmp/single.cpp","edits":{"old_str":"old_obj();","new_str":"new_obj();"}})",
                "{}",
                "test",
                [] {}
            );
            XX_TEST_EXPECT_TRUE(comp != nullptr);
            if (comp) {
                auto r = fx.probe(comp);
                checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
                checkNoFrameGlyphs(r, __LINE__);
                XX_TEST_EXPECT_TRUE(r.text.find("/tmp/single.cpp") != std::string::npos);
                XX_TEST_EXPECT_TRUE(r.text.find("old_obj();") != std::string::npos);
                XX_TEST_EXPECT_TRUE(r.text.find("new_obj();") != std::string::npos);
            }
        }

        // 5. 非法 payload 打不开弹窗; 空 payload 打开"无变化"的弹窗
        {
            SurfaceFixture fx;
            XX_TEST_EXPECT_TRUE(
                createUniversalOverlay(
                    fx.ctx,
                    AGENTXX_OVERLAY_DIFF,
                    "坏 payload",
                    "{ not json",
                    "{}",
                    "test",
                    [] {}
                )
                == nullptr
            );
            auto empty = createUniversalOverlay(
                fx.ctx,
                AGENTXX_OVERLAY_DIFF,
                "空 payload",
                "",
                "{}",
                "test",
                [] {}
            );
            XX_TEST_EXPECT_TRUE(empty != nullptr);
            if (empty) {
                auto r = fx.probe(empty);
                checkNoFrameGlyphs(r, __LINE__);
                XX_TEST_EXPECT_TRUE(r.text.find("(no changes)") != std::string::npos);
            }
        }
    }

    // ---- 加载失败组件弹窗: 错误类弹窗标题栏用错误色背景 ----
    {
        SurfaceFixture fx;
        fx.sharedState.mutate([](TUIRenderState& st) {
            using Notif = agentxx::agent::AppendComponentNotification;
            st.appendComponents.push_back(Notif{
                .name         = "bad_plugin",
                .errorMessage = "加载失败原因",
                .type         = Notif::Type::Plugin,
                .success      = false,
            });
        });
        auto comp = std::make_shared<FailedComponentsOverlay>(fx.ctx);
        auto r    = fx.probe(comp);

        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceErrorHeaderColor, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("加载失败的组件") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("加载失败原因") != std::string::npos);
    }

    // ---- 多模态文件选择弹窗 (内容区 = 路径行 + 文件列表, 无过滤输入框) ----
    {
        SurfaceFixture                      fx;
        agentxx::agent::ModelCapabilityInfo caps;
        caps.name       = "test-model";
        caps.imageInput = true;
        auto comp       = std::make_shared<FilePickerOverlay>(fx.ctx, caps, "/tmp");
        auto r          = fx.probe(comp);

        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("选择文件") != std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("/tmp") != std::string::npos);
        // 过滤输入框已移除: 弹窗内不再出现过滤标签
        XX_TEST_EXPECT_TRUE(r.text.find("过滤") == std::string::npos);
        XX_TEST_EXPECT_TRUE(r.text.find("Filter") == std::string::npos);
    }

    // ---- Mermaid 状态图弹窗 (外框为面性外框: 四角 + 角标; 状态图自身的框线在内容区, 不参与) ----
    {
        SurfaceFixture fx;
        auto           mermaid = std::string("stateDiagram-v2\n  [*] --> A\n  A --> B\n");
        auto           comp = std::make_shared<MermaidDiagramOverlay>(fx.ctx, mermaid, "状态图");
        auto           r    = fx.probe(comp);

        // checkSurfaceRegions 内含角标/内边距检查 (外框不含直线字符; 图内容自身框线不计)
        checkSurfaceRegions(r, fx.theme, fx.theme.surfaceHeaderColor, __LINE__);
        XX_TEST_EXPECT_TRUE(r.text.find("状态图") != std::string::npos);
        // 标题居中: 不贴左内边距, 且与左内边距之间留出弹性空白
        int gx = -1, gy = -1;
        XX_TEST_EXPECT_TRUE(r.findText("状态图", gx, gy));
        XX_TEST_EXPECT_TRUE(gx > r.bounds.x_min + 2);
        XX_TEST_EXPECT_EQ(gy, r.bounds.y_min + 1);
    }

    // ---- Toast 提示 (仿照弹窗背景: 左右各 2 格留白, 四角为 '+') ----
    // 1. Dark 主题单行 toast
    {
        SurfaceFixture fx;
        const auto     style = TuiSurfaceStyle::fromTheme(fx.theme);
        const auto     toast = tuiSurfaceToast(style, "通知内容");

        ProbeResult r(fx.kScreenW, fx.kScreenH);
        auto        el = toast | ftxui::center;
        ftxui::Render(r.screen, el);
        r.text = stripAnsi(r.screen.ToString());

        int xMin = fx.kScreenW, xMax = -1, yMin = fx.kScreenH, yMax = -1;
        for (int y = 0; y < fx.kScreenH; ++y) {
            for (int x = 0; x < fx.kScreenW; ++x) {
                if (r.bgAt(x, y) == ftxui::Color::Default) {
                    continue;
                }
                xMin = std::min(xMin, x);
                xMax = std::max(xMax, x);
                yMin = std::min(yMin, y);
                yMax = std::max(yMax, y);
            }
        }
        XX_TEST_EXPECT_TRUE(xMax >= 0);
        r.bounds = ftxui::Box{xMin, xMax, yMin, yMax};

        // 四角角标: 字符为 '+', 前景=surfaceColor, 背景=surfaceScrimColor
        checkCornerCells(r, fx.theme, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);

        // 高度为 3 行 (上内边距 1 行 + 文本 1 行 + 下内边距 1 行)
        XX_TEST_EXPECT_EQ(r.bounds.y_max - r.bounds.y_min + 1, 3);

        // 文本位于中间行 (y_min + 1), 左侧内边距正好 2 格 (x_min + 2)
        int tx = -1, ty = -1;
        XX_TEST_EXPECT_TRUE(r.findText("通知内容", tx, ty));
        XX_TEST_EXPECT_EQ(ty, r.bounds.y_min + 1);
        XX_TEST_EXPECT_EQ(tx, r.bounds.x_min + 2);

        const int midX = r.midX();
        // 上内边距行、文本行、下内边距行中间单元格背景色均为 surfaceColor
        XX_TEST_EXPECT_EQ(r.bgAt(midX, r.bounds.y_min), fx.theme.surfaceColor);
        XX_TEST_EXPECT_EQ(r.bgAt(midX, r.bounds.y_min + 1), fx.theme.surfaceColor);
        XX_TEST_EXPECT_EQ(r.bgAt(midX, r.bounds.y_max), fx.theme.surfaceColor);

        // 文本前景色默认采用 style.title
        XX_TEST_EXPECT_EQ(r.screen.CellAt(tx, ty).foreground_color, style.title);

        // 左右各 2 格留白单元格为空格, 背景为 surfaceColor
        for (int dx = 0; dx <= 1; ++dx) {
            XX_TEST_EXPECT_EQ(r.screen.CellAt(r.bounds.x_min + dx, ty).character, " ");
            XX_TEST_EXPECT_EQ(r.bgAt(r.bounds.x_min + dx, ty), fx.theme.surfaceColor);
            XX_TEST_EXPECT_EQ(r.screen.CellAt(r.bounds.x_max - dx, ty).character, " ");
            XX_TEST_EXPECT_EQ(r.bgAt(r.bounds.x_max - dx, ty), fx.theme.surfaceColor);
        }

        // 上下内边距行除四角角标外均为纯空白填充
        for (int x = r.bounds.x_min + 1; x < r.bounds.x_max; ++x) {
            XX_TEST_EXPECT_TRUE(isBlankCell(r, x, r.bounds.y_min));
            XX_TEST_EXPECT_TRUE(isBlankCell(r, x, r.bounds.y_max));
        }
    }

    // 2. Light 主题 toast
    {
        SurfaceFixture fx;
        fx.theme         = TUITheme::lightTheme();
        const auto style = TuiSurfaceStyle::fromTheme(fx.theme);
        const auto toast = tuiSurfaceToast(style, "Light Toast");

        ProbeResult r(fx.kScreenW, fx.kScreenH);
        auto        el = toast | ftxui::center;
        ftxui::Render(r.screen, el);
        r.text = stripAnsi(r.screen.ToString());

        int xMin = fx.kScreenW, xMax = -1, yMin = fx.kScreenH, yMax = -1;
        for (int y = 0; y < fx.kScreenH; ++y) {
            for (int x = 0; x < fx.kScreenW; ++x) {
                if (r.bgAt(x, y) == ftxui::Color::Default) {
                    continue;
                }
                xMin = std::min(xMin, x);
                xMax = std::max(xMax, x);
                yMin = std::min(yMin, y);
                yMax = std::max(yMax, y);
            }
        }
        XX_TEST_EXPECT_TRUE(xMax >= 0);
        r.bounds = ftxui::Box{xMin, xMax, yMin, yMax};

        checkCornerCells(r, fx.theme, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        XX_TEST_EXPECT_EQ(r.bounds.y_max - r.bounds.y_min + 1, 3);
        int tx = -1, ty = -1;
        XX_TEST_EXPECT_TRUE(r.findText("Light Toast", tx, ty));
        XX_TEST_EXPECT_EQ(tx, r.bounds.x_min + 2);
        XX_TEST_EXPECT_EQ(ty, r.bounds.y_min + 1);
        XX_TEST_EXPECT_EQ(r.screen.CellAt(tx, ty).foreground_color, style.title);
    }

    // 3. 多行换行 toast
    {
        SurfaceFixture fx;
        const auto     style = TuiSurfaceStyle::fromTheme(fx.theme);
        const auto toast = tuiSurfaceToast(style, "第一行提示\n第二行更长的提示文本");

        ProbeResult r(fx.kScreenW, fx.kScreenH);
        auto        el = toast | ftxui::center;
        ftxui::Render(r.screen, el);
        r.text = stripAnsi(r.screen.ToString());

        int xMin = fx.kScreenW, xMax = -1, yMin = fx.kScreenH, yMax = -1;
        for (int y = 0; y < fx.kScreenH; ++y) {
            for (int x = 0; x < fx.kScreenW; ++x) {
                if (r.bgAt(x, y) == ftxui::Color::Default) {
                    continue;
                }
                xMin = std::min(xMin, x);
                xMax = std::max(xMax, x);
                yMin = std::min(yMin, y);
                yMax = std::max(yMax, y);
            }
        }
        XX_TEST_EXPECT_TRUE(xMax >= 0);
        r.bounds = ftxui::Box{xMin, xMax, yMin, yMax};

        checkCornerCells(r, fx.theme, __LINE__);
        checkNoFrameGlyphs(r, __LINE__);
        // 2 行文本 + 上下各 1 行内边距 = 4 行
        XX_TEST_EXPECT_EQ(r.bounds.y_max - r.bounds.y_min + 1, 4);
    }

    TUISettings::instance().setLanguage(savedLang);
    ftxui::Terminal::SetColorSupport(savedColorSupport);

    // ---- 通用 overlay 尺寸与外观选项 (options_json, 数据层) ----
    {
        // 缺省: 常规尺寸, 底栏显示, 不保留已有 overlay
        auto   def = agentxx::client::OverlayOptions::fromJson("");
        double w = 0, h = 0;
        def.resolveFractions(w, h);
        XX_TEST_EXPECT_EQ(w, 0.6);
        XX_TEST_EXPECT_EQ(h, 0.8);
        XX_TEST_EXPECT_TRUE(def.footer);
        XX_TEST_EXPECT_FALSE(def.stack);

        // size 预设
        auto compact = agentxx::client::OverlayOptions::fromJson(R"({"size":"compact"})");
        compact.resolveFractions(w, h);
        XX_TEST_EXPECT_EQ(w, 0.4);
        XX_TEST_EXPECT_EQ(h, 0.5);

        auto full = agentxx::client::OverlayOptions::fromJson(R"({"size":"full"})");
        full.resolveFractions(w, h);
        XX_TEST_EXPECT_EQ(w, 1.0);
        XX_TEST_EXPECT_EQ(h, 1.0);

        // 显式比例优先于 size
        auto frac = agentxx::client::OverlayOptions::fromJson(
            R"({"size":"full","width_frac":0.5,"height_frac":0.25})"
        );
        frac.resolveFractions(w, h);
        XX_TEST_EXPECT_EQ(w, 0.5);
        XX_TEST_EXPECT_EQ(h, 0.25);

        // footer / scroll / stack
        auto opts = agentxx::client::OverlayOptions::fromJson(
            R"({"footer":false,"stack":true,"scroll":true})"
        );
        XX_TEST_EXPECT_FALSE(opts.footer);
        XX_TEST_EXPECT_TRUE(opts.stack);
        // scroll=false 视为内容不需滚动: 隐藏底栏提示
        auto noScroll = agentxx::client::OverlayOptions::fromJson(R"({"scroll":false})");
        XX_TEST_EXPECT_FALSE(noScroll.footer);

        // 非法输入回退缺省 (不抛异常)
        auto bad = agentxx::client::OverlayOptions::fromJson("{ not json");
        XX_TEST_EXPECT_TRUE(bad.footer);
        bad.resolveFractions(w, h);
        XX_TEST_EXPECT_EQ(w, 0.6);
    }

    // ---- 弹窗关闭约定: 组件只请求关闭, 真正的关闭在事件处理返回后 (flushClose) ----
    {
        SurfaceFixture fx;
        auto           comp   = std::make_shared<ContextOverlay>(fx.ctx);
        bool           closed = false;
        comp->onClose([&] {
            closed = true;
        });
        XX_TEST_EXPECT_TRUE(comp->OnEvent(ftxui::Event::Escape));
        XX_TEST_EXPECT_TRUE(comp->closeRequested());
        XX_TEST_EXPECT_FALSE(closed); // 事件处理中不关闭
        comp->flushClose();
        XX_TEST_EXPECT_TRUE(closed);
        XX_TEST_EXPECT_FALSE(comp->closeRequested());
        // 没有新的关闭请求时再调用不会再执行 onClose
        closed = false;
        comp->flushClose();
        XX_TEST_EXPECT_FALSE(closed);
    }

    // ---- 会话选择: Esc 关闭只关弹窗, 不新建也不切换会话 ----
    {
        SurfaceFixture fx;
        fx.sharedState.mutate([](TUIRenderState& st) {
            st.sessionListLoaded = true;
            st.sessionList       = {
                {"s1", "会话一", 1700000000000},
            };
        });
        auto comp = std::make_shared<SessionSelectorOverlay>(fx.ctx);
        (void)fx.probe(comp);
        int selectCalls = 0;
        int newCalls    = 0;
        comp->onSelect([&](std::string) {
            ++selectCalls;
        });
        comp->onNewSession([&] {
            ++newCalls;
        });
        XX_TEST_EXPECT_EQ(comp->selectedIndex(), 1); // 当前会话 s1 自动选中

        // Esc 关闭: 没有激活条目, 不触发选择也不触发新建会话
        comp->OnEvent(ftxui::Event::Escape);
        XX_TEST_EXPECT_TRUE(comp->closeRequested());
        comp->flushClose();
        XX_TEST_EXPECT_EQ(selectCalls, 0);
        XX_TEST_EXPECT_EQ(newCalls, 0);

        // 选中顶部 "新会话" 入口并确认: 关闭后触发新建会话回调
        comp->OnEvent(ftxui::Event::ArrowUp);
        XX_TEST_EXPECT_EQ(comp->selectedIndex(), 0);
        comp->OnEvent(ftxui::Event::Return);
        comp->flushClose();
        XX_TEST_EXPECT_EQ(selectCalls, 0);
        XX_TEST_EXPECT_EQ(newCalls, 1);
    }

    // ---- 会话选择: 确认条目后先关闭弹窗, 再回调切换到的会话 ----
    {
        SurfaceFixture fx;
        fx.sharedState.mutate([](TUIRenderState& st) {
            st.sessionListLoaded = true;
            st.sessionList       = {
                {"s1", "会话一", 1700000000000},
                {"s2", "会话二", 1700000001000},
            };
        });
        auto comp = std::make_shared<SessionSelectorOverlay>(fx.ctx);
        (void)fx.probe(comp);
        std::vector<std::string> calls;
        comp->onClose([&] {
            calls.push_back("close");
        });
        comp->onSelect([&](std::string id) {
            calls.push_back("select:" + id);
        });
        XX_TEST_EXPECT_EQ(comp->selectedIndex(), 1); // 当前会话 s1 自动选中
        comp->OnEvent(ftxui::Event::Return);
        XX_TEST_EXPECT_TRUE(comp->closeRequested());
        XX_TEST_EXPECT_TRUE(calls.empty()); // 事件处理中不关闭也不切换
        comp->flushClose();
        XX_TEST_EXPECT_EQ(calls.size(), size_t{2});
        if (calls.size() == 2) {
            XX_TEST_EXPECT_EQ(calls[0], std::string{"close"});
            XX_TEST_EXPECT_EQ(calls[1], std::string{"select:s1"});
        }
    }

    return {g_tui_surface_passed, g_tui_surface_failed};
}

} // namespace test
} // namespace agentxx
