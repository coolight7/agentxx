#include "agentxx-client/io/tui/components/overlays.h"
#include "agentxx-client/io/tui/agent_tui.h"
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
#include <exception>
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

namespace overlay_detail {

std::optional<utilxx_base::Json> tryParseJson(std::string_view text, std::string_view what) {
    try {
        return utilxx_base::Json::parse(text);
    } catch (const std::exception& e) {
        XX_LOGW("[tui] {} 不是合法 JSON: {}", what, e.what());
        return std::nullopt;
    }
}

} // namespace overlay_detail

// 通用 overlay (Text / Diff / Custom, 由插件 open_overlay 驱动) 与 MermaidDiagramOverlay

// ---------------------------------------------------------------------------
// MermaidDiagramOverlay
// ---------------------------------------------------------------------------

MermaidDiagramOverlay::MermaidDiagramOverlay(TUICtx& ctx, std::string mermaid, std::string title) :
    ctx_(ctx),
    mermaid_(std::move(mermaid)),
    title_(std::move(title)) {
    scrollable_ = std::make_shared<Scrollable>([this]() -> std::vector<ScrollItem> {
        return buildItems();
    });
    scrollable_->setStickToBottom(false);
    Add(scrollable_);
}

std::vector<ScrollItem> MermaidDiagramOverlay::buildItems() {
    const auto& theme = *ctx_.theme;
    const int   maxW  = std::max(40, ctx_.terminalSize().dimx - 10);
    if (cachedMermaid_ != mermaid_ || cachedMaxW_ != maxW || cachedThemeName_ != theme.name) {
        cachedMermaid_   = mermaid_;
        cachedMaxW_      = maxW;
        cachedThemeName_ = theme.name;
        cachedDiagram_   = markdown::parseMermaidStateDiagram(mermaid_);
        if (!cachedDiagram_.nodes.empty()) {
            cachedElement_ = markdown::renderMermaidStateDiagram(
                cachedDiagram_,
                maxW,
                theme.normalColor,
                markdown::diagramNodeColor(theme.markdownTheme)
            );
        } else {
            cachedElement_ = nullptr;
        }
    }
    if (!cachedElement_) {
        return {
            ScrollItem{ftxui::text(tr("graph.noDiagram")) | theme.dim(), false}
        };
    }
    return {
        ScrollItem{cachedElement_, false}
    };
}

ftxui::Element MermaidDiagramOverlay::OnRender() {
    const auto& theme = *ctx_.theme;
    // 标题: 插件自定义优先, 空则回退通用翻译
    const std::string titleText = title_.empty() ? std::string(tr("graph.title")) : title_;
    const int         margin    = 2;
    const auto        termSize  = ctx_.terminalSize();
    const int         termW     = termSize.dimx;
    const int         termH     = termSize.dimy;
    const int         wantW     = std::max(40, termW * 4 / 5);
    const int         wantH     = std::max(14, termH * 4 / 5);
    const int         availW    = std::max(1, termW - margin * 2);
    const int         availH    = std::max(1, termH - margin * 2);
    const int         popupW    = std::min(wantW, availW);
    const int         popupH    = std::min(wantH, availH);
    const auto        style     = TuiSurfaceStyle::fromTheme(theme);
    return tuiSurfacePopup(
               style,
               titleText,
               scrollable_->Render() | ftxui::flex,
               tr("overlay.scrollHint")
           )
           | ftxui::size(ftxui::WIDTH, ftxui::GREATER_THAN, popupW)
           | ftxui::size(ftxui::WIDTH, ftxui::LESS_THAN, popupW)
           | ftxui::size(ftxui::HEIGHT, ftxui::GREATER_THAN, popupH)
           | ftxui::size(ftxui::HEIGHT, ftxui::LESS_THAN, popupH);
}

bool MermaidDiagramOverlay::OnEvent(ftxui::Event event) {
    if (event == ftxui::Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    if (event.is_mouse()) {
        if (scrollable_->OnEvent(event)) {
            ctx_.postRedraw();
            return true;
        }
        return true;
    }
    if (event == ftxui::Event::ArrowUp) {
        scrollable_->setScrollOffset(scrollable_->scrollOffset() - 1);
        scrollable_->setStickToBottom(false);
        ctx_.postRedraw();
        return true;
    }
    if (event == ftxui::Event::ArrowDown) {
        scrollable_->setScrollOffset(scrollable_->scrollOffset() + 1);
        if (scrollable_->totalHeight() - scrollable_->viewportHeight()
            <= scrollable_->scrollOffset()) {
            scrollable_->setStickToBottom(true);
        }
        ctx_.postRedraw();
        return true;
    }
    return true;
}


// ---------------------------------------------------------------------------
// 通用 overlay: Text / Diff / Custom (open_overlay 驱动, 零插件特化)
// ---------------------------------------------------------------------------

namespace {

/// 通用 overlay 弹窗尺寸: 宽/高按屏占比, 不超过可用空间, 双约束防塌缩
/// (抄 Mermaid/Failed: 惰性 viewport 自然高度会塌缩成单行, 必须同时给
/// GREATER_THAN 下限)
void overlayPopupSize(
    const TUICtx& ctx,
    double        widthFrac,
    double        heightFrac,
    int&          popupW,
    int&          popupH
) {
    const auto termSize = ctx.terminalSize();
    const int  termW    = termSize.dimx;
    const int  termH    = termSize.dimy;
    const int  wantW    = std::max(40, static_cast<int>(static_cast<double>(termW) * widthFrac));
    const int  wantH    = std::max(10, static_cast<int>(static_cast<double>(termH) * heightFrac));
    const int  availW   = std::max(1, termW - 4);
    const int  availH   = std::max(1, termH - 4);
    popupW              = std::min(wantW, availW);
    popupH              = std::min(wantH, availH);
}

Element overlayFrame(
    TUICtx&               ctx,
    const TUITheme&       theme,
    const std::string&    title,
    Scrollable&           scrollable,
    const OverlayOptions& options = {}
) {
    double wFrac = 0.6, hFrac = 0.8;
    options.resolveFractions(wFrac, hFrac);
    int popupW = 0, popupH = 0;
    overlayPopupSize(ctx, wFrac, hFrac, popupW, popupH);
    const auto style = TuiSurfaceStyle::fromTheme(theme);
    // 底栏: 选项关闭时不显示提示 (面性风格下底栏是独立分区, 无提示则不渲染)
    const std::string footer
        = options.footer ? std::string{tr("overlay.scrollHint")} : std::string{};
    return tuiSurfacePopup(style, title, scrollable.Render() | flex, footer)
           | size(WIDTH, GREATER_THAN, popupW) | size(WIDTH, LESS_THAN, popupW)
           | size(HEIGHT, GREATER_THAN, popupH) | size(HEIGHT, LESS_THAN, popupH);
}

} // namespace

namespace {
/// 从已经解析的 JSON 对象组装弹窗选项
OverlayOptions overlayOptionsOf(const utilxx_base::Json& j);
} // namespace

OverlayOptions OverlayOptions::fromJson(std::string_view extraJson) {
    if (extraJson.empty() || extraJson == "{}") {
        return {};
    }
    const auto parsed = overlay_detail::tryParseJson(extraJson, "overlay options");
    if (!parsed.has_value() || !parsed->is_object()) {
        return {};
    }
    return overlayOptionsOf(*parsed);
}

void OverlayOptions::resolveFractions(double& wFrac, double& hFrac) const {
    // 预设比例: 紧凑 / 常规 / 大 / 全屏 (auto 与常规一致, 宽度由内容自适应)
    double presetW = 0.6;
    double presetH = 0.8;
    if (size == "compact") {
        presetW = 0.4;
        presetH = 0.5;
    } else if (size == "large") {
        presetW = 0.8;
        presetH = 0.8;
    } else if (size == "full") {
        presetW = 1.0;
        presetH = 1.0;
    }
    wFrac = (widthFrac > 0.0 && widthFrac <= 1.0) ? widthFrac : presetW;
    hFrac = (heightFrac > 0.0 && heightFrac <= 1.0) ? heightFrac : presetH;
}

TextOverlay::TextOverlay(TUICtx& ctx, std::string title, std::string content, bool markdown) :
    title_(std::move(title)),
    content_(std::move(content)),
    ctx_(ctx),
    markdown_(markdown) {
    scrollable_ = std::make_shared<Scrollable>([this]() -> std::vector<ScrollItem> {
        return buildItems();
    });
    scrollable_->setStickToBottom(false);
    Add(scrollable_);
}

std::vector<ScrollItem> TextOverlay::buildItems() {
    const auto& theme = *ctx_.theme;
    const int   maxW  = std::max(40, ctx_.terminalSize().dimx - 10);
    if (cachedContent_ != content_ || cachedMaxW_ != maxW || cachedThemeName_ != theme.name
        || cachedMarkdown_ != markdown_) {
        cachedContent_   = content_;
        cachedMaxW_      = maxW;
        cachedThemeName_ = theme.name;
        cachedMarkdown_  = markdown_;
        cachedAttachments_.clear();
        if (content_.empty()) {
            cachedElement_ = text(tr("info.empty")) | theme.dim();
        } else if (markdown_) {
            auto parser  = markdown::make_cmark_parser();
            auto ast     = parser->parse(content_);
            auto builder = std::make_shared<markdown::DomBuilder>();
            builder->set_max_width(maxW);
            cachedElement_
                = builder->build(ast, -1, theme.markdownTheme) | color(theme.normalColor);
            cachedAttachments_.push_back(std::move(builder));
        } else {
            cachedElement_ = paragraph(content_) | color(theme.normalColor);
        }
    }
    return {
        ScrollItem{cachedElement_, false}
    };
}

Element TextOverlay::OnRender() {
    return overlayFrame(ctx_, *ctx_.theme, title_, *scrollable_, options_);
}

bool TextOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    if (event.is_mouse()) {
        if (scrollable_->OnEvent(event)) {
            ctx_.postRedraw();
            return true;
        }
        return true;
    }
    if (overlayScrollByKey(ctx_, scrollable_, event)) {
        return true;
    }
    return true;
}

namespace {

/// 从已经解析的 JSON 对象组装弹窗选项 (parse 只做一次)
OverlayOptions overlayOptionsOf(const utilxx_base::Json& j) {
    OverlayOptions out;
    if (!j.is_object()) {
        return out;
    }
    out.size       = j.value("size", out.size);
    out.widthFrac  = j.value("width_frac", out.widthFrac);
    out.heightFrac = j.value("height_frac", out.heightFrac);
    out.footer     = j.value("footer", out.footer);
    out.stack      = j.value("stack", out.stack);
    if (j.contains("scroll") && j["scroll"].is_boolean() && !j["scroll"].get<bool>()) {
        out.footer = false;
    }
    return out;
}

/// 已解析的 JSON → 弹窗内容块 (文档对象取 blocks; 数组直接用; 单个块对象包成一项)
utilxx_base::Json overlayBlocksOfJson(const utilxx_base::Json& j) {
    utilxx_base::Json items = utilxx_base::Json::array();
    if (j.is_object() && j.contains("blocks") && j["blocks"].is_array()) {
        items = j["blocks"];
    } else if (j.is_array()) {
        items = j;
    } else if (j.is_object() && j.contains("kind")) {
        // 单个块对象等价于一块的数组
        items.push_back(j);
    }
    return items;
}

} // namespace

utilxx_base::Json overlayBlocksOf(std::string_view payload) {
    const auto parsed = overlay_detail::tryParseJson(
        payload.empty() ? std::string_view{"{}"} : payload,
        "overlay payload"
    );
    return parsed.has_value() ? overlayBlocksOfJson(*parsed) : utilxx_base::Json::array();
}

std::shared_ptr<ftxui::ComponentBase> createUniversalOverlay(
    TUICtx&               ctx,
    int                   type,
    std::string_view      title,
    std::string_view      payload,
    std::string_view      extraJson,
    std::string_view      ownerPlugin,
    std::function<void()> onClose
) {
    // options 与 TEXT 分支的 `markdown` 共用一次解析结果, 不重复 parse
    const auto extra   = (extraJson.empty() || extraJson == "{}")
                             ? utilxx_base::Json{utilxx_base::Json::object()}
                             : overlay_detail::tryParseJson(extraJson, "overlay options")
                                   .value_or(utilxx_base::Json::object());
    const OverlayOptions options = overlayOptionsOf(extra);
    switch (type) {
        case AGENTXX_OVERLAY_MERMAID: {
            if (payload.empty()) {
                return nullptr;
            }
            auto m = std::make_shared<MermaidDiagramOverlay>(
                ctx,
                std::string(payload),
                std::string(title)
            );
            m->onClose(std::move(onClose));
            return m;
        }
        case AGENTXX_OVERLAY_TEXT: {
            bool markdown = true;
            if (extra.is_object() && extra.contains("markdown")
                && extra["markdown"].is_boolean()) {
                markdown = extra["markdown"].get<bool>();
            }
            auto m = std::make_shared<TextOverlay>(
                ctx,
                std::string(title),
                std::string(payload),
                markdown
            );
            m->setOptions(options);
            m->onClose(std::move(onClose));
            return m;
        }
        case AGENTXX_OVERLAY_DIFF: {
            auto parsed = agentxx::client::parsePluginDiffPayload(payload);
            if (!parsed.has_value()) {
                return nullptr;
            }
            auto m = std::make_shared<DiffOverlay>(
                ctx,
                std::string(title),
                std::move(parsed->path),
                std::move(parsed->segments)
            );
            m->setOptions(options);
            m->onClose(std::move(onClose));
            return m;
        }
        case AGENTXX_OVERLAY_CUSTOM: {
            // payload 只解析一次: 失败的或既不是对象也不是数组的当坏输入处理
            utilxx_base::Json parsed = utilxx_base::Json::object();
            if (!payload.empty()) {
                const auto value = overlay_detail::tryParseJson(payload, "overlay payload");
                if (!value.has_value() || (!value->is_object() && !value->is_array())) {
                    return nullptr;
                }
                parsed = *value;
            }
            utilxx_base::Json items = overlayBlocksOfJson(parsed);
            auto m = std::make_shared<CustomOverlay>(
                ctx,
                std::string(title),
                std::move(items),
                std::string(ownerPlugin)
            );
            m->setOptions(options);
            m->onClose(std::move(onClose));
            return m;
        }
        default:
            return nullptr;
    }
}

DiffOverlay::DiffOverlay(
    TUICtx&                        ctx,
    std::string                    title,
    std::string                    path,
    std::vector<PluginDiffSegment> segments
) :
    ctx_(ctx),
    title_(std::move(title)),
    items_(buildContentItems(path, segments)) {
    scrollable_ = std::make_shared<Scrollable>([this]() -> std::vector<ScrollItem> {
        return buildItems();
    });
    scrollable_->setStickToBottom(false);
    Add(scrollable_);
}

std::vector<pluginxx::ui::Item> DiffOverlay::buildContentItems(
    const std::string&                    path,
    const std::vector<PluginDiffSegment>& segments
) {
    std::vector<pluginxx::ui::Item> out;
    // 段列表为空 (payload 没有可用段): 给一个空 diff, 由渲染层显示 "(no changes)"
    // —— 与原单段实现的表现一致 (打开弹窗不会看到空白)
    const size_t segCount = segments.empty() ? size_t{1} : segments.size();
    out.reserve(segCount * 2);
    for (size_t i = 0; i < segCount; ++i) {
        if (i > 0) {
            pluginxx::ui::Item divider;
            divider.kind = "Divider";
            out.push_back(std::move(divider));
        }
        pluginxx::ui::Item diff;
        diff.kind = "agentxx.Diff";
        // 文件路径只在首段展示 (多段是同一个文件的多处改动)
        diff.setClientString("path", (i == 0) ? path : std::string{});
        diff.setClientString(
            "oldStr", (i < segments.size()) ? segments[i].oldStr : std::string{}
        );
        diff.setClientString(
            "newStr", (i < segments.size()) ? segments[i].newStr : std::string{}
        );
        out.push_back(std::move(diff));
    }
    return out;
}

std::vector<ScrollItem> DiffOverlay::buildItems() {
    // 内容走共享组件层 (与工具展开体、CUSTOM overlay 同一套):
    // 每段一个 Diff 项, 段间一个 Divider 项; 分隔用面性风格的浅色区块
    // (与其它 overlay 一致, 不画横线)
    const auto& theme = *ctx_.theme;
    UiRenderCtx rc;
    rc.theme = &theme;
    // 内容宽度: 优先用滚动容器上一帧测到的可用宽度; 首帧还没测过时按弹窗尺寸估算
    // (不能用整屏宽度估算 —— 弹窗只占屏幕的一部分, 估宽了会算出过宽的并排列)
    const int measured = scrollable_ ? scrollable_->contentWidth() : -1;
    if (measured > 0) {
        rc.width = measured;
    } else {
        double wFrac = 0.6, hFrac = 0.8;
        int    popupW = 0, popupH = 0;
        options_.resolveFractions(wFrac, hFrac);
        overlayPopupSize(ctx_, wFrac, hFrac, popupW, popupH);
        rc.width = std::max(20, popupW - 4); // 外框左右各 2 格内边距
    }
    // 弹窗内容按整行铺开, 缩进由外框提供
    rc.indent         = 0;
    rc.separatorStyle = UiSeparatorStyle::Block;

    UiRenderResult res;
    agentxx::client::renderItems(items_, rc, res);

    std::vector<ScrollItem> out;
    out.reserve(res.rows.size() + 1);
    for (auto& row : res.rows) {
        ScrollItem item;
        item.element = std::move(row.element);
        item.hits    = std::move(row.regions);
        out.push_back(std::move(item));
    }
    if (out.empty()) {
        out.push_back(ScrollItem{text(tr("info.empty")) | color(theme.hintColor), false});
    }
    return out;
}

Element DiffOverlay::OnRender() {
    return overlayFrame(ctx_, *ctx_.theme, title_, *scrollable_, options_);
}

bool DiffOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    if (event.is_mouse()) {
        if (scrollable_->OnEvent(event)) {
            ctx_.postRedraw();
            return true;
        }
        return true;
    }
    if (overlayScrollByKey(ctx_, scrollable_, event)) {
        return true;
    }
    return true;
}

namespace {

/// 收集描述里各折叠分组的缺省展开状态 (键 = 组件 id)
void collectCollapseDefaults(
    const std::vector<pluginxx::ui::Item>&    items,
    std::map<std::string, bool, std::less<>>& out
) {
    for (const auto& item : items) {
        if (item.kind == "Collapse" && !item.id.empty()) {
            out[item.id] = item.expanded;
        }
        collectCollapseDefaults(item.children, out);
    }
}

} // namespace

CustomOverlay::CustomOverlay(
    TUICtx&           ctx,
    std::string       title,
    utilxx_base::Json items,
    std::string       ownerPlugin
) :
    ctx_(ctx),
    title_(std::move(title)),
    items_(std::move(items)),
    ownerPlugin_(std::move(ownerPlugin)) {
    scrollable_ = std::make_shared<Scrollable>([this]() -> std::vector<ScrollItem> {
        // CUSTOM overlay 内容走共享组件层 (与面板/Info/装饰/中断同一实现):
        // 每个子项携带可命中区域 (局部坐标), 点击经 Scrollable::hitTestItem
        // 定位子项后按区域派发 (滚动到视口外的子项不占点击区域)
        const auto& theme = *ctx_.theme;
        auto        reg   = ctx_.pluginManager ? ctx_.pluginManager->uiRegistrySnapshot() : nullptr;
        const auto* regPtr = reg.get();

        // 描述只在内容变化时解析一次 (每帧重解析并初始化表单状态是渲染副作用)
        if (documentDirty_) {
            formItems_ = pluginxx::ui::parseBlocks(items_);
            agentxx::client::initFormState(form_, formItems_);
            // 控件可能少了一批: 不在新内容里的焦点清掉, 键盘输入不再落到不存在的控件上
            if (!form_.focusedId.empty()) {
                const auto ids = agentxx::client::collectControlIds(formItems_);
                if (std::find(ids.begin(), ids.end(), form_.focusedId) == ids.end()) {
                    form_.focusedId.clear();
                }
            }
            collapseDefaults_.clear();
            collectCollapseDefaults(formItems_, collapseDefaults_);
            documentDirty_ = false;
        }

        agentxx::client::UiRenderCtx rc;
        rc.theme = &theme;
        // 内容宽度取滚动容器的实际可用宽度 (上一帧测量值; 首帧为 -1):
        // 弹窗边框/内边距/滚动条都要占列, 只用终端宽度估算会让"按可用宽度分配列宽"
        // 的组件 (Row 的等分列、Table 的自动列宽) 算出比实际更大的宽度 —— 元素被收缩
        // 后画面与命中区域就会错位 (点击落到空处)
        {
            const int measured = scrollable_ ? scrollable_->contentWidth() : -1;
            rc.width           = measured > 0 ? measured : (ctx_.terminalSize().dimx - 8);
        }
        rc.indent           = 0;
        rc.plugin           = ownerPlugin_;
        rc.ownerId          = std::string{AGENTXX_CLIENT_OVERLAY_OWNER};
        rc.registry         = regPtr;
        rc.separatorStyle   = agentxx::client::UiSeparatorStyle::Block;
        rc.collapseExpanded = [this](const std::string& id, bool defaultValue) {
            if (auto it = collapseStates_.find(id); it != collapseStates_.end()) {
                return it->second;
            }
            if (auto it = collapseDefaults_.find(id); it != collapseDefaults_.end()) {
                return it->second;
            }
            return defaultValue;
        };
        rc.form = &form_;

        UiRenderResult res;
        agentxx::client::renderItems(formItems_, rc, res);
        if (!res.builders.empty()) {
            mdBuilders_ = std::move(res.builders);
        }
        std::vector<ScrollItem> out;
        out.reserve(res.rows.size() + 1);
        for (auto& row : res.rows) {
            ScrollItem item;
            item.element = std::move(row.element);
            item.hits    = std::move(row.regions);
            out.push_back(std::move(item));
        }
        if (out.empty()) {
            out.push_back(ScrollItem{text(tr("info.empty")) | color(theme.hintColor), false});
        }
        return out;
    });
    scrollable_->setStickToBottom(false);
    Add(scrollable_);
}

void CustomOverlay::setDocument(utilxx_base::Json items) {
    if (!items.is_array()) {
        items = utilxx_base::Json::array();
    }
    if (items.dump() == items_.dump()) {
        return; // 内容没变：滚动位置、折叠状态、表单值都不动
    }
    items_          = std::move(items);
    documentDirty_ = true;
}

uint64_t CustomOverlay::ownerGeneration() const {
    auto reg = ctx_.pluginManager ? ctx_.pluginManager->uiRegistrySnapshot() : nullptr;
    return reg ? reg->generationOf(ownerPlugin_) : 0;
}

bool CustomOverlay::collapseExpandedState(const std::string& id) const {
    if (auto it = collapseStates_.find(id); it != collapseStates_.end()) {
        return it->second;
    }
    if (auto it = collapseDefaults_.find(id); it != collapseDefaults_.end()) {
        return it->second;
    }
    return true;
}

Element CustomOverlay::OnRender() {
    auto el = overlayFrame(ctx_, *ctx_.theme, title_, *scrollable_, options_);
    // 上报 overlay 区域尺寸 (区域 id 固定 `__overlay`): 插件按可用宽高重排内容,
    // 也作为 `pause_when_hidden` 定时器的门控依据 (可见性由打开/关闭时上报)
    if (auto mgr = ctx_.pluginManager) {
        mgr->reportRegionSize(
            std::string{AGENTXX_CLIENT_OVERLAY_OWNER},
            scrollable_->contentWidth(),
            scrollable_->totalHeight()
        );
    }
    return el;
}

bool CustomOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    if (event.is_mouse()) {
        const auto& mouse = event.mouse();
        // overlay 局部命中: 先经滚动容器把坐标映射到子项与子项内局部坐标,
        // 再按子项登记的区域分类处理 (折叠标题切换展开状态; 动作区域派发)
        // owner 固定 "__overlay", 被实例级动作绑定接住
        size_t index  = 0;
        int    localX = 0;
        int    localY = 0;
        if (scrollable_->hitTestItem(mouse.x, mouse.y, index, localX, localY)) {
            const auto& rows = scrollable_->items();
            if (index < rows.size()) {
                const auto* region = matchUiHitRegion(rows[index].hits, localX, localY);
                const bool  clicked
                    = (mouse.button == Mouse::Left && mouse.motion == Mouse::Released);
                if (region != nullptr && region->kind == UiHitRegionKind::Collapse && clicked) {
                    collapseStates_[region->id] = !collapseExpandedState(region->id);
                    ctx_.postRedraw();
                    return true;
                }
                if (region != nullptr && region->kind == UiHitRegionKind::Form && clicked) {
                    const auto action = agentxx::client::handleFormControlHit(
                        formItems_,
                        form_,
                        region->id,
                        region->sub
                    );
                    if (action != agentxx::client::UiFormAction::None) {
                        if (action == agentxx::client::UiFormAction::Submit) {
                            submitForm();
                        }
                        ctx_.postRedraw();
                        return true;
                    }
                }
                if (region != nullptr && region->kind == UiHitRegionKind::FormSubmit && clicked) {
                    const auto action = agentxx::client::handleFormSubmitHit(region->id);
                    if (action == agentxx::client::UiFormAction::Submit) {
                        submitForm();
                    } else if (action == agentxx::client::UiFormAction::Cancel) {
                        if (auto mgr = ctx_.pluginManager) {
                            mgr->dispatchAction(
                                ownerPlugin_,
                                AGENTXX_CLIENT_OVERLAY_OWNER,
                                std::string{agentxx::client::kFormCancelActionId},
                                "{}",
                                ownerGeneration()
                            );
                        }
                    }
                    ctx_.postRedraw();
                    return true;
                }
                if (region != nullptr && region->kind == UiHitRegionKind::Action && clicked) {
                    if (auto mgr = ctx_.pluginManager) {
                        mgr->dispatchAction(
                            ownerPlugin_,
                            AGENTXX_CLIENT_OVERLAY_OWNER,
                            region->id,
                            region->arg,
                            ownerGeneration()
                        );
                    }
                    ctx_.postRedraw();
                    return true;
                }
            }
        }
        if (scrollable_->OnEvent(event)) {
            ctx_.postRedraw();
            return true;
        }
        return true;
    }
    // 表单键盘输入 (有焦点时字符键进入控件)
    if (!form_.focusedId.empty()) {
        if (event == Event::Return) {
            submitForm();
            ctx_.postRedraw();
            return true;
        }
        if (agentxx::client::handleFormKeyInput(formItems_, form_, event)) {
            ctx_.postRedraw();
            return true;
        }
    }
    if (overlayScrollByKey(ctx_, scrollable_, event)) {
        return true;
    }
    return true;
}

void CustomOverlay::submitForm() {
    if (!agentxx::client::validateForm(formItems_, form_)) {
        return;
    }
    if (auto mgr = ctx_.pluginManager) {
        const std::string values = agentxx::client::formValues(formItems_, form_).dump();
        mgr->dispatchAction(
            ownerPlugin_,
            AGENTXX_CLIENT_OVERLAY_OWNER,
            std::string{agentxx::client::kFormSubmitActionId},
            values,
            ownerGeneration()
        );
    }
}


} // namespace agentxx::client
