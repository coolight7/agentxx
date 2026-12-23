#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 通用文本 overlay (open_overlay TEXT 驱动; payload=原文, extra={"markdown":bool})
///
/// - markdown=true (缺省): 按 markdown 主题渲染 (mermaid 围栏渲染为状态图)
/// - markdown=false: 纯段落渲染
/// - Scrollable + Esc 关 + overlay.scrollHint 底栏; 宽 3/5、高 4/5 双约束防塌缩
class TextOverlay : public OverlayComponent {
public:

    explicit TextOverlay(TUICtx& ctx, std::string title, std::string content, bool markdown = true);

    /// 设置尺寸与外观选项 (open_overlay 的 options_json; 见 [OverlayOptions])
    void setOptions(const OverlayOptions& options) {
        options_ = options;
    }

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

private:

    std::vector<ScrollItem> buildItems();
    /// 尺寸与外观选项 (open_overlay 的 options_json; 见 [OverlayOptions])
    OverlayOptions options_;
    std::string    title_;
    std::string    content_;
    std::string    cachedContent_;
    std::string    cachedThemeName_;

    /// markdown 渲染缓存 (DomBuilder 生命周期与 Element 绑定, 见 attachments)
    std::vector<std::shared_ptr<void>> cachedAttachments_;
    std::shared_ptr<Scrollable>        scrollable_;
    ftxui::Element                     cachedElement_;

    TUICtx& ctx_;
    int     cachedMaxW_ = 0;
    bool    markdown_;
    bool    cachedMarkdown_ = true;
};

} // namespace agentxx::client
