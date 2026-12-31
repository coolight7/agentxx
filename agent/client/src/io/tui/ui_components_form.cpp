#include "agentxx-client/io/tui/ui_components.h"
#include "ui_components_internal.h"

#include "agentxx-client/io/tui/framework/owned_reflect.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/markdown_block.h"
#include "agentxx-client/io/tui/text_layout.h"
#include "agentxx-client/io/tui/ui_value_runtime.h"
#include "fmt/format.h"
#include "ftxui/screen/terminal.hpp"
#include "markdown/state_diagram.hpp"
#include "utilxx/diff_util.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <limits>
#include <string>
#include <tuple>
#include <utility>

using namespace ftxui;

namespace agentxx {
namespace client {
namespace ui_detail {

// ---------------------------------------------------------------------------
// 交互控件与表单
// ---------------------------------------------------------------------------

std::string controlEditText(const ControlItem& item, const UiFormState* form) {
    if (form != nullptr) {
        if (const auto* state = form->find(item.id);
            state != nullptr && state->initialized && state->edited) {
            return state->editText;
        }
    }
    const Json value = jsonOf(item.value);
    if (value.is_string()) {
        return value.get<std::string>();
    }
    if (value.is_number()) {
        return numText(value.get<double>());
    }
    if (value.is_boolean()) {
        return value.get<bool>() ? "true" : "false";
    }
    return {};
}

int controlSelected(const ControlItem& item, const UiFormState* form) {
    if (form != nullptr) {
        if (const auto* state = form->find(item.id); state != nullptr && state->initialized) {
            return state->selected;
        }
    }
    return optionIndex(item.options, item.value);
}

bool controlChecked(const ControlItem& item, const UiFormState* form) {
    if (form != nullptr) {
        if (const auto* state = form->find(item.id); state != nullptr && state->initialized) {
            return state->checked;
        }
    }
    const Json value = jsonOf(item.value);
    return value.is_boolean() && value.get<bool>();
}

int inputFieldWidth(std::string_view value) {
    return std::max(4, pluginxx::ui::displayWidth(value) + 2);
}

std::string maskedText(std::string_view text) {
    size_t count = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        // 非 UTF-8 继续字节 (0b10xxxxxx) 不计入字符数
        if ((static_cast<unsigned char>(text[i]) & 0xC0U) != 0x80U) {
            ++count;
        }
    }
    std::string out;
    out.reserve(count * 3U); // "•" 在 UTF-8 里是 3 字节
    for (size_t i = 0; i < count; ++i) {
        out += "•";
    }
    return out;
}

Element inputFieldRow(
    const std::string&       value,
    const std::string&       placeholder,
    const pluginxx::ui::ControlItem& item,
    const UiRenderCtx&       ctx
) {
    const auto&        theme = *ctx.theme;
    const bool         empty = value.empty();
    const std::string& shown = empty ? placeholder : value;
    Element            el
        = text(" " + shown + " ") | color(empty ? theme.hintColor : theme.inputTextColor) | xflex;
    if (ctx.form != nullptr && ctx.form->focusedId == item.id) {
        el = el | bold | underlined;
    }
    return hbox({std::move(el)}) | bgcolor(theme.inputBgColor);
}

Element inputStepButton(std::string_view label, const TUITheme& theme) {
    return text(label) | bgcolor(theme.buttonBgColor) | color(theme.buttonTextColor);
}

void addControlRegion(
    std::vector<UiHitRegion>&          regions,
    const UiRenderCtx&                 ctx,
    const pluginxx::ui::ControlItem&   item,
    int                                x,
    int                                y,
    int                                w,
    int                                sub
) {
    UiHitRegion region;
    region.kind    = UiHitRegionKind::Form;
    region.x       = x;
    region.y       = y;
    region.w       = w;
    region.h       = 1;
    region.id      = item.id;
    region.sub     = sub;
    region.plugin  = ctx.plugin;
    region.ownerId = ctx.ownerId;
    regions.push_back(std::move(region));
}

const pluginxx::ui::ControlItem* findControl(
    const std::vector<ItemPtr>& items, std::string_view id
) {
    for (const auto& item : items) {
        if (item == nullptr) {
            continue;
        }
        if (const auto* control = pluginxx::ui::as<pluginxx::ui::ControlItem>(*item);
            control != nullptr && control->id == id) {
            return control;
        }
        if (!item->children.empty()) {
            if (const auto* hit = findControl(item->children, id); hit != nullptr) {
                return hit;
            }
        }
    }
    return nullptr;
}

std::string defaultEditText(const ControlItem& item) {
    return controlEditText(item, nullptr);
}

namespace {

/// 解析有限数值: 空串、非数字、inf、nan 都返回 false
bool parseFiniteNumber(const std::string& text, double& out) {
    if (text.empty()) {
        return false;
    }
    char*  end = nullptr;
    double v   = std::strtod(text.c_str(), &end);
    if (end == nullptr || end == text.c_str() || *end != '\0' || !std::isfinite(v)) {
        return false;
    }
    out = v;
    return true;
}

} // namespace

/// 按描述缺省值初始化一个控件的表单状态
void initControlState(const ControlItem& item, UiFormControlState& state) {
    state.initialized = true;
    state.selected    = optionIndex(item.options, item.value);
    const Json value  = jsonOf(item.value);
    state.checked     = value.is_boolean() && value.get<bool>();
    state.editText    = controlEditText(item, nullptr);
    state.edited      = false;
}

double parseNumber(const std::string& text, bool integer, double fallback) {
    double v = 0.0;
    if (!parseFiniteNumber(text, v)) {
        return fallback;
    }
    return integer ? std::round(v) : v;
}

void popCodePoint(std::string& text) {
    if (text.empty()) {
        return;
    }
    size_t i = text.size();
    while (i > 0 && (static_cast<unsigned char>(text[i - 1]) & 0xC0) == 0x80) {
        --i;
    }
    if (i > 0) {
        --i;
    }
    text.erase(i);
}

bool validateNumber(const ControlItem& item, UiFormControlState& state) {
    const std::string text = state.edited ? state.editText : defaultEditText(item);
    if (text.empty()) {
        state.tip = tr("ui.invalidNumber");
        return false;
    }
    double v = 0.0;
    if (!parseFiniteNumber(text, v)) {
        state.tip = item.integer ? std::string{tr("ui.invalidInteger")}
                                 : std::string{tr("ui.invalidNumber")};
        return false;
    }
    if (item.integer && std::fabs(v - std::round(v)) > 1e-9) {
        state.tip = std::string{tr("ui.invalidInteger")};
        return false;
    }
    if (item.hasMin && v < item.min) {
        state.tip = trf("ui.outOfRange", numText(item.min));
        return false;
    }
    if (item.hasMax && v > item.max) {
        state.tip = trf("ui.outOfRange", numText(item.max));
        return false;
    }
    state.tip.clear();
    return true;
}

double stepOf(const ControlItem& item) {
    return (item.hasStep && item.step > 0.0) ? item.step : 1.0;
}

/// 交互控件块 (Control: checkbox/switch/文本/数值/buttons/select; 表单提示行)
void renderControlBlock(const Item& rawItem, RowSink& sink) {
    const auto* control = pluginxx::ui::as<pluginxx::ui::ControlItem>(rawItem);
    if (control == nullptr) {
        return;
    }
    const ControlItem& item    = *control;
    const UiRenderCtx& ctx   = sink.ctx;
    const TUITheme&    theme = sink.theme;
    const bool         interactive = ctx.form != nullptr;
    // 禁用态: 不登记命中区域 (点不动) 且整行减淡
    const bool        disabled    = item.disabled;
    const std::string label       = textOf(item.label, ctx);
    const std::string help        = textOf(item.help, ctx);
    const bool        inlineLabel = (item.control == "checkbox" || item.control == "switch");
    /// 控件本体那一行；表头与说明行不走它
    const auto pushControl
        = [&](Element el, size_t lines, std::vector<UiHitRegion> regions) {
              if (disabled) {
                  el = std::move(el) | theme.dim();
                  regions.clear();
              }
              sink.push(std::move(el), lines, std::move(regions));
          };
    // 输入类控件 (text/number/password): help 作为输入框内的占位文本 (空值时显示),
    // 不再单起一行说明 (与主消息输入框的占位行为一致)
    const bool inputLike
        = (item.control == "text" || item.control == "number" || item.control == "password");
    if (!label.empty() && !inlineLabel) {
        sink.push(text(label) | color(theme.accentColor) | bold, 1);
    }
    if (!help.empty() && !inputLike) {
        const int helpW = std::max(1, contentWidth(ctx));
        for (const auto& line : wrapTextToLines(help, helpW)) {
            sink.push(text(line) | color(theme.hintColor) | theme.dim(), 1);
        }
    }
    const std::string caption = label.empty() ? item.id : label;
    if (inlineLabel) {
        const bool checked = controlChecked(item, ctx.form);
        Element    mark    = text(checked ? "[ ✓ ] " : "[   ] ")
                       | color(checked ? theme.accentColor : theme.hintColor);
        if (checked) {
            mark = mark | bold;
        }
        Element el = hbox({std::move(mark), text(caption) | color(theme.normalColor)});
        std::vector<UiHitRegion> regions;
        if (interactive && !disabled && !item.id.empty()) {
            addControlRegion(regions, ctx, item, 0, 0, 0, 0);
        }
        pushControl(std::move(el), 1, std::move(regions));
    } else if (item.control == "text" || item.control == "password") {
        // 整行输入框: 点击行内任意位置聚焦输入 (w = 0 表示延伸到行右边界)
        // 密码控件同样是输入框, 只是显示文本打码 (占位文本仍用 help)
        const std::string        value = controlEditText(item, ctx.form);
        std::vector<UiHitRegion> regions;
        if (interactive && !disabled && !item.id.empty()) {
            addControlRegion(regions, ctx, item, 0, 0, 0, 0);
        }
        pushControl(
            inputFieldRow(
                item.control == "password" ? maskedText(value) : value,
                help,
                item,
                ctx
            ),
            1,
            std::move(regions)
        );
    } else if (item.control == "number") {
        // 整行输入框 + 两端步进按钮 "[ - ]" / "[ + ]" (值区域撑满其余宽度)
        const std::string        value  = controlEditText(item, ctx.form);
        constexpr int            kStepW = 5; // "[ - ]" 与 "[ + ]" 的显示宽度
        const int                rowW   = contentWidth(ctx);
        Element                  el     = hbox({
            inputStepButton("[ - ]", theme),
            inputFieldRow(value, help, item, ctx) | flex,
            inputStepButton("[ + ]", theme),
        });
        std::vector<UiHitRegion> regions;
        if (interactive && !disabled && !item.id.empty()) {
            addControlRegion(regions, ctx, item, 0, 0, kStepW, kControlSubDec);
            if (rowW > kStepW * 2) {
                // 宽度可知: "+" 贴右边界, 值区域延伸到 "+" 之前
                // (顺序在 "+" 之后登记: 命中查询取第一个匹配项)
                addControlRegion(regions, ctx, item, rowW - kStepW, 0, kStepW, kControlSubInc);
                addControlRegion(regions, ctx, item, kStepW, 0, 0, kControlSubEdit);
            } else {
                // 宽度未知 (不限宽渲染): 按内容宽度估算
                const int valueW = inputFieldWidth(value.empty() ? help : value);
                addControlRegion(regions, ctx, item, kStepW, 0, valueW, kControlSubEdit);
                addControlRegion(regions, ctx, item, kStepW + valueW, 0, kStepW, kControlSubInc);
            }
        }
        pushControl(std::move(el), 1, std::move(regions));
    } else if (item.control == "buttons") {
        const int                selected = controlSelected(item, ctx.form);
        Elements                 els;
        std::vector<UiHitRegion> regions;
        int                      x = 0;
        for (size_t i = 0; i < item.options.size(); ++i) {
            const auto&       opt      = item.options[i];
            const std::string optLabel = textOf(opt.label, ctx);
            const std::string shown    = optLabel.empty() ? caption : optLabel;
            if (i > 0) {
                els.push_back(text(" "));
                ++x;
            }
            els.push_back(buttonElement(
                shown,
                (static_cast<int>(i) == selected) ? std::string{"accent"} : opt.color,
                "normal",
                theme,
                false,
                static_cast<int>(i) == selected
            ));
            if (interactive && !disabled && !item.id.empty()) {
                addControlRegion(
                    regions,
                    ctx,
                    item,
                    x,
                    0,
                    buttonWidth(shown),
                    static_cast<int>(i)
                );
            }
            x += buttonWidth(shown);
        }
        if (els.empty()) {
            els.push_back(text(tr("ui.none")) | color(theme.hintColor));
        }
        pushControl(hbox(std::move(els)), 1, std::move(regions));
    } else if (item.control == "select") {
        const int                selected = controlSelected(item, ctx.form);
        Elements                 els;
        std::vector<UiHitRegion> regions;
        int                      y = 0;
        for (size_t i = 0; i < item.options.size(); ++i) {
            const auto&       opt      = item.options[i];
            const std::string optLabel = textOf(opt.label, ctx);
            const std::string shown    = optLabel.empty() ? caption : optLabel;
            const bool        active   = (static_cast<int>(i) == selected);
            // 选中项: 指示符 + 反色底 (整行); 未选中: 同宽占位 + 普通色
            Element entry = hbox({
                text(active ? "+ " : "  "),
                text(shown) | color(itemColor(opt.color, theme)),
            });
            entry         = active ? entry | bgcolor(theme.buttonActiveBgColor)
                                 | color(theme.buttonActiveTextColor) | bold
                                   : entry;
            els.push_back(std::move(entry));
            if (interactive && !disabled && !item.id.empty()) {
                addControlRegion(regions, ctx, item, 0, y, 0, static_cast<int>(i));
            }
            ++y;
        }
        if (els.empty()) {
            els.push_back(text(tr("ui.none")) | color(theme.hintColor));
        }
        pushControl(
            vbox(std::move(els)),
            static_cast<size_t>(std::max(1, y)),
            std::move(regions)
        );
    } else {
        sink.push(text(fmt::format("[control: {}]", item.control)) | color(theme.hintColor), 1);
    }
    if (ctx.form != nullptr) {
        if (const auto* state = ctx.form->find(item.id);
            state != nullptr && state->initialized && !state->tip.empty()) {
            sink.push(text(state->tip) | color(theme.errorColor), 1);
        }
    }
}

} // namespace ui_detail

using namespace agentxx::client::ui_detail;

// ---------------------------------------------------------------------------
// 表单状态
// ---------------------------------------------------------------------------

void initFormState(UiFormState& form, const std::vector<pluginxx::ui::ItemPtr>& items) {
    for (const auto& item : items) {
        if (item == nullptr) {
            continue;
        }
        if (const auto* control = pluginxx::ui::as<pluginxx::ui::ControlItem>(*item);
            control != nullptr && !control->id.empty()) {
            auto& state = form.ensure(control->id);
            if (!state.initialized) {
                initControlState(*control, state);
            }
        }
        if (!item->children.empty()) {
            initFormState(form, item->children);
        }
    }
}

std::vector<std::string> collectControlIds(const std::vector<pluginxx::ui::ItemPtr>& items) {
    std::vector<std::string> out;
    for (const auto& item : items) {
        if (item == nullptr) {
            continue;
        }
        if (const auto* control = pluginxx::ui::as<pluginxx::ui::ControlItem>(*item);
            control != nullptr && !control->id.empty()) {
            out.push_back(control->id);
        }
        if (!item->children.empty()) {
            auto sub = collectControlIds(item->children);
            out.insert(out.end(), sub.begin(), sub.end());
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// 表单交互
// ---------------------------------------------------------------------------

UiFormAction handleFormControlHit(
    const std::vector<pluginxx::ui::ItemPtr>& items,
    UiFormState&                             form,
    std::string_view                         controlId,
    int                                      sub,
    const UiRenderCtx&                       ctx
) {
    const pluginxx::ui::ControlItem* item = findControl(items, controlId);
    if (item == nullptr || item->id.empty()) {
        return UiFormAction::None;
    }
    if ((item->control == "buttons" || item->control == "select")
        && (sub < 0 || sub >= static_cast<int>(item->options.size()))) {
        return UiFormAction::None;
    }
    if (item->control == "number" && sub != kControlSubDec && sub != kControlSubInc
        && sub != kControlSubEdit) {
        return UiFormAction::None;
    }
    auto& state = form.ensure(item->id);
    if (!state.initialized) {
        initControlState(*item, state);
    }
    form.focusedId = item->id;
    state.tip.clear();

    if (item->control == "checkbox" || item->control == "switch") {
        state.checked = !state.checked;
        ++form.version;
        return UiFormAction::Changed;
    }
    if (item->control == "buttons" || item->control == "select") {
        state.selected = sub;
        ++form.version;
        // "点击即提交"属中断表单的域内约定 (描述层只表达"值变化即派发")
        const bool commitOnPick = (ctx.commitOnPick != nullptr) && ctx.commitOnPick(item->id);
        return commitOnPick ? UiFormAction::Submit : UiFormAction::Changed;
    }
    if (item->control == "number") {
        if (sub == kControlSubEdit) {
            // 聚焦输入框 (首次聚焦时把缺省值填入编辑文本)
            if (!state.edited) {
                state.editText = defaultEditText(*item);
            }
            ++form.version;
            return UiFormAction::Changed;
        }
        const double step = stepOf(*item);
        const double base = parseNumber(
            state.edited ? state.editText : defaultEditText(*item),
            item->integer,
            0.0
        );
        double v = base + ((sub == kControlSubInc) ? step : -step);
        if (item->hasMin) {
            v = std::max(v, item->min);
        }
        if (item->hasMax) {
            v = std::min(v, item->max);
        }
        state.editText = numText(v);
        state.edited   = true;
        ++form.version;
        return UiFormAction::Changed;
    }
    if (item->control == "text" || item->control == "password") {
        if (!state.edited) {
            state.editText = defaultEditText(*item);
        }
        ++form.version;
        return UiFormAction::Changed;
    }
    return UiFormAction::None;
}

UiFormAction handleFormSubmitHit(std::string_view actionId) {
    if (actionId == kFormSubmitActionId) {
        return UiFormAction::Submit;
    }
    if (actionId == kFormCancelActionId) {
        return UiFormAction::Cancel;
    }
    return UiFormAction::None;
}

bool handleFormKeyInput(
    const std::vector<pluginxx::ui::ItemPtr>& items,
    UiFormState&                             form,
    const ftxui::Event&                      event
) {
    // Escape: 释放焦点
    if (event == ftxui::Event::Escape) {
        if (form.focusedId.empty()) {
            return false;
        }
        form.focusedId.clear();
        ++form.version;
        return true;
    }
    // Tab / Shift+Tab: 在控件间移动焦点 (只有这两个键才需要控件顺序)
    if (event == ftxui::Event::Tab || event == ftxui::Event::TabReverse) {
        const auto ids = collectControlIds(items);
        if (ids.empty()) {
            return false;
        }
        const bool forward = (event == ftxui::Event::Tab);
        int        current = -1;
        for (size_t i = 0; i < ids.size(); ++i) {
            if (ids[i] == form.focusedId) {
                current = static_cast<int>(i);
                break;
            }
        }
        const int n    = static_cast<int>(ids.size());
        int       next = forward ? (current + 1) % n : ((current <= 0 ? n : current) - 1);
        form.focusedId = ids[static_cast<size_t>(std::max(0, next))];
        if (auto& state = form.ensure(form.focusedId); !state.initialized) {
            if (const auto* nextItem = findControl(items, form.focusedId); nextItem != nullptr) {
                initControlState(*nextItem, state);
            } else {
                state.initialized = true;
            }
        }
        ++form.version;
        return true;
    }
    if (form.focusedId.empty()) {
        return false;
    }
    const pluginxx::ui::ControlItem* item = findControl(items, form.focusedId);
    if (item == nullptr) {
        return false;
    }
    auto& state = form.ensure(item->id);
    if (!state.initialized) {
        initControlState(*item, state);
    }

    // 非输入类控件: 方向键/空格改变选中状态 (与中断表单同一套键盘语义)
    if (item->control == "buttons") {
        if (event == ftxui::Event::ArrowLeft || event == ftxui::Event::ArrowRight) {
            const int n = static_cast<int>(item->options.size());
            if (n > 0) {
                const int dir  = (event == ftxui::Event::ArrowRight) ? 1 : n - 1;
                state.selected = (state.selected + dir) % n;
            }
            state.tip.clear();
            ++form.version;
            return true;
        }
        return false;
    }
    if (item->control == "select") {
        if (event == ftxui::Event::ArrowUp || event == ftxui::Event::ArrowDown) {
            const int n     = static_cast<int>(item->options.size());
            const int delta = (event == ftxui::Event::ArrowUp) ? -1 : 1;
            state.selected  = std::clamp(state.selected + delta, 0, std::max(0, n - 1));
            state.tip.clear();
            ++form.version;
            return true;
        }
        return false;
    }
    if (item->control == "checkbox" || item->control == "switch") {
        if (event.is_character() && event.character() == " ") {
            state.checked = !state.checked;
            state.tip.clear();
            ++form.version;
            return true;
        }
        return false;
    }
    // 输入类控件 (text / number / password)
    if (item->control != "text" && item->control != "number" && item->control != "password") {
        return false;
    }
    if (item->control == "number"
        && (event == ftxui::Event::ArrowUp || event == ftxui::Event::ArrowDown)) {
        const double step = stepOf(*item);
        const double base = parseNumber(
            state.edited ? state.editText : defaultEditText(*item),
            item->integer,
            0.0
        );
        double v = base + ((event == ftxui::Event::ArrowUp) ? step : -step);
        if (item->hasMin) {
            v = std::max(v, item->min);
        }
        if (item->hasMax) {
            v = std::min(v, item->max);
        }
        state.editText = numText(v);
        state.edited   = true;
        state.tip.clear();
        ++form.version;
        return true;
    }
    // 单行输入框无光标定位: 左右方向键处理掉, 避免落到其他组件 (如滚动)
    if (event == ftxui::Event::ArrowLeft || event == ftxui::Event::ArrowRight) {
        return true;
    }
    if (event.is_character()) {
        const std::string ch = event.character();
        if (item->control == "number") {
            // 数值框只接受数字与一个小数点/负号
            for (char c : ch) {
                const bool ok = std::isdigit(static_cast<unsigned char>(c)) != 0 || c == '.'
                                || c == '-' || c == '+';
                if (!ok) {
                    return true; // 处理但忽略
                }
            }
        }
        if (!state.edited) {
            // 首次输入: 替换缺省值 (与"点击输入框后直接输入"的语义一致)
            state.editText.clear();
            state.edited = true;
        }
        state.editText += ch;
        state.tip.clear();
        ++form.version;
        return true;
    }
    if (event == ftxui::Event::Backspace) {
        state.edited = true;
        popCodePoint(state.editText);
        state.tip.clear();
        ++form.version;
        return true;
    }
    if (event == ftxui::Event::Delete) {
        state.editText.clear();
        state.edited = true;
        state.tip.clear();
        ++form.version;
        return true;
    }
    return false;
}

namespace {

/// 校验表单 (递归); changed 表示有控件状态或提示被改写
bool validateFormImpl(
    const std::vector<pluginxx::ui::ItemPtr>& items,
    UiFormState&                             form,
    bool&                                    changed
) {
    bool ok = true;
    for (const auto& item : items) {
        if (item == nullptr) {
            continue;
        }
        if (const auto* control = pluginxx::ui::as<pluginxx::ui::ControlItem>(*item);
            control != nullptr && !control->id.empty()) {
            auto& state = form.ensure(control->id);
            if (!state.initialized) {
                initControlState(*control, state);
                changed = true;
            }
            const std::string oldTip = state.tip;
            if (control->control == "number") {
                if (!validateNumber(*control, state)) {
                    ok = false;
                }
            } else if ((control->control == "buttons" || control->control == "select")
                       && control->options.empty()) {
                // 无候选项: 该控件的值无法确定, 拒绝提交并提示 (与渲染诊断行一致)
                state.tip = std::string{tr("ui.noOptions")};
                ok        = false;
            }
            if (state.tip != oldTip) {
                changed = true;
            }
        }
        if (!item->children.empty() && !validateFormImpl(item->children, form, changed)) {
            ok = false;
        }
    }
    return ok;
}

} // namespace

bool validateForm(const std::vector<pluginxx::ui::ItemPtr>& items, UiFormState& form) {
    bool       changed = false;
    const bool ok      = validateFormImpl(items, form, changed);
    // 只有确实改了状态或提示才递增版本, 避免每次校验都让内容缓存失效
    if (changed) {
        ++form.version;
    }
    return ok;
}

utilxx_base::Json formValues(const std::vector<pluginxx::ui::ItemPtr>& items, UiFormState& form) {
    utilxx_base::Json values = utilxx_base::Json::object();
    /// 递归收集控件值到同一层对象 (容器内的控件与顶层控件平级)
    std::function<void(const std::vector<pluginxx::ui::ItemPtr>&)> collect
        = [&](const std::vector<pluginxx::ui::ItemPtr>& list) {
              for (const auto& item : list) {
                  if (item == nullptr) {
                      continue;
                  }
                  if (const auto* control = pluginxx::ui::as<pluginxx::ui::ControlItem>(*item);
                      control != nullptr && !control->id.empty()) {
                      auto& state = form.ensure(control->id);
                      if (!state.initialized) {
                          initControlState(*control, state);
                      }
                      if (control->control == "checkbox" || control->control == "switch") {
                          values[control->id] = state.checked;
                      } else if (control->control == "buttons" || control->control == "select") {
                          const int idx = std::clamp(
                              state.selected,
                              0,
                              std::max(0, static_cast<int>(control->options.size()) - 1)
                          );
                          if (!control->options.empty()) {
                              values[control->id]
                                  = jsonOf(control->options[static_cast<size_t>(idx)].valueJson);
                          }
                      } else if (control->control == "number") {
                          const std::string text
                              = state.edited ? state.editText : defaultEditText(*control);
                          const double v = parseNumber(text, control->integer, 0.0);
                          // 整数控件写整数 (与声明一致), 浮点控件保留小数
                          if (control->integer) {
                              values[control->id] = utilxx_base::Json(static_cast<int64_t>(v));
                          } else {
                              values[control->id] = utilxx_base::Json(v);
                          }
                      } else if (control->control == "text" || control->control == "password") {
                          values[control->id]
                              = state.edited ? state.editText : defaultEditText(*control);
                      }
                      // 未知控件形态不参与结果 (渲染为不可交互的诊断行)
                  }
                  if (!item->children.empty()) {
                      collect(item->children);
                  }
              }
          };
    collect(items);
    utilxx_base::Json out = utilxx_base::Json::object();
    out["values"]         = std::move(values);
    return out;
}

} // namespace client
} // namespace agentxx
