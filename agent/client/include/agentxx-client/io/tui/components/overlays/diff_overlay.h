#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 通用 diff overlay (open_overlay DIFF 驱动; payload 解析见 [parsePluginDiffPayload])
///
/// - 支持单段与多段: `{path,edits:[{old_str,new_str},...]}`
///   (`edits` 也接受单个对象); 多段时每段各渲染一份逐行差异, 段间一条分隔,
///   文件路径只在首段展示
/// - 渲染走共享组件层 (Diff 项 + Divider 项, 与工具展开体同一套实现;
///   逐行 diff 见 plugin_ui_items renderPluginDiff)
/// - Scrollable + Esc 关 + overlay.scrollHint 底栏; 宽 4/5、高 4/5 双约束
class DiffOverlay : public OverlayComponent {
public:

    explicit DiffOverlay(
        TUICtx&                        ctx,
        std::string                    title,
        std::string                    path,
        std::vector<PluginDiffSegment> segments
    );

    /// 设置尺寸与外观选项 (open_overlay 的 options_json; 见 [OverlayOptions])
    void setOptions(const OverlayOptions& options) {
        options_ = options;
    }

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

private:

    std::vector<ScrollItem> buildItems();

    /// 内容项 (每段一个 Diff 项, 段间插一个 Divider 项), 构造时按段落生成一次
    /// (段落文本可能很大, 不逐帧复制); 段落为空时给一个空 diff, 渲染为 "(no changes)"
    static std::vector<pluginxx::ui::ItemPtr>
        buildContentItems(const std::string& path, const std::vector<PluginDiffSegment>& segments);

    TUICtx&                            ctx_;
    std::string                        title_;
    std::vector<pluginxx::ui::ItemPtr> items_;
    std::shared_ptr<Scrollable>     scrollable_;

    /// 尺寸与外观选项 (open_overlay 的 options_json; 见 [OverlayOptions])
    OverlayOptions options_;
};

} // namespace agentxx::client
