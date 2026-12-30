///
/// 覆盖点:
/// - `/info`: 固定字段、`process.name` 由路径末段得出、空 commit 仍在、repo/docs 是绝对地址
/// - `makeInfoInputs`: 版本与端口来自身份, 各形态的 endpoints 都含 `/agent`
/// - `/help`: 主题目录、每个主题都能生成文本、未知主题返回空、`all` 含全部小节
/// - `commands` 主题的行数与命令表一致; `mcp` 主题只列能经 MCP 调用的命令
/// - `/cli` 自描述: 固定字段、命令条数、`endpoints` 与 `errorCodes` 非空
#include "agentxx-test/core/test_control_info.h"

#include "agentxx/control/cli_description.h"
#include "agentxx/control/command.h"
#include "agentxx/control/command_registry.h"
#include "agentxx/control/help_text.h"
#include "agentxx/control/info.h"
#include "asio/awaitable.hpp"
#include "utilxx_base/json.h"
#include <string>

namespace {
int g_ci_passed = 0;
int g_ci_failed = 0;
} // namespace

#define XX_TEST_PASSED g_ci_passed
#define XX_TEST_FAILED g_ci_failed

namespace agentxx {
namespace test {

namespace {

control::CommandSpec
    makeSpec(std::string name, std::string summary, control::CommandSafety safety) {
    control::CommandSpec spec;
    spec.name    = std::move(name);
    spec.summary = std::move(summary);
    spec.safety  = safety;
    spec.faces   = control::CommandFace::BuiltinDefault
                 | control::CommandFace::Ffi
                 | control::CommandFace::Plugin;
    spec.handler = [](control::CommandCall&) -> asio::awaitable<control::CommandOutcome> {
        co_return control::CommandOutcome::success(utilxx_base::Json::object());
    };
    return spec;
}

control::InfoInputs sampleInputs() {
    control::InfoInputs inputs;
    inputs.version     = "2026.1011.0";
    inputs.commit      = "2fd514a5";
    inputs.exePath     = "D:/build/exec/agentxx.exe";
    inputs.pid         = 4242;
    inputs.deviceId    = "dev-1";
    inputs.deviceName  = "HOST";
    inputs.displayName = "HOST";
    inputs.platform    = "windows";
    inputs.runtimeId   = "ax-1234abcd";
    inputs.mode        = "server";
    inputs.startedAtMs = 1796308339595;
    inputs.port        = 7811;
    inputs.endpoints   = {"/active", "/info", "/help"};
    return inputs;
}

} // namespace

TestResult testControlInfo() {
    g_ci_passed = 0;
    g_ci_failed = 0;

    // ---- 可执行文件名 ----
    {
        XX_TEST_EXPECT_EQ(
            control::executableName("D:/build/exec/agentxx.exe"),
            std::string{"agentxx.exe"}
        );
        XX_TEST_EXPECT_EQ(
            control::executableName("C:\\tools\\agentxx.exe"),
            std::string{"agentxx.exe"}
        );
        XX_TEST_EXPECT_EQ(control::executableName("/usr/bin/agentxx"), std::string{"agentxx"});
        XX_TEST_EXPECT_EQ(control::executableName("agentxx"), std::string{"agentxx"});
    }

    // ---- /info 字段 ----
    {
        const auto info = control::buildInfoJson(sampleInputs());
        XX_TEST_EXPECT_TRUE(info.is_object());
        XX_TEST_EXPECT_EQ(info.value("app", std::string{}), std::string{"agentxx"});
        XX_TEST_EXPECT_EQ(info.value("version", std::string{}), std::string{"2026.1011.0"});
        XX_TEST_EXPECT_EQ(info.value("commit", std::string{}), std::string{"2fd514a5"});
        XX_TEST_EXPECT_EQ(info.value("appType", 0), 3);
        XX_TEST_EXPECT_TRUE(info.value("repo", std::string{}).starts_with("https://"));
        XX_TEST_EXPECT_TRUE(info.value("docs", std::string{}).starts_with("https://"));

        const auto process = info.value("process", utilxx_base::Json::object());
        XX_TEST_EXPECT_EQ(process.value("name", std::string{}), std::string{"agentxx.exe"});
        XX_TEST_EXPECT_EQ(
            process.value("path", std::string{}),
            std::string{"D:/build/exec/agentxx.exe"}
        );
        XX_TEST_EXPECT_EQ(process.value("pid", 0), 4242);

        const auto device = info.value("device", utilxx_base::Json::object());
        XX_TEST_EXPECT_EQ(device.value("id", std::string{}), std::string{"dev-1"});
        XX_TEST_EXPECT_EQ(device.value("displayName", std::string{}), std::string{"HOST"});

        const auto runtime = info.value("runtime", utilxx_base::Json::object());
        XX_TEST_EXPECT_EQ(runtime.value("id", std::string{}), std::string{"ax-1234abcd"});
        XX_TEST_EXPECT_EQ(runtime.value("mode", std::string{}), std::string{"server"});

        XX_TEST_EXPECT_EQ(info.value("port", 0), 7811);
        XX_TEST_EXPECT_EQ(
            info.value("endpoints", utilxx_base::Json::array()).size(),
            size_t{3}
        );
        XX_TEST_EXPECT_EQ(info.value("help", std::string{}), std::string{"/help"});

        // 没有 git 时 commit 是空串, 但字段还在
        auto noCommit        = sampleInputs();
        noCommit.commit      = "";
        const auto infoNoGit = control::buildInfoJson(noCommit);
        XX_TEST_EXPECT_TRUE(infoNoGit.contains("commit"));
        XX_TEST_EXPECT_EQ(infoNoGit.value("commit", std::string{"x"}), std::string{});
    }

    // ---- 公开部分与 /active 外部协议字段 ----
    {
        auto sample         = sampleInputs();
        sample.capabilities = {"agent", "sessions"};
        const auto pub      = control::buildPublicInfoJson(sample);
        XX_TEST_EXPECT_FALSE(pub.contains("process"));
        XX_TEST_EXPECT_EQ(pub.value("version", std::string{}), std::string{"2026.1011.0"});
        XX_TEST_EXPECT_EQ(pub.value("port", 0), 7811);
        XX_TEST_EXPECT_EQ(
            pub.value("runtime", utilxx_base::Json::object()).value("id", std::string{}),
            std::string{"ax-1234abcd"}
        );

        const auto active = control::buildActiveJson(sample);
        XX_TEST_EXPECT_EQ(active.value("code", 0), 2000);
        XX_TEST_EXPECT_EQ(active.value("tip", std::string{"?"}), std::string{});
        const auto data = active.value("data", utilxx_base::Json::object());
        XX_TEST_EXPECT_EQ(data.value("clientId", std::string{}), std::string{"ax-1234abcd"});
        XX_TEST_EXPECT_EQ(data.value("appType", 0), 3);
        XX_TEST_EXPECT_EQ(data.value("uid", 0), -1);
        XX_TEST_EXPECT_EQ(data.value("lanServerType", 0), 2);
        XX_TEST_EXPECT_EQ(data.value("acceptRemoteCtrl", 0), 2);
        XX_TEST_EXPECT_EQ(data.value("app", std::string{}), std::string{"agentxx"});
        XX_TEST_EXPECT_EQ(data.value("appVersion", std::string{}), std::string{"2026.1011.0"});
        XX_TEST_EXPECT_EQ(data.value("name", std::string{}), std::string{"HOST"});
        XX_TEST_EXPECT_EQ(data.value("deviceId", std::string{}), std::string{"dev-1"});
        XX_TEST_EXPECT_EQ(data.value("mode", std::string{}), std::string{"server"});
        XX_TEST_EXPECT_EQ(
            data.value("capabilities", utilxx_base::Json::array()).size(),
            size_t{2}
        );
    }

    // ---- 从身份组装: 各形态的 endpoints 都含 /agent ----
    {
        control::RuntimeIdentity identity;
        identity.runtimeId       = "ax-1";
        identity.appVersion      = "1.2.3";
        identity.controlProtocol = 1;
        identity.pid             = 7;
        identity.deviceId        = "d";
        identity.displayName     = "HOST";
        identity.platform        = "windows";
        identity.startedAtMs     = 10;
        identity.capabilities    = {"agent", "events"};

        const auto server = control::makeInfoInputs(identity, 8000, "/x/agentxx", "server");
        XX_TEST_EXPECT_EQ(server.version, std::string{"1.2.3"});
        XX_TEST_EXPECT_EQ(server.port, 8000);
        XX_TEST_EXPECT_EQ(server.exePath, std::string{"/x/agentxx"});
        XX_TEST_EXPECT_EQ(server.capabilities.size(), size_t{2});
        bool hasAgent = false;
        for (const auto& path : server.endpoints) {
            hasAgent = hasAgent || path == "/agent";
        }
        XX_TEST_EXPECT_TRUE(hasAgent);

        const auto tui = control::makeInfoInputs(identity, 0, "/x/agentxx", "tui");
        bool       tuiHasAgent = false;
        for (const auto& path : tui.endpoints) {
            tuiHasAgent = tuiHasAgent || path == "/agent";
        }
        XX_TEST_EXPECT_TRUE(tuiHasAgent);
    }

    // ---- /help 主题 ----
    {
        const auto topics = control::helpTopics();
        XX_TEST_EXPECT_EQ(topics.size(), size_t{6});
        for (const auto topic : topics) {
            XX_TEST_EXPECT_TRUE(control::isHelpTopic(topic));
        }
        XX_TEST_EXPECT_TRUE(control::isHelpTopic("all"));
        XX_TEST_EXPECT_TRUE(!control::isHelpTopic("nope"));

        control::CommandRegistry registry;
        XX_TEST_EXPECT_TRUE(registry.add(makeSpec(
            "session.list",
            "会话列表",
            control::CommandSafety::RemoteSafe
        )));
        XX_TEST_EXPECT_TRUE(registry.add(makeSpec(
            "app.log",
            "日志尾部",
            control::CommandSafety::Local
        )));

        control::HelpInputs inputs;
        inputs.info     = sampleInputs();
        inputs.commands = &registry;

        const auto overview = control::helpOverview(inputs);
        XX_TEST_EXPECT_TRUE(overview.find("agentxx") != std::string::npos);
        XX_TEST_EXPECT_TRUE(overview.find("2026.1011.0") != std::string::npos);
        XX_TEST_EXPECT_TRUE(overview.find("http") != std::string::npos);
        XX_TEST_EXPECT_TRUE(overview.find("cli") != std::string::npos);
        XX_TEST_EXPECT_TRUE(overview.find("commands") != std::string::npos);
        XX_TEST_EXPECT_TRUE(overview.find("/info") != std::string::npos);
        // 目录页要把人往 HTTP 那一节引, 不要把 /cli 接口的细节重复一遍
        XX_TEST_EXPECT_TRUE(overview.find("topic=http") != std::string::npos);

        // 每个主题都能生成非空文本
        for (const auto topic : control::helpTopics()) {
            const auto text = control::helpTopic(inputs, topic);
            XX_TEST_EXPECT_TRUE(!text.empty());
        }
        XX_TEST_EXPECT_EQ(control::helpTopic(inputs, "nope"), std::string{});

        const auto all = control::helpTopic(inputs, "all");
        for (const auto topic : control::helpTopics()) {
            XX_TEST_EXPECT_TRUE(all.find(std::string{topic}) != std::string::npos);
        }

        // commands: 命令表里每条都出现
        const auto commands = control::helpTopic(inputs, "commands");
        XX_TEST_EXPECT_TRUE(commands.find("session.list") != std::string::npos);
        XX_TEST_EXPECT_TRUE(commands.find("app.log") != std::string::npos);
        XX_TEST_EXPECT_TRUE(commands.find("remote_safe") != std::string::npos);
        XX_TEST_EXPECT_TRUE(commands.find("local") != std::string::npos);

        // http: 路由与凭据, 并带 /cli 接口那一节
        const auto http = control::helpTopic(inputs, "http");
        XX_TEST_EXPECT_TRUE(http.find("/cli/ping") != std::string::npos);
        XX_TEST_EXPECT_TRUE(http.find("HTTP /cli 接口") != std::string::npos);
        XX_TEST_EXPECT_TRUE(http.find("unknown_cmd") != std::string::npos);
        XX_TEST_EXPECT_TRUE(http.find("topic=cli") != std::string::npos);

        // cli: 命令行程序的子命令与退出码, 并指向 http 那一节
        const auto cli = control::helpTopic(inputs, "cli");
        XX_TEST_EXPECT_TRUE(cli.find("agentxx cli") != std::string::npos);
        XX_TEST_EXPECT_TRUE(cli.find("退出码") != std::string::npos);
        XX_TEST_EXPECT_TRUE(cli.find("topic=http") != std::string::npos);

        // info: 两个身份接口的字段
        const auto infoTopic = control::helpTopic(inputs, "info");
        XX_TEST_EXPECT_TRUE(infoTopic.find("/active") != std::string::npos);
        XX_TEST_EXPECT_TRUE(infoTopic.find("endpoints") != std::string::npos);

        // mcp: 只有 remote_safe 且带 mcp 出口的出工具
        const auto mcp = control::helpTopic(inputs, "mcp");
        XX_TEST_EXPECT_TRUE(mcp.find("agentxx_session_list") != std::string::npos);
        XX_TEST_EXPECT_TRUE(mcp.find("agentxx_app_log") == std::string::npos);

        // 没有命令表时也不能崩
        control::HelpInputs empty;
        empty.info = sampleInputs();
        XX_TEST_EXPECT_TRUE(!control::helpTopic(empty, "commands").empty());
        XX_TEST_EXPECT_TRUE(!control::helpTopic(empty, "mcp").empty());
    }

    // ---- /cli 自描述 ----
    {
        control::CommandRegistry registry;
        XX_TEST_EXPECT_TRUE(registry.add(makeSpec(
            "app.ping",
            "存活",
            control::CommandSafety::RemoteSafe
        )));
        XX_TEST_EXPECT_TRUE(registry.add(makeSpec(
            "app.log",
            "日志尾部",
            control::CommandSafety::Local
        )));

        control::CliDescriptionInputs inputs;
        inputs.appVersion = "2026.1011.0";
        inputs.runtimeId  = "ax-1234abcd";
        inputs.ready      = true;
        inputs.port       = 7811;

        const auto desc = control::buildCliDescription(inputs, registry);
        XX_TEST_EXPECT_TRUE(desc.is_object());
        XX_TEST_EXPECT_EQ(desc.value("ok", false), true);
        XX_TEST_EXPECT_EQ(desc.value("app", std::string{}), std::string{"agentxx"});
        XX_TEST_EXPECT_EQ(desc.value("appVersion", std::string{}), std::string{"2026.1011.0"});
        XX_TEST_EXPECT_EQ(desc.value("runtimeId", std::string{}), std::string{"ax-1234abcd"});
        XX_TEST_EXPECT_EQ(desc.value("controlProtocol", 0), 1);
        XX_TEST_EXPECT_EQ(desc.value("ready", false), true);
        XX_TEST_EXPECT_EQ(desc.value("port", 0), 7811);
        XX_TEST_EXPECT_EQ(desc.value("commandCount", 0), 2);
        XX_TEST_EXPECT_EQ(
            desc.value("commands", utilxx_base::Json::array()).size(),
            size_t{2}
        );
        // 自描述里要指出人读的细节在哪一节
        XX_TEST_EXPECT_TRUE(desc.value("help", std::string{}).starts_with("/help"));

        const auto endpoints = desc.value("endpoints", utilxx_base::Json::object());
        XX_TEST_EXPECT_EQ(endpoints.value("ping", std::string{}), std::string{"/cli/ping"});
        XX_TEST_EXPECT_EQ(endpoints.value("list", std::string{}), std::string{"/cli/list"});
        XX_TEST_EXPECT_EQ(endpoints.value("stream", std::string{}), std::string{"/cli/stream"});
        XX_TEST_EXPECT_EQ(endpoints.value("mcp", std::string{}), std::string{"/mcp"});
        XX_TEST_EXPECT_EQ(endpoints.value("help", std::string{}), std::string{"/help"});

        // 三种请求体各一条
        XX_TEST_EXPECT_EQ(
            desc.value("requests", utilxx_base::Json::array()).size(),
            size_t{3}
        );
        XX_TEST_EXPECT_TRUE(desc.value("errorCodes", utilxx_base::Json::array()).size() >= 10);

        // 没有命令时字段照样在, 条数为 0
        control::CommandRegistry emptyRegistry;
        const auto              emptyDesc = control::buildCliDescription(inputs, emptyRegistry);
        XX_TEST_EXPECT_EQ(emptyDesc.value("commandCount", -1), 0);
        XX_TEST_EXPECT_EQ(
            emptyDesc.value("commands", utilxx_base::Json::array()).size(),
            size_t{0}
        );
    }

    return TestResult{g_ci_passed, g_ci_failed};
}

} // namespace test
} // namespace agentxx
