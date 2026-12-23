#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 设置弹窗组件
///
/// 条目按分组显示 (分组标题行不可选中/点击, 见 [UiActionItem::group]):
/// - 界面: 主题切换 (Dark/Light) / 动画等级 (Disabled/Low/Medium/High/Ultra) /
///   界面语言 (简体中文 zh-cn / English en-us; 见 tui_i18n.h 翻译表)
/// - 显示: 日志等级 (Trace/Debug/Info/Warn/Error/Out) / 末尾思考展示模式
///   (Auto Expand / Single Line); 均见 TUISettings
/// - 更新: 启动时检查更新开关 + "检查更新"条目 (发起一次即时检查, 有新版本时
///   由外部打开 [UpdateNoticeOverlay])
/// - 其他: 快捷键 (显示插件已注册的全局快捷键条数; 打开 [KeybindListOverlay]
///   查看完整列表) / 信息 (打开关于弹窗; 显示版本/路径/插件等信息)
///
/// 交互: Up/Down 选择条目, Enter 应用/切换 (循环切换); 也支持鼠标点击;
/// 内容超出终端可用高度时内容区可滚动 (选中项自动滚入视口, 滚轮 = 上/下移动选中项)。
/// 所有条目切换后均保持弹窗打开, 便于连续调整; 由 [Esc] 关闭。
/// 条目 (分组/标签/当前值/切换动作) 由 [buildItems] 一处声明, 交互与高亮由
/// [UiActionList] 统一实现 (新增设置项只需往条目表加一行)。
class SettingsOverlay : public OverlayComponent {
public:

    explicit SettingsOverlay(TUICtx& ctx);

    /// 主题变化回调 (供外部清理渲染缓存; 弹窗保持打开, 主题立即生效)
    void onThemeChange(std::function<void()> fn) {
        onThemeChange_ = std::move(fn);
    }

    /// 日志等级变化回调 (供外部清空已收集日志行, 重新按新等级收集)
    void onLogLevelChange(std::function<void()> fn) {
        onLogLevelChange_ = std::move(fn);
    }

    /// 动画等级变化回调 (供外部同步"是否允许动态效果"的门控: 插件定时器在
    /// Disabled 等级下不注册; 插件据此降级为静态展示)
    void onAnimationLevelChange(std::function<void()> fn) {
        onAnimationLevelChange_ = std::move(fn);
    }

    /// 界面语言变化回调 (供外部刷新静态文本/缓存: 侧边栏标签、输入框
    /// 占位符、消息列表缓存等; 语言立即生效并持久化)
    void onLanguageChange(std::function<void()> fn) {
        onLanguageChange_ = std::move(fn);
    }

    /// 关于弹窗回调 (供外部打开 AboutOverlay)
    void onAbout(std::function<void()> fn) {
        onAbout_ = std::move(fn);
    }

    /// 快捷键列表弹窗回调 (供外部打开 [KeybindListOverlay])
    void onKeybindList(std::function<void()> fn) {
        onKeybindList_ = std::move(fn);
    }

    /// "检查更新"回调 (供外部发起一次更新检查)
    void onCheckUpdate(std::function<void()> fn) {
        onCheckUpdate_ = std::move(fn);
    }

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 选中项下标 (-1 = 无)
    int selectedIndex() const {
        return list_.selectedIndex();
    }
#endif

private:

    /// 设置值 / 语言 / 主题或插件注册表变化时才重建条目表
    void ensureItems();
    /// 重建条目表 (每帧刷新各设置项的当前值文本)
    ///
    /// 条目顺序即弹窗显示顺序; `group` 字段相同的连续条目属同一分组,
    /// 分组标题变化处自动插一行标题 (见 [UiActionList::render])。
    void buildItems();

    /// 已注册的插件全局快捷键条数 (读 UI 注册表快照; 未加载插件管理器时为 0)
    size_t keybindCount() const;

    /// 循环切换主题: Dark -> Light -> Dark (需要访问 ctx_.theme, 非静态)
    void cycleTheme();
    /// 循环切换动画等级: Disabled -> Low -> Medium -> High -> Ultra -> Disabled
    /// (需要触发 onAnimationLevelChange_, 非静态)
    void cycleAnimationLevel();
    /// 循环切换日志等级: Trace -> Debug -> Info -> Warn -> Error -> Out -> Trace
    /// (需要访问 onLogLevelChange_, 非静态)
    void cycleLogLevel();
    /// 循环切换末尾思考展示模式: Auto Expand -> Single Line -> Auto Expand
    static void cycleTailThinkingMode();
    /// 循环切换界面语言: 简体中文 <-> English (需要访问 onLanguageChange_, 非静态)
    void cycleLanguage();
    /// 切换"启动时检查更新"开关: 开 <-> 关 (持久化; 仅影响下次启动)
    static void cycleCheckUpdateOnStartup();

    TUICtx&      ctx_;
    UiActionList list_;
    /// 条目命中表 (每帧重登记; 只有本帧渲染出来的条目可点击)
    UiHitMap hits_;
    /// 条目配色 (每帧按当前主题刷新: 分组标题色与切换主题都取自这里)
    UiActionStyle style_;

    /// 上次构建条目时的输入特征 (语言 / 主题名 / 各设置值; 见 ensureItems)
    std::string builtSignature_;
    bool        built_ = false;
    /// 上次构建条目时读到的插件注册表快照 (指针不同 = 注册表变了)
    std::shared_ptr<const agentxx::plugin::ClientUiRegistry> builtRegistry_;

    std::function<void()> onThemeChange_;
    std::function<void()> onLogLevelChange_;
    std::function<void()> onAnimationLevelChange_;
    std::function<void()> onLanguageChange_;
    std::function<void()> onAbout_;
    std::function<void()> onKeybindList_;
    std::function<void()> onCheckUpdate_;
};

} // namespace agentxx::client
