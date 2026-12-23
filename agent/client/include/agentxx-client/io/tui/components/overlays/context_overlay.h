#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 上下文弹窗组件 (显示 llm messages)
///
/// 仿消息列表的可折叠展示 (默认折叠, 点击/Enter/Space 展开):
/// - 每条消息一个折叠单元: 折叠头 "+ [role] 预览", 展开后显示完整原始 JSON
///   (dump(2) 美化多行, 含 tool_calls/工具结果等全部字段, 便于调试查看)
/// - 展开内容可变高度, 经 Scrollable 惰性布局/绘制, 不裁剪截断
/// - 交互: 点击消息头行 / Enter / Space 切换折叠; 滚轮 / Up/Down / PgUp/PgDn 滚动
class ContextOverlay : public OverlayComponent {
public:

    explicit ContextOverlay(TUICtx& ctx) :
        ctx_(ctx) {
        scrollable_ = std::make_shared<Scrollable>([this]() -> std::vector<ScrollItem> {
            return buildItems();
        });
        // 上下文为静态快照: 打开时从顶部开始显示, 而非吸附到底部
        scrollable_->setStickToBottom(false);
        Add(scrollable_);
    }

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 最近一次渲染各消息折叠头的可见命中区域
    /// (与 msgs 索引对应; 视口外为空 Box; 供测试模拟点击折叠/展开)
    std::vector<ftxui::Box> headerBoxes() const;
#endif

private:

    /// itemMessages_ 中"非折叠头子项"的取值 (展开体子项, 不参与点击命中)
    static constexpr size_t kNoMessage = static_cast<size_t>(-1);

    /// 弹窗内容项构建 (Scrollable 渲染回调; 每帧从本帧快照构建)
    /// 同时重建 itemMessages_ (子项下标 -> 消息下标 映射)
    std::vector<ScrollItem> buildItems();

    /// 构建单条消息的折叠头 (含 +/- 标记与单行预览)
    ftxui::Element buildMessageHeader(
        const utilxx_base::Json& m,
        bool                     expanded,
        const ftxui::Color&      roleColor
    );

    /// 构建单条消息的展开体: 完整原始 JSON (dump(2) 美化多行)
    ftxui::Element buildMessageBody(const utilxx_base::Json& m);

    /// 屏幕坐标命中的折叠头所属消息下标 (未命中返回 [kNoMessage])
    /// 命中区域取 [Scrollable::visibleBoxes] 的上一帧可见子项区域 ——
    /// 视口外的子项区域为空, 因此不会命中到看不见的消息
    size_t headerMessageAt(int x, int y) const;

    /// 自上而下第一个可见折叠头所属消息下标 (无可见折叠头返回 [kNoMessage])
    size_t firstVisibleHeaderMessage() const;

    /// 鼠标左键释放时切换命中的消息行折叠状态
    bool handleHeaderClick(const ftxui::Mouse& mouse);

    /// 切换指定消息的折叠状态 (UI 线程独占; 索引按当前快照消息数组)
    void toggleExpanded(size_t index);

    TUICtx&                     ctx_;
    std::shared_ptr<Scrollable> scrollable_;

    /// 已展开的消息集合 (键 = 消息内容哈希; UI 线程独占; 默认全部折叠)
    /// 不用数组下标作键: 上下文被压缩/整份替换后下标会变, 同一条消息会串上
    /// 别条的展开状态 (内容相同的两条消息共用同一个展开状态)
    std::set<uint64_t> expandedKeys_;

    /// 本帧子项下标 -> 消息下标 映射 (由 buildItems 重建, 与 Scrollable
    /// 上一帧的 visibleBoxes 一一对应)
    /// - 折叠头子项: 值为消息下标; 展开体子项: [kNoMessage]
    /// - 不使用子项元素自带的 reflect 命中框: Scrollable 测量子项高度时
    ///   会用"测量用临时大框" (局部坐标) 调用 SetBox, 未被定位的视口外
    ///   子项残留该框, 点击时会先于真实子项命中 (点错消息)
    std::vector<size_t> itemMessages_;
};

} // namespace agentxx::client
