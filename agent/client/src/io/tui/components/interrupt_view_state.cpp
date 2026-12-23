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

void InterruptView::setToolDisplayNameResolver(ToolDisplayNameFn fn) {
    toolDisplayName_ = std::move(fn);
}

void InterruptView::beginFrame() {
    hits_.clear();
}

void InterruptView::attachChannel(int64_t wireId, std::shared_ptr<InterruptResultChannel> ch) {
    channels_[wireId] = std::move(ch);
}

void InterruptView::releaseChannel(int64_t wireId) {
    channels_.erase(wireId);
    states_.erase(wireId);
}

void InterruptView::clear() {
    states_.clear();
    descriptors_.clear();
    channels_.clear();
    hits_.clear();
    activeMsg_ = static_cast<size_t>(-1);
}

bool InterruptView::isWaiting(const TUIMessage& msg) {
    return msg.role == TUIMessage::Role::Interrupt && msg.interrupt
           && msg.interrupt->interruptStatus == TUIMessage::InterruptStatus::Waiting;
}

size_t InterruptView::activeMsg() const {
    return activeMsg_;
}

void InterruptView::setActiveMsg(size_t msgIndex) {
    activeMsg_ = msgIndex;
    // 激活时确保表单状态已按描述初始化 (首次编辑前 edited=false)
    ctx_.state->mutate([&](TUIRenderState& st) {
        if (msgIndex < st.messages().size() && isWaiting(*st.messages()[msgIndex])) {
            (void)uiStateFor(*st.messages()[msgIndex]);
        }
    });
    ctx_.postRedraw();
}

void InterruptView::clearActive() {
    activeMsg_ = static_cast<size_t>(-1);
}

void InterruptView::onMessagesTrimmedHead(size_t count) {
    if (count == 0) {
        return;
    }
    // 激活消息 (键盘作用对象) 下标前移; 落在被删区时清除激活
    if (activeMsg_ != static_cast<size_t>(-1)) {
        const size_t shifted = indexAfterHeadTrim(activeMsg_, count);
        activeMsg_            = (shifted == kTrimmedAway) ? static_cast<size_t>(-1) : shifted;
    }
    // 上一帧登记的命中区下标同批前移: 命中框由下一次渲染重建, 在这之前收到的
    // 点击仍应按新下标作用到同一条消息; 指向被删消息的命中区直接丢弃
    trimHeadHits(
        hits_,
        count,
        [](const HitBox& hit) { return hit.msgIndex; },
        [](HitBox& hit, size_t index) { hit.msgIndex = index; }
    );
}

bool InterruptView::requestIdOf(const TUIMessage& msg, int64_t& out) {
    if (msg.role != TUIMessage::Role::Interrupt || !msg.interrupt) {
        return false;
    }
    out = msg.interrupt->interruptId;
    return true;
}

std::string InterruptView::controlIdOf(const middleware::InterruptUiBlock& block) {
    return block.id.empty() ? std::string{"value"} : block.id;
}

std::vector<pluginxx::ui::Item> InterruptView::plainItems(const std::vector<FormItem>& items) {
    std::vector<pluginxx::ui::Item> out;
    out.reserve(items.size());
    for (const auto& item : items) {
        out.push_back(item.item);
    }
    return out;
}

std::string InterruptView::firstControlId(const std::vector<pluginxx::ui::Item>& items) {
    // 注意: 这里比的是**组件项**的 kind ("Control"), 域内块词汇的 "control" 只用于
    // InterruptUiBlock (见 formItems)
    for (const auto& item : items) {
        if (item.kind == "Control" && !item.id.empty()) {
            return item.id;
        }
    }
    return {};
}

InterruptView::FormState* InterruptView::uiStateFor(const TUIMessage& msg) {
    // 表单状态只在等待处理期间存在: 已确认/已取消的消息不再新建
    if (!isWaiting(msg)) {
        return nullptr;
    }
    int64_t wireId = 0;
    if (!requestIdOf(msg, wireId)) {
        return nullptr;
    }
    auto [it, inserted] = states_.try_emplace(wireId);
    if (!inserted) {
        return &it->second;
    }
    // 惰性初始化: 按描述填充各控件状态 (key = 控件 id), 首个控件为键盘焦点
    auto&       state = it->second;
    const auto& desc  = descriptorOf(msg);
    initFormState(state, desc.plain);
    state.focusedId = firstControlId(desc.plain);
    return &state;
}

InterruptView::FormState* InterruptView::mutateUiState(const TUIMessage& msg) {
    auto* state = uiStateFor(msg);
    if (state == nullptr) {
        return nullptr;
    }
    ++state->version; // 驱动消息列表缓存失效 (高度/滚动重估)
    return state;
}

const InterruptView::FormState* InterruptView::stateOf(const TUIMessage& msg) const {
    int64_t wireId = 0;
    if (!requestIdOf(msg, wireId)) {
        return nullptr;
    }
    auto it = states_.find(wireId);
    return (it == states_.end()) ? nullptr : &it->second;
}

uint64_t InterruptView::stateVersion(const TUIMessage& msg) const {
    const auto* state = stateOf(msg);
    return state ? state->version : 0;
}

#ifdef AGENTXX_TUI_TEST_ACCESS
InterruptView::FormState InterruptView::formState(size_t msgIndex) {
    auto st = ctx_.state ? ctx_.state->readSnapshot() : ctx_.frameState;
    if (!st || msgIndex >= st->messages().size()) {
        return {};
    }
    const auto& msg    = *st->messages()[msgIndex];
    int64_t     wireId = 0;
    if (!requestIdOf(msg, wireId)) {
        return {};
    }
    auto* state = uiStateFor(msg); // 惰性初始化 (描述声明的默认值)
    return state != nullptr ? *state : FormState{};
}
#endif

std::string InterruptView::resolveLabel(std::string_view labelKey, std::string_view text) const {
    if (!labelKey.empty()) {
        auto translated = tr(labelKey);
        // 词表缺键时 t() 回退返回 key 本身 (便于发现漏配): 此时用字面文本更合适
        if (!translated.empty() && translated != labelKey) {
            return std::string{translated};
        }
    }
    return std::string{text};
}

bool InterruptView::sendSubmit(int64_t wireId, const InterruptFormSubmit& submit) {
    auto it = channels_.find(wireId);
    if (it == channels_.end() || !it->second) {
        XX_LOGW("[tui] interrupt submit dropped (no channel): id={}", wireId);
        return false;
    }
    // 结果经通道回传到 client 线程 (线程安全): 一次提交/取消整份表单
    it->second->async_send(
        utilxx_base::AsioErrorCode{},
        submit,
        [wireId](utilxx_base::AsioErrorCode ec) {
            if (ec) {
                XX_LOGW(
                    "[tui] interrupt submit failed (channel closed): id={}, {}",
                    wireId,
                    ec.message()
                );
            }
        }
    );
    return true;
}

void InterruptView::confirm(size_t msgIndex) {
    InterruptFormSubmit submit;
    bool                confirmed  = false;
    bool                needRedraw = false;
    int64_t             wireId     = 0;
    std::string         display;

    ctx_.state->mutate([&](TUIRenderState& st) {
        if (msgIndex >= st.messages().size()) {
            return;
        }
        const auto& src = *st.messages()[msgIndex];
        if (!isWaiting(src)) {
            return;
        }
        requestIdOf(src, wireId);
        // 没有回传通道 (请求已结束/未挂通道): 不能把界面标成已确认却发不出去,
        // 保持等待态, 下次再试
        if (!channels_.contains(wireId)) {
            return;
        }
        const auto& desc  = descriptorOf(src);
        const auto& ui    = desc.ui;
        const auto& items = desc.plain;
        auto*       state = mutateUiState(src); // 校验提示/提交结果影响渲染 → 递增版本
        if (state == nullptr) {
            return;
        }

        // 校验 (数值范围/整数约束/候选项缺失) 与取值都走共享表单层
        if (!validateForm(items, *state)) {
            needRedraw = true;
            return; // 校验失败: 提示保留在各控件下方, 不提交
        }
        auto              formState = formValues(items, *state);
        utilxx_base::Json values    = (formState.is_object() && formState.contains("values")
                                    && formState["values"].is_object())
                                          ? formState["values"]
                                          : utilxx_base::Json::object();

        // 提交结果展示文本 (状态行): 各控件结果值拼接 (标签: 值)
        for (const auto& block : ui.blocks) {
            if (block.kind != "control") {
                continue;
            }
            const auto id = controlIdOf(block);
            if (!values.contains(id)) {
                continue; // 未知控件形态不参与结果 (诊断行已提示)
            }
            auto label = resolveLabel(block.labelKey, block.label);
            if (label.empty()) {
                label = id;
            }
            if (!display.empty()) {
                display += ", ";
            }
            display += fmt::format("{}: {}", label, valueText(values[id]));
        }

        requestIdOf(src, wireId);
        submit.values                 = std::move(values);
        submit.Canceled               = false;
        confirmed                     = true;
        auto& mm                      = ctx_.state->mutableMessage(st, msgIndex);
        mm.interrupt->interruptStatus = TUIMessage::InterruptStatus::Confirmed;
        mm.interrupt->interruptResult = display;
        // 处理完成即自动折叠成一行摘要 (之后用户可自行展开/收起)
        mm.collapsed = true;
    });

    if (confirmed) {
        // 状态已固定, 表单编辑数据不再需要 (与 cancel 一样在这里回收)
        states_.erase(wireId);
        if (!sendSubmit(wireId, submit)) {
            XX_LOGW("[tui] interrupt confirmed but submit not delivered: id={}", wireId);
        }
        ctx_.postRedraw();
    } else if (needRedraw) {
        ctx_.postRedraw();
    }
}

void InterruptView::cancel(size_t msgIndex) {
    int64_t wireId = 0;
    bool    valid  = false;

    ctx_.state->mutate([&](TUIRenderState& st) {
        if (msgIndex >= st.messages().size() || !st.messages()[msgIndex]->interrupt) {
            return;
        }
        const auto& src = *st.messages()[msgIndex];
        if (!isWaiting(src)) {
            return;
        }
        wireId = src.interrupt->interruptId;
        valid  = true;
        // 标记同请求全部未操作消息为 Canceled (一条请求一份表单; 防御性遍历)
        for (size_t i = 0; i < st.messages().size(); ++i) {
            const auto& m = *st.messages()[i];
            if (m.role == TUIMessage::Role::Interrupt && m.interrupt
                && m.interrupt->interruptId == wireId
                && m.interrupt->interruptStatus == TUIMessage::InterruptStatus::Waiting) {
                auto& mm                      = ctx_.state->mutableMessage(st, i);
                mm.interrupt->interruptStatus = TUIMessage::InterruptStatus::Canceled;
                // 取消即自动折叠成一行摘要 (与提交同一个形态规则)
                mm.collapsed = true;
            }
        }
    });
    if (!valid) {
        return;
    }
    // 清理该请求的表单状态 (消息已固定状态, 编辑残留不再需要)
    states_.erase(wireId);
    InterruptFormSubmit submit;
    submit.Canceled = true;
    submit.values    = utilxx_base::Json::object();
    sendSubmit(wireId, submit);
    activeMsg_ = static_cast<size_t>(-1);
    ctx_.postRedraw();
}


} // namespace client
} // namespace agentxx
