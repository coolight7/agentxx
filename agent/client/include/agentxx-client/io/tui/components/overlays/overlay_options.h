#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 通用 overlay 的尺寸与外观选项 (`AgentxxOverlaySpec.options_json`, 数据层扩展)
///
/// 示例: `{"size":"large","height_frac":0.6,"footer":false,"stack":true}`
/// - `size`: auto / compact / normal (缺省) / large / full
/// - `width_frac` / `height_frac`: 显式比例 (0~1; 与 `size` 同时给出时以它为准)
/// - `footer`: 是否显示底栏提示 (缺省显示)
/// - `scroll`: 内容是否需要滚动; `false` 时隐藏滚动提示 (与 `footer:false` 等效)
/// - `stack`: 已有 overlay 打开时是否保留现有 overlay (缺省替换, 见 openOverlay)
/// - 未知键忽略 (老主程序同样忽略), 非法值回退缺省
struct OverlayOptions {
    std::string size       = "normal";
    double      widthFrac  = 0.0; ///< 0 = 用 `size` 预设
    double      heightFrac = 0.0; ///< 0 = 用 `size` 预设
    bool        footer     = true;
    bool        stack      = false;

    /// 解析 `options_json` (空/非法输入返回缺省选项)
    static OverlayOptions fromJson(std::string_view optionsJson);

    /// 合成宽高比例 (0~1), 供外框按终端尺寸换算像素宽高
    void resolveFractions(double& wFrac, double& hFrac) const;
};

} // namespace agentxx::client
