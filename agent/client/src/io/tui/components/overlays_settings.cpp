#include "agentxx-client/io/tui/components/overlays.h"
#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/plugin_ui_items.h"
#include "agentxx-client/io/tui/surface.h"
#include "agentxx-client/io/tui/text_layout.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/plugin/builtin_plugins.h"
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

// 设置与说明类弹窗: SettingsOverlay / LogMenuOverlay / UpdateNoticeOverlay /
// KeybindListOverlay / AboutOverlay / FailedComponentsOverlay

// ---------------------------------------------------------------------------
// SettingsOverlay
// ---------------------------------------------------------------------------

namespace {

/// 设置条目版式常量
/// - 单个条目占 1 行; 条目之间 1 行间距, 分组标题 1 行 (标题前另有一空行)
/// - 外框行数: 上下内边距 2 + 标题栏 1 + 内容与区域之间 2 + 底部提示 1
/// - 内容超出可用高度时不再压缩间距: 内容区限高并可滚动 (选中项自动滚入视口)
constexpr int kSettingsSurfaceRows = 6;

} // namespace

SettingsOverlay::SettingsOverlay(TUICtx& ctx) :
    ctx_(ctx) {
    list_.setRowGap(1);
}

void SettingsOverlay::ensureItems() {
    const auto& settings = TUISettings::instance();
    const std::string signature = fmt::format(
        "{}|{}|{}|{}|{}|{}|{}",
        static_cast<int>(settings.effectiveLanguage()),
        ctx_.theme->name,
        settings.animationLevelName(),
        settings.logLevelName(),
        settings.tailThinkingModeName(),
        settings.checkUpdateOnStartup() ? 1 : 0,
        settings.languageName()
    );
    auto registry = ctx_.pluginManager ? ctx_.pluginManager->uiRegistrySnapshot() : nullptr;
    if (built_ && signature == builtSignature_ && registry == builtRegistry_) {
        return;
    }
    builtSignature_ = signature;
    builtRegistry_  = std::move(registry);
    built_          = true;
    buildItems();
}

void SettingsOverlay::buildItems() {
    // 分组标题 (同一分组的条目填同一个标题; 见 [UiActionItem::group])
    const std::string groupInterface = std::string{tr("settings.groupInterface")};
    const std::string groupDisplay   = std::string{tr("settings.groupDisplay")};
    const std::string groupUpdate    = std::string{tr("settings.groupUpdate")};
    const std::string groupOther     = std::string{tr("settings.groupOther")};

    // 条目文字: 一个条目占一行, 文字取 `settings.*Value` (条目名称 + 当前值 / 动作
    // 文案已含在整句里), 不再另起一行重复显示条目名称
    list_.setItems({
  // ---- 界面: 主题 / 动画 / 语言 ----
  // 主题 (点击/Enter 循环切换 Dark <-> Light)
        {.id    = "theme",
         .label = trf("settings.themeValue", ctx_.theme->name),
         .group = groupInterface,
         .onActivate =
             [this] {
                 cycleTheme();
             }},
 // 动画等级 (点击/Enter 循环切换)
        {.id    = "animation",
         .label = trf("settings.animValue", TUISettings::instance().animationLevelName()),
         .group = groupInterface,
         .onActivate =
             [this] {
                 cycleAnimationLevel();
             }},
 // 界面语言 (点击/Enter 循环切换)
        {.id    = "language",
         .label = trf("settings.langValue", TUISettings::instance().languageName()),
         .group = groupInterface,
         .onActivate =
             [this] {
                 cycleLanguage();
             }},

 // ---- 显示: 日志 / 末尾思考 ----
  // 日志等级 (点击/Enter 循环切换; TUI 日志侧边栏按此过滤)
        {.id    = "log-level",
         .label = trf("settings.logValue", TUISettings::instance().logLevelName()),
         .group = groupDisplay,
         .onActivate =
             [this] {
                 cycleLogLevel();
             }},
 // 末尾思考展示模式 (点击/Enter 循环切换: Auto Expand <-> Single Line)
        {.id    = "tail-thinking",
         .label = trf("settings.thinkValue", TUISettings::instance().tailThinkingModeName()),
         .group = groupDisplay,
         .onActivate =
             [] {
                 cycleTailThinkingMode();
             }},
 // ---- 更新: 启动时检查开关 + 立即检查 ----
  // 启动时检查更新 (点击/Enter 切换 开/关; 仅影响下次启动)
        {.id    = "check-update",
         .label = trf(
             "settings.updateValue", std::string{
                 tr(TUISettings::instance().checkUpdateOnStartup() ? "settings.switchOn"
                                                                   : "settings.switchOff")
             }
         ), .group = groupUpdate,
         .onActivate =
             [] {
                 cycleCheckUpdateOnStartup();
             }},
 // 检查更新 (点击/Enter 立即检查一次; 有新版本时外部打开更新提示弹窗)
        {.id    = "check-update-now",
         .label = std::string{tr("settings.checkUpdateValue")},
         .group = groupUpdate,
         .onActivate =
             [this] {
                 if (onCheckUpdate_) {
                     onCheckUpdate_();
                 }
             }},
 // ---- 其他: 快捷键 / 信息 ----
  // 快捷键 (只读列表: 显示插件已注册的全局快捷键条数; 打开列表弹窗查看详情)
        {.id    = "keybinds",
         .label = trf("settings.keybindValue", keybindCount()),
         .group = groupOther,
         .onActivate =
             [this] {
                 if (onKeybindList_) {
                     onKeybindList_();
                 }
             }},
 // Info (点击/Enter 打开关于弹窗)
        {.id    = "about",
         .label = std::string{tr("settings.aboutValue")},
         .group = groupOther,
         .onActivate =
             [this] {
                 if (onAbout_) {
                     onAbout_();
                 }
             }},
    });
}

Element SettingsOverlay::OnRender() {
    const auto& theme = *ctx_.theme;

    hits_.beginFrame();
    ensureItems();
    // 主题可能被本弹窗切换: 每帧按当前主题刷新配色 (分组标题色也来自这里)
    style_ = UiActionStyle::fromTheme(theme);

    // 内容区限高: 外框固定占 [kSettingsSurfaceRows] 行 (上下内边距/标题栏/间距/底部提示),
    // 内容更高时弹窗不超出终端, 由滚动区显示其余条目 (选中项自动滚入视口)
    const int termH          = std::max(1, ctx_.terminalSize().dimy);
    const int maxContentRows = std::max(1, termH - kSettingsSurfaceRows);

    // 条目版式: 一个条目一行 (整行色带, 即命中区域); 条目之间留一空行
    // - 选中态: 高亮背景覆盖整行 (与模型/会话列表弹窗的整行高亮一致)
    // - 非选中态: 浅色色带同样覆盖整行 (仅配色不同, 行宽与选中态一致)
    // - 面性风格: 不使用边框/下划线; 左右留白由外框统一提供
    auto rowBuilder = [&](const UiActionItem& item, bool selected, size_t) -> Element {
        Element row = hbox({
            text(item.label),
            filler(),
        });
        if (selected) {
            row = row | bgcolor(theme.buttonActiveBgColor) | color(theme.buttonActiveTextColor)
                  | bold;
        } else {
            row = row | bgcolor(theme.buttonBgColor) | color(theme.buttonTextColor);
        }
        // 选中项带 focus: 交给 yframe 把选中项滚入视口 (条目多/终端过矮时)
        return selected ? (std::move(row) | focus) : std::move(row);
    };

    // 内容区: 条目 + 分组标题 + 间距; 超出限高时右侧显示滚动条 (vscroll_indicator 要在
    // yframe 内侧: 它按"内容高度 vs 可见高度"决定是否画滚动条)
    const auto surface = TuiSurfaceStyle::fromTheme(theme);
    return tuiSurfacePopup(
               surface,
               tr("settings.title"),
               list_.render(hits_, style_, rowBuilder) | vscroll_indicator | yframe
                   | size(HEIGHT, LESS_THAN, maxContentRows),
               tr("settings.hint")
           )
           | size(WIDTH, LESS_THAN, 80);
}

bool SettingsOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    if (event.is_mouse()) {
        // 滚轮 = 移动选中项 (与文件选择弹窗一致); 滚动区随选中项自动滚动
        const auto& mouse = event.mouse();
        if (mouse.button == Mouse::WheelUp || mouse.button == Mouse::WheelDown) {
            list_.onKeyEvent(mouse.button == Mouse::WheelUp ? Event::ArrowUp : Event::ArrowDown);
            ctx_.postRedraw();
            return true;
        }
    }
    // 上下键选择条目, Enter/鼠标点击命中激活 (切换设置项; 弹窗保持打开便于连续调整)
    const bool handled
        = event.is_mouse() ? list_.onMouseEvent(event.mouse(), hits_) : list_.onKeyEvent(event);
    if (handled) {
        ctx_.postRedraw();
        return true;
    }
    // 弹窗忽略其余事件 (模态: 不得落到被遮挡的主界面)
    return true;
}

// ---------------------------------------------------------------------------
// LogMenuOverlay
// ---------------------------------------------------------------------------

LogMenuOverlay::LogMenuOverlay(TUICtx& ctx) :
    ctx_(ctx) {}

void LogMenuOverlay::buildItems() {
    list_.setItems({
        {.id    = "llm-context",
         .label = std::string{tr("menu.llmContext")},
         .onActivate =
             [this] {
                 if (onLlmContext_) {
                     onLlmContext_();
                 }
             }},
        {.id    = "summary-context",
         .label = std::string{tr("menu.summaryContext")},
         .onActivate =
             [this] {
                 if (onSummyContext_) {
                     onSummyContext_();
                 }
             }},
        {.id    = "clear-logs",
         .label = std::string{tr("menu.clearLogs")},
         .onActivate =
             [this] {
                 if (onClearLogs_) {
                     onClearLogs_();
                 }
             }},
    });
}

Element LogMenuOverlay::OnRender() {
    const auto& theme = *ctx_.theme;

    style_          = UiActionStyle::fromTheme(theme);
    style_.normalBg = theme.buttonBgColor;
    style_.normalFg = theme.buttonTextColor;
    hits_.beginFrame();
    buildItems();
    // 菜单项: 整行背景色块 (面性风格: 不用 [] 括号描边, 选中态换高亮背景)
    list_.setRowGap(1);

    const auto surface = TuiSurfaceStyle::fromTheme(theme);
    return tuiSurfacePopup(surface, tr("menu.title"), list_.render(hits_, style_), tr("menu.hint"))
           | size(WIDTH, EQUAL, 36);
}

bool LogMenuOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    // 上下键选择, Enter/鼠标点击命中激活 (LLM Context / 压缩上下文 / 清空日志)
    const bool handled
        = event.is_mouse() ? list_.onMouseEvent(event.mouse(), hits_) : list_.onKeyEvent(event);
    if (handled) {
        ctx_.postRedraw();
        return true;
    }
    // 弹窗忽略其余事件
    return true;
}

void SettingsOverlay::cycleTheme() {
    auto&      settings = TUISettings::instance();
    const bool light    = settings.themeKind() == TUISettings::kThemeLight;
    settings.setThemeKind(light ? TUISettings::kThemeDark : TUISettings::kThemeLight);
    *ctx_.theme = light ? TUITheme::darkTheme() : TUITheme::lightTheme();
    if (onThemeChange_) {
        onThemeChange_();
    }
}

void SettingsOverlay::cycleAnimationLevel() {
    auto&     settings = TUISettings::instance();
    const int next     = (static_cast<int>(settings.animationLevel()) + 1)
                     % static_cast<int>(TUISettings::kAnimationLevelNames.size());
    settings.setAnimationLevel(static_cast<AnimationLevel>(next));
    // 通知外部同步动画门控 (插件定时器在 Disabled 等级下不注册)
    if (onAnimationLevelChange_) {
        onAnimationLevelChange_();
    }
}

void SettingsOverlay::cycleLogLevel() {
    auto&     settings = TUISettings::instance();
    const int next     = (static_cast<int>(settings.logLevel()) + 1)
                     % static_cast<int>(TUISettings::kLogLevelNames.size());
    settings.setLogLevel(static_cast<utilxx_base::LogLevel>(next));
    if (onLogLevelChange_) {
        onLogLevelChange_();
    }
}

void SettingsOverlay::cycleTailThinkingMode() {
    auto&     settings = TUISettings::instance();
    const int next     = (static_cast<int>(settings.tailThinkingMode()) + 1)
                     % static_cast<int>(TUISettings::kTailThinkingModeNames.size());
    settings.setTailThinkingMode(static_cast<TailThinkingMode>(next));
}

void SettingsOverlay::cycleLanguage() {
    auto&     settings = TUISettings::instance();
    const int next     = (static_cast<int>(settings.language()) + 1)
                     % static_cast<int>(TUISettings::kLanguageNames.size());
    settings.setLanguage(static_cast<TuiLanguage>(next));
    // 语言变化: 通知外部刷新静态文本 (侧边栏标签/输入框占位符/缓存等),
    // 设置弹窗保持打开, 语言立即生效 (切换后本弹窗自身经 ctx_.postRedraw 重建)
    if (onLanguageChange_) {
        onLanguageChange_();
    }
}

void SettingsOverlay::cycleCheckUpdateOnStartup() {
    auto& settings = TUISettings::instance();
    settings.setCheckUpdateOnStartup(!settings.checkUpdateOnStartup());
}

size_t SettingsOverlay::keybindCount() const {
    if (!ctx_.pluginManager) {
        return 0;
    }
    auto snapshot = ctx_.pluginManager->uiRegistrySnapshot();
    return snapshot ? snapshot->keybinds.size() : 0;
}

// ---------------------------------------------------------------------------
// UpdateNoticeOverlay
// ---------------------------------------------------------------------------

UpdateNoticeOverlay::UpdateNoticeOverlay(
    TUICtx&     ctx,
    std::string currentVersion,
    std::string latestTag,
    std::string url
) :
    ctx_(ctx),
    currentVersion_(std::move(currentVersion)),
    latestTag_(std::move(latestTag)),
    url_(std::move(url)) {}

Element UpdateNoticeOverlay::OnRender() {
    const auto& theme = *ctx_.theme;

    // 帧首清空命中表: 未渲染出来的按钮不参与命中 (见 ui_hit.h)
    hits_.beginFrame();

    const auto surface = TuiSurfaceStyle::fromTheme(theme);

    // 版本行: "新版本 {当前版本} -> {新版本}" (新版本标签用强调色突出)
    Element versionLine = text(trf("update.versionLine", currentVersion_, latestTag_)) | bold
                          | color(theme.accentColor);
    // 链接行: "· {发布页链接}"; 链接可能很长, 用 paragraph 按可用宽度换行 (不截断,
    // 用户可用鼠标拖选复制)
    Element linkLine = paragraph(fmt::format("· {}", url_)) | color(theme.normalColor);
    // 下载按钮 (面性风格色块, 与其它弹窗按钮一致): 点击/Enter 打开浏览器
    Element button = hits_.add(
        text(tr("update.download")) | bgcolor(theme.buttonBgColor) | color(theme.buttonTextColor)
            | bold,
        std::string{kDownloadHitId}
    );

    Element content = vbox({
        std::move(versionLine),
        std::move(linkLine),
        text(""),
        hbox({filler(), std::move(button), filler()}),
    });
    return tuiSurfacePopup(surface, tr("update.title"), std::move(content), tr("update.hint"))
           | size(WIDTH, LESS_THAN, 74);
}

bool UpdateNoticeOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    // Enter 等价点击 [ 前往下载 ]
    if (event == Event::Return) {
        activateDownload();
        return true;
    }
    if (event.is_mouse()) {
        if (hits_.findClick(event.mouse()) != nullptr) {
            activateDownload();
            return true;
        }
        // 模态: 其余鼠标事件被忽略 (不下发给被遮挡的主界面)
        return true;
    }
    return true;
}

void UpdateNoticeOverlay::activateDownload() {
    ctx_.postRedraw();
    if (onDownload_) {
        // 打开浏览器与"是否关闭弹窗"由外部决定: 关闭动作在外部延后到本次事件
        // 处理返回后执行 (在自身事件处理里关闭弹窗会析构正在执行的弹窗对象)
        onDownload_();
    }
}

ftxui::Box UpdateNoticeOverlay::downloadButtonBox() const {
    for (const auto& entry : hits_.entries()) {
        if (std::string_view{entry.payload.id} == kDownloadHitId) {
            return *entry.box;
        }
    }
    return agentxx::client::kNoBox;
}

// ---------------------------------------------------------------------------
// KeybindListOverlay
// ---------------------------------------------------------------------------

namespace {

/// 键位列宽度上限 (键位描述通常很短; 超长时按显示列宽截断, 避免挤掉说明)
constexpr int kKeybindKeyColumnMax = 18;

/// 键位列宽度 (取最长键位, 受上限约束)
int keybindKeyColumnWidth(const std::vector<agentxx::plugin::ClientKeybind>& binds) {
    int width = 0;
    for (const auto& b : binds) {
        width = std::max(width, pluginxx::ui::displayWidth(b.keys));
    }
    return std::min(width, kKeybindKeyColumnMax);
}

} // namespace

KeybindListOverlay::KeybindListOverlay(TUICtx& ctx) :
    ctx_(ctx) {
    scrollable_ = std::make_shared<Scrollable>([this]() -> std::vector<ScrollItem> {
        ensureItems();
        return builtItems_;
    });
    scrollable_->setStickToBottom(false);
    Add(scrollable_);
}

size_t KeybindListOverlay::keybindCount() const {
    if (!ctx_.pluginManager) {
        return 0;
    }
    auto snapshot = ctx_.pluginManager->uiRegistrySnapshot();
    return snapshot ? snapshot->keybinds.size() : 0;
}

void KeybindListOverlay::ensureItems() {
    const auto& theme = *ctx_.theme;
    auto        snapshot = ctx_.pluginManager ? ctx_.pluginManager->uiRegistrySnapshot() : nullptr;
    const int   lang     = static_cast<int>(TUISettings::instance().effectiveLanguage());
    if (built_ && lang == builtLanguage_ && theme.name == builtThemeName_
        && snapshot == builtRegistry_) {
        return;
    }
    builtLanguage_  = lang;
    builtThemeName_ = theme.name;
    builtRegistry_  = std::move(snapshot);
    built_          = true;
    builtItems_     = buildItems();
}

std::vector<ScrollItem> KeybindListOverlay::buildItems() {
    const auto& theme = *ctx_.theme;

    // 快照读取 (UI 线程短锁; 未加载插件管理器时按"无注册"处理)
    std::vector<agentxx::plugin::ClientKeybind>         binds;
    std::vector<agentxx::plugin::ClientKeybindConflict> conflicts;
    if (ctx_.pluginManager) {
        auto snapshot = ctx_.pluginManager->uiRegistrySnapshot();
        if (snapshot) {
            binds     = snapshot->keybinds;
            conflicts = snapshot->keybindConflicts;
        }
    }
    // 按键位排序展示 (注册顺序随插件加载顺序变化, 排序后更稳定)
    std::sort(binds.begin(), binds.end(), [](const auto& a, const auto& b) {
        return a.keys < b.keys;
    });
    std::sort(conflicts.begin(), conflicts.end(), [](const auto& a, const auto& b) {
        if (a.keys != b.keys) {
            return a.keys < b.keys;
        }
        return a.plugin < b.plugin;
    });

    std::vector<ScrollItem> items;
    if (binds.empty()) {
        items.push_back(ScrollItem{text(std::string{tr("keybind.empty")}) | theme.dim(), false});
        items.push_back(ScrollItem{text(""), false});
    }

    const int keyWidth = keybindKeyColumnWidth(binds);
    for (const auto& bind : binds) {
        // 键位列: 按显示列宽截断后补齐, 让后续列对齐 (宽字符安全)
        const std::string keyText = pluginxx::ui::padRightToWidth(
            pluginxx::ui::truncateToWidth(bind.keys, keyWidth),
            keyWidth
        );
        const std::string desc
            = bind.description.empty() ? std::string{tr("keybind.noDesc")} : bind.description;
        items.push_back(ScrollItem{
            hbox({
                text(keyText) | bold | color(theme.accentColor),
                text("  "),
                text(desc) | color(theme.normalColor),
                filler(),
                text(bind.plugin) | color(theme.hintColor),
            }),
            false,
        });
    }

    // 冲突段: 键位被占用导致注册失败 (跨插件); 帮用户解释"快捷键没生效"
    if (!conflicts.empty()) {
        items.push_back(ScrollItem{text(""), false});
        items.push_back(ScrollItem{
            text(trf("keybind.conflictTitle", conflicts.size())) | bold | color(theme.errorColor),
            false,
        });
        for (const auto& conflict : conflicts) {
            const std::string keyText = pluginxx::ui::padRightToWidth(
                pluginxx::ui::truncateToWidth(conflict.keys, keyWidth),
                keyWidth
            );
            items.push_back(ScrollItem{
                hbox({
                    text(keyText) | bold | color(theme.errorColor),
                    text("  "),
                    text(trf("keybind.conflictLine", conflict.plugin, conflict.owner))
                        | color(theme.hintColor),
                    filler(),
                }),
                false,
            });
        }
    }

    return items;
}

Element KeybindListOverlay::OnRender() {
    const auto& theme    = *ctx_.theme;
    const auto  termSize = ctx_.terminalSize();
    const int   margin   = 2;
    const int   termW    = std::max(1, termSize.dimx);
    const int   termH    = std::max(1, termSize.dimy);
    const int   wantW    = std::max(44, std::min(78, termW * 4 / 5));
    const int   wantH    = std::max(10, std::min(24, termH * 4 / 5));
    const int   popupW   = std::min(wantW, std::max(1, termW - margin * 2));
    const int   popupH   = std::min(wantH, std::max(1, termH - margin * 2));
    const auto  style    = TuiSurfaceStyle::fromTheme(theme);
    return tuiSurfacePopup(
               style,
               tr("keybind.title"),
               scrollable_->Render() | flex,
               tr("keybind.hint")
           )
           | size(WIDTH, GREATER_THAN, popupW) | size(WIDTH, LESS_THAN, popupW)
           | size(HEIGHT, GREATER_THAN, popupH) | size(HEIGHT, LESS_THAN, popupH);
}

bool KeybindListOverlay::OnEvent(Event event) {
    if (event == Event::Escape || event == Event::Return) {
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
    if (event == Event::Home) {
        scrollable_->setScrollOffset(0);
        scrollable_->setStickToBottom(false);
        ctx_.postRedraw();
        return true;
    }
    if (event == Event::End) {
        // 偏移越界由滚动容器在下次布局时校正到"内容底部"
        scrollable_->setScrollOffset(scrollable_->totalHeight());
        scrollable_->setStickToBottom(true);
        ctx_.postRedraw();
        return true;
    }
    // 只读弹窗: 其余按键忽略 (模态, 不得落到被遮挡的主界面)
    return true;
}

// ---------------------------------------------------------------------------
// AboutOverlay
// ---------------------------------------------------------------------------

namespace {

std::string getExecutablePath() noexcept {
#if XX_IS_WIN_D
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return "( Unknown )";
        }
        if (len < buf.size()) {
            buf.resize(len);
            break;
        }
        buf.resize(buf.size() * 2);
    }
    return std::filesystem::path(buf).generic_string();
#elif XX_IS_MACOS_D || XX_IS_IOS_D
    uint32_t size = 0;
    (void)::_NSGetExecutablePath(nullptr, &size);
    std::vector<char> buf(size + 1, '\0');
    if (::_NSGetExecutablePath(buf.data(), &size) != 0) {
        return "( Unknown )";
    }
    std::error_code ec;
    auto            exe = std::filesystem::weakly_canonical(std::filesystem::path(buf.data()), ec);
    if (ec) {
        return std::filesystem::path(buf.data()).generic_string();
    }
    return exe.generic_string();
#else
    std::error_code ec;
    auto            exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) {
        return "( Unknown )";
    }
    return exe.generic_string();
#endif
}

} // namespace

AboutOverlay::AboutOverlay(TUICtx& ctx) :
    ctx_(ctx) {
    scrollable_ = std::make_shared<Scrollable>([this]() -> std::vector<ScrollItem> {
        ensureItems();
        return builtItems_;
    });
    scrollable_->setStickToBottom(false);
    Add(scrollable_);
}

void AboutOverlay::ensureItems() {
    const auto& settings = TUISettings::instance();
    std::string sign     = fmt::format(
        "{}|{}|{}|{}|{}",
        static_cast<int>(settings.effectiveLanguage()),
        ctx_.theme->name,
        ctx_.remoteUrl,
        ctx_.dataDir,
        ctx_.workDir
    );
    const auto& st = *ctx_.frameState;
    for (const auto& notif : st.appendComponents) {
        if (notif.type == agentxx::agent::AppendComponentNotification::Type::Plugin) {
            sign += notif.success ? "|p+" : "|p-";
            sign += notif.name;
        }
    }
    // 客户端插件清单只取名字 (不复制整份插件详情)
    if (ctx_.pluginManager) {
        for (const auto& name : ctx_.pluginManager->enabledPluginNames()) {
            sign += "|c";
            sign += name;
        }
    }
    if (built_ && sign == builtSignature_) {
        return;
    }
    builtSignature_ = std::move(sign);
    built_          = true;
    builtItems_     = buildItems();
}

std::vector<ScrollItem> AboutOverlay::buildItems() {
    const auto& st    = *ctx_.frameState;
    const auto& theme = *ctx_.theme;

    // 1. 内嵌编译的插件列表
    std::vector<std::string> builtinPlugins;
    // get_builtin_plugins 以 uint64_t 计数 (纯 C ABI 定长类型); 此处不可用 size_t:
    // Linux x86_64 上二者同为 unsigned long, 但 macOS/Windows 上 uint64_t 为
    // unsigned long long, 与 size_t (unsigned long) 不同, 传 &size_t 会编译失败
    uint64_t    builtinCount = 0;
    const auto* builtinList  = agentxx::plugin::get_builtin_plugins(&builtinCount);
    if (builtinList && builtinCount > 0) {
        for (size_t i = 0; i < builtinCount; ++i) {
            if (builtinList[i].name.data != nullptr && builtinList[i].name.size > 0) {
                builtinPlugins.emplace_back(builtinList[i].name.data, builtinList[i].name.size);
            }
        }
    }
    std::sort(builtinPlugins.begin(), builtinPlugins.end());
    builtinPlugins.erase(
        std::unique(builtinPlugins.begin(), builtinPlugins.end()),
        builtinPlugins.end()
    );

    // 2. 当前加载的插件列表 (Agent 侧已加载 + Client 侧已加载)
    std::vector<std::string> loadedPlugins;
    for (const auto& notif : st.appendComponents) {
        if (notif.type == agentxx::agent::AppendComponentNotification::Type::Plugin
            && notif.success) {
            loadedPlugins.push_back(notif.name);
        }
    }
    if (auto mgr = ctx_.pluginManager) {
        for (const auto& name : mgr->enabledPluginNames()) {
            loadedPlugins.push_back(name);
        }
    }
    std::sort(loadedPlugins.begin(), loadedPlugins.end());
    loadedPlugins.erase(
        std::unique(loadedPlugins.begin(), loadedPlugins.end()),
        loadedPlugins.end()
    );

    // 3. 各字段信息
    static const std::string kExePath = getExecutablePath();

    std::string serverIoStr = ctx_.remoteUrl.empty() ? std::string(tr("about.innerServer"))
                                                     : trf("about.remote", ctx_.remoteUrl);

    std::string dataDirStr = ctx_.dataDir;
    if (dataDirStr.empty()) {
        dataDirStr = ctx_.remoteUrl.empty() ? agentxx::agent::AgentConfigStatic::getDataDir("")
                                            : std::string(tr("about.remoteNoCfg"));
    }

    std::string workDirStr = ctx_.workDir;
    if (workDirStr.empty()) {
        workDirStr = agentxx::agent::AgentConfigStatic::getCurrentWorkPath();
    }
    if (workDirStr.empty()) {
        workDirStr = "( Unknown )";
    }

    auto formatList = [](const std::vector<std::string>& list) -> std::string {
        if (list.empty()) {
            return std::string(tr("about.none"));
        }
        std::string res;
        for (size_t i = 0; i < list.size(); ++i) {
            if (i > 0) {
                res += ", ";
            }
            res += list[i];
        }
        return res;
    };

    std::string builtinStr = formatList(builtinPlugins);
    std::string loadedStr  = formatList(loadedPlugins);

    std::vector<ScrollItem> items;

    auto addSection = [&](std::string_view title, const std::string& content) {
        items.push_back(
            ScrollItem{text(fmt::format("• {}", title)) | color(theme.hintColor) | bold, false}
        );
        items.push_back(
            ScrollItem{paragraph(fmt::format("  {}", content)) | color(theme.normalColor), false}
        );
        items.push_back(ScrollItem{text(""), false});
    };

    // Header: Agentxx
    items.push_back(ScrollItem{text("Agentxx") | bold | color(theme.accentColor), false});
    items.push_back(ScrollItem{text(""), false});

    addSection(
        tr("about.version"),
        fmt::format(
            "v{} · {}",
            TUIClientAgentIO::kAgentxxVersion,
            TUIClientAgentIO::kAgentxxBuildDate
        )
    );
    addSection("GitHub · MIT", "https://github.com/coolight7/agentxx");
    addSection(tr("about.develop"), "coolight · 2465045051@qq.com");
    addSection(tr("about.execPath"), kExePath);
    addSection(tr("about.serverIoType"), serverIoStr);
    addSection(tr("about.dataDir"), dataDirStr);
    addSection(tr("about.workDir"), workDirStr);
    addSection(trf("about.builtinPlugins", builtinPlugins.size()), builtinStr);
    addSection(trf("about.loadedPlugins", loadedPlugins.size()), loadedStr);

    return items;
}

Element AboutOverlay::OnRender() {
    const auto& theme    = *ctx_.theme;
    const auto  termSize = ctx_.terminalSize();
    const int   margin   = 2;
    const int   termW    = termSize.dimx;
    const int   termH    = termSize.dimy;
    const int   wantW    = std::max(50, std::min(76, termW * 4 / 5));
    const int   wantH    = std::max(12, std::min(24, termH * 4 / 5));
    const int   availW   = std::max(1, termW - margin * 2);
    const int   availH   = std::max(1, termH - margin * 2);
    const int   popupW   = std::min(wantW, availW);
    const int   popupH   = std::min(wantH, availH);
    const auto  style    = TuiSurfaceStyle::fromTheme(theme);
    return tuiSurfacePopup(style, tr("about.title"), scrollable_->Render() | flex, tr("about.hint"))
           | size(WIDTH, GREATER_THAN, popupW) | size(WIDTH, LESS_THAN, popupW)
           | size(HEIGHT, GREATER_THAN, popupH) | size(HEIGHT, LESS_THAN, popupH);
}

bool AboutOverlay::OnEvent(Event event) {
    if (event == Event::Escape || event == Event::Return) {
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
    return true;
}


// ---------------------------------------------------------------------------
// FailedComponentsOverlay
// ---------------------------------------------------------------------------

namespace {

/// AppendComponentNotification 类型 → 展示标签
/// MCP/Skill/Memory/Plugin 属技术名词, 不翻译; 未知类型回退翻译文本
std::string appendTypeLabel(agentxx::agent::AppendComponentNotification::Type type) {
    using T = agentxx::agent::AppendComponentNotification;
    switch (type) {
        case T::Type::Mcp:
            return "MCP";
        case T::Type::Skill:
            return "Skill";
        case T::Type::Memory:
            return "Memory";
        case T::Type::Plugin:
            return "Plugin";
    }
    return std::string(tr("failed.unknownType"));
}

} // namespace

FailedComponentsOverlay::FailedComponentsOverlay(TUICtx& ctx) :
    ctx_(ctx) {
    scrollable_ = std::make_shared<Scrollable>([this]() -> std::vector<ScrollItem> {
        return buildItems();
    });
    // 失败列表为静态内容: 打开时从顶部开始显示, 而非吸附到底部
    scrollable_->setStickToBottom(false);
    Add(scrollable_);
}

std::vector<ScrollItem> FailedComponentsOverlay::buildItems() {
    const auto& st    = *ctx_.frameState;
    const auto& theme = *ctx_.theme;

    // 每帧从本帧状态快照过滤 success=false 项 (数量小, 无需缓存)
    std::vector<ScrollItem> items;
    bool                    first = true;
    for (const auto& notif : st.appendComponents) {
        if (notif.success) {
            continue;
        }
        if (!first) {
            items.push_back(ScrollItem{text(""), false});
        }
        first = false;
        // 标题行: "[类型] 名称" (错误色类型标签)
        items.push_back(ScrollItem{
            hbox({
                text(fmt::format("[{}] ", appendTypeLabel(notif.type))) | color(theme.errorColor),
                text(notif.name) | color(theme.normalColor) | xflex_shrink,
            }),
            false
        });
        // 错误信息行 (自动换行; 空消息跳过)
        if (!notif.errorMessage.empty()) {
            items.push_back(
                ScrollItem{paragraph(notif.errorMessage) | color(theme.hintColor), false}
            );
        }
    }
    if (items.empty()) {
        items.push_back(ScrollItem{text(tr("failed.empty")) | theme.dim(), false});
    }
    return items;
}

Element FailedComponentsOverlay::OnRender() {
    const auto& theme = *ctx_.theme;

    // 弹窗大小: 宽 3/5 屏、高 2/5 屏, 不超过窗口可用空间 (减去边距);
    // 高度同时给 GREATER_THAN 下限, 避免惰性 viewport 自然高度塌缩成单行
    // (原因详见下方弹窗 OnRender 注释)
    const auto termSize = ctx_.terminalSize();
    const int  margin   = 2;
    const int  termW    = termSize.dimx;
    const int  termH    = termSize.dimy;
    const int  wantW    = std::max(40, termW * 3 / 5);
    const int  wantH    = std::max(10, termH * 2 / 5);
    const int  availW   = std::max(1, termW - margin * 2);
    const int  availH   = std::max(1, termH - margin * 2);
    const int  popupW   = std::min(wantW, availW);
    const int  popupH   = std::min(wantH, availH);
    // 错误类弹窗: 标题栏用偏红背景 + 错误色标题文字 (替代原错误色边框)
    auto style   = TuiSurfaceStyle::fromTheme(theme);
    style.header = theme.surfaceErrorHeaderColor;
    style.title  = theme.errorColor;
    return tuiSurfacePopup(
               style,
               tr("failed.title"),
               scrollable_->Render() | flex,
               tr("overlay.scrollHint")
           )
           | size(WIDTH, GREATER_THAN, popupW) | size(WIDTH, LESS_THAN, popupW)
           | size(HEIGHT, GREATER_THAN, popupH) | size(HEIGHT, LESS_THAN, popupH);
}

bool FailedComponentsOverlay::OnEvent(Event event) {
    if (event == Event::Escape) {
        ctx_.postRedraw();
        requestClose();
        return true;
    }
    if (event.is_mouse()) {
        // 滚轮滚动 (Scrollable 内部处理)
        if (scrollable_->OnEvent(event)) {
            ctx_.postRedraw();
            return true;
        }
        return true;
    }
    // 键盘滚动 (与 ContextOverlay 等弹窗交互一致)
    if (event == Event::ArrowUp) {
        scrollable_->setScrollOffset(scrollable_->scrollOffset() - 1);
        scrollable_->setStickToBottom(false);
        ctx_.postRedraw();
        return true;
    }
    if (event == Event::ArrowDown) {
        scrollable_->setScrollOffset(scrollable_->scrollOffset() + 1);
        // 滚到底部恢复吸附
        if (scrollable_->totalHeight() - scrollable_->viewportHeight()
            <= scrollable_->scrollOffset()) {
            scrollable_->setStickToBottom(true);
        }
        ctx_.postRedraw();
        return true;
    }
    return true;
}


} // namespace agentxx::client
