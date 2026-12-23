#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 更新提示弹窗 (设置弹窗"检查更新"条目发现新版本时打开)
///
/// 内容为一小段固定版式 (内容短, 不需要滚动容器):
/// ```text
/// 新版本 {当前版本} -> {新版本}
/// · {发布页链接}
/// [ 前往下载 ]
/// ```
/// 版本行取编译期版本 `agentxx::kVersion` 与检查到的最新发布标签;
/// 链接行是 GitHub Release 发布页 (可直接拖选复制)。
///
/// 交互: 点击 [ 前往下载 ] / Enter 触发 [onDownload] (由外部用系统默认程序
/// 打开浏览器, 并决定是否关闭弹窗); Esc 关闭; 其余鼠标事件被忽略 (模态)。
class UpdateNoticeOverlay : public OverlayComponent {
public:

    UpdateNoticeOverlay(
        TUICtx&     ctx,
        std::string currentVersion,
        std::string latestTag,
        std::string url
    );

    /// [ 前往下载 ] 触发回调 (打开浏览器由外部实现, 便于测试替换)
    void onDownload(std::function<void()> fn) {
        onDownload_ = std::move(fn);
    }

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 上一帧 [ 前往下载 ] 按钮的屏幕区域 (未渲染时为空区域)
    ftxui::Box downloadButtonBox() const;
#endif

private:

    /// 触发"前往下载" (记下事件已处理; 打开动作由外部回调执行)
    void activateDownload();

    TUICtx&               ctx_;
    std::string           currentVersion_;
    std::string           latestTag_;
    std::string           url_;
    UiHitMap              hits_;
    std::function<void()> onDownload_;
    /// 按钮命中 id (单按钮弹窗; 命中后统一走 [activateDownload])
    static constexpr std::string_view kDownloadHitId = "download";
};

} // namespace agentxx::client
