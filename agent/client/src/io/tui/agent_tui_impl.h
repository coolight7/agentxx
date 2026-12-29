#pragma once

// agent_tui*.cpp 共用的依赖包含
//
// 拆出的实现文件 (agent_tui.cpp / agent_tui_endpoint.cpp / agent_tui_ui_actions.cpp /
// agent_tui_update.cpp) 原来各自复制同一份 40 余行的 include 块; 统一收到这里,
// 各 .cpp 只留对应头 agent_tui.h 与本文件。

#include "agentxx-client/io/tui/components/input_bar.h"
#include "agentxx-client/io/tui/components/message_list.h"
#include "agentxx-client/io/tui/components/overlays.h"
#include "agentxx-client/io/tui/components/overlays/interrupt_overlay.h"
#include "agentxx-client/io/tui/components/sidebar.h"
#include "agentxx-client/io/tui/components/status_bar.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/plugin_ui_items.h"
#include "agentxx-client/io/tui/surface.h"
#include "agentxx-client/io/tui/tui_keybind.h"
#include "agentxx-client/io/tui/tui_plugin_ui_adapter.h"
#include "agentxx-client/mode_runners.h"
#include "agentxx-client/update_check.h"
#include "agentxx-client/util/clipboard.h"
#include "agentxx-client/util/console_state.h"
#include "agentxx-client/util/open_url.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/agent/config_writer.h"
#include "agentxx/agent/io/model_wire.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/model_registry.h"
#include "agentxx/middlewares/interrupt_handle_arg.h"
#include "agentxx/ui_desc/interrupt_ui.h"
#include "agentxx/util/exception.h"
#include "pluginxx/ui/value.h"
#include "asio/as_tuple.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/post.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "ftxui/component/event.hpp"
#include "ftxui/component/loop.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/terminal.hpp"
#include "neograph/graph/cancel.h"
#include "utilxx/crypto.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <tuple>

#include "agent_tui_internal.h"
