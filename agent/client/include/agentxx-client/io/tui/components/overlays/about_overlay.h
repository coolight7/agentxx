#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 关于弹窗组件 (About)
///
/// 显示程序基本信息 (Scrollable 内容, Esc 关闭):
/// - 程序名称 + 版本号
/// - 当前可执行程序文件路径
/// - Server-IO 类型 (Inner Server / 远程 URL)
/// - 内嵌编译的插件列表 (builtin plugins)
/// - 当前加载的插件列表 (agent 侧 + client 侧)
/// - 数据文件夹绝对路径 (yaml data_dir)
/// - 当前会话工作目录绝对路径
class AboutOverlay : public OverlayComponent {
public:

    explicit AboutOverlay(TUICtx& ctx);

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

private:

    /// 构建条目 (输入特征变化时才真正重建; 见 ensureItems)
    std::vector<ScrollItem> buildItems();
    /// 界面语言 / 主题 / 路径 / 插件清单变化时才重建条目
    void ensureItems();

    TUICtx&                     ctx_;
    std::shared_ptr<Scrollable> scrollable_;

    /// 上次构建条目时的输入特征与已构建的条目 (输入不变时直接复用)
    std::string             builtSignature_;
    std::vector<ScrollItem> builtItems_;
    bool                    built_ = false;
};

} // namespace agentxx::client
