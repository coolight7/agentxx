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

// 模型与会话选择弹窗: ModelSelectorOverlay / ModelConfigOverlay / SessionSelectorOverlay

// ---------------------------------------------------------------------------
// ModelSelectorOverlay
// ---------------------------------------------------------------------------

ModelSelectorOverlay::ModelSelectorOverlay(TUICtx& ctx) :
    ctx_(ctx),
    style_(UiActionStyle::fromTheme(*ctx.theme)) {}

void ModelSelectorOverlay::ensureItems() {
    const auto& st   = *ctx_.frameState;
    const int   lang = static_cast<int>(TUISettings::instance().effectiveLanguage());
    if (builtLanguage_ == lang && builtModelNames_ == st.modelNames) {
        return;
    }
    builtLanguage_   = lang;
    builtModelNames_ = st.modelNames;
    buildItems();
}

void ModelSelectorOverlay::buildItems() {
    const auto& st = *ctx_.frameState;

    std::vector<UiActionItem> items;
    items.reserve(st.modelNames.size() + 1);
    // 顶部固定条目: 打开模型配置表单 (新增模型; 与会话弹窗顶部"新会话"入口同理)
    // 注意: 只触发外部回调, 不调用 requestClose() —— 表单弹窗由外部替换本弹窗,
    // 取消表单时再重新打开本弹窗 (取消后回到列表并保留当前模型选中)
    items.push_back(UiActionItem{
        .id    = std::string{kAddModelId},
        .label = std::string{tr("model.add")},
        .onActivate =
            [this] {
                if (onAddModel_) {
                    onAddModel_();
                }
            },
    });
    for (const auto& name : st.modelNames) {
        items.push_back(UiActionItem{
            .id    = name,
            .label = name,
            .onActivate =
                [this, model = std::string{name}] {
                    confirmItem(model);
                },
        });
    }
    list_.setItems(std::move(items));

    // 首次渲染时把选中项对齐到当前使用中的模型 (须在 setItems 之后: 选中项按
    // 条目表定位; 之后以用户的选择为准)
    if (!initialAligned_) {
        list_.selectById(st.cachedModelName);
        initialAligned_ = true;
    }
    // 新增模型成功后再打开列表: 该项已出现在列表里则选中它 (未出现则保持原对齐)
    if (!selectAfterLoad_.empty()) {
        for (const auto& item : list_.items()) {
            if (item.id == selectAfterLoad_) {
                list_.selectById(selectAfterLoad_);
                selectAfterLoad_.clear();
                break;
            }
        }
    }
}

Element ModelSelectorOverlay::OnRender() {
    const auto& theme      = *ctx_.theme;
    const int   maxVisible = std::max(5, ctx_.terminalSize().dimy / 2);

    // 主题可能被设置弹窗切换: 每帧按当前主题刷新条目配色
    style_ = UiActionStyle::fromTheme(theme);
    hits_.beginFrame();
    ensureItems();

    Element list;
    if (list_.empty()) {
        // 尚未收到服务端模型信息响应 → 加载中; 已收到但为空 → 确实无可用模型
        list = text(ctx_.frameState->modelInfoLoaded ? tr("model.empty") : tr("model.loading"))
               | theme.dim();
    } else {
        // 条目整行高亮由 UiActionStyle 提供; 选中项带 focus, 配合 yframe 自动滚入视口
        list = list_.render(hits_, style_) | bold | yframe | vscroll_indicator
               | size(HEIGHT, LESS_THAN, maxVisible);
    }

    const auto surface = TuiSurfaceStyle::fromTheme(theme);
    return tuiSurfacePopup(surface, tr("model.title"), std::move(list), tr("model.hint"))
           | size(WIDTH, LESS_THAN, 50);
}

bool ModelSelectorOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    // 上下键/Enter/鼠标点击命中统一由条目列表处理 (命中 = 选中 + 激活 = 切换模型)
    const bool handled
        = event.is_mouse() ? list_.onMouseEvent(event.mouse(), hits_) : list_.onKeyEvent(event);
    if (handled) {
        ctx_.postRedraw();
        return true;
    }
    return true;
}

void ModelSelectorOverlay::confirmItem(std::string_view model) {
    if (model.empty()) {
        return;
    }
    ctx_.state->mutate([&](TUIRenderState& st) {
        st.cachedModelName = std::string{model};
    });
    if (onConfirm_) {
        onConfirm_(std::string{model});
    }
    requestClose();
}

// ---------------------------------------------------------------------------
// ModelConfigOverlay
// ---------------------------------------------------------------------------

namespace {

/// 带语言键的文本 (缺键回退 fallback, 见 tui_i18n.h)
pluginxx::ui::TextValue trText(std::string_view key, std::string_view fallback) {
    pluginxx::ui::TextValue v;
    v.key.assign(key);
    v.fallback.assign(fallback);
    return v;
}

/// 删除末尾一个 UTF-8 字符 (Backspace: 不产生半个字符)
void popUtf8Char(std::string& text) {
    if (text.empty()) {
        return;
    }
    size_t pos = text.size() - 1;
    while (pos > 0 && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) {
        --pos;
    }
    text.erase(pos);
}

/// 文本输入控件 (value 非空时作为初始值)
pluginxx::ui::ItemPtr makeTextControl(
    std::string_view id,
    std::string_view labelKey,
    std::string_view labelFallback,
    std::string_view helpKey,
    std::string_view helpFallback,
    std::string_view value = {}
) {
    pluginxx::ui::ItemPtr item = pluginxx::ui::build::control(
        "text",
        id,
        trText(labelKey, labelFallback),
        {},
        value.empty() ? std::string{} : utilxx_base::Json(std::string{value}).dump()
    );
    auto* control = pluginxx::ui::as<pluginxx::ui::ControlItem>(*item);
    if (!helpFallback.empty()) {
        control->help = trText(helpKey, helpFallback);
    }
    return item;
}

/// 整数输入控件 (上下键 / [ - ] [ + ] 步进, 受 min/max 约束)
pluginxx::ui::ItemPtr makeNumberControl(
    std::string_view id,
    std::string_view labelKey,
    std::string_view labelFallback,
    std::string_view helpKey,
    std::string_view helpFallback,
    int64_t          value,
    int64_t          minValue,
    int64_t          maxValue
) {
    pluginxx::ui::ItemPtr item = pluginxx::ui::build::control(
        "number",
        id,
        trText(labelKey, labelFallback),
        {},
        utilxx_base::Json(value).dump()
    );
    auto* control = pluginxx::ui::as<pluginxx::ui::ControlItem>(*item);
    control->integer = true;
    control->hasMin  = true;
    control->min     = static_cast<double>(minValue);
    control->hasMax  = true;
    control->max     = static_cast<double>(maxValue);
    control->hasStep = true;
    control->step    = 1.0;
    if (!helpFallback.empty()) {
        control->help = trText(helpKey, helpFallback);
    }
    return item;
}

/// 勾选框控件 (空格/点击翻转)
pluginxx::ui::ItemPtr makeCheckControl(
    std::string_view id,
    std::string_view labelKey,
    std::string_view labelFallback,
    std::string_view helpKey,
    std::string_view helpFallback,
    bool             value
) {
    pluginxx::ui::ItemPtr item = pluginxx::ui::build::control(
        "checkbox",
        id,
        trText(labelKey, labelFallback),
        {},
        utilxx_base::Json(value).dump()
    );
    auto* control = pluginxx::ui::as<pluginxx::ui::ControlItem>(*item);
    if (!helpFallback.empty()) {
        control->help = trText(helpKey, helpFallback);
    }
    return item;
}

/// 下拉候选项 (值 + 显示文本)
pluginxx::ui::ControlOption
    makeOption(std::string_view value, std::string_view labelKey, std::string_view labelFallback) {
    pluginxx::ui::ControlOption o;
    o.valueJson = utilxx_base::Json(std::string{value}).dump();
    o.label     = trText(labelKey, labelFallback);
    return o;
}

/// 下拉控件 (左右键 / 点击候选项切换)
pluginxx::ui::ItemPtr makeSelectControl(
    std::string_view                         id,
    std::string_view                         labelKey,
    std::string_view                         labelFallback,
    std::string_view                         helpKey,
    std::string_view                         helpFallback,
    std::vector<pluginxx::ui::ControlOption> options,
    std::string_view                         value
) {
    pluginxx::ui::ItemPtr item = pluginxx::ui::build::control(
        "select",
        id,
        trText(labelKey, labelFallback),
        {},
        utilxx_base::Json(std::string{value}).dump()
    );
    auto* control = pluginxx::ui::as<pluginxx::ui::ControlItem>(*item);
    control->options = std::move(options);
    if (!helpFallback.empty()) {
        control->help = trText(helpKey, helpFallback);
    }
    return item;
}

/// 去掉首尾空白 (所有用户输入统一处理)
std::string trimField(std::string_view s) {
    size_t begin = 0;
    size_t end   = s.size();
    auto   blank = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (begin < end && blank(s[begin])) {
        ++begin;
    }
    while (end > begin && blank(s[end - 1])) {
        --end;
    }
    return std::string{s.substr(begin, end - begin)};
}

} // namespace

ModelConfigOverlay::ModelConfigOverlay(TUICtx& ctx) :
    ctx_(ctx) {
    buildItems();
    scrollable_ = std::make_shared<Scrollable>([this]() -> std::vector<ScrollItem> {
        const auto&                  theme = *ctx_.theme;
        agentxx::client::UiRenderCtx rc;
        rc.theme = &theme;
        // 内容宽度取滚动容器上一帧的测量值 (与 CustomOverlay 一致):
        // 首帧未知时按终端宽度估算
        {
            const int measured = scrollable_ ? scrollable_->contentWidth() : -1;
            rc.width           = measured > 0 ? measured : (ctx_.terminalSize().dimx - 8);
        }
        rc.separatorStyle = agentxx::client::UiSeparatorStyle::Block;
        rc.form           = &form_;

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
        if (!errorText_.empty()) {
            out.push_back(ScrollItem{text(errorText_) | color(theme.errorColor), false});
        }
        return out;
    });
    scrollable_->setStickToBottom(false);
    Add(scrollable_);

    // 键盘输入默认作用于第一个控件 (Tab / Shift+Tab 在控件之间移动焦点)
    const auto ids = agentxx::client::collectControlIds(formItems_);
    if (!ids.empty()) {
        form_.focusedId = ids.front();
    }
}

namespace {

/// 模型配置表单: 基本字段 (名称 / 类型 / 地址 / 密钥 / 模型名)
void appendModelBasicFields(std::vector<pluginxx::ui::ItemPtr>& items) {
    // ---- 基本字段 ----
    items.push_back(makeTextControl(
        ModelConfigOverlay::kNameId,
        "model.form.name",
        "名称 *",
        "model.form.nameHelp",
        "模型标识, 弹窗列表显示名; 需唯一 (建议英文/数字/下划线)"
    ));
    items.push_back(makeSelectControl(
        ModelConfigOverlay::kTypeId,
        "model.form.type",
        "类型",
        "model.form.typeHelp",
        "接口类型; 决定 API 路径与请求/响应格式",
        {
            makeOption("openai", "", "openai"),
            makeOption("openai-responses", "", "openai-responses"),
            makeOption("anthropic", "", "anthropic"),
        },
        "openai"
    ));
    items.push_back(makeTextControl(
        ModelConfigOverlay::kBaseUrlId,
        "model.form.baseUrl",
        "API 地址",
        "model.form.baseUrlHelp",
        "如 https://api.example.com/v1; 留空则用该类型的官方地址"
    ));
    items.push_back(makeTextControl(
        ModelConfigOverlay::kApiPathId,
        "model.form.apiPath",
        "API 路径",
        "model.form.apiPathHelp",
        "可选; 留空按类型自动选择 (openai: /chat/completions, responses: /responses)"
    ));
    items.push_back(makeTextControl(
        ModelConfigOverlay::kApiKeyId,
        "model.form.apiKey",
        "API Key",
        "model.form.apiKeyHelp",
        "无鉴权服务填 EMPTY; 也可写成 ${ENV_NAME} 引用环境变量"
    ));
    items.push_back(makeTextControl(
        ModelConfigOverlay::kModelNameId,
        "model.form.modelName",
        "模型名",
        "model.form.modelNameHelp",
        "请求体里 model 字段的值, 如 deepseek-chat"
    ));
}

/// 模型配置表单: 高级选项 (数值 / 开关 / JSON)
void appendModelAdvancedFields(std::vector<pluginxx::ui::ItemPtr>& items) {
    using pluginxx::ui::build::caption;
    // ---- 高级选项 ----
    items.push_back(caption(std::string{tr("model.form.advanced")}));
    items.push_back(makeNumberControl(
        ModelConfigOverlay::kContextTokenId,
        "model.form.contextToken",
        "上下文 token 上限",
        "model.form.contextTokenHelp",
        "0 = 未指定 (上下文压缩用默认值)",
        0,
        0,
        10000000
    ));
    items.push_back(makeNumberControl(
        ModelConfigOverlay::kConnectTimeoutId,
        "model.form.connectTimeout",
        "连接超时 (秒)",
        "model.form.connectTimeoutHelp",
        "建立 HTTP 连接的超时时间",
        16,
        1,
        86400
    ));
    items.push_back(makeNumberControl(
        ModelConfigOverlay::kReadTimeoutId,
        "model.form.readTimeout",
        "读取超时 (秒)",
        "model.form.readTimeoutHelp",
        "相邻响应数据分段之间的最长间隔",
        60,
        1,
        86400
    ));
    items.push_back(makeNumberControl(
        ModelConfigOverlay::kMaxConnectionsId,
        "model.form.maxConnections",
        "最大并发连接数",
        "model.form.maxConnectionsHelp",
        "该 API 端点的连接池上限; 0 = 不限制",
        5,
        0,
        4096
    ));
    items.push_back(makeCheckControl(
        ModelConfigOverlay::kSendThinkingId,
        "model.form.sendThinking",
        "发送 thinking",
        "model.form.sendThinkingHelp",
        "请求时携带思考内容 (部分模型要求开启才能正常对话)",
        false
    ));
    items.push_back(makeCheckControl(
        ModelConfigOverlay::kReasoningSummaryId,
        "model.form.reasoningSummary",
        "请求思考摘要",
        "model.form.reasoningSummaryHelp",
        "Responses API 的 include 参数; 上游不支持 reasoning.summary_text 时需关闭, 否则 API 报 400",
        true
    ));
    items.push_back(makeSelectControl(
        ModelConfigOverlay::kSslVerifyId,
        "model.form.sslVerify",
        "TLS 证书校验",
        "model.form.sslVerifyHelp",
        "默认 = 跟随全局设置",
        {
            makeOption("default", "model.form.sslDefault", "默认"),
            makeOption("true", "model.form.sslOn", "开启"),
            makeOption("false", "model.form.sslOff", "关闭"),
        },
        "default"
    ));
    items.push_back(makeCheckControl(
        ModelConfigOverlay::kImageInputId,
        "model.form.imageInput",
        "图片输入",
        "model.form.imageInputHelp",
        "该模型支持图片输入 (开启后输入栏出现附件按钮)",
        false
    ));
    items.push_back(makeCheckControl(
        ModelConfigOverlay::kAudioInputId,
        "model.form.audioInput",
        "音频输入",
        "model.form.audioInputHelp",
        "该模型支持音频输入",
        false
    ));
    items.push_back(makeCheckControl(
        ModelConfigOverlay::kVideoInputId,
        "model.form.videoInput",
        "视频输入",
        "model.form.videoInputHelp",
        "该模型支持视频输入",
        false
    ));
    items.push_back(makeTextControl(
        ModelConfigOverlay::kExtraHeadersId,
        "model.form.extraHeaders",
        "额外请求头 (JSON)",
        "model.form.extraHeadersHelp",
        "可选; 形如 {\"X-Gateway\":\"xxx\"}, 留空表示不添加"
    ));
    items.push_back(makeTextControl(
        ModelConfigOverlay::kExtraConfigId,
        "model.form.extraConfig",
        "额外 API 参数 (JSON)",
        "model.form.extraConfigHelp",
        "可选; 合并进请求体, 如 {\"reasoning_effort\":\"high\"}"
    ));
}

/// 模型配置表单: 提交行 (保存 / 取消)
void appendModelSubmitRow(std::vector<pluginxx::ui::ItemPtr>& items) {
    using pluginxx::ui::build::button;
    using pluginxx::ui::build::call;
    using pluginxx::ui::build::divider;
    using pluginxx::ui::build::row;
    using pluginxx::ui::build::withGap;
    items.push_back(divider());
    // 提交行: __submit / __cancel 是域内约定 (见 ui_components.h), 由本组件处理
    items.push_back(withGap(
        row(
            button(std::string{tr("ui.save")}, call(kFormSubmitActionId), "normal"),
            button(std::string{tr("ui.cancel")}, call(kFormCancelActionId), "simple")
        ),
        pluginxx::ui::gen::kDefaultCellWidth * 2.0
    ));
}

} // namespace

void ModelConfigOverlay::buildItems() {
    using pluginxx::ui::build::caption;
    using pluginxx::ui::build::divider;

    formItems_.clear();
    // 说明: 配置落到哪、保存后如何生效
    formItems_.push_back(caption(std::string{tr("model.form.desc")}));
    formItems_.push_back(divider());

    appendModelBasicFields(formItems_);
    appendModelAdvancedFields(formItems_);
    appendModelSubmitRow(formItems_);

    // 表单状态初始化 (只初始化新控件, 已有输入保持不变)
    agentxx::client::initFormState(form_, formItems_);
}

Element ModelConfigOverlay::OnRender() {
    const auto& theme = *ctx_.theme;
    return overlayPopupFrame(
        ctx_,
        theme,
        tr("model.form.title"),
        tr("model.form.hint"),
        *scrollable_,
        OverlayPopupRule{
            .widthFrac  = 0.7,
            .heightFrac = 0.85,
            .minWidth   = 40,
            .minHeight  = 10,
        }
    );
}

bool ModelConfigOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    if (event.is_mouse()) {
        const auto& mouse  = event.mouse();
        size_t      index  = 0;
        int         localX = 0;
        int         localY = 0;
        if (scrollable_->hitTestItem(mouse.x, mouse.y, index, localX, localY)) {
            const auto& rows = scrollable_->items();
            if (index < rows.size()) {
                const auto* region = matchUiHitRegion(rows[index].hits, localX, localY);
                const bool  clicked
                    = (mouse.button == Mouse::Left && mouse.motion == Mouse::Released);
                if (clicked && region != nullptr
                    && region->kind == agentxx::client::UiHitRegionKind::Form) {
                    const auto action = agentxx::client::handleFormControlHit(
                        formItems_,
                        form_,
                        region->id,
                        region->sub
                    );
                    if (action != agentxx::client::UiFormAction::None) {
                        errorText_.clear();
                        ctx_.postRedraw();
                    }
                    return true;
                }
                if (clicked && region != nullptr
                    && region->kind == agentxx::client::UiHitRegionKind::FormSubmit) {
                    const auto action = agentxx::client::handleFormSubmitHit(region->id);
                    if (action == agentxx::client::UiFormAction::Submit) {
                        submitForm();
                    } else if (action == agentxx::client::UiFormAction::Cancel) {
                        requestClose();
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
    // 键盘: 有焦点控件时字符输入进控件; Enter 提交; 上/下键滚动内容区
    if (event == Event::Return) {
        submitForm();
        ctx_.postRedraw();
        return true;
    }
    if (agentxx::client::handleFormKeyInput(formItems_, form_, event)) {
        errorText_.clear();
        ctx_.postRedraw();
        return true;
    }
    // 控件未处理的方向键用于滚动内容区 (字段较多, 需要滚动查看/操作)
    if (overlayScrollByKey(ctx_, scrollable_, event)) {
        return true;
    }
    return true;
}

void ModelConfigOverlay::submitForm() {
    errorText_.clear();
    if (!agentxx::client::validateForm(formItems_, form_)) {
        return;
    }
    const auto values = agentxx::client::formValues(formItems_, form_);
    auto       mc     = configOfValues(values);
    if (!mc.has_value()) {
        errorText_ = mc.error();
        // 错误行排在内容末尾 (提交行下方): 滚动到底部让用户看到原因
        scrollable_->setStickToBottom(true);
        return;
    }
    const std::string err = onSubmit_ ? onSubmit_(mc.value()) : std::string{};
    if (!err.empty()) {
        errorText_ = err;
        scrollable_->setStickToBottom(true);
        return;
    }
    errorText_.clear();
    requestClose();
}

namespace {

/// 模型配置表单的取值读取 (把表单 JSON 转成文本 / 数字 / 开关 / JSON 对象)
class ModelFormValues {
public:

    explicit ModelFormValues(const utilxx_base::Json& v) :
        v_(v) {}

    utilxx_base::Json childOf(std::string_view id) const {
        auto it = v_.find(id);
        return (it == v_.end()) ? utilxx_base::Json{} : it.value();
    }

    std::string textOf(std::string_view id) const {
        const auto j = childOf(id);
        return j.is_string() ? trimField(j.get<std::string>()) : std::string{};
    }

    int64_t numberOf(std::string_view id, int64_t fallback) const {
        const auto j = childOf(id);
        if (j.is_number_integer()) {
            return j.get<int64_t>();
        }
        if (j.is_number()) {
            return static_cast<int64_t>(j.get<double>());
        }
        return fallback;
    }

    bool flagOf(std::string_view id, bool fallback) const {
        const auto j = childOf(id);
        return j.is_boolean() ? j.get<bool>() : fallback;
    }

    /// 取 JSON 对象型字段: 表单里是 JSON 对象文本, 也接受已解析的对象
    /// (调用方直接给出结构时无需再序列化); 语法/类型非法返回错误文本
    std::expected<void, std::string> jsonObjectOf(std::string_view id, utilxx_base::Json& out) const {
        const auto child = childOf(id);
        if (child.is_object()) {
            out = child;
            return {};
        }
        if (!child.is_string() && !child.is_null()) {
            // 数组/数值等非对象取值: 与"文本不是 JSON 对象"同样按错误处理
            return std::unexpected{fmt::format("{}: {}", id, tr("model.form.errJsonObject"))};
        }
        const std::string text
            = child.is_string() ? trimField(child.get<std::string>()) : std::string{};
        if (text.empty()) {
            return {};
        }
        try {
            auto parsed = utilxx_base::Json::parse(text);
            if (!parsed.is_object()) {
                return std::unexpected{fmt::format("{}: {}", id, tr("model.form.errJsonObject"))};
            }
            out = std::move(parsed);
            return {};
        } catch (const std::exception& e) {
            return std::unexpected{
                fmt::format("{}: {} ({})", id, tr("model.form.errJson"), e.what())
            };
        }
    }

private:

    const utilxx_base::Json& v_;
};

} // namespace

std::expected<agentxx::agent::ModelConfig, std::string>
    ModelConfigOverlay::configOfValues(const utilxx_base::Json& values) {
    using agentxx::agent::ModelConfig;
    const utilxx_base::Json& v = values.contains("values") ? values["values"] : values;
    const ModelFormValues    in{v};

    ModelConfig mc;
    mc.name = in.textOf(kNameId);
    if (mc.name.empty()) {
        return std::unexpected{std::string{tr("model.form.errName")}};
    }
    mc.type    = in.textOf(kTypeId);
    mc.baseUrl = in.textOf(kBaseUrlId);
    mc.apiPath = in.textOf(kApiPathId);
    mc.apiKey  = in.textOf(kApiKeyId);
    // 无鉴权服务的 Key 留空: 按 EMPTY 统一处理 (与写盘时一致)
    if (mc.apiKey.empty()) {
        mc.apiKey = "EMPTY";
    }
    mc.modelName = in.textOf(kModelNameId);
    mc.modelContextMaxToken
        = static_cast<size_t>(std::max<int64_t>(0, in.numberOf(kContextTokenId, 0)));
    mc.connectTimeoutSeconds = static_cast<int>(
        in.numberOf(kConnectTimeoutId, ModelConfig::defaultModelConfig.connectTimeoutSeconds)
    );
    mc.readChunkTimeoutSeconds = static_cast<int>(
        in.numberOf(kReadTimeoutId, ModelConfig::defaultModelConfig.readChunkTimeoutSeconds)
    );
    mc.maxConcurrentConnections = static_cast<size_t>(std::max<int64_t>(
        0,
        in.numberOf(
            kMaxConnectionsId,
            static_cast<int64_t>(ModelConfig::defaultModelConfig.maxConcurrentConnections)
        )
    ));
    mc.sendThinking            = in.flagOf(kSendThinkingId, false);
    mc.requestReasoningSummary = in.flagOf(kReasoningSummaryId, true);
    mc.imageInput              = in.flagOf(kImageInputId, false);
    mc.audioInput              = in.flagOf(kAudioInputId, false);
    mc.videoInput              = in.flagOf(kVideoInputId, false);

    const std::string ssl = in.textOf(kSslVerifyId);
    if (ssl == "true") {
        mc.sslVerify = true;
    } else if (ssl == "false") {
        mc.sslVerify = false;
    }

    utilxx_base::Json headers;
    if (auto ok = in.jsonObjectOf(kExtraHeadersId, headers); !ok.has_value()) {
        return std::unexpected{ok.error()};
    }
    for (const auto& [key, value] : headers.items()) {
        if (!value.is_string()) {
            return std::unexpected{std::string{tr("model.form.errHeaderValue")}};
        }
        mc.extraHeaders[std::string{key}] = value.get<std::string>();
    }
    utilxx_base::Json extraConfig;
    if (auto ok = in.jsonObjectOf(kExtraConfigId, extraConfig); !ok.has_value()) {
        return std::unexpected{ok.error()};
    }
    mc.extraConfig = std::move(extraConfig);
    return mc;
}

// ---------------------------------------------------------------------------
// SessionSelectorOverlay
// ---------------------------------------------------------------------------

namespace {

/// 会话占用大小的显示文本 (空串 = 未知/内存会话)
std::string sessionSizeText(uint64_t bytes) {
    if (bytes == 0) {
        return {};
    }
    constexpr double kKb = 1024.0;
    if (bytes < static_cast<uint64_t>(kKb * kKb)) {
        return fmt::format("{:.1f} KB", static_cast<double>(bytes) / kKb);
    }
    if (bytes < static_cast<uint64_t>(kKb * kKb * kKb)) {
        return fmt::format("{:.1f} MB", static_cast<double>(bytes) / (kKb * kKb));
    }
    return fmt::format("{:.2f} GB", static_cast<double>(bytes) / (kKb * kKb * kKb));
}

} // namespace

SessionSelectorOverlay::SessionSelectorOverlay(TUICtx& ctx) :
    ctx_(ctx),
    style_(UiActionStyle::fromTheme(*ctx.theme)) {
    // 选择项接近已加载列表末尾时预取下一页 (提前 kSessionPrefetchAhead 项):
    // 实现方内部做执行中去重与 hasMore 边界判断, 高频调用安全
    list_.onSelectionChanged([this](int index) {
        if (index + kSessionPrefetchAhead >= static_cast<int>(list_.size())
            && ctx_.requestMoreSessions) {
            ctx_.requestMoreSessions();
        }
    });
}

void SessionSelectorOverlay::ensureItems() {
    const auto& st   = *ctx_.frameState;
    uint64_t    sign = jsonHashMix(0, static_cast<uint64_t>(TUISettings::instance().effectiveLanguage()));
    sign             = jsonHashString(sign, ctx_.sessionId);
    sign             = jsonHashString(sign, st.sessionListKind);
    sign             = jsonHashMix(sign, st.sessionList.size());
    for (const auto& s : st.sessionList) {
        sign = jsonHashString(sign, s.sessionId);
        sign = jsonHashString(sign, s.title);
        sign = jsonHashString(sign, s.kind);
        sign = jsonHashString(sign, s.agentType);
        sign = jsonHashMix(sign, static_cast<uint64_t>(s.lastActiveMs));
        sign = jsonHashMix(sign, static_cast<uint64_t>(s.storeBytes));
    }
    if (built_ && sign == builtSignature_) {
        return;
    }
    builtSignature_ = sign;
    built_          = true;
    buildItems();
}

void SessionSelectorOverlay::buildItems() {
    const auto& st = *ctx_.frameState;

    std::vector<UiActionItem> items;
    items.reserve(st.sessionList.size() + 1);

    // 顶部固定 "新会话" 入口 (列表加载中也常驻, 保证始终可新建)
    items.push_back(UiActionItem{
        .id    = kNewSessionId,
        .label = std::string{tr("session.new")},
        .onActivate =
            [this] {
                requestActivate({});
            },
    });

    for (const auto& s : st.sessionList) {
        // 第一行: 会话名称 (title 为空时回退 sessionId); 第二行: 最近活动日期 + 占用大小
        // (占用来自服务端的会话目录统计, 供用户判断哪个会话值得清理)
        const bool        isCurrent = (s.sessionId == ctx_.sessionId);
        const std::string title     = s.title.empty() ? s.sessionId : s.title;
        std::string       hint      = utilxx_base::formatDateTimeMilliseconds(s.lastActiveMs);
        if (!s.agentType.empty()) {
            hint = s.agentType + "  " + hint;
        }
        if (const auto size = sessionSizeText(s.storeBytes); !size.empty()) {
            hint += "  " + size;
        }
        items.push_back(UiActionItem{
            .id    = std::string{kSessionIdPrefix} + s.sessionId,
            .label = isCurrent ? trf("session.current", title) : title,
            .hint  = std::move(hint),
            .onActivate =
                [this, id = s.sessionId] {
                    requestActivate(id);
                },
        });
    }
    list_.setItems(std::move(items));

    // 当前会话高亮: 首页列表异步到达, 因此每次重建都试一次 —— 选中项还停在顶部
    // "新会话" 入口时 (说明用户尚未自己移动选择) 自动选中当前会话, 打开弹窗即可
    // 看到自己正在哪个会话里; 当前会话不在已加载列表里 (更早期的会话) 时不动
    if (!currentSessionAutoSelected_ && !ctx_.sessionId.empty() && list_.selectedIndex() == 0) {
        const std::string target = std::string{kSessionIdPrefix} + ctx_.sessionId;
        for (const auto& item : list_.items()) {
            if (item.id == target) {
                list_.selectById(target);
                currentSessionAutoSelected_ = true;
                break;
            }
        }
    }
}

void SessionSelectorOverlay::beginRename() {
    const auto& st = *ctx_.frameState;
    // 选中 "新会话" 入口 (下标 0) 或空列表时不进入改名态
    const int index = list_.selectedIndex();
    if (st.sessionList.empty() || index <= 0 || index > static_cast<int>(st.sessionList.size())) {
        return;
    }
    const auto& target = st.sessionList[static_cast<size_t>(index - 1)];
    renameMode_        = true;
    renameSessionId_   = target.sessionId;
    renameText_        = target.title.empty() ? target.sessionId : target.title;
}

void SessionSelectorOverlay::submitRename() {
    const std::string title = renameText_;
    const std::string id    = renameSessionId_;
    renameMode_             = false;
    renameSessionId_.clear();
    renameText_.clear();
    if (title.empty() || !onRename_) {
        return;
    }
    onRename_(id, title);
}

Element SessionSelectorOverlay::OnRender() {
    const auto& theme      = *ctx_.theme;
    const int   maxVisible = std::max(5, ctx_.terminalSize().dimy / 2);

    style_ = UiActionStyle::fromTheme(theme);
    hits_.beginFrame();
    ensureItems();

    // 条目版式: 两行 (名称 / 最近活动时间); 当前会话的名称行用强调色加粗
    // (选中项的配色由下面的 bgcolor/color 统一覆盖, 因此仅在未选中时叠加)
    const std::string currentItemId = std::string{kSessionIdPrefix} + ctx_.sessionId;
    auto              rowBuilder
        = [&](const UiActionItem& item, bool selected, size_t) -> Element {
        Element name = text(item.label);
        if (!selected && item.id == currentItemId) {
            name = std::move(name) | bold | color(theme.accentColor);
        }
        Element row = vbox({
            std::move(name),
            text(item.hint) | theme.dim(),
        });
        if (selected) {
            row = row | bgcolor(theme.buttonActiveBgColor) | color(theme.buttonActiveTextColor)
                  | focus;
        } else {
            row = row | color(theme.normalColor);
        }
        return row;
    };

    // 分页状态行 (非选择项, 不登记命中): 加载中显示提示; 还有未加载会话时显示
    // 续取提示与已加载进度
    const auto& st = *ctx_.frameState;
    std::string tailHint;
    if (!st.sessionListLoaded) {
        tailHint = std::string{tr("session.loading")};
    } else if (!st.sessionListError.empty()) {
        // 取数失败: 说清楚原因, 而不是当成"一个会话都没有"
        tailHint = trf("session.loadFailed", st.sessionListError);
    } else if (st.sessionList.empty()) {
        tailHint = std::string{tr("session.empty")};
    } else if (st.sessionListLoadingMore) {
        tailHint = std::string{tr("session.loadingMore")};
    } else if (st.sessionListHasMore) {
        tailHint = st.sessionListTotalCount > 0
                       ? trf("session.loadedMore", st.sessionList.size(), st.sessionListTotalCount)
                       : std::string{tr("session.loadMore")};
    }

    Elements rows;
    // 会话种类筛选提示行 (Tab 切换根会话 / 派生会话)
    const bool subagentKind = st.sessionListKind == "subagent";
    rows.push_back(
        text(trf(
            "session.kindFilter",
            std::string{tr(subagentKind ? "session.kindSubagent" : "session.kindAgent")}
        ))
        | theme.dim()
    );
    // 改名编辑态: 输入行显示正在编辑的标题 (非编辑态没有输入行)
    if (renameMode_) {
        rows.push_back(hbox({
            text(std::string{tr("session.renamePrompt")}) | theme.dim(),
            text(" "),
            text(renameText_ + "_"),
        }));
    }
    rows.push_back(list_.render(hits_, style_, rowBuilder));
    if (!tailHint.empty()) {
        rows.push_back(text(tailHint) | theme.dim());
    }

    const auto surface = TuiSurfaceStyle::fromTheme(theme);
    return tuiSurfacePopup(
               surface,
               tr("session.title"),
               vbox(std::move(rows)) | bold | yframe | vscroll_indicator
                   | size(HEIGHT, LESS_THAN, maxVisible),
               tr("session.hint")
           )
           | size(WIDTH, LESS_THAN, 70);
}

bool SessionSelectorOverlay::OnEvent(Event event) {
    // 改名编辑态: 独占键盘 (输入标题; Enter 提交, Esc 取消), 列表不动
    if (renameMode_) {
        if (event == Event::Escape) {
            renameMode_ = false;
            renameSessionId_.clear();
            renameText_.clear();
            ctx_.postRedraw();
            return true;
        }
        if (event == Event::Return) {
            submitRename();
            ctx_.postRedraw();
            return true;
        }
        if (event == Event::Backspace) {
            popUtf8Char(renameText_);
            ctx_.postRedraw();
            return true;
        }
        if (event.is_character()) {
            renameText_ += event.character();
            ctx_.postRedraw();
            return true;
        }
        return true;
    }

    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    // Tab: 切换会话种类筛选 (根会话 / 派生会话), 切换后由实现方重新取列表
    if (event == Event::Tab) {
        const std::string current
            = ctx_.frameState ? ctx_.frameState->sessionListKind : std::string{"agent"};
        const std::string next = current == "subagent" ? std::string{"agent"} : std::string{"subagent"};
        if (onKindChange_) {
            onKindChange_(next);
        }
        ctx_.postRedraw();
        return true;
    }
    // Ctrl+R: 重命名选中会话
    if (event == Event::CtrlR) {
        beginRename();
        ctx_.postRedraw();
        return true;
    }
    // Up/Down/Home/End 移动 (接近末尾时自动预取), Enter/鼠标点击命中 = 确认
    const bool handled
        = event.is_mouse() ? list_.onMouseEvent(event.mouse(), hits_) : list_.onKeyEvent(event);
    if (handled) {
        ctx_.postRedraw();
        return true;
    }
    return true;
}

void SessionSelectorOverlay::requestActivate(std::string sessionId) {
    // 只记下目标并请求关闭: 真正的关闭与切换由事件循环在本次事件处理返回后执行
    // (flushClose -> closeFinished), 不在条目表的事件回调里移除模态
    activateRequested_ = true;
    pendingSessionId_  = std::move(sessionId);
    requestClose();
}

void SessionSelectorOverlay::closeFinished() {
    if (!activateRequested_) {
        // Esc 等直接关闭: 没有激活条目, 只关弹窗, 不新建也不切换会话
        return;
    }
    activateRequested_ = false;
    std::string target = std::move(pendingSessionId_);
    pendingSessionId_.clear();
    if (target.empty()) {
        // "新会话" 入口: 新建会话 (无历史)
        if (onNewSession_) {
            onNewSession_();
        }
        return;
    }
    if (onSelect_) {
        onSelect_(std::move(target));
    }
}

} // namespace agentxx::client
