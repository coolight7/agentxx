#include "agentxx-client/io/tui/components/interrupt_view.h"

#include "agentxx-client/io/tui/framework/json_hash.h"
#include "agentxx-client/io/tui/framework/owned_reflect.h"
#include "agentxx-client/io/tui/framework/trim_index.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/framework/ui_hit.h"
#include "agentxx-client/io/tui/markdown_block.h"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <utility>

#include "interrupt_view_internal.h"

using namespace ftxui;

namespace agentxx {
namespace client {

using namespace interrupt_view_detail;

const InterruptView::Descriptor& InterruptView::descriptorOf(const TUIMessage& msg) const {
    // 描述必填 (服务端构造 HIL 中断时总是下发, 见 InterruptHandleArg::ui);
    // 缺失属于约定错误 (生产者未填描述), 由 build/estimate 输出诊断行,
    // 不做任何默认回退 (避免用户在"看起来正常但语义已变"的控件上误操作)
    static const Descriptor kEmpty;
    if (msg.role != TUIMessage::Role::Interrupt || !msg.interrupt) {
        return kEmpty;
    }
    const auto& uiJson = msg.interrupt->ui;
    const auto  hash   = hashJsonValue(uiJson);
    const auto  lang   = static_cast<int>(TUISettings::instance().effectiveLanguage());
    auto        it     = descriptors_.find(msg.interrupt->interruptId);
    if (it == descriptors_.end()) {
        if (descriptors_.size() >= kMaxDescriptorCache) {
            descriptors_.erase(descriptors_.begin());
        }
        it = descriptors_.emplace(msg.interrupt->interruptId, Descriptor{}).first;
    }
    Descriptor& entry = it->second;
    if (entry.uiHash != hash || entry.language != lang) {
        entry.uiHash   = hash;
        entry.language = lang;
        // 解析与词表解析 (标签/说明的 i18n 键) 只在这一步做一次
        entry.ui    = uiJson.is_object() ? middleware::InterruptUi::fromJson(uiJson)
                                         : middleware::InterruptUi{};
        entry.items = formItems(entry.ui);
        entry.plain = plainItems(entry.items);
    }
    return entry;
}

std::vector<InterruptView::FormItem> InterruptView::formItems(const middleware::InterruptUi& ui
) const {
    std::vector<FormItem> out;
    for (size_t bi = 0; bi < ui.blocks.size(); ++bi) {
        const auto& block = ui.blocks[bi];
        if (block.kind == "control") {
            // 标签/说明的 i18n 键在此解析 (共享渲染层只认字面文本)
            auto resolved  = block;
            resolved.id    = controlIdOf(block);
            resolved.label = resolveLabel(block.labelKey, block.label);
            resolved.help  = resolveLabel(block.helpKey, block.help);
            for (auto& opt : resolved.options) {
                opt.label = resolveLabel(opt.labelKey, opt.label);
            }
            if (auto item = itemFromInterruptBlock(resolved)) {
                out.push_back(FormItem{bi, std::move(*item)});
            }
            continue;
        }
        if (block.kind == "submit") {
            // 提交行: 描述层把它映射成"确认 / 取消"两个按钮 (动作 id 是域内提交/取消
            // 约定 __submit / __cancel), 文案键由客户端词表解析, 提交动作由中断表单执行
            if (auto item = itemFromInterruptBlock(block)) {
                out.push_back(FormItem{bi, std::move(*item)});
            }
            continue;
        }
    }
    return out;
}

void InterruptView::registerBlockHits(
    size_t                msgIndex,
    size_t                blockIndex,
    const UiRenderResult& out,
    size_t                firstRow
) const {
    for (size_t r = firstRow; r < out.rows.size(); ++r) {
        const auto& row = out.rows[r];
        if (!row.box || row.regions.empty()) {
            continue;
        }
        for (const auto& region : row.regions) {
            // 只登记控件区域与提交行区域: 描述里的普通动作区域 (扩展组件内的按钮)
            // 在中断里没有结果去处, 不参与命中
            if (region.kind != UiHitRegionKind::Form
                && region.kind != UiHitRegionKind::FormSubmit) {
                continue;
            }
            const bool isSubmit = (region.kind == UiHitRegionKind::FormSubmit);
            const bool cancel   = isSubmit && (std::string_view{region.id} == kFormCancelActionId);
            hit(msgIndex,
                blockIndex,
                isSubmit ? std::string{kItemIdSubmit} : region.id,
                isSubmit ? (cancel ? kSubSubmitCancel : kSubSubmitConfirm) : region.sub,
                row.box,
                region);
        }
    }
}

void InterruptView::layoutForm(
    const TUIMessage& msg,
    size_t            msgIndex,
    const FormState*  state,
    int               width,
    bool              registerHits,
    UiRenderResult&   out,
    bool              contentOnly
) const {
    const auto& desc = descriptorOf(msg);
    const auto& ui   = desc.ui;
    if (ui.empty()) {
        return;
    }

    // 控件块与提交行 → 共享组件项 (解析与词表解析按请求 id 缓存)
    // - 已处理展开态只看内容块: 控件值已体现在结果文本里, 不再画可点控件
    static const std::vector<FormItem> kNoItems;
    const auto&                        items = contentOnly ? kNoItems : desc.items;

    UiRenderCtx rc;
    rc.theme  = ctx_.theme;
    rc.width  = width;
    rc.indent = 0;
    rc.form   = state; // 估算路径 (state == nullptr) 按描述缺省值渲染静态形态

    auto renderBlockItem = [&](const FormItem& formItem) {
        const size_t firstRow = out.rows.size();
        renderItem(formItem.item, rc, out);
        if (registerHits) {
            registerBlockHits(msgIndex, formItem.blockIndex, out, firstRow);
        }
    };

    size_t nextItem = 0;
    for (size_t bi = 0; bi < ui.blocks.size(); ++bi) {
        const auto& block = ui.blocks[bi];

        // ---- 控件块与提交行: 共享组件渲染 (控件行/标签/校验提示与插件表单同实现) ----
        if (block.kind == "control" || block.kind == "submit") {
            if (contentOnly) {
                continue;
            }
            if (nextItem < items.size() && items[nextItem].blockIndex == bi) {
                renderBlockItem(items[nextItem]);
                ++nextItem;
            }
            continue;
        }

        // ---- 文本块: 解析 i18n 键后走共享组件渲染 ----
        if (block.kind == "text") {
            auto resolved = block; // (textKey 优先, 缺键回退 text)
            resolved.text = resolveLabel(block.textKey, block.text);
            if (auto item = itemFromInterruptBlock(resolved)) {
                renderItem(*item, rc, out);
            }
            continue;
        }

        // ---- 其余块: 走共享组件渲染 ----
        // 覆盖 markdown/diff/separator/gap 与扩展组件 (表格/树/横排/分组/趋势图等,
        // 按块描述直接使用 `agentxx.ui.item` schema), 以及 custom 块派发;
        // 未识别的块降级为 fallback 文本 (无 fallback 则跳过, 向前兼容)。
        if (auto item = itemFromInterruptBlock(block)) {
            if (item->kind != "Control") {
                renderItem(*item, rc, out);
                continue;
            }
        }
        if (!block.fallback.empty()) {
            middleware::InterruptUiBlock tb;
            tb.kind   = "text";
            tb.text   = block.fallback;
            tb.color  = "hint";
            tb.dim    = true;
            tb.wrap   = true;
            tb.indent = std::max(0, block.indent);
            if (auto item = itemFromInterruptBlock(tb)) {
                renderItem(*item, rc, out);
            }
        }
    }
}

size_t InterruptView::estimate(const TUIMessage& msg, int width) const {
    if (!msg.interrupt) {
        return 1;
    }
    const auto& desc = descriptorOf(msg);
    const auto& ui   = desc.ui;
    if (ui.empty()) {
        return 1; // 描述缺失: 诊断行
    }
    const Mode mode = modeOf(msg);
    if (mode == Mode::Collapsed) {
        return 1; // 摘要行恒为一行
    }

    // 与 build 同一套布局过程 (registerHits=false; 不创建命中区域)
    UiRenderResult layout;
    layoutForm(
        msg,
        0,
        stateOf(msg),
        width,
        false,
        layout,
        /*contentOnly=*/mode == Mode::Expanded
    );
    size_t lines = 1; // 头行
    for (const auto& row : layout.rows) {
        lines += std::max<size_t>(1, row.lines);
    }
    return lines;
}

void InterruptView::hit(
    size_t                             msgIndex,
    size_t                             blockIndex,
    std::string                        controlId,
    int                                sub,
    const std::shared_ptr<ftxui::Box>& box,
    const UiHitRegion&                 region,
    HitBox::Kind                       kind
) const {
    HitBox h;
    h.kind       = kind;
    h.msgIndex   = msgIndex;
    h.blockIndex = blockIndex;
    h.controlId  = std::move(controlId);
    h.sub        = sub;
    h.box        = box;
    h.region     = region;
    hits_.push_back(std::move(h));
}


} // namespace client
} // namespace agentxx
