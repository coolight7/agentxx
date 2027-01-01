/// 控制面命令直连测试: 命令实现直接调用 host 端点与会话运行时, 不经连接
///
/// 覆盖:
/// - app.ping / app.commands / agent.list / tool.list / event.read / 未知命令与缺参
/// - session.new / current / select / context / stats, 会话库开启后的 list / rename
/// - input.send 等本轮结束取回助手正文; 不等待时的队列查看 / 删除 / 清空 / 取消
/// - permission.* / interrupt.* / async.*
/// - model.list / select / add / remove (写临时数据目录)
/// - 事件流订阅者收到经 host 端点观察者转来的轮次结果
#include "agentxx-test/core/test_control_commands.h"

#include "agentxx-test/fixtures/fake_provider.h"
#include "agentxx-test/fixtures/endpoint_fixture.h"
#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/config_writer.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/model_registry.h"
#include "agentxx/control/command.h"
#include "agentxx/control/constants.h"
#include "agentxx/control/control_auth.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/control/control_stream.h"
#include "agentxx/control/device_table.h"
#include "agentxx/control/json_util.h"
#include "agentxx/control/peer_store.h"
#include "agentxx/plugin/plugin_command_port.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/plugin_mount.h"
#include "agentxx/util/settings_db.h"
#include "asio/awaitable.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/this_coro.hpp"
#include "fmt/format.h"
#include "utilxx/http_server.h"
#include "utilxx_base/json.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_cc_passed = 0;
int g_cc_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_cc_passed
#define XX_TEST_FAILED g_cc_failed

namespace agentxx {
namespace test {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kModelName = "ctrl-test-model";

/// 生成唯一临时目录 (模型配置与会话库写入这里)
std::string makeTempDir() {
    auto dir = fs::temp_directory_path()
               / fmt::format(
                   "agentxx_control_cmd_test_{}",
                   std::chrono::steady_clock::now().time_since_epoch().count()
               );
    fs::create_directories(dir);
    return dir.string();
}

std::string readWholeFile(const fs::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
}

/// 测试夹具: BaseAgent + 假 provider + host 端点 + 控制面 (不监听 HTTP)
struct ControlFixture {
    std::shared_ptr<agentxx::agent::BaseAgent>      agent;
    std::shared_ptr<agentxx::test::EndpointFixture> endpoint;
    std::shared_ptr<agentxx::control::ControlPlane> plane;
    std::shared_ptr<agentxx::test::FakeProvider>    provider;
    std::string                                     dataDir;
};

/// 关闭控制面与端点并按逆序释放 (数据目录含打开过的文件时先放对象再删目录)
void dropFixture(std::shared_ptr<ControlFixture>& fx) {
    if (!fx) {
        return;
    }
    if (fx->plane) {
        fx->plane->stop();
    }
    fx->plane.reset();
    if (fx->endpoint) {
        fx->endpoint->close();
    }
    fx->endpoint.reset();
    fx->provider.reset();
    fx->agent.reset();
    if (!fx->dataDir.empty()) {
        std::error_code ec;
        for (int attempt = 0; attempt < 20; ++attempt) {
            fs::remove_all(fx->dataDir, ec);
            if (!ec) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
    }
    fx.reset();
}

/// 建夹具: `withStore` 为真时给临时数据目录并开启会话库与模型配置文件
asio::awaitable<std::shared_ptr<ControlFixture>> makeFixture(bool withStore) {
    auto fx = std::make_shared<ControlFixture>();
    if (withStore) {
        fx->dataDir = makeTempDir();
    }
    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = "http://127.0.0.1:1";
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = std::string{kModelName};
    cfg->prompt.systemPrompt = "You are a helpful assistant.";
    cfg->llmMaxRetry         = 0;
    if (withStore) {
        cfg->dataDir            = fx->dataDir;
        cfg->enableSessionStore = true;
    }
    agentxx::agent::ModelConfig entry = cfg->model;
    entry.name                        = std::string{kModelName};
    cfg->availableModels[std::string{kModelName}] = entry;

    fx->agent = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    co_await fx->agent->init();
    fx->provider = std::make_shared<agentxx::test::FakeProvider>();
    agentxx::test::FakeProvider::inject(*fx->agent, kModelName, fx->provider);
    fx->endpoint = agentxx::test::EndpointFixture::create(fx->agent);

    agentxx::control::ControlPlane::Config planeCfg;
    planeCfg.mode            = "tui";
    planeCfg.enableHttp      = false;
    planeCfg.enableDiscovery = false;
    planeCfg.enableScheme    = false;
    planeCfg.dataDir         = fx->dataDir;
    fx->plane = agentxx::control::ControlPlane::create(fx->endpoint->host(), planeCfg);
    fx->plane->start();
    co_return fx;
}

/// 在 agent io 线程上跑一条命令: 用例协程靠推进 agent io_context 等它结束
asio::awaitable<agentxx::control::CommandOutcome> runControlCommandOn(
    const std::shared_ptr<ControlFixture>& fx,
    std::string                            name,
    utilxx_base::Json                      args,
    std::string                            sessionId
) {
    struct State {
        std::optional<agentxx::control::CommandOutcome> outcome;
        std::atomic<bool>                              done{false};
    };
    auto state = std::make_shared<State>();
    auto plane = fx->plane;
    asio::co_spawn(
        fx->agent->ioCtx->get_executor(),
        [plane,
         name      = std::move(name),
         args      = std::move(args),
         sessionId = std::move(sessionId),
         state]() -> asio::awaitable<void> {
            try {
                agentxx::control::CommandCall call;
                call.face      = agentxx::control::CommandFace::Http;
                call.fromLocal = true;
                call.source    = "local";
                call.sessionId = sessionId;
                call.args      = args;
                state->outcome = co_await plane->runCommand(name, std::move(call));
            } catch (const std::exception& e) {
                state->outcome = agentxx::control::CommandOutcome::failure(
                    agentxx::control::CommandError::Internal,
                    e.what()
                );
            }
            state->done.store(true, std::memory_order_release);
        },
        asio::detached
    );
    const bool done = co_await fx->endpoint->waitUntil(
        [state]() {
            return state->done.load(std::memory_order_acquire);
        },
        20000
    );
    if (!done || !state->outcome.has_value()) {
        co_return agentxx::control::CommandOutcome::failure(
            agentxx::control::CommandError::Timeout,
            "control command did not finish in time"
        );
    }
    co_return std::move(*state->outcome);
}

asio::awaitable<agentxx::control::CommandOutcome> runControlCommand(
    const std::shared_ptr<ControlFixture>& fx,
    std::string                            name,
    utilxx_base::Json                      args      = utilxx_base::Json::object(),
    std::string                            sessionId = {}
) {
    co_return co_await runControlCommandOn(
        fx,
        std::move(name),
        std::move(args),
        std::move(sessionId)
    );
}

// ---------------------------------------------------------------------------
// app.* / agent.list / tool.list / event.read
// ---------------------------------------------------------------------------
asio::awaitable<void> testBasicCommands() {
    auto fx = co_await makeFixture(false);

    auto ping = co_await runControlCommand(fx, "app.ping");
    XX_TEST_EXPECT_TRUE(ping.ok);
    XX_TEST_EXPECT_TRUE(ping.data.value("ready", false));
    XX_TEST_EXPECT_EQ(ping.data.value("sessionCount", -1), 0);
    const auto lan = ping.data.value("lan", utilxx_base::Json::object());
    XX_TEST_EXPECT_FALSE(lan.value("advertising", true));
    XX_TEST_EXPECT_FALSE(lan.value("browseAvailable", true));

    auto cmds = co_await runControlCommand(fx, "app.commands");
    XX_TEST_EXPECT_TRUE(cmds.ok);
    bool hasSessionList = false;
    if (cmds.data.contains("commands") && cmds.data["commands"].is_array()) {
        for (const auto& item : cmds.data["commands"]) {
            if (item.is_object() && item.value("name", std::string{}) == "session.list") {
                hasSessionList = true;
            }
        }
    }
    XX_TEST_EXPECT_TRUE(hasSessionList);

    auto agents = co_await runControlCommand(fx, "agent.list");
    XX_TEST_EXPECT_TRUE(agents.ok);
    XX_TEST_EXPECT_EQ(agents.data.value("default", std::string{}), std::string{"root"});
    bool hasRoot = false;
    if (agents.data.contains("agents") && agents.data["agents"].is_array()) {
        for (const auto& item : agents.data["agents"]) {
            if (item.is_object() && item.value("agentId", std::string{}) == "root") {
                hasRoot = true;
                XX_TEST_EXPECT_TRUE(item.value("primary", false));
            }
        }
    }
    XX_TEST_EXPECT_TRUE(hasRoot);

    auto tools = co_await runControlCommand(fx, "tool.list");
    XX_TEST_EXPECT_TRUE(tools.ok);
    XX_TEST_EXPECT_TRUE(tools.data.contains("tools") && tools.data["tools"].is_array());

    auto events = co_await runControlCommand(fx, "event.read");
    XX_TEST_EXPECT_TRUE(events.ok);
    const auto eventList = events.data.value("events", utilxx_base::Json::object());
    XX_TEST_EXPECT_TRUE(eventList.is_object());
    XX_TEST_EXPECT_TRUE(eventList.contains("events") && eventList["events"].is_array());

    // 未知命令与缺必填参数
    auto unknown = co_await runControlCommand(fx, "no.such.command");
    XX_TEST_EXPECT_FALSE(unknown.ok);
    XX_TEST_EXPECT_EQ(unknown.code, std::string{agentxx::control::CommandError::UnknownCmd});

    auto missing
        = co_await runControlCommand(fx, "model.select", utilxx_base::Json::object(), "any-session");
    XX_TEST_EXPECT_FALSE(missing.ok);
    XX_TEST_EXPECT_EQ(missing.code, std::string{agentxx::control::CommandError::InvalidArgs});

    dropFixture(fx);
    co_return;
}

// ---------------------------------------------------------------------------
// session.new / current / select / context / stats 与 input.send
// ---------------------------------------------------------------------------
asio::awaitable<void> testSessionAndInput() {
    auto fx = co_await makeFixture(false);

    auto created = co_await runControlCommand(fx, "session.new");
    XX_TEST_EXPECT_TRUE(created.ok);
    const auto sessionId = created.data.value("id", std::string{});
    XX_TEST_EXPECT_TRUE(sessionId.starts_with("sess-"));
    XX_TEST_EXPECT_EQ(fx->plane->defaultSessionId(), sessionId);

    auto current = co_await runControlCommand(fx, "session.current");
    XX_TEST_EXPECT_TRUE(current.ok);
    XX_TEST_EXPECT_EQ(current.data.value("id", std::string{}), sessionId);
    XX_TEST_EXPECT_EQ(current.data.value("agentId", std::string{}), std::string{"root"});

    // 默认等待本轮结束: 应答里带本轮结果与助手正文 (取自已生成的展示历史)
    fx->provider->pushText("control reply one");
    auto sent = co_await runControlCommand(fx, "input.send", {{"text", "你好"}});
    XX_TEST_EXPECT_TRUE(sent.ok);
    XX_TEST_EXPECT_EQ(sent.data.value("session", std::string{}), sessionId);
    XX_TEST_EXPECT_EQ(sent.data.value("ack", std::string{}), std::string{"started"});
    XX_TEST_EXPECT_EQ(
        sent.data.value("message", std::string{}),
        std::string{"control reply one"}
    );
    const auto turn = sent.data.value("turn", utilxx_base::Json::object());
    XX_TEST_EXPECT_FALSE(turn.value("hasError", true));

    auto context = co_await runControlCommand(fx, "session.context", {}, sessionId);
    XX_TEST_EXPECT_TRUE(context.ok);
    XX_TEST_EXPECT_TRUE(context.data.contains("messages"));
    bool sawAssistant = false;
    if (context.data.contains("messages") && context.data["messages"].is_array()) {
        XX_TEST_EXPECT_GE(context.data["messages"].size(), size_t{2});
        for (const auto& item : context.data["messages"]) {
            if (item.is_object() && item.value("role", std::string{}) == "assistant") {
                sawAssistant = true;
            }
        }
    }
    XX_TEST_EXPECT_TRUE(sawAssistant);

    auto tail = co_await runControlCommand(fx, "session.context", {{"limit", 1}}, sessionId);
    XX_TEST_EXPECT_TRUE(tail.ok);
    XX_TEST_EXPECT_EQ(tail.data["messages"].size(), size_t{1});

    auto stats = co_await runControlCommand(fx, "session.stats", {}, sessionId);
    XX_TEST_EXPECT_TRUE(stats.ok);
    XX_TEST_EXPECT_EQ(stats.data.value("session", std::string{}), sessionId);
    XX_TEST_EXPECT_TRUE(stats.data.contains("available"));

    // 没有选中会话时, 需要会话的命令回 session_not_found
    fx->plane->setDefaultSessionId("");
    auto none = co_await runControlCommand(fx, "session.stats");
    XX_TEST_EXPECT_FALSE(none.ok);
    XX_TEST_EXPECT_EQ(none.code, std::string{agentxx::control::CommandError::SessionNotFound});

    // session.select 切默认会话; 缺 id 拒绝
    auto another         = co_await runControlCommand(fx, "session.new");
    const auto anotherId = another.data.value("id", std::string{});
    XX_TEST_EXPECT_FALSE(anotherId == sessionId);
    auto selected = co_await runControlCommand(fx, "session.select", {{"id", sessionId}});
    XX_TEST_EXPECT_TRUE(selected.ok);
    XX_TEST_EXPECT_EQ(fx->plane->defaultSessionId(), sessionId);
    auto noId = co_await runControlCommand(fx, "session.select");
    XX_TEST_EXPECT_FALSE(noId.ok);
    XX_TEST_EXPECT_EQ(noId.code, std::string{agentxx::control::CommandError::InvalidArgs});

    // 空内容: 命令参数入口放行, 处理函数回 invalid_args
    auto empty = co_await runControlCommand(fx, "input.send", {{"text", ""}}, sessionId);
    XX_TEST_EXPECT_FALSE(empty.ok);
    XX_TEST_EXPECT_EQ(empty.code, std::string{agentxx::control::CommandError::InvalidArgs});

    // 未知投递模式: 会话运行时拒绝, 原因作为错误码透出
    auto badDelivery = co_await runControlCommand(
        fx,
        "input.send",
        {{"text", "hi"}, {"delivery", "bogus"}, {"wait", false}},
        sessionId
    );
    XX_TEST_EXPECT_FALSE(badDelivery.ok);
    XX_TEST_EXPECT_EQ(badDelivery.code, std::string{"bad_delivery"});

    dropFixture(fx);
    co_return;
}

// ---------------------------------------------------------------------------
// 队列: 运行中的轮次后面排队, 查看 / 删除 / 清空 / 取消
// ---------------------------------------------------------------------------
asio::awaitable<void> testQueueAndCancel() {
    auto fx = co_await makeFixture(false);
    auto created = co_await runControlCommand(fx, "session.new");
    const auto sessionId = created.data.value("id", std::string{});
    XX_TEST_EXPECT_TRUE(!sessionId.empty());

    // 第一条输入立即开始 (喂给假 provider 延迟 3 秒, 留出排队与操作的时间)
    fx->provider->pushText("slow reply", 3000);
    fx->provider->pushText("queued reply");
    auto first = co_await runControlCommand(
        fx,
        "input.send",
        {{"text", "first"}, {"wait", false}},
        sessionId
    );
    XX_TEST_EXPECT_TRUE(first.ok);
    XX_TEST_EXPECT_EQ(first.data.value("ack", std::string{}), std::string{"started"});

    auto runtime = fx->endpoint->endpoint()->findSessionRuntime("root", sessionId);
    XX_TEST_EXPECT_TRUE(runtime != nullptr);
    if (!runtime) {
        dropFixture(fx);
        co_return;
    }

    // 等驱动循环真正进入运行状态再发第二条
    const bool running = co_await fx->endpoint->waitUntil(
        [runtime]() {
            return runtime->queueUpdateSnapshot().state == "running";
        },
        8000
    );
    XX_TEST_EXPECT_TRUE(running);

    auto second = co_await runControlCommand(
        fx,
        "input.send",
        {{"text", "second"}, {"wait", false}},
        sessionId
    );
    XX_TEST_EXPECT_TRUE(second.ok);
    XX_TEST_EXPECT_EQ(second.data.value("ack", std::string{}), std::string{"queued"});
    const auto itemId = second.data.value("itemId", std::string{});
    XX_TEST_EXPECT_TRUE(!itemId.empty());

    auto queue = co_await runControlCommand(fx, "input.queue.list", {}, sessionId);
    XX_TEST_EXPECT_TRUE(queue.ok);
    XX_TEST_EXPECT_TRUE(queue.data.value("available", false));
    XX_TEST_EXPECT_EQ(queue.data.value("state", std::string{}), std::string{"running"});
    bool sawItem = false;
    for (const auto& item : queue.data["items"]) {
        if (item.is_object() && item.value("id", std::string{}) == itemId) {
            sawItem = true;
            XX_TEST_EXPECT_EQ(item.value("text", std::string{}), std::string{"second"});
        }
    }
    XX_TEST_EXPECT_TRUE(sawItem);

    // 删除排队项: 成功一次, 同一 id 再删失败
    auto removed
        = co_await runControlCommand(fx, "input.queue.remove", {{"itemId", itemId}}, sessionId);
    XX_TEST_EXPECT_TRUE(removed.ok);
    auto removedAgain
        = co_await runControlCommand(fx, "input.queue.remove", {{"itemId", itemId}}, sessionId);
    XX_TEST_EXPECT_FALSE(removedAgain.ok);
    XX_TEST_EXPECT_EQ(removedAgain.code, std::string{agentxx::control::CommandError::Internal});

    auto missingItem
        = co_await runControlCommand(fx, "input.queue.remove", utilxx_base::Json::object(), sessionId);
    XX_TEST_EXPECT_FALSE(missingItem.ok);
    XX_TEST_EXPECT_EQ(
        missingItem.code,
        std::string{agentxx::control::CommandError::InvalidArgs}
    );

    // 再排一条后清空
    auto third = co_await runControlCommand(
        fx,
        "input.send",
        {{"text", "third"}, {"wait", false}},
        sessionId
    );
    XX_TEST_EXPECT_TRUE(third.ok);
    auto cleared = co_await runControlCommand(fx, "input.queue.clear", {}, sessionId);
    XX_TEST_EXPECT_TRUE(cleared.ok);
    auto afterClear = co_await runControlCommand(fx, "input.queue.list", {}, sessionId);
    XX_TEST_EXPECT_TRUE(afterClear.ok);
    XX_TEST_EXPECT_EQ(afterClear.data["items"].size(), size_t{0});

    // 取消当前轮次; 队列状态离开运行中
    auto canceled = co_await runControlCommand(fx, "input.cancel", {}, sessionId);
    XX_TEST_EXPECT_TRUE(canceled.ok);
    const bool settled = co_await fx->endpoint->waitUntil(
        [runtime]() {
            const auto state = runtime->queueUpdateSnapshot().state;
            return state != "running" && state != "draining";
        },
        8000
    );
    XX_TEST_EXPECT_TRUE(settled);

    // 空队列时打断并运行下一条是安全的空操作
    auto runNext = co_await runControlCommand(fx, "input.queue.run_next", {}, sessionId);
    XX_TEST_EXPECT_TRUE(runNext.ok);

    // 会话运行时持有 agent io_context 的 executor: 先放掉再拆夹具
    runtime.reset();
    dropFixture(fx);
    co_return;
}

// ---------------------------------------------------------------------------
// permission.* / interrupt.* / async.*
// ---------------------------------------------------------------------------
asio::awaitable<void> testPermissionInterruptAsync() {
    auto fx            = co_await makeFixture(false);
    const auto session = std::string{"ctrl-misc-session"};

    auto perm = co_await runControlCommand(fx, "permission.get_state", {}, session);
    XX_TEST_EXPECT_TRUE(perm.ok);
    XX_TEST_EXPECT_TRUE(perm.data.value("available", false));
    XX_TEST_EXPECT_EQ(perm.data.value("accessPolicy", std::string{"x"}), std::string{"ask"});
    XX_TEST_EXPECT_FALSE(perm.data.contains("sessionId"));

    // 带 sessionId: 一并返回会话自己的覆盖 (无覆盖为 inherit) 与有效策略
    auto sessionState
        = co_await runControlCommand(fx, "permission.get_state", {{"sessionId", session}}, session);
    XX_TEST_EXPECT_TRUE(sessionState.ok);
    XX_TEST_EXPECT_EQ(
        sessionState.data.value("sessionId", std::string{"x"}),
        session
    );
    XX_TEST_EXPECT_EQ(
        sessionState.data.value("accessPolicy", std::string{"x"}),
        std::string{"ask"}
    );
    XX_TEST_EXPECT_EQ(
        sessionState.data.value("sessionAccessPolicy", std::string{"x"}),
        std::string{"inherit"}
    );
    XX_TEST_EXPECT_EQ(
        sessionState.data.value("effectiveAccessPolicy", std::string{"x"}),
        std::string{"ask"}
    );

    // 切换为完全授权后再查状态
    auto setAllow = co_await runControlCommand(
        fx,
        "permission.set_access_policy",
        {{"accessPolicy", "allow"}},
        session
    );
    XX_TEST_EXPECT_TRUE(setAllow.ok);
    XX_TEST_EXPECT_EQ(
        setAllow.data.value("accessPolicy", std::string{"x"}),
        std::string{"allow"}
    );
    auto afterSet = co_await runControlCommand(fx, "permission.get_state", {}, session);
    XX_TEST_EXPECT_TRUE(afterSet.ok);
    XX_TEST_EXPECT_EQ(
        afterSet.data.value("accessPolicy", std::string{"x"}),
        std::string{"allow"}
    );
    // 会话没写覆盖时最有效策略跟着根默认变
    auto sessionAfterRootAllow
        = co_await runControlCommand(fx, "permission.get_state", {{"sessionId", session}}, session);
    XX_TEST_EXPECT_TRUE(sessionAfterRootAllow.ok);
    XX_TEST_EXPECT_EQ(
        sessionAfterRootAllow.data.value("sessionAccessPolicy", std::string{"x"}),
        std::string{"inherit"}
    );
    XX_TEST_EXPECT_EQ(
        sessionAfterRootAllow.data.value("effectiveAccessPolicy", std::string{"x"}),
        std::string{"allow"}
    );

    // 再切回来
    auto setAsk = co_await runControlCommand(
        fx,
        "permission.set_access_policy",
        {{"accessPolicy", "ask"}},
        session
    );
    XX_TEST_EXPECT_TRUE(setAsk.ok);
    XX_TEST_EXPECT_EQ(setAsk.data.value("accessPolicy", std::string{"x"}), std::string{"ask"});
    auto afterClear = co_await runControlCommand(fx, "permission.get_state", {}, session);
    XX_TEST_EXPECT_TRUE(afterClear.ok);
    XX_TEST_EXPECT_EQ(
        afterClear.data.value("accessPolicy", std::string{"x"}),
        std::string{"ask"}
    );

    // 会话覆盖: 只改这个会话, 根默认不变; inherit 清掉覆盖回到继承
    auto setScoped = co_await runControlCommand(
        fx,
        "permission.set_access_policy",
        {{"accessPolicy", "deny"}, {"sessionId", session}},
        session
    );
    XX_TEST_EXPECT_TRUE(setScoped.ok);
    XX_TEST_EXPECT_EQ(
        setScoped.data.value("accessPolicy", std::string{"x"}),
        std::string{"ask"}
    );
    auto scopedState
        = co_await runControlCommand(fx, "permission.get_state", {{"sessionId", session}}, session);
    XX_TEST_EXPECT_TRUE(scopedState.ok);
    XX_TEST_EXPECT_EQ(scopedState.data.value("accessPolicy", std::string{"x"}), std::string{"ask"});
    XX_TEST_EXPECT_EQ(
        scopedState.data.value("sessionAccessPolicy", std::string{"x"}),
        std::string{"deny"}
    );
    XX_TEST_EXPECT_EQ(
        scopedState.data.value("effectiveAccessPolicy", std::string{"x"}),
        std::string{"deny"}
    );
    // 其它会话看不到这条覆盖
    auto otherState = co_await runControlCommand(
        fx,
        "permission.get_state",
        {{"sessionId", "another-session"}},
        session
    );
    XX_TEST_EXPECT_TRUE(otherState.ok);
    XX_TEST_EXPECT_EQ(
        otherState.data.value("sessionAccessPolicy", std::string{"x"}),
        std::string{"inherit"}
    );
    XX_TEST_EXPECT_EQ(
        otherState.data.value("effectiveAccessPolicy", std::string{"x"}),
        std::string{"ask"}
    );
    auto clearScoped = co_await runControlCommand(
        fx,
        "permission.set_access_policy",
        {{"accessPolicy", "inherit"}, {"sessionId", session}},
        session
    );
    XX_TEST_EXPECT_TRUE(clearScoped.ok);
    auto afterClearScoped
        = co_await runControlCommand(fx, "permission.get_state", {{"sessionId", session}}, session);
    XX_TEST_EXPECT_TRUE(afterClearScoped.ok);
    XX_TEST_EXPECT_EQ(
        afterClearScoped.data.value("sessionAccessPolicy", std::string{"x"}),
        std::string{"inherit"}
    );
    XX_TEST_EXPECT_EQ(
        afterClearScoped.data.value("effectiveAccessPolicy", std::string{"x"}),
        std::string{"ask"}
    );

    auto interrupts = co_await runControlCommand(fx, "interrupt.list", {}, session);
    XX_TEST_EXPECT_TRUE(interrupts.ok);
    XX_TEST_EXPECT_TRUE(
        interrupts.data.contains("interrupts") && interrupts.data["interrupts"].is_array()
    );
    XX_TEST_EXPECT_EQ(interrupts.data["interrupts"].size(), size_t{0});

    // 没有待答询问: 回答不存在的 id 回 invalid_args
    auto respond = co_await runControlCommand(fx, "interrupt.respond", {{"id", 7}}, session);
    XX_TEST_EXPECT_FALSE(respond.ok);
    XX_TEST_EXPECT_EQ(respond.code, std::string{agentxx::control::CommandError::InvalidArgs});
    auto respondNoId
        = co_await runControlCommand(fx, "interrupt.respond", utilxx_base::Json::object(), session);
    XX_TEST_EXPECT_FALSE(respondNoId.ok);
    XX_TEST_EXPECT_EQ(
        respondNoId.code,
        std::string{agentxx::control::CommandError::InvalidArgs}
    );

    auto works = co_await runControlCommand(fx, "async.list", {}, session);
    XX_TEST_EXPECT_TRUE(works.ok);
    XX_TEST_EXPECT_TRUE(works.data.contains("tasks") && works.data["tasks"].is_array());

    auto cancelUnknown
        = co_await runControlCommand(fx, "async.cancel", {{"id", "no-such-task"}}, session);
    XX_TEST_EXPECT_FALSE(cancelUnknown.ok);
    XX_TEST_EXPECT_EQ(
        cancelUnknown.code,
        std::string{agentxx::control::CommandError::InvalidArgs}
    );

    dropFixture(fx);
    co_return;
}

// ---------------------------------------------------------------------------
// model.list / select / add / remove
// ---------------------------------------------------------------------------
asio::awaitable<void> testModelCommands() {
    auto fx                  = co_await makeFixture(true);
    const auto session       = std::string{"ctrl-model-session"};

    auto list = co_await runControlCommand(fx, "model.list", {}, session);
    XX_TEST_EXPECT_TRUE(list.ok);
    XX_TEST_EXPECT_EQ(list.data.value("current", std::string{}), std::string{kModelName});
    bool foundBuiltin = false;
    for (const auto& item : list.data["models"]) {
        if (item.is_object() && item.value("name", std::string{}) == std::string{kModelName}) {
            foundBuiltin = true;
            XX_TEST_EXPECT_TRUE(item.value("current", false));
        }
    }
    XX_TEST_EXPECT_TRUE(foundBuiltin);

    auto badSelect
        = co_await runControlCommand(fx, "model.select", {{"name", "no-such-model"}}, session);
    XX_TEST_EXPECT_FALSE(badSelect.ok);
    XX_TEST_EXPECT_EQ(badSelect.code, std::string{"model_not_found"});

    utilxx_base::Json addArgs = utilxx_base::Json::object();
    addArgs["name"]           = "ctrl-added";
    addArgs["modelType"]      = "openai";
    addArgs["baseUrl"]        = "https://api.example.com/v1";
    addArgs["apiKey"]         = "sk-control-test";
    addArgs["modelName"]      = "gpt-control";
    addArgs["imageInput"]     = true;
    auto added                = co_await runControlCommand(fx, "model.add", addArgs, session);
    XX_TEST_EXPECT_TRUE(added.ok);
    XX_TEST_EXPECT_EQ(added.data.value("name", std::string{}), std::string{"ctrl-added"});
    XX_TEST_EXPECT_TRUE(
        fx->agent->agentContext->agentConfig->availableModels.contains("ctrl-added")
    );
    XX_TEST_EXPECT_TRUE(fx->agent->agentContext->modelRegistry->hasModel("ctrl-added"));
    XX_TEST_EXPECT_EQ(fx->agent->getCurrentModelName(session), std::string{"ctrl-added"});
    const auto configPath = fs::path(agentxx::agent::modelConfigYamlPath(fx->dataDir));
    XX_TEST_EXPECT_TRUE(fs::exists(configPath));
    XX_TEST_EXPECT_TRUE(readWholeFile(configPath).find("ctrl-added") != std::string::npos);

    // 重名拒绝
    auto duplicated = co_await runControlCommand(fx, "model.add", addArgs, session);
    XX_TEST_EXPECT_FALSE(duplicated.ok);

    // 当前会话正在使用的模型不能删
    auto removeBusy
        = co_await runControlCommand(fx, "model.remove", {{"name", "ctrl-added"}}, session);
    XX_TEST_EXPECT_FALSE(removeBusy.ok);
    XX_TEST_EXPECT_TRUE(
        fx->agent->agentContext->agentConfig->availableModels.contains("ctrl-added")
    );

    // 切回原模型后再删
    auto selectBack = co_await runControlCommand(
        fx,
        "model.select",
        {{"name", std::string{kModelName}}},
        session
    );
    XX_TEST_EXPECT_TRUE(selectBack.ok);
    auto removed
        = co_await runControlCommand(fx, "model.remove", {{"name", "ctrl-added"}}, session);
    XX_TEST_EXPECT_TRUE(removed.ok);
    XX_TEST_EXPECT_FALSE(
        fx->agent->agentContext->agentConfig->availableModels.contains("ctrl-added")
    );
    XX_TEST_EXPECT_FALSE(fx->agent->agentContext->modelRegistry->hasModel("ctrl-added"));

    // 再删同一个名字失败; 缺必填字段由命令表拦下
    auto removeMissing
        = co_await runControlCommand(fx, "model.remove", {{"name", "ctrl-added"}}, session);
    XX_TEST_EXPECT_FALSE(removeMissing.ok);
    auto addMissingName = co_await runControlCommand(
        fx,
        "model.add",
        utilxx_base::Json::object(),
        session
    );
    XX_TEST_EXPECT_FALSE(addMissingName.ok);
    XX_TEST_EXPECT_EQ(
        addMissingName.code,
        std::string{agentxx::control::CommandError::InvalidArgs}
    );

    dropFixture(fx);
    co_return;
}

// ---------------------------------------------------------------------------
// 会话库开启后的 session.list / rename
// ---------------------------------------------------------------------------
asio::awaitable<void> testSessionStoreCommands() {
    auto fx                         = co_await makeFixture(true);
    const auto sessionId            = std::string{"ctrl-store-session"};
    fx->provider->pushText("stored answer");
    auto sent = co_await runControlCommand(fx, "input.send", {{"text", "store me"}}, sessionId);
    XX_TEST_EXPECT_TRUE(sent.ok);

    // 会话在轮末写入会话库, 列表里最终能看到
    bool listed = false;
    for (int attempt = 0; attempt < 80 && !listed; ++attempt) {
        auto list = co_await runControlCommand(fx, "session.list", {{"limit", 20}});
        if (list.ok && list.data.contains("sessions") && list.data["sessions"].is_array()) {
            for (const auto& item : list.data["sessions"]) {
                if (item.is_object() && item.value("id", std::string{}) == sessionId) {
                    listed = true;
                }
            }
        }
        if (!listed) {
            co_await fx->endpoint->sleepFor(std::chrono::milliseconds{50});
        }
    }
    XX_TEST_EXPECT_TRUE(listed);

    // 切到该会话后列表里 current 标在它上面
    auto selected = co_await runControlCommand(fx, "session.select", {{"id", sessionId}});
    XX_TEST_EXPECT_TRUE(selected.ok);
    auto list = co_await runControlCommand(fx, "session.list", {{"limit", 20}});
    XX_TEST_EXPECT_TRUE(list.ok);
    bool currentFlag = false;
    if (list.data.contains("sessions") && list.data["sessions"].is_array()) {
        for (const auto& item : list.data["sessions"]) {
            if (item.is_object() && item.value("id", std::string{}) == sessionId) {
                currentFlag = item.value("current", false);
            }
        }
    }
    XX_TEST_EXPECT_TRUE(currentFlag);

    // 重命名: 缺标题先拒绝, 之后列表读回新标题
    auto noTitle
        = co_await runControlCommand(fx, "session.rename", utilxx_base::Json::object(), sessionId);
    XX_TEST_EXPECT_FALSE(noTitle.ok);
    XX_TEST_EXPECT_EQ(noTitle.code, std::string{agentxx::control::CommandError::InvalidArgs});
    auto renamed
        = co_await runControlCommand(fx, "session.rename", {{"title", "控制面会话"}}, sessionId);
    XX_TEST_EXPECT_TRUE(renamed.ok);
    auto listAfter = co_await runControlCommand(fx, "session.list", {{"limit", 20}});
    XX_TEST_EXPECT_TRUE(listAfter.ok);
    bool titleUpdated = false;
    if (listAfter.data.contains("sessions") && listAfter.data["sessions"].is_array()) {
        for (const auto& item : listAfter.data["sessions"]) {
            if (item.is_object() && item.value("id", std::string{}) == sessionId
                && item.value("title", std::string{}) == "控制面会话") {
                titleUpdated = true;
            }
        }
    }
    XX_TEST_EXPECT_TRUE(titleUpdated);

    // 要改名的会话只看调用上的 sessionId: 参数里的 id 不再生效
    auto renamedByCall = co_await runControlCommand(
        fx,
        "session.rename",
        {{"title", "只改调用会话"}, {"id", "ctrl-other-session"}},
        sessionId
    );
    XX_TEST_EXPECT_TRUE(renamedByCall.ok);
    auto listAfterIgnoredId = co_await runControlCommand(fx, "session.list", {{"limit", 20}});
    XX_TEST_EXPECT_TRUE(listAfterIgnoredId.ok);
    bool titleChangedOnCallSession = false;
    if (listAfterIgnoredId.data.contains("sessions")
        && listAfterIgnoredId.data["sessions"].is_array()) {
        for (const auto& item : listAfterIgnoredId.data["sessions"]) {
            if (item.is_object() && item.value("id", std::string{}) == sessionId
                && item.value("title", std::string{}) == "只改调用会话") {
                titleChangedOnCallSession = true;
            }
        }
    }
    XX_TEST_EXPECT_TRUE(titleChangedOnCallSession);

    // 没给调用会话时, 参数里的 id 也不能选中会话
    fx->plane->setDefaultSessionId("");
    auto renamedNoSession = co_await runControlCommand(
        fx,
        "session.rename",
        {{"title", "没有会话"}, {"id", sessionId}}
    );
    XX_TEST_EXPECT_FALSE(renamedNoSession.ok);
    XX_TEST_EXPECT_EQ(
        renamedNoSession.code,
        std::string{agentxx::control::CommandError::SessionNotFound}
    );

    dropFixture(fx);
    co_return;
}

// ---------------------------------------------------------------------------
// 事件流: host 端点的会话事件观察者 -> 控制面事件流订阅者
// ---------------------------------------------------------------------------
asio::awaitable<void> testEventStreamObserver() {
    auto fx              = co_await makeFixture(false);
    const auto sessionId = std::string{"ctrl-stream-session"};

    auto queue = std::make_shared<agentxx::control::ControlEventStream::Queue>(
        fx->agent->ioCtx->get_executor(),
        16
    );
    const size_t subscription = fx->plane->eventStream().subscribe(
        sessionId,
        std::set<std::string>{"turn_result"},
        queue
    );
    XX_TEST_EXPECT_TRUE(subscription != 0);
    XX_TEST_EXPECT_TRUE(fx->plane->eventStream().hasSubscriber());

    fx->provider->pushText("streamed reply");
    auto sent = co_await runControlCommand(
        fx,
        "input.send",
        {{"text", "stream me"}, {"wait", false}},
        sessionId
    );
    XX_TEST_EXPECT_TRUE(sent.ok);

    std::string eventName;
    std::string payload;
    const bool  received = co_await fx->endpoint->waitUntil(
        [&]() {
            if (!eventName.empty()) {
                return true;
            }
            queue->try_receive(
                [&](const utilxx_base::AsioErrorCode& ec,
                    std::pair<std::string, std::string> value) {
                    if (!ec) {
                        eventName = std::move(value.first);
                        payload   = std::move(value.second);
                    }
                }
            );
            return !eventName.empty();
        },
        10000
    );
    XX_TEST_EXPECT_TRUE(received);
    XX_TEST_EXPECT_EQ(eventName, std::string{"turn_result"});
    const auto parsed = agentxx::control::parseJsonSafe(payload);
    XX_TEST_EXPECT_TRUE(parsed.is_object());
    if (parsed.is_object()) {
        XX_TEST_EXPECT_EQ(parsed.value("session", std::string{}), sessionId);
        XX_TEST_EXPECT_FALSE(parsed.value("hasError", true));
    }

    // 退订后不再有订阅者
    fx->plane->eventStream().unsubscribe(subscription);
    XX_TEST_EXPECT_FALSE(fx->plane->eventStream().hasSubscriber());

    // 队列持有 agent io_context 的 executor: 先放掉再拆夹具
    queue.reset();
    dropFixture(fx);
    co_return;
}

// ---------------------------------------------------------------------------
// 插件命令端口: 来源与嵌套深度、等待超时、拆挂载批量注销、弱引用校验
// ---------------------------------------------------------------------------

struct FakePluginCommandState {
    std::string argsText;
    bool        answer = true;
    std::string reply  = "echo-reply";
    int32_t     status = PLUGINXX_OPERATOR_OK;
    /// `answer = false` (不回) 时记下回调: 用例在超时后补一次迟到的回答,
    /// 把主程序交给插件的回调凭据还回去 (不还的话那块内存没人释放)
    AgentxxPluginCommandCallback delayedCb = nullptr;
    void*                        delayedUd = nullptr;
};

PluginxxOperatorHandle* PLUGINXX_CALL fakePluginCommandExecute(
    void*                        user_data,
    const PluginxxStringView*    args_json,
    const PluginxxStringView*    /*context_json*/,
    AgentxxPluginCommandCallback cb,
    void*                        cb_ud
) {
    auto* state = static_cast<FakePluginCommandState*>(user_data);
    if (state == nullptr) {
        return nullptr;
    }
    if (args_json != nullptr && args_json->data != nullptr) {
        state->argsText.assign(args_json->data, static_cast<size_t>(args_json->size));
    }
    if (state->answer) {
        const PluginxxStringView view{state->reply.data(),
                                      static_cast<uint64_t>(state->reply.size())};
        cb(cb_ud, state->status, &view);
    } else {
        state->delayedCb = cb;
        state->delayedUd = cb_ud;
    }
    return AGENTXX_PLUGIN_COMMAND_SYNC_HANDLE;
}

struct NestedPluginCallState {
    agentxx::plugin::PluginCommandPort* port      = nullptr;
    agentxx::plugin::PluginMount*       mount     = nullptr;
    agentxx::plugin::PluginInstance*    inst      = nullptr;
    agentxx::plugin::PluginManager*     mgr       = nullptr;
    asio::any_io_executor               ex;
    std::string                         nestedCmd;
};

struct NestedReplyKeep {
    AgentxxPluginCommandCallback cb = nullptr;
    void*                        ud = nullptr;
};

PluginxxOperatorHandle* PLUGINXX_CALL fakeNestedPluginExecute(
    void*                        user_data,
    const PluginxxStringView*    /*args_json*/,
    const PluginxxStringView*    /*context_json*/,
    AgentxxPluginCommandCallback cb,
    void*                        cb_ud
) {
    auto* state = static_cast<NestedPluginCallState*>(user_data);
    if (state == nullptr || state->port == nullptr || state->mount == nullptr
        || state->inst == nullptr || state->mgr == nullptr) {
        return nullptr;
    }
    agentxx::plugin::PluginCommandRequest req;
    req.cmd      = state->nestedCmd;
    req.argsJson = "{}";
    auto started = state->port->callCommand(*state->mount, *state->inst, *state->mgr, req);
    if (started.kind != agentxx::plugin::PluginCommandCallStart::Kind::Started) {
        const std::string        text
            = started.text.empty() ? std::string{"嵌套调用失败"} : started.text;
        const PluginxxStringView view{text.data(), static_cast<uint64_t>(text.size())};
        cb(cb_ud, PLUGINXX_OPERATOR_FAILED, &view);
        return AGENTXX_PLUGIN_COMMAND_SYNC_HANDLE;
    }
    auto* keep = new NestedReplyKeep{cb, cb_ud};
    auto  run  = std::move(started.run);
    asio::co_spawn(
        state->ex,
        [run = std::move(run), keep]() mutable -> asio::awaitable<void> {
            std::string text = co_await run();
            const PluginxxStringView view{text.data(), static_cast<uint64_t>(text.size())};
            keep->cb(keep->ud, PLUGINXX_OPERATOR_OK, &view);
            delete keep;
        },
        asio::detached
    );
    return AGENTXX_PLUGIN_COMMAND_SYNC_HANDLE;
}

PluginxxStringView svOfText(std::string_view text) {
    return PluginxxStringView{text.data(), static_cast<uint64_t>(text.size())};
}

/// 在 agent io 线程上跑一次插件命令端口调用, 取回信封文本
asio::awaitable<std::string> runPluginPortCall(
    const std::shared_ptr<ControlFixture>&                     fx,
    const std::shared_ptr<agentxx::plugin::PluginCommandPort>& port,
    const std::shared_ptr<agentxx::plugin::PluginMount>&       mount,
    const std::shared_ptr<agentxx::plugin::PluginInstance>&    inst,
    const std::shared_ptr<agentxx::plugin::PluginManager>&     mgr,
    agentxx::plugin::PluginCommandRequest                      req
) {
    struct State {
        std::atomic<bool> done{false};
        std::string       text;
    };
    auto state = std::make_shared<State>();
    asio::co_spawn(
        fx->agent->ioCtx->get_executor(),
        [port, mount, inst, mgr, req = std::move(req), state]() mutable -> asio::awaitable<void> {
            auto started = port->callCommand(*mount, *inst, *mgr, req);
            if (started.kind == agentxx::plugin::PluginCommandCallStart::Kind::Started) {
                state->text = co_await started.run();
            } else {
                state->text = started.text;
            }
            state->done.store(true, std::memory_order_release);
        },
        asio::detached
    );
    const bool ok = co_await fx->endpoint->waitUntil(
        [state]() {
            return state->done.load(std::memory_order_acquire);
        },
        10000
    );
    if (!ok) {
        co_return std::string{};
    }
    co_return state->text;
}

asio::awaitable<void> testPluginCommandPort() {
    auto fx = co_await makeFixture(false);
    auto host = fx->endpoint->host();
    auto mgr  = host->pluginHost();
    XX_TEST_EXPECT_TRUE(mgr != nullptr);
    auto port = mgr ? mgr->commandPort() : nullptr;
    XX_TEST_EXPECT_TRUE(port != nullptr);
    if (!mgr || !port) {
        dropFixture(fx);
        co_return;
    }
    auto inst = std::make_shared<agentxx::plugin::PluginInstance>("demo_ctrl_plugin");
    inst->self            = inst;
    inst->pluginDestroyed = true; // 测试实例从未加载, 析构不再报未销毁
    auto mount            = std::make_shared<agentxx::plugin::PluginMount>(
        mgr,
        fx->agent->agentContext,
        "root",
        "test-agent",
        1
    );

    // 1) 插件来源不是本机用户: 本机命令默认拒绝
    agentxx::plugin::PluginCommandRequest deniedReq;
    deniedReq.cmd      = "app.plugins";
    deniedReq.argsJson = "{}";
    auto deniedText = co_await runPluginPortCall(fx, port, mount, inst, mgr, deniedReq);
    auto deniedEnv  = agentxx::control::parseJsonSafe(deniedText);
    XX_TEST_EXPECT_TRUE(deniedEnv.is_object());
    XX_TEST_EXPECT_FALSE(deniedEnv.value("ok", true));
    XX_TEST_EXPECT_EQ(
        deniedEnv.value("error", utilxx_base::Json::object()).value("code", std::string{}),
        std::string{agentxx::control::CommandError::PermissionDenied}
    );

    // 2) 命令显式打开 allowPluginLocal 后接受插件调用; 调用来源与审计都记在插件名下
    struct RecordedCall {
        int         calls     = 0;
        int         nested    = -1;
        bool        fromLocal = true;
        std::string pluginName;
        std::string source;
    };
    RecordedCall opened;
    agentxx::control::CommandSpec openSpec;
    openSpec.name             = "plugin.demo_ctrl_plugin.local_open";
    openSpec.summary          = "显式允许插件调用的本机命令";
    openSpec.safety           = agentxx::control::CommandSafety::Local;
    openSpec.faces            = agentxx::control::CommandFace::Http
                                | agentxx::control::CommandFace::Mcp
                                | agentxx::control::CommandFace::Plugin;
    openSpec.source           = "plugin.demo_ctrl_plugin";
    openSpec.allowPluginLocal = true;
    openSpec.handler          = [&opened](agentxx::control::CommandCall& call)
        -> asio::awaitable<agentxx::control::CommandOutcome> {
        ++opened.calls;
        opened.nested     = call.nested;
        opened.fromLocal  = call.fromLocal;
        opened.pluginName = call.pluginName;
        opened.source     = call.source;
        co_return agentxx::control::CommandOutcome::success(utilxx_base::Json{{"done", true}});
    };
    XX_TEST_EXPECT_TRUE(fx->plane->registerPluginCommand(std::move(openSpec)).empty());

    auto auditQueue = std::make_shared<agentxx::control::ControlEventStream::Queue>(
        fx->agent->ioCtx->get_executor(),
        32
    );
    const auto auditSub = fx->plane->eventStream().subscribe(
        std::string{},
        std::set<std::string>{"event"},
        auditQueue
    );
    agentxx::plugin::PluginCommandRequest openReq;
    openReq.cmd       = "plugin.demo_ctrl_plugin.local_open";
    openReq.argsJson  = R"({"arg":"x"})";
    openReq.sessionId = "ctrl-plugin-session";
    auto openText     = co_await runPluginPortCall(fx, port, mount, inst, mgr, openReq);
    auto openEnv      = agentxx::control::parseJsonSafe(openText);
    XX_TEST_EXPECT_TRUE(openEnv.value("ok", false));
    XX_TEST_EXPECT_EQ(opened.calls, 1);
    XX_TEST_EXPECT_EQ(opened.nested, 1);
    XX_TEST_EXPECT_FALSE(opened.fromLocal);
    XX_TEST_EXPECT_EQ(opened.pluginName, std::string{"demo_ctrl_plugin"});
    XX_TEST_EXPECT_EQ(opened.source, std::string{"plugin.demo_ctrl_plugin"});

    std::string auditPayload;
    const bool  gotAudit = co_await fx->endpoint->waitUntil(
        [&auditPayload, auditQueue]() {
            if (!auditPayload.empty()) {
                return true;
            }
            auditQueue->try_receive(
                [&](const utilxx_base::AsioErrorCode& ec,
                    std::pair<std::string, std::string> value) {
                    if (!ec) {
                        auditPayload = std::move(value.second);
                    }
                }
            );
            return !auditPayload.empty();
        },
        5000
    );
    XX_TEST_EXPECT_TRUE(gotAudit);
    const auto auditJson = agentxx::control::parseJsonSafe(auditPayload);
    XX_TEST_EXPECT_EQ(auditJson.value("source", std::string{}), std::string{"plugin.demo_ctrl_plugin"});
    XX_TEST_EXPECT_EQ(
        auditJson.value("cmd", std::string{}),
        std::string{"plugin.demo_ctrl_plugin.local_open"}
    );
    XX_TEST_EXPECT_TRUE(auditJson.value("ok", false));
    fx->plane->eventStream().unsubscribe(auditSub);
    auditQueue.reset();

    // 3) 插件互调: 第二层命令的嵌套深度是 1 + 1 = 2; 来源仍是插件
    RecordedCall inner;
    agentxx::control::CommandSpec innerSpec;
    innerSpec.name    = "plugin.demo_ctrl_plugin.inner";
    innerSpec.summary = "嵌套深度探针";
    innerSpec.faces   = agentxx::control::CommandFace::Http | agentxx::control::CommandFace::Plugin;
    innerSpec.source  = "plugin.demo_ctrl_plugin";
    innerSpec.handler = [&inner](agentxx::control::CommandCall& call)
        -> asio::awaitable<agentxx::control::CommandOutcome> {
        ++inner.calls;
        inner.nested     = call.nested;
        inner.fromLocal  = call.fromLocal;
        inner.pluginName = call.pluginName;
        inner.source     = call.source;
        co_return agentxx::control::CommandOutcome::success(utilxx_base::Json{{"inner", true}});
    };
    XX_TEST_EXPECT_TRUE(fx->plane->registerPluginCommand(std::move(innerSpec)).empty());

    auto registerFake = [&](std::string_view name, int64_t timeoutMs,
                            AgentxxPluginCommandExecute execute,
                            void*                         ud,
                            std::string_view              paramsJson
                            = R"({"type":"object","properties":{}})") -> std::string {
        AgentxxPluginCommandSpec raw{};
        raw.struct_size = sizeof(AgentxxPluginCommandSpec);
        raw.name        = svOfText(name);
        raw.summary     = svOfText("测试插件命令");
        raw.params_json = svOfText(paramsJson);
        raw.safety      = AGENTXX_PLUGIN_COMMAND_SAFETY_REMOTE_SAFE;
        raw.faces       = AGENTXX_PLUGIN_COMMAND_FACE_ALL;
        raw.execute     = execute;
        raw.execute_ud  = ud;
        raw.timeout_ms  = timeoutMs;
        return port->registerCommand(*mount, *inst, raw);
    };

    NestedPluginCallState trigger;
    trigger.port      = port.get();
    trigger.mount     = mount.get();
    trigger.inst      = inst.get();
    trigger.mgr       = mgr.get();
    trigger.ex        = fx->agent->ioCtx->get_executor();
    trigger.nestedCmd = "plugin.demo_ctrl_plugin.inner";
    XX_TEST_EXPECT_EQ(registerFake("outer", 5000, &fakeNestedPluginExecute, &trigger), std::string{});
    agentxx::plugin::PluginCommandRequest outerReq;
    outerReq.cmd      = "plugin.demo_ctrl_plugin.outer";
    outerReq.argsJson = "{}";
    auto outerText    = co_await runPluginPortCall(fx, port, mount, inst, mgr, outerReq);
    auto outerEnv     = agentxx::control::parseJsonSafe(outerText);
    XX_TEST_EXPECT_TRUE(outerEnv.value("ok", false));
    XX_TEST_EXPECT_EQ(inner.calls, 1);
    XX_TEST_EXPECT_EQ(inner.nested, 2);
    XX_TEST_EXPECT_FALSE(inner.fromLocal);
    XX_TEST_EXPECT_EQ(inner.pluginName, std::string{"demo_ctrl_plugin"});
    XX_TEST_EXPECT_EQ(inner.source, std::string{"plugin.demo_ctrl_plugin"});

    // 4) 插件执行体受理后按默认超时失败; 参数文本传到插件执行体
    FakePluginCommandState echoState;
    XX_TEST_EXPECT_EQ(registerFake("echo", 0, &fakePluginCommandExecute, &echoState), std::string{});
    auto echoSpec = fx->plane->commands().find("plugin.demo_ctrl_plugin.echo");
    XX_TEST_EXPECT_TRUE(echoSpec != nullptr);
    if (echoSpec != nullptr) {
        XX_TEST_EXPECT_EQ(
            echoSpec->defaultTimeoutMs,
            agentxx::control::kPluginCommandWaitTimeoutMs
        );
    }
    agentxx::plugin::PluginCommandRequest echoReq;
    echoReq.cmd      = "plugin.demo_ctrl_plugin.echo";
    echoReq.argsJson = R"({"text":"hi"})";
    auto echoText    = co_await runPluginPortCall(fx, port, mount, inst, mgr, echoReq);
    auto echoEnv     = agentxx::control::parseJsonSafe(echoText);
    XX_TEST_EXPECT_TRUE(echoEnv.value("ok", false));
    XX_TEST_EXPECT_EQ(
        echoEnv.value("data", utilxx_base::Json::object()).value("result", std::string{}),
        std::string{"echo-reply"}
    );
    XX_TEST_EXPECT_TRUE(echoState.argsText.find("hi") != std::string::npos);

    FakePluginCommandState waitState;
    waitState.answer = false;
    XX_TEST_EXPECT_EQ(registerFake("wait", 40, &fakePluginCommandExecute, &waitState), std::string{});
    const auto waitBegin = std::chrono::steady_clock::now();
    agentxx::plugin::PluginCommandRequest waitReq;
    waitReq.cmd      = "plugin.demo_ctrl_plugin.wait";
    waitReq.argsJson = "{}";
    auto waitText    = co_await runPluginPortCall(fx, port, mount, inst, mgr, waitReq);
    const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - waitBegin
    )
                            .count();
    auto waitEnv = agentxx::control::parseJsonSafe(waitText);
    XX_TEST_EXPECT_FALSE(waitEnv.value("ok", true));
    XX_TEST_EXPECT_EQ(
        waitEnv.value("error", utilxx_base::Json::object()).value("code", std::string{}),
        std::string{agentxx::control::CommandError::Timeout}
    );
    XX_TEST_EXPECT_TRUE(waitMs < 5000);
    // 让内外两层的超时收尾跑完 (两边超时时间相同, 外层返回时内层可能还在收尾)
    co_await fx->endpoint->sleepFor(std::chrono::milliseconds{120});
    // 迟到的回答: 等待方已经超时离开, 回调只把自己 (回调凭据) 释放掉
    if (waitState.delayedCb != nullptr) {
        const PluginxxStringView lateView{"late", 4};
        waitState.delayedCb(waitState.delayedUd, PLUGINXX_OPERATOR_OK, &lateView);
        waitState.delayedCb = nullptr;
    }

    // 4b) 插件声明的参数表读出 default / enum / minimum / maximum, 调用入口按它校验
    constexpr std::string_view kChoicesSchema = R"({
        "type":"object",
        "properties":{
            "mode":{"type":"string","description":"运行模式","enum":["fast","slow"],"default":"fast"},
            "count":{"type":"integer","minimum":1,"maximum":5,"default":2},
            "flag":{"type":"boolean"}
        },
        "required":["mode"]
    })";
    FakePluginCommandState choicesState;
    XX_TEST_EXPECT_EQ(
        registerFake("choices", 5000, &fakePluginCommandExecute, &choicesState, kChoicesSchema),
        std::string{}
    );
    auto choicesSpec = fx->plane->commands().find("plugin.demo_ctrl_plugin.choices");
    XX_TEST_EXPECT_TRUE(choicesSpec != nullptr);
    if (choicesSpec != nullptr) {
        XX_TEST_EXPECT_EQ(choicesSpec->params.size(), size_t{3});
        const auto& modeParam = choicesSpec->params[0];
        XX_TEST_EXPECT_EQ(modeParam.name, std::string{"mode"});
        XX_TEST_EXPECT_TRUE(modeParam.required);
        XX_TEST_EXPECT_EQ(modeParam.defaultValue.dump(), std::string{"\"fast\""});
        XX_TEST_EXPECT_TRUE(modeParam.enumValues.is_array());
        XX_TEST_EXPECT_EQ(modeParam.enumValues.size(), size_t{2});
        const auto& countParam = choicesSpec->params[1];
        XX_TEST_EXPECT_EQ(countParam.name, std::string{"count"});
        XX_TEST_EXPECT_FALSE(countParam.required);
        XX_TEST_EXPECT_TRUE(countParam.minimum.has_value() && *countParam.minimum == 1.0);
        XX_TEST_EXPECT_TRUE(countParam.maximum.has_value() && *countParam.maximum == 5.0);
        XX_TEST_EXPECT_EQ(countParam.defaultValue.dump(), std::string{"2"});
        const auto schema = choicesSpec->paramsSchema();
        XX_TEST_EXPECT_TRUE(schema["properties"]["mode"].contains("enum"));
        XX_TEST_EXPECT_TRUE(schema["properties"]["mode"].contains("default"));
        XX_TEST_EXPECT_TRUE(schema["properties"]["count"].contains("minimum"));
        XX_TEST_EXPECT_TRUE(schema["properties"]["count"].contains("maximum"));
        XX_TEST_EXPECT_FALSE(schema["properties"]["flag"].contains("default"));
    }
    auto callChoices = [&](std::string_view argsJson) -> asio::awaitable<utilxx_base::Json> {
        agentxx::plugin::PluginCommandRequest req;
        req.cmd      = "plugin.demo_ctrl_plugin.choices";
        req.argsJson = std::string{argsJson};
        auto text    = co_await runPluginPortCall(fx, port, mount, inst, mgr, req);
        co_return agentxx::control::parseJsonSafe(text);
    };
    auto choicesEnv = co_await callChoices(R"({"mode":"medium"})");
    XX_TEST_EXPECT_FALSE(choicesEnv.value("ok", true));
    {
        const auto error = choicesEnv.value("error", utilxx_base::Json::object());
        XX_TEST_EXPECT_EQ(
            error.value("code", std::string{}),
            std::string{agentxx::control::CommandError::InvalidArgs}
        );
        XX_TEST_EXPECT_EQ(error.value("field", std::string{}), std::string{"mode"});
    }
    choicesEnv = co_await callChoices(R"({"mode":"fast","count":9})");
    XX_TEST_EXPECT_FALSE(choicesEnv.value("ok", true));
    XX_TEST_EXPECT_EQ(
        choicesEnv.value("error", utilxx_base::Json::object()).value("field", std::string{}),
        std::string{"count"}
    );
    choicesEnv = co_await callChoices(R"({"mode":"fast","count":2.5})");
    XX_TEST_EXPECT_FALSE(choicesEnv.value("ok", true));
    XX_TEST_EXPECT_EQ(
        choicesEnv.value("error", utilxx_base::Json::object()).value("field", std::string{}),
        std::string{"count"}
    );
    choicesEnv = co_await callChoices("{}");
    XX_TEST_EXPECT_FALSE(choicesEnv.value("ok", true));
    XX_TEST_EXPECT_EQ(
        choicesEnv.value("error", utilxx_base::Json::object()).value("field", std::string{}),
        std::string{"mode"}
    );
    choicesEnv = co_await callChoices(R"({"mode":"slow","count":3,"flag":true})");
    XX_TEST_EXPECT_TRUE(choicesEnv.value("ok", false));
    XX_TEST_EXPECT_TRUE(choicesState.argsText.find("slow") != std::string::npos);

    // 5) 拆挂载批量注销该插件的全部命令
    port->unregisterInstanceCommands(*mount, *inst);
    XX_TEST_EXPECT_TRUE(fx->plane->commands().find("plugin.demo_ctrl_plugin.echo") == nullptr);
    XX_TEST_EXPECT_TRUE(fx->plane->commands().find("plugin.demo_ctrl_plugin.wait") == nullptr);
    XX_TEST_EXPECT_TRUE(fx->plane->commands().find("plugin.demo_ctrl_plugin.choices") == nullptr);
    XX_TEST_EXPECT_TRUE(
        fx->plane->commands().find("plugin.demo_ctrl_plugin.local_open") == nullptr
    );
    auto goneText = co_await runPluginPortCall(fx, port, mount, inst, mgr, echoReq);
    auto goneEnv  = agentxx::control::parseJsonSafe(goneText);
    XX_TEST_EXPECT_FALSE(goneEnv.value("ok", true));
    XX_TEST_EXPECT_EQ(
        goneEnv.value("error", utilxx_base::Json::object()).value("code", std::string{}),
        std::string{agentxx::control::CommandError::UnknownCmd}
    );

    // 6) 插件实例销毁后命令处理函数只拿到失效弱引用, 回 internal 而不是访问旧指针
    auto ephemeral = std::make_shared<agentxx::plugin::PluginInstance>("demo_ctrl_ephemeral");
    ephemeral->self            = ephemeral;
    ephemeral->pluginDestroyed = true;
    FakePluginCommandState ephemeralState;
    AgentxxPluginCommandSpec ephemeralSpec{};
    ephemeralSpec.struct_size = sizeof(AgentxxPluginCommandSpec);
    ephemeralSpec.name        = svOfText("gone");
    ephemeralSpec.summary     = svOfText("gone");
    ephemeralSpec.params_json = svOfText("{}");
    ephemeralSpec.safety      = AGENTXX_PLUGIN_COMMAND_SAFETY_REMOTE_SAFE;
    ephemeralSpec.faces       = AGENTXX_PLUGIN_COMMAND_FACE_ALL;
    ephemeralSpec.execute     = &fakePluginCommandExecute;
    ephemeralSpec.execute_ud  = &ephemeralState;
    XX_TEST_EXPECT_EQ(
        port->registerCommand(*mount, *ephemeral, ephemeralSpec),
        std::string{}
    );
    ephemeral.reset();
    const auto stale = co_await runControlCommandOn(
        fx,
        "plugin.demo_ctrl_ephemeral.gone",
        utilxx_base::Json::object(),
        std::string{}
    );
    XX_TEST_EXPECT_FALSE(stale.ok);
    XX_TEST_EXPECT_EQ(stale.code, std::string{agentxx::control::CommandError::Internal});
    fx->plane->unregisterPluginCommand("plugin.demo_ctrl_ephemeral.gone");

    dropFixture(fx);
    co_return;
}

asio::awaitable<void> testCommandRegistryConcurrentAccess() {
    agentxx::control::CommandRegistry registry;
    std::atomic<int>                   missing{0};

    auto worker = [&registry, &missing](int index) {
        for (int i = 0; i < 200; ++i) {
            const std::string name
                = fmt::format("plugin.t{}.cmd{}", index, i % 5);
            agentxx::control::CommandSpec spec;
            spec.name    = name;
            spec.source  = fmt::format("plugin.t{}", index);
            spec.faces   = agentxx::control::CommandFace::Http
                           | agentxx::control::CommandFace::Plugin;
            spec.handler = [](agentxx::control::CommandCall&)
                -> asio::awaitable<agentxx::control::CommandOutcome> {
                co_return agentxx::control::CommandOutcome::success();
            };
            std::string error;
            registry.add(std::move(spec), &error);
            if (!registry.find(name) || registry.find(name)->handler == nullptr) {
                missing.fetch_add(1, std::memory_order_relaxed);
            }
            if (i % 2 == 0) {
                registry.remove(name);
            }
            if (i % 7 == 0) {
                (void)registry.describeAll();
            }
            (void)registry.names();
            (void)registry.size();
        }
    };

    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back(worker, t);
    }
    for (auto& th : threads) {
        th.join();
    }
    XX_TEST_EXPECT_EQ(missing.load(), 0);
    for (int t = 0; t < 4; ++t) {
        registry.removeBySource(fmt::format("plugin.t{}", t));
    }
    XX_TEST_EXPECT_EQ(registry.size(), size_t{0});
    co_return;
}

/// 假的 SSE 写出器: 记下响应与事件, 写事件时返回预设结果
class FakeSseWriter : public utilxx::HttpServer::SseWriter {
public:
    int                                          status = 0;
    std::string                                  body;
    std::vector<std::pair<std::string, std::string>> events;
    bool                                         acceptEvents = true;

    asio::awaitable<bool> writeEvent(std::string_view event, std::string_view data) override {
        events.emplace_back(std::string{event}, std::string{data});
        co_return acceptEvents;
    }

    asio::awaitable<bool> writeChunk(std::string_view /*chunk*/) override {
        co_return false;
    }

    asio::awaitable<bool> writeResponse(
        boost::beast::http::status status,
        std::string_view           /*contentType*/,
        std::string_view           body
    ) override {
        this->status = static_cast<int>(status);
        this->body   = std::string{body};
        co_return true;
    }

    asio::awaitable<void> close() override {
        co_return;
    }
};

/// 事件流 SSE 出口与路由层共用同一份凭据读取与鉴权
asio::awaitable<void> testEventStreamServeAuth() {
    auto       fx  = co_await makeFixture(false);
    auto       plane = fx->plane;
    const auto token = std::string{"sse-test-token"};
    plane->auth().setLocalToken(token);
    XX_TEST_EXPECT_EQ(plane->auth().localToken(), token);

    auto serveOnce = [&](std::string target, std::string_view headerName, std::string_view headerValue,
                         bool acceptEvents) -> asio::awaitable<std::shared_ptr<FakeSseWriter>> {
        utilxx::HttpServer::Request req;
        req.target(target);
        if (!headerName.empty()) {
            req.set(std::string{headerName}, std::string{headerValue});
        }
        auto writer = std::make_shared<FakeSseWriter>();
        writer->acceptEvents = acceptEvents;
        co_await plane->eventStream().serve(req, writer, plane->auth(), plane->runtimeId());
        co_return writer;
    };

    // 没有凭据: 401 + need_token
    {
        auto writer = co_await serveOnce("/cli/stream", {}, {}, true);
        XX_TEST_EXPECT_EQ(writer->status, 401);
        XX_TEST_EXPECT_TRUE(writer->body.find("need_token") != std::string::npos);
        XX_TEST_EXPECT_TRUE(writer->events.empty());
    }
    // 错误凭据: 同样 401
    {
        auto writer = co_await serveOnce("/cli/stream", "X-Agentxx-Token", "wrong-token", true);
        XX_TEST_EXPECT_EQ(writer->status, 401);
    }
    // X-Agentxx-Token 头 / Token 头 / 查询串 token 都能通过 (写 ready 后结束)
    for (int caseIndex = 0; caseIndex < 3; ++caseIndex) {
        std::string      target = "/cli/stream";
        std::string_view headerName;
        std::string_view headerValue;
        if (caseIndex == 0) {
            headerName  = "X-Agentxx-Token";
            headerValue = token;
        } else if (caseIndex == 1) {
            headerName  = "Token";
            headerValue = token;
        } else {
            target = "/cli/stream?token=" + token;
        }
        auto writer = co_await serveOnce(target, headerName, headerValue, false);
        XX_TEST_EXPECT_EQ(writer->status, 0);
        XX_TEST_EXPECT_EQ(writer->events.size(), size_t{1});
        if (!writer->events.empty()) {
            XX_TEST_EXPECT_EQ(writer->events[0].first, std::string{"ready"});
        }
    }

    dropFixture(fx);
    co_return;
}

/// 会话只由 CommandCall::sessionId 指定; 根级命令不要求先有会话
asio::awaitable<void> testSessionTargeting() {
    auto fx           = co_await makeFixture(false);
    auto specHasParam = [&](std::string_view cmd, std::string_view param) {
        auto spec = fx->plane->commands().find(cmd);
        XX_TEST_EXPECT_TRUE(spec != nullptr);
        if (!spec) {
            return false;
        }
        for (const auto& p : spec->params) {
            if (p.name == param) {
                return true;
            }
        }
        return false;
    };
    XX_TEST_EXPECT_FALSE(specHasParam("input.send", "sessionId"));
    XX_TEST_EXPECT_FALSE(specHasParam("input.cancel", "sessionId"));
    XX_TEST_EXPECT_FALSE(specHasParam("input.queue.list", "sessionId"));
    XX_TEST_EXPECT_FALSE(specHasParam("input.queue.clear", "sessionId"));
    XX_TEST_EXPECT_FALSE(specHasParam("input.queue.remove", "sessionId"));
    XX_TEST_EXPECT_FALSE(specHasParam("input.queue.run_next", "sessionId"));
    XX_TEST_EXPECT_FALSE(specHasParam("model.list", "id"));
    XX_TEST_EXPECT_FALSE(specHasParam("model.select", "sessionId"));
    XX_TEST_EXPECT_FALSE(specHasParam("model.add", "sessionId"));
    XX_TEST_EXPECT_FALSE(specHasParam("session.rename", "id"));
    XX_TEST_EXPECT_FALSE(specHasParam("session.compact", "id"));
    XX_TEST_EXPECT_FALSE(specHasParam("session.context", "id"));
    XX_TEST_EXPECT_FALSE(specHasParam("session.stats", "id"));
    XX_TEST_EXPECT_FALSE(specHasParam("async.list", "id"));

    // 没有确认档: 原先挂在这一档的命令改为 local
    auto respondSpec = fx->plane->commands().find("interrupt.respond");
    XX_TEST_EXPECT_TRUE(respondSpec != nullptr);
    if (respondSpec != nullptr) {
        XX_TEST_EXPECT_TRUE(respondSpec->safety == agentxx::control::CommandSafety::Local);
    }
    auto lanSendSpec = fx->plane->commands().find("lan.send");
    XX_TEST_EXPECT_TRUE(lanSendSpec != nullptr);
    if (lanSendSpec != nullptr) {
        XX_TEST_EXPECT_TRUE(lanSendSpec->safety == agentxx::control::CommandSafety::Local);
    }

    // 根级命令在没选会话时也能用 (有就用)
    fx->plane->setDefaultSessionId("");
    auto perm = co_await runControlCommand(fx, "permission.get_state");
    XX_TEST_EXPECT_TRUE(perm.ok);
    XX_TEST_EXPECT_TRUE(perm.data.value("available", false));
    auto models = co_await runControlCommand(fx, "model.list");
    XX_TEST_EXPECT_TRUE(models.ok);
    XX_TEST_EXPECT_EQ(models.data.value("current", std::string{}), std::string{kModelName});
    XX_TEST_EXPECT_TRUE(models.data.contains("models") && models.data["models"].is_array());

    // 需要会话的命令仍然要求已有会话
    auto stats = co_await runControlCommand(fx, "session.stats");
    XX_TEST_EXPECT_FALSE(stats.ok);
    XX_TEST_EXPECT_EQ(stats.code, std::string{agentxx::control::CommandError::SessionNotFound});

    // 没有选中会话时 input.send 新建一个并记为默认会话
    fx->provider->pushText("auto session reply");
    auto sent = co_await runControlCommand(fx, "input.send", {{"text", "hi"}});
    XX_TEST_EXPECT_TRUE(sent.ok);
    const auto createdSession = sent.data.value("session", std::string{});
    XX_TEST_EXPECT_TRUE(createdSession.starts_with("sess-"));
    XX_TEST_EXPECT_EQ(fx->plane->defaultSessionId(), createdSession);

    dropFixture(fx);
    co_return;
}

/// 发现的设备表: 写时置脏、读时缓存去重排序, 探测与清理只看表内容
void testDeviceTable() {
    using Table  = agentxx::control::DeviceTable;
    using Device = Table::Device;
    Table table;
    XX_TEST_EXPECT_TRUE(table.devices().empty());

    table.upsert("inst-a", [](Device& d) {
        d.cid        = "cid-a";
        d.name       = "A";
        d.address    = "10.0.0.2";
        d.port       = 7007;
        d.lastSeenMs = 200;
    });
    table.upsert("inst-b", [](Device& d) {
        d.cid        = "cid-b";
        d.name       = "B";
        d.address    = "10.0.0.3";
        d.port       = 7008;
        d.lastSeenMs = 300;
    });
    auto list = table.devices();
    XX_TEST_EXPECT_EQ(list.size(), size_t{2});
    XX_TEST_EXPECT_EQ(list[0].cid, std::string{"cid-b"});
    XX_TEST_EXPECT_EQ(list[1].cid, std::string{"cid-a"});

    // 手工设备: 与已知地址重复的不重复加入, 新项按时间插入排序
    agentxx::control::ManualPeer dup;
    dup.address   = "10.0.0.2";
    dup.name      = "dup";
    dup.addedAtMs = 100;
    agentxx::control::ManualPeer manual;
    manual.address   = "10.0.0.9:7007";
    manual.name      = "M";
    manual.addedAtMs = 250;
    table.setManualPeers({dup, manual});
    list = table.devices();
    XX_TEST_EXPECT_EQ(list.size(), size_t{3});
    XX_TEST_EXPECT_EQ(list[0].cid, std::string{"cid-b"});
    XX_TEST_EXPECT_EQ(list[1].cid, std::string{"manual:10.0.0.9:7007"});
    XX_TEST_EXPECT_TRUE(list[1].manual);
    XX_TEST_EXPECT_EQ(list[2].cid, std::string{"cid-a"});

    // touch 刷新可见时间后重排; updateExisting 只更新已有项
    XX_TEST_EXPECT_TRUE(table.touch("inst-a", 400));
    XX_TEST_EXPECT_FALSE(table.touch("no-such", 400));
    list = table.devices();
    XX_TEST_EXPECT_EQ(list[0].cid, std::string{"cid-a"});
    XX_TEST_EXPECT_EQ(list[0].lastSeenMs, int64_t{400});
    table.updateExisting("inst-b", [](Device& d) {
        d.port = 7010;
    });
    table.updateExisting("missing", [](Device&) {});
    XX_TEST_EXPECT_EQ(table.devices().size(), size_t{3});

    // probeTargets: 跳过已离线 / 刚见过 / 没端口的, 并按上限截断
    auto targets = table.probeTargets(1000, 500, 10);
    XX_TEST_EXPECT_EQ(targets.size(), size_t{2});
    XX_TEST_EXPECT_EQ(targets[0].second, std::string{"10.0.0.2:7007"});
    XX_TEST_EXPECT_EQ(targets[1].second, std::string{"10.0.0.3:7010"});
    XX_TEST_EXPECT_EQ(table.probeTargets(1000, 800, 10).size(), size_t{0});
    table.upsert("inst-c", [](Device& d) {
        d.cid        = "cid-c";
        d.address    = "10.0.0.4";
        d.port       = 7009;
        d.lastSeenMs = 399;
    });
    XX_TEST_EXPECT_EQ(table.probeTargets(1000, 500, 1).size(), size_t{1});

    // cleanup: 超过离线时长标 offline, 超过忘记时长从表里删掉
    table.cleanup(1000, 300, 900);
    list = table.devices();
    XX_TEST_EXPECT_EQ(list.size(), size_t{4});
    for (const auto& device : list) {
        if (!device.manual) {
            XX_TEST_EXPECT_TRUE(device.offline);
        }
    }
    XX_TEST_EXPECT_EQ(table.probeTargets(1000, 0, 10).size(), size_t{0});
    table.cleanup(2000, 300, 1200);
    list = table.devices();
    // 手工项不会被清理; 被发现项删掉后, 之前因地址重复隐藏的手工项重新出现
    XX_TEST_EXPECT_EQ(list.size(), size_t{2});
    XX_TEST_EXPECT_EQ(list[0].cid, std::string{"manual:10.0.0.9:7007"});
    XX_TEST_EXPECT_EQ(list[1].cid, std::string{"manual:10.0.0.2"});
    XX_TEST_EXPECT_TRUE(list[0].manual);
    XX_TEST_EXPECT_TRUE(list[1].manual);

    // 设备转 JSON 与 appType 名称
    XX_TEST_EXPECT_EQ(
        std::string{Device::appTypeName(1)},
        std::string{"musicxx"}
    );
    XX_TEST_EXPECT_EQ(std::string{Device::appTypeName(9)}, std::string{"unknown"});
    Device sample;
    sample.cid      = "cid-x";
    sample.appType  = 3;
    sample.port     = 7007;
    sample.capabilities = {"agent"};
    const auto json = sample.toJson();
    XX_TEST_EXPECT_EQ(json.value("appName", std::string{}), std::string{"agentxx"});
    XX_TEST_EXPECT_EQ(json.value("port", 0), 7007);
    XX_TEST_EXPECT_EQ(
        json.value("capabilities", utilxx_base::Json::array()).size(),
        size_t{1}
    );
}

/// 控制面两个存储: 安全写盘, 读失败不当成空表覆盖原内容
void testControlStores() {
    const auto dir = makeTempDir();

    // ---- PeerStore: 原子写盘与重新加载 ----
    {
        agentxx::control::PeerStore store(dir);
        XX_TEST_EXPECT_TRUE(store.addManualPeer("192.168.1.20:7007", "台式机"));
        XX_TEST_EXPECT_TRUE(store.addManualPeer("192.168.1.20:7007", "重复地址"));
        agentxx::control::PeerCredential cred;
        cred.cid      = "cid-1";
        cred.token    = "tok-1";
        cred.address  = "192.168.1.21:7007";
        cred.app      = "agentxx";
        cred.lastPort = 7007;
        XX_TEST_EXPECT_TRUE(store.saveCredential(cred));
        XX_TEST_EXPECT_FALSE(store.removeCredential("cid-missing"));
        XX_TEST_EXPECT_EQ(store.manualPeers().size(), size_t{1});
        XX_TEST_EXPECT_EQ(store.credentials().size(), size_t{1});
        const auto path = fs::path{store.path()};
        XX_TEST_EXPECT_TRUE(fs::exists(path));
        XX_TEST_EXPECT_FALSE(fs::exists(path.string() + ".tmp"));
        const auto text = readWholeFile(path);
        XX_TEST_EXPECT_TRUE(text.find("192.168.1.20:7007") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("tok-1") != std::string::npos);

        // 新实例从文件读回, 并按 cid 更新 / 删除
        agentxx::control::PeerStore again(dir);
        XX_TEST_EXPECT_EQ(again.manualPeers().size(), size_t{1});
        XX_TEST_EXPECT_EQ(again.manualPeers()[0].name, std::string{"台式机"});
        auto found = again.credential("cid-1");
        XX_TEST_EXPECT_TRUE(found.has_value());
        if (found.has_value()) {
            XX_TEST_EXPECT_EQ(found->token, std::string{"tok-1"});
            XX_TEST_EXPECT_EQ(found->lastPort, uint16_t{7007});
        }
        cred.token = "tok-2";
        XX_TEST_EXPECT_TRUE(again.saveCredential(cred));
        XX_TEST_EXPECT_EQ(again.credentials().size(), size_t{1});
        auto updated = again.credential("cid-1");
        XX_TEST_EXPECT_TRUE(updated.has_value());
        if (updated.has_value()) {
            XX_TEST_EXPECT_EQ(updated->token, std::string{"tok-2"});
        }
        XX_TEST_EXPECT_TRUE(again.removeManualPeer("192.168.1.20:7007"));
        XX_TEST_EXPECT_FALSE(again.removeManualPeer("192.168.1.20:7007"));
        XX_TEST_EXPECT_EQ(again.manualPeers().size(), size_t{0});
    }
    // 损坏的 peers.json: 读为空, 写操作拒绝且不覆盖原文件
    {
        const auto path = (fs::path{dir} / "control" / "peers.json").string();
        {
            std::ofstream out{path, std::ios::binary | std::ios::trunc};
            out << "{not json";
        }
        agentxx::control::PeerStore store(dir);
        XX_TEST_EXPECT_EQ(store.manualPeers().size(), size_t{0});
        XX_TEST_EXPECT_FALSE(store.addManualPeer("192.168.1.30:7007"));
        XX_TEST_EXPECT_FALSE(store.saveCredential(agentxx::control::PeerCredential{
            "cid-x", "tok-x", {}, {}, 0, 0
        }));
        XX_TEST_EXPECT_EQ(readWholeFile(path), std::string{"{not json"});
    }

    // ---- RemoteTokenStore: 保存 / 重新加载 / 损坏时不覆盖 ----
    {
        const auto dbPath = (fs::path{dir} / "global.db").string();
        auto       db     = std::make_shared<agentxx::util::SettingsDb>(dbPath);
        agentxx::control::RemoteTokenStore store;
        store.attach(db);
        const auto token = store.issue("测试设备", "full");
        XX_TEST_EXPECT_FALSE(token.id.empty());
        XX_TEST_EXPECT_FALSE(token.token.empty());
        XX_TEST_EXPECT_EQ(store.list().size(), size_t{1});
        auto found = store.findByToken(token.token);
        XX_TEST_EXPECT_TRUE(found.has_value());
        if (found.has_value()) {
            XX_TEST_EXPECT_EQ(found->id, token.id);
            XX_TEST_EXPECT_EQ(found->scope, std::string{"full"});
            XX_TEST_EXPECT_EQ(found->name, std::string{"测试设备"});
        }
        XX_TEST_EXPECT_FALSE(store.revoke("no-such"));
        XX_TEST_EXPECT_TRUE(store.revoke(token.id));
        XX_TEST_EXPECT_EQ(store.list().size(), size_t{0});

        // 持久化在库里: 新实例读到同一枚令牌
        auto reloadedDb = std::make_shared<agentxx::util::SettingsDb>(dbPath);
        agentxx::control::RemoteTokenStore reloaded;
        reloaded.attach(reloadedDb);
        XX_TEST_EXPECT_EQ(reloaded.list().size(), size_t{0});
        const auto issued = reloaded.issue("再次", "chat");
        XX_TEST_EXPECT_FALSE(issued.id.empty());
        auto reloadedAgain = std::make_shared<agentxx::util::SettingsDb>(dbPath);
        agentxx::control::RemoteTokenStore reopened;
        reopened.attach(reloadedAgain);
        XX_TEST_EXPECT_EQ(reopened.list().size(), size_t{1});
        auto reopenedFound = reopened.findByToken(issued.token);
        XX_TEST_EXPECT_TRUE(reopenedFound.has_value());
        if (reopenedFound.has_value()) {
            XX_TEST_EXPECT_EQ(reopenedFound->id, issued.id);
            XX_TEST_EXPECT_EQ(reopenedFound->scope, std::string{"chat"});
        }

        // 损坏内容: 读为空, 签发 / 撤销失败且不改库里的内容
        auto corruptDb = std::make_shared<agentxx::util::SettingsDb>(dbPath);
        XX_TEST_EXPECT_TRUE(corruptDb->set("control.peer.tokens", "{broken"));
        agentxx::control::RemoteTokenStore corrupt;
        corrupt.attach(corruptDb);
        XX_TEST_EXPECT_EQ(corrupt.list().size(), size_t{0});
        XX_TEST_EXPECT_FALSE(corrupt.findByToken(issued.token).has_value());
        const auto bad = corrupt.issue("坏表", "chat");
        XX_TEST_EXPECT_TRUE(bad.id.empty());
        XX_TEST_EXPECT_TRUE(bad.token.empty());
        XX_TEST_EXPECT_FALSE(corrupt.revoke(issued.id));
        auto verifyDb = std::make_shared<agentxx::util::SettingsDb>(dbPath);
        XX_TEST_EXPECT_EQ(
            verifyDb->get("control.peer.tokens").value_or(std::string{}),
            std::string{"{broken"}
        );
    }

    std::error_code ec;
    fs::remove_all(dir, ec);
}

/// 错误码清单只有一份; 参数声明检查 default / enum / minimum / maximum
void testCommandParamValidation() {
    constexpr size_t kExpectedErrorCodeCount = 11;
    XX_TEST_EXPECT_EQ(std::size(agentxx::control::kCommandErrorCodes), kExpectedErrorCodeCount);
    std::set<std::string> seenCodes;
    for (std::string_view code : agentxx::control::kCommandErrorCodes) {
        XX_TEST_EXPECT_FALSE(code.empty());
        seenCodes.insert(std::string{code});
    }
    XX_TEST_EXPECT_EQ(seenCodes.size(), kExpectedErrorCodeCount);

    // JSON 小工具: 结果文本转 JSON 与宽松解析的兑底
    XX_TEST_EXPECT_EQ(agentxx::control::jsonOrString("{\"a\":1}").value("a", 0), 1);
    XX_TEST_EXPECT_EQ(agentxx::control::jsonOrString("123").get<int>(), 123);
    XX_TEST_EXPECT_TRUE(agentxx::control::jsonOrString("").is_null());
    const auto plain = agentxx::control::jsonOrString("plain text");
    XX_TEST_EXPECT_TRUE(plain.is_string());
    XX_TEST_EXPECT_EQ(plain.get<std::string>(), std::string{"plain text"});
    utilxx_base::Json fallback = utilxx_base::Json::object();
    fallback["f"]             = 1;
    XX_TEST_EXPECT_EQ(agentxx::control::parseJsonLoose("{\"x\":true}").value("x", false), true);
    XX_TEST_EXPECT_EQ(agentxx::control::parseJsonLoose("{bad", fallback).value("f", 0), 1);
    XX_TEST_EXPECT_EQ(agentxx::control::parseJsonLoose("", fallback).value("f", 0), 1);
    XX_TEST_EXPECT_EQ(agentxx::control::parseJsonLoose("null", fallback).value("f", 0), 1);
    XX_TEST_EXPECT_EQ(agentxx::control::parseJsonLoose("[1,2]")[1].get<int>(), 2);

    // Retry-After 按实际等待时间向上取整, 至少 1 秒
    XX_TEST_EXPECT_EQ(agentxx::control::retryAfterSeconds(0), int64_t{1});
    XX_TEST_EXPECT_EQ(agentxx::control::retryAfterSeconds(1), int64_t{1});
    XX_TEST_EXPECT_EQ(agentxx::control::retryAfterSeconds(1000), int64_t{1});
    XX_TEST_EXPECT_EQ(agentxx::control::retryAfterSeconds(1001), int64_t{2});
    XX_TEST_EXPECT_EQ(agentxx::control::retryAfterSeconds(59999), int64_t{60});
    {
        agentxx::control::ControlAuth auth;
        int64_t                         waitMs = 0;
        XX_TEST_EXPECT_TRUE(auth.allowRateLimited("retry-after-probe", 1, &waitMs));
        XX_TEST_EXPECT_FALSE(auth.allowRateLimited("retry-after-probe", 1, &waitMs));
        XX_TEST_EXPECT_TRUE(waitMs > 0 && waitMs <= 60000);
        const auto seconds = agentxx::control::retryAfterSeconds(waitMs);
        XX_TEST_EXPECT_TRUE(seconds >= 1 && seconds <= 60);
    }

    // 参数声明转 JSON Schema: 默认值、枚举、上下限都写进自描述
    agentxx::control::CommandParam level;
    level.name         = "level";
    level.type         = "string";
    level.summary      = "等级";
    level.required     = true;
    level.defaultValue = "info";
    level.enumValues   = utilxx_base::Json::array({"info", "warn"});
    const auto levelSchema = level.toSchema();
    XX_TEST_EXPECT_EQ(levelSchema.value("type", std::string{}), std::string{"string"});
    XX_TEST_EXPECT_EQ(levelSchema.value("description", std::string{}), std::string{"等级"});
    XX_TEST_EXPECT_EQ(levelSchema.value("default", std::string{}), std::string{"info"});
    XX_TEST_EXPECT_TRUE(levelSchema.contains("enum") && levelSchema["enum"].size() == 2);

    agentxx::control::CommandParam retries;
    retries.name    = "retries";
    retries.type    = "integer";
    retries.minimum = 0.0;
    retries.maximum = 3.0;
    const auto retriesSchema = retries.toSchema();
    XX_TEST_EXPECT_EQ(retriesSchema.value("minimum", -1.0), 0.0);
    XX_TEST_EXPECT_EQ(retriesSchema.value("maximum", -1.0), 3.0);
    XX_TEST_EXPECT_FALSE(retriesSchema.contains("default"));
    XX_TEST_EXPECT_FALSE(retriesSchema.contains("enum"));

    agentxx::control::CommandParam dryRun;
    dryRun.name = "dryRun";
    dryRun.type = "boolean";

    agentxx::control::CommandSpec spec;
    spec.name   = "test.param";
    spec.safety = agentxx::control::CommandSafety::RemoteSafe;
    spec.source = "test";
    spec.params = {level, retries, dryRun};

    const auto fullSchema = spec.paramsSchema();
    XX_TEST_EXPECT_EQ(fullSchema.value("type", std::string{}), std::string{"object"});
    XX_TEST_EXPECT_TRUE(fullSchema.contains("required") && fullSchema["required"].size() == 1);
    XX_TEST_EXPECT_EQ(fullSchema["required"][0].get<std::string>(), std::string{"level"});
    XX_TEST_EXPECT_TRUE(fullSchema["properties"].contains("retries"));
    XX_TEST_EXPECT_FALSE(fullSchema["properties"]["dryRun"].contains("default"));

    auto checkBad = [&spec](const utilxx_base::Json& args, std::string_view expectField) {
        std::string code;
        std::string message;
        std::string field;
        const bool  valid = agentxx::control::validateCommandArgs(spec, args, code, message, field);
        XX_TEST_EXPECT_FALSE(valid);
        XX_TEST_EXPECT_EQ(code, std::string{agentxx::control::CommandError::InvalidArgs});
        XX_TEST_EXPECT_EQ(field, std::string{expectField});
        XX_TEST_EXPECT_FALSE(message.empty());
    };
    auto checkOk = [&spec](const utilxx_base::Json& args) {
        std::string code;
        std::string message;
        std::string field;
        XX_TEST_EXPECT_TRUE(agentxx::control::validateCommandArgs(spec, args, code, message, field));
        XX_TEST_EXPECT_TRUE(code.empty());
        XX_TEST_EXPECT_TRUE(field.empty());
    };

    checkOk(utilxx_base::Json{{"level", "warn"}});
    checkOk(utilxx_base::Json{{"level", "info"}, {"retries", 0}, {"dryRun", true}});
    checkOk(utilxx_base::Json{{"level", "info"}, {"retries", 3}});
    // 显式 null 按没给处理, 非必填参数通过
    checkOk(utilxx_base::Json{{"level", "info"}, {"retries", nullptr}});
    checkBad(utilxx_base::Json::object(), "level");
    checkBad(utilxx_base::Json{{"level", "error"}}, "level");
    checkBad(utilxx_base::Json{{"level", 5}}, "level");
    checkBad(utilxx_base::Json{{"level", "info"}, {"retries", 4}}, "retries");
    checkBad(utilxx_base::Json{{"level", "info"}, {"retries", -1}}, "retries");
    checkBad(utilxx_base::Json{{"level", "info"}, {"retries", 1.5}}, "retries");
    checkBad(utilxx_base::Json{{"level", "info"}, {"dryRun", "yes"}}, "dryRun");
    {
        std::string code;
        std::string message;
        std::string field;
        XX_TEST_EXPECT_FALSE(agentxx::control::validateCommandArgs(
            spec,
            utilxx_base::Json::array(),
            code,
            message,
            field
        ));
        XX_TEST_EXPECT_EQ(code, std::string{agentxx::control::CommandError::InvalidArgs});
        XX_TEST_EXPECT_TRUE(field.empty());
    }
}

} // namespace

// ---------------------------------------------------------------------------
// 入口
// ---------------------------------------------------------------------------
asio::awaitable<TestResult> run_control_command_tests() {
    g_cc_passed = 0;
    g_cc_failed = 0;

    EndpointIoScope endpointIoScope;
    co_await testBasicCommands();
    co_await testSessionAndInput();
    co_await testQueueAndCancel();
    co_await testPermissionInterruptAsync();
    co_await testModelCommands();
    co_await testSessionStoreCommands();
    co_await testSessionTargeting();
    co_await testEventStreamObserver();
    co_await testEventStreamServeAuth();
    testControlStores();
    testDeviceTable();
    testCommandParamValidation();
    co_await testPluginCommandPort();
    co_await testCommandRegistryConcurrentAccess();
    co_return TestResult{g_cc_passed, g_cc_failed};
}

} // namespace test
} // namespace agentxx
