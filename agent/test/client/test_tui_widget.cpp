// TUI 交互框架测试 (离屏渲染 + 直接驱动 OnEvent)
//
// 覆盖场景:
// - 命中登记表: 帧首清空 / 渲染时登记 / 未布局项不命中 / 登记顺序优先
// - 声明式条目列表: 选中项维护 (按 id 跨重建保持)、键盘导航 (跳过不可用项)、
//   Enter 激活、鼠标点击命中 (置选中并激活)、分组标题行 (不可点击, 不占下标)
// - 隐藏按钮不占点击区域: [ @︎ ] 按钮隐藏后, 其在上一帧的屏幕位置不再可点
#include "agentxx-test/client/test_tui_widget.h"

#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx-client/io/tui/components/input_bar.h"
#include "agentxx-client/io/tui/components/status_bar.h"
#include "agentxx-client/io/tui/framework/tui_context.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/framework/tui_state.h"
#include "agentxx-client/io/tui/framework/ui_action_list.h"
#include "agentxx-client/io/tui/framework/ui_hit.h"
#include "agentxx-client/io/tui/tui_theme.h"
#include "ftxui/component/component.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/component/mouse.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/dom/selection.hpp"
#include "ftxui/screen/screen.hpp"
#include <memory>
#include <string>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_tui_widget_passed = 0;
int g_tui_widget_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_tui_widget_passed
#define XX_TEST_FAILED g_tui_widget_failed

namespace agentxx {
namespace test {

using namespace agentxx::client;

namespace {

using agentxx::client::kNoBox;
using agentxx::client::UiActionItem;
using agentxx::client::UiActionList;
using agentxx::client::UiActionStyle;
using agentxx::client::UiHitInfo;
using agentxx::client::UiHitMap;

/// 构造鼠标数据 (左键释放 = 一次点击完成)
ftxui::Mouse leftClickMouse(int x, int y) {
    ftxui::Mouse m;
    m.button = ftxui::Mouse::Left;
    m.motion = ftxui::Mouse::Released;
    m.x      = x;
    m.y      = y;
    return m;
}

/// 构造鼠标事件 (左键释放 = 一次点击完成)
ftxui::Event leftClickAt(int x, int y) {
    return ftxui::Event::Mouse("", leftClickMouse(x, y));
}

/// 渲染一帧: 返回最近一次布局后的命中表内容 (登记表按引用传入)
void renderOnce(const ftxui::Component& comp, int w = 60, int h = 12) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(w), ftxui::Dimension::Fixed(h));
    ftxui::Render(screen, comp->Render());
}

/// 取屏幕上某块矩形区域内的可见文字 (逐格拼接; 宽字符占位格为空串)
std::string screenTextIn(const ftxui::Screen& screen, const ftxui::Box& box) {
    std::string out;
    for (int y = box.y_min; y <= box.y_max; ++y) {
        for (int x = box.x_min; x <= box.x_max; ++x) {
            if (x < 0 || y < 0 || x >= screen.dimx() || y >= screen.dimy()) {
                continue;
            }
            out += screen.PixelAt(x, y).character;
        }
    }
    return out;
}

/// 渲染元素一帧 (无组件包装)
void renderElement(const ftxui::Element& el, int w = 60, int h = 12) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(w), ftxui::Dimension::Fixed(h));
    ftxui::Render(screen, el);
}

/// 渲染 [UiActionList] 一帧 (返回屏幕文本, 便于断言高亮/文本)
std::string renderActionList(
    const UiActionList&  list,
    UiHitMap&            hits,
    const UiActionStyle& style,
    int                  w = 40,
    int                  h = 12
) {
    hits.beginFrame();
    auto el     = list.render(hits, style);
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(w), ftxui::Dimension::Fixed(h));
    ftxui::Render(screen, el);
    return screen.ToString();
}

/// 命中表中指定 id 的屏幕区域 (不存在返回空区域)
ftxui::Box boxOf(const UiHitMap& hits, std::string_view id) {
    for (const auto& entry : hits.entries()) {
        if (entry.payload.id == id) {
            return *entry.box;
        }
    }
    return kNoBox;
}

/// 取命中表中指定 id 的屏幕中心点 (便于模拟点击)
bool centerOf(const UiHitMap& hits, std::string_view id, int& x, int& y) {
    const auto box = boxOf(hits, id);
    if (box.IsEmpty()) {
        return false;
    }
    x = (box.x_min + box.x_max) / 2;
    y = (box.y_min + box.y_max) / 2;
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// UiHitRegistry
// ---------------------------------------------------------------------------

void test_hit_registry_frame_reset() {
    UiHitMap hits;

    // 帧首 (未登记): 任意坐标都不命中
    hits.beginFrame();
    XX_TEST_EXPECT_TRUE(hits.empty());
    XX_TEST_EXPECT_TRUE(hits.find(3, 3) == nullptr);
    XX_TEST_EXPECT_TRUE(hits.findClick(leftClickMouse(3, 3)) == nullptr);

    // 登记并布局: 命中框为元素区域
    hits.beginFrame();
    auto el = hits.add(ftxui::text("AAAA"), "a", std::string{});
    renderElement(el);
    XX_TEST_EXPECT_EQ(hits.size(), size_t{1});
    XX_TEST_EXPECT_TRUE(!boxOf(hits, "a").IsEmpty());

    // 下一帧帧首清空: 上一帧的登记不再命中 (未重新登记 = 不占区域)
    hits.beginFrame();
    XX_TEST_EXPECT_TRUE(hits.empty());
    XX_TEST_EXPECT_TRUE(hits.find(0, 0) == nullptr);
}

void test_hit_registry_unrendered_item_never_hits() {
    UiHitMap hits;
    hits.beginFrame();

    // 只登记不渲染 (元素被丢弃): Box 保持空区域, 不参与命中
    // (这是"未显示的按钮占该区域"问题的根因 —— 登记表用帧首清空 + 空 Box 占位)
    (void)hits.add(ftxui::text("hidden"), "hidden", std::string{});
    XX_TEST_EXPECT_TRUE(hits.size() == 1);
    XX_TEST_EXPECT_TRUE(hits.find(5, 0) == nullptr);
    XX_TEST_EXPECT_TRUE(boxOf(hits, "hidden").IsEmpty());
    XX_TEST_EXPECT_TRUE(hits.findClick(leftClickMouse(0, 0)) == nullptr);

    // 对照: 默认构造的 ftxui::Box 含 (0,0), 因此"无命中区域"必须用空区域表达,
    // 否则屏幕左上角会被当成命中 (回归防护)
    XX_TEST_EXPECT_TRUE(ftxui::Box{}.Contain(0, 0));
    XX_TEST_EXPECT_FALSE(kNoBox.Contain(0, 0));
}

void test_hit_registry_click_and_order() {
    UiHitMap hits;
    hits.beginFrame();

    // 内外两个区域: 内层先登记 => 重叠区域命中内层 (按登记顺序取首个匹配)
    auto inner = hits.add(ftxui::text("IN"), "inner", std::string{});
    auto outer = hits.add(ftxui::text("OUTER"), "outer", std::string{});
    renderElement(ftxui::vbox({std::move(inner), std::move(outer)}) | ftxui::border);

    int x = 0;
    int y = 0;
    XX_TEST_EXPECT_TRUE(centerOf(hits, "inner", x, y));
    const auto* hit = hits.findClick(leftClickMouse(x, y));
    XX_TEST_EXPECT_TRUE(hit != nullptr);
    if (hit != nullptr) {
        XX_TEST_EXPECT_EQ(hit->payload.id, std::string("inner"));
    }

    // 非左键 / 非释放动作不算点击
    XX_TEST_EXPECT_TRUE(
        hits.findClick(ftxui::Mouse{
            .button = ftxui::Mouse::Right,
            .motion = ftxui::Mouse::Released,
            .x      = x,
            .y      = y,
        })
        == nullptr
    );
    XX_TEST_EXPECT_TRUE(
        hits.findClick(ftxui::Mouse{
            .button = ftxui::Mouse::Left,
            .motion = ftxui::Mouse::Pressed,
            .x      = x,
            .y      = y,
        })
        == nullptr
    );
    XX_TEST_EXPECT_TRUE(hits.find(x, y) != nullptr); // 坐标查询仍可用 (拖拽等场景)
}

// ---------------------------------------------------------------------------
// UiActionList
// ---------------------------------------------------------------------------

namespace {

/// 条目样式 (测试统一取暗色主题按钮配色)
UiActionStyle testStyle() {
    return UiActionStyle::fromTheme(TUITheme::darkTheme());
}

/// 构造 3 项条目表 ("A"/"B"(禁用)/"C"), 激活记录到 activateList
std::vector<UiActionItem> makeActions(std::vector<std::string>& activateList) {
    auto record = [&activateList](const char* id) -> std::function<void()> {
        return [&activateList, id] {
            activateList.push_back(id);
        };
    };
    return {
        UiActionItem{.id = "a", .label = "A", .onActivate = record("a")},
        UiActionItem{.id = "b", .label = "B", .enabled = false, .onActivate = record("b")},
        UiActionItem{.id = "c", .label = "C", .onActivate = record("c")},
    };
}

} // namespace

void test_action_list_selection_keeps_by_id() {
    UiActionList             list;
    UiHitMap                 hits;
    std::vector<std::string> activated;

    list.setItems(makeActions(activated));
    XX_TEST_EXPECT_EQ(list.size(), size_t{3});
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 0);

    // 键盘下移跳过不可用项: 0 -> 2 (第 1 项 disabled 被跳过)
    XX_TEST_EXPECT_TRUE(list.onKeyEvent(ftxui::Event::ArrowDown));
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 2);
    // 已在末尾: 保持不动
    XX_TEST_EXPECT_TRUE(list.onKeyEvent(ftxui::Event::ArrowDown));
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 2);
    // Home/End (落到首个/末个可用项)
    XX_TEST_EXPECT_TRUE(list.onKeyEvent(ftxui::Event::Home));
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 0);
    XX_TEST_EXPECT_TRUE(list.onKeyEvent(ftxui::Event::End));
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 2);

    // 条目表重建 (顺序变化): 选中项按 id 保持
    std::vector<UiActionItem> reordered;
    for (auto& item : makeActions(activated)) {
        reordered.push_back(item);
    }
    std::reverse(reordered.begin(), reordered.end()); // C, B, A
    list.setItems(std::move(reordered));
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 0); // "c" 现在在第 0 项

    // 选中项消失: 下标限制到有效范围
    list.setItems({
        UiActionItem{.id = "x", .label = "X"},
    });
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 0);
}

void test_action_list_keyboard_activate() {
    UiActionList             list;
    UiHitMap                 hits;
    std::vector<std::string> activated;

    list.setItems(makeActions(activated));

    // Enter 激活选中项 (第 0 项)
    XX_TEST_EXPECT_TRUE(list.onKeyEvent(ftxui::Event::Return));
    XX_TEST_EXPECT_EQ(activated.size(), size_t{1});
    XX_TEST_EXPECT_EQ(activated[0], std::string("a"));

    // 移到末项后 Enter
    list.setSelectedIndex(2);
    XX_TEST_EXPECT_TRUE(list.onKeyEvent(ftxui::Event::Return));
    XX_TEST_EXPECT_EQ(activated.size(), size_t{2});
    XX_TEST_EXPECT_EQ(activated[1], std::string("c"));

    // 不可用项: activateIndex 直接调用不触发回调
    XX_TEST_EXPECT_FALSE(list.activateIndex(1));

    // 未处理的键 (Esc) 由调用方处理
    XX_TEST_EXPECT_FALSE(list.onKeyEvent(ftxui::Event::Escape));

    // 空列表: Enter 不崩溃且无可激活项
    UiActionList empty;
    empty.setItems({});
    XX_TEST_EXPECT_EQ(empty.selectedIndex(), -1);
    XX_TEST_EXPECT_TRUE(empty.onKeyEvent(ftxui::Event::Return));
    XX_TEST_EXPECT_FALSE(empty.activateIndex(0));
}

void test_action_list_mouse_click() {
    UiActionList             list;
    UiHitMap                 hits;
    UiActionStyle            style = testStyle();
    std::vector<std::string> activated;

    list.setItems(makeActions(activated));
    const std::string screen = renderActionList(list, hits, style);
    XX_TEST_EXPECT_TRUE(screen.find("A") != std::string::npos);
    XX_TEST_EXPECT_TRUE(screen.find("C") != std::string::npos);

    // 点击第 2 项 ("C"): 置选中 + 激活
    int x = 0;
    int y = 0;
    XX_TEST_EXPECT_TRUE(centerOf(hits, "c", x, y));
    XX_TEST_EXPECT_TRUE(list.onMouseEvent(leftClickMouse(x, y), hits));
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 2);
    XX_TEST_EXPECT_EQ(activated.size(), size_t{1});
    XX_TEST_EXPECT_EQ(activated[0], std::string("c"));

    // 点击不可用项 ("B"): 不激活 (选中项也不改)
    XX_TEST_EXPECT_TRUE(centerOf(hits, "b", x, y));
    XX_TEST_EXPECT_FALSE(list.onMouseEvent(leftClickMouse(x, y), hits));
    XX_TEST_EXPECT_EQ(activated.size(), size_t{1});
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 2);

    // 未命中任何条目: 不处理 (调用方仍可处理该点击)
    XX_TEST_EXPECT_FALSE(list.onMouseEvent(leftClickMouse(999, 999), hits));

    // 选中项整行高亮: 重新渲染后选中行 (C 在第 2 行) 覆盖整行背景色
    hits.beginFrame();
    auto el    = list.render(hits, style);
    auto probe = ftxui::Screen::Create(ftxui::Dimension::Fixed(30), ftxui::Dimension::Fixed(6));
    ftxui::Render(probe, el);
    XX_TEST_EXPECT_EQ(probe.CellAt(0, 2).background_color, style.selectedBg);
    XX_TEST_EXPECT_EQ(probe.CellAt(probe.dimx() - 1, 2).background_color, style.selectedBg);
    // 未选中行不着色 (保持父级背景而不是选中色)
    XX_TEST_EXPECT_TRUE(probe.CellAt(0, 0).background_color != style.selectedBg);
}

void test_action_list_selection_changed_callback() {
    UiActionList     list;
    std::vector<int> changes;

    list.setItems({
        UiActionItem{.id = "a", .label = "A"},
        UiActionItem{.id = "b", .label = "B"},
    });
    list.onSelectionChanged([&](int index) {
        changes.push_back(index);
    });

    list.onKeyEvent(ftxui::Event::ArrowDown);
    XX_TEST_EXPECT_EQ(changes.size(), size_t{1});
    XX_TEST_EXPECT_EQ(changes[0], 1);

    // 已在末尾 (无移动): 不重复通知
    list.onKeyEvent(ftxui::Event::ArrowDown);
    XX_TEST_EXPECT_EQ(changes.size(), size_t{1});

    // 点击命中即选中: 选中项变化同样通知
    UiHitMap hits;
    hits.beginFrame();
    auto el = list.render(hits, testStyle());
    renderElement(el, 30, 6);
    int x = 0;
    int y = 0;
    XX_TEST_EXPECT_TRUE(centerOf(hits, "a", x, y));
    list.onMouseEvent(leftClickMouse(x, y), hits);
    XX_TEST_EXPECT_EQ(changes.size(), size_t{2});
    XX_TEST_EXPECT_EQ(changes[1], 0);
}

/// 条目分组: 分组标题独占一行 (不占条目下标), 不可点击, 组间留白
void test_action_list_group_headers() {
    UiActionList             list;
    UiHitMap                 hits;
    std::vector<std::string> activated;

    auto record = [&activated](const char* id) -> std::function<void()> {
        return [&activated, id] {
            activated.push_back(id);
        };
    };
    list.setItems({
        UiActionItem{.id = "a", .label = "A", .group = "G1", .onActivate = record("a")},
        UiActionItem{.id = "b", .label = "B", .group = "G1", .onActivate = record("b")},
        UiActionItem{.id = "c", .label = "C", .group = "G2", .onActivate = record("c")},
        UiActionItem{.id = "d", .label = "D", .onActivate = record("d")},
    });

    const std::string screen = renderActionList(list, hits, testStyle(), 30, 10);
    // 每个分组标题只出现一次 (同组的多行条目共用一行标题)
    XX_TEST_EXPECT_TRUE(screen.find("G1") != std::string::npos);
    XX_TEST_EXPECT_TRUE(screen.find("G2") != std::string::npos);
    const size_t first = screen.find("G1");
    XX_TEST_EXPECT_EQ(screen.find("G1", first + 1), std::string::npos);

    // 标题行不登记命中: 点标题行不激活任何条目, 选中项也不变
    const ftxui::Box boxA = boxOf(hits, "a");
    XX_TEST_EXPECT_FALSE(boxA.IsEmpty());
    if (!boxA.IsEmpty()) {
        const int titleX = boxA.x_min;     // 标题行与条目同行起点
        const int titleY = boxA.y_min - 1; // 条目上一行即标题行
        XX_TEST_EXPECT_TRUE(hits.findClick(leftClickMouse(titleX, titleY)) == nullptr);
        XX_TEST_EXPECT_FALSE(list.onMouseEvent(leftClickMouse(titleX, titleY), hits)); // 未处理
        XX_TEST_EXPECT_EQ(list.selectedIndex(), 0);
        XX_TEST_EXPECT_TRUE(activated.empty());
    }

    // 键盘导航仍在条目之间移动: 标题行不占下标 (0 -> 1 -> 2 -> 3)
    XX_TEST_EXPECT_TRUE(list.onKeyEvent(ftxui::Event::ArrowDown));
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 1);
    XX_TEST_EXPECT_TRUE(list.onKeyEvent(ftxui::Event::ArrowDown));
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 2);
    XX_TEST_EXPECT_TRUE(list.onKeyEvent(ftxui::Event::ArrowDown));
    XX_TEST_EXPECT_EQ(list.selectedIndex(), 3);
    XX_TEST_EXPECT_TRUE(list.onKeyEvent(ftxui::Event::Return));
    XX_TEST_EXPECT_EQ(activated.size(), size_t{1});
    XX_TEST_EXPECT_EQ(activated[0], std::string("d"));
}

// ---------------------------------------------------------------------------
// 组件级: 隐藏的按钮不再占点击区域
// ---------------------------------------------------------------------------

void test_hidden_button_not_clickable() {
    TUISharedState sharedState;
    TUITheme       theme = TUITheme::darkTheme();
    TUICtx         ctx;
    ctx.state          = &sharedState;
    ctx.frameState     = sharedState.readSnapshot();
    ctx.postRedraw     = [] {};
    ctx.theme          = &theme;
    ctx.sessionId      = "s";
    ctx.viewportWidth  = 60;
    ctx.viewportHeight = 20;

    bool opened        = false;
    bool attachAllowed = true;

    InputComponent::Config cfg;
    cfg.canAttach = [&] {
        return attachAllowed;
    };
    cfg.onOpenAttachPicker = [&] {
        opened = true;
    };
    auto comp = std::make_shared<InputComponent>(ctx, std::move(cfg));

    // 1. 支持多模态: [ @︎ ] 按钮渲染并登记命中; 记录其屏幕位置
    renderOnce(comp);
    const ftxui::Box visibleBox = comp->attachButtonBox();
    XX_TEST_EXPECT_TRUE(!visibleBox.IsEmpty());
    int clickX = 0;
    int clickY = 0;
    XX_TEST_EXPECT_TRUE(!visibleBox.IsEmpty());
    clickX = (visibleBox.x_min + visibleBox.x_max) / 2;
    clickY = (visibleBox.y_min + visibleBox.y_max) / 2;

    comp->OnEvent(leftClickAt(clickX, clickY));
    XX_TEST_EXPECT_TRUE(opened);

    // 2. 模型不再支持多模态: 按钮不渲染 -> 命中框为空区域, 原位置点击无响应
    opened        = false;
    attachAllowed = false;
    renderOnce(comp);
    XX_TEST_EXPECT_TRUE(comp->attachButtonBox().IsEmpty());
    comp->OnEvent(leftClickAt(clickX, clickY));
    XX_TEST_EXPECT_FALSE(opened);

    // 3. 再次支持多模态: 按钮恢复可点 (帧首清空 + 重新登记)
    attachAllowed = true;
    renderOnce(comp);
    XX_TEST_EXPECT_TRUE(!comp->attachButtonBox().IsEmpty());
    const ftxui::Box restored = comp->attachButtonBox();
    comp->OnEvent(
        leftClickAt((restored.x_min + restored.x_max) / 2, (restored.y_min + restored.y_max) / 2)
    );
    XX_TEST_EXPECT_TRUE(opened);
}

/// 一条测试用状态栏内容 (短名 + 位置 + 内容)
struct TestStatusContent {
    std::string id;              ///< 短名 (声明项与内容同名)
    int         align = 0;       ///< 0=左 1=右
    int         order = 0;       ///< 组内排序
    std::string json;            ///< 描述层 JSON (parsed=true) 或一行文本 (parsed=false)
    bool        parsed = false;  ///< true: json 已是描述层 JSON
};

/// 造一份只含状态栏内容的声明式界面快照 (与管理器推快照的形状一致)
///
/// 状态栏项就是 `status` 插槽上的一份内容: 有富片段时内容是一行横排块,
/// 否则是一行 Text 块。这里按这两种形状造数据, 驱动渲染路径。
std::shared_ptr<agentxx::plugin::ClientUiSnapshot> makeStatusSnapshot(
    const std::vector<TestStatusContent>& items
) {
    auto snap = std::make_shared<agentxx::plugin::ClientUiSnapshot>();
    for (const auto& item : items) {
        auto entry      = std::make_shared<agentxx::plugin::ClientUiEntryView>();
        entry->plugin   = "test_plugin";
        entry->id       = "plugin.test_plugin." + item.id;
        entry->shortId  = item.id;
        entry->type     = std::string{agentxx::plugin::kClientUiSlotStatus};
        utilxx_base::Json data;
        data["align"]   = item.align;
        data["order"]   = item.order;
        entry->dataJson = data.dump();
        snap->entries.push_back(std::move(entry));

        auto content       = std::make_shared<agentxx::plugin::ClientUiContentView>();
        content->plugin    = "test_plugin";
        content->fullId    = "plugin.test_plugin." + item.id;
        content->id        = item.id;
        content->slot      = std::string{agentxx::plugin::kClientUiSlotStatus};
        content->hasResult = true;
        utilxx_base::Json parsed;
        if (item.parsed) {
            parsed = utilxx_base::Json::parse(item.json);
        } else {
            utilxx_base::Json block;
            block["kind"] = "Text";
            block["text"] = item.json;
            utilxx_base::Json doc;
            doc["blocks"] = utilxx_base::Json::array({block});
            parsed = std::move(doc);
        }
        // 快照里的文档已解析好（与快照构建走同一条路：parseBlocks）
        auto document       = std::make_shared<pluginxx::ui::Document>();
        document->blocks    = pluginxx::ui::parseBlocks(parsed);
        content->document   = document;
        content->json       = parsed.dump();
        snap->contents.push_back(std::move(content));
    }
    return snap;
}

void test_status_bar_click_actions() {
    TUISharedState sharedState;
    TUITheme       theme = TUITheme::darkTheme();
    TUICtx         ctx;
    ctx.state          = &sharedState;
    ctx.frameState     = sharedState.readSnapshot();
    ctx.postRedraw     = [] {};
    ctx.theme          = &theme;
    ctx.sessionId      = "s";
    ctx.viewportWidth  = 80;
    ctx.viewportHeight = 20;

    int  modelClicks    = 0;
    int  sessionClicks  = 0;
    int  settingsClicks = 0;
    auto comp           = std::make_shared<StatusBarComponent>(
        ctx,
        StatusBarComponent::Config{
                      .onModelClick =
                [&] {
                    ++modelClicks;
                },
                      .onSessionsClick =
                [&] {
                    ++sessionClicks;
                },
                      .onSettingsClick =
                [&] {
                    ++settingsClicks;
                },
        }
    );

    renderOnce(comp, 80, 3);

    // 三个可点区域均登记命中
    const ftxui::Box modelBox    = comp->hitBox(StatusBarComponent::kModelHitId);
    const ftxui::Box sessionsBox = comp->hitBox(StatusBarComponent::kSessionsHitId);
    const ftxui::Box settingsBox = comp->hitBox(StatusBarComponent::kSettingsHitId);
    XX_TEST_EXPECT_TRUE(!modelBox.IsEmpty());
    XX_TEST_EXPECT_TRUE(!sessionsBox.IsEmpty());
    XX_TEST_EXPECT_TRUE(!settingsBox.IsEmpty());

    // 快捷键提示须与实际按键绑定一致 (F3 = 会话选择弹窗, F4 = 设置弹窗,
    // 见 agent_tui.cpp 的全局快捷键处理), 且会话按钮排在设置左侧
    {
        auto screen
            = ftxui::Screen::Create(ftxui::Dimension::Fixed(80), ftxui::Dimension::Fixed(3));
        ftxui::Render(screen, comp->Render());
        XX_TEST_EXPECT_TRUE(screenTextIn(screen, sessionsBox).find("[F3]") != std::string::npos);
        XX_TEST_EXPECT_TRUE(screenTextIn(screen, settingsBox).find("[F4]") != std::string::npos);
        XX_TEST_EXPECT_TRUE(sessionsBox.x_min < settingsBox.x_min);
    }

    const auto click = [&](const ftxui::Box& box) {
        comp->OnEvent(leftClickAt((box.x_min + box.x_max) / 2, (box.y_min + box.y_max) / 2));
    };
    click(modelBox);
    click(sessionsBox);
    click(settingsBox);
    XX_TEST_EXPECT_EQ(modelClicks, 1);
    XX_TEST_EXPECT_EQ(sessionClicks, 1);
    XX_TEST_EXPECT_EQ(settingsClicks, 1);

    // ---- 插件状态栏项的内容渲染 (segments / sparkline / meter 对应的块树) ----
    // 富片段写在一行横排块里 (插件自己拼, 管理器不再改写内容)
    const std::string richJson = R"({"blocks":[{"kind":"Row","gap":8,"children":[)"
                                 R"({"kind":"Text","text":"CPU","color":"hint"},)"
                                 R"({"kind":"Text","text":"55%","color":"accent"},)"
                                 R"({"kind":"Sparkline","data":[1,3,2,5,4],)"
                                 R"("color":"accent","height":1},)"
                                 R"({"kind":"Progress","value":55,"total":100,"width":8,"unit":"%"})"
                                 R"(]}]})";
    {
        std::vector<TestStatusContent> contents;
        contents.push_back(TestStatusContent{"test_plugin.rich", 0, 0, richJson, true});
        contents.push_back(TestStatusContent{"test_plugin.plain", 1, 0, "plain-item", false});
        ctx.frameState->uiContent = makeStatusSnapshot(contents);

        auto screen
            = ftxui::Screen::Create(ftxui::Dimension::Fixed(100), ftxui::Dimension::Fixed(3));
        ftxui::Render(screen, comp->Render());
        const std::string text = screenTextIn(screen, ftxui::Box{0, 99, 0, 2});
        XX_TEST_EXPECT_TRUE(text.find("CPU") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("55%") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("plain-item") != std::string::npos);
        // 富片段一项都用不上时管理器才退回文本: 这里的内容只有一块横排, 没有降级文本
        XX_TEST_EXPECT_TRUE(text.find("降级文本") == std::string::npos);
    }
    {
        // 无富片段时按纯文本渲染 (被管理器改写成一行 Text 块)
        std::vector<TestStatusContent> contents;
        contents.push_back(TestStatusContent{"test_plugin.text", 0, 0, "text-only", false});
        ctx.frameState->uiContent = makeStatusSnapshot(contents);

        auto screen
            = ftxui::Screen::Create(ftxui::Dimension::Fixed(100), ftxui::Dimension::Fixed(3));
        ftxui::Render(screen, comp->Render());
        XX_TEST_EXPECT_TRUE(
            screenTextIn(screen, ftxui::Box{0, 99, 0, 2}).find("text-only") != std::string::npos
        );
    }

    // 键盘事件不被状态栏处理 (由外层集中处理 F2/F3/F4)
    XX_TEST_EXPECT_FALSE(comp->OnEvent(ftxui::Event::F2));
    // 未命中任何区域的鼠标事件同样不处理 (交给其它组件)
    XX_TEST_EXPECT_FALSE(comp->OnEvent(leftClickAt(0, 0)));
}

// ---------------------------------------------------------------------------
// 接入点: 插件面板 / Info 段落 (真实注册路径 → 共享组件层渲染)
// ---------------------------------------------------------------------------

/// 测试用 UI 适配器 (只声明必要能力)
class WidgetTestUiAdapter : public agentxx::plugin::PluginUiAdapter {
public:

    agentxx::plugin::InterfaceSet supportedInterfaces() const override {
        namespace pi = agentxx::plugin::plugin_interfaces;
        return {
            std::string{pi::ClientUi},
            std::string{pi::ClientComponents},
            std::string{pi::ClientLayout},
        };
    }
};

/// 测试用管理器 (暴露 createInstance 构造伪实例)
class WidgetTestManager : public agentxx::plugin::ClientPluginManager {
public:

    using ClientPluginManager::ClientPluginManager;
    using ClientPluginManager::createInstance;
};

/// 把滚动子项渲染到屏幕并逐格读取 (未写入的格补空格, 保证列位置可比对)
std::string renderScrollItems(const std::vector<ScrollItem>& rows, int w, int h) {
    ftxui::Elements els;
    for (const auto& row : rows) {
        if (row.element) {
            els.push_back(row.element);
        }
    }
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(w), ftxui::Dimension::Fixed(h));
    ftxui::Render(screen, ftxui::vbox(std::move(els)));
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

/// 把滚动子项渲染到屏幕 (保留格子的前景色, 供颜色断言)
ftxui::Screen renderScrollItemsScreen(const std::vector<ScrollItem>& rows, int w, int h) {
    ftxui::Elements els;
    for (const auto& row : rows) {
        if (row.element) {
            els.push_back(row.element);
        }
    }
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(w), ftxui::Dimension::Fixed(h));
    ftxui::Render(screen, ftxui::vbox(std::move(els)));
    return screen;
}

/// 屏幕里包含 sub 的第一行的行号 (-1 = 没找到)
int screenRowOf(const ftxui::Screen& screen, std::string_view sub) {
    for (int y = 0; y < screen.dimy(); ++y) {
        std::string row;
        for (int x = 0; x < screen.dimx(); ++x) {
            const std::string& ch = screen.PixelAt(x, y).character;
            row                  += ch.empty() ? std::string{" "} : ch;
        }
        if (row.find(sub) != std::string::npos) {
            return y;
        }
    }
    return -1;
}

namespace {

/// 用例要交出的文档 (生成函数读它; 同一份文档也直接推给主程序)
const char* g_probeDoc = nullptr;

/// 生成函数: 回 [g_probeDoc] 那一份 (用例只验证渲染, 不算内容)
void PLUGINXX_CALL probeDocGenerate(
    const PluginxxHost* /*host*/,
    const PluginxxStringView* /*ctx_json*/,
    void* /*user_data*/,
    const PluginxxOperatorNotify* notify,
    PluginxxString* /*error_out*/
) {
    if (!notify || !notify->done) {
        return;
    }
    std::string payload = std::string{"{\"json\":"} + (g_probeDoc ? g_probeDoc : "{}") + "}";
    const PluginxxStringView view{payload.data(), payload.size()};
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &view);
}

/// 注册一份界面内容并推一份文档 (两者内容相同, 生成与推送不会互相覆盖)
int32_t registerProbeContent(
    agentxx::plugin::ClientPluginManager*  mgr,
    agentxx::plugin::ClientPluginInstance* inst,
    const char*                            id,
    const char*                            slot,
    const char*                            title,
    const std::string&                     doc
) {
    g_probeDoc = doc.c_str();
    PluginxxUiContentSpec spec{};
    spec.version     = 1;
    spec.struct_size = sizeof(PluginxxUiContentSpec);
    spec.id          = agentxx::plugin::PluginStringView::fromCstr(id);
    spec.slot        = agentxx::plugin::PluginStringView::fromCstr(slot);
    spec.title       = agentxx::plugin::PluginStringView::fromCstr(title);
    spec.generate    = &probeDocGenerate;
    const int32_t rc = mgr->registerUiContent(inst, &spec);
    if (rc != PLUGINXX_RESULT_OK) {
        return rc;
    }
    return mgr->pushUiContent(inst, id, doc);
}

} // namespace

/// 面板接入点: 新组件 (表格/计量条/横排/趋势图) 与控件经真实注册路径上屏,
/// 并上报可用尺寸 (插件据此重排; 见 reportRegionSize)
void test_panel_access_point_extended_components() {
    asio::io_context io;
    auto             mgr = std::make_shared<WidgetTestManager>(io.get_executor());
    mgr->setUiAdapter(std::make_shared<WidgetTestUiAdapter>());
    auto inst = mgr->createInstance("widget_probe");
    mgr->plugins_.emplace(inst->name, inst);

    const std::string items = R"({"blocks":[
        {"kind":"Table","header":true,
         "columns":[{"title":"Path"},{"title":"Scope","width":48}],
         "rows":[["a.txt","write"],["b.txt","read"]]},
        {"kind":"Progress","value":72,"total":100,"label":"CPU"},
        {"kind":"Row","gap":8,"children":[{"kind":"Text","text":"L"},
                                          {"kind":"Sparkline","data":[1,5,9]}]}
    ]})";
    XX_TEST_EXPECT_EQ(
        registerProbeContent(mgr.get(), inst.get(), "widget_probe.panel", "panel", "Probe", items),
        0
    );

    auto tui = std::make_shared<TUIClientAgentIO>(io.get_executor(), "session");
    tui->setPluginManager(mgr);
    tui->refreshRenderContext();

    const auto rows = tui->renderPluginPanel("widget_probe.panel");
    XX_TEST_EXPECT_EQ(rows.size(), size_t{3}); // 表格 1 行 + 计量条 + 横排
    const auto text = renderScrollItems(rows, 40, 6);
    XX_TEST_EXPECT_TRUE(text.find("Path") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("a.txt") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("write") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("CPU") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("72%") != std::string::npos); // 计量条数值文本
    XX_TEST_EXPECT_TRUE(text.find("L") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("▁") != std::string::npos);

    // 可用尺寸上报 (无侧边栏时按缺省宽度 40; 高度 = 内容行数)
    bool found = false;
    for (const auto& r : mgr->regionSizes()) {
        if (r.id == "widget_probe.panel") {
            found = true;
            XX_TEST_EXPECT_EQ(r.width, 40);
            XX_TEST_EXPECT_EQ(r.height, 6); // 内容行数 (表格 4 行 + 计量条 + 横排)
        }
    }
    XX_TEST_EXPECT_TRUE(found);

    // 内容更新: 新的描述立即反映到下一次渲染 (版本号递增, 供缓存 key 使用)
    const std::string updated = R"({"blocks":[{"kind":"Text","text":"second"}]})";
    XX_TEST_EXPECT_EQ(mgr->pushUiContent(inst.get(), "widget_probe.panel", updated), 0);
    const auto rows2 = tui->renderPluginPanel("widget_probe.panel");
    const auto text2 = renderScrollItems(rows2, 40, 3);
    XX_TEST_EXPECT_TRUE(text2.find("second") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text2.find("a.txt") == std::string::npos);
}

/// 面板内容渲染缓存: 内容与输入没变时复用上次的元素
///
/// 面板内容可能有几十到几百行, 每帧重新解析描述 + 建元素 + 重新测量高度会让
/// 界面卡顿。这里验证缓存的两个方向:
/// - 输入没变: 同一批元素指针 (滚动容器的高度缓存因此保持有效)
/// - 内容变化: 元素重建, 新内容上屏
void test_panel_content_render_cache() {
    asio::io_context io;
    auto             mgr = std::make_shared<WidgetTestManager>(io.get_executor());
    mgr->setUiAdapter(std::make_shared<WidgetTestUiAdapter>());
    auto inst = mgr->createInstance("cache_probe");
    mgr->plugins_.emplace(inst->name, inst);

    const std::string items = R"({"blocks":[
        {"kind":"Text","text":"first"},
        {"kind":"Text","text":"second"}
    ]})";
    XX_TEST_EXPECT_EQ(
        registerProbeContent(
            mgr.get(), inst.get(), "cache_probe.panel", "panel", "Cache", items
        ),
        0
    );

    auto tui = std::make_shared<TUIClientAgentIO>(io.get_executor(), "session");
    tui->setPluginManager(mgr);
    tui->refreshRenderContext();

    // 1) 连续两次渲染: 内容与输入都没变 -> 元素指针完全相同 (复用, 不重建)
    const auto rows1 = tui->renderPluginPanel("cache_probe.panel");
    const auto rows2 = tui->renderPluginPanel("cache_probe.panel");
    XX_TEST_EXPECT_EQ(rows1.size(), rows2.size());
    XX_TEST_EXPECT_EQ(rows1.size(), size_t{2});
    bool sameElements = rows1.size() == rows2.size();
    for (size_t i = 0; i < rows1.size() && i < rows2.size(); ++i) {
        sameElements = sameElements && (rows1[i].element == rows2[i].element);
    }
    XX_TEST_EXPECT_TRUE(sameElements);

    // 2) 插件推送新内容: 版本号变化 -> 重建 (元素指针变化, 新内容上屏)
    const std::string updated = R"({"blocks":[{"kind":"Text","text":"rebuilt"}]})";
    XX_TEST_EXPECT_EQ(mgr->pushUiContent(inst.get(), "cache_probe.panel", updated), 0);
    const auto rows3 = tui->renderPluginPanel("cache_probe.panel");
    XX_TEST_EXPECT_EQ(rows3.size(), size_t{1});
    bool rebuilt = rows1.empty() || rows3.empty() || (rows1[0].element != rows3[0].element);
    XX_TEST_EXPECT_TRUE(rebuilt);
    const auto text = renderScrollItems(rows3, 40, 2);
    XX_TEST_EXPECT_TRUE(text.find("rebuilt") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("first") == std::string::npos);

    // 3) 同一内容再渲染两次: 重建后的一批元素又被复用
    const auto rows4 = tui->renderPluginPanel("cache_probe.panel");
    XX_TEST_EXPECT_EQ(rows4.size(), rows3.size());
    XX_TEST_EXPECT_TRUE(!rows3.empty() && rows3[0].element == rows4[0].element);
}

/// Info 接入点: 插件 Info 段落里的新组件同样上屏 (与面板共用渲染实现)
void test_info_access_point_extended_components() {
    asio::io_context io;
    auto             mgr = std::make_shared<WidgetTestManager>(io.get_executor());
    mgr->setUiAdapter(std::make_shared<WidgetTestUiAdapter>());
    auto inst = mgr->createInstance("info_probe");
    mgr->plugins_.emplace(inst->name, inst);

    const std::string items = R"({"blocks":[
        {"kind":"KV","pairs":[{"k":"Model","v":"gpt-x"}]},
        {"kind":"Block","title":"Limits","variant":"card","child":{"kind":"Text","text":"inside box"}}
    ]})";
    XX_TEST_EXPECT_EQ(
        registerProbeContent(
            mgr.get(), inst.get(), "info_probe.section", "info", "Probe Info", items
        ),
        0
    );

    auto tui = std::make_shared<TUIClientAgentIO>(io.get_executor(), "session");
    tui->setPluginManager(mgr);
    tui->refreshRenderContext();

    const auto rows = tui->renderInfoSidebar();
    XX_TEST_EXPECT_TRUE(!rows.empty());
    const auto text = renderScrollItems(rows, 40, static_cast<int>(rows.size()) + 2);
    XX_TEST_EXPECT_TRUE(text.find("Probe Info") != std::string::npos); // 段落标题
    XX_TEST_EXPECT_TRUE(text.find("Model") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("gpt-x") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("inside box") != std::string::npos);

    // 段落可用尺寸上报 (与面板同机制)
    bool found = false;
    for (const auto& r : mgr->regionSizes()) {
        if (r.id == "info_probe.section") {
            found = true;
            XX_TEST_EXPECT_EQ(r.width, 40);
            XX_TEST_EXPECT_EQ(r.height, 4); // 内容行数 (kv 1 行 + 分组框 3 行)
        }
    }
    XX_TEST_EXPECT_TRUE(found);
}

/// Info 侧边栏 Context 段: 显示本会话已消耗/输入/输出/缓存 token 与缓存命中率,
/// 且位置在 Append 段之上; 服务端未推送过用量时显示"( 无数据 )"而不是一串 0
void test_info_sidebar_context_section() {
    // 本用例按英文文案断言 (模块内其余用例可能切换过语言), 结束后恢复原语言
    const auto savedLang = TUISettings::instance().language();
    TUISettings::instance().setLanguage(TuiLanguage::EnUs);

    asio::io_context io;
    auto             tui = std::make_shared<TUIClientAgentIO>(io.get_executor(), "session");
    tui->refreshRenderContext();

    // 1) 尚未收到 WireContextStats: 只显示标题与"( 无数据 )"
    {
        const auto rows = tui->renderInfoSidebar();
        const auto text = renderScrollItems(rows, 60, 12);
        XX_TEST_EXPECT_TRUE(text.find("Context") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("( no data )") != std::string::npos);
        // 未推送用量时不显示各项数字行
        XX_TEST_EXPECT_TRUE(text.find("Used:") == std::string::npos);
    }

    // 2) 收到用量推送: 各行按 K/M 折算显示, 命中率按 缓存/输入 计算
    //    (取值选 1024 的整数倍, 折算结果无小数, 便于逐项比对)
    {
        agentxx::agent::WireContextStats stats;
        stats.contextTokens      = 40000;
        stats.maxContextTokens   = 200000;
        stats.promptTokens       = 8192;  // 8K
        stats.completionTokens   = 2048;  // 2K
        stats.totalTokens        = 10240; // 10K
        stats.cachedPromptTokens = 6144;  // 6K -> 命中率 75.0%
        tui->onPeerMessage(agentxx::agent::WireMessage{stats});
        tui->refreshRenderContext();

        const auto rows = tui->renderInfoSidebar();
        const auto text = renderScrollItems(rows, 60, 12);
        XX_TEST_EXPECT_TRUE(text.find("Context") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("Used: 10K") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("Cached: 6K") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("Input: 8K") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("Output: 2K") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("Cache hit: 75.0%") != std::string::npos);

        // 3) Context 段在 Append 段之上 (已加载组件列表之前)
        agentxx::agent::AppendComponentNotification notif;
        notif.type    = agentxx::agent::AppendComponentNotification::Type::Memory;
        notif.name    = "AGENTS.md";
        notif.success = true;
        tui->sharedState().mutate([&](TUIRenderState& st) {
            st.appendComponents.push_back(notif);
        });
        tui->refreshRenderContext();
        const auto rows2      = tui->renderInfoSidebar();
        const auto text2      = renderScrollItems(rows2, 60, 12);
        const auto posContext = text2.find("Context");
        const auto posAppend  = text2.find("Append");
        XX_TEST_EXPECT_TRUE(posContext != std::string::npos);
        XX_TEST_EXPECT_TRUE(posAppend != std::string::npos);
        XX_TEST_EXPECT_TRUE(posContext < posAppend);
    }

    // 4) 输入为 0 时不显示命中率行 (0/0 无意义)
    {
        agentxx::agent::WireContextStats stats;
        stats.totalTokens      = 500;
        stats.completionTokens = 500;
        tui->onPeerMessage(agentxx::agent::WireMessage{stats});
        tui->refreshRenderContext();
        const auto rows = tui->renderInfoSidebar();
        const auto text = renderScrollItems(rows, 60, 12);
        XX_TEST_EXPECT_TRUE(text.find("Cache hit") == std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("( no data )") == std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("Used: 500") != std::string::npos);
    }

    TUISettings::instance().setLanguage(savedLang);
}

/// Info 侧边栏顶部会话标题段:
/// - 服务端尚未推送标题时显示"未命名" (不留空白首行)
/// - WireContextStats.sessionTitle 下发后显示标题, 且排在 Context / Append 段之上
/// - 后续推送不带标题 (流式中的 tps 推送、老服务端) 时不清空已显示的标题
void test_info_sidebar_session_title() {
    const auto savedLang = TUISettings::instance().language();
    TUISettings::instance().setLanguage(TuiLanguage::EnUs);

    asio::io_context io;
    auto             tui = std::make_shared<TUIClientAgentIO>(io.get_executor(), "session");
    tui->refreshRenderContext();

    // 1) 尚未收到标题: 显示"( untitled )"
    {
        const auto text = renderScrollItems(tui->renderInfoSidebar(), 60, 12);
        XX_TEST_EXPECT_TRUE(text.find("Session") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("( untitled )") != std::string::npos);
    }

    // 2) 收到标题: 顶部显示标题 (位于 Context 段之上)
    {
        agentxx::agent::WireContextStats stats;
        stats.contextTokens    = 100;
        stats.maxContextTokens = 1000;
        tui->onPeerMessage(agentxx::agent::WireMessage{stats});
        // 标题是单独的推送 (v6: session_title)
        tui->onPeerMessage(agentxx::agent::WireMessage{agentxx::agent::WireSessionTitle{
            .agentId   = "root",
            .sessionId = "session",
            .title     = "first user message",
        }});
        tui->refreshRenderContext();

        const auto text = renderScrollItems(tui->renderInfoSidebar(), 60, 12);
        XX_TEST_EXPECT_TRUE(text.find("first user message") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("( untitled )") == std::string::npos);
        // 标题段在最上面 (Context / Append 之前)
        const auto posSession = text.find("Session");
        const auto posContext = text.find("Context");
        XX_TEST_EXPECT_TRUE(posSession != std::string::npos);
        XX_TEST_EXPECT_TRUE(posContext != std::string::npos);
        XX_TEST_EXPECT_TRUE(posSession < posContext);
    }

    // 3) 后续推送不带标题 (tps 推送/老服务端): 已显示的标题不被清空
    {
        agentxx::agent::WireContextStats stats;
        stats.tps = 12.5;
        tui->onPeerMessage(agentxx::agent::WireMessage{stats});
        tui->refreshRenderContext();
        const auto text = renderScrollItems(tui->renderInfoSidebar(), 60, 12);
        XX_TEST_EXPECT_TRUE(text.find("first user message") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("( untitled )") == std::string::npos);
    }

    TUISettings::instance().setLanguage(savedLang);
}

/// Info 侧边栏「后台任务」段:
/// - 没任务 (或老服务端不带该字段) 时显示"( none )"
/// - 有任务时分成 `|- running n` / `|- queued n` / `|- finished n` 三段, 每段下面是
///   `|- <id> <名字> [时长]`; 分组头可以计数为 0
/// - 条目前不再带状态标记 (状态已由分组表达), 只有「finished」段的条目带一个
///   单字符标记 (`#` 完成 / `x` 失败 / `-` 取消); 排队中的条目不显示排队位
/// - 所有列表项统一用 hint 色 (分组头保持 normal 色)
/// - 后续推送直接覆盖为最新快照
void test_info_sidebar_async_works() {
    const auto savedLang = TUISettings::instance().language();
    TUISettings::instance().setLanguage(TuiLanguage::EnUs);

    asio::io_context io;
    auto             tui = std::make_shared<TUIClientAgentIO>(io.get_executor(), "session");
    tui->refreshRenderContext();
    // 构造时未显式传主题 → 默认暗色主题 (与断言用的期望色一致)
    const auto theme = TUITheme::darkTheme();

    // 1) 尚未收到任何任务: 段落存在, 内容为 "( none )"
    {
        const auto text = renderScrollItems(tui->renderInfoSidebar(), 60, 16);
        XX_TEST_EXPECT_TRUE(text.find("Async Work") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("( none )") != std::string::npos);
    }

    // 2) 一条运行中 + 一条排队: 分组头计数、逐条 id/名字/时长/排队位
    {
        agentxx::agent::WireContextStats stats;
        stats.contextTokens      = 1000;
        stats.maxContextTokens   = 8000;
        stats.promptTokens       = 5000;
        stats.totalTokens        = 6000;
        stats.completionTokens   = 1000;
        stats.cachedPromptTokens = 4000;
        tui->onPeerMessage(agentxx::agent::WireMessage{stats});
        // 后台任务清单是单独的推送 (v6: async_works)
        agentxx::agent::WireAsyncWorks works;
        works.agentId   = "root";
        works.sessionId = "session";
        works.items.push_back(agentxx::agent::WireAsyncWorkItem{
            .id        = "async-7",
            .kind      = "agent",
            .name      = "research",
            .state     = "running",
            .elapsedMs = 42000,
        });
        works.items.push_back(agentxx::agent::WireAsyncWorkItem{
            .id         = "async-9",
            .kind       = "agent",
            .name       = "translate",
            .state      = "queued",
            .queueAhead = 2,
        });
        tui->onPeerMessage(agentxx::agent::WireMessage{works});
        tui->refreshRenderContext();

        const auto items = tui->renderInfoSidebar();
        const auto text  = renderScrollItems(items, 60, 24);
        XX_TEST_EXPECT_TRUE(text.find("Async Work") != std::string::npos);
        // 三个分组头, 完成段计数为 0 也显示
        XX_TEST_EXPECT_TRUE(text.find("|- running 1") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("|- queued 1") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("|- finished 0") != std::string::npos);
        // 运行中的条目: 没有状态标记, 只有 id + 名字 + 00:42
        XX_TEST_EXPECT_TRUE(text.find("|- async-7 research 00:42") != std::string::npos);
        // 排队中的条目: 不比运行中的条目多什么 (不显示时长, 也不显示排队位 ——
        // 排队段的条目顺序就是先后)
        XX_TEST_EXPECT_TRUE(text.find("|- async-9 translate") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("(2 ahead)") == std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("ahead") == std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("( none )") == std::string::npos);
        // 分组顺序: running → queued → finished
        const auto posRun  = text.find("|- running 1");
        const auto posQueue = text.find("|- queued 1");
        const auto posDone = text.find("|- finished 0");
        XX_TEST_EXPECT_TRUE(posRun < posQueue);
        XX_TEST_EXPECT_TRUE(posQueue < posDone);
        // 条目在各自的分组头之后
        XX_TEST_EXPECT_TRUE(text.find("async-7") > posRun);
        XX_TEST_EXPECT_TRUE(text.find("async-7") < posQueue);
        XX_TEST_EXPECT_TRUE(text.find("async-9") > posQueue);
        XX_TEST_EXPECT_TRUE(text.find("async-9") < posDone);
        // 段落位置: Context 之后, Append 之前
        const auto posContext = text.find("Context");
        const auto posWorks   = text.find("Async Work");
        XX_TEST_EXPECT_TRUE(posContext != std::string::npos);
        XX_TEST_EXPECT_TRUE(posWorks != std::string::npos);
        XX_TEST_EXPECT_TRUE(posContext < posWorks);

        // 颜色: 列表项一律 hint, 分组头保持 normal
        const auto screen  = renderScrollItemsScreen(items, 60, 24);
        const int  itemRow = screenRowOf(screen, "async-7 research");
        XX_TEST_EXPECT_TRUE(itemRow >= 0);
        if (itemRow >= 0) {
            // "|-" 与正文同一个弱化色
            XX_TEST_EXPECT_EQ(screen.PixelAt(0, itemRow).foreground_color, theme.hintColor);
            XX_TEST_EXPECT_EQ(screen.PixelAt(3, itemRow).foreground_color, theme.hintColor);
        }
        const int headRow = screenRowOf(screen, "running 1");
        XX_TEST_EXPECT_TRUE(headRow >= 0);
        if (headRow >= 0) {
            XX_TEST_EXPECT_EQ(screen.PixelAt(0, headRow).foreground_color, theme.normalColor);
        }
    }

    // 3) 任务结束后的推送 (三条终态): 覆盖为最新快照, 完成段用单字符标记区分结果
    {
        agentxx::agent::WireAsyncWorks works;
        works.agentId   = "root";
        works.sessionId = "session";
        works.items.push_back(agentxx::agent::WireAsyncWorkItem{
            .id        = "async-7",
            .kind      = "agent",
            .name      = "research",
            .state     = "failed",
            .elapsedMs = 65000,
        });
        works.items.push_back(agentxx::agent::WireAsyncWorkItem{
            .id        = "async-8",
            .kind      = "tool",
            .name      = "grep",
            .state     = "done",
            .elapsedMs = 3000,
        });
        works.items.push_back(agentxx::agent::WireAsyncWorkItem{
            .id        = "async-9",
            .kind      = "agent",
            .name      = "translate",
            .state     = "canceled",
            .elapsedMs = 1000,
        });
        tui->onPeerMessage(agentxx::agent::WireMessage{works});
        tui->refreshRenderContext();

        const auto text = renderScrollItems(tui->renderInfoSidebar(), 60, 24);
        XX_TEST_EXPECT_TRUE(text.find("|- running 0") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("|- queued 0") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("|- finished 3") != std::string::npos);
        // 完成段: `|- <单字符> <id> <名字> <时长>`
        XX_TEST_EXPECT_TRUE(text.find("|- x async-7 research 01:05") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("|- # async-8 grep 00:03") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("|- - async-9 translate 00:01") != std::string::npos);
    }

    // 4) 空数组 (没有任务): 回到 "( none )"
    {
        agentxx::agent::WireAsyncWorks works;
        works.agentId   = "root";
        works.sessionId = "session";
        tui->onPeerMessage(agentxx::agent::WireMessage{works});
        tui->refreshRenderContext();
        const auto text = renderScrollItems(tui->renderInfoSidebar(), 60, 24);
        XX_TEST_EXPECT_TRUE(text.find("( none )") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("async-7") == std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("|- running") == std::string::npos);
    }

    TUISettings::instance().setLanguage(savedLang);
}

/// 记录收到的鼠标事件、固定返回指定"是否处理"的模态组件 (测试模态层的事件约定)
class ProbeModal : public ftxui::ComponentBase {
public:

    explicit ProbeModal(bool handled) : handled_(handled) {}

    ftxui::Element OnRender() override {
        return ftxui::text("modal body");
    }

    bool OnEvent(ftxui::Event event) override {
        if (event.is_mouse()) {
            motions.push_back(event.mouse().motion);
        } else {
            keys.push_back(event.input());
        }
        return handled_;
    }

    bool                              handled_ = true;
    std::vector<ftxui::Mouse::Motion> motions;
    std::vector<std::string>          keys;
};

/// 构造鼠标事件 (指定动作)
ftxui::Event mouseEvent(ftxui::Mouse::Motion motion, int x, int y) {
    ftxui::Mouse m;
    m.button = ftxui::Mouse::Left;
    m.motion = motion;
    m.x      = x;
    m.y      = y;
    return ftxui::Event::Mouse("", m);
}

/// 滚轮向下事件 (非选择跟踪关心的按键)
ftxui::Event wheelDownAt(int x, int y) {
    ftxui::Mouse m;
    m.button = ftxui::Mouse::WheelDown;
    m.motion = ftxui::Mouse::Moved;
    m.x      = x;
    m.y      = y;
    return ftxui::Event::Mouse("", m);
}

/// 模态层事件约定 (弹窗内容拖选复制的前提):
/// - 弹窗打开时事件只给弹窗, 主界面收不到 (阻塞层)
/// - 左键按下/移动对外报"未处理": FTXUI 只在未处理时记录拖选 (见 App::HandleSelection),
///   如原样返回 true, 弹窗内永远无法选中文本
/// - 左键松开仍回报弹窗的处理结果 (单击未拖动时不残留选择)
/// - 非左键 (滚轮) 与键盘维持原语义 (按弹窗处理结果返回)
void test_modal_container_mouse_contract() {
    int  mainEvents = 0;
    auto mainComp   = ftxui::CatchEvent(ftxui::Renderer([] { return ftxui::text("main body"); }),
                                      [&](ftxui::Event) {
                                          ++mainEvents;
                                          return false;
                                      });
    auto container  = ModalContainer::Create(mainComp);

    // 无模态: 事件下发给主界面
    XX_TEST_EXPECT_FALSE(container->OnEvent(mouseEvent(ftxui::Mouse::Pressed, 1, 1)));
    XX_TEST_EXPECT_EQ(mainEvents, 1);

    // 弹窗固定返回"已处理" (与多数弹窗组件一致)
    auto modal = std::make_shared<ProbeModal>(true);
    container->pushModal(modal);
    XX_TEST_EXPECT_TRUE(container->hasModal());

    // 左键按下/移动: 报"未处理"供 FTXUI 记录拖选, 但弹窗自己仍收到事件
    XX_TEST_EXPECT_FALSE(container->OnEvent(mouseEvent(ftxui::Mouse::Pressed, 3, 2)));
    XX_TEST_EXPECT_FALSE(container->OnEvent(mouseEvent(ftxui::Mouse::Moved, 6, 2)));
    XX_TEST_EXPECT_EQ(modal->motions.size(), size_t{2});
    if (modal->motions.size() == 2) {
        XX_TEST_EXPECT_TRUE(modal->motions[0] == ftxui::Mouse::Pressed);
        XX_TEST_EXPECT_TRUE(modal->motions[1] == ftxui::Mouse::Moved);
    }

    // 左键松开: 回报弹窗的处理结果 (弹窗处理 -> true, 不再下发给 main)
    XX_TEST_EXPECT_TRUE(container->OnEvent(mouseEvent(ftxui::Mouse::Released, 6, 2)));

    // 滚轮与键盘: 按弹窗处理结果返回 (阻塞层语义不变), main 始终收不到
    XX_TEST_EXPECT_TRUE(container->OnEvent(wheelDownAt(3, 2)));
    XX_TEST_EXPECT_TRUE(container->OnEvent(ftxui::Event::Escape));
    XX_TEST_EXPECT_EQ(modal->keys.size(), size_t{1});
    XX_TEST_EXPECT_EQ(mainEvents, 1);

    // 弹窗未处理滚轮时, 同样不会被误当成"主界面可用"而下发
    auto passive = std::make_shared<ProbeModal>(false);
    container->pushModal(passive);
    XX_TEST_EXPECT_FALSE(container->OnEvent(wheelDownAt(3, 2)));
    XX_TEST_EXPECT_EQ(mainEvents, 1);

    // 关闭弹窗后事件重新下发给主界面
    container->popModal();
    XX_TEST_EXPECT_FALSE(container->hasModal());
    XX_TEST_EXPECT_FALSE(container->OnEvent(mouseEvent(ftxui::Mouse::Released, 1, 1)));
    XX_TEST_EXPECT_EQ(mainEvents, 2);
}

/// 弹窗内容参与文本选择: 对弹窗整屏取选择能取出弹窗内的文本 (拖选复制的数据源),
/// 且取不到被遮挡的主界面文本 (弹窗打开时主界面不参与渲染)
void test_modal_overlay_text_selectable() {
    const std::string body = "popup selectable text";

    auto container = ModalContainer::Create(
        ftxui::Renderer([] { return ftxui::text("main body"); })
    );
    container->pushModal(ftxui::Renderer([&] {
        return ftxui::vbox({
            ftxui::text("Popup Title"),
            ftxui::text(body),
        });
    }));

    auto element = container->Render();
    auto screen  = ftxui::Screen::Create(ftxui::Dimension::Fixed(60), ftxui::Dimension::Fixed(12));
    // 整屏选择: 弹窗内容居中, 选择范围覆盖全部可见文本
    ftxui::Selection selection(0, 0, 59, 11);
    ftxui::Render(screen, element.get(), selection);
    // 选中文本由各文本节点在 Select 时累回 Selection (与 App::GetSelection 同一数据源)
    const std::string picked = selection.GetParts();
    XX_TEST_EXPECT_TRUE(picked.find(body) != std::string::npos);
    XX_TEST_EXPECT_TRUE(picked.find("Popup Title") != std::string::npos);
    XX_TEST_EXPECT_TRUE(picked.find("main body") == std::string::npos);
}

TestResult testTuiWidget() {
    g_tui_widget_passed = 0;
    g_tui_widget_failed = 0;

    // 恢复默认语言 (其余 TUI 测试模块会切换界面语言)
    TUISettings::instance().setLanguage(TuiLanguage::ZhCn);

    test_hit_registry_frame_reset();
    test_hit_registry_unrendered_item_never_hits();
    test_hit_registry_click_and_order();
    test_action_list_selection_keeps_by_id();
    test_action_list_keyboard_activate();
    test_action_list_mouse_click();
    test_action_list_selection_changed_callback();
    test_action_list_group_headers();
    test_hidden_button_not_clickable();
    test_status_bar_click_actions();
    test_panel_access_point_extended_components();
    test_panel_content_render_cache();
    test_info_access_point_extended_components();
    test_info_sidebar_context_section();
    test_info_sidebar_session_title();
    test_info_sidebar_async_works();
    test_modal_container_mouse_contract();
    test_modal_overlay_text_selectable();

    return TestResult{g_tui_widget_passed, g_tui_widget_failed};
}

} // namespace test
} // namespace agentxx
