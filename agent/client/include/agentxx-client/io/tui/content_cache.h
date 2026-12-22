#pragma once

/// 插件内容的渲染缓存 (侧边栏面板 / Info 段落)
///
/// 为什么要缓存: 一份插件内容可能有几十到几百行。界面在流式输出、加载动画与插件
/// 定时刷新时每秒要重绘几十帧, 每帧都重新解析描述、建元素、重新测量高度, 开销与
/// 整份内容成正比 —— 面板一打开, 每一帧都被这份内容拖住, 手感就是"卡"。
///
/// 缓存键是"会让渲染结果变化的输入" ([UiContentKey])。键不变时直接复用上次的元素:
/// 元素指针不变, 滚动容器 ([Scrollable]) 的高度缓存也随之保持有效, 每帧只剩视口内
/// 子项的布局与绘制。
///
/// 注意:
/// - 加载动画不能在建元素时取帧, 否则复用后定格 (见 `ui_components.cpp` 的
///   `SpinnerGlyphNode`, 取帧放在绘制阶段)
/// - 缓存项持有 markdown 渲染器 ([UiContentRender::builders]): 元素内部的容器/链接
///   Box 指向它, 必须与元素同存活
/// - 渲染结果只在 UI 线程读写 (调用方独占)
#include "agentxx-client/io/tui/scrollable.h"
#include "markdown/dom_builder.hpp"
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx {
namespace client {

/// 渲染输入: 任一字段变化即重建
struct UiContentKey {
    /// 内容版本 (插件推送新内容时 +1; 见 `ClientUiContentView::rev`)
    int32_t rev = -1;
    /// 文档版本 (快照里的文档每换一份 +1; 同一份文档是同一个数)
    ///
    /// 不存文档指针: 旧文档释放后, 新文档可能落在同一个地址上 (版本号不复用)。
    uint64_t documentVersion = 0;
    /// 可用宽度 (影响折行与固定列宽)
    int width = -1;
    /// 表单状态版本 (控件值 / 勾选态 / 选中项 / 焦点)
    uint64_t formVersion = 0;
    /// 界面版本 (主题 / 界面语言; 由调用方在变化时推进)
    uint64_t uiVersion = 0;
    /// 归属局部版本 (折叠展开状态等只影响这一份内容的输入变化时推进;
    /// 见 TuiPluginUiState::bumpOwnerVersion)
    uint64_t ownerVersion = 0;
    /// 客户端插件注册表快照的版本号 (决定按钮是否可点、动作归属; 快照按写时复制
    /// 替换, 每次替换版本号 +1; 不存快照指针, 旧快照释放后地址会被重用)
    uint64_t registryVersion = 0;
    /// 每帧值的帧序号 (内容里有每帧节点时由调用方每帧推进, 否则保持 0)
    uint64_t frame = 0;

    bool operator==(const UiContentKey& other) const = default;
};

/// 一次渲染的产物
struct UiContentRender {
    /// 子项 (元素 + 元素内可命中区域)
    std::vector<ScrollItem> items;
    /// markdown 渲染器的生命周期 (元素内部的容器/链接 Box 指向它)
    std::vector<std::unique_ptr<markdown::DomBuilder>> builders;
    /// 渲染出的总行数 (重建时算出, 调用方上报区域尺寸用)
    int lines = 0;
    /// 内容里有没有每帧值 (重建时判定; 决定下一次求缓存键时要不要带帧序号)
    bool hasPerFrameValues = false;
};

/// 按内容标识缓存的渲染产物
///
/// 用法:
/// ```c++
/// const auto& render = cache.get(key, inputs, [&](UiContentRender& out) {
///     // 第一次 / 输入变化时才会走到这里: 解析描述 -> 建元素 -> 填 out.items
/// });
/// ```
class UiContentCache {
public:
    /// 取该内容的渲染结果
    ///
    /// - 键命中: 直接返回上次的结果, **不调用** `build`
    /// - 否则清空该内容的结果并调用 `build` 重建 (重建次数 +1)
    /// - `rebuilt`: 非空时写入本次是否真的重建了
    /// - 返回的引用在下一次同一内容重建前保持有效 (std::map 的节点不会被插入/删除
    ///   其他内容而移动)
    UiContentRender& get(
        std::string_view                             contentKey,
        const UiContentKey&                          inputs,
        const std::function<void(UiContentRender&)>& build,
        bool*                                        rebuilt = nullptr
    );

    /// 查找已缓存的结果 (没有返回 nullptr; 不重建)
    const UiContentRender* find(std::string_view contentKey) const;

    /// 丢弃某个内容的结果 (内容消失 / 面板 tab 关闭时调用)
    void erase(std::string_view contentKey);

    /// 该内容的重建次数 (没有缓存返回 0; 测试与诊断用)
    uint64_t buildCount(std::string_view contentKey) const;

private:

    struct Entry {
        UiContentKey   inputs;
        UiContentRender render;
        uint64_t       builds = 0;
        /// 输入是否已经填过 (新条目第一次必重建)
        bool           valid = false;
    };

    std::map<std::string, Entry, std::less<>> entries_;
};

} // namespace client
} // namespace agentxx
