/// MCP 命令桥 (`agentxx/control/mcp_bridge.h`)
///
/// 覆盖点:
/// - 命令名 → 工具名: 点变下划线, 统一前缀
/// - 工具名 → 命令名: 按命令表反查 (命令名自身带下划线时不误配)
/// - `tools/list` 只列出声明了 `mcp` 出口、且能经 MCP 调用的命令, 并带上参数结构
/// - 通用入口 `agentxx_command` 的目标检查: 未知命令、无 mcp 出口、只接受本机来源都拒绝
#include "agentxx-test/core/test_control_mcp.h"

#include "agentxx/control/command.h"
#include "agentxx/control/command_registry.h"
#include "agentxx/control/mcp_bridge.h"
#include "asio/awaitable.hpp"

namespace {
int g_cm_passed = 0;
int g_cm_failed = 0;
} // namespace

#define XX_TEST_PASSED g_cm_passed
#define XX_TEST_FAILED g_cm_failed

namespace agentxx {
namespace test {

namespace {

/// 一条只用于登记的命令 (处理函数直接回成功, 不会被调用)
control::CommandSpec makeSpec(
    std::string                name,
    std::string                summary,
    uint32_t                   faces,
    std::vector<control::CommandParam> params = {}
) {
    control::CommandSpec spec;
    spec.name    = std::move(name);
    spec.summary = std::move(summary);
    spec.faces   = faces;
    spec.params  = std::move(params);
    spec.handler = [](control::CommandCall&) -> asio::awaitable<control::CommandOutcome> {
        co_return control::CommandOutcome::success(utilxx_base::Json::object());
    };
    return spec;
}

} // namespace

TestResult testControlMcp() {
    g_cm_passed = 0;
    g_cm_failed = 0;

    // ---- 工具名映射 ----
    {
        using control::McpBridge;
        XX_TEST_EXPECT_EQ(McpBridge::toolNameOf("session.list"), std::string{"agentxx_session_list"});
        XX_TEST_EXPECT_EQ(
            McpBridge::toolNameOf("input.queue.run_next"),
            std::string{"agentxx_input_queue_run_next"}
        );
        XX_TEST_EXPECT_EQ(McpBridge::toolNameOf("ping"), std::string{"agentxx_ping"});
    }

    // ---- 命令表: 按出口过滤 + 反查 ----
    {
        control::CommandRegistry registry;
        XX_TEST_EXPECT_TRUE(registry.add(makeSpec(
            "session.list",
            "会话列表",
            control::CommandFace::BuiltinDefault,
            {control::CommandParam{"limit", "integer", false, "最多返回多少条"}}
        )));
        // 只有 HTTP 出口: 不应出现在 MCP 工具清单里
        XX_TEST_EXPECT_TRUE(registry.add(makeSpec(
            "ui.switch_session",
            "让本机界面切到指定会话",
            control::CommandFace::Http
        )));
        // 名字自带下划线: 反查必须按表比对, 不能靠字符串反向解析
        XX_TEST_EXPECT_TRUE(registry.add(makeSpec(
            "input.queue.run_next",
            "打断当前轮次并立即执行队首",
            control::CommandFace::BuiltinDefault
        )));
        // 只允许本机来源的命令: 有 mcp 出口也不出工具 (MCP 里不能调 local 命令)
        auto respondSpec = makeSpec("interrupt.respond", "回答询问", control::CommandFace::BuiltinDefault);
        respondSpec.safety = control::CommandSafety::Local;
        XX_TEST_EXPECT_TRUE(registry.add(std::move(respondSpec)));
        // 只允许本机来源的命令: 同样不暴露
        auto localSpec = makeSpec("app.log", "日志尾部", control::CommandFace::BuiltinDefault);
        localSpec.safety = control::CommandSafety::Local;
        XX_TEST_EXPECT_TRUE(registry.add(std::move(localSpec)));
        // 插件命令默认只能经通用入口调
        auto pluginSpec = makeSpec(
            "plugin.demo.echo",
            "插件命令",
            control::CommandFace::BuiltinDefault | control::CommandFace::Plugin
        );
        pluginSpec.source  = "plugin.demo";
        pluginSpec.mcpTool = false;
        XX_TEST_EXPECT_TRUE(registry.add(std::move(pluginSpec)));
        // 插件声明了 mcp_tool 之后才单独出工具
        auto pluginToolSpec = makeSpec(
            "plugin.demo.ping",
            "插件命令 (出工具)",
            control::CommandFace::BuiltinDefault | control::CommandFace::Plugin
        );
        pluginToolSpec.source  = "plugin.demo";
        pluginToolSpec.mcpTool = true;
        XX_TEST_EXPECT_TRUE(registry.add(std::move(pluginToolSpec)));

        const auto tools = control::McpBridge::listTools(registry);
        XX_TEST_EXPECT_TRUE(tools.is_object());
        const auto list = tools.value("tools", utilxx_base::Json::array());
        // 通用入口 + session.list + input.queue.run_next + plugin.demo.ping
        XX_TEST_EXPECT_EQ(list.size(), size_t{4});

        bool hasSessionList = false;
        bool hasRunNext     = false;
        bool hasGeneric     = false;
        bool hasPluginTool  = false;
        for (const auto& tool : list) {
            const auto name = tool.value("name", std::string{});
            if (name == control::kGenericToolName) {
                hasGeneric            = true;
                const auto schema     = tool.value("inputSchema", utilxx_base::Json::object());
                const auto properties = schema.value("properties", utilxx_base::Json::object());
                XX_TEST_EXPECT_TRUE(properties.contains("command"));
                XX_TEST_EXPECT_TRUE(properties.contains("args"));
            }
            if (name == "agentxx_session_list") {
                hasSessionList = true;
                // 标题保留命令名, 描述取命令说明, 参数结构原样给出
                XX_TEST_EXPECT_EQ(tool.value("title", std::string{}), std::string{"session.list"});
                XX_TEST_EXPECT_EQ(tool.value("description", std::string{}), std::string{"会话列表"});
                const auto schema = tool.value("inputSchema", utilxx_base::Json::object());
                XX_TEST_EXPECT_EQ(schema.value("type", std::string{}), std::string{"object"});
                const auto properties = schema.value("properties", utilxx_base::Json::object());
                XX_TEST_EXPECT_TRUE(properties.contains("limit"));
            }
            if (name == "agentxx_input_queue_run_next") {
                hasRunNext = true;
            }
            if (name == "agentxx_plugin_demo_ping") {
                hasPluginTool = true;
            }
            XX_TEST_EXPECT_TRUE(name != "agentxx_ui_switch_session");
            XX_TEST_EXPECT_TRUE(name != "agentxx_interrupt_respond");
            XX_TEST_EXPECT_TRUE(name != "agentxx_app_log");
            XX_TEST_EXPECT_TRUE(name != "agentxx_plugin_demo_echo");
        }
        XX_TEST_EXPECT_TRUE(hasSessionList);
        XX_TEST_EXPECT_TRUE(hasRunNext);
        XX_TEST_EXPECT_TRUE(hasGeneric);
        XX_TEST_EXPECT_TRUE(hasPluginTool);

        // 通用入口的目标检查
        XX_TEST_EXPECT_TRUE(control::McpBridge::checkGenericTarget(registry, "session.list").empty());
        XX_TEST_EXPECT_TRUE(
            control::McpBridge::checkGenericTarget(registry, "plugin.demo.echo").empty()
        );
        XX_TEST_EXPECT_TRUE(
            control::McpBridge::checkGenericTarget(registry, "plugin.demo.ping").empty()
        );
        XX_TEST_EXPECT_TRUE(!control::McpBridge::checkGenericTarget(registry, "app.log").empty());
        XX_TEST_EXPECT_TRUE(
            !control::McpBridge::checkGenericTarget(registry, "interrupt.respond").empty()
        );
        XX_TEST_EXPECT_TRUE(!control::McpBridge::checkGenericTarget(registry, "nope.nope").empty());

        // 反查
        XX_TEST_EXPECT_EQ(
            control::McpBridge::commandOf(registry, "agentxx_input_queue_run_next"),
            std::string{"input.queue.run_next"}
        );
        XX_TEST_EXPECT_EQ(
            control::McpBridge::commandOf(registry, "agentxx_session_list"),
            std::string{"session.list"}
        );
        XX_TEST_EXPECT_EQ(
            control::McpBridge::commandOf(registry, "agentxx_nope"),
            std::string{}
        );
        // 命令名本身 (没加前缀) 不算工具名
        XX_TEST_EXPECT_EQ(
            control::McpBridge::commandOf(registry, "session.list"),
            std::string{}
        );
    }

    // ---- 错误应答结构 ----
    {
        const auto reply = control::McpBridge::errorResponse(
            utilxx_base::Json{},
            -32601,
            "未实现的方法"
        );
        XX_TEST_EXPECT_EQ(reply.value("jsonrpc", std::string{}), std::string{"2.0"});
        XX_TEST_EXPECT_TRUE(reply.contains("error"));
        XX_TEST_EXPECT_EQ(
            reply["error"].value("code", 0),
            -32601
        );
    }

    return TestResult{g_cm_passed, g_cm_failed};
}

} // namespace test
} // namespace agentxx
