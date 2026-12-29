#include "agentxx-test/client/test_tui_interrupt.h"

#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx-client/io/tui/components/input_bar.h"
#include "agentxx-client/io/tui/components/message_list.h"
#include "agentxx-client/io/tui/components/overlays/interrupt_overlay.h"
#include "agentxx-client/io/tui/framework/tui_context.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/framework/tui_state.h"
#include "agentxx-client/io/tui/tui_theme.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/ui_desc/interrupt_presets.h"
#include "agentxx/ui_desc/interrupt_ui.h"
#include "asio/io_context.hpp"
#include "fmt/format.h"
#include "ftxui/component/event.hpp"
#include "ftxui/component/mouse.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/screen.hpp"
#include "utilxx_base/json.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_tui_interrupt_passed = 0;
int g_tui_interrupt_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_tui_interrupt_passed
#define XX_TEST_FAILED g_tui_interrupt_failed

namespace agentxx {
namespace test {

using namespace agentxx::client;

// ---------------------------------------------------------------------------
// 中断界面测试
//
// 覆盖三处界面:
// - 消息列表里的中断提示: 源会话展示历史里的 Role::Tip + TipInterrupt,
//   只提示状态, 不可点击、不折叠
// - 输入框上方的待处理中断行: 有中断时显示计数与 [处理] 按钮, 点击打开列表弹窗
// - 中断列表弹窗 (InterruptOverlay): 列出服务端全部会话的待处理中断, 选中一条
//   进入它的表单 (复用共享的声明式组件层), 提交或取消都经回调回传结果
//
// 选中/提交结果: 提交的结果对象为 {"values": {控件 id: 值}}; 取消时为空对象
// ---------------------------------------------------------------------------

namespace {

/// 去掉终端样式转义序列 (SGR)
///
/// `Screen::ToString()` 会为每次样式切换插入 `ESC[...m`, 断言跨样式的文本
/// 时这些字节会把人眼连续的文本割开 —— 先去掉再断言
std::string stripAnsi(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '[') {
            i += 2;
            while (i < s.size() && !(s[i] >= '@' && s[i] <= '~')) {
                ++i;
            }
            continue;
        }
        out += s[i];
    }
    return out;
}

/// 去掉首尾空格 (i18n 文案自带缩进空格; 按片段查找前先去掉)
std::string trimSpaces(std::string_view s) {
    size_t begin = 0;
    size_t end   = s.size();
    while (begin < end && s[begin] == ' ') {
        ++begin;
    }
    while (end > begin && s[end - 1] == ' ') {
        --end;
    }
    return std::string{s.substr(begin, end - begin)};
}

/// 屏幕文本里是否出现某个片段 (空片段不算)
bool hasText(const std::string& text, std::string_view needle) {
    return !needle.empty() && text.find(needle) != std::string::npos;
}

/// 片段在屏幕文本里出现的次数
size_t countOccurrences(std::string_view text, std::string_view needle) {
    if (needle.empty()) {
        return 0;
    }
    size_t count = 0;
    for (size_t pos = text.find(needle); pos != std::string_view::npos;
         pos        = text.find(needle, pos + needle.size())) {
        ++count;
    }
    return count;
}

/// 渲染一个元素并取回屏幕文本 (已去掉样式转义)
std::string renderElement(ftxui::Element el, int width, int height) {
    ftxui::Screen screen(width, height);
    ftxui::Render(screen, el);
    return stripAnsi(screen.ToString());
}

// ---------------------------------------------------------------------------
// 消息列表: 中断提示 (Role::Tip + TipInterrupt)
// ---------------------------------------------------------------------------

struct ListFixture {
    TUISharedState sharedState;
    TUITheme       theme       = TUITheme::darkTheme();
    int            redrawCount = 0;

    TUICtx                                ctx;
    std::shared_ptr<MessageListComponent> comp;

    static constexpr int kW = 120;
    static constexpr int kH = 40;

    ListFixture() {
        ctx.state          = &sharedState;
        ctx.frameState     = sharedState.readSnapshot();
        ctx.postRedraw     = [this] {
            ++redrawCount;
        };
        ctx.theme          = &theme;
        ctx.sessionId      = "session";
        ctx.viewportWidth  = kW;
        ctx.viewportHeight = kH;
        ctx.frameSize      = {kW, kH};
        comp               = std::make_shared<MessageListComponent>(ctx);
    }

    /// 追加一行 (模拟服务端 insert_message)
    void insert(TUIMessage row) {
        agentxx::agent::WireDelta d;
        d.type    = agentxx::agent::WireDelta::Type::InsertMessage;
        d.msgId   = row.id;
        d.message = std::make_shared<TUIMessage>(std::move(row));
        sharedState.mutate([&](TUIRenderState& st) {
            st.replica.applyDelta(d);
        });
    }

    /// 改写同 id 的行 (模拟服务端 update_message)
    void update(TUIMessage row) {
        agentxx::agent::WireDelta d;
        d.type    = agentxx::agent::WireDelta::Type::UpdateMessage;
        d.msgId   = row.id;
        d.message = std::make_shared<TUIMessage>(std::move(row));
        sharedState.mutate([&](TUIRenderState& st) {
            st.replica.applyDelta(d);
        });
    }

    /// 造一条带中断信息的提示消息
    static TUIMessage tipInterrupt(
        int64_t                         interruptId,
        std::string                     node,
        std::string                     handle,
        TUIMessage::TipInterruptStatus status,
        std::string                     resultText = {}
    ) {
        TUIMessage m;
        m.id                       = fmt::format("msg_tip_{}", interruptId);
        m.role                     = TUIMessage::Role::Tip;
        m.collapsed                = true;
        m.text                     = fmt::format(
            "Waiting for interrupt handling (node: {})",
            node
        );
        m.tip                         = TUIMessage::TipData{};
        m.tip->interrupt              = TUIMessage::TipInterrupt{};
        m.tip->interrupt->interruptId = interruptId;
        m.tip->interrupt->node        = std::move(node);
        m.tip->interrupt->handle      = std::move(handle);
        m.tip->interrupt->status      = status;
        m.tip->interrupt->resultText  = std::move(resultText);
        return m;
    }

    /// 渲染消息列表并取回文本
    std::string render() {
        ctx.frameState = sharedState.readSnapshot();
        return renderElement(comp->Render(), kW, kH);
    }
};

/// 等待中的中断提示: 显示默认前缀 "!" 与"等待处理: 节点/ handle", 且不可点击
void test_tip_interrupt_pending() {
    ListFixture f;
    f.insert(ListFixture::tipInterrupt(
        7,
        "perm",
        "ask",
        TUIMessage::TipInterruptStatus::Pending
    ));
    const std::string text = f.render();
    XX_TEST_EXPECT_TRUE(hasText(text, trimSpaces(tr("interrupt.header"))));
    XX_TEST_EXPECT_TRUE(hasText(text, trf("interrupt.tipPending", "perm", "ask")));
    // 只提示不折叠: 再渲染一帧 (首帧测量后才有可见区域), 仍然没有折叠命中区
    XX_TEST_EXPECT_FALSE(f.render().empty());
    XX_TEST_EXPECT_TRUE(f.comp->collapsibleBoxes().empty());
    // 正文不出现 (只有状态行)
    XX_TEST_EXPECT_FALSE(hasText(text, "Waiting for interrupt handling"));
}

/// 各状态的文案与节点名/ handle 名的显示规则
void test_tip_interrupt_state_texts() {
    struct Case {
        TUIMessage::TipInterruptStatus status;
        std::string                    handle;
        std::string                    resultText;
        std::string                    expected;
    };
    const std::vector<Case> cases{
        {TUIMessage::TipInterruptStatus::Pending,
         "",
         "",
         trf("interrupt.tipPendingNode", "nodeA")},
        {TUIMessage::TipInterruptStatus::Pending,
         "ask",
         "",
         trf("interrupt.tipPending", "nodeA", "ask")},
        {TUIMessage::TipInterruptStatus::Handled,
         "ask",
         "Path: /tmp/b.txt",
         trf("interrupt.tipHandled", "Path: /tmp/b.txt")},
        {TUIMessage::TipInterruptStatus::Handled,
         "ask",
         "",
         std::string{tr("interrupt.tipHandledEmpty")}},
        {TUIMessage::TipInterruptStatus::Canceled,
         "ask",
         "",
         std::string{tr("interrupt.tipCanceled")}},
        {TUIMessage::TipInterruptStatus::Timeout,
         "ask",
         "",
         std::string{tr("interrupt.tipTimeout")}},
        {TUIMessage::TipInterruptStatus::Invalid,
         "ask",
         "",
         std::string{tr("interrupt.tipInvalid")}},
    };
    for (const auto& c : cases) {
        ListFixture f;
        f.insert(ListFixture::tipInterrupt(3, "nodeA", c.handle, c.status, c.resultText));
        const std::string text = f.render();
        XX_TEST_EXPECT_TRUE(hasText(text, trimSpaces(tr("interrupt.header"))));
        XX_TEST_EXPECT_TRUE(hasText(text, c.expected));
    }
}

/// update_message 改写同一条提示的状态与结果文案
void test_tip_interrupt_update_message() {
    ListFixture f;
    auto        row = ListFixture::tipInterrupt(
        7,
        "perm",
        "ask",
        TUIMessage::TipInterruptStatus::Pending
    );
    f.insert(row);
    XX_TEST_EXPECT_TRUE(
        hasText(f.render(), trf("interrupt.tipPending", "perm", "ask"))
    );

    row.tip->interrupt->status     = TUIMessage::TipInterruptStatus::Handled;
    row.tip->interrupt->resultText = "Path: /tmp/b.txt";
    f.update(row);
    const std::string text = f.render();
    XX_TEST_EXPECT_TRUE(hasText(text, trf("interrupt.tipHandled", "Path: /tmp/b.txt")));
    XX_TEST_EXPECT_FALSE(hasText(text, trf("interrupt.tipPending", "perm", "ask")));
}

/// 普通提示消息不受影响: 仍按可折叠的提示行渲染
void test_plain_tip_still_collapsible() {
    ListFixture f;
    TUIMessage  tip;
    tip.id   = "msg_plain_tip";
    tip.role = TUIMessage::Role::Tip;
    tip.text = "plain tip body";
    tip.tip  = TUIMessage::TipData{.tipLevel = TUIMessage::TipLevel::Warning};
    f.insert(tip);

    const std::string text = f.render();
    XX_TEST_EXPECT_FALSE(hasText(text, trimSpaces(tr("interrupt.header"))));
    XX_TEST_EXPECT_TRUE(hasText(text, "plain tip body"));
    // 可折叠消息的命中区由上一帧可见区域反推: 再渲染一帧才能读到
    XX_TEST_EXPECT_FALSE(f.render().empty());
    XX_TEST_EXPECT_EQ(f.comp->collapsibleBoxes().size(), size_t{1});
}

// ---------------------------------------------------------------------------
// 输入框上方的待处理中断行
// ---------------------------------------------------------------------------

struct InputFixture {
    TUISharedState sharedState;
    TUITheme       theme       = TUITheme::darkTheme();
    int            redrawCount = 0;
    size_t         pendingCount = 0;
    int            openCount    = 0;

    TUICtx                          ctx;
    std::shared_ptr<InputComponent> comp;

    static constexpr int kW = 100;
    static constexpr int kH = 20;

    InputFixture() {
        ctx.state          = &sharedState;
        ctx.frameState     = sharedState.readSnapshot();
        ctx.postRedraw     = [this] {
            ++redrawCount;
        };
        ctx.theme          = &theme;
        ctx.sessionId      = "session";
        ctx.viewportWidth  = kW;
        ctx.viewportHeight = kH;
        ctx.frameSize      = {kW, kH};

        InputComponent::Config cfg;
        cfg.isStreaming           = [] {
            return false;
        };
        cfg.isAwaitingInterrupt   = [] {
            return false;
        };
        cfg.canAttach             = [] {
            return false;
        };
        cfg.pendingInterruptCount = [this] {
            return pendingCount;
        };
        cfg.onOpenInterrupts      = [this] {
            ++openCount;
        };
        comp = std::make_shared<InputComponent>(ctx, std::move(cfg));
    }

    /// 渲染输入框并取回屏幕文本
    std::string render() {
        ctx.frameState = sharedState.readSnapshot();
        return renderElement(comp->Render(), kW, kH);
    }

    /// 点击待处理中断 [处理] 按钮的中心 (未渲染时返回 false)
    bool clickHandle() {
        const auto box = comp->interruptsHandleBox();
        if (box.IsEmpty()) {
            return false;
        }
        ftxui::Mouse m;
        m.button = ftxui::Mouse::Left;
        m.motion = ftxui::Mouse::Released;
        m.x      = (box.x_min + box.x_max) / 2;
        m.y      = (box.y_min + box.y_max) / 2;
        comp->OnEvent(ftxui::Event::Mouse("", m));
        return true;
    }
};

/// 没有待处理中断时不显示该行; 有中断时显示计数与 [处理], 点击触发打开列表
void test_input_interrupt_row_visibility_and_click() {
    InputFixture f;

    // 1. 没有待处理中断: 不显示该行, 命中框为空
    {
        const std::string text = f.render();
        XX_TEST_EXPECT_FALSE(
            hasText(text, trimSpaces(trf("interrupts.barTitle", size_t{1})))
        );
        XX_TEST_EXPECT_FALSE(hasText(text, trimSpaces(tr("interrupts.handle"))));
        XX_TEST_EXPECT_TRUE(f.comp->interruptsHandleBox().IsEmpty());
    }

    // 2. 有待处理中断: 显示计数与 [处理], 命中框有效
    f.pendingCount = 2;
    {
        const std::string text = f.render();
        XX_TEST_EXPECT_TRUE(
            hasText(text, trimSpaces(trf("interrupts.barTitle", size_t{2})))
        );
        XX_TEST_EXPECT_TRUE(hasText(text, trimSpaces(tr("interrupts.handle"))));
        XX_TEST_EXPECT_FALSE(f.comp->interruptsHandleBox().IsEmpty());
    }

    // 3. 点击 [处理]: 触发打开中断列表弹窗
    XX_TEST_EXPECT_TRUE(f.clickHandle());
    XX_TEST_EXPECT_EQ(f.openCount, 1);

    // 4. 处理完 (计数归零): 该行消失, 命中框清空
    f.pendingCount = 0;
    {
        const std::string text = f.render();
        XX_TEST_EXPECT_FALSE(
            hasText(text, trimSpaces(trf("interrupts.barTitle", size_t{0})))
        );
        XX_TEST_EXPECT_FALSE(hasText(text, trimSpaces(tr("interrupts.handle"))));
        XX_TEST_EXPECT_TRUE(f.comp->interruptsHandleBox().IsEmpty());
    }
}

/// 中断行渲染在待发送队列行之上
void test_input_interrupt_row_above_queue() {
    InputFixture f;
    f.pendingCount = 1;
    f.sharedState.mutate([](TUIRenderState& st) {
        TUIPendingInput pi;
        pi.id   = "q-1";
        pi.text = "queued task";
        st.pendingInputs.push_back(std::move(pi));
    });

    const std::string text         = f.render();
    const std::string interruptRow = trimSpaces(trf("interrupts.barTitle", size_t{1}));
    const std::string queueRow     = trimSpaces(trf("queue.barTitle", size_t{1}));
    const size_t      interruptPos = text.find(interruptRow);
    const size_t      queuePos     = text.find(queueRow);
    XX_TEST_EXPECT_TRUE(interruptPos != std::string::npos);
    XX_TEST_EXPECT_TRUE(queuePos != std::string::npos);
    if (interruptPos != std::string::npos && queuePos != std::string::npos) {
        XX_TEST_EXPECT_TRUE(interruptPos < queuePos);
    }
}

// ---------------------------------------------------------------------------
// 中断列表弹窗 (InterruptOverlay)
// ---------------------------------------------------------------------------

/// 造一条待处理中断 (argJson 里带 ui 描述)
agentxx::agent::WirePendingInterrupt makePending(
    int64_t                        interruptId,
    const middleware::InterruptUi& ui,
    std::string                    sessionTitle = {},
    std::string                    node         = "node",
    std::string                    handle       = "value"
) {
    agentxx::agent::WirePendingInterrupt item;
    item.agentId      = "root";
    item.sessionId    = fmt::format("sess-{}", interruptId);
    item.interruptId  = interruptId;
    item.agentType    = "agent_task";
    item.sessionTitle = std::move(sessionTitle);
    item.node         = std::move(node);
    item.handle       = std::move(handle);
    item.argJson      = utilxx_base::Json{{"ui", ui.toJson()}}.dump();
    item.createdAtMs  = 1700000000000LL;
    return item;
}

struct OverlayFixture {
    TUISharedState sharedState;
    TUITheme       theme       = TUITheme::darkTheme();
    int            redrawCount = 0;
    int            closedCount = 0;

    /// 一次提交回调的内容
    struct Submit {
        int64_t           interruptId = 0;
        bool              canceled    = false;
        utilxx_base::Json result      = utilxx_base::Json::object();
    };
    std::vector<Submit> submits;

    TUICtx                            ctx;
    std::shared_ptr<InterruptOverlay> overlay;

    static constexpr int kW = 120;
    static constexpr int kH = 40;

    OverlayFixture() {
        ctx.state          = &sharedState;
        ctx.frameState     = sharedState.readSnapshot();
        ctx.postRedraw     = [this] {
            ++redrawCount;
        };
        ctx.theme          = &theme;
        ctx.sessionId      = "session";
        ctx.viewportWidth  = kW;
        ctx.viewportHeight = kH;
        ctx.frameSize      = {kW, kH};

        overlay = std::make_shared<InterruptOverlay>(
            ctx,
            [this](
                const agentxx::agent::WirePendingInterrupt& item,
                utilxx_base::Json                           result,
                bool                                        canceled
            ) {
                Submit s;
                s.interruptId = item.interruptId;
                s.canceled    = canceled;
                s.result      = std::move(result);
                submits.push_back(std::move(s));
            }
        );
        overlay->onClose([this] {
            ++closedCount;
        });
    }

    /// 模拟服务端推送全量待处理列表
    void setPending(std::vector<agentxx::agent::WirePendingInterrupt> items) {
        sharedState.mutate([&](TUIRenderState& st) {
            st.pendingInterrupts = std::move(items);
            ++st.pendingInterruptsRevision;
        });
        ctx.frameState = sharedState.readSnapshot();
    }

    /// 按弹窗容器的摆法渲染 (弹窗居中), 取回屏幕文本
    std::string render() {
        ctx.frameState = sharedState.readSnapshot();
        return renderElement(overlay->Render() | ftxui::center, kW, kH);
    }

    /// 点击命中区域 (按区域标识与子序号; 先渲染一帧刷新可见区域)
    bool clickWhere(const std::function<bool(const UiHitRegion&)>& match) {
        render();
        auto&       scroll = overlay->scrollableForTest();
        const auto& items  = scroll.items();
        const auto& boxes  = scroll.visibleBoxes();
        for (size_t i = 0; i < items.size() && i < boxes.size(); ++i) {
            if (boxes[i].IsEmpty()) {
                continue;
            }
            for (const auto& region : items[i].hits) {
                if (!match(region)) {
                    continue;
                }
                const int lx = region.x + ((region.w > 1) ? region.w / 2 : 0);
                const int ly = region.y + ((region.h > 1) ? region.h / 2 : 0);
                ftxui::Mouse m;
                m.button = ftxui::Mouse::Left;
                m.motion = ftxui::Mouse::Released;
                m.x      = std::min(boxes[i].x_max, boxes[i].x_min + lx);
                m.y      = std::min(boxes[i].y_max, boxes[i].y_min + ly);
                return overlay->OnEvent(ftxui::Event::Mouse("", m));
            }
        }
        return false;
    }

    /// 点击指定标识的命中区域 (sub < 0 不限子序号)
    bool clickRegion(const std::string& id, int sub = -1) {
        return clickWhere([&](const UiHitRegion& r) {
            return r.id == id && (sub < 0 || r.sub == sub);
        });
    }

    /// 点击列表里第 index 条 (整项可点)
    bool clickListItem(size_t index) {
        const std::string arg = std::to_string(index);
        return clickWhere([&](const UiHitRegion& r) {
            return r.id == "select" && r.arg == arg;
        });
    }

    /// 逐个输入字符 (作用于表单里当前聚焦的控件)
    void type(const std::string& s) {
        for (char c : s) {
            overlay->OnEvent(ftxui::Event::Character(c));
        }
    }

    /// 最近一次提交的值对象 (没有提交时为空对象)
    const utilxx_base::Json& lastValues() const {
        static const utilxx_base::Json empty = utilxx_base::Json::object();
        if (submits.empty() || !submits.back().result.is_object()
            || !submits.back().result.contains("values")) {
            return empty;
        }
        return submits.back().result["values"];
    }
};

/// 空列表: 标题显示 0 条与空提示; Enter 不切换表单; Esc 关闭弹窗
void test_overlay_list_empty() {
    OverlayFixture f;
    const std::string text = f.render();
    XX_TEST_EXPECT_TRUE(hasText(text, trf("interrupts.title", size_t{0})));
    XX_TEST_EXPECT_TRUE(hasText(text, trimSpaces(tr("interrupts.empty"))));

    // 空列表按 Enter 不进入表单
    f.overlay->OnEvent(ftxui::Event::Return);
    XX_TEST_EXPECT_FALSE(f.overlay->inFormModeForTest());

    // Esc 请求关闭: flushClose 之后才回调 onClose
    f.overlay->OnEvent(ftxui::Event::Escape);
    XX_TEST_EXPECT_TRUE(f.overlay->closeRequested());
    XX_TEST_EXPECT_EQ(f.closedCount, 0);
    f.overlay->flushClose();
    XX_TEST_EXPECT_EQ(f.closedCount, 1);
}

/// 列表项内容: 源会话标题 (空则会话 id) / agent 类型 / 节点与 handle / 描述概要
void test_overlay_list_items() {
    OverlayFixture f;
    f.setPending({
        makePending(
            11,
            middleware::preset::permissionCard("read_file", "filesystem_read", "/tmp/x.txt"),
            "会话甲",
            "perm",
            "ask"
        ),
        makePending(
            12,
            middleware::preset::inputForm(
                {middleware::preset::InputSpec{.label = "确认要写入吗"}}
            ),
            "",
            "write",
            ""
        ),
    });

    const std::string text = f.render();
    XX_TEST_EXPECT_TRUE(hasText(text, trf("interrupts.title", size_t{2})));
    // 第一条: 会话标题 + agent 类型 + 节点 / handle + 权限卡片的目标路径
    XX_TEST_EXPECT_TRUE(hasText(text, "会话甲"));
    XX_TEST_EXPECT_TRUE(hasText(text, "[agent_task]"));
    XX_TEST_EXPECT_TRUE(hasText(text, "perm/ask"));
    XX_TEST_EXPECT_TRUE(hasText(text, "/tmp/x.txt"));
    // 第二条: 没有标题时显示会话 id; 概要取描述里的首个内容块
    XX_TEST_EXPECT_TRUE(hasText(text, "sess-12"));
    XX_TEST_EXPECT_TRUE(hasText(text, "确认要写入吗"));
    // 同屏只有当前选中那条带选中标记
    XX_TEST_EXPECT_EQ(countOccurrences(text, "▸"), size_t{1});
    XX_TEST_EXPECT_EQ(f.overlay->selectedIndexForTest(), size_t{0});
}

/// 上下键移动选中 (首尾循环), Enter 打开选中那条的表单
void test_overlay_selection_and_open_form() {
    OverlayFixture f;
    f.setPending({
        makePending(
            21,
            middleware::preset::inputForm(
                {middleware::preset::InputSpec{.label = "first"}}
            ),
            "S1",
            "nodeA",
            "value"
        ),
        makePending(
            22,
            middleware::preset::inputForm(
                {middleware::preset::InputSpec{.label = "second"}}
            ),
            "S2",
            "nodeB",
            "value"
        ),
    });
    f.render();
    XX_TEST_EXPECT_EQ(f.overlay->selectedIndexForTest(), size_t{0});

    f.overlay->OnEvent(ftxui::Event::ArrowDown);
    XX_TEST_EXPECT_EQ(f.overlay->selectedIndexForTest(), size_t{1});
    // 末项再向下回到第一项
    f.overlay->OnEvent(ftxui::Event::ArrowDown);
    XX_TEST_EXPECT_EQ(f.overlay->selectedIndexForTest(), size_t{0});
    // 首项向上回到末项
    f.overlay->OnEvent(ftxui::Event::ArrowUp);
    XX_TEST_EXPECT_EQ(f.overlay->selectedIndexForTest(), size_t{1});

    // 选中标记跟着选中项走
    const std::string listText = f.render();
    XX_TEST_EXPECT_EQ(countOccurrences(listText, "▸"), size_t{1});
    const size_t markPos  = listText.find("▸");
    const size_t secondAt = listText.find("S2");
    const size_t firstAt  = listText.find("S1");
    XX_TEST_EXPECT_TRUE(markPos != std::string::npos);
    XX_TEST_EXPECT_TRUE(secondAt != std::string::npos && firstAt != std::string::npos);
    if (markPos != std::string::npos && secondAt != std::string::npos
        && firstAt != std::string::npos) {
        // 选中标记在第二项所在行附近 (第一项之后)
        XX_TEST_EXPECT_TRUE(markPos < secondAt);
        XX_TEST_EXPECT_TRUE(firstAt < markPos);
    }

    // Enter 打开选中那条的表单
    f.overlay->OnEvent(ftxui::Event::Return);
    XX_TEST_EXPECT_TRUE(f.overlay->inFormModeForTest());
    XX_TEST_EXPECT_EQ(f.overlay->openInterruptIdForTest(), int64_t{22});
    const std::string formText = f.render();
    XX_TEST_EXPECT_TRUE(hasText(formText, trimSpaces(tr("interrupts.formTitle"))));
    // 表单里有描述内容与来源会话
    XX_TEST_EXPECT_TRUE(hasText(formText, "second"));
    XX_TEST_EXPECT_TRUE(hasText(formText, "S2"));
    // 列表模式的标题不再出现
    XX_TEST_EXPECT_FALSE(hasText(formText, trf("interrupts.title", size_t{2})));
}

/// 点击列表项直接打开它的表单
void test_overlay_click_list_item_opens_form() {
    OverlayFixture f;
    f.setPending({
        makePending(31, middleware::preset::inputForm({}), "SA", "nodeA", "value"),
        makePending(32, middleware::preset::inputForm({}), "SB", "nodeB", "value"),
    });
    XX_TEST_EXPECT_TRUE(f.clickListItem(1));
    XX_TEST_EXPECT_TRUE(f.overlay->inFormModeForTest());
    XX_TEST_EXPECT_EQ(f.overlay->openInterruptIdForTest(), int64_t{32});
    XX_TEST_EXPECT_EQ(f.overlay->selectedIndexForTest(), size_t{1});
}

/// 文本控件: 输入替换缺省值, Enter 提交整份表单 (结果 {"values": {id: 值}})
void test_overlay_form_text_submit() {
    OverlayFixture f;
    f.setPending({makePending(
        41,
        middleware::preset::inputForm(
            {middleware::preset::InputSpec{
                .label        = "name?",
                .type         = "string",
                .defaultValue = "old",
            }}
        ),
        "S"
    )});

    f.render();
    f.overlay->OnEvent(ftxui::Event::Return);
    XX_TEST_EXPECT_TRUE(f.overlay->inFormModeForTest());

    // 首次输入会替换缺省值
    f.type("hello");
    const std::string editingText = f.render();
    XX_TEST_EXPECT_TRUE(hasText(editingText, "hello"));
    XX_TEST_EXPECT_FALSE(hasText(editingText, "old"));

    f.overlay->OnEvent(ftxui::Event::Return);
    XX_TEST_EXPECT_EQ(f.submits.size(), size_t{1});
    if (!f.submits.empty()) {
        XX_TEST_EXPECT_FALSE(f.submits[0].canceled);
        XX_TEST_EXPECT_EQ(f.submits[0].interruptId, int64_t{41});
        const auto& values = f.lastValues();
        XX_TEST_EXPECT_TRUE(values.is_object() && values.contains("value"));
        if (values.is_object() && values.contains("value")) {
            XX_TEST_EXPECT_EQ(values["value"].get<std::string>(), std::string{"hello"});
        }
    }
    // 提交后回到列表模式
    XX_TEST_EXPECT_FALSE(f.overlay->inFormModeForTest());
}

/// 竖排选择 + 勾选控件: 方向键改选中, Tab 移焦点, 空格翻转, 一次提交全部控件值
void test_overlay_form_controls_keyboard() {
    middleware::InterruptUi ui;
    ui.blocks.push_back(middleware::preset::selectControl(
        "mode",
        {middleware::preset::option("a", "A"), middleware::preset::option("b", "B")},
        "mode",
        {},
        "a"
    ));
    ui.blocks.push_back(middleware::preset::checkboxControl("opt", "opt", {}, false));
    ui.blocks.push_back(middleware::preset::submitBlock());

    OverlayFixture f;
    f.setPending({makePending(51, ui, "S")});
    f.render();
    f.overlay->OnEvent(ftxui::Event::Return);

    // 第一个控件是选择列表: 焦点已在它上面, 向下改成第二项
    f.overlay->OnEvent(ftxui::Event::ArrowDown);
    // Tab 移到勾选框, 空格勾上
    f.overlay->OnEvent(ftxui::Event::Tab);
    f.overlay->OnEvent(ftxui::Event::Character(" "));
    // Enter 提交整份表单
    f.overlay->OnEvent(ftxui::Event::Return);

    XX_TEST_EXPECT_EQ(f.submits.size(), size_t{1});
    if (!f.submits.empty()) {
        const auto& values = f.lastValues();
        XX_TEST_EXPECT_TRUE(values.is_object() && values.contains("mode") && values.contains("opt"));
        if (values.is_object() && values.contains("mode") && values.contains("opt")) {
            XX_TEST_EXPECT_EQ(values["mode"].get<std::string>(), std::string{"b"});
            XX_TEST_EXPECT_EQ(values["opt"].get<bool>(), true);
        }
    }
    XX_TEST_EXPECT_FALSE(f.overlay->inFormModeForTest());
}

/// 数值控件: 校验不通过时不提交并显示提示, 改成合法值后可以提交
void test_overlay_form_number_validation() {
    middleware::InterruptUi ui;
    ui.blocks.push_back(
        middleware::preset::numberControl("num", "num", {}, 0.0, /*integer=*/true)
    );
    ui.blocks.push_back(middleware::preset::submitBlock());

    OverlayFixture f;
    f.setPending({makePending(61, ui, "S")});
    f.render();
    f.overlay->OnEvent(ftxui::Event::Return);
    XX_TEST_EXPECT_TRUE(f.overlay->inFormModeForTest());

    // 清空输入后回车: 校验不通过, 不发起提交, 仍停在表单里
    f.overlay->OnEvent(ftxui::Event::Backspace);
    f.overlay->OnEvent(ftxui::Event::Return);
    XX_TEST_EXPECT_EQ(f.submits.size(), size_t{0});
    XX_TEST_EXPECT_TRUE(f.overlay->inFormModeForTest());
    XX_TEST_EXPECT_TRUE(hasText(f.render(), trimSpaces(tr("ui.invalidNumber"))));

    // 填回合法整数后提交成功
    f.type("5");
    f.overlay->OnEvent(ftxui::Event::Return);
    XX_TEST_EXPECT_EQ(f.submits.size(), size_t{1});
    if (!f.submits.empty()) {
        const auto& values = f.lastValues();
        XX_TEST_EXPECT_TRUE(values.is_object() && values.contains("num"));
        if (values.is_object() && values.contains("num")) {
            XX_TEST_EXPECT_EQ(values["num"].get<int64_t>(), int64_t{5});
        }
    }
}

/// 确认/取消行: 点 [取消] 回传 canceled, 点 [确认] 回传空 values
void test_overlay_form_submit_and_cancel_buttons() {
    OverlayFixture f;
    // 不含输入项的表单只有确认/取消行
    f.setPending({makePending(71, middleware::preset::inputForm({}), "S")});
    f.render();
    f.overlay->OnEvent(ftxui::Event::Return);
    XX_TEST_EXPECT_TRUE(f.overlay->inFormModeForTest());

    XX_TEST_EXPECT_TRUE(f.clickRegion(std::string{kFormCancelActionId}));
    XX_TEST_EXPECT_EQ(f.submits.size(), size_t{1});
    if (!f.submits.empty()) {
        XX_TEST_EXPECT_TRUE(f.submits[0].canceled);
        XX_TEST_EXPECT_EQ(f.submits[0].interruptId, int64_t{71});
    }
    XX_TEST_EXPECT_FALSE(f.overlay->inFormModeForTest());

    // 再次打开, 点 [确认]: 没有控件时 values 为空对象
    f.overlay->OnEvent(ftxui::Event::Return);
    XX_TEST_EXPECT_TRUE(f.overlay->inFormModeForTest());
    XX_TEST_EXPECT_TRUE(f.clickRegion(std::string{kFormSubmitActionId}));
    XX_TEST_EXPECT_EQ(f.submits.size(), size_t{2});
    if (f.submits.size() >= 2) {
        XX_TEST_EXPECT_FALSE(f.submits[1].canceled);
        XX_TEST_EXPECT_EQ(f.submits[1].interruptId, int64_t{71});
        const auto& values = f.lastValues();
        XX_TEST_EXPECT_TRUE(values.is_object() && values.empty());
    }
    XX_TEST_EXPECT_FALSE(f.overlay->inFormModeForTest());
}

/// 点击即提交的按钮 (一问一答): 点候选项直接回传结果
void test_overlay_commit_on_pick() {
    middleware::preset::ConfirmCardOptions opts;
    opts.title = "Continue?";
    const auto ui = middleware::preset::confirmCard(opts);

    OverlayFixture f;
    f.setPending({makePending(81, ui, "S")});
    f.render();
    f.overlay->OnEvent(ftxui::Event::Return);
    const std::string formText = f.render();
    XX_TEST_EXPECT_TRUE(hasText(formText, "Continue?"));
    XX_TEST_EXPECT_TRUE(hasText(formText, trimSpaces(tr("interrupt.yes"))));
    XX_TEST_EXPECT_TRUE(hasText(formText, trimSpaces(tr("interrupt.no"))));

    // 点 [是] (strconv 控件的第 0 个候选)
    XX_TEST_EXPECT_TRUE(f.clickRegion("allow", 0));
    XX_TEST_EXPECT_EQ(f.submits.size(), size_t{1});
    if (!f.submits.empty()) {
        XX_TEST_EXPECT_FALSE(f.submits[0].canceled);
        const auto& values = f.lastValues();
        XX_TEST_EXPECT_TRUE(values.is_object() && values.contains("allow"));
        if (values.is_object() && values.contains("allow")) {
            XX_TEST_EXPECT_EQ(values["allow"].get<std::string>(), std::string{"true"});
        }
    }
    XX_TEST_EXPECT_FALSE(f.overlay->inFormModeForTest());
}

/// 权限卡片的表单头部: 描述自带头行分段 (权限标记 + 工具名 + 权限名)
void test_overlay_permission_form_header() {
    OverlayFixture f;
    f.setPending({makePending(
        91,
        middleware::preset::permissionCard("read_file", "filesystem_read", "/tmp/x.txt"),
        "S"
    )});
    f.render();
    f.overlay->OnEvent(ftxui::Event::Return);

    const std::string text = f.render();
    XX_TEST_EXPECT_TRUE(hasText(text, trimSpaces(tr("interrupt.permissionBadge"))));
    XX_TEST_EXPECT_TRUE(hasText(text, "read_file"));
    XX_TEST_EXPECT_TRUE(hasText(text, trimSpaces(tr("interrupt.permission.read"))));
    XX_TEST_EXPECT_TRUE(hasText(text, "/tmp/x.txt"));
    XX_TEST_EXPECT_TRUE(hasText(text, trimSpaces(tr("interrupt.remember"))));
    XX_TEST_EXPECT_TRUE(hasText(text, trimSpaces(tr("interrupt.fullAuth"))));
    XX_TEST_EXPECT_TRUE(hasText(text, trimSpaces(tr("interrupt.allow"))));
    XX_TEST_EXPECT_TRUE(hasText(text, trimSpaces(tr("interrupt.deny"))));
}

/// 描述缺失或解析失败: 表单给出诊断行, Esc 退回列表
void test_overlay_form_missing_descriptor() {
    // 1. 参数里没有 ui 字段
    {
        OverlayFixture f;
        auto           item = makePending(101, middleware::InterruptUi{}, "S");
        item.argJson        = "{}";
        f.setPending({std::move(item)});
        f.render();
        f.overlay->OnEvent(ftxui::Event::Return);
        XX_TEST_EXPECT_TRUE(f.overlay->inFormModeForTest());
        XX_TEST_EXPECT_TRUE(hasText(f.render(), trimSpaces(tr("interrupt.noDescriptor"))));
        // Esc 只退回列表, 不关闭弹窗
        f.overlay->OnEvent(ftxui::Event::Escape);
        XX_TEST_EXPECT_FALSE(f.overlay->inFormModeForTest());
        XX_TEST_EXPECT_FALSE(f.overlay->closeRequested());
        XX_TEST_EXPECT_TRUE(hasText(f.render(), trf("interrupts.title", size_t{1})));
    }
    // 2. 参数不是合法 JSON: 同样按缺失描述处理, 不崩溃
    {
        OverlayFixture f;
        auto           item = makePending(102, middleware::InterruptUi{}, "S");
        item.argJson        = "not json";
        f.setPending({std::move(item)});
        f.render();
        f.overlay->OnEvent(ftxui::Event::Return);
        XX_TEST_EXPECT_TRUE(f.overlay->inFormModeForTest());
        XX_TEST_EXPECT_TRUE(hasText(f.render(), trimSpaces(tr("interrupt.noDescriptor"))));
    }
}

/// 打开的那条中断从服务端列表消失 (已处理/失效): 退回列表模式
void test_overlay_form_closes_when_item_removed() {
    OverlayFixture f;
    auto           first  = makePending(111, middleware::preset::inputForm({}), "S1");
    auto           second = makePending(112, middleware::preset::inputForm({}), "S2");
    f.setPending({first, second});
    f.render();
    f.overlay->OnEvent(ftxui::Event::Return);
    XX_TEST_EXPECT_TRUE(f.overlay->inFormModeForTest());
    XX_TEST_EXPECT_EQ(f.overlay->openInterruptIdForTest(), int64_t{111});

    // 服务端重推全量列表: 正在看的那条已经不在了
    f.setPending({second});
    const std::string text = f.render();
    XX_TEST_EXPECT_FALSE(f.overlay->inFormModeForTest());
    XX_TEST_EXPECT_EQ(f.overlay->openInterruptIdForTest(), int64_t{0});
    // 回到列表: 剩下的那条还在
    XX_TEST_EXPECT_TRUE(hasText(text, trf("interrupts.title", size_t{1})));
    XX_TEST_EXPECT_TRUE(hasText(text, "S2"));
    XX_TEST_EXPECT_FALSE(hasText(text, "S1"));
}

/// 列表变短后选中位置夹回有效范围
void test_overlay_selection_clamped_when_list_shrinks() {
    OverlayFixture f;
    auto           first  = makePending(121, middleware::preset::inputForm({}), "SA");
    auto           second = makePending(122, middleware::preset::inputForm({}), "SB");
    f.setPending({first, second});
    f.render();
    f.overlay->OnEvent(ftxui::Event::ArrowDown);
    XX_TEST_EXPECT_EQ(f.overlay->selectedIndexForTest(), size_t{1});

    // 第一条处理完: 只剩一条, 选中位置落回第一条
    f.setPending({second});
    const std::string text = f.render();
    XX_TEST_EXPECT_TRUE(hasText(text, "SB"));
    XX_TEST_EXPECT_FALSE(hasText(text, "SA"));
    XX_TEST_EXPECT_EQ(f.overlay->selectedIndexForTest(), size_t{0});
    f.overlay->OnEvent(ftxui::Event::Return);
    XX_TEST_EXPECT_TRUE(f.overlay->inFormModeForTest());
    XX_TEST_EXPECT_EQ(f.overlay->openInterruptIdForTest(), int64_t{122});
}

// ---------------------------------------------------------------------------
// 客户端接收全量待处理列表 (WirePendingInterrupts)
// ---------------------------------------------------------------------------

/// 收到全量列表后整份替换共享状态; 修订号跟着服务端更新
void test_peer_pending_interrupts_updates_state() {
    asio::io_context   io;
    TUIClientAgentIO   client(io.get_executor(), "test_session");

    agentxx::agent::WirePendingInterrupts first;
    first.revision = 3;
    first.items.push_back(makePending(
        131,
        middleware::preset::permissionCard("read_file", "filesystem_read", "/tmp/a"),
        "S1"
    ));
    first.items.push_back(makePending(132, middleware::preset::inputForm({}), "S2"));
    client.onPeerMessage(agentxx::agent::WireMessage{first});
    {
        auto snap = client.sharedState().snapshot();
        XX_TEST_EXPECT_EQ(snap->pendingInterrupts.size(), size_t{2});
        XX_TEST_EXPECT_EQ(snap->pendingInterruptsRevision, uint64_t{3});
        if (snap->pendingInterrupts.size() == 2) {
            XX_TEST_EXPECT_EQ(snap->pendingInterrupts[0].interruptId, int64_t{131});
            XX_TEST_EXPECT_EQ(snap->pendingInterrupts[0].sessionTitle, std::string{"S1"});
            XX_TEST_EXPECT_EQ(snap->pendingInterrupts[1].sessionTitle, std::string{"S2"});
        }
    }

    // 处理完一条后服务端重推: 列表整份替换, 修订号加一
    agentxx::agent::WirePendingInterrupts second;
    second.revision = 4;
    second.items.push_back(first.items[1]);
    client.onPeerMessage(agentxx::agent::WireMessage{second});
    {
        auto snap = client.sharedState().snapshot();
        XX_TEST_EXPECT_EQ(snap->pendingInterrupts.size(), size_t{1});
        XX_TEST_EXPECT_EQ(snap->pendingInterruptsRevision, uint64_t{4});
        if (!snap->pendingInterrupts.empty()) {
            XX_TEST_EXPECT_EQ(snap->pendingInterrupts[0].interruptId, int64_t{132});
        }
    }

    // 全部处理完: 空列表
    agentxx::agent::WirePendingInterrupts third;
    third.revision = 5;
    client.onPeerMessage(agentxx::agent::WireMessage{third});
    {
        auto snap = client.sharedState().snapshot();
        XX_TEST_EXPECT_TRUE(snap->pendingInterrupts.empty());
        XX_TEST_EXPECT_EQ(snap->pendingInterruptsRevision, uint64_t{5});
    }
}

} // namespace

TestResult testTuiInterrupt() {
    g_tui_interrupt_passed = 0;
    g_tui_interrupt_failed = 0;

    auto savedLang = TUISettings::instance().language();
    TUISettings::instance().setLanguage(TuiLanguage::ZhCn);

    // 消息列表里的中断提示
    test_tip_interrupt_pending();
    test_tip_interrupt_state_texts();
    test_tip_interrupt_update_message();
    test_plain_tip_still_collapsible();
    // 输入框上方的待处理中断行
    test_input_interrupt_row_visibility_and_click();
    test_input_interrupt_row_above_queue();
    // 中断列表弹窗
    test_overlay_list_empty();
    test_overlay_list_items();
    test_overlay_selection_and_open_form();
    test_overlay_click_list_item_opens_form();
    test_overlay_form_text_submit();
    test_overlay_form_controls_keyboard();
    test_overlay_form_number_validation();
    test_overlay_form_submit_and_cancel_buttons();
    test_overlay_commit_on_pick();
    test_overlay_permission_form_header();
    test_overlay_form_missing_descriptor();
    test_overlay_form_closes_when_item_removed();
    test_overlay_selection_clamped_when_list_shrinks();
    // 全量待处理列表的接收
    test_peer_pending_interrupts_updates_state();

    TUISettings::instance().setLanguage(savedLang);

    return TestResult{g_tui_interrupt_passed, g_tui_interrupt_failed};
}

} // namespace test
} // namespace agentxx
