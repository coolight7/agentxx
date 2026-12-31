#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"
#include "agentxx/ui_desc/interrupt_ui.h"
#include <functional>

namespace agentxx::client {

/// 待处理中断弹窗: 先列出服务端全部会话的待处理中断, 选中一条进入它的表单
///
/// - 列表数据取本帧快照的 pendingInterrupts (服务端 WirePendingInterrupts 推送);
///   列表变了 (某条已处理/失效) 后选中项夹回有效范围, 正在看的那条消失则退回列表
/// - 表单复用共享的声明式组件层 (与插件表单/面板同一实现): 中断描述里的 control /
///   submit 块渲染成可交互控件, 键盘/鼠标操作与提交校验都走同一套
/// - 提交或取消后立即发 WireInterruptResponse (由 TUIClientAgentIO 注入的回调),
///   随后的界面刷新靠服务端重推的全量列表
class InterruptOverlay : public OverlayComponent {
public:
    /// 提交一条中断的结果
    /// - `result` 为结果对象 `{"values": {控件 id: 值}}`; 取消时为空对象
    using SubmitFn = std::function<void(
        const agentxx::agent::WirePendingInterrupt& item,
        utilxx_base::Json                           result,
        bool                                        canceled
    )>;

    InterruptOverlay(TUICtx& ctx, SubmitFn onSubmit);

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 内部滚动列表 (读取上一帧子项与可见区域, 供模拟鼠标命中)
    Scrollable& scrollableForTest() {
        return *scrollable_;
    }

    /// 测试辅助: 当前是否在表单模式
    bool inFormModeForTest() const {
        return mode_ == Mode::Form;
    }

    /// 测试辅助: 当前打开的中断编号 (未打开为 0)
    int64_t openInterruptIdForTest() const {
        return openId_;
    }

    /// 测试辅助: 列表模式下选中的下标 (列表为空时为 0)
    size_t selectedIndexForTest() const {
        return selected_;
    }
#endif

private:

    enum class Mode : uint8_t {
        List, ///< 待处理中断列表
        Form, ///< 选中一条中断的表单
    };

    /// 本帧快照里的待处理中断列表 (无快照返回 nullptr)
    const std::vector<agentxx::agent::WirePendingInterrupt>* pendingList() const;

    /// 当前打开的那条中断 (不在表单模式或条目已消失返回 nullptr)
    const agentxx::agent::WirePendingInterrupt* openItem() const;

    /// 打开某条中断的表单 (解析描述、初始化表单状态)
    void openForm(const agentxx::agent::WirePendingInterrupt& item);

    /// 退回列表 (清掉表单状态)
    void closeForm();

    /// Scrollable 每帧回调: 列表 / 表单的子项
    std::vector<ScrollItem> buildListItems();
    std::vector<ScrollItem> buildFormItems();

    /// 列表选择 (上下移动)
    void moveSelection(int delta);

    /// 打开当前选中的中断
    void activateSelected();

    /// 提交表单 (校验通过后回传 client 线程)
    void submitForm();

    /// 取消这条中断 (回传 canceled)
    void cancelForm();

    /// 表单模式的鼠标点击 (命中控件/提交行)
    bool handleFormClick(const ftxui::Mouse& mouse);

    TUICtx&                                ctx_;
    SubmitFn                               onSubmit_;
    Mode                                   mode_     = Mode::List;
    size_t                                 selected_ = 0;
    int64_t                                openId_   = 0;
    middleware::InterruptUi                openUi_;
    std::vector<pluginxx::ui::ItemPtr>     formItems_;
    agentxx::client::UiFormState           form_;
    std::shared_ptr<Scrollable>            scrollable_;
    /// markdown 渲染器生命周期 (Element 内部指向它; 随表单重建)
    std::vector<std::unique_ptr<markdown::DomBuilder>> mdBuilders_;
};

} // namespace agentxx::client
