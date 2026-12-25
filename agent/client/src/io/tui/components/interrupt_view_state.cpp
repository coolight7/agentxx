#include "agentxx-client/io/tui/components/interrupt_view.h"

#include "agentxx-client/io/tui/framework/json_hash.h"
#include "agentxx-client/io/tui/framework/owned_reflect.h"
#include "agentxx-client/io/tui/framework/trim_index.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/framework/ui_hit.h"
#include "agentxx-client/io/tui/markdown_block.h"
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
    // 行还在等待时保留表单状态与提交标记: 服务端更新到达之前, 用户已输入的
    // 内容不重置, 重复点击也不会再回传一次结果
    bool stillWaiting = false;
    auto snap         = ctx_.state->readSnapshot();
    if (snap) {
        for (const auto& m : snap->messages()) {
            if (m->role == TUIMessage::Role::Interrupt && m->interrupt
                && m->interrupt->interruptId == wireId && isWaiting(*m)) {
                stillWaiting = true;
                break;
            }
        }
    }
    if (!stillWaiting) {
        states_.erase(wireId);
        submitted_.erase(wireId);
    }
}

void InterruptView::clear() {
    states_.clear();
    descriptors_.clear();
    channels_.clear();
    submitted_.clear();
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

    ctx_.state->mutate([&](TUIRenderState& st) {
        if (msgIndex >= st.messages().size()) {
            return;
        }
        const auto& src = *st.messages()[msgIndex];
        if (!isWaiting(src)) {
            return;
        }
        requestIdOf(src, wireId);
        // 已提交过的请求: 等服务端更新, 不再重复回传
        if (submitted_.contains(wireId)) {
            return;
        }
        // 没有回传通道 (请求已结束/未挂通道): 发不出去, 保持原样, 下次再试
        if (!channels_.contains(wireId)) {
            return;
        }
        const auto& desc  = descriptorOf(src);
        const auto& items = desc.plain;
        auto*       state = mutateUiState(src); // 校验提示影响渲染 → 递增版本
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

        submit.values   = std::move(values);
        submit.Canceled = false;
        confirmed       = true;
    });

    if (confirmed) {
        submitted_.insert(wireId);
        if (!sendSubmit(wireId, submit)) {
            XX_LOGW("[tui] interrupt confirmed but submit not delivered: id={}", wireId);
            submitted_.erase(wireId);
            return;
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
        // 已提交/已取消过或通道已断开: 等服务端更新, 不再重复回传
        if (submitted_.contains(wireId) || !channels_.contains(wireId)) {
            return;
        }
        valid = true;
    });
    if (!valid) {
        return;
    }
    submitted_.insert(wireId);
    InterruptFormSubmit submit;
    submit.Canceled = true;
    submit.values    = utilxx_base::Json::object();
    if (!sendSubmit(wireId, submit)) {
        XX_LOGW("[tui] interrupt canceled but submit not delivered: id={}", wireId);
        submitted_.erase(wireId);
        return;
    }
    activeMsg_ = static_cast<size_t>(-1);
    ctx_.postRedraw();
}

} // namespace client
} // namespace agentxx
