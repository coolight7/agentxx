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

InterruptView::InterruptView(TUICtx& ctx) :
    ctx_(ctx) {}

InterruptView::Mode InterruptView::modeOf(const TUIMessage& msg) {
    if (isWaiting(msg)) {
        // 未处理恒展开: 不读 msg.collapsed, 从根上保证"待办条目不可能被折叠"
        return Mode::Waiting;
    }
    return msg.collapsed ? Mode::Collapsed : Mode::Expanded;
}

std::vector<InterruptView::ResolvedSegment> InterruptView::resolveSegments(
    const std::vector<middleware::InterruptUiSegment>& segments
) const {
    std::vector<ResolvedSegment> out;
    out.reserve(segments.size());
    for (const auto& seg : segments) {
        std::string label = resolveLabel(seg.labelKey, seg.text);
        // 工具名分段: 换成该工具的显示名 (如 agentxx_filesystem_write -> Write)。
        // 未命中注册表时解析器直接返回原始工具名 (同步查表, 没有未就绪态)
        if (seg.kind == "tool" && toolDisplayName_) {
            label = toolDisplayName_(label);
        }
        if (label.empty()) {
            continue;
        }
        // 相邻两段之间补一个空格: 生产方只给各自的值, 不预埋前导/尾随空格
        // (键解析会丢掉字面文本里的空格, 两端都预留又会与英文段落重复)
        if (!out.empty() && !endsWithSpace(out.back().text) && !startsWithSpace(label)) {
            label.insert(label.begin(), ' ');
        }
        out.push_back(ResolvedSegment{std::move(label), seg.color, seg.bold, seg.dim});
    }
    return out;
}

std::string InterruptView::joinSegments(const std::vector<ResolvedSegment>& segments) {
    std::string out;
    for (const auto& seg : segments) {
        out += seg.text;
    }
    return out;
}

Elements InterruptView::segElements(const std::vector<ResolvedSegment>& segments) const {
    const auto& theme = *ctx_.theme;
    Elements    out;
    out.reserve(segments.size());
    for (const auto& seg : segments) {
        Element el = text(seg.text) | color(client::uiRoleColor(seg.color, theme));
        if (seg.bold) {
            el = el | bold;
        }
        if (seg.dim) {
            el = el | theme.dim();
        }
        out.push_back(std::move(el));
    }
    return out;
}

Element InterruptView::buildMark(Mode mode) const {
    const auto& theme = *ctx_.theme;
    switch (mode) {
        case Mode::Waiting:
            // 未处理: 提醒色 + 加粗 (与其它角色的折叠标记同列同时长)
            return text("! ") | color(theme.errorColor) | bold;
        case Mode::Collapsed:
            return text("+ ") | color(theme.hintColor);
        case Mode::Expanded:
        default:
            return text("- ") | color(theme.hintColor);
    }
}

std::vector<InterruptView::ResolvedSegment> InterruptView::segmentsOrDefault(
    const std::vector<middleware::InterruptUiSegment>& segments
) const {
    auto segs = resolveSegments(segments);
    if (segments.empty()) {
        // 描述未声明分段: 用客户端默认前缀 (语言随翻译表)
        segs.push_back(ResolvedSegment{std::string{tr("interrupt.header")}, "accent", true, false});
    }
    return segs;
}

Elements InterruptView::buildHeaderSegments(const middleware::InterruptUi& ui) const {
    return segElements(segmentsOrDefault(ui.header.segments));
}

std::string InterruptView::statusTextOf(const TUIMessage& msg) const {
    if (!msg.interrupt) {
        return {};
    }
    const auto& it = *msg.interrupt;
    switch (it.interruptStatus) {
        case TUIMessage::InterruptStatus::Confirmed:
            // 无控件值的表单 (仅确认行) 提交后无结果值: 用无占位符文案
            return it.interruptResult.empty() ? std::string{tr("interrupt.confirmedEmpty")}
                                              : trf("interrupt.confirmed", it.interruptResult);
        case TUIMessage::InterruptStatus::Canceled:
            return std::string{tr("interrupt.Canceled")};
        case TUIMessage::InterruptStatus::Expired:
            return std::string{tr("interrupt.expired")};
        case TUIMessage::InterruptStatus::Waiting:
        default:
            return {};
    }
}

Color InterruptView::statusColorOf(const TUIMessage& msg) const {
    const auto& theme = *ctx_.theme;
    if (msg.interrupt
        && msg.interrupt->interruptStatus == TUIMessage::InterruptStatus::Confirmed) {
        return theme.accentColor;
    }
    return theme.errorColor;
}

std::string InterruptView::firstContentLine(const middleware::InterruptUi& ui) const {
    // 通用回退: 描述里首个内容块的首行 (去掉行首列表符号/标题符号与空白)
    for (const auto& block : ui.blocks) {
        std::string body;
        if (block.kind == "text") {
            body = resolveLabel(block.textKey, block.text);
        } else if (block.kind == "markdown") {
            body = block.text;
        } else {
            continue;
        }
        const auto        nl   = body.find('\n');
        std::string_view  line = (nl == std::string::npos) ? std::string_view{body}
                                                          : std::string_view{body}.substr(0, nl);
        // 行首符号: 空白/制表符、`-`、`*`、`#`, 以及列表圆点 "•"
        // - "•" 是 UTF-8 三字节, 不能写成 char 字面量 (clang 直接报
        //   "character too large for enclosing character literal type")
        constexpr std::string_view kBullet = "•";
        while (!line.empty()) {
            if (line.front() == ' ' || line.front() == '\t' || line.front() == '\r') {
                line.remove_prefix(1);
            } else if (line.front() == '-' || line.front() == '*' || line.front() == '#') {
                line.remove_prefix(1);
            } else if (line.starts_with(kBullet)) {
                line.remove_prefix(kBullet.size());
            } else {
                break;
            }
        }
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
            line.remove_suffix(1);
        }
        if (!line.empty()) {
            return std::string{line};
        }
    }
    return {};
}

Element InterruptView::registerFoldHit(size_t msgIndex, Element element) const {
    // 整行判定: 区域不在行内细分 (点击头行/摘要行任意位置都算)
    auto box = std::make_shared<Box>(kNoBox);
    hit(msgIndex,
        kFoldBlockIndex,
        std::string{kItemIdFold},
        0,
        box,
        UiHitRegion{},
        HitBox::Kind::Fold);
    return std::make_shared<OwnedReflect>(std::move(element), std::move(box));
}

Element InterruptView::buildDiagnosticLine() const {
    const auto& theme = *ctx_.theme;
    return hbox({
        buildMark(Mode::Waiting),
        text(tr("interrupt.noDescriptor")) | color(theme.errorColor) | bold | xflex_shrink,
    });
}

Element InterruptView::buildSummaryLine(
    const TUIMessage&              msg,
    size_t                         msgIndex,
    const middleware::InterruptUi& ui,
    int                            maxWidth
) {
    const auto& theme = *ctx_.theme;

    // 1) 摘要分段: summary.segments 优先, 其次复用头行分段, 都没有时默认前缀
    const auto& rawSegs = ui.summary.segments.empty() ? ui.header.segments : ui.summary.segments;
    const auto  segs    = segmentsOrDefault(rawSegs);
    const std::string segText = joinSegments(segs);

    // 2) 补充说明 (目标/首行摘要): detailKey 优先, 空时回退首个内容块的首行
    std::string detail = resolveLabel(ui.summary.detailKey, ui.summary.detail);
    if (detail.empty()) {
        detail = firstContentLine(ui);
    }

    // 3) 处理结果: 折叠行就是要能直接看出结论, 与展开态同一份文案
    const std::string result = statusTextOf(msg);

    // 4) 单行拼接: 列宽预算按优先级分配
    //    - 摘要分段不裁 (它们说明"这是什么询问")
    //    - 结果保留: 先保证状态词 (已确认/已取消/已过期), 正文按剩余空间截断
    //    - detail 最后压缩, 没空间就整段省略
    const int avail     = std::max(1, maxWidth) - kMarkColumns;
    int       remaining = avail - columnsOf(segText);

    std::string resultText;
    if (!result.empty()) {
        std::string statusWord = result;
        if (const auto pos = result.find(": "); pos != std::string::npos) {
            statusWord.resize(pos);
        }
        if (remaining >= kSeparatorColumns + columnsOf(statusWord)) {
            remaining -= kSeparatorColumns;
            resultText = oneLineWithin(result, remaining);
            remaining -= columnsOf(resultText);
        }
    }

    std::string detailText;
    if (!detail.empty() && remaining >= kSeparatorColumns + kMinDetailColumns) {
        detailText = oneLineWithin(detail, remaining - kSeparatorColumns);
    }

    Elements row;
    row.push_back(buildMark(Mode::Collapsed));
    for (auto& el : segElements(segs)) {
        row.push_back(std::move(el));
    }
    if (!detailText.empty()) {
        row.push_back(text(kSummarySeparator) | color(theme.hintColor) | theme.dim());
        row.push_back(text(detailText) | color(theme.hintColor) | theme.dim());
    }
    if (!resultText.empty()) {
        row.push_back(text(kSummarySeparator) | color(theme.hintColor) | theme.dim());
        row.push_back(
            text(resultText) | color(statusColorOf(msg)) | theme.dim() | xflex_shrink
        );
    }
    return registerFoldHit(msgIndex, hbox(std::move(row)) | xflex_shrink);
}

Element InterruptView::buildProcessed(
    const TUIMessage&                                   msg,
    size_t                                              msgIndex,
    const middleware::InterruptUi&                      ui,
    int                                                 maxWidth,
    std::vector<std::unique_ptr<markdown::DomBuilder>>& mdBuilders
) {
    const auto& theme = *ctx_.theme;

    // 头行: 标记 + 分段 + 处理结果 (同一行; 点它收起)
    const auto        segs    = segmentsOrDefault(ui.header.segments);
    const std::string segText = joinSegments(segs);
    Elements header;
    header.push_back(buildMark(Mode::Expanded));
    for (auto& el : segElements(segs)) {
        header.push_back(std::move(el));
    }
    const std::string result = statusTextOf(msg);
    // 结果文本占剩余列宽 (两个空格分隔); 剩余不足时整段省略, 不在窄终端抢头行的位置
    const int resultBudget
        = std::max(1, maxWidth) - kMarkColumns - columnsOf(segText) - 2;
    if (!result.empty() && resultBudget > 3) {
        if (const auto resultText = oneLineWithin(result, resultBudget); !resultText.empty()) {
            header.push_back(text("  ") | color(theme.hintColor) | theme.dim());
            header.push_back(
                text(resultText) | color(statusColorOf(msg)) | theme.dim() | xflex_shrink
            );
        }
    }

    // 内容块: 跳过控件与提交行 (控件值已体现在结果文本里, 不再画可点控件)
    UiRenderResult layout;
    layoutForm(msg, msgIndex, stateOf(msg), maxWidth, false, layout, /*contentOnly=*/true);
    for (auto& builder : layout.builders) {
        mdBuilders.push_back(std::move(builder));
    }

    Elements rows;
    rows.push_back(registerFoldHit(msgIndex, hbox(std::move(header))));
    for (auto& row : layout.rows) {
        rows.push_back(std::move(row.element));
    }
    return vbox(std::move(rows));
}

Element InterruptView::build(
    const TUIMessage&                                   msg,
    size_t                                              msgIndex,
    int                                                 maxWidth,
    std::vector<std::unique_ptr<markdown::DomBuilder>>& mdBuilders
) {
    if (!msg.interrupt) {
        return text("");
    }
    // 已处理的行: 表单状态与提交标记不再需要 (服务端 update_message 到达后回收)
    if (!isWaiting(msg)) {
        const int64_t id = msg.interrupt->interruptId;
        states_.erase(id);
        submitted_.erase(id);
    }

    const auto& desc = descriptorOf(msg);
    const auto& ui   = desc.ui;
    if (ui.empty()) {
        // 描述缺失/非法 (约定错误): 仅输出诊断行, 不渲染任何控件 (无命中区域),
        // 也不给它折叠能力 (诊断行不是可处理的询问)
        if (isWaiting(msg)) {
            XX_LOGE(
                "[tui] interrupt #{} has no UI descriptor, prompt not interactive",
                msg.interrupt->interruptId
            );
        }
        return buildDiagnosticLine();
    }

    switch (modeOf(msg)) {
        case Mode::Collapsed:
            return buildSummaryLine(msg, msgIndex, ui, maxWidth);
        case Mode::Expanded:
            return buildProcessed(msg, msgIndex, ui, maxWidth, mdBuilders);
        case Mode::Waiting:
        default:
            break;
    }

    // 等待用户操作: 头行 + 描述全部内容块 + 控件 + 提交行 (与旧实现一致, 多了标记列)
    auto* state = uiStateFor(msg);
    if (state == nullptr) {
        return text("");
    }
    UiRenderResult layout;
    layoutForm(msg, msgIndex, state, maxWidth, true, layout);
    // markdown 渲染器生命周期交回调用方 (Element 内部容器/链接 Box 指向它)
    for (auto& builder : layout.builders) {
        mdBuilders.push_back(std::move(builder));
    }

    Elements headerRow;
    headerRow.push_back(buildMark(Mode::Waiting));
    for (auto& el : buildHeaderSegments(ui)) {
        headerRow.push_back(std::move(el));
    }

    Elements rows;
    rows.push_back(hbox(std::move(headerRow)));
    for (auto& row : layout.rows) {
        rows.push_back(std::move(row.element));
    }
    return vbox(std::move(rows));
}

bool InterruptView::handleClick(const Mouse& mouse, const Box& areaBox) {
    if (mouse.button != Mouse::Left || mouse.motion != Mouse::Released) {
        return false;
    }
    if (areaBox.x_max < areaBox.x_min) {
        return false; // 尚未布局
    }
    if (mouse.x < areaBox.x_min || mouse.x > areaBox.x_max) {
        return false;
    }

    // 折叠/展开**先**判定: 命中区为已处理消息的整行头行/摘要行 (不看行内区域)。
    // 未处理的消息不登记这种区域, 所以"待处理条目到底能不能被折叠"只由渲染决定
    for (const auto& h : hits_) {
        if (h.kind != HitBox::Kind::Fold) {
            continue;
        }
        if (!h.box || h.box->IsEmpty() || !h.box->Contain(mouse.x, mouse.y)) {
            continue;
        }
        const size_t mi      = h.msgIndex;
        bool         handled = false;
        ctx_.state->mutate([&](TUIRenderState& st) {
            if (mi >= st.messages().size()) {
                return;
            }
            const auto& src = *st.messages()[mi];
            if (src.role != TUIMessage::Role::Interrupt || !src.interrupt) {
                return;
            }
            if (isWaiting(src)) {
                return; // 未处理不可折叠 (渲染侧同一判定, 这里再防一次)
            }
            auto& msg     = ctx_.state->mutableMessage(st, mi);
            msg.collapsed = !msg.collapsed;
            handled       = true;
        });
        if (!handled) {
            return false;
        }
        // 折叠后 (或展开已处理消息) 没有可交互控件: 顺带释放键盘焦点
        if (activeMsg_ == mi) {
            clearActive();
        }
        ctx_.postRedraw();
        return true;
    }

    // 命中检测 (命中区域为上一帧布局结果): 行元素框 + 行内区域两级判定
    for (const auto& h : hits_) {
        if (h.kind != HitBox::Kind::Form) {
            continue;
        }
        if (!h.box || h.box->IsEmpty()) {
            continue;
        }
        if (!h.box->Contain(mouse.x, mouse.y)) {
            continue;
        }
        if (!h.region.contains(mouse.x - h.box->x_min, mouse.y - h.box->y_min)) {
            continue;
        }

        // 命中后的动作在锁外执行 (confirm/cancel 内部再次加锁, 避免同锁重入)
        enum class Act : uint8_t {
            None,
            Confirm,
            Cancel,
            StateChanged,
        };
        const size_t mi      = h.msgIndex;
        const size_t blockIx = h.blockIndex;
        Act          act     = Act::None;

        ctx_.state->mutate([&](TUIRenderState& st) {
            if (mi >= st.messages().size()) {
                return;
            }
            const auto& msg = *st.messages()[mi];
            if (!isWaiting(msg)) {
                return;
            }
            const auto& desc = descriptorOf(msg);
            const auto& ui   = desc.ui;
            if (blockIx >= ui.blocks.size()) {
                return;
            }
            const auto& block = ui.blocks[blockIx];
            if (block.kind != "control" && block.kind != "submit") {
                return; // 内容块不可交互
            }

            // 提交行 (按块下标定位): 确认 / 取消
            if (block.kind == "submit") {
                act = (h.sub == kSubSubmitCancel) ? Act::Cancel : Act::Confirm;
                return;
            }

            // 控件命中: 语义 (选中/翻转/步进/聚焦) 由共享表单层处理
            auto* state = uiStateFor(msg);
            if (state == nullptr) {
                return;
            }
            const auto& items = desc.plain;
            // "点击候选项即提交整份表单"属中断层的域内约定 (描述层只表达"值变化即派发"):
            // 共享表单层按上下文回调询问该控件是否点击即提交
            UiRenderCtx pickCtx;
            pickCtx.commitOnPick = [&ui](const std::string& id) {
                for (const auto& b : ui.blocks) {
                    if (b.kind == "control" && controlIdOf(b) == id) {
                        return b.commitOnPick;
                    }
                }
                return false;
            };
            const UiFormAction action
                = handleFormControlHit(items, *state, h.controlId, h.sub, pickCtx);
            if (action == UiFormAction::None) {
                return;
            }
            ++state->version; // 状态变化 → 消息列表缓存失效与高度重估
            act = (action == UiFormAction::Submit) ? Act::Confirm : Act::StateChanged;
        });

        if (act == Act::None) {
            return false; // 未处理 (消息已结束/非交互块)
        }
        setActiveMsg(mi);
        switch (act) {
            case Act::Confirm:
                confirm(mi);
                break;
            case Act::Cancel:
                cancel(mi);
                break;
            case Act::StateChanged:
            default:
                ctx_.postRedraw();
                break;
        }
        return true;
    }
    return false;
}

bool InterruptView::handleKey(Event event) {
    const size_t mi = activeMsg_;
    if (mi == static_cast<size_t>(-1)) {
        return false;
    }

    enum class Act : uint8_t {
        None,
        Confirm,
        Escape,
        Handled,
    };
    Act  act        = Act::None;
    bool stillValid = false;

    // 校验激活消息仍可交互; 按键作用于当前聚焦控件 (状态修改在锁内完成)
    ctx_.state->mutate([&](TUIRenderState& st) {
        if (mi >= st.messages().size()) {
            return;
        }
        const auto& msg = *st.messages()[mi];
        if (!isWaiting(msg)) {
            return;
        }
        stillValid = true;

        // 回车提交整份表单; Esc 释放激活状态 (中断表单的"失焦"语义)
        if (event == Event::Escape) {
            act = Act::Escape;
            return;
        }
        if (event == Event::Return) {
            act = Act::Confirm;
            return;
        }

        const auto& items = descriptorOf(msg).plain;
        if (items.empty()) {
            return; // 无控件: 键盘不参与 (回车/Esc 已在上方处理)
        }
        auto* state = uiStateFor(msg);
        if (state == nullptr) {
            return;
        }
        // 描述变化时补齐新声明的控件 (已初始化的控件保留用户编辑的值)
        initFormState(*state, items);
        // 无焦点或焦点已失效 (控件被描述移除): 回到首个控件
        // (中断表单始终有一个焦点控件, 键盘输入总有去处)
        const bool focusValid
            = !state->focusedId.empty()
              && std::any_of(items.begin(), items.end(), [&](const pluginxx::ui::Item& it) {
                     return it.kind == "Control" && it.id == state->focusedId;
                 });
        if (!focusValid) {
            state->focusedId = firstControlId(items);
        }
        // 控件语义 (选中/翻转/步进/文本编辑/焦点移动) 由共享表单层处理
        if (handleFormKeyInput(items, *state, event)) {
            ++state->version; // 状态变化 → 消息列表缓存失效与高度重估
            act = Act::Handled;
        }
    });

    if (!stillValid) {
        clearActive();
        return false;
    }
    switch (act) {
        case Act::Confirm:
            confirm(mi);
            return true;
        case Act::Escape:
            clearActive();
            ctx_.postRedraw();
            return true;
        case Act::Handled:
            ctx_.postRedraw();
            return true;
        case Act::None:
        default:
            return false;
    }
}


} // namespace client
} // namespace agentxx
