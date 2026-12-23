#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// Mermaid 状态图弹窗 (通用 open_overlay MERMAID 驱动; 标题可自定义)
///
/// 显示单条 mermaid (stateDiagram-v2) 的 ASCII 状态图:
/// - 全宽渲染, 内部 Scrollable 滚动 (滚轮 / Up/Down)
/// - 节点按 id 状态后缀着色 (_in_progress/_completed/_failed/_pending)
/// - 支持动态 mermaid 字符串 (构造时传入), 弹窗打开期间不变
/// 交互: 滚轮 / Up/Down 滚动, Esc 关闭
class MermaidDiagramOverlay : public OverlayComponent {
public:

    explicit MermaidDiagramOverlay(TUICtx& ctx, std::string mermaid, std::string title = {});

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

private:

    std::vector<ScrollItem> buildItems();

    TUICtx&                     ctx_;
    std::string                 mermaid_;
    std::string                 title_;
    std::shared_ptr<Scrollable> scrollable_;

    /// 状态图渲染缓存: 仅当 mermaid/终端宽度/主题任一变化时重新解析重建 Element
    std::string                   cachedMermaid_;
    int                           cachedMaxW_ = 0;
    std::string                   cachedThemeName_;
    markdown::MermaidStateDiagram cachedDiagram_;
    ftxui::Element                cachedElement_;
};

} // namespace agentxx::client
