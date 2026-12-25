#pragma once

#include "agentxx-client/io/tui/framework/tui_state.h"
#include "agentxx/agent/io/view_replica.h"
#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx::client {
/// TUI 客户端端点内部的小工具 (只给 agent_tui*.cpp 用)
///
/// 原来是 agent_tui.cpp 里的匿名命名空间; 按职责把成员函数拆到多个源文件后
/// (`agent_tui_endpoint.cpp` / `agent_tui_ui_actions.cpp` / `agent_tui_update.cpp` /
/// `tui_plugin_ui_adapter.cpp`), 这些工具要给几个文件共用, 因此提到内部头里
namespace tui_detail {

/// 单行版本: 一条行的初始折叠状态 (规则与限制见 [foldLongUserMessages])
inline void foldLongUserMessage(TUIMessage& row) {
    if (row.role != TUIMessage::Role::User) {
        return;
    }
    if (shouldCollapseUserMessage(row.text)) {
        row.collapsed = true;
    }
}

/// 用户消息的初始折叠状态 (TUI 收到消息时判定一次; 判据见 tui_state.h 的
/// [shouldCollapseUserMessage])
///
/// 应用时机只能是行**刚由副本创建**的那一刻 (插入/同步/补拉/分页前插):
/// 此时行对象由副本独占 (还没有帧快照引用它), 直接改写安全; 之后用户点击
/// 产生的展开/折叠状态也不会再被覆盖。
inline void foldLongUserMessages(
    const std::vector<std::shared_ptr<TUIMessage>>& rows,
    size_t                                          begin,
    size_t                                          end
) {
    end = std::min(end, rows.size());
    for (size_t i = begin; i < end; ++i) {
        if (rows[i]) {
            foldLongUserMessage(*rows[i]);
        }
    }
}

/// 启动后到发起更新请求的等待时长: 不与首屏渲染/agent 初始化争抢网络与 CPU
/// (检查只为附加提示, 晚几秒到达无影响)
inline constexpr auto kUpdateCheckDelay = std::chrono::seconds{3};

/// 加载动画的重绘间隔（渲染层按 90ms 一帧取图，重绘跟得上就够）
inline constexpr auto kUiAnimationTick = std::chrono::milliseconds{90};

} // namespace tui_detail
} // namespace agentxx::client
