#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 通用自定义 overlay (open_overlay CUSTOM 驱动; payload={"blocks":[...]})///
/// - items schema 同 panel/items (共享组件层全部 kind, 见 ui_components.h),
///   button 同样走 action_id + 通用派发 (owner 固定 "__overlay", 被 fallback 接住)
/// - overlay 内命中: 滚动容器把点击映射到子项 + 局部坐标, 再按子项登记的
///   可命中区域处理 (动作派发 / 折叠标题切换); 视口外内容不占点击区域
/// - Scrollable + Esc 关 + overlay.scrollHint 底栏; 宽 3/5、高 4/5 双约束
class CustomOverlay : public OverlayComponent {
public:

    explicit CustomOverlay(
        TUICtx&           ctx,
        std::string       title,
        utilxx_base::Json items,
        std::string       ownerPlugin
    );

    /// 换掉弹窗内容：传入按当前广播值重算后的块数组
    ///
    /// 只替换内容：不 pop / push，滚动位置、折叠状态、表单值都保持；
    /// 消失的控件会被清掉焦点，键盘输入不再落到不存在的控件上。
    void setDocument(utilxx_base::Json items);

    /// 设置尺寸与外观选项 (open_overlay 的 options_json; 见 [OverlayOptions])
    void setOptions(const OverlayOptions& options) {
        options_ = options;
    }

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

private:

    /// 当前插件实例代次 (点击派发时复查: overlay 打开后插件被重载, 旧按钮不得转交新实例)
    uint64_t ownerGeneration() const;

    /// 按描述取折叠分组当前是否展开 (已点击过用点击结果, 否则用描述缺省值)
    bool collapseExpandedState(const std::string& id) const;

    TUICtx&           ctx_;
    std::string       title_;
    utilxx_base::Json items_;
    std::string       ownerPlugin_;
    std::shared_ptr<Scrollable> scrollable_;

    /// 折叠分组的展开状态 (键 = 组件 id; 主程序维护, 点击标题切换)
    std::map<std::string, bool, std::less<>> collapseStates_;

    /// 描述里的折叠分组缺省展开状态 (解析文档时收集; 渲染只读查表)
    std::map<std::string, bool, std::less<>> collapseDefaults_;

    /// 文档是否变化 (构造与 setDocument 时置位; 下次渲染才重新解析与初始化表单)
    bool documentDirty_ = true;

    /// 尺寸与外观选项 (open_overlay 的 options_json; 见 [OverlayOptions])
    OverlayOptions options_;

    /// 表单状态与当前组件树 (控件值/勾选/选中/焦点; 由主程序维护, 见 ui_components.h)
    agentxx::client::UiFormState       form_;
    std::vector<pluginxx::ui::ItemPtr> formItems_;

    /// 提交表单 (校验 → 拼接 `{"values":{...}}` → 动作通道回传 __submit)
    void submitForm();

    /// markdown 渲染器生命周期 (Element 内部指向它; 随内容重建)
    std::vector<std::unique_ptr<markdown::DomBuilder>> mdBuilders_;
};

} // namespace agentxx::client
