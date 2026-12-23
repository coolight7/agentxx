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

// ---------------------------------------------------------------------------
// 弹窗  面性风格外框见 [surface.h](/agent/client/include/agentxx-client/io/tui/surface.h):
// 标题栏/内容区/底部提示栏以不同背景色区分, 不使用边框与分割线。
// ---------------------------------------------------------------------------

using namespace agentxx::client::overlay_detail;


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

} // namespace agentxx::client
