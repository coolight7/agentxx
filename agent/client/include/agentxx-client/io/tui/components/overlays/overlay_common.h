#pragma once

#include "agentxx-client/io/tui/framework/overlay_component.h"
#include "agentxx-client/io/tui/framework/tui_context.h"
#include "agentxx-client/io/tui/framework/ui_action_list.h"
#include "agentxx-client/io/tui/framework/ui_hit.h"
#include "agentxx-client/io/tui/scrollable.h"
#include "agentxx-client/io/tui/ui_components.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/io/wire_messages.h"
#include "ftxui/component/component_base.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/box.hpp"
#include "utilxx_base/json.h"
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <markdown/dom_builder.hpp>
#include <markdown/state_diagram.hpp>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx::plugin {
/// 插件界面注册表快照 (定义在 agentxx/plugin/client/client_plugin_manager.h)
struct ClientUiRegistry;
} // namespace agentxx::plugin
