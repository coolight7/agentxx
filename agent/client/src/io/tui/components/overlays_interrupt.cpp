#include "agentxx-client/io/tui/components/overlays/interrupt_overlay.h"

#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/markdown_block.h"
#include "agentxx/plugin/client/client_plugin_manager.h"
#include "agentxx/util/exception.h"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <utility>

#include "overlays_internal.h"

using namespace ftxui;

namespace agentxx::client {

namespace {

using overlay_detail::OverlayPopupRule;
using overlay_detail::overlayPopupFrame;
using agentxx::agent::WirePendingInterrupt;

/// 描述文案: i18n 键优先 (缺键回退字面文本)
std::string resolveLabel(std::string_view key, std::string_view literal) {
    if (key.empty()) {
        return std::string{literal};
    }
    const auto text = tr(key);
    if (text.empty() || text == key) {
        return std::string{literal};
    }
    return std::string{text};
}

/// 中断描述 (来自 argJson 里的 ui 字段; 缺失或解析失败返回空描述)
middleware::InterruptUi uiOfItem(const WirePendingInterrupt& item) {
    middleware::InterruptUi ui;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            const auto argJson = utilxx_base::Json::parse(item.argJson);
            if (argJson.is_object() && argJson.contains("ui") && argJson["ui"].is_object()) {
                ui = middleware::InterruptUi::fromJson(argJson["ui"]);
            }
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGW(
                "[tui] interrupt #{} args parse failed: {}",
                item.interruptId,
                errmsg
            );
            return true;
        }
    );
    return ui;
}

/// 中断描述的简短概要 (列表弹窗每行用): 摘要说明优先, 否则取首个内容块首行
std::string summaryOf(const middleware::InterruptUi& ui) {
    if (!ui.summary.detail.empty() || !ui.summary.detailKey.empty()) {
        return resolveLabel(ui.summary.detailKey, ui.summary.detail);
    }
    for (const auto& block : ui.blocks) {
        if (block.kind == "text") {
            std::string text = resolveLabel(block.textKey, block.text);
            const auto  nl   = text.find('\n');
            if (nl != std::string::npos) {
                text.resize(nl);
            }
            if (!text.empty()) {
                return text;
            }
        }
        if (block.kind == "markdown") {
            std::string text = block.text;
            const auto  nl   = text.find('\n');
            if (nl != std::string::npos) {
                text.resize(nl);
            }
            if (!text.empty()) {
                return text;
            }
        }
    }
    return {};
}

/// 中断描述 → 表单里的控件与提交行组件项 (标签与说明的 i18n 键在此解析)
std::vector<pluginxx::ui::ItemPtr> formItemsOf(const middleware::InterruptUi& ui) {
    std::vector<pluginxx::ui::ItemPtr> out;
    for (const auto& block : ui.blocks) {
        if (block.kind == "control") {
            auto resolved  = block;
            resolved.id    = block.id.empty() ? std::string{"value"} : block.id;
            resolved.label = resolveLabel(block.labelKey, block.label);
            resolved.help  = resolveLabel(block.helpKey, block.help);
            for (auto& opt : resolved.options) {
                opt.label = resolveLabel(opt.labelKey, opt.label);
            }
            if (auto item = itemFromInterruptBlock(resolved)) {
                out.push_back(std::move(item));
            }
            continue;
        }
        if (block.kind == "submit") {
            if (auto item = itemFromInterruptBlock(block)) {
                out.push_back(std::move(item));
            }
        }
    }
    return out;
}

/// 描述里该控件是否"点击即提交" (一问一答形态)
bool commitOnPickOf(const middleware::InterruptUi& ui, const std::string& id) {
    for (const auto& block : ui.blocks) {
        if (block.kind != "control") {
            continue;
        }
        const std::string cid = block.id.empty() ? std::string{"value"} : block.id;
        if (cid == id) {
            return block.commitOnPick;
        }
    }
    return false;
}

} // namespace

InterruptOverlay::InterruptOverlay(TUICtx& ctx, SubmitFn onSubmit) :
    ctx_(ctx),
    onSubmit_(std::move(onSubmit)) {
    scrollable_ = std::make_shared<Scrollable>([this]() -> std::vector<ScrollItem> {
        return (mode_ == Mode::Form) ? buildFormItems() : buildListItems();
    });
    scrollable_->setStickToBottom(false);
    Add(scrollable_);
}

const std::vector<WirePendingInterrupt>* InterruptOverlay::pendingList() const {
    if (!ctx_.frameState) {
        return nullptr;
    }
    return &ctx_.frameState->pendingInterrupts;
}

const WirePendingInterrupt* InterruptOverlay::openItem() const {
    const auto* list = pendingList();
    if (list == nullptr || openId_ == 0) {
        return nullptr;
    }
    for (const auto& item : *list) {
        if (item.interruptId == openId_) {
            return &item;
        }
    }
    return nullptr;
}

void InterruptOverlay::openForm(const WirePendingInterrupt& item) {
    openId_   = item.interruptId;
    openUi_   = uiOfItem(item);
    formItems_ = formItemsOf(openUi_);
    form_      = UiFormState{};
    initFormState(form_, formItems_);
    // 键盘作用到首个控件
    for (const auto& it : formItems_) {
        if (it != nullptr && it->kind == pluginxx::ui::BlockKind::Control && !it->id.empty()) {
            form_.focusedId = it->id;
            break;
        }
    }
    mode_ = Mode::Form;
    mdBuilders_.clear();
    scrollable_->setScrollOffset(0);
}

void InterruptOverlay::closeForm() {
    mode_   = Mode::List;
    openId_ = 0;
    formItems_.clear();
    form_ = UiFormState{};
    mdBuilders_.clear();
    scrollable_->setScrollOffset(0);
}

void InterruptOverlay::moveSelection(int delta) {
    const auto* list = pendingList();
    if (list == nullptr || list->empty()) {
        selected_ = 0;
        return;
    }
    if (delta < 0) {
        selected_ = (selected_ == 0) ? (list->size() - 1) : (selected_ - 1);
    } else {
        selected_ = (selected_ + 1) % list->size();
    }
    // 选中项滚动到可见位置附近: 每项占 2 行, 露出选中项所在行区间
    const int wantOffset = static_cast<int>(selected_) * 2;
    if (wantOffset < scrollable_->scrollOffset()) {
        scrollable_->setScrollOffset(wantOffset);
    } else if (wantOffset + 2 > scrollable_->scrollOffset() + scrollable_->viewportHeight()) {
        scrollable_->setScrollOffset(wantOffset + 2 - scrollable_->viewportHeight());
    }
    ctx_.postRedraw();
}

void InterruptOverlay::activateSelected() {
    const auto* list = pendingList();
    if (list == nullptr || selected_ >= list->size()) {
        return;
    }
    openForm((*list)[selected_]);
    ctx_.postRedraw();
}

void InterruptOverlay::submitForm() {
    const auto* item = openItem();
    if (item == nullptr) {
        return;
    }
    if (!validateForm(formItems_, form_)) {
        ctx_.postRedraw();
        return;
    }
    auto result = formValues(formItems_, form_);
    if (onSubmit_) {
        onSubmit_(*item, std::move(result), /*canceled=*/false);
    }
    closeForm();
    ctx_.postRedraw();
}

void InterruptOverlay::cancelForm() {
    const auto* item = openItem();
    if (item == nullptr) {
        return;
    }
    if (onSubmit_) {
        onSubmit_(*item, utilxx_base::Json::object(), /*canceled=*/true);
    }
    closeForm();
    ctx_.postRedraw();
}

std::vector<ScrollItem> InterruptOverlay::buildListItems() {
    const auto& theme = *ctx_.theme;
    const auto* list  = pendingList();
    std::vector<ScrollItem> out;
    if (list == nullptr || list->empty()) {
        out.push_back(
            ScrollItem{text(tr("interrupts.empty")) | color(theme.hintColor), false}
        );
        return out;
    }
    if (selected_ >= list->size()) {
        selected_ = list->size() - 1;
    }
    out.reserve(list->size());
    for (size_t i = 0; i < list->size(); ++i) {
        const auto& item    = (*list)[i];
        const bool  current  = (i == selected_);
        const auto  rowColor = current ? theme.accentColor : theme.hintColor;
        // 源会话: 标题优先, 没有标题就用会话 id
        const std::string source
            = item.sessionTitle.empty() ? item.sessionId : item.sessionTitle;
        std::string meta;
        if (!item.agentType.empty()) {
            meta += fmt::format(" [{}]", item.agentType);
        }
        if (!item.handle.empty()) {
            meta += fmt::format(" {}/{}", item.node, item.handle);
        } else if (!item.node.empty()) {
            meta += fmt::format(" {}", item.node);
        }

        Element sourceEl = text(source) | color(current ? theme.accentColor : theme.normalColor);
        if (current) {
            sourceEl = std::move(sourceEl) | bold;
        }
        Elements lines;
        lines.push_back(hbox({
            text(current ? " ▸ " : "   ") | color(rowColor) | bold,
            text(fmt::format("{}. ", i + 1)) | color(rowColor),
            std::move(sourceEl),
            text(meta) | color(theme.hintColor),
        }));
        const std::string summary = summaryOf(uiOfItem(item));
        if (!summary.empty()) {
            lines.push_back(hbox({
                text("      ") | color(theme.hintColor),
                text(summary) | color(theme.hintColor),
            }));
        }
        ScrollItem si;
        si.element = hbox({vbox(std::move(lines)) | xflex});
        // 整项可点: 点击选中并打开表单
        UiHitRegion region;
        region.id   = "select";
        region.arg  = std::to_string(i);
        region.kind = UiHitRegionKind::Action;
        region.x    = 0;
        region.y    = 0;
        region.w    = 0;
        region.h    = 2;
        si.hits.push_back(std::move(region));
        out.push_back(std::move(si));
    }
    return out;
}

std::vector<ScrollItem> InterruptOverlay::buildFormItems() {
    const auto& theme = *ctx_.theme;
    std::vector<ScrollItem> out;
    const auto* item = openItem();
    if (item == nullptr) {
        return out;
    }
    {
        // 表单头部第一行: 描述自带的头行分段 (如权限卡片的 "权限标记 + 工具名 +
        // 权限名"); 描述没给分段时用客户端默认前缀
        Elements head;
        head.push_back(text("!") | color(theme.accentColor) | bold);
        if (openUi_.header.segments.empty()) {
            // 标签后的空格由这里添加 (翻译表条目本身不带空格)
            head.push_back(
                text(fmt::format("{} ", tr("interrupt.header"))) | color(theme.accentColor)
                | bold
            );
        } else {
            for (const auto& seg : openUi_.header.segments) {
                std::string label = resolveLabel(seg.labelKey, seg.text);
                if (label.empty()) {
                    continue;
                }
                // 工具名分段: 换成该工具在客户端的显示名 (未命中注册表时保留原名)
                if (seg.kind == "tool" && ctx_.frameState) {
                    const auto display = agentxx::plugin::toolDisplayNameFor(
                        ctx_.frameState->pluginRegistry.get(),
                        {},
                        label
                    );
                    if (!display.empty()) {
                        label = std::string{display};
                    }
                }
                Element el = text(" " + label) | color(itemColor(seg.color, theme));
                if (seg.bold) {
                    el = std::move(el) | bold;
                }
                if (seg.dim) {
                    el = std::move(el) | theme.dim();
                }
                head.push_back(std::move(el));
            }
        }
        // 来源会话 (标题优先, 没有标题用会话 id) 与中断节点 / handle
        const std::string source
            = item->sessionTitle.empty() ? item->sessionId : item->sessionTitle;
        std::string meta = fmt::format("  ({})", source);
        if (!item->node.empty()) {
            meta += fmt::format(" · {}", item->node);
        }
        if (!item->handle.empty()) {
            meta += fmt::format(" · {}", item->handle);
        }
        head.push_back(text(meta) | color(theme.hintColor) | theme.dim() | xflex_shrink);
        out.push_back(ScrollItem{hbox(std::move(head)), false});
    }
    if (openUi_.empty()) {
        out.push_back(
            ScrollItem{text(tr("interrupt.noDescriptor")) | color(theme.errorColor), false}
        );
        return out;
    }

    UiRenderCtx rc;
    rc.theme          = &theme;
    const int measured = scrollable_ ? scrollable_->contentWidth() : -1;
    rc.width           = measured > 0 ? measured : std::max(1, ctx_.terminalSize().dimx - 8);
    rc.indent          = 0;
    rc.separatorStyle  = UiSeparatorStyle::Block;
    rc.form            = &form_;
    rc.commitOnPick    = [this](const std::string& id) {
        return commitOnPickOf(openUi_, id);
    };

    UiRenderResult res;
    size_t nextItem = 0;
    for (const auto& block : openUi_.blocks) {
        if (block.kind == "control" || block.kind == "submit") {
            if (nextItem < formItems_.size()) {
                renderItem(formItems_[nextItem], rc, res);
                ++nextItem;
            }
            continue;
        }
        if (block.kind == "text") {
            auto resolved = block;
            resolved.text = resolveLabel(block.textKey, block.text);
            if (auto it = itemFromInterruptBlock(resolved)) {
                renderItem(it, rc, res);
            }
            continue;
        }
        if (auto it = itemFromInterruptBlock(block);
            it && it->kind != pluginxx::ui::BlockKind::Control) {
            renderItem(it, rc, res);
            continue;
        }
        if (!block.fallback.empty()) {
            middleware::InterruptUiBlock tb;
            tb.kind   = "text";
            tb.text   = block.fallback;
            tb.color  = "hint";
            tb.dim    = true;
            tb.wrap   = true;
            tb.indent = std::max(0, block.indent);
            if (auto it = itemFromInterruptBlock(tb)) {
                renderItem(it, rc, res);
            }
        }
    }
    if (!res.builders.empty()) {
        mdBuilders_ = std::move(res.builders);
    }
    out.reserve(out.size() + res.rows.size());
    for (auto& row : res.rows) {
        ScrollItem si;
        si.element = std::move(row.element);
        si.hits    = std::move(row.regions);
        out.push_back(std::move(si));
    }
    return out;
}

bool InterruptOverlay::handleFormClick(const Mouse& mouse) {
    if (mouse.button != Mouse::Left || mouse.motion != Mouse::Released) {
        return false;
    }
    size_t index = 0;
    int    lx    = 0;
    int    ly    = 0;
    if (!scrollable_->hitTestItem(mouse.x, mouse.y, index, lx, ly)) {
        return false;
    }
    const auto& rows = scrollable_->items();
    if (index >= rows.size()) {
        return false;
    }
    const auto* region = matchUiHitRegion(rows[index].hits, lx, ly);
    if (region == nullptr) {
        return false;
    }
    if (region->kind == UiHitRegionKind::FormSubmit) {
        const auto action = handleFormSubmitHit(region->id);
        if (action == UiFormAction::Submit) {
            submitForm();
            return true;
        }
        if (action == UiFormAction::Cancel) {
            cancelForm();
            return true;
        }
        return false;
    }
    if (region->kind == UiHitRegionKind::Form) {
        UiRenderCtx pickCtx;
        pickCtx.commitOnPick = [this](const std::string& id) {
            return commitOnPickOf(openUi_, id);
        };
        const auto action = handleFormControlHit(
            formItems_,
            form_,
            region->id,
            region->sub,
            pickCtx
        );
        if (action == UiFormAction::Submit) {
            submitForm();
            return true;
        }
        if (action != UiFormAction::None) {
            ctx_.postRedraw();
            return true;
        }
        return false;
    }
    return false;
}

ftxui::Element InterruptOverlay::OnRender() {
    const auto& theme = *ctx_.theme;
    // 打开的那条中断已从服务端列表消失 (已处理 / 超时 / 源会话终止): 退回列表
    if (mode_ == Mode::Form && openItem() == nullptr) {
        closeForm();
    }
    OverlayPopupRule rule;
    rule.widthFrac  = 0.8;
    rule.heightFrac = 0.8;
    if (mode_ == Mode::Form) {
        return overlayPopupFrame(
            ctx_,
            theme,
            tr("interrupts.formTitle"),
            tr("interrupts.formHint"),
            *scrollable_,
            rule
        );
    }
    const auto* list  = pendingList();
    const size_t count = list ? list->size() : size_t{0};
    const std::string title = trf("interrupts.title", count);
    return overlayPopupFrame(
        ctx_,
        theme,
        title,
        tr("interrupts.hint"),
        *scrollable_,
        rule
    );
}

bool InterruptOverlay::OnEvent(Event event) {
    if (mode_ == Mode::Form) {
        if (event == Event::Escape) {
            closeForm();
            ctx_.postRedraw();
            return true;
        }
        if (event == Event::Return) {
            submitForm();
            return true;
        }
        if (event.is_mouse()) {
            if (handleFormClick(event.mouse())) {
                return true;
            }
            if (scrollable_->OnEvent(event)) {
                ctx_.postRedraw();
                return true;
            }
            return true;
        }
        if (!form_.focusedId.empty()
            && handleFormKeyInput(formItems_, form_, event)) {
            ctx_.postRedraw();
            return true;
        }
        if (overlay_detail::overlayScrollByKey(ctx_, scrollable_, event)) {
            return true;
        }
        return true;
    }

    // ---- 列表模式 ----
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    if (event == Event::ArrowUp) {
        moveSelection(-1);
        return true;
    }
    if (event == Event::ArrowDown) {
        moveSelection(1);
        return true;
    }
    if (event == Event::Return) {
        activateSelected();
        return true;
    }
    if (event.is_mouse()) {
        const auto& mouse = event.mouse();
        if (mouse.button == Mouse::Left && mouse.motion == Mouse::Released) {
            size_t index = 0;
            int    lx    = 0;
            int    ly    = 0;
            if (scrollable_->hitTestItem(mouse.x, mouse.y, index, lx, ly)) {
                const auto& rows = scrollable_->items();
                if (index < rows.size()) {
                    const auto* region = matchUiHitRegion(rows[index].hits, lx, ly);
                    if (region != nullptr && region->id == "select") {
                        const auto* list = pendingList();
                        if (list != nullptr) {
                            try {
                                const auto idx = static_cast<size_t>(std::stoul(region->arg));
                                if (idx < list->size()) {
                                    selected_ = idx;
                                    activateSelected();
                                }
                            } catch (...) {
                                // 参数异常: 忽略这次点击
                            }
                        }
                        return true;
                    }
                }
            }
        }
        if (scrollable_->OnEvent(event)) {
            ctx_.postRedraw();
            return true;
        }
        return true;
    }
    if (overlay_detail::overlayScrollByKey(ctx_, scrollable_, event)) {
        return true;
    }
    return true;
}

} // namespace agentxx::client
