#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// Logs 侧边栏 Menu 菜单弹窗组件
/// - 提供 LLM Context, Summy Context, Clear Logs 三个操作按钮
/// - 支持键盘 Up/Down 选择, Enter 确认, Esc 关闭, 以及鼠标点击
/// - 条目表与交互由 [UiActionList] 统一实现
class LogMenuOverlay : public OverlayComponent {
public:

    explicit LogMenuOverlay(TUICtx& ctx);

    void onLlmContext(std::function<void()> fn) {
        onLlmContext_ = std::move(fn);
    }

    void onSummyContext(std::function<void()> fn) {
        onSummyContext_ = std::move(fn);
    }

    void onClearLogs(std::function<void()> fn) {
        onClearLogs_ = std::move(fn);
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

    /// 重建条目表 (三项操作; 文案按当前界面语言)
    void buildItems();

    TUICtx&       ctx_;
    UiActionList  list_;
    UiHitMap      hits_;
    UiActionStyle style_;

    std::function<void()> onLlmContext_;
    std::function<void()> onSummyContext_;
    std::function<void()> onClearLogs_;
};

} // namespace agentxx::client
