#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 模型选择器弹窗组件 (条目表在模型名列表或界面语言变化时重建)
///
/// 交互 (上下键移动/Enter 确认/鼠标点击命中/Esc 关闭) 与选中高亮由 [UiActionList]
/// 统一实现; 本组件只负责把模型列表映射为条目表, 以及确认后的模型切换。
///
/// 条目表 = 顶部固定条目「添加模型配置」(见 [onAddModel]) + 服务端返回的模型列表
/// (模型条目确认后切换当前会话的模型)。
class ModelSelectorOverlay : public OverlayComponent {
public:

    explicit ModelSelectorOverlay(TUICtx& ctx);

    /// 确认回调 (参数: 选中的模型名)
    void onConfirm(std::function<void(std::string)> fn) {
        onConfirm_ = std::move(fn);
    }

    /// "添加模型配置"条目回调 (打开模型配置表单弹窗; 见 [ModelConfigOverlay])
    void onAddModel(std::function<void()> fn) {
        onAddModel_ = std::move(fn);
    }

    /// 重新打开本弹窗时优先选中的模型名 (新增模型成功后再打开列表时选中它;
    /// 该模型尚未出现在列表时保持原有选中项)
    void selectModelAfterLoad(std::string name) {
        selectAfterLoad_ = std::move(name);
    }

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 选中项下标 (-1 = 无)
    int selectedIndex() const {
        return list_.selectedIndex();
    }

    /// 测试辅助: 当前条目 id 列表 (首次调用前需先渲染一次)
    std::vector<std::string> itemIds() const;
#endif

    /// 顶部固定条目「添加模型配置」的条目 id
    static constexpr std::string_view kAddModelId = "model/add";

private:

    /// 模型名列表或界面语言变化时才重建条目表 (其余帧复用已有条目)
    void ensureItems();
    /// 重建条目表 (顶部固定条目 + 模型条目; 首次打开时把选中项对齐到当前使用的模型)
    void buildItems();
    /// 确认选中模型 (写入当前模型 + 通知外部; 请求关闭弹窗)
    void confirmItem(std::string_view model);

    TUICtx&       ctx_;
    UiActionList  list_;
    UiHitMap      hits_;
    UiActionStyle style_;

    /// 首次渲染时是否已把选中项对齐到当前使用的模型 (只对齐一次, 之后以用户选择为准)
    bool initialAligned_ = false;

    /// 重新打开列表时优先选中的模型名 (见 [selectModelAfterLoad]; 命中一次后清空)
    std::string selectAfterLoad_;

    /// 上次构建条目时的模型名列表与界面语言 (都没变时不重建条目)
    std::vector<std::string> builtModelNames_;
    int                      builtLanguage_ = -1;

    std::function<void(std::string)> onConfirm_;
    std::function<void()>            onAddModel_;
};

} // namespace agentxx::client
