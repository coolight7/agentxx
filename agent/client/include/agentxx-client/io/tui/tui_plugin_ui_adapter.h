#pragma once

/// 插件界面适配 (UI 线程侧): 声明式内容的渲染缓存与面板 / Info 段落, 插件表单的
/// 控件状态与提交, 侧边栏区域点击与折叠态, overlay 区域的可见性上报, 加载动画重绘.
///
/// 从 TUIClientAgentIO 里单独拿出来: 这里只做插件界面适配, 需要的其它能力经
/// [TuiPluginUiHost] 的函数对象取 (管理器 / 侧边栏 / 主题 / 重绘 / 执行器 / 运行标志),
/// 状态是构造时传入的 [TuiPluginUiState] (端点持有, 与界面自己的状态分开放).
/// 所有方法都在 UI 线程调用 (组件树与 [TuiPluginUiState] 都是 UI 线程独占).

#include "agentxx-client/io/tui/content_cache.h"
#include "agentxx-client/io/tui/framework/ui_hit.h"
#include "agentxx-client/io/tui/tui_plugin_ui_state.h"
#include "agentxx-client/io/tui/tui_theme.h"
#include "asio/any_io_executor.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/component/mouse.hpp"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace agentxx {
namespace plugin {
class ClientPluginManager;
struct ClientUiContentView;
struct ClientUiRegistry;
} // namespace plugin
} // namespace agentxx

namespace agentxx::client {

class SidebarComponent;

/// 插件界面适配需要用到的能力 (TUIClientAgentIO 构造时用 lambda 填好)
struct TuiPluginUiHost {
    /// client 插件管理器 (未加载时为空)
    std::function<std::shared_ptr<agentxx::plugin::ClientPluginManager>()> pluginManager;
    /// 侧边栏组件 (UI 线程使用; 未启动时为空)
    std::function<std::shared_ptr<SidebarComponent>()> sidebar;
    /// 当前主题 (渲染插件内容用)
    std::function<const TUITheme&()> theme;
    /// 请求界面重绘 (合并同帧多次请求)
    std::function<void()> postRedraw;
    /// client io 执行器 (加载动画的逐帧定时器挂在这里)
    std::function<asio::any_io_executor()> executor;
    /// 端点是否在运行 (停止后动画定时器退出)
    std::function<bool()> running;
};

class TuiPluginUiAdapter : public std::enable_shared_from_this<TuiPluginUiAdapter> {
public:

    TuiPluginUiAdapter(TuiPluginUiHost host, TuiPluginUiState& state);

    // -----------------------------------------------------------------------
    // 侧边栏: 面板 tab / 区域可见性 / 内容渲染
    // -----------------------------------------------------------------------

    /// 插件面板挂载: 添加侧边栏 tab (UI 线程调用; 内容渲染经 renderPluginPanel)
    /// - 已存在同名 tab 时跳过 (幂等)
    void addPluginPanelTab(const std::string& id, const std::string& title);

    /// 插件面板移除: 移除侧边栏 tab (UI 线程调用; 不存在时忽略)
    void removePluginPanelTab(const std::string& id);

    /// 渲染插件侧边栏面板内容 (UI 线程; 从 pluginManager UI 注册表快照读取)
    ///
    /// 内容与输入没变时复用上一次的元素 (见 [pluginContentRender]): 面板内容可能
    /// 有几十到几百行, 每帧重建会让每一帧的开销与整份内容成正比, 界面明显卡顿。
    std::vector<ScrollItem> renderPluginPanel(const std::string& panelId);

    /// 渲染 (或复用) 一份插件声明式内容的子项 (面板 / Info 段落共用的唯一入口)
    ///
    /// - 输入没变: 直接返回上次的结果 (不解析描述、不建元素)
    /// - 输入变化: 解析描述 → 按最新描述刷新表单状态 ([formFor]) → 建元素 →
    ///   上报可用尺寸 (插件据 `agentxx.client.ui_layout` 事件重排内容)
    /// - 缓存键见 [UiContentKey]: 内容版本 / 文档版本 / 可用宽度 / 表单状态版本 /
    ///   界面版本 ([TuiPluginUiState::contentVersion]) / 归属局部版本 /
    ///   注册表版本号
    ///
    /// 返回的引用在下一次同一份内容重建前有效。
    const UiContentRender& pluginContentRender(
        const agentxx::plugin::ClientUiContentView& content,
        int                                         width,
        const agentxx::plugin::ClientUiRegistry*    registry
    );

    /// 上报插件展示区域可见性 (UI 线程; 每帧渲染前调用一次)
    /// - 面板 = 是否为当前激活 tab; Info 段落 = Info tab 是否激活
    /// - 命中 `agentxx.client.timer` 的 `is_visible` 与 `pause_when_hidden` 门控
    ///   (管理器按值变化去重)
    /// - 面板 tab 的打开 / 关闭同时驱动面板位置的挂载（见 [syncPluginPanelSlotMount]）
    void reportSidebarRegionVisibility();

    /// 插件面板挂载: 侧边栏有面板 tab 被激活时挂上位置, 全部关掉后撤下
    ///
    /// UI 线程调; 状态没变时什么也不做, 每帧调用也无开销。管理器自己把调用投到
    /// client io 线程: 挂上之后才请插件生成面板内容, 关掉后不再订阅值变化。
    void syncPluginPanelSlotMount(bool mounted);

    // -----------------------------------------------------------------------
    // overlay 区域可见性
    // -----------------------------------------------------------------------

    /// 上报通用 overlay 区域的可见性 (UI 线程; 打开/关闭时调用)
    ///
    /// 区域 id 固定为 `__overlay` ([AGENTXX_CLIENT_OVERLAY_OWNER]): 插件用该 id
    /// 注册 `pause_when_hidden` 定时器时可据此在弹窗关闭后暂停回调;
    /// 尺寸由弹窗自身在渲染时上报 (见 CustomOverlay::OnRender)。
    void reportOverlayVisible(bool visible);

    // -----------------------------------------------------------------------
    // 折叠态与表单
    // -----------------------------------------------------------------------

    /// 面板/Info 段落内折叠分组的展开状态查询 (只读)
    /// - 键 = 归属 id + ":" + 组件 id; 未点击过的分组返回描述缺省值
    bool collapseExpanded(const std::string& ownerId, const std::string& id, bool defaultValue);

    /// 取/刷新某归属的表单数据 (按最新描述初始化控件, 保留用户已编辑的值)
    /// - 返回映射内引用 (调用方直接修改状态; 键不存在时创建)
    /// - 控件状态变化后调用方应请求重绘
    TuiPluginUiState::FormData& formFor(
        const std::string&               ownerId,
        const std::string&               plugin,
        std::vector<pluginxx::ui::ItemPtr> items
    );

    /// 侧边栏内容区点击处理 (面板 / Info 段落; UI 线程)
    ///
    /// 经 [SidebarComponent::contentScrollable] 把屏幕坐标映射到"第几个子项 +
    /// 子项内局部坐标", 再按子项登记的可命中区域分类处理:
    /// - 折叠标题: 翻转主程序维护的展开状态并重绘
    /// - 动作区域: 经 [ClientPluginManager::dispatchAction] 投递到插件回调
    /// - 表单控件 / 提交行: 交由表单状态处理 (值编辑与提交)
    ///
    /// 返回 true 表示已处理 (调用方不再继续判定其他命中)
    bool handleSidebarRegionClick(const ftxui::Mouse& mouse);

    /// 侧边栏表单键盘输入 (UI 线程; 有焦点且已处理返回 true)
    bool handleSidebarFormKey(const ftxui::Event& event);

    /// 提交表单 (校验 → 拼接 `{"values":{...}}` → 动作通道回传 __submit)
    /// - 校验失败时写各控件提示并重绘 (不提交)
    bool submitSidebarForm(const std::string& ownerId, const std::string& plugin);

    /// 取消表单 (动作通道回传 __cancel)
    bool cancelSidebarForm(const std::string& ownerId, const std::string& plugin);

    // -----------------------------------------------------------------------
    // 加载动画
    // -----------------------------------------------------------------------

    /// 加载动画的逐帧重绘: UI 线程上每 90ms 检查一次
    ///
    /// 渲染层按墙上时间取帧，界面只在状态变化时重绘；有内容带动画时按帧投重绘，
    /// 动画指 `Spinner` 或 `Collapse.loading`，动画等级关闭时不做。
    void startUiAnimationTicker();

    /// 当前插件内容里有没有正在跑的加载动画，即 `Spinner` 或 `Collapse.loading`
    bool hasUiAnimation() const;

private:

    TuiPluginUiHost   host_;
    TuiPluginUiState& state_;
};

} // namespace agentxx::client
