#include "agentxx-client/io/tui/ui_components.h"
#include "ui_components_internal.h"

#include "agentxx-client/io/tui/framework/owned_reflect.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/components/spinner.h"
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
// 基础 helper
// ---------------------------------------------------------------------------
std::string spaces(int cols) {
    return (cols > 0) ? std::string(static_cast<size_t>(cols), ' ') : std::string{};
}

int contentWidth(const UiRenderCtx& ctx) {
    if (ctx.width <= 0) {
        return 0;
    }
    return std::max(1, ctx.width - ctx.indent);
}

std::string numText(double v) {
    if (!std::isfinite(v)) {
        return "0";
    }
    if (std::fabs(v - std::round(v)) < 1e-9) {
        return fmt::format("{:.0f}", v);
    }
    return fmt::format("{:.1f}", v);
}

std::string jsonText(const Json& v) {
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_boolean()) {
        return v.get<bool>() ? "true" : "false";
    }
    return v.is_null() ? std::string{} : v.dump();
}

Json jsonOf(const std::string& text) {
    if (text.empty()) {
        return Json{};
    }
    try {
        return Json::parse(text);
    } catch (const std::exception&) {
        return Json{};
    }
}

int optionIndex(const std::vector<pluginxx::ui::ControlOption>& options, const std::string& value) {
    if (options.empty()) {
        return 0;
    }
    const auto want = jsonText(jsonOf(value));
    for (size_t i = 0; i < options.size(); ++i) {
        if (jsonText(jsonOf(options[i].valueJson)) == want) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// 尺寸换算 (u → 列/行)
// ---------------------------------------------------------------------------
int colsOf(const SizeValue& size, int avail, bool atLeastOne) {
    if (size.isValue()) {
        return tuiUiCapabilities().colsOf(size.value, atLeastOne);
    }
    if (size.isPercent()) {
        if (avail <= 0) {
            return 0;
        }
        const int cols = static_cast<int>(static_cast<double>(avail) * size.value / 100.0 + 0.5);
        return (atLeastOne && cols < 1 && size.value > 0.0) ? 1 : std::max(0, cols);
    }
    return 0;
}

int rowsOf(const SizeValue& size, bool atLeastOne) {
    if (size.isValue()) {
        return tuiUiCapabilities().rowsOf(size.value, atLeastOne);
    }
    // 终端的高度基准无界, percent 退化为内容尺寸 (0 行)
    return 0;
}

int gapCols(const SizeValue& size) {
    if (size.isAuto()) {
        const int u = static_cast<int>(tuiUiCapabilities().gap);
        return tuiUiCapabilities().colsOf(u);
    }
    return colsOf(size, 0);
}

std::string_view tuiSpinnerFrame(int64_t frameMs) {
    // 帧序列与消息列表的加载动画共用一份 (见 components/spinner.h 的 kDefaultFrames)
    constexpr const auto& kFrames = SpinnerComponent::kDefaultFrames;
    const int64_t         kFrameMs = (frameMs > 0) ? frameMs : 90;
    const auto            now      = std::chrono::steady_clock::now().time_since_epoch();
    const auto            index    = static_cast<std::size_t>(
        (std::chrono::duration_cast<std::chrono::milliseconds>(now).count() / kFrameMs)
        % static_cast<int64_t>(kFrames.size())
    );
    return kFrames[index];
}

/// 加载动画的一格 (绘制阶段取帧)
///
/// 为什么不在建元素时取帧 (`text(tuiSpinnerFrame())`): 元素一旦被复用 (侧边栏
/// 的插件内容缓存会跨帧复用元素, 见 [content_cache.h]) 建元素时取的那一帧就会
/// 一直停在屏幕上, 动画看起来停住了。本节点每次绘制都按墙上时间重新取帧, 因此
/// 放进会被复用的元素里也能继续转。前景色由外层 `color` 装饰器铺到这一格上。
class SpinnerGlyphNode : public Node {
public:

    explicit SpinnerGlyphNode(int64_t frameMs) :
        frameMs_(frameMs) {}

    void ComputeRequirement() override {
        requirement_       = Requirement{};
        requirement_.min_x = 1;
        requirement_.min_y = 1;
    }

    void Render(Screen& screen) override {
        if (box_.IsEmpty()) {
            return;
        }
        screen.CellAt(box_.x_min, box_.y_min).character
            = std::string{tuiSpinnerFrame(frameMs_)};
    }

private:

    int64_t frameMs_ = 90;
};

Element spinnerGlyph(int64_t frameMs) {
    return std::make_shared<SpinnerGlyphNode>(frameMs);
}

Insets insetsOf(const Edges& edges) {
    Insets out;
    out.left   = tuiUiCapabilities().colsOf(edges.left);
    out.right  = tuiUiCapabilities().colsOf(edges.right);
    out.top    = tuiUiCapabilities().rowsOf(edges.top);
    out.bottom = tuiUiCapabilities().rowsOf(edges.bottom);
    return out;
}

std::string textOf(const TextValue& value, const UiRenderCtx& ctx) {
    const std::function<std::string(std::string_view)> lookup
        = ctx.translate != nullptr
              ? ctx.translate
              : std::function<std::string(std::string_view)>([](std::string_view key) {
                    if (key.empty()) {
                        return std::string{};
                    }
                    const std::string_view hit = tr(key);
                    // 语言表缺键时返回键本身 (见 tui_i18n): 视为缺键, 让 fallback 生效
                    if (hit.empty() || hit == key) {
                        return std::string{};
                    }
                    return std::string{hit};
                });
    return value.resolve(lookup);
}

Row stackRows(const Rows& rows, int dx, int dy) {
    Row      out;
    Elements els;
    int      offsetY = dy;
    for (const auto& row : rows) {
        els.push_back(row.element);
        for (const auto& region : row.regions) {
            out.regions.push_back(region.offsetBy(dx, offsetY));
        }
        offsetY += static_cast<int>(std::max<size_t>(1, row.lines));
    }
    out.lines = static_cast<size_t>(std::max(0, offsetY - dy));
    if (els.size() == 1) {
        out.element = std::move(els[0]);
    } else if (!els.empty()) {
        out.element = vbox(std::move(els));
    }
    if (out.lines == 0 || !out.element) {
        out.lines   = 1;
        out.element = text(" ");
    }
    return out;
}

// ---------------------------------------------------------------------------
// 文本与富文本
// ---------------------------------------------------------------------------
std::vector<std::string> textLines(const pluginxx::ui::TextItem& item, const UiRenderCtx& ctx) {
    const std::string value = textOf(item.text, ctx);
    if (value.empty()) {
        return {};
    }
    std::vector<std::string> lines = item.wrap
                                         ? wrapTextToLines(value, std::max(1, contentWidth(ctx)))
                                         : std::vector<std::string>{value};
    if (item.maxLines > 0 && lines.size() > static_cast<size_t>(item.maxLines)) {
        lines.resize(static_cast<size_t>(item.maxLines));
    }
    return lines;
}

} // namespace ui_detail
} // namespace client
} // namespace agentxx
