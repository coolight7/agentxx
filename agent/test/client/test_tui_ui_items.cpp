// 共享 UI 组件渲染层测试 (离屏渲染 + 直接驱动组件事件)
//
// 覆盖场景:
// - 屏幕渲染: 文本/表格/容器/图表/控件/提交行的可见内容与对齐
// - 测量一致: measureItem 的行数与元素真实布局高度相同 (估算走同一实现)
// - 命中区域: 元素内子区域的坐标与标识 (表格单元格 / 折叠标题 / 控件 / 提交行)
// - 滚动命中: Scrollable::hitTestItem 在滚动前后都能映射到正确子项与局部坐标
// - 加载动画: 帧在绘制阶段取 (元素被内容缓存复用时也继续转)
// - 内容缓存: 输入不变时复用上一次的元素 (面板 / Info 段落每帧不重建)
#include "agentxx-test/client/test_tui_ui_items.h"

#include "agentxx-client/io/tui/content_cache.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/scroll_common.h"
#include "agentxx-client/io/tui/scrollable.h"
#include "agentxx-client/io/tui/tui_theme.h"
#include "agentxx-client/io/tui/ui_components.h"
#include "agentxx-client/io/tui/ui_value_runtime.h"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/screen.hpp"
#include "pluginxx/ui.h"
#include "utilxx_base/json.h"
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_tui_ui_items_passed = 0;
int g_tui_ui_items_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_tui_ui_items_passed
#define XX_TEST_FAILED g_tui_ui_items_failed

namespace agentxx {
namespace test {

using agentxx::client::Scrollable;
using agentxx::client::ScrollItem;
using agentxx::client::TUITheme;
using agentxx::client::UiHitRegion;
using agentxx::client::UiHitRegionKind;
using agentxx::client::UiRenderCtx;
using agentxx::client::UiRenderResult;
using utilxx_base::Json;

namespace {

const TUITheme& theme() {
    static const TUITheme t = TUITheme::darkTheme();
    return t;
}

/// 文本里有没有加载动画的一帧: 帧字符与消息列表的加载动画是同一套 braille 点阵
bool hasSpinnerFrame(const std::string& text) {
    static constexpr std::string_view kFrames[] = {
        "⠋",
        "⠙",
        "⠹",
        "⠸",
        "⠼",
        "⠴",
        "⠦",
        "⠧",
        "⠇",
        "⠏",
    };
    for (const auto frame : kFrames) {
        if (text.find(frame) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// 渲染上下文 (固定宽度与缩进; 默认 60 列)
UiRenderCtx ctxFor(int width = 60, int indent = 0) {
    UiRenderCtx ctx;
    ctx.theme  = &theme();
    ctx.width  = width;
    ctx.indent = indent;
    return ctx;
}

/// 渲染 JSON 描述为行模型
UiRenderResult renderJson(const char* json, const UiRenderCtx& ctx) {
    UiRenderResult out;
    agentxx::client::renderItems(pluginxx::ui::parseBlocks(Json::parse(json)), ctx, out);
    return out;
}

/// 把行模型拼成一个元素 (与调用方实际使用方式一致) 并渲染到屏幕
///
/// 返回"逐格字符"文本 (不用 Screen::ToString: 它会把颜色转义序列一起输出,
/// 断言子串时会被转义码打断); 每行按宽度补齐, 行间以 \n 分隔
std::string renderToText(const UiRenderResult& res, int w = 60, int h = 20) {
    ftxui::Elements els;
    for (const auto& row : res.rows) {
        els.push_back(row.element);
    }
    auto el     = ftxui::vbox(std::move(els));
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(w), ftxui::Dimension::Fixed(h));
    ftxui::Render(screen, el);
    std::string out;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            out += screen.PixelAt(x, y).character;
        }
        out += '\n';
    }
    return out;
}

/// 与 renderToText 相同的渲染, 但**每个屏幕格都占一个字符** (未写入的格补空格)
///
/// 用途: 需要断言"内容出现在第几列"时用本函数。renderToText 直接拼接各格字符,
/// 而未写入的格子在 FTXUI 里是空串 (会被拼接忽略), 导致列位置失真 (看似相邻)。
std::string renderToGrid(const UiRenderResult& res, int w = 60, int h = 20) {
    ftxui::Elements els;
    for (const auto& row : res.rows) {
        els.push_back(row.element);
    }
    auto el     = ftxui::vbox(std::move(els));
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(w), ftxui::Dimension::Fixed(h));
    ftxui::Render(screen, el);
    std::string out;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::string& ch  = screen.PixelAt(x, y).character;
            out                   += ch.empty() ? std::string{" "} : ch;
        }
        out += '\n';
    }
    return out;
}

/// 渲染行模型到屏幕 (需要检查单元底色/前景色的用例使用)
ftxui::Screen renderScreen(UiRenderResult& res, int w, int h) {
    ftxui::Elements els;
    for (const auto& row : res.rows) {
        els.push_back(row.element);
    }
    ftxui::Screen screen
        = ftxui::Screen::Create(ftxui::Dimension::Fixed(w), ftxui::Dimension::Fixed(h));
    ftxui::Render(screen, ftxui::vbox(std::move(els)));
    return screen;
}

/// 行模型元素真实布局后的高度 (行)
int layoutLines(UiRenderResult& res, int w) {
    ftxui::Elements els;
    for (const auto& row : res.rows) {
        els.push_back(row.element);
    }
    auto el = ftxui::vbox(std::move(els));
    return agentxx::client::layoutAndMeasure(
        el,
        ftxui::Box{0, w - 1, 0, agentxx::client::kTallHeight}
    );
}

/// 估算的行数 (与布局高度一致才说明测量与渲染同源)
size_t measuredLines(UiRenderResult& res) {
    size_t lines = 0;
    for (const auto& row : res.rows) {
        lines += std::max<size_t>(1, row.lines);
    }
    return lines;
}

/// 屏幕文本包含 (去掉行尾空白, 避免宽度差异干扰)
bool screenHas(const std::string& screenText, std::string_view needle) {
    return screenText.find(needle) != std::string::npos;
}

/// 收集全部可命中区域
std::vector<UiHitRegion> allRegions(const UiRenderResult& res) {
    std::vector<UiHitRegion> out;
    for (const auto& row : res.rows) {
        for (const auto& region : row.regions) {
            out.push_back(region);
        }
    }
    return out;
}

/// 按标识找区域 (不存在返回 nullptr)
const UiHitRegion* findRegion(const UiRenderResult& res, std::string_view id) {
    for (const auto& row : res.rows) {
        for (const auto& region : row.regions) {
            if (region.id == id) {
                return &region;
            }
        }
    }
    return nullptr;
}

/// 渲染组件一帧 (布局填充内部框)
void renderOnce(const ftxui::Component& comp, int w = 60, int h = 12) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(w), ftxui::Dimension::Fixed(h));
    ftxui::Render(screen, comp->Render());
}

} // namespace

TestResult testTuiUiItems() {
    g_tui_ui_items_passed = 0;
    g_tui_ui_items_failed = 0;

    // ---------------- 文本与样式 ----------------
    {
        auto res = renderJson(
            R"([{"kind":"Text","text":"hello"},{"kind":"Gap","size":40},
                                   {"kind":"Divider"}])",
            ctxFor(20)
        );
        auto text = renderToText(res);
        XX_TEST_EXPECT_TRUE(screenHas(text, "hello"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "─"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{4}); // 1 + 2 + 1
    }
    {
        // 窄宽度下长文本折行: 估算行数与真实布局一致
        std::string json = R"([{"kind":"Text","text":"0123456789abcdefghij"}])";
        auto        res  = renderJson(json.c_str(), ctxFor(8));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{3}); // 20 列 / 8 列 = 3 行
        XX_TEST_EXPECT_EQ(layoutLines(res, 8), 3);
    }
    {
        // Markdown / Diff 的行数按渲染出来的元素实测 (不再用另一套估算函数)
        const char* mdJson = R"([{"kind":"Markdown","text":"# 标题\n\n- 列表项 **加粗** 与 `code`\n\n```cpp\nint main() { return a_long_identifier_name + another_long_identifier_name; }\n```\n"}])";
        auto        mdRes  = renderJson(mdJson, ctxFor(20));
        XX_TEST_EXPECT_EQ(measuredLines(mdRes), static_cast<size_t>(layoutLines(mdRes, 20)));
        auto mdWide = renderJson(mdJson, ctxFor(80));
        XX_TEST_EXPECT_EQ(measuredLines(mdWide), static_cast<size_t>(layoutLines(mdWide, 80)));

        const char* diffJson
            = R"([{"kind":"agentxx.Diff","path":"a.txt","oldStr":"a\nb\nc","newStr":"a\nB\nc\nd"}])";
        auto diffRes = renderJson(diffJson, ctxFor(30));
        XX_TEST_EXPECT_EQ(
            measuredLines(diffRes),
            static_cast<size_t>(layoutLines(diffRes, 30))
        );
    }

    // ---------------- 未知 kind 的降级 ----------------
    {
        // 未知块有 fallback → 按说明文本渲染 (内容不静默消失)
        auto res = renderToText(renderJson(
            R"([{"kind":"UnknownX","fallback":"降级文本"},{"kind":"Canvas","fallback":"[图]"}])",
            ctxFor(40)
        ));
        XX_TEST_EXPECT_TRUE(screenHas(res, "降级文本"));
        XX_TEST_EXPECT_TRUE(screenHas(res, "[图]"));
        // 未知块没有 fallback → 跳过 (向前兼容, 且不使整份描述失效)
        auto skipped = renderToText(renderJson(R"([{"kind":"UnknownY"}])", ctxFor(40)));
        XX_TEST_EXPECT_TRUE(skipped.find("UnknownY") == std::string::npos);
    }

    // ---------------- 未知字段 / 高版本组件的向前兼容 ----------------
    {
        // 已知组件带未知字段: 忽略不认识的字段, 其余照常渲染 (新增字段不会让整条失效)
        auto res = renderToText(renderJson(
            R"([{"kind":"Text","text":"kept","futureField":{"a":1},"futureFlag":true}])",
            ctxFor(40)
        ));
        XX_TEST_EXPECT_TRUE(screenHas(res, "kept"));

        // 高版本才有的组件 (本端不认识): 走 fallback 文本, 未知字段一并忽略
        auto future = renderToText(renderJson(
            R"([{"kind":"TimelineV9","version":9,"nodes":[],"futureFlag":1,"fallback":"未来组件"}])",
            ctxFor(40)
        ));
        XX_TEST_EXPECT_TRUE(screenHas(future, "未来组件"));

        // 已知字段出现未知枚举取值: 退回默认取值, 不行渲染失败 (不崩溃)
        auto enumRes = renderToText(renderJson(
            R"([{"kind":"Table","columns":[{"title":"A","width":48,"align":"diagonal"}],"rows":[["x"]]}])",
            ctxFor(40)
        ));
        XX_TEST_EXPECT_TRUE(screenHas(enumRes, "A"));
        XX_TEST_EXPECT_TRUE(screenHas(enumRes, "x"));

        // 高版本组件混在已知组件中: 只降级自己, 兄弟组件不受影响
        auto mixed = renderToText(renderJson(
            R"([{"kind":"Text","text":"before"},{"kind":"SuperTree","fallback":"降级"},{"kind":"Text","text":"after"}])",
            ctxFor(40)
        ));
        XX_TEST_EXPECT_TRUE(screenHas(mixed, "before"));
        XX_TEST_EXPECT_TRUE(screenHas(mixed, "降级"));
        XX_TEST_EXPECT_TRUE(screenHas(mixed, "after"));
    }

    // ---------------- 语义色: 会话角色色由客户端定义追加 ----------------
    {
        // `tool` / `thinking` 这类角色色不在描述层的基础表里，由 agentxx 的客户端在
        // agent/schema/agentxx-ui-blocks.def.json 里定义并追加；解析时必须原样保留，
        // 否则渲染时按角色取不到主题色，会退成普通色。
        auto parsed = pluginxx::ui::parseBlocks(Json::parse(
            R"([{"kind":"Text","text":"工具","color":"tool"},
                {"kind":"Text","text":"思考","color":"THINKING"},
                {"kind":"Text","text":"未知","color":"nope"}])"
        ));
        XX_TEST_EXPECT_EQ(parsed.size(), size_t{3});
        for (size_t i = 0; i < parsed.size(); ++i) {
            XX_TEST_EXPECT_TRUE(
                parsed[i] != nullptr && parsed[i]->kind == pluginxx::ui::BlockKind::Text
            );
        }
        if (parsed.size() == 3) {
            const auto* first  = pluginxx::ui::as<pluginxx::ui::TextItem>(*parsed[0]);
            const auto* second = pluginxx::ui::as<pluginxx::ui::TextItem>(*parsed[1]);
            const auto* third  = pluginxx::ui::as<pluginxx::ui::TextItem>(*parsed[2]);
            XX_TEST_EXPECT_TRUE(first != nullptr && second != nullptr && third != nullptr);
            if (first != nullptr && second != nullptr && third != nullptr) {
                XX_TEST_EXPECT_EQ(first->color, std::string{"tool"});
                XX_TEST_EXPECT_EQ(second->color, std::string{"thinking"}); // 写法按定义统一
                XX_TEST_EXPECT_EQ(third->color, std::string{"normal"});    // 未知色退回默认
            }
        }

        // 渲染时按角色取主题色，与消息列表用的是同一套角色色
        auto       res    = renderJson(R"([{"kind":"Text","text":"工具行","color":"tool"}])", ctxFor(20));
        auto       screen = renderScreen(res, 20, 1);
        XX_TEST_EXPECT_TRUE(screen.CellAt(0, 0).foreground_color == theme().toolColor);
    }

    // ---------------- 渲染层不依赖运行期注册表 (空注册表也能出画面) ----------------
    {
        // UiRenderCtx 的注册表字段为空 (客户端插件未加载/加载失败) 时,
        // 文本/表格/控件等内置组件仍按描述渲染, 不因缺注册表整体失败
        UiRenderCtx bare = ctxFor(40);
        bare.registry    = nullptr;
        auto res         = renderJson(
            R"([{"kind":"Text","text":"bare"},{"kind":"Table","header":false,
                     "columns":[{"title":"A","width":48}],"rows":[["r1"]]}])",
            bare
        );
        auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "bare"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "r1"));
        // 自定义组件 (需要插件注册的 renderer) 在空注册表下降级为 fallback
        auto custom = renderToText(
            renderJson(
                R"([{"kind":"Custom","renderer":"plug.x","args":{},"fallback":"缺渲染器"}])",
                bare
            ),
            40
        );
        XX_TEST_EXPECT_TRUE(screenHas(custom, "缺渲染器"));
    }

    // ---------------- 表格 ----------------
    {
        auto res = renderJson(
            R"([
            {"kind":"Table","header":true,
             "columns":[{"title":"File","width":80},{"title":"Size","align":"end","width":48}],
             "rows":[["main.cpp","12.4K"],["a-very-long-file-name.cpp","1K"]]}
        ])",
            ctxFor(40)
        );
        auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "File"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "Size"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "main.cpp"));
        // 右对齐列: 数值前面有补白
        XX_TEST_EXPECT_TRUE(screenHas(text, "12.4K"));
        // 超宽单元格按列宽截断并加省略号
        XX_TEST_EXPECT_TRUE(screenHas(text, "…"));
        // 表头 + 分隔线 + 2 行 = 4 行
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{4});
        XX_TEST_EXPECT_EQ(layoutLines(res, 40), 4);
    }
    {
        // 单元格可点: 登记区域 (标识 = 动作 id, 参数原样带回)
        auto res = renderJson(
            R"([
            {"kind":"Table","header":false,
             "columns":[{"title":"A","width":48},{"title":"B","width":48}],
             "rows":[["x",{"text":"open",
                           "action":{"kind":"call","name":"open:file","args":{"line":12}}}]]}
        ])",
            ctxFor(40)
        );
        const auto* region = findRegion(res, "open:file");
        XX_TEST_EXPECT_TRUE(region != nullptr);
        if (region != nullptr) {
            XX_TEST_EXPECT_EQ(region->kind, UiHitRegionKind::Action);
            XX_TEST_EXPECT_EQ(region->x, 8); // 第一列 6 列 + 2 列间距
            // 无可伸缩列时剩余宽度归最后一列 (表格铺满可用宽度)
            XX_TEST_EXPECT_EQ(region->w, 32);
            XX_TEST_EXPECT_EQ(region->y, 0); // 无表头 → 第一行
            XX_TEST_EXPECT_TRUE(region->arg.find("12") != std::string::npos);
        }
    }

    // ---------------- 键值对与层级列表 ----------------
    {
        auto res = renderJson(
            R"([{"kind":"KV","pairs":[{"k":"Model","v":"gpt-x"},
                                                          {"k":"LongKey","v":"1"}]}])",
            ctxFor(40)
        );
        auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "Model"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "gpt-x"));
        // 键列按最长键补齐: 值列起始位置对齐
        XX_TEST_EXPECT_TRUE(screenHas(text, "LongKey : 1"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{2});
        XX_TEST_EXPECT_EQ(layoutLines(res, 40), 2);
    }
    {
        auto res = renderJson(
            R"([{"kind":"Tree","nodes":[
            {"label":"src","children":[{"label":"main.cpp","action":"open:main"},
                                       {"label":"io"}]}
        ]}])",
            ctxFor(40)
        );
        auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "src"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "├─ main.cpp"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "└─ io"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{3});
        XX_TEST_EXPECT_EQ(layoutLines(res, 40), 3);
        XX_TEST_EXPECT_TRUE(findRegion(res, "open:main") != nullptr);
    }
    {
        // 树: 主程序管理折叠 (提供折叠状态查询时, 有子节点的行可点击展开/收起)
        auto ctx             = ctxFor(40);
        ctx.collapseExpanded = [](const std::string& id, bool /*defaultValue*/) {
            // 节点键: 从根到该节点的兄弟下标路径 (如 "0/"、"0/1/")
            XX_TEST_EXPECT_TRUE(id == "0/" || id == "0/1/");
            return id != "0/"; // 收起 src, 展开其余
        };
        auto res = renderJson(
            R"([{"kind":"Tree","nodes":[
            {"label":"src","children":[{"label":"main.cpp"},{"label":"io","children":[
                {"label":"a.cpp"}]}]}
        ]}])",
            ctx
        );
        auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "+ src"));     // 收起标记
        XX_TEST_EXPECT_FALSE(screenHas(text, "main.cpp")); // 子树不渲染
        XX_TEST_EXPECT_FALSE(screenHas(text, "a.cpp"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{1});

        // 整行登记折叠区域 (键 = 节点下标路径; 点击切换展开状态)
        const auto* region = findRegion(res, "0/");
        XX_TEST_EXPECT_TRUE(region != nullptr);
        if (region != nullptr) {
            XX_TEST_EXPECT_EQ(region->kind, UiHitRegionKind::Collapse);
        }

        // 展开态: 子节点可见, 嵌套节点登记自己的路径键
        auto ctx2             = ctxFor(40);
        ctx2.collapseExpanded = [](const std::string&, bool) {
            return true;
        };
        auto res2 = renderJson(
            R"([{"kind":"Tree","nodes":[
            {"label":"src","children":[{"label":"main.cpp"},{"label":"io","children":[
                {"label":"a.cpp"}]}]}
        ]}])",
            ctx2
        );
        auto text2 = renderToText(res2, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text2, "- src"));
        XX_TEST_EXPECT_TRUE(screenHas(text2, "main.cpp"));
        XX_TEST_EXPECT_TRUE(screenHas(text2, "a.cpp"));
        XX_TEST_EXPECT_EQ(measuredLines(res2), size_t{4});
        XX_TEST_EXPECT_TRUE(findRegion(res2, "0/1/") != nullptr);

        // 无折叠状态查询时保持全展开 (行式前端/不关心折叠的调用方行为不变)
        auto res3 = renderJson(
            R"([{"kind":"Tree","nodes":[
            {"label":"src","children":[{"label":"main.cpp"}]}
        ]}])",
            ctxFor(40)
        );
        XX_TEST_EXPECT_TRUE(screenHas(renderToText(res3, 40), "main.cpp"));
        XX_TEST_EXPECT_FALSE(screenHas(renderToText(res3, 40), "-"));
    }

    // ---------------- 分组框 / 折叠 / 横排 ----------------
    {
        auto res = renderJson(
            R"([{"kind":"Block","title":"Index","variant":"card",
                                   "child":{"kind":"Text","text":"inner"}}])",
            ctxFor(30)
        );
        auto text = renderToText(res, 30);
        XX_TEST_EXPECT_TRUE(screenHas(text, "Index"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "inner"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{3}); // 上边框 + 1 行 + 下边框
        XX_TEST_EXPECT_EQ(layoutLines(res, 30), 3);
    }
    {
        // 折叠: 展开时提示符为 - 且含子项; 折叠时 + 且不含子项
        auto expanded = renderJson(
            R"([{"kind":"Collapse","id":"c1","title":"Stack","expanded":true,
                                        "child":{"kind":"Text","text":"detail"}}])",
            ctxFor(30)
        );
        auto expandedText = renderToText(expanded, 30);
        XX_TEST_EXPECT_TRUE(screenHas(expandedText, "- Stack"));
        XX_TEST_EXPECT_TRUE(screenHas(expandedText, "detail"));
        XX_TEST_EXPECT_EQ(measuredLines(expanded), size_t{2});
        XX_TEST_EXPECT_EQ(layoutLines(expanded, 30), 2);

        auto collapsed = renderJson(
            R"([{"kind":"Collapse","id":"c1","title":"Stack","expanded":false,
                                        "child":{"kind":"Text","text":"detail"}}])",
            ctxFor(30)
        );
        auto collapsedText = renderToText(collapsed, 30);
        XX_TEST_EXPECT_TRUE(screenHas(collapsedText, "+ Stack"));
        XX_TEST_EXPECT_FALSE(screenHas(collapsedText, "detail"));

        // 标题行登记折叠区域 (主程序据此切换展开状态)
        const auto* region = findRegion(expanded, "c1");
        XX_TEST_EXPECT_TRUE(region != nullptr);
        if (region != nullptr) {
            XX_TEST_EXPECT_EQ(region->kind, UiHitRegionKind::Collapse);
        }
    }
    {
        // 加载动画: 在跑时占一行, `active` 为假时什么都不画
        auto active = renderJson(R"([{"kind":"Spinner","active":true,"color":"accent"}])", ctxFor(20));
        XX_TEST_EXPECT_EQ(measuredLines(active), size_t{1});
        const std::string firstFrame = renderToText(active, 20);
        XX_TEST_EXPECT_TRUE(hasSpinnerFrame(firstFrame));

        // 取帧在绘制阶段: 同一个元素隔一帧再绘会换字 (元素被内容缓存复用时动画继续转;
        // 建元素时取帧的写法会一直停在第一帧)
        // 帧按时间推进: 有界轮询等它换帧, 不假定固定睡眠后正好换帧
        const auto  frameDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        std::string secondFrame;
        while (std::chrono::steady_clock::now() < frameDeadline) {
            secondFrame = renderToText(active, 20);
            if (secondFrame != firstFrame) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        XX_TEST_EXPECT_TRUE(hasSpinnerFrame(secondFrame));
        XX_TEST_EXPECT_TRUE(firstFrame != secondFrame);

        auto idle = renderJson(R"([{"kind":"Spinner","active":false}])", ctxFor(20));
        XX_TEST_EXPECT_EQ(measuredLines(idle), size_t{0});
    }
    {
        // 折叠分组在跑: 行首换成动画帧 (不再画 `+` / `-`), 展开状态仍按 `expanded` 走,
        // 标题仍可点 (动画帧后补一格空白, 标题列不变)
        auto loading = renderJson(
            R"([{"kind":"Collapse","id":"c1","title":"Stack","expanded":false,
                                    "loading":true,"child":{"kind":"Text","text":"detail"}}])",
            ctxFor(30)
        );
        auto loadingText = renderToText(loading, 30);
        XX_TEST_EXPECT_TRUE(hasSpinnerFrame(loadingText));
        XX_TEST_EXPECT_FALSE(screenHas(loadingText, "+ Stack"));
        XX_TEST_EXPECT_TRUE(screenHas(loadingText, "Stack"));
        XX_TEST_EXPECT_FALSE(screenHas(loadingText, "detail"));
        XX_TEST_EXPECT_TRUE(findRegion(loading, "c1") != nullptr);

        // 不跑时恢复成 `+`
        auto idle = renderJson(
            R"([{"kind":"Collapse","id":"c1","title":"Stack","expanded":false,
                                    "loading":false,"child":{"kind":"Text","text":"detail"}}])",
            ctxFor(30)
        );
        auto idleText = renderToText(idle, 30);
        XX_TEST_EXPECT_TRUE(screenHas(idleText, "+ Stack"));
        XX_TEST_EXPECT_FALSE(hasSpinnerFrame(idleText));
    }
    {
        // 折叠状态由主程序的回调决定 (描述里 expanded=true, 主程序返回 false)
        auto ctx             = ctxFor(30);
        ctx.collapseExpanded = [](const std::string&, bool) {
            return false;
        };
        auto res = renderJson(
            R"([{"kind":"Collapse","id":"c1","title":"Stack","expanded":true,
                                    "child":{"kind":"Text","text":"detail"}}])",
            ctx
        );
        auto text = renderToText(res, 30);
        XX_TEST_EXPECT_TRUE(screenHas(text, "+ Stack"));
        XX_TEST_EXPECT_FALSE(screenHas(text, "detail"));
    }
    {
        // 横排: 固定宽度列 + 自适应列, 同一行渲染
        auto res = renderJson(
            R"([{"kind":"Row","gap":8,"children":[
            {"kind":"SizedBox","width":32,"child":{"kind":"Text","text":"CPU"}},
            {"kind":"Text","text":"55%"}
        ]}])",
            ctxFor(20)
        );
        auto text = renderToText(res, 20);
        XX_TEST_EXPECT_TRUE(screenHas(text, "CPU"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "55%"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{1});
        // 同一行渲染: 首行同时含两列内容 (列宽不同也同行)
        const std::string firstLine = text.substr(0, text.find('\n'));
        XX_TEST_EXPECT_TRUE(screenHas(firstLine, "CPU"));
        XX_TEST_EXPECT_TRUE(screenHas(firstLine, "55%"));
    }
    {
        // 极窄宽度: 列宽收缩但不崩 (仍渲染出内容)
        auto res = renderJson(
            R"([{"kind":"Row","gap":8,"children":[
            {"kind":"Text","text":"abcdefghij"},{"kind":"Text","text":"klmnopqrst"}
        ]}])",
            ctxFor(6)
        );
        auto text = renderToText(res, 6);
        XX_TEST_EXPECT_TRUE(text.size() > 0);
        XX_TEST_EXPECT_GE(layoutLines(res, 6), 1);
    }
    {
        // 极宽宽度: 自适应列占满剩余宽度 (内容仍在)
        auto res = renderJson(
            R"([{"kind":"Row","children":[
            {"kind":"Text","text":"left"},{"kind":"Sparkline","data":[1,2,3]}
        ]}])",
            ctxFor(120)
        );
        auto text = renderToText(res, 120);
        XX_TEST_EXPECT_TRUE(screenHas(text, "left"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{1});
    }
    {
        // align: "stretch" 横向铺满: 无自适应列时剩余宽度均分给各列
        // 横向铺满用 Expanded 表达，按比例分剩余空间: 两列各一份 → 各 10 列 + 1 列间距
        auto res = renderJson(
            R"([{"kind":"Row","gap":8,"children":[
            {"kind":"Expanded","child":{"kind":"Text","text":"AA"}},
            {"kind":"Expanded","child":{"kind":"Text","text":"BB"}}
        ]}])",
            ctxFor(21)
        );
        auto text = renderToGrid(res, 21);
        XX_TEST_EXPECT_TRUE(screenHas(text, "AA"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "BB"));
        // 第一列占 10 列 + 1 列间距 → "BB" 从第 11 列 (0 基下标 11) 开始
        const auto firstLine = text.substr(0, text.find('\n'));
        XX_TEST_EXPECT_EQ(firstLine.find("BB"), size_t{11});
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{1});
    }
    {
        // 对照: 固定宽度列 (SizedBox) 不吃剩余空间, 第二列从固定宽度处开始
        auto res = renderJson(
            R"([{"kind":"Row","gap":8,"children":[
            {"kind":"SizedBox","width":32,"child":{"kind":"Text","text":"AA"}},
            {"kind":"SizedBox","width":32,"child":{"kind":"Text","text":"BB"}}
        ]}])",
            ctxFor(21)
        );
        auto       text      = renderToGrid(res, 21);
        const auto firstLine = text.substr(0, text.find('\n'));
        XX_TEST_EXPECT_EQ(firstLine.find("BB"), size_t{5});
    }

    // ---------------- 尺寸形态 / 对齐 / 自动列宽 ----------------
    {
        // percent 宽度: 基准是直接父容器本轮可分配的宽度 (40 列的一半 = 20 列)
        auto res = renderJson(
            R"([{"kind":"Row","gap":0,"children":[
            {"kind":"SizedBox","width":{"percent":50},"child":{"kind":"Text","text":"A"}},
            {"kind":"Text","text":"B"}
        ]}])",
            ctxFor(40)
        );
        const std::string grid = renderToGrid(res, 40);
        const auto        line = grid.substr(0, grid.find('\n'));
        XX_TEST_EXPECT_EQ(line.find("A"), size_t{0});
        XX_TEST_EXPECT_EQ(line.find("B"), size_t{20});
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{1});
        XX_TEST_EXPECT_EQ(layoutLines(res, 40), 1);
    }
    {
        // aspect: 终端按字符格比例近似 (rows = ceil(列数 × 格宽 / (比例 × 格高)))
        // 40u → 5 列; 比例 1 (正方形) → ceil(5×8 / (1×20)) = 2 行 (内容 1 行, 余下补空行)
        auto res = renderJson(
            R"([{"kind":"SizedBox","width":40,"aspect":1,
                                   "child":{"kind":"Text","text":"x"}}])",
            ctxFor(20)
        );
        XX_TEST_EXPECT_TRUE(screenHas(renderToText(res, 20), "x"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{2});
        XX_TEST_EXPECT_EQ(layoutLines(res, 20), 2);
    }
    {
        // Align: 没有命中区域时交给布局靠右 (文本落在最后一列)
        auto res = renderJson(
            R"([{"kind":"Align","align":"end","child":{"kind":"Text","text":"END"}}])",
            ctxFor(20)
        );
        const std::string grid = renderToGrid(res, 20);
        const auto        line = grid.substr(0, grid.find('\n'));
        XX_TEST_EXPECT_EQ(line.find("END"), size_t{17});
    }
    {
        // Row.main = spaceBetween: 末列内容靠右 (两端对齐)
        auto res = renderJson(
            R"([{"kind":"Row","main":"spaceBetween","children":[
            {"kind":"Text","text":"L"},{"kind":"Text","text":"R"}
        ]}])",
            ctxFor(20)
        );
        const std::string grid = renderToGrid(res, 20);
        const auto        line = grid.substr(0, grid.find('\n'));
        XX_TEST_EXPECT_EQ(line.find("L"), size_t{0});
        XX_TEST_EXPECT_EQ(line.find("R"), size_t{19});
    }
    {
        // Spacer: 纯占位 (按 flex 分剩余空间); 20 列时三列基础各 4 列,
        // 剩余 8 列按权重 1:1:1 分 → 6 / 6 / 8, 末列内容左对齐
        auto res = renderJson(
            R"([{"kind":"Row","gap":0,"children":[
            {"kind":"Text","text":"L"},
            {"kind":"Spacer","flex":1},
            {"kind":"Text","text":"R"}
        ]}])",
            ctxFor(20)
        );
        const std::string grid = renderToGrid(res, 20);
        const auto        line = grid.substr(0, grid.find('\n'));
        XX_TEST_EXPECT_EQ(line.find("L"), size_t{0});
        XX_TEST_EXPECT_EQ(line.find("R"), size_t{12});
    }
    {
        // 折叠嵌套: 内层收起只留标题; 折叠状态按各自的 id 查 (外层收起时内层不渲染)
        auto ctx             = ctxFor(30);
        ctx.collapseExpanded = [](const std::string& id, bool defaultValue) {
            (void)defaultValue;
            XX_TEST_EXPECT_TRUE(id == "outer" || id == "inner");
            return id == "outer"; // 外层展开、内层收起
        };
        auto res = renderJson(
            R"([{"kind":"Collapse","id":"outer","title":"外层","expanded":true,
                 "child":{"kind":"Column","gap":0,"children":[
                     {"kind":"Text","text":"外层内容"},
                     {"kind":"Collapse","id":"inner","title":"内层","expanded":true,
                      "child":{"kind":"Text","text":"内层内容"}}
                 ]}}])",
            ctx
        );
        auto text = renderToText(res, 30);
        XX_TEST_EXPECT_TRUE(screenHas(text, "- 外层"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "外层内容"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "+ 内层"));
        XX_TEST_EXPECT_FALSE(screenHas(text, "内层内容"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{3});
        XX_TEST_EXPECT_EQ(layoutLines(res, 30), 3);
        // 两层各自登记自己的折叠区域 (标识 = 各自的 id)
        XX_TEST_EXPECT_TRUE(findRegion(res, "outer") != nullptr);
        XX_TEST_EXPECT_TRUE(findRegion(res, "inner") != nullptr);

        // 外层收起: 内层随内容一起不渲染
        auto ctx2             = ctxFor(30);
        ctx2.collapseExpanded = [](const std::string&, bool) {
            return false;
        };
        auto res2 = renderJson(
            R"([{"kind":"Collapse","id":"outer","title":"外层","expanded":true,
                 "child":{"kind":"Column","gap":0,"children":[
                     {"kind":"Text","text":"外层内容"},
                     {"kind":"Collapse","id":"inner","title":"内层","expanded":true,
                      "child":{"kind":"Text","text":"内层内容"}}
                 ]}}])",
            ctx2
        );
        auto text2 = renderToText(res2, 30);
        XX_TEST_EXPECT_TRUE(screenHas(text2, "+ 外层"));
        XX_TEST_EXPECT_FALSE(screenHas(text2, "内层"));
        XX_TEST_EXPECT_EQ(measuredLines(res2), size_t{1});
        XX_TEST_EXPECT_TRUE(findRegion(res2, "outer") != nullptr);
        XX_TEST_EXPECT_TRUE(findRegion(res2, "inner") == nullptr);
    }
    {
        // 文本 + 按钮的隐式同行合并: 容器子项列表里也生效
        // (面板分组里「标题 + 按钮」就是这样写的, 不必包一层 Row)
        auto res = renderJson(
            R"([{"kind":"Collapse","id":"dev","title":"设备","expanded":true,
                 "child":{"kind":"Column","gap":0,"children":[
                     {"kind":"Text","text":"信息 "},
                     {"kind":"Button","label":"连接","action":"momoxx.connect:a"},
                     {"kind":"Text","text":"外设IO"}
                 ]}}])",
            ctxFor(30)
        );
        // 标题行 + 合并行 + 末尾文本 = 3 行 (按钮没有另起一行)
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{3});
        const std::string text = renderToText(res, 30);
        const auto        line1End = text.find('\n');
        const auto        line2End = text.find('\n', line1End + 1);
        const std::string row      = text.substr(line1End + 1, line2End - line1End - 1);
        const auto        infoAt   = row.find("信息");
        XX_TEST_EXPECT_TRUE(infoAt != std::string::npos);
        XX_TEST_EXPECT_TRUE(row.find("连接") != std::string::npos);

        // 按钮的命中区域紧跟文本之后: 文本起点 + "信息 " 的显示宽度
        const auto* button = findRegion(res, "momoxx.connect:a");
        XX_TEST_EXPECT_TRUE(button != nullptr);
        if (button != nullptr && infoAt != std::string::npos) {
            XX_TEST_EXPECT_EQ(button->x, static_cast<int>(infoAt) + 5);
        }
    }
    {
        // 自动列宽: 按内容比例分剩余空间 (内容长的列分得多), 末列占满剩余宽度
        auto res = renderJson(
            R"([{"kind":"Table","header":false,
                 "columns":[{},{}],
                 "rows":[[{"text":"A","action":"pick:a"},
                          {"text":"BBBBBBBBBB","action":"pick:b"}]]}])",
            ctxFor(40)
        );
        const auto* a = findRegion(res, "pick:a");
        const auto* b = findRegion(res, "pick:b");
        XX_TEST_EXPECT_TRUE(a != nullptr);
        XX_TEST_EXPECT_TRUE(b != nullptr);
        if (a != nullptr && b != nullptr) {
            XX_TEST_EXPECT_EQ(a->x, 0);
            XX_TEST_EXPECT_TRUE(b->w > a->w);       // 内容长的列更宽
            XX_TEST_EXPECT_EQ(a->w + b->w + 2, 40); // 两列 + 1 个列间距铺满可用宽度
        }
    }
    {
        // 固定宽度列 + 自动列: 固定列按声明宽度 (48u → 6 列), 自动列占满剩余宽度
        auto res = renderJson(
            R"([{"kind":"Table","header":false,
                 "columns":[{"title":"A","width":48},{"title":"B"}],
                 "rows":[["x",{"text":"y","action":"pick:auto"}]]}])",
            ctxFor(40)
        );
        const auto* region = findRegion(res, "pick:auto");
        XX_TEST_EXPECT_TRUE(region != nullptr);
        if (region != nullptr) {
            XX_TEST_EXPECT_EQ(region->x, 8);  // 6 列固定宽 + 2 列间距
            XX_TEST_EXPECT_EQ(region->w, 32); // 剩余宽度归自动列
        }
    }

    // ---------------- 图表 ----------------
    {
        auto res = renderJson(
            R"([{"kind":"Sparkline","data":[0,1,2,3,4],"color":"accent"}])",
            ctxFor(40)
        );
        auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "▁") || screenHas(text, "▂"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{1});
        XX_TEST_EXPECT_EQ(layoutLines(res, 40), 1);
    }
    {
        // 数据点多于宽度: 分桶聚合后仍只有一行
        std::string json = R"([{"kind":"Sparkline","data":[)";
        for (int i = 0; i < 200; ++i) {
            if (i > 0) {
                json += ",";
            }
            json += std::to_string(i % 10);
        }
        json      += R"(]}])";
        auto res   = renderJson(json.c_str(), ctxFor(30));
        auto text  = renderToText(res, 30);
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{1});
        XX_TEST_EXPECT_EQ(layoutLines(res, 30), 1);
        XX_TEST_EXPECT_TRUE(text.size() > 0);
    }
    {
        // 高度 2 的迷你趋势图: 两行
        auto res = renderJson(R"([{"kind":"Sparkline","data":[0,5,10],"height":2}])", ctxFor(30));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{2});
        XX_TEST_EXPECT_EQ(layoutLines(res, 30), 2);
    }
    {
        // 计量条: 标签 + 数值
        auto res = renderJson(
            R"([{"kind":"Progress","value":55,"total":100,
                                   "label":"CPU","unit":"%" }])",
            ctxFor(40)
        );
        auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "CPU"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "55%"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{1});
        XX_TEST_EXPECT_EQ(layoutLines(res, 40), 1);
    }

    // ---------------- 控件与提交行 ----------------
    {
        auto res = renderJson(
            R"([{"kind":"Control","id":"mode","control":"buttons",
                                    "label":"模式","options":[{"value":"fast","label":"Fast "},
                                                              {"value":"safe","label":"Safe"}]}])",
            ctxFor(40)
        );
        auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "模式"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "Fast"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "Safe"));
        // 未提供表单状态时按描述缺省值渲染 (静态形态, 不登记命中区域)
        XX_TEST_EXPECT_EQ(allRegions(res).size(), size_t{0});
    }
    {
        // 提供表单状态 → 登记控件区域 (子序号 = 候选值下标)
        auto ctx  = ctxFor(40);
        auto form = std::make_shared<agentxx::client::UiFormState>();
        ctx.form  = form.get();
        agentxx::client::UiRenderResult res;
        auto                            items = pluginxx::ui::parseBlocks(Json::parse(
            R"({"blocks":[{"kind":"Control","id":"mode","control":"buttons",
               "options":[{"value":"fast","label":"Fast"},{"value":"safe","label":"Safe"}]}]})"
        ));
        agentxx::client::initFormState(*form, items);
        agentxx::client::renderItems(items, ctx, res);

        const auto* region = findRegion(res, "mode");
        XX_TEST_EXPECT_TRUE(region != nullptr);
        if (region != nullptr) {
            XX_TEST_EXPECT_EQ(region->kind, UiHitRegionKind::Form);
            XX_TEST_EXPECT_EQ(region->sub, 0);
        }
        // 第二个候选项的区域在第一个之后 (坐标递增)
        int fastX = -1;
        int safeX = -1;
        for (const auto& row : res.rows) {
            for (const auto& r : row.regions) {
                if (r.sub == 0) {
                    fastX = r.x;
                } else if (r.sub == 1) {
                    safeX = r.x;
                }
            }
        }
        XX_TEST_EXPECT_TRUE(fastX >= 0);
        XX_TEST_EXPECT_TRUE(safeX > fastX);
    }
    {
        // 提交行: 登记 __submit / __cancel 两个区域
        auto ctx  = ctxFor(40);
        auto form = std::make_shared<agentxx::client::UiFormState>();
        ctx.form  = form.get();
        auto res  = renderJson(
            R"([{"kind":"Row","gap":8,"children":[
                 {"kind":"Button","label":"应用","variant":"normal","action":"__submit"},
                 {"kind":"Button","label":"取消","action":"__cancel"}]}])",
            ctx
        );
        const auto* submit = findRegion(res, "__submit");
        const auto* cancel = findRegion(res, "__cancel");
        XX_TEST_EXPECT_TRUE(submit != nullptr);
        XX_TEST_EXPECT_TRUE(cancel != nullptr);
        if (submit != nullptr && cancel != nullptr) {
            XX_TEST_EXPECT_EQ(submit->kind, UiHitRegionKind::FormSubmit);
            XX_TEST_EXPECT_TRUE(cancel->x > submit->x);
        }
        // 提交行的按钮是普通 Button; 命中类型由动作 id 决定 (域内约定 __submit/__cancel)。
        // 未提供表单状态时只是展示 (不登记命中区域)
        auto plain = renderJson(
            R"([{"kind":"Row","gap":8,"children":[
                 {"kind":"Button","label":"OK","action":"__submit"}]}])",
            ctxFor(40)
        );
        XX_TEST_EXPECT_EQ(allRegions(plain).size(), size_t{0});
    }
    {
        // 表单状态初始化后按状态渲染 (勾选态/选中项来自状态表)
        auto ctx   = ctxFor(40);
        auto form  = std::make_shared<agentxx::client::UiFormState>();
        ctx.form   = form.get();
        auto items = pluginxx::ui::parseBlocks(Json::parse(
            R"({"blocks":[{"kind":"Control","id":"opt","control":"select",
               "options":[{"value":"a","label":"A"},{"value":"b","label":"B"}]}]})"
        ));
        agentxx::client::initFormState(*form, items);
        form->ensure("opt").selected = 1; // 用户选中第二项

        agentxx::client::UiRenderResult res;
        agentxx::client::renderItems(items, ctx, res);
        auto text = renderToText(res, 40);
        // 选项列表: 选中项带指示符 + (反色底), 未选中项同宽占位
        XX_TEST_EXPECT_TRUE(screenHas(text, "+ B"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "  A"));
    }

    // ---------------- 输入类控件: 整行输入框 + help 作为占位文本 ----------------
    {
        auto ctx   = ctxFor(40);
        auto form  = std::make_shared<agentxx::client::UiFormState>();
        ctx.form   = form.get();
        auto items = pluginxx::ui::parseBlocks(Json::parse(
            R"({"blocks":[{"kind":"Control","id":"url","control":"text","label":"URL",
                "help":"如 https://api.example.com/v1"}]})"
        ));
        agentxx::client::initFormState(*form, items);

        agentxx::client::UiRenderResult res;
        agentxx::client::renderItems(items, ctx, res);

        // 空值: help 作为占位文本显示在输入框内 (不再单起一行说明)
        const auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "URL"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "如 https://api.example.com/v1"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{2}); // 标签行 + 输入框行

        // 命中区域整行可点 (w = 0 表示延伸到行右边界)
        const auto* region = findRegion(res, "url");
        XX_TEST_EXPECT_TRUE(region != nullptr);
        if (region != nullptr) {
            XX_TEST_EXPECT_EQ(region->kind, UiHitRegionKind::Form);
            XX_TEST_EXPECT_EQ(region->x, 0);
            XX_TEST_EXPECT_EQ(region->w, 0);
            XX_TEST_EXPECT_EQ(region->sub, 0);
            // 行内任意列 (含第 39 列 = 行右端) 都落在命中范围内
            XX_TEST_EXPECT_TRUE(region->contains(0, 0));
            XX_TEST_EXPECT_TRUE(region->contains(20, 0));
            XX_TEST_EXPECT_TRUE(region->contains(39, 0));
        }

        // 整行铺输入框底色 (第 2 行 = 输入框行, 第 0 列到最后一列都是底色)
        {
            auto screen   = renderScreen(res, 40, 4);
            bool bandFull = true;
            for (int x = 0; x < 40; ++x) {
                if (screen.CellAt(x, 1).background_color != theme().inputBgColor) {
                    bandFull = false;
                    break;
                }
            }
            XX_TEST_EXPECT_TRUE(bandFull);
            // 占位文本从第 1 列开始 (输入框左内边距 1 格)
            XX_TEST_EXPECT_EQ(screen.CellAt(0, 1).character, std::string{" "});
            XX_TEST_EXPECT_TRUE(screen.CellAt(1, 1).character != std::string{" "});
        }

        // 一输入则占位隐藏: 只显示值
        form->ensure("url").initialized = true;
        form->ensure("url").edited      = true;
        form->ensure("url").editText    = "https://x.example.com/v1";
        agentxx::client::UiRenderResult res2;
        agentxx::client::renderItems(items, ctx, res2);
        const auto text2 = renderToText(res2, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text2, "https://x.example.com/v1"));
        XX_TEST_EXPECT_FALSE(screenHas(text2, "如 https://api.example.com/v1"));
    }
    {
        // 数值控件: 整行 (两端步进按钮 + 值区域撑满中间); 值非空时不显示占位
        auto ctx   = ctxFor(40);
        auto form  = std::make_shared<agentxx::client::UiFormState>();
        ctx.form   = form.get();
        auto items = pluginxx::ui::parseBlocks(Json::parse(
            R"({"blocks":[{"kind":"Control","id":"num","control":"number","label":"Num",
                "integer":true,"value":5,"help":"范围 1 ~ 100"}]})"
        ));
        agentxx::client::initFormState(*form, items);

        agentxx::client::UiRenderResult res;
        agentxx::client::renderItems(items, ctx, res);
        const auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "[ - ]"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "[ + ]"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "5"));
        XX_TEST_EXPECT_FALSE(screenHas(text, "范围 1 ~ 100"));

        int minusX = -1;
        int plusX  = -1;
        int valueX = -1;
        int valueW = -1;
        for (const auto& r : allRegions(res)) {
            if (r.id != "num") {
                continue;
            }
            if (r.sub == 0) {
                minusX = r.x;
            } else if (r.sub == 1) {
                plusX = r.x;
            } else if (r.sub == 2) {
                valueX = r.x;
                valueW = r.w;
                // 值区域延伸到 "+" 之前: 行中间任意列可点, 但 "-" 按钮区域不属于它
                XX_TEST_EXPECT_TRUE(r.contains(20, 0));
                XX_TEST_EXPECT_FALSE(r.contains(0, 0));
            }
        }
        XX_TEST_EXPECT_EQ(minusX, 0);
        XX_TEST_EXPECT_TRUE(plusX > 0);
        XX_TEST_EXPECT_TRUE(valueX > minusX);
        XX_TEST_EXPECT_TRUE(valueX < plusX);
        XX_TEST_EXPECT_EQ(valueW, 0);

        // 底色: 中间输入框部分铺输入框底色, 两端步进按钮不带输入框底色
        // (步进按钮自身背景是半透明的按钮色, 会与所处背景混合, 故只断言"不是输入框底色")
        {
            auto screen = renderScreen(res, 40, 4);
            XX_TEST_EXPECT_TRUE(screen.CellAt(0, 1).background_color != theme().inputBgColor);
            XX_TEST_EXPECT_EQ(screen.CellAt(20, 1).background_color, theme().inputBgColor);
            XX_TEST_EXPECT_TRUE(screen.CellAt(39, 1).background_color != theme().inputBgColor);
        }
    }

    // ---------------- 文本 + 按钮合并行 ----------------
    {
        // 前缀 + 按钮写成相邻两项: 客户端把相邻的 Text + Button 合并到同一行,
        // 按钮紧跟在文本之后。若改用 Row 表达, 没声明 flex 的列会分走剩余宽度 ——
        // 按钮被推到行的右侧, 按钮底色被拉长到该列的右边缘 (planning 的 Graph 行如此)。
        // 按钮取 color=accent: 实色底, 便于按单元底色断言覆盖范围 (默认的 normal
        // 是半透明底, 混到默认底色上后分不出覆盖范围)
        auto res = renderJson(
            R"([{"kind":"Text","text":"|- "},{"kind":"Button","label":"Rebuild","color":"accent"}])",
            ctxFor(40)
        );
        auto text = renderToText(res, 40);
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{1});
        XX_TEST_EXPECT_TRUE(screenHas(text, "|- "));
        XX_TEST_EXPECT_TRUE(screenHas(text, "Rebuild"));
        // 按钮紧跟前缀 (前缀宽 3 列后就是按钮)
        XX_TEST_EXPECT_TRUE(screenHas(text, "|- [ Rebuild ]"));
        // 按钮底色只盖住按钮自身, 不铺到行尾
        auto       screen = renderScreen(res, 40, 1);
        const auto btnBg  = screen.CellAt(3, 0).background_color;  // 按钮首列 "["
        const auto tailBg = screen.CellAt(39, 0).background_color; // 行尾空白列
        XX_TEST_EXPECT_TRUE(btnBg != tailBg);
    }
    {
        // 无绑定时按钮不可点 (registry 为空 → 视为可点; 有 registry 且无绑定时不可点)
        agentxx::plugin::ClientUiRegistry reg;
        auto                              ctx = ctxFor(40);
        ctx.registry                          = &reg;
        ctx.plugin                            = "test_plugin";
        auto res = renderJson(R"([{"kind":"Button","label":"Go","action":"run"}])", ctx);
        XX_TEST_EXPECT_EQ(allRegions(res).size(), size_t{0});

        agentxx::plugin::ClientActionBinding binding;
        binding.targetId = "owner";
        binding.plugin   = "test_plugin";
        binding.cb       = [](const AgentxxUiActionContext*, void*) {};
        reg.actionBindings.push_back(binding);
        auto        bound  = renderJson(R"([{"kind":"Button","label":"Go","action":"run"}])", ctx);
        const auto* region = findRegion(bound, "run");
        XX_TEST_EXPECT_TRUE(region != nullptr);
        if (region != nullptr) {
            XX_TEST_EXPECT_EQ(region->plugin, std::string{"test_plugin"});
        }
    }

    // ---------------- 合并行元素的生命周期 (反射框归属) ----------------
    {
        // 合并行由 mergeTextButton 直接产出 UiRow (不过 renderItem), 接入点通常只搬走
        // Element (滚动容器子项/面板缓存), UiRow::box 随局部 UiRenderResult 析构。
        // 元素必须自持反射框: 否则滚动容器布局子项时写已释放的 Box —— 实测崩溃
        // (ASan heap-use-after-free, 16 字节写, 栈顶 ftxui::Reflect::SetBox ←
        //  layoutAndMeasure ← ListView::SetBox; Box 由 make_shared<ftxui::Box> 分配)。
        auto        items = std::make_shared<std::vector<ScrollItem>>();
        ftxui::Box* probe = nullptr;
        {
            UiRenderCtx ctx = ctxFor(40);
            auto        res = renderJson(
                R"([{"kind":"Text","text":"|- "},{"kind":"Button","label":"Rebuild","action":"rebuild"}])",
                ctx
            );
            XX_TEST_EXPECT_EQ(res.rows.size(), size_t{1});
            if (!res.rows.empty() && res.rows[0].box) {
                // 探针只记裸地址 (不持 shared_ptr, 否则 Box 不会释放, 复现不出问题)
                probe = res.rows[0].box.get();
            }
            ScrollItem si;
            si.element = std::move(res.rows[0].element); // 只搬元素: res 析构即释放 Box
            si.hits    = std::move(res.rows[0].regions);
            items->push_back(std::move(si));
        }
        XX_TEST_EXPECT_TRUE(probe != nullptr);

        // 滚动容器布局 (SetBox) + 绘制: 会写子项的反射框
        auto scroll = std::make_shared<Scrollable>([items]() {
            return *items;
        });
        auto screen
            = ftxui::Screen::Create(ftxui::Dimension::Fixed(40), ftxui::Dimension::Fixed(4));
        ftxui::Render(screen, scroll->Render());
        std::string text;
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 40; ++x) {
                text += screen.PixelAt(x, y).character;
            }
            text += '\n';
        }
        XX_TEST_EXPECT_TRUE(screenHas(text, "Rebuild"));
        // Box 由元素自持: 生成它的 UiRenderResult 已析构, 仍能读到布局后的实际区域
        // (未被布局时保持 kNoBox 空区域)
        XX_TEST_EXPECT_FALSE(probe->IsEmpty());
        XX_TEST_EXPECT_EQ(probe->x_min, 0);

        // 子项命中映射不受影响 (标识来自合并行搬走的区域)
        size_t index  = 0;
        int    localX = 0;
        int    localY = 0;
        XX_TEST_EXPECT_TRUE(scroll->hitTestItem(0, 0, index, localX, localY));
        XX_TEST_EXPECT_EQ(index, size_t{0});
    }

    // ---------------- 命中登记项的 Box 生命周期 ----------------
    {
        // 登记表每帧开头清空 (未重新登记的项不再参与命中), 但元素可能被缓存到下一帧
        // (消息列表的 banner 就是如此) —— 元素自持 Box, 清空后再次布局不写已释放内存
        agentxx::client::UiHitMap hits;
        auto                      element = hits.add(ftxui::text("Retry"), std::string{"retry"});
        element->ComputeRequirement();
        element->SetBox(ftxui::Box{0, 10, 0, 0});
        const ftxui::Box* probe = nullptr;
        if (const auto hit = hits.findRegion(0, 0); hit.entry != nullptr) {
            // 探针只记裸地址 (不持 shared_ptr): 登记清空后 Box 仅由元素持有
            probe = hit.entry->box.get();
        }
        XX_TEST_EXPECT_TRUE(probe != nullptr);

        hits.beginFrame(); // 清空登记 (Box 若只由表持有, 此处即释放)
        XX_TEST_EXPECT_TRUE(hits.find(0, 0) == nullptr);
        element->SetBox(ftxui::Box{0, 20, 1, 1}); // 再次布局: 写反射框
        XX_TEST_EXPECT_EQ(probe->y_min, 1);
        XX_TEST_EXPECT_EQ(probe->x_max, 20);
    }

    // ---------------- 滚动容器命中映射 ----------------
    {
        // 20 个单行子项, 每项一个可命中区域 (标识 = item-N)
        auto items = std::make_shared<std::vector<ScrollItem>>();
        for (int i = 0; i < 20; ++i) {
            auto           item = pluginxx::ui::build::text("row-" + std::to_string(i));
            UiRenderCtx    ctx  = ctxFor(20);
            UiRenderResult res;
            agentxx::client::renderItem(item, ctx, res);

            ScrollItem si;
            si.element = std::move(res.rows[0].element);
            si.hits.push_back(UiHitRegion{
                .id   = "item-" + std::to_string(i),
                .x    = 0,
                .y    = 0,
                .w    = 0,
                .h    = 1,
                .kind = UiHitRegionKind::Action,
            });
            items->push_back(std::move(si));
        }
        auto scroll = std::make_shared<Scrollable>([items]() {
            return *items;
        });
        scroll->setStickToBottom(false);
        renderOnce(scroll, 30, 6);

        // 首帧: 顶部可见, 第一项命中
        size_t index  = 0;
        int    localX = 0;
        int    localY = 0;
        XX_TEST_EXPECT_TRUE(scroll->hitTestItem(1, 0, index, localX, localY));
        XX_TEST_EXPECT_EQ(index, size_t{0});
        XX_TEST_EXPECT_EQ(localY, 0);

        // 滚轮向下滚动 3 行后, 命中映射到当前可见子项
        ftxui::Event wheelDown = ftxui::Event::Mouse("", [] {
            ftxui::Mouse m;
            m.button = ftxui::Mouse::WheelDown;
            m.motion = ftxui::Mouse::Pressed;
            m.x      = 1;
            m.y      = 1;
            return m;
        }());
        for (int i = 0; i < 3; ++i) {
            scroll->OnEvent(wheelDown);
        }
        renderOnce(scroll, 30, 6);
        XX_TEST_EXPECT_EQ(scroll->scrollOffset(), 3);
        XX_TEST_EXPECT_TRUE(scroll->hitTestItem(1, 0, index, localX, localY));
        XX_TEST_EXPECT_EQ(index, size_t{3}); // 顶行现在是第 4 项

        // 视口外(下方)子项不参与命中: y 超出视口返回 false
        XX_TEST_EXPECT_FALSE(scroll->hitTestItem(1, 99, index, localX, localY));
        // 被裁剪到视口上方的子项: 局部 y 按子项顶边换算 (第 3 项顶边在视口上方 1 行)
        XX_TEST_EXPECT_TRUE(scroll->hitTestItem(1, 0, index, localX, localY));
    }

    // ---------------- 列表块 (ListViewBase / ListView) ----------------
    {
        // 列表布局: 一行一项 (标记 + 标题 + 副标题 + 右侧文字), 选中项带标记
        auto res = renderJson(
            R"([{"kind":"ListViewBase","variant":"plain",
                 "items":[
                   {"id":"weekly","title":"每周新歌","subtitle":"每周一更新",
                    "trailing":"12 首","action":"open:weekly"},
                   {"id":"fav","title":"我的收藏","trailing":"38 首","selected":true}
                 ]}])",
            ctxFor(40)
        );
        // 断言文本是否出现用 renderToText (renderToGrid 会把宽字符的第二格补成空格,
        // 汉字串中间会多出空格, 子串匹配不上)
        const auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "每周新歌"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "每周一更新"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "12 首"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "▸ 我的收藏")); // 选中标记
        // 右侧文字靠右: 首行末列就是该项 trailing 的末字 (40 - 2 = 38 列起 "首")
        {
            auto screen = renderScreen(res, 40, 4);
            XX_TEST_EXPECT_EQ(screen.CellAt(38, 0).character, std::string{"首"});
            XX_TEST_EXPECT_EQ(screen.CellAt(37, 0).character, std::string{" "});
        }
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{2});
        XX_TEST_EXPECT_EQ(layoutLines(res, 40), 2);
        // 项动作: 标识来自 action, 参数补 index / itemId; 没动作的项不登记区域
        const auto* region = findRegion(res, "open:weekly");
        XX_TEST_EXPECT_TRUE(region != nullptr);
        if (region != nullptr) {
            XX_TEST_EXPECT_EQ(region->kind, UiHitRegionKind::Action);
            XX_TEST_EXPECT_EQ(region->w, 0); // 整行可点
            XX_TEST_EXPECT_TRUE(region->arg.find("\"itemId\":\"weekly\"") != std::string::npos);
            XX_TEST_EXPECT_TRUE(region->arg.find("\"index\":0") != std::string::npos);
        }
        XX_TEST_EXPECT_EQ(allRegions(res).size(), size_t{1});
    }
    {
        // 网格布局 + 工具条/菜单/动作按钮: 格子按格宽横向排开, 按钮在列表上下成行
        std::string json = R"([{"kind":"ListView","layout":"grid","variant":"plain",
             "showCount":true,
             "menu":[{"title":"全部刷新","action":"refreshAll"}],
             "editAction":"beginEdit","addAction":"addItem",
             "items":[)";
        for (int i = 0; i < 8; ++i) {
            if (i > 0) {
                json += ",";
            }
            json += "{\"title\":\"item" + std::to_string(i) + "\",\"action\":\"open\"}";
        }
        json += "]}]";

        auto       res     = renderJson(json.c_str(), ctxFor(48));
        const auto regions = allRegions(res);
        // 8 项 + 菜单 1 个 + 动作按钮 2 个
        XX_TEST_EXPECT_EQ(regions.size(), size_t{11});
        // 行序: 菜单按钮 (y=0) / 计数行 (y=1) / 3 行格子 (y=2..4) / 动作按钮 (y=5)
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{6});
        XX_TEST_EXPECT_EQ(layoutLines(res, 48), 6);
        if (regions.size() == 11) {
            XX_TEST_EXPECT_EQ(regions[0].id, std::string{"refreshAll"});
            XX_TEST_EXPECT_EQ(regions[0].y, 0);
            // 每行 3 格, 格宽 16 列 (48 / 3)
            XX_TEST_EXPECT_EQ(regions[1].id, std::string{"open"});
            XX_TEST_EXPECT_EQ(regions[1].x, 0);
            XX_TEST_EXPECT_EQ(regions[1].y, 2);
            XX_TEST_EXPECT_EQ(regions[1].w, 16);
            XX_TEST_EXPECT_EQ(regions[2].x, 16);
            XX_TEST_EXPECT_EQ(regions[3].x, 32);
            XX_TEST_EXPECT_EQ(regions[4].y, 3); // 第二行格子
            XX_TEST_EXPECT_EQ(regions[9].id, std::string{"beginEdit"});
            XX_TEST_EXPECT_EQ(regions[9].y, 5);
            XX_TEST_EXPECT_EQ(regions[10].id, std::string{"addItem"});
            XX_TEST_EXPECT_EQ(regions[10].y, 5);
        }
        const auto text = renderToText(res, 48);
        XX_TEST_EXPECT_TRUE(screenHas(text, "全部刷新"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "item0"));
        XX_TEST_EXPECT_TRUE(screenHas(text, agentxx::client::trf("ui.listCount", size_t{8})));
        XX_TEST_EXPECT_TRUE(screenHas(text, agentxx::client::tr("ui.edit")));
        XX_TEST_EXPECT_TRUE(screenHas(text, agentxx::client::tr("ui.add")));
    }
    {
        // 选中项的每项菜单 (终端没有右键): 展开成缩进的一排按钮, 参数带该项 itemId
        auto res = renderJson(
            R"([{"kind":"ListView","layout":"list","variant":"plain","itemAction":"open",
                 "itemMenu":[{"title":"重命名","action":"rename"}],
                 "items":[{"id":"a","title":"A","selected":true},
                          {"id":"b","title":"B"}]}])",
            ctxFor(40)
        );
        const auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "重命名"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{3}); // 项 A + 菜单行 + 项 B
        const auto* rename = findRegion(res, "rename");
        XX_TEST_EXPECT_TRUE(rename != nullptr);
        if (rename != nullptr) {
            XX_TEST_EXPECT_EQ(rename->x, 2); // 与该项标题对齐的缩进
            XX_TEST_EXPECT_EQ(rename->y, 1); // 在选中项 A 的下一行
            XX_TEST_EXPECT_TRUE(rename->arg.find("\"itemId\":\"a\"") != std::string::npos);
        }
        size_t openCount = 0;
        for (const auto& region : allRegions(res)) {
            if (region.id == "open") {
                ++openCount;
            }
        }
        XX_TEST_EXPECT_EQ(openCount, size_t{2}); // 两项都走列表的 itemAction
    }
    {
        // 空列表: 插件给的 emptyText 优先, 没给用本端文案
        auto res = renderJson(
            R"([{"kind":"ListViewBase","variant":"plain","items":[],
                 "emptyText":"还没有订阅"}])",
            ctxFor(40)
        );
        XX_TEST_EXPECT_TRUE(screenHas(renderToText(res, 40), "还没有订阅"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{1});

        auto fallback = renderJson(
            R"([{"kind":"ListViewBase","variant":"plain","items":[]}])",
            ctxFor(40)
        );
        XX_TEST_EXPECT_TRUE(
            screenHas(renderToText(fallback, 40), agentxx::client::tr("ui.listEmpty"))
        );
    }
    {
        // height 限高: 超出时截断并补一行 "还有 N 项" (需预留一行放提示)
        std::string json = R"([{"kind":"ListViewBase","layout":"list","variant":"plain",
             "height":100,"items":[)";
        for (int i = 0; i < 8; ++i) {
            if (i > 0) {
                json += ",";
            }
            json += "{\"title\":\"row" + std::to_string(i) + "\"}";
        }
        json += "]}]";

        auto res = renderJson(json.c_str(), ctxFor(40));
        // 100u = 5 行 (每格 20u): 4 项 + 一行 "还有 4 项"
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{5});
        XX_TEST_EXPECT_EQ(layoutLines(res, 40), 5);
        const auto text = renderToText(res, 40);
        XX_TEST_EXPECT_TRUE(screenHas(text, "row3"));
        XX_TEST_EXPECT_FALSE(screenHas(text, "row4"));
        XX_TEST_EXPECT_TRUE(screenHas(text, agentxx::client::trf("ui.listMore", size_t{4})));
    }

    {
        // 卡片形态 + 内边距: 边框占 1 行/1 列, 命中区域随内容偏移 (与 Block 一致)
        auto res = renderJson(
            R"([{"kind":"ListViewBase","variant":"card",
                 "padding":{"horizontal":8,"vertical":4},
                 "items":[{"title":"only","action":"pick"}]}])",
            ctxFor(30)
        );
        const auto text = renderToText(res, 30);
        XX_TEST_EXPECT_TRUE(screenHas(text, "┌")); // 卡片边框
        XX_TEST_EXPECT_TRUE(screenHas(text, "only"));
        // 边框 1 行/1 列 + 左内边距 1 列 (8u); 纵向 4u 换算成 0 行
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{3});
        const auto* region = findRegion(res, "pick");
        XX_TEST_EXPECT_TRUE(region != nullptr);
        if (region != nullptr) {
            XX_TEST_EXPECT_EQ(region->x, 2);
            XX_TEST_EXPECT_EQ(region->y, 1);
        }
    }

    {
        // 头部/尾部里的块也按本端能力适配 (库的 adapt 只下探 children):
        // Image → alt 文本, 而不是当成渲染不了的块被跳过
        auto res = renderJson(
            R"([{"kind":"ListViewBase","variant":"plain","items":[],
                 "header":[{"kind":"Image","src":"cover.png","alt":"封面"}],
                 "footer":[{"kind":"Text","text":"尾部"}]}])",
            ctxFor(30)
        );
        const auto text = renderToText(res, 30);
        XX_TEST_EXPECT_TRUE(screenHas(text, "封面"));
        XX_TEST_EXPECT_TRUE(screenHas(text, "尾部"));
    }

    // ---------------- 密码控件 (打码显示, 不回显明文) ----------------
    {
        auto ctx   = ctxFor(40);
        auto form  = std::make_shared<agentxx::client::UiFormState>();
        ctx.form   = form.get();
        auto items = pluginxx::ui::parseBlocks(Json::parse(
            R"({"blocks":[{"kind":"Control","id":"pwd","control":"password",
                "label":"密码","help":"请输入密码"}]})"
        ));
        agentxx::client::initFormState(*form, items);

        // 空值: help 作为输入框内的占位文本 (与文本控件一致), 不单起一行
        agentxx::client::UiRenderResult res;
        agentxx::client::renderItems(items, ctx, res);
        XX_TEST_EXPECT_TRUE(screenHas(renderToText(res, 40), "请输入密码"));
        XX_TEST_EXPECT_EQ(measuredLines(res), size_t{2}); // 标签行 + 输入框行
        const auto* region = findRegion(res, "pwd");
        XX_TEST_EXPECT_TRUE(region != nullptr);
        if (region != nullptr) {
            XX_TEST_EXPECT_EQ(region->kind, UiHitRegionKind::Form);
            XX_TEST_EXPECT_EQ(region->w, 0); // 整行可点
        }

        // 有值时: 只显示打码圆点, 不出现明文
        form->ensure("pwd").initialized = true;
        form->ensure("pwd").edited      = true;
        form->ensure("pwd").editText    = "s3cret";
        agentxx::client::UiRenderResult res2;
        agentxx::client::renderItems(items, ctx, res2);
        const auto grid = renderToGrid(res2, 40, 4);
        XX_TEST_EXPECT_FALSE(screenHas(grid, "s3cret"));
        XX_TEST_EXPECT_TRUE(screenHas(grid, "••••••"));

        // 键盘输入照常作用于输入框; 提交值回传明文 (插件需要真值)
        XX_TEST_EXPECT_EQ(
            agentxx::client::handleFormControlHit(items, *form, "pwd", 0, ctx),
            agentxx::client::UiFormAction::Changed
        );
        XX_TEST_EXPECT_EQ(form->focusedId, std::string{"pwd"});
        XX_TEST_EXPECT_TRUE(
            agentxx::client::handleFormKeyInput(items, *form, ftxui::Event::Character('x'))
        );
        XX_TEST_EXPECT_TRUE(agentxx::client::handleFormKeyInput(items, *form, ftxui::Event::Backspace)
        );
        XX_TEST_EXPECT_TRUE(agentxx::client::handleFormKeyInput(items, *form, ftxui::Event::Character('y'))
        );
        XX_TEST_EXPECT_EQ(form->ensure("pwd").editText, std::string{"s3crety"});
        auto values = agentxx::client::formValues(items, *form);
        XX_TEST_EXPECT_EQ(values["values"].value("pwd", std::string{}), std::string{"s3crety"});
    }

    // ---------------- 面积型分隔线 (面性弹窗) ----------------
    {
        auto ctx           = ctxFor(20);
        ctx.separatorStyle = agentxx::client::UiSeparatorStyle::Block;
        auto res           = renderJson(R"([{"kind":"Divider"}])", ctx);
        auto text          = renderToText(res, 20);
        XX_TEST_EXPECT_FALSE(screenHas(text, "─")); // 面性风格不画横线
    }

    // ---------------- 插件内容渲染缓存 ----------------
    {
        agentxx::client::UiContentCache cache;
        const auto*                  doc = cache.find("panel");
        XX_TEST_EXPECT_TRUE(doc == nullptr); // 还没渲染过

        int builds = 0;
        auto build = [&](agentxx::client::UiContentRender& out) {
            ++builds;
            agentxx::client::UiRenderResult res;
            agentxx::client::renderItems(
                pluginxx::ui::parseBlocks(Json::parse(R"([{"kind":"Text","text":"cached"}])")),
                ctxFor(20),
                res
            );
            for (auto& row : res.rows) {
                agentxx::client::ScrollItem item;
                item.element = std::move(row.element);
                item.hits    = std::move(row.regions);
                out.items.push_back(std::move(item));
            }
        };

        agentxx::client::UiContentKey key;
        key.rev             = 1;
        key.width           = 20;
        key.registryVersion = 1;

        // 首次 + 相同输入: 只重建一次, 元素指针不变 (滚动容器的高度缓存因此有效)
        const auto& first = cache.get("panel", key, build);
        XX_TEST_EXPECT_EQ(builds, 1);
        XX_TEST_EXPECT_EQ(first.items.size(), size_t{1});
        const auto* firstElement = first.items.empty() ? nullptr : first.items[0].element.get();
        const auto& again        = cache.get("panel", key, build);
        XX_TEST_EXPECT_EQ(builds, 1);
        XX_TEST_EXPECT_TRUE(!again.items.empty() && again.items[0].element.get() == firstElement);
        XX_TEST_EXPECT_EQ(cache.buildCount("panel"), uint64_t{1});

        // 任一输入变化: 重建一次 (内容版本 / 宽度 / 表单版本 / 界面版本 / 注册表版本 /
        // 归属局部版本 / 文档版本)
        auto changed = key;
        changed.rev  = 2;
        cache.get("panel", changed, build);
        XX_TEST_EXPECT_EQ(builds, 2);
        changed          = key;
        changed.width    = 30;
        cache.get("panel", changed, build);
        XX_TEST_EXPECT_EQ(builds, 3);
        changed               = key;
        changed.formVersion   = 1;
        cache.get("panel", changed, build);
        XX_TEST_EXPECT_EQ(builds, 4);
        changed             = key;
        changed.uiVersion   = 1;
        cache.get("panel", changed, build);
        XX_TEST_EXPECT_EQ(builds, 5);
        changed                 = key;
        changed.registryVersion = 2;
        cache.get("panel", changed, build);
        XX_TEST_EXPECT_EQ(builds, 6);
        changed              = key;
        changed.ownerVersion = 1;
        cache.get("panel", changed, build);
        XX_TEST_EXPECT_EQ(builds, 7);
        changed                 = key;
        changed.documentVersion = 1;
        cache.get("panel", changed, build);
        XX_TEST_EXPECT_EQ(builds, 8);

        // 另一份内容各自缓存 (互不影响)
        int otherBuilds = 0;
        cache.get("info", key, [&](agentxx::client::UiContentRender&) {
            ++otherBuilds;
        });
        XX_TEST_EXPECT_EQ(otherBuilds, 1);
        XX_TEST_EXPECT_EQ(cache.get("panel", key, build).items.size(), size_t{1});
        XX_TEST_EXPECT_EQ(builds, 9); // 回到初始键 -> 重建一次
        XX_TEST_EXPECT_EQ(otherBuilds, 1);
        XX_TEST_EXPECT_EQ(cache.buildCount("info"), uint64_t{1});

        // rebuilt 标志: 命中为 false, 重建为 true
        bool rebuilt = true;
        cache.get("panel", key, build, &rebuilt);
        XX_TEST_EXPECT_FALSE(rebuilt);
        cache.get("panel", changed, build, &rebuilt);
        XX_TEST_EXPECT_TRUE(rebuilt);
        XX_TEST_EXPECT_EQ(builds, 10);
        const auto& afterChange = cache.find("panel");
        XX_TEST_EXPECT_TRUE(afterChange != nullptr);

        // 内容消失: 丢弃缓存
        cache.erase("panel");
        XX_TEST_EXPECT_TRUE(cache.find("panel") == nullptr);
        XX_TEST_EXPECT_EQ(cache.buildCount("panel"), uint64_t{0});
        cache.get("panel", key, build);
        XX_TEST_EXPECT_EQ(builds, 11);
    }

    // ---------------- 每帧值: 绘制前求值 ----------------
    {
        // `tween` 按时间推进、`repeat: loop` 循环回起点 (时间由调用方给，不依赖真实时钟)
        agentxx::client::UiValueRuntime rt;
        auto items = pluginxx::ui::parseBlocks(Json::parse(
            R"([{"kind":"Progress","value":{"kind":"tween","durationMs":1000,
                 "from":0,"to":100,"repeat":"loop"}}])"
        ));
        XX_TEST_EXPECT_EQ(items.size(), size_t{1});
        XX_TEST_EXPECT_EQ(items[0]->valueNodes.size(), size_t{1});
        const auto progressValue = [&]() {
            const auto* progress = pluginxx::ui::as<pluginxx::ui::ProgressItem>(*items[0]);
            return progress == nullptr ? -1.0 : progress->value;
        };
        rt.applyFrame(items, 0);
        XX_TEST_EXPECT_EQ(progressValue(), 0.0);
        rt.applyFrame(items, 500);
        XX_TEST_EXPECT_TRUE(std::abs(progressValue() - 50.0) < 0.5);
        rt.applyFrame(items, 1000);
        XX_TEST_EXPECT_EQ(progressValue(), 0.0);
    }
    {
        // 每帧值写在子块里也算; 开关按 0 / 1 处理
        agentxx::client::UiValueRuntime rt;
        auto items = pluginxx::ui::parseBlocks(Json::parse(
            R"([{"kind":"Column","children":[
                 {"kind":"Text","text":"隐藏","visible":{"kind":"const","value":0}}]}])"
        ));
        XX_TEST_EXPECT_EQ(items[0]->children.size(), size_t{1});
        XX_TEST_EXPECT_TRUE(items[0]->children[0]->visible); // 未求值前按声明的默认值
        rt.applyFrame(items, 0);
        XX_TEST_EXPECT_TRUE(!items[0]->children[0]->visible);
    }
    {
        // `smooth` 按帧间隔追目标: 目标走了一半时输出在起点与目标之间
        agentxx::client::UiValueRuntime rt;
        auto items = pluginxx::ui::parseBlocks(Json::parse(
            R"([{"kind":"Progress","value":{"kind":"smooth","ms":100,
                 "of":{"kind":"tween","durationMs":1000,"from":0,"to":100}}}])"
        ));
        const auto smoothValue = [&]() {
            const auto* progress = pluginxx::ui::as<pluginxx::ui::ProgressItem>(*items[0]);
            return progress == nullptr ? -1.0 : progress->value;
        };
        rt.applyFrame(items, 0);
        XX_TEST_EXPECT_EQ(smoothValue(), 0.0);
        rt.applyFrame(items, 500);
        XX_TEST_EXPECT_TRUE(smoothValue() > 0.0);
        XX_TEST_EXPECT_TRUE(smoothValue() < 50.0);
    }
    {
        // 文本节点把 `TextValue::rawJson` 的原文换成算出的值: 画面上不能出现节点原文
        auto text = renderToText(renderJson(
            R"([{"kind":"Text","text":{"kind":"const","value":"节点文本"}}])", ctxFor(40)
        ));
        XX_TEST_EXPECT_TRUE(screenHas(text, "节点文本"));
        XX_TEST_EXPECT_TRUE(!screenHas(text, "\"kind\""));
    }
    {
        // 非法节点: 告警一次，文本位置不把节点原文画出来，其余块照常
        auto text = renderToText(renderJson(
            R"([{"kind":"Text","text":{"kind":"smooth"}},{"kind":"Text","text":"after"}])",
            ctxFor(40)
        ));
        XX_TEST_EXPECT_TRUE(screenHas(text, "after"));
        XX_TEST_EXPECT_TRUE(!screenHas(text, "smooth"));
    }

    return TestResult{g_tui_ui_items_passed, g_tui_ui_items_failed};
}

} // namespace test
} // namespace agentxx
