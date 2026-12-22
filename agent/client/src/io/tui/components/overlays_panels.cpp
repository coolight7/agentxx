#include "agentxx-client/io/tui/components/overlays.h"
#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx-client/io/tui/framework/json_hash.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/plugin_ui_items.h"
#include "agentxx-client/io/tui/surface.h"
#include "agentxx-client/io/tui/text_layout.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/util/exception.h"
#include "ftxui/component/component.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/terminal.hpp"
#include "pluginxx/ui.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include "fmt/format.h"
#include <algorithm>
#include <filesystem>
#include <markdown/dom_builder.hpp>
#include <markdown/parser.hpp>
#include <markdown/state_diagram.hpp>
#include <markdown/text_utils.hpp>

#if XX_IS_WIN_D
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif XX_IS_MACOS_D || XX_IS_IOS_D
#include <mach-o/dyld.h> // _NSGetExecutablePath
#include <vector>
#endif

#include "overlays_internal.h"

namespace agentxx::client {

using namespace ftxui;

// ---------------------------------------------------------------------------
// 弹窗  面性风格外框见 [surface.h](/agent/client/include/agentxx-client/io/tui/surface.h):
// 标题栏/内容区/底部提示栏以不同背景色区分, 不使用边框与分割线。
// ---------------------------------------------------------------------------

using namespace agentxx::client::overlay_detail;

// 待发队列与上下文弹窗: PendingInputsOverlay / ContextOverlay

// ---------------------------------------------------------------------------
// PendingInputsOverlay
// ---------------------------------------------------------------------------

Element PendingInputsOverlay::OnRender() {
    const auto& st    = *ctx_.frameState;
    const auto& theme = *ctx_.theme;

    // 帧首清空命中表: 本帧未渲染出来的按钮 (空列表时没有删除按钮/条目) 不会命中
    hits_.beginFrame();

    const auto surface = TuiSurfaceStyle::fromTheme(theme);

    // 标题栏右侧 "清空" 按钮; 标题栏: 左侧标题文字 (面性风格: 标题栏整体背景色区分)
    Element clearBtn = hits_.add(
        text(fmt::format(" {} ", tr("queue.clear"))) | bgcolor(theme.buttonBgColor)
            | color(theme.buttonTextColor) | bold,
        HitInfo{HitInfo::Kind::Clear, {}}
    );
    Element header = tuiSurfaceHeaderRow(
        dbox({
            text(tr("queue.title")) | bold | center | color(surface.title),
            hbox({
                filler(),
                std::move(clearBtn),
            }),
        }),
        surface.header
    );

    Elements items;
    if (st.pendingInputs.empty()) {
        items.push_back(text(tr("queue.empty")) | theme.dim());
    }
    for (const auto& pi : st.pendingInputs) {
        // 删除按钮登记在条目之前: 命中查询按登记顺序返回首个匹配项, 因此删除优先于
        // 条目本体 (条目命中 = 展开/折叠)
        Element delBtn = hits_.add(
            text(" ✕ ") | bgcolor(theme.buttonBgColor) | color(theme.buttonTextColor),
            HitInfo{HitInfo::Kind::Delete, pi.id}
        );
        Element body = pi.expanded ? paragraph(pi.text) | flex
                                   : text(oneLinePreview(pi.text)) | color(theme.userColor) | flex;
        // 多模态排队项: 标题行后缀附件计数, 不展示 Base64 内容
        if (!pi.attachments.empty()) {
            body = hbox({
                std::move(body),
                text(trf("queue.attachCount", pi.attachments.size())) | color(theme.accentColor),
            });
        }
        Element row = pi.expanded ? hbox({
                          text("- ") | color(theme.hintColor),
                          std::move(body),
                          std::move(delBtn),
                      })
                                  : hbox({
                                      text("+ ") | color(theme.userColor),
                                      std::move(body),
                                      std::move(delBtn),
                                  });
        items.push_back(hits_.add(std::move(row), HitInfo{HitInfo::Kind::Item, pi.id}));
    }

    const int maxVisible = std::max(5, ctx_.terminalSize().dimy / 2);
    return tuiSurfaceFrame(
               surface,
               std::move(header),
               vbox(std::move(items)) | yframe | vscroll_indicator
                   | size(HEIGHT, LESS_THAN, maxVisible),
               tuiSurfaceFooterBar(tr("queue.hint"), surface.hint, surface.footer)
           )
           | size(WIDTH, LESS_THAN, 70) | size(WIDTH, GREATER_THAN, 40);
}

bool PendingInputsOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        if (onClose_) {
            onClose_();
        }
        return true;
    }
    if (event.is_mouse() && handleClick(event.mouse())) {
        ctx_.postRedraw();
        return true;
    }
    return true;
}

bool PendingInputsOverlay::handleClick(const Mouse& mouse) {
    const auto* hit = hits_.findClick(mouse);
    if (hit == nullptr) {
        return false;
    }
    const auto& info = hit->payload;

    if (info.kind == HitInfo::Kind::Clear) {
        if (onClear_) {
            onClear_();
        }
        ctx_.state->mutate([](TUIRenderState& st) {
            st.pendingInputs.clear();
        });
        if (onClose_) {
            onClose_();
        }
        return true;
    }

    // 条目: 按条目 id 定位 (列表重建后行下标可能变化)
    ctx_.state->mutate([&](TUIRenderState& st) {
        for (auto it = st.pendingInputs.begin(); it != st.pendingInputs.end(); ++it) {
            if (it->id != info.itemId) {
                continue;
            }
            if (info.kind == HitInfo::Kind::Delete) {
                if (onDeleteItem_) {
                    onDeleteItem_(info.itemId);
                }
                st.pendingInputs.erase(it);
            } else {
                it->expanded = !it->expanded;
            }
            return;
        }
    });
    return true;
}

ftxui::Box PendingInputsOverlay::boxOf(HitInfo::Kind kind, std::string_view itemId) const {
    for (const auto& entry : hits_.entries()) {
        if (entry.payload.kind != kind) {
            continue;
        }
        if (!itemId.empty() && entry.payload.itemId != itemId) {
            continue;
        }
        return *entry.box;
    }
    return agentxx::client::kNoBox;
}

// ---------------------------------------------------------------------------
// ContextOverlay
// ---------------------------------------------------------------------------

namespace {

/// 从消息 JSON 提取 role 字符串 (缺失时返回空串)
std::string ctxMsgRole(const utilxx_base::Json& m) {
    return m.value("role", std::string{});
}

/// 从消息 JSON 提取 tool_calls 名称列表 (缺失/非数组返回空)
/// 用于折叠头预览与展开体摘要行
std::vector<std::string> ctxMsgToolNames(const utilxx_base::Json& m) {
    std::vector<std::string> names;
    if (!m.contains("tool_calls")) {
        return names;
    }
    const auto& tcs = m["tool_calls"];
    if (!tcs.is_array()) {
        return names;
    }
    names.reserve(tcs.size());
    for (const auto& tc : tcs) {
        if (tc.is_object() && tc.contains("name")) {
            names.push_back(tc.value("name", std::string{}));
        }
    }
    return names;
}

/// 消息角色 → 主题颜色 (与消息列表一致)
ftxui::Color ctxRoleColor(const TUITheme& theme, std::string_view role) {
    if (role == "user") {
        return theme.userColor;
    }
    if (role == "system") {
        return theme.systemColor;
    }
    if (role == "tool") {
        return theme.toolColor;
    }
    return theme.assistantColor;
}

} // namespace

std::vector<ScrollItem> ContextOverlay::buildItems() {
    const auto& theme   = *ctx_.theme;
    const auto& msgsPtr = ctx_.frameState->contextMessages;

    // 子项下标 -> 消息下标 映射随本帧子项列表一起重建 (与 Scrollable 保存的
    // visibleBoxes 一一对应, 供鼠标点击命中换算被点击的消息)
    itemMessages_.clear();

    std::vector<ScrollItem> items;
    if (!msgsPtr || !msgsPtr->is_array() || msgsPtr->empty()) {
        itemMessages_.push_back(kNoMessage);
        items.push_back(ScrollItem{text(tr("ctx.empty")) | theme.dim(), true});
        return items;
    }

    const auto& msgs = *msgsPtr;
    items.reserve(msgs.size() * 2 + 1);
    for (size_t i = 0; i < msgs.size(); ++i) {
        const auto& m         = msgs[i];
        const auto  role      = ctxMsgRole(m);
        const Color roleColor = ctxRoleColor(theme, role);
        const bool  expanded  = expandedKeys_.contains(hashJsonValue(m));

        itemMessages_.push_back(i);
        items.push_back(ScrollItem{buildMessageHeader(m, expanded, roleColor), false});
        if (expanded) {
            itemMessages_.push_back(kNoMessage);
            items.push_back(ScrollItem{buildMessageBody(m), false});
        }
    }
    return items;
}

std::vector<ftxui::Box> ContextOverlay::headerBoxes() const {
    // 由 Scrollable 上一帧的可见子项区域反推各消息折叠头的屏幕区域 (载荷 =
    // 消息下标): 未被布局的子项 (视口外) 区域为空, 点击不会误命中
    const auto&             msgsPtr = ctx_.frameState->contextMessages;
    const size_t            nMsgs   = (msgsPtr && msgsPtr->is_array()) ? msgsPtr->size() : 0;
    std::vector<ftxui::Box> boxes(nMsgs, agentxx::client::kNoBox);

    const auto&  vboxes = scrollable_->visibleBoxes();
    const size_t n      = std::min(vboxes.size(), itemMessages_.size());
    for (size_t i = 0; i < n; ++i) {
        const size_t msgIndex = itemMessages_[i];
        if (msgIndex < boxes.size() && !vboxes[i].IsEmpty()) {
            boxes[msgIndex] = vboxes[i];
        }
    }
    return boxes;
}

size_t ContextOverlay::headerMessageAt(int x, int y) const {
    // 命中判定用 Scrollable 上一帧的可见子项区域 (与用户当前看到的屏幕内容
    // 一致; 本组件每帧重建子项元素, 该区域与本帧子项列表同源)。
    //
    // 不能用子项元素自带的 reflect 命中框: Scrollable 测量子项高度时以
    // "测量用临时大框" (局部坐标: x = 0..内容宽, y = 0..很大) 调用 SetBox,
    // 之后只有视口内的子项会被重新定位到真实屏幕坐标 —— 视口外 (上方/下方)
    // 的子项残留测量大框, 该框的局部坐标与弹窗屏幕坐标部分重叠, 于是点击会
    // 命中到看不见的消息 (命中的是消息列表中靠前的那条, 与长消息滚动后尤为
    // 明显)。可见子项区域仅在子项真正被定位时写入, 视口外恒为空, 无此问题。
    const auto&  boxes = scrollable_->visibleBoxes();
    const size_t n     = std::min(boxes.size(), itemMessages_.size());
    for (size_t i = 0; i < n; ++i) {
        if (itemMessages_[i] == kNoMessage || boxes[i].IsEmpty()) {
            continue;
        }
        if (boxes[i].Contain(x, y)) {
            return itemMessages_[i];
        }
    }
    return kNoMessage;
}

size_t ContextOverlay::firstVisibleHeaderMessage() const {
    // 子项按列表顺序 (自上而下) 排列, 首个非空区域即视口内最上方的折叠头
    const auto&  boxes = scrollable_->visibleBoxes();
    const size_t n     = std::min(boxes.size(), itemMessages_.size());
    for (size_t i = 0; i < n; ++i) {
        if (itemMessages_[i] != kNoMessage && !boxes[i].IsEmpty()) {
            return itemMessages_[i];
        }
    }
    return kNoMessage;
}

ftxui::Element ContextOverlay::buildMessageHeader(
    const utilxx_base::Json& m,
    bool                     expanded,
    const Color&             roleColor
) {
    const auto& theme     = *ctx_.theme;
    const auto  role      = ctxMsgRole(m);
    const int   maxW      = std::max(1, scrollable_->contentWidth());
    const auto  toolNames = ctxMsgToolNames(m);

    // 前缀列数: "+ " + "[role] " + 可选 "tool_calls: N " 标记 (窄屏时
    // 预览预算保底, 超出部分由 xflex_shrink 右缘裁剪处理)
    int prefixCols = 3 + static_cast<int>(markdown::utf8_display_width(role));
    if (!toolNames.empty()) {
        prefixCols += 12; // "tool_calls: N " 粗估列数
    }
    const int budget = collapsedPreviewBudget(maxW, prefixCols);

    std::string preview;
    if (!toolNames.empty()) {
        // tool_calls 消息: 预览工具名列表 (折叠/展开头均显示, 便于快速定位)
        std::string names;
        for (size_t k = 0; k < toolNames.size(); ++k) {
            if (k > 0) {
                names += ", ";
            }
            names += toolNames[k];
        }
        preview = fmt::format("tool_calls: {}", names);
    } else {
        preview = oneLinePreview(m.value("content", std::string{}), static_cast<size_t>(budget));
    }

    Element head = hbox({
        text(expanded ? "- " : "+ ") | color(theme.hintColor),
        text(fmt::format("[{}] ", role)) | color(roleColor) | bold,
        text(preview) | color(theme.normalColor) | xflex_shrink,
    });
    // 折叠头整行可点 (命中区域由事件处理时按 Scrollable 可见子项区域换算:
    // 见 headerMessageAt —— 此处不附加 reflect 命中框)
    return head;
}

ftxui::Element ContextOverlay::buildMessageBody(const utilxx_base::Json& m) {
    const auto& theme = *ctx_.theme;

    // 摘要行: 完整字段清单 (role + content 长度 + tool_calls 数 + 其余字段),
    // 便于不展开也能了解该消息的结构
    std::string summary = " ";
    {
        const auto toolNames = ctxMsgToolNames(m);
        const auto content   = m.value("content", std::string{});
        summary += fmt::format("content[{}] tool_calls[{}]", content.size(), toolNames.size());
        std::vector<std::string> extra;
        for (const auto& kv : m.items()) {
            const auto& k = kv.first;
            if (k == "role" || k == "content" || k == "tool_calls") {
                continue;
            }
            extra.push_back(k);
        }
        if (!extra.empty()) {
            std::string joined;
            for (size_t k = 0; k < extra.size(); ++k) {
                if (k > 0) {
                    joined += ',';
                }
                joined += extra[k];
            }
            summary += " +" + joined;
        }
    }

    // 完整、原始的 JSON 展示 (美化 2 空格缩进; dump 对任意合法 Json 都不会失败)
    const std::string jsonText = m.dump(2);

    return vbox({
        text(summary) | color(theme.hintColor),
        paragraph(jsonText) | color(theme.normalColor),
    });
}

Element ContextOverlay::OnRender() {
    const auto& theme    = *ctx_.theme;
    const auto& msgsPtr  = ctx_.frameState->contextMessages;
    const auto  termSize = ctx_.terminalSize();

    const int margin = 2;
    const int termW  = termSize.dimx;
    const int termH  = termSize.dimy;
    const int wantW  = std::max(60, termW * 4 / 5);
    const int wantH  = std::max(14, termH * 4 / 5);
    const int availW = std::max(1, termW - margin * 2);
    const int availH = std::max(1, termH - margin * 2);
    const int popupW = std::min(wantW, availW);
    const int popupH = std::min(wantH, availH);

    auto title = trf("ctx.title", (msgsPtr && msgsPtr->is_array()) ? msgsPtr->size() : 0);

    // 先渲染滚动区, 再返回整体布局; 折叠头命中区域由事件处理时
    // 从 scrollable_->visibleBoxes() 实时反推 (见 headerBoxes/handleHeaderClick)
    Element body = scrollable_->Render() | flex;

    const auto style = TuiSurfaceStyle::fromTheme(theme);
    return tuiSurfacePopup(style, title, std::move(body), tr("ctx.hint"))
           | size(WIDTH, GREATER_THAN, popupW) | size(WIDTH, LESS_THAN, popupW)
           | size(HEIGHT, GREATER_THAN, popupH) | size(HEIGHT, LESS_THAN, popupH);
}

bool ContextOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.state->mutate([](TUIRenderState& st) {
            st.showContextOverlay = false;
        });
        ctx_.postRedraw();
        if (onClose_) {
            onClose_();
        }
        return true;
    }
    if (event.is_mouse()) {
        if (handleHeaderClick(event.mouse())) {
            ctx_.postRedraw();
            return true;
        }
        // 滚轮滚动 (Scrollable 内部处理)
        if (scrollable_->OnEvent(event)) {
            ctx_.postRedraw();
            return true;
        }
        return true;
    }
    // 键盘滚动 / 折叠切换 (与 MermaidDiagramOverlay 等弹窗交互一致)
    if (event == Event::ArrowUp) {
        scrollable_->setScrollOffset(scrollable_->scrollOffset() - 1);
        scrollable_->setStickToBottom(false);
        ctx_.postRedraw();
        return true;
    }
    if (event == Event::ArrowDown) {
        scrollable_->setScrollOffset(scrollable_->scrollOffset() + 1);
        if (scrollable_->totalHeight() - scrollable_->viewportHeight()
            <= scrollable_->scrollOffset()) {
            scrollable_->setStickToBottom(true);
        }
        ctx_.postRedraw();
        return true;
    }
    if (event == Event::PageUp) {
        scrollable_->setScrollOffset(scrollable_->scrollOffset() - scrollable_->viewportHeight());
        scrollable_->setStickToBottom(false);
        ctx_.postRedraw();
        return true;
    }
    if (event == Event::PageDown) {
        scrollable_->setScrollOffset(scrollable_->scrollOffset() + scrollable_->viewportHeight());
        if (scrollable_->totalHeight() - scrollable_->viewportHeight()
            <= scrollable_->scrollOffset()) {
            scrollable_->setStickToBottom(true);
        }
        ctx_.postRedraw();
        return true;
    }
    // Enter / Space: 切换视口内首个可见消息的折叠状态
    if (event == Event::Return || event == Event::Character(" ")) {
        const size_t index = firstVisibleHeaderMessage();
        if (index != kNoMessage) {
            toggleExpanded(index);
            ctx_.postRedraw();
        }
        return true;
    }
    return true;
}

bool ContextOverlay::handleHeaderClick(const Mouse& mouse) {
    // 一次点击以左键释放为准; 命中折叠头 -> 切换该消息的折叠状态
    // (视口外折叠头的可见区域为空, 不会命中)
    if (mouse.button != Mouse::Left || mouse.motion != Mouse::Released) {
        return false;
    }
    const size_t index = headerMessageAt(mouse.x, mouse.y);
    if (index == kNoMessage) {
        return false;
    }
    toggleExpanded(index);
    return true;
}

void ContextOverlay::toggleExpanded(size_t index) {
    // 展开状态按消息内容哈希记, 不按数组下标: 上下文被压缩或整份替换后
    // 同一条消息换了位置仍保持原来的展开状态
    const auto& msgsPtr = ctx_.frameState->contextMessages;
    if (!msgsPtr || !msgsPtr->is_array() || index >= msgsPtr->size()) {
        return;
    }
    const uint64_t key    = hashJsonValue((*msgsPtr)[index]);
    const bool     opened = expandedKeys_.contains(key);
    if (opened) {
        expandedKeys_.erase(key);
    } else {
        expandedKeys_.insert(key);
    }
}


} // namespace agentxx::client
