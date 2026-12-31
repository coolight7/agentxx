#pragma once

#include "agentxx-client/io/tui/content_cache.h"
#include "agentxx-client/io/tui/ui_components.h"
#include "pluginxx/ui/item.h"
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx::client {

/// 通用自定义 overlay (定义在 components/overlays.h; 那个头引 agent_tui.h, 故这里只前置声明)
class CustomOverlay;

/// 插件界面适配的状态 (UI 线程独占)
///
/// 从 TUIClientAgentIO 里单独拿出来: 插件声明式内容 (面板 / Info 段落 / overlay) 的
/// 渲染缓存、折叠展开态、表单控件状态都放这里, 和界面自己的状态 (弹窗、侧边栏 tab、
/// 语言) 分开。读写它的函数在 tui_plugin_ui_adapter.cpp ([TuiPluginUiAdapter])。
struct TuiPluginUiState {
    /// 折叠分组展开状态表 (键 = 归属 id + ":" + 组件 id)
    ///
    /// 这里是**唯一**的展开状态来源 (只存用户点过后的结果, 没点过的分组按描述缺省值直接画, 不写表);
    /// 翻转后递增该归属的局部版本 (`bumpOwnerVersion`), 只让这一份内容的渲染缓存失效。
    std::map<std::string, bool, std::less<>> collapseStates;

    /// 侧边栏内容 (插件面板 / Info 段落) 的渲染缓存
    ///
    /// 每份内容按 [UiContentKey] 缓存一次渲染产物 (子项元素 + markdown 渲染器),
    /// 输入没变时每帧直接复用: 元素指针不变, 滚动容器的高度缓存也随之保持有效。
    /// 缓存项持有元素与渲染器, 元素生命周期与缓存项一致。
    UiContentCache contentCache;

    /// 内容里有没有每帧值 (内容键 → 上次构建时发现的标记)
    ///
    /// 有每帧值的内容不能一直复用上一次的元素，否则值定格在第一帧；缓存键里带上
    /// 帧序号 ([frameSerial]) 让它每帧重建。没有每帧值的内容仍然复用，
    /// 加载动画不靠重建 (见 `SpinnerGlyphNode` 绘制阶段取帧)。
    std::map<std::string, bool> frameValues;

    /// 每帧值的帧序号 (有每帧值的内容每帧 +1, 让缓存键变化)
    uint64_t frameSerial = 0;

    /// 界面版本 (见 `TUIClientAgentIO::touchUiContentVersion`):
    /// 主题 / 语言变化时 +1
    uint64_t contentVersion = 0;

    /// 归属 id → 局部内容版本 (折叠展开状态等只影响这一份内容的输入变化时 +1)
    std::map<std::string, uint64_t, std::less<>> ownerVersions;

    /// 某份内容的缓存键: 插槽 + "|" + 内容 id (同一短名可能同时出现在两个插槽上)
    static std::string contentKeyOf(std::string_view slot, std::string_view id) {
        std::string key;
        key.reserve(slot.size() + 1 + id.size());
        key.append(slot);
        key.push_back('|');
        key.append(id);
        return key;
    }

    /// 该归属的局部内容版本 (没记录过为 0)
    uint64_t ownerVersionOf(std::string_view ownerId) const {
        auto it = ownerVersions.find(ownerId);
        return it == ownerVersions.end() ? 0 : it->second;
    }

    /// 只影响这一个归属的输入变了 (折叠展开状态): 局部版本 +1, 其余内容继续复用
    void bumpOwnerVersion(const std::string& ownerId) {
        ++ownerVersions[ownerId];
    }

    /// 内容消失: 丢掉它的渲染缓存与每帧值标记
    void dropContent(std::string_view key) {
        contentCache.erase(key);
        frameValues.erase(std::string{key});
    }

    /// 插件表单 (面板 / Info 段落 / overlay 的控件): 归属 id → 状态 + 最近一次描述
    ///
    /// 控件值、勾选态、选中项与校验提示都由主程序维护 (UI 线程独占), 插件只收到
    /// 提交结果 (`{"values":{控件 id: 值}}` 经动作通道回传), 不进入 UI 线程。
    struct FormData {
        /// 归属插件名 (动作派发需要)
        std::string                     plugin;
        agentxx::client::UiFormState    state;
        std::vector<pluginxx::ui::ItemPtr> items;
    };

    /// 归属 id → 表单数据 (键 = 面板 id / Info 段落 id)
    std::map<std::string, FormData, std::less<>> forms;

    /// 当前拥有键盘焦点的表单归属 id (空 = 无焦点; 有焦点时字符键进入该表单)
    std::string formFocusedOwner;

    /// 面板位置是否已挂上 (见 `TuiPluginUiAdapter::syncPluginPanelSlotMount`)
    bool panelSlotMounted = false;

    /// 当前通用 overlay 的发起插件 (CUSTOM 内按钮与 close 的来源记录用;
    /// 单模态 last-wins, 仅记日志与来源, 不做强互斥)
    std::string overlayOwnerPlugin;

    /// 当前通用 overlay 组件 (只为"就地更新"判断弹窗是否还在屏幕上)
    ///
    /// 弹窗被 Esc 关闭或被别的弹窗顶掉后，这里自然变空；
    /// 更新路径发现不一致就不再写内容，而是回传一次"已经关掉了"。
    std::weak_ptr<agentxx::client::CustomOverlay> overlayComponent;

    /// 当前通用 overlay 已显示的结果版本 (打开时重新从 1 算起)
    uint64_t overlayRev = 0;
};

} // namespace agentxx::client
