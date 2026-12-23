/// agentxx_computer_use 插件 —— 共享头
#pragma once

#include "agentxx/plugin/api/plugin_api.h"
#include "agentxx/plugin/api/plugin_guard.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx_computer_use_plugin {

/// ui_control 支持的命令名
/// - 工具的 schema (action 枚举) 与 ui_control.cpp 的处理表都从这里取,
///   处理表在 ui_control.cpp 里做编译期核对 (数量、顺序、名字与这张表一致)
inline constexpr std::string_view kUiControlActions[] = {
    "mouse_move",
    "mouse_click",
    "mouse_double_click",
    "mouse_scroll",
    "mouse_drag",
    "key_press",
    "key_down",
    "key_up",
    "key_combo",
    "key_type",
    "wait",
    "get_cursor_pos",
    "get_screen_size",
};

/// 公共助手统一由插件 SDK 提供 (实现见 plugin_kit.h)
using agentxx::plugin::pluginLog;
using agentxx::plugin::pluginStrdup;

/// 参数读取统一经 utilxx_base::Json (自主 DOM, simdjson 驱动解析),
/// 不再手写 simdjson::ondemand 局部解析桩 (历史 SimpleJson/jsonGet* 已删除)

} // namespace agentxx_computer_use_plugin
