/// agentxx_computer_use —— 计算机控制插件 (Windows)
#include "computer_use_plugin.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include <cstring>
#include <string>

namespace agentxx_computer_use_plugin {
agentxx::plugin::ToolResult uiControlExecute(const utilxx_base::Json& arguments);

struct PluginCtx : public agentxx::plugin::PluginBase {};

static const char* kUiControlDefaultDepict
    = "Send mouse and keyboard commands on Windows in a single batch. Pass `commands`: an array "
      "of command objects, each with an `action` (mouse_move, mouse_click, mouse_double_click, "
      "mouse_scroll, mouse_drag, key_press, key_down, key_up, key_combo, key_type, wait, "
      "get_cursor_pos, get_screen_size) and its fields; optional `interval_ms` sets the delay "
      "between commands (default 50). Commands run in order and stop at the first failure. "
      "Coordinates are absolute desktop pixels across all monitors (screen (0,0) is the primary "
      "monitor top-left). Text input supports full Unicode, newlines and tabs; key_combo presses "
      "the keys in order and releases them in reverse.";

/// 工具参数 JSON schema (字段名与 ui_control.cpp 的解析/执行一致; action 枚举取自同一张表)
static std::string makeUiControlSchema() {
    utilxx_base::Json actionEnum = utilxx_base::Json::array();
    for (const auto action : kUiControlActions) {
        actionEnum.push_back(std::string{action});
    }

    auto field = [](const char* type, const char* description) {
        utilxx_base::Json out = utilxx_base::Json::object();
        out["type"]           = type;
        out["description"]    = description;
        return out;
    };

    utilxx_base::Json properties = utilxx_base::Json::object();
    properties["action"]          = field(
        "string",
        "Command to run. `mouse_move` needs `x` and `y`; `mouse_click` / `mouse_double_click` "
        "take optional `x`, `y` and `button`; `mouse_scroll` needs `delta` (and optional `x`, "
        "`y`); `mouse_drag` needs `x1`, `y1`, `x2`, `y2` and optional `button`, `durationMs`; "
        "`key_press` / `key_down` / `key_up` need `key`; `key_combo` needs `keys`; `key_type` "
        "needs `text`; `wait` takes `ms`; `get_cursor_pos` and `get_screen_size` take no fields."
    );
    properties["action"]["enum"] = actionEnum;
    properties["x"]              = field(
        "integer",
        "X coordinate in absolute desktop pixels (all monitors; the primary monitor top-left is "
        "0,0)."
    );
    properties["y"]              = field(
        "integer",
        "Y coordinate in absolute desktop pixels (all monitors; the primary monitor top-left is "
        "0,0)."
    );
    properties["x1"]             = field(
        "integer",
        "Drag start X coordinate in absolute desktop pixels."
    );
    properties["y1"]             = field(
        "integer",
        "Drag start Y coordinate in absolute desktop pixels."
    );
    properties["x2"]             = field(
        "integer",
        "Drag end X coordinate in absolute desktop pixels."
    );
    properties["y2"]             = field(
        "integer",
        "Drag end Y coordinate in absolute desktop pixels."
    );
    properties["delta"]          = field(
        "integer",
        "Wheel delta for `mouse_scroll`: positive scrolls up, negative scrolls down (one notch "
        "is 120)."
    );
    properties["key"]            = field(
        "string",
        "Key name for `key_press` / `key_down` / `key_up`, e.g. `a`, `enter`, `esc`, `f5`."
    );
    properties["keys"]           = field(
        "array",
        "Key names for `key_combo`, pressed in the given order and released in reverse, e.g. "
        "[\"ctrl\", \"shift\", \"esc\"]; signed characters such as `!` add Shift automatically."
    );
    properties["keys"]["items"]  = utilxx_base::Json{{"type", "string"}};
    properties["text"]           = field(
        "string",
        "Text for `key_type`; full Unicode, newlines, tabs and emojis are supported."
    );
    properties["button"]         = field(
        "string",
        "Mouse button for `mouse_click`, `mouse_double_click` and `mouse_drag`: `left` "
        "(default), `right` or `middle`."
    );
    properties["button"]["enum"] = utilxx_base::Json::array({"left", "right", "middle"});
    properties["ms"]             = field(
        "integer",
        "Wait time for `wait` in milliseconds (default 100, capped at 30000)."
    );
    properties["durationMs"]     = field(
        "integer",
        "Drag duration for `mouse_drag` in milliseconds (default 200)."
    );

    utilxx_base::Json item = utilxx_base::Json::object();
    item["type"]           = "object";
    item["required"]       = utilxx_base::Json::array({"action"});
    item["properties"]     = std::move(properties);

    utilxx_base::Json commands = field(
        "array",
        "Commands to run sequentially in order; execution stops at the first failed command."
    );
    commands["items"]          = std::move(item);

    utilxx_base::Json schema = field(
        "object",
        "Arguments of `agentxx_ui_control_keyboard_mouse`."
    );
    schema["required"]                  = utilxx_base::Json::array({"commands"});
    schema["properties"]                = utilxx_base::Json::object();
    schema["properties"]["commands"]    = std::move(commands);
    schema["properties"]["interval_ms"] = field(
        "integer",
        "Delay between commands in milliseconds (default 50; 0 disables the delay)."
    );
    return schema.dump();
}

} // namespace agentxx_computer_use_plugin

using namespace agentxx_computer_use_plugin;

struct ComputerUsePluginCtx : public agentxx::plugin::PluginBase {};

/// ==================== 生命周期 (create 只构造, start 进程级, mount 注册, stop 撤销) ====================

static void computerUseAgentStart( 
    ComputerUsePluginCtx&         ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    // 本插件没有进程级工作 (无连接/线程/定时器)
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    (void)ctx;
    return;
}

/// 挂载事务 (**协程形态**): 先取主程序里的工具提示词, 再注册鼠标/键盘工具
static asio::awaitable<void>
    computerUseAgentSetup(ComputerUsePluginCtx& ctx, agentxx::plugin::AgentRef ref) {
    auto        p      = co_await agentxx::plugin::toolPromptOfAsync(ctx, "agentxx_ui_control_keyboard_mouse");
    std::string depict = p.depict.empty() ? kUiControlDefaultDepict : p.depict;

    co_await agentxx::plugin::toolAsync(
        ctx,
        ref,
        "agentxx_ui_control_keyboard_mouse",
        depict,
        makeUiControlSchema(),
        agentxx::plugin::onWorkerAsync([](ComputerUsePluginCtx&, std::string_view args_json) -> agentxx::plugin::ToolResult {
            agentxx::plugin::ArgReader reader(args_json);
            if (reader.hasParseError()) {
                throw std::runtime_error("invalid args json");
            }
            return uiControlExecute(reader.raw());
        })
    );
    co_return;
}

static void* computerUseAgentMount(
    ComputerUsePluginCtx&              ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    err
) {
    if (!notify) {
        agentxx::plugin::PluginString::set(ctx.host, err, "computer_use mount: notify required");
        return nullptr;
    }
    if (!ctx.iface.tools || !ctx.iface.tools->register_tool) {
        agentxx::plugin::PluginString::set(ctx.host, err, "tools iface unavailable");
        return nullptr;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        agentxx::plugin::PluginString::set(
            ctx.host,
            err,
            "computer_use mount: host has no pluginxx.tasks (spawn unavailable)"
        );
        return nullptr;
    }
    auto later = agentxx::plugin::finishLater(notify);
    // 工具提示词读取与工具注册逐条“提交 + co_await”, 全部生效后再放行挂载
    const agentxx::plugin::AgentRef agentRef(*spec);
    ctx.spawn(
        [later, agentRef](ComputerUsePluginCtx& c, agentxx::plugin::OpCtl&) -> asio::awaitable<void> {
            try {
                co_await computerUseAgentSetup(c, agentRef);
                later.ok();
            } catch (const std::exception& e) {
                later.failed(e.what());
            }
            co_return;
        }
    );
    return later.provider();
}

static void computerUseAgentUnmount( 
    ComputerUsePluginCtx&,
    void*,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

/// stop: 本插件不持有自管线程/定时器, 只上报完成 (主程序负责撤销注册)
static void computerUseAgentStop(
    ComputerUsePluginCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

AGENTXX_AGENT_PLUGIN_EXPORT(
    ComputerUsePluginCtx,
    "agentxx_computer_use",
    "1.0.0",
    "Computer control on Windows: mouse, keyboard, and scroll input (SendInput based)",
    computerUseAgentStart,
    computerUseAgentStop,
    computerUseAgentMount,
    computerUseAgentUnmount
);
