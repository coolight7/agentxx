#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 插件全局快捷键列表弹窗 (只读; 由设置弹窗的"快捷键"条目打开)
///
/// 数据来源: [TUICtx::pluginManager] 的 UI 注册表快照 (UI 线程短锁读, 渲染期间
/// 不进入插件代码, 与其它接入点同一模型):
/// - 已注册快捷键 (`agentxx.client.keybind` 表): 键位 + 说明 + 归属插件
/// - 被占用键位的注册失败记录: 请求方 + 占用方 (见 `ClientKeybindConflict`)
///
/// 让用户在界面上确认"哪个插件占了哪个键位、哪个插件的快捷键没抢到",
/// 插件禁用/卸载时注册与记录一并从快照消失, 列表随之刷新。
///
/// 内容区可滚动 (条目数不受弹窗高度限制);
/// 交互: Up/Down/PageUp/PageDown/Home/End/滚轮 滚动, Esc 关闭 (只读, 没有编辑操作)。
class KeybindListOverlay : public OverlayComponent {
public:

    explicit KeybindListOverlay(TUICtx& ctx);

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 当前已注册的键位条目数 (不含冲突段; 0 表示无注册)
    size_t keybindCount() const;
#endif

private:

    /// 构建条目 (注册表快照 / 主题 / 语言)
    std::vector<ScrollItem> buildItems();
    /// 注册表快照 / 主题 / 语言变化时才重建条目 (见 builtRegistry_ 等)
    void ensureItems();

    TUICtx&                     ctx_;
    std::shared_ptr<Scrollable> scrollable_;

    /// 上次构建条目时的输入 (注册表快照指针 / 主题名 / 界面语言)
    std::shared_ptr<const agentxx::plugin::ClientUiRegistry> builtRegistry_;
    std::string                                              builtThemeName_;
    int                                                      builtLanguage_ = -1;
    /// 已构建的条目 (输入不变时直接复用; 元素与命中信息都是共享指针)
    std::vector<ScrollItem> builtItems_;
    bool                    built_ = false;
};

} // namespace agentxx::client
