#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 待发送消息队列弹窗组件 (内容区条目 + 每条一个删除按钮 + 标题栏清空按钮)
///
/// 命中区域经 [UiHitMap] 登记, 每帧由 OnRender 重建:
/// - 删除按钮以 `kDeleteHitPrefix + 条目 id` 登记 (登记在条目之前, 命中查询
///   按登记顺序返回第一个匹配项, 因此删除按钮优先于条目本体)
/// - 条目本体以条目 id 登记 (点击展开/折叠)
/// - "清空" 按钮以 [kClearHitId] 登记
/// - 弹窗关闭/条目消失时不登记 => 点击不会命中 (不再依赖"是否已清空成员 Box")
class PendingInputsOverlay : public OverlayComponent {
public:

    explicit PendingInputsOverlay(TUICtx& ctx) :
        ctx_(ctx) {}

    void onClear(std::function<void()> fn) {
        onClear_ = std::move(fn);
    }

    void onDeleteItem(std::function<void(std::string itemId)> fn) {
        onDeleteItem_ = std::move(fn);
    }

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

    /// 删除按钮命中 id 前缀 (id = kDeleteHitPrefix + 条目 id)
    static constexpr std::string_view kDeleteHitPrefix = "delete/";
    /// "清空" 按钮命中 id
    static constexpr std::string_view kClearHitId = "clear";

private:

    /// 命中载荷: 控件类型 + 条目 id (条目 id 用于定位待发送队列项)
    struct HitInfo {
        enum class Kind : uint8_t {
            Clear,  ///< 标题栏 "清空" 按钮
            Delete, ///< 条目右侧删除按钮
            Item,   ///< 条目本体 (点击展开/折叠)
        };

        Kind        kind = Kind::Item;
        std::string itemId;
    };

    /// 处理左键释放命中 (返回是否处理)
    bool handleClick(const ftxui::Mouse& mouse);

    /// 测试辅助: 取指定命中项的屏幕区域 (不存在返回空区域)
    ftxui::Box boxOf(HitInfo::Kind kind, std::string_view itemId = {}) const;

    TUICtx&                          ctx_;
    std::function<void()>            onClear_;
    std::function<void(std::string)> onDeleteItem_;

    /// 命中区域登记表 (每帧由 OnRender 重建; 未渲染的按钮/条目不命中)
    agentxx::client::UiHitRegistry<HitInfo> hits_;
};

} // namespace agentxx::client
