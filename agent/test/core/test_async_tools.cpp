#include "agentxx-test/core/test_async_tools.h"
#include "agentxx-test/fixtures/llm_simulator.h"
#include "agentxx-test/fixtures/coro_util.h"
#include "agentxx-test/fixtures/bounded_wait.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/async_work.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/session_input_sink.h"
#include "agentxx/event/hub.h"
#include "agentxx/plugin/tool_registry.h"
#include "agentxx/tools/async_tools.h"
#include "agentxx/tools/tool.h"
#include "agentxx/agent/share_store_offload.h"
#include "agentxx/util/tool_result.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见)
int g_at_passed = 0;
int g_at_failed = 0;
} // namespace

#define XX_TEST_PASSED g_at_passed
#define XX_TEST_FAILED g_at_failed

namespace agentxx {
namespace test {

using namespace utilxx_base;
using Json = utilxx_base::Json;

namespace {

void pumpIoUntil(const std::shared_ptr<asio::io_context>& io, const std::atomic<bool>& done) {
    if (!agentxx::test::waitIoUntil(io, done)) {
        TEST_FAIL << "pumpIoUntil timed out after 30s (async_tools)" << std::endl;
        ++XX_TEST_FAILED;
    }
}

template<typename Fn>
bool runOnIo(const std::shared_ptr<asio::io_context>& io, Fn fn) {
    struct RunState {
        std::atomic<bool> done{false};
        std::atomic<bool> ok{false};
        std::string       error;
    };
    auto st = std::make_shared<RunState>();
    asio::co_spawn(
        *io,
        keepAliveRun([fn, st]() mutable -> asio::awaitable<void> {
            try {
                st->ok = co_await fn();
            } catch (const std::exception& e) {
                st->error = e.what();
            } catch (...) {
                st->error = "unknown exception";
            }
            st->done = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, st->done);
    if (!st->done.load()) {
        return true; // 超时已在 pumpIoUntil 计失败, 不再叠加一条
    }
    if (!st->error.empty()) {
        TEST_FAIL << "runOnIo coroutine threw: " << st->error << std::endl;
        return false;
    }
    return st->ok.load();
}

asio::awaitable<void> sleepMs(int64_t ms) {
    asio::steady_timer timer(co_await asio::this_coro::executor, std::chrono::milliseconds{ms});
    AsioErrorCode      ec;
    co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
}

/// 轮询等待条件成立 (最多 timeoutMs)
asio::awaitable<bool> waitUntil(std::function<bool()> cond, int64_t timeoutMs = 8000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) {
            co_return true;
        }
        co_await sleepMs(10);
    }
    co_return cond();
}

bool contains(std::string_view hay, std::string_view needle) {
    return hay.find(needle) != std::string_view::npos;
}

/// 假驱动端: 记录投递到会话的输入 (notify 的投递处)
class AtFakeSink : public agentxx::agent::SessionInputSink {
public:

    bool                     busy = false;
    std::vector<std::string> texts;

    bool turnActive() const override {
        return busy;
    }

    bool submitTurnInput(std::string_view text, std::string_view, bool) override {
        texts.emplace_back(text);
        return true;
    }
};

/// 投递到会话的 `[Event] <事件名>` 输入条数 (用来确认同一结果只进会话一次)
size_t countEventInputs(const std::shared_ptr<AtFakeSink>& sink, std::string_view eventName) {
    const std::string header = "[Event] " + std::string{eventName};
    size_t            count  = 0;
    for (const auto& text : sink->texts) {
        if (contains(text, header)) {
            ++count;
        }
    }
    return count;
}

/// 测试工具: 睡一段再返回固定文本 (可返回失败), 并记下收到的参数
class AtSleepTool final : public agentxx::tools::XXToolBase {
public:

    explicit AtSleepTool(std::weak_ptr<agentxx::agent::AgentContext> in_ctx) :
        XXToolBase("at_test_sleep", std::move(in_ctx), false, false, 0, false, false) {}

    neograph::ChatTool get_definition() const override {
        // 参数 schema 如实声明类型: 后台任务执行前会按它修正模型给的宽松参数
        // (见 [test_async_tool_args_normalize])
        return {
            get_name(),
            "Sleep, then answer with a fixed text.",
            neograph::json::parse(
                R"({"type":"object","properties":{"sleepMs":{"type":"integer"},"marker":{"type":"string"},"fail":{"type":"boolean"}}})"
            )
        };
    }

    asio::awaitable<agentxx::util::ToolResult> execute_async(const utilxx_base::Json& arguments
    ) override {
        {
            std::lock_guard<std::mutex> lock(mutex);
            lastArgs = arguments;
            ++calls;
        }
        const auto sleepMsArg
            = arguments.is_object() ? arguments.value("sleepMs", int64_t{0}) : int64_t{0};
        if (sleepMsArg > 0) {
            co_await sleepMs(sleepMsArg);
        }
        // 挂起之后再读一次参数: 后台协程可能在本工具的发起方 (async_work 的
        // runToolWork) 返回后才恢复执行, 参数引用必须仍然有效 ——
        // 见 [test_tool_closure_lifetime]
        {
            std::lock_guard<std::mutex> lock(mutex);
            markerAfterSleep
                = arguments.is_object() ? arguments.value("marker", std::string{}) : std::string{};
            finished = true;
        }
        if (arguments.is_object() && arguments.value("fail", false)) {
            co_return agentxx::util::ToolResult::fail("tool said no");
        }
        co_return agentxx::util::ToolResult::ok("tool says hi");
    }

    int callCount() {
        std::lock_guard<std::mutex> lock(mutex);
        return calls;
    }

    bool finishedOk() {
        std::lock_guard<std::mutex> lock(mutex);
        return finished;
    }

    std::string markerAfterSleepText() {
        std::lock_guard<std::mutex> lock(mutex);
        return markerAfterSleep;
    }

    utilxx_base::Json lastArgs = utilxx_base::Json::object();
    int               calls    = 0;
    std::mutex        mutex;

private:

    std::string markerAfterSleep;
    bool        finished = false;
};

/// 测试工具: 返回一大段多行文本 (行数够多, 超过默认的工具输出压缩阈值 2 K 字符)
/// - [autoSummary]: 是否声明自动压缩 (与 filesystem 一类工具同款标记)
class AtBigOutputTool final : public agentxx::tools::XXToolBase {
public:

    AtBigOutputTool(
        std::string_view                            in_name,
        std::weak_ptr<agentxx::agent::AgentContext> in_ctx,
        bool                                        autoSummary
    ) :
        XXToolBase(
            in_name,
            std::move(in_ctx),
            /*autoSummaryOutput=*/autoSummary,
            /*canDelayLoad=*/false,
            /*maxRetry=*/0,
            /*repeatCallCheck=*/false,
            /*supportsParallel=*/true
        ) {}

    neograph::ChatTool get_definition() const override {
        return {
            get_name(),
            "Return a long multi-line text.",
            neograph::json::parse(R"({"type":"object","properties":{}})"),
        };
    }

    asio::awaitable<agentxx::util::ToolResult> execute_async(const utilxx_base::Json&) override {
        std::string body;
        for (int i = 1; i <= 400; ++i) {
            body += fmt::format("big-output-line-{:04d} ------------------------------\n", i);
        }
        co_return agentxx::util::ToolResult::ok(std::move(body));
    }
};

/// 测试工具: 在工具体里观察"当前有效的取消令牌" (与内置/插件工具同一入口)
/// - 后台任务里执行时拿到的应该是任务自己的令牌: 前台取消轮次不该让它停下
/// - 只有任务自己被取消 (管理工具/关停) 才看得到取消
class AtTokenWatchTool final : public agentxx::tools::XXToolBase {
public:

    explicit AtTokenWatchTool(std::weak_ptr<agentxx::agent::AgentContext> in_ctx) :
        XXToolBase(
            "at_test_token_watch",
            std::move(in_ctx),
            /*autoSummaryOutput=*/false,
            /*canDelayLoad=*/false,
            /*maxRetry=*/0,
            /*repeatCallCheck=*/false,
            /*supportsParallel=*/false
        ) {}

    neograph::ChatTool get_definition() const override {
        return {
            get_name(),
            "Watch the cancel token of the current tool call for a while.",
            neograph::json::parse(
                R"({"type":"object","properties":{"watchMs":{"type":"integer"}}})"
            )
        };
    }

    asio::awaitable<agentxx::util::ToolResult>
        execute_async(const utilxx_base::Json& arguments) override {
        const auto watchMs
            = arguments.is_object() ? arguments.value("watchMs", int64_t{200}) : int64_t{200};
        auto token = agentxx::tools::getSessionCancelToken(agentContext.lock(), arguments);
        {
            std::lock_guard<std::mutex> lock(mutex);
            sawToken = token != nullptr;
        }
        const auto deadline
            = std::chrono::steady_clock::now() + std::chrono::milliseconds{watchMs};
        while (std::chrono::steady_clock::now() < deadline) {
            if (token && token->is_cancelled()) {
                std::lock_guard<std::mutex> lock(mutex);
                sawCancellation = true;
                co_return agentxx::util::ToolResult::fail("watched token canceled");
            }
            co_await sleepMs(10);
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            reachedEnd = true;
        }
        co_return agentxx::util::ToolResult::ok("watch done");
    }

    bool tokenSeen() {
        std::lock_guard<std::mutex> lock(mutex);
        return sawToken;
    }

    bool canceled() {
        std::lock_guard<std::mutex> lock(mutex);
        return sawCancellation;
    }

    bool watchedToEnd() {
        std::lock_guard<std::mutex> lock(mutex);
        return reachedEnd;
    }

    std::mutex mutex;

private:

    bool sawToken        = false;
    bool sawCancellation = false;
    bool reachedEnd      = false;
};

/// 夹具: 模拟 LLM + AgentHost + 一个根 CodeAgent + 一个真实会话 (含驱动端)
struct AtFixture {
    DaSimServer                                  sim;
    std::shared_ptr<asio::io_context>            io;
    std::shared_ptr<agentxx::agent::AgentHost>   host;
    std::shared_ptr<agentxx::agent::CodeAgent>   agent;
    std::shared_ptr<agentxx::agent::AgentConfig> cfg;
    std::shared_ptr<AtFakeSink>                  sink;
    std::shared_ptr<AtSleepTool>                 sleepTool;
    std::shared_ptr<AtTokenWatchTool>            tokenWatchTool;
    std::string                                  sessionId = "at-session";

    ~AtFixture() {
        sim.stop();
    }

    std::shared_ptr<agentxx::agent::AgentContext> ctx() const {
        return agent ? agent->getContext() : nullptr;
    }
};

bool buildFixture(const std::shared_ptr<AtFixture>& fx, size_t maxConcurrent = 3) {
    fx->sim                       = startDaSimServer();
    g_da_sim_response_content     = "async subagent result";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_request_count        = 0;

    fx->io                          = std::make_shared<asio::io_context>();
    fx->cfg                         = std::make_shared<agentxx::agent::AgentConfig>();
    fx->cfg->model.baseUrl          = "http://127.0.0.1:" + std::to_string(fx->sim.port);
    fx->cfg->model.apiKey           = "EMPTY";
    fx->cfg->model.modelName        = "test-sim";
    fx->cfg->prompt.systemPrompt    = "You are a helpful assistant.";
    fx->cfg->permissionMode         = agentxx::agent::PermissionMode::Pass;
    fx->cfg->llmMaxRetry            = 1;
    fx->cfg->enableAsyncWork        = true;
    fx->cfg->asyncWorkMaxConcurrent = maxConcurrent;

    auto              io = fx->io;
    std::atomic<bool> done{false};
    std::atomic<bool> ok{false};
    asio::co_spawn(
        *io,
        keepAliveRun([fx, &done, &ok]() -> asio::awaitable<void> {
            agentxx::agent::AgentHost::Config hostCfg;
            hostCfg.ioCtx = fx->io;
            fx->host      = agentxx::agent::AgentHost::create(hostCfg);
            fx->agent     = std::make_shared<agentxx::agent::CodeAgent>(fx->cfg);
            co_await fx->agent->init();
            fx->host->attachRoot(fx->agent);

            auto ctx = fx->agent->getContext();
            // 真实会话 + 假驱动端: notify 的投递落到 sink 里
            auto session       = ctx->sessions->getOrCreate(fx->sessionId);
            fx->sink           = std::make_shared<AtFakeSink>();
            session->inputSink = fx->sink;

            // 注册一个可后台执行的工具 (工具注册表里的工具才支持 kind=tool)
            fx->sleepTool = std::make_shared<AtSleepTool>(ctx);
            ok            = ctx->toolRegistry != nullptr
                 && ctx->toolRegistry->registerTool(fx->sleepTool->get_name(), fx->sleepTool);
            // 观察取消令牌的测试工具 (后台任务取消范围的用例)
            fx->tokenWatchTool = std::make_shared<AtTokenWatchTool>(ctx);
            ok                 = ok
                 && ctx->toolRegistry->registerTool(
                     fx->tokenWatchTool->get_name(),
                     fx->tokenWatchTool
                 );
            done = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, done);
    return ok.load();
}

/// 执行工具并把异常转成带前缀的文本 (成功/失败都返回正文)
asio::awaitable<std::string> execTool(agentxx::tools::XXToolBase& tool, Json args) {
    try {
        auto result = co_await tool.execute_async(args);
        co_return std::move(result.text);
    } catch (const std::exception& e) {
        co_return fmt::format("[threw] {}", e.what());
    }
}

/// 从返回文本里取 `id=async-N`
std::string parseAsyncId(std::string_view text) {
    const auto pos = text.find("id=");
    if (pos == std::string_view::npos) {
        return {};
    }
    auto       rest = text.substr(pos + 3);
    const auto end  = rest.find_first_of(" \n");
    return std::string{rest.substr(0, end)};
}

} // namespace

/// 1. 开始一个工具任务: 默认 notify, 结果自动投回会话
asio::awaitable<void> test_start_tool_notify_default() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool tool{fx->ctx()};
    std::string                  text;
    std::string                  asyncId;
    std::string                  ctxSessionId;
    std::string                  toolGotSessionId;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        text = co_await execTool(
            tool,
            Json{
                {"tool",      "at_test_sleep"      },
                {"args",      Json{{"sleepMs", 20}}},
                {"sessionId", fx->sessionId        },
        }
        );
        asyncId = parseAsyncId(text);
        // 等任务跑完 (结果由任务自己发事件)
        co_return co_await waitUntil([&] {
            const auto entry = fx->host->asyncWork().entryJson(asyncId);
            return entry.value("state", std::string{}) == "done";
        });
    }));

    XX_TEST_EXPECT_TRUE(text.starts_with("Async started, id="));
    XX_TEST_EXPECT_TRUE(contains(text, "tool=at_test_sleep"));
    XX_TEST_EXPECT_TRUE(contains(text, "inserted into this conversation"));
    XX_TEST_EXPECT_FALSE(asyncId.empty());

    // 任务表: done + 结果正文
    const auto entry = fx->host->asyncWork().entryJson(asyncId);
    XX_TEST_EXPECT_EQ(entry.value("kind", std::string{}), std::string{"tool"});
    XX_TEST_EXPECT_EQ(entry.value("state", std::string{}), std::string{"done"});
    XX_TEST_EXPECT_EQ(entry.value("result", std::string{}), std::string{"tool says hi"});
    // 执行层补了 sessionId (下游工具会读)
    {
        std::lock_guard<std::mutex> lock(fx->sleepTool->mutex);
        toolGotSessionId = fx->sleepTool->lastArgs.value("sessionId", std::string{});
    }
    XX_TEST_EXPECT_EQ(toolGotSessionId, fx->sessionId);

    // notify: 结果作为一条输入落到了会话
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        co_return co_await waitUntil([&] {
            return !fx->sink->texts.empty();
        });
    }));
    bool delivered = false;
    for (const auto& item : fx->sink->texts) {
        if (contains(item, "tool says hi")) {
            delivered = true;
        }
    }
    XX_TEST_EXPECT_TRUE(delivered);
    co_return;
}

/// 1b. 后台工具任务也按工具 schema 修正参数 (与前台 ToolcallWrapNode 同一套规则)
asio::awaitable<void> test_async_tool_args_normalize() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool tool{fx->ctx()};
    std::string                  text;
    std::string                  asyncId;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        text = co_await execTool(
            tool,
            Json{
                {"tool",      "at_test_sleep"},
 // 模型常见的宽松写法: 整数写字符串、字符串写数字、布尔写 "no"
                {"args",
                 Json{
                     {"sleepMs", "5"},
                     {"marker", 123},
                     {"fail", "no"},
                 }                           },
                {"sessionId", fx->sessionId  },
        }
        );
        asyncId = parseAsyncId(text);
        co_return co_await waitUntil([&] {
            const auto entry = fx->host->asyncWork().entryJson(asyncId);
            return entry.value("state", std::string{}) == "done";
        });
    }));

    XX_TEST_EXPECT_FALSE(asyncId.empty());
    // 工具收到的参数已按 schema 声明修正 (不修正的话工具会把 sleepMs 当 0,
    // marker 读不到字符串, fail 也读不到布尔)
    std::lock_guard<std::mutex> lock(fx->sleepTool->mutex);
    XX_TEST_EXPECT_TRUE(fx->sleepTool->lastArgs["sleepMs"].is_number_integer());
    XX_TEST_EXPECT_EQ(fx->sleepTool->lastArgs["sleepMs"].get<long long>(), 5LL);
    XX_TEST_EXPECT_TRUE(fx->sleepTool->lastArgs["marker"].is_string());
    XX_TEST_EXPECT_EQ(fx->sleepTool->lastArgs["marker"].get<std::string>(), std::string{"123"});
    XX_TEST_EXPECT_TRUE(fx->sleepTool->lastArgs["fail"].is_boolean());
    XX_TEST_EXPECT_EQ(fx->sleepTool->lastArgs["fail"].get<bool>(), false);
    co_return;
}

/// 2. notify=false: 只落任务表, 不打扰会话
asio::awaitable<void> test_start_notify_off() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool tool{fx->ctx()};
    std::string                  text;
    std::string                  asyncId;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        text = co_await execTool(
            tool,
            Json{
                {"tool",      "at_test_sleep"      },
                {"args",      Json{{"sleepMs", 10}}},
                {"notify",    false                },
                {"sessionId", fx->sessionId        },
        }
        );
        asyncId = parseAsyncId(text);
        co_return co_await waitUntil([&] {
            return fx->host->asyncWork().entryJson(asyncId).value("state", std::string{}) == "done";
        });
    }));
    XX_TEST_EXPECT_TRUE(text.starts_with("Async started, id="));
    XX_TEST_EXPECT_TRUE(contains(text, "No automatic notification"));
    // 给事件中心一点时间: 若误登记了等待, 会在这里投递
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        co_await sleepMs(60);
        co_return true;
    }));
    XX_TEST_EXPECT_TRUE(fx->sink->texts.empty());
    XX_TEST_EXPECT_EQ(
        fx->host->asyncWork().entryJson(asyncId).value("result", std::string{}),
        std::string{"tool says hi"}
    );
    co_return;
}

/// 3. agent 会话工具 (普通工具): 后台跑的就是 `agentxx_agent_run` 工具本身
/// - 提交时按普通工具受理 (kind=tool), 参数原样交给工具
/// - 结果与直接调用一致 (文本), 同样回到会话
asio::awaitable<void> test_start_subagent_target() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool tool{fx->ctx()};
    std::string                  text;
    std::string                  asyncId;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        text = co_await execTool(
            tool,
            Json{
                {"tool",      "agentxx_agent_run"                                           },
                {"args",      Json{{"agent_type", "agentxx.agent_task"}, {"message", "do it"}}},
                {"label",     "my worker"                                                 },
                {"sessionId", fx->sessionId                                                 },
        }
        );
        asyncId = parseAsyncId(text);
        co_return co_await waitUntil(
            [&] {
                const auto entry = fx->host->asyncWork().entryJson(asyncId);
                const auto state = entry.value("state", std::string{});
                return state == "done" || state == "failed";
            },
            30000
        );
    }));

    XX_TEST_EXPECT_TRUE(text.starts_with("Async started, id="));
    // 不再特化: 目标行是普通工具名
    XX_TEST_EXPECT_TRUE(contains(text, "tool=agentxx_agent_run"));
    const auto entry = fx->host->asyncWork().entryJson(asyncId);
    XX_TEST_EXPECT_EQ(entry.value("kind", std::string{}), std::string{"tool"});
    XX_TEST_EXPECT_EQ(entry.value("name", std::string{}), std::string{"my worker"});
    XX_TEST_EXPECT_EQ(entry.value("state", std::string{}), std::string{"done"});
    XX_TEST_EXPECT_TRUE(contains(entry.value("result", std::string{}), "async subagent result"));
    co_return;
}

/// 3b. agent 会话工具缺参数: 提交时受理, 跑工具时按工具自己的参数校验报错
asio::awaitable<void> test_start_subagent_invalid_args() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool tool{fx->ctx()};
    std::string                  textA;
    std::string                  textB;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        // 缺 message
        textA = co_await execTool(
            tool,
            Json{
                {"tool",      "agentxx_agent_run"                                           },
                {"args",      Json{{"agent_type", "agentxx.agent_task"}}                          },
                {"sessionId", fx->sessionId                                                 }
        }
        );
        // agent_type 不在已注册的名字里
        textB = co_await execTool(
            tool,
            Json{
                {"tool",      "agentxx_agent_run"                                           },
                {"args",      Json{{"agent_type", "no_such_type"}, {"message", "x"}}     },
                {"sessionId", fx->sessionId                                                 }
        }
        );
        const auto idA = parseAsyncId(textA);
        const auto idB = parseAsyncId(textB);
        if (idA.empty() || idB.empty()) {
            co_return false;
        }
        co_return co_await waitUntil(
            [&] {
                const auto stateA = fx->host->asyncWork().entryJson(idA).value("state", std::string{});
                const auto stateB = fx->host->asyncWork().entryJson(idB).value("state", std::string{});
                const auto terminal = [](const std::string& s) {
                    return s == "done" || s == "failed" || s == "canceled";
                };
                return terminal(stateA) && terminal(stateB);
            },
            30000
        );
    }));

    XX_TEST_EXPECT_TRUE(textA.starts_with("Async started, id="));
    XX_TEST_EXPECT_TRUE(textB.starts_with("Async started, id="));
    const auto entryA = fx->host->asyncWork().entryJson(parseAsyncId(textA));
    const auto entryB = fx->host->asyncWork().entryJson(parseAsyncId(textB));
    XX_TEST_EXPECT_EQ(entryA.value("state", std::string{}), std::string{"failed"});
    XX_TEST_EXPECT_TRUE(contains(entryA.value("error", std::string{}), "`message` is empty"));
    XX_TEST_EXPECT_EQ(entryB.value("state", std::string{}), std::string{"failed"});
    XX_TEST_EXPECT_TRUE(contains(entryB.value("error", std::string{}), "`agent_type` is not one of"));
    co_return;
}

/// 4. 参数与目标校验
asio::awaitable<void> test_start_errors() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool tool{fx->ctx()};
    std::vector<std::string>     texts;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        texts.push_back(co_await execTool(
            tool,
            Json{
                {"sessionId", fx->sessionId}
        }
        ));
        texts.push_back(co_await execTool(
            tool,
            Json{
                {"tool",      "at_test_sleep"},
                {"args",      "nope"         },
                {"sessionId", fx->sessionId  }
        }
        ));
        // 只能直接调用的工具 (`synchronous_only`) 不能放后台: 本工具自己就是
        texts.push_back(co_await execTool(
            tool,
            Json{
                {"tool",      "agentxx_async_run"},
                {"sessionId", fx->sessionId      }
        }
        ));
        // 不存在的工具名 (既不是内置, 也不在动态注册表里)
        texts.push_back(co_await execTool(
            tool,
            Json{
                {"tool",      "agentxx_no_such_tool"},
                {"sessionId", fx->sessionId         }
        }
        ));
        co_return true;
    }));

    XX_TEST_EXPECT_EQ(texts.size(), size_t{4});
    XX_TEST_EXPECT_TRUE(texts[0].starts_with("[threw] "));
    XX_TEST_EXPECT_TRUE(contains(texts[0], "tool"));
    XX_TEST_EXPECT_TRUE(texts[1].starts_with("[threw] "));
    XX_TEST_EXPECT_TRUE(contains(texts[1], "args"));
    XX_TEST_EXPECT_TRUE(texts[2].starts_with("[threw] "));
    XX_TEST_EXPECT_TRUE(contains(texts[2], "synchronous_only"));
    XX_TEST_EXPECT_TRUE(contains(texts[2], "cannot be started in the background"));
    XX_TEST_EXPECT_TRUE(texts[3].starts_with("[threw] "));
    XX_TEST_EXPECT_TRUE(contains(texts[3], "not available"));
    co_return;
}

/// 4a. 声明 synchronous_only 的工具: 不能经 agentxx_async_run 放后台, 直接调用照常
asio::awaitable<void> test_start_sync_only_target() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    class SyncOnlyTool final : public agentxx::tools::XXToolBase {
    public:

        explicit SyncOnlyTool(std::weak_ptr<agentxx::agent::AgentContext> in_ctx) :
            XXToolBase(
                "at_sync_only",
                std::move(in_ctx),
                /*autoSummaryOutput=*/false,
                /*canDelayLoad=*/false,
                /*maxRetry=*/0,
                /*repeatCallCheck=*/false,
                /*supportsParallel=*/false,
                agentxx::tools::LaunchMode::SynchronousOnly
            ) {}

        neograph::ChatTool get_definition() const override {
            return {
                get_name(),
                "Sync only test tool.",
                neograph::json::parse(R"({"type":"object","properties":{}})")
            };
        }

        asio::awaitable<agentxx::util::ToolResult>
            execute_async(const utilxx_base::Json&) override {
            co_return agentxx::util::ToolResult::ok("ran directly");
        }
    };

    auto        syncTool = std::make_shared<SyncOnlyTool>(fx->ctx());
    std::string text;
    std::string direct;
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        if (!fx->ctx()->toolRegistry->registerTool(syncTool->get_name(), syncTool)) {
            co_return false;
        }
        agentxx::tools::AsyncRunTool runTool{fx->ctx()};
        text = co_await execTool(
            runTool,
            Json{
                {"tool",      "at_sync_only"  },
                {"args",      Json::object()  },
                {"sessionId", fx->sessionId   },
            }
        );
        direct = co_await execTool(*syncTool, Json::object());
        co_return true;
    }));
    XX_TEST_EXPECT_EQ(syncTool->extra.at("launchMode"), std::string{"synchronous_only"});
    XX_TEST_EXPECT_TRUE(text.starts_with("[threw] "));
    XX_TEST_EXPECT_TRUE(contains(text, "synchronous_only"));
    XX_TEST_EXPECT_TRUE(contains(text, "at_sync_only"));
    XX_TEST_EXPECT_TRUE(contains(text, "cannot be started in the background"));
    XX_TEST_EXPECT_EQ(direct, std::string{"ran directly"});
    co_return;
}

/// 4b. 内置工具与其他后台任务管理工具也能后台跑
/// - 内置工具由执行图引擎持有, 不在动态工具注册表里 (以前会被拒绝)
/// - `agentxx_async_query` 这类后台任务管理工具同样放行 (只拦 `agentxx_async_run`)
asio::awaitable<void> test_start_builtin_and_async_tools() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool start{fx->ctx()};
    std::string                  shareText;
    std::string                  shareId;
    std::string                  queryText;
    std::string                  queryId;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        // 内置工具: share_store 在后台写一条
        shareText = co_await execTool(
            start,
            Json{
                {"tool",      "agentxx_share_store"                       },
                {"args",      Json{{"opt", "new"}, {"text", "bg builtin"}}},
                {"notify",    false                                       },
                {"sessionId", fx->sessionId                               },
        }
        );
        shareId = parseAsyncId(shareText);
        if (shareId.empty()) {
            co_return false;
        }
        if (!co_await waitUntil([&] {
                return fx->host->asyncWork().entryJson(shareId).value("state", std::string{}) == "done";
            })) {
            co_return false;
        }
        // 另一张后台任务管理工具: query 在后台跑
        queryText = co_await execTool(
            start,
            Json{
                {"tool",      "agentxx_async_query" },
                {"args",      Json{{"group", "all"}}},
                {"notify",    false                 },
                {"sessionId", fx->sessionId         },
        }
        );
        queryId = parseAsyncId(queryText);
        if (queryId.empty()) {
            co_return false;
        }
        co_return co_await waitUntil([&] {
            return fx->host->asyncWork().entryJson(queryId).value("state", std::string{}) == "done";
        });
    }));

    XX_TEST_EXPECT_TRUE(contains(shareText, "tool=agentxx_share_store"));
    XX_TEST_EXPECT_TRUE(contains(queryText, "tool=agentxx_async_query"));
    const auto shareEntry = fx->host->asyncWork().entryJson(shareId);
    XX_TEST_EXPECT_EQ(shareEntry.value("state", std::string{}), std::string{"done"});
    // share_store 的 new 返回 {"id":N}
    XX_TEST_EXPECT_TRUE(contains(shareEntry.value("result", std::string{}), "\"id\""));
    const auto queryEntry = fx->host->asyncWork().entryJson(queryId);
    XX_TEST_EXPECT_EQ(queryEntry.value("state", std::string{}), std::string{"done"});
    XX_TEST_EXPECT_TRUE(contains(queryEntry.value("result", std::string{}), "group=all"));
    co_return;
}

/// 4c. delayMs: 延时未到一直排队中, 到期自己起跑; 且不阻塞同队列其他任务
asio::awaitable<void> test_delay() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool   start{fx->ctx()};
    agentxx::tools::AsyncQueryTool query{fx->ctx()};
    std::string                    delayedText;
    std::string                    delayedId;
    std::string                    fastId;
    std::string                    stateWhenFastDone;
    std::string                    detailWhileDelayed;
    int64_t                        delayMsOnEntry        = 0;
    int64_t                        remainingWhileDelayed = 0;
    int                            callsWhileDelayed     = 0;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        // 延时 400ms 的任务
        delayedText = co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"     },
                {"args",      Json{{"sleepMs", 5}}},
                {"delayMs",   400                 },
                {"notify",    false               },
                {"sessionId", fx->sessionId       },
        }
        );
        delayedId = parseAsyncId(delayedText);
        // 同队列的普通任务: 不该被延时项挡住
        fastId = parseAsyncId(co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"     },
                {"args",      Json{{"sleepMs", 5}}},
                {"notify",    false               },
                {"sessionId", fx->sessionId       },
        }
        ));
        if (delayedId.empty() || fastId.empty()) {
            co_return false;
        }
        if (!co_await waitUntil([&] {
                return fx->host->asyncWork().entryJson(fastId).value("state", std::string{}) == "done";
            })) {
            co_return false;
        }
        // fast 已完成, 延时项应还在排队中
        stateWhenFastDone     = fx->host->asyncWork().entryJson(delayedId).value("state", std::string{});
        const auto entry      = fx->host->asyncWork().entryJson(delayedId);
        delayMsOnEntry        = entry.value("delayMs", int64_t{0});
        remainingWhileDelayed = entry.value("delayRemainingMs", int64_t{0});
        callsWhileDelayed     = fx->sleepTool->callCount();
        detailWhileDelayed    = co_await execTool(
            query,
            Json{
                   {"id",        delayedId    },
                   {"sessionId", fx->sessionId}
        }
        );
        // 到期后自动起跑
        co_return co_await waitUntil(
            [&] {
                return fx->host->asyncWork().entryJson(delayedId).value("state", std::string{}) == "done";
            },
            8000
        );
    }));

    XX_TEST_EXPECT_TRUE(delayedText.starts_with("Async started, id="));
    XX_TEST_EXPECT_TRUE(contains(delayedText, "Starts in"));
    XX_TEST_EXPECT_EQ(stateWhenFastDone, std::string{"queued"});
    XX_TEST_EXPECT_EQ(delayMsOnEntry, int64_t{400});
    XX_TEST_EXPECT_TRUE(remainingWhileDelayed > 0);
    XX_TEST_EXPECT_EQ(callsWhileDelayed, 1); // 只有 fast 跑过
    XX_TEST_EXPECT_TRUE(contains(detailWhileDelayed, "state=queued"));
    XX_TEST_EXPECT_TRUE(contains(detailWhileDelayed, "delay="));
    XX_TEST_EXPECT_EQ(
        fx->host->asyncWork().entryJson(delayedId).value("state", std::string{}),
        std::string{"done"}
    );
    co_return;
}

/// 4d. 等待延时中的任务: 剩余延时比 timeoutMs 长时直接给说明 (不挂到超时);
///     要提前起跑用 `agentxx_async_manager {opt:"delay", delayMs:0}`
asio::awaitable<void> test_await_delayed_task() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool     start{fx->ctx()};
    agentxx::tools::AsyncAwaitTool   awaitTool{fx->ctx()};
    agentxx::tools::AsyncManagerTool manager{fx->ctx()};
    std::string                      earlyText;
    std::string                      doneText;
    std::string                      asyncId;
    int64_t                          earlyElapsedMs = 0;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        asyncId = parseAsyncId(co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"     },
                {"args",      Json{{"sleepMs", 5}}},
                {"delayMs",   30000               },
                {"notify",    false               },
                {"sessionId", fx->sessionId       },
        }
        ));
        if (asyncId.empty()) {
            co_return false;
        }
        // 剩余延时 (30s) 远大于 timeout_ms: 不应挂到超时, 直接给说明
        const auto startedAt = std::chrono::steady_clock::now();
        earlyText            = co_await execTool(
            awaitTool,
            Json{
                           {"id",        asyncId      },
                           {"timeoutMs", 100          },
                           {"sessionId", fx->sessionId}
        }
        );
        earlyElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - startedAt
        )
                             .count();
        // 去掉延时 (经管理工具): 立即起跑, await 随后拿到结果
        (void)co_await execTool(
            manager,
            Json{
                {"opt",       "delay"               },
                {"id",        Json::array({asyncId})},
                {"delayMs",   0                     },
                {"sessionId", fx->sessionId         },
        }
        );
        doneText = co_await execTool(
            awaitTool,
            Json{
                {"id",        asyncId      },
                {"timeoutMs", 8000         },
                {"sessionId", fx->sessionId},
        }
        );
        co_return true;
    }));

    XX_TEST_EXPECT_TRUE(contains(earlyText, "state=queued"));
    XX_TEST_EXPECT_TRUE(contains(earlyText, "start delay"));
    XX_TEST_EXPECT_TRUE(contains(earlyText, "agentxx_async_manager"));
    // 说明是"直接给"的, 不是等满 timeout 后给的超时文本
    XX_TEST_EXPECT_FALSE(contains(earlyText, "await timeout"));
    XX_TEST_EXPECT_TRUE(earlyElapsedMs < 2000);
    XX_TEST_EXPECT_TRUE(contains(doneText, "tool says hi"));
    XX_TEST_EXPECT_EQ(
        fx->host->asyncWork().entryJson(asyncId).value("state", std::string{}),
        std::string{"done"}
    );
    co_return;
}

/// 5. 查询: group 六档 / id 详情 / 归属隔离
asio::awaitable<void> test_query() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool   start{fx->ctx()};
    agentxx::tools::AsyncQueryTool query{fx->ctx()};
    std::string                    fastId;
    std::string                    slowId;
    std::string                    otherId;
    std::string                    listAll;
    std::string                    listRunning;
    std::string                    listDone;
    std::string                    detail;
    std::string                    notFound = "[threw] ";
    std::string                    foreign;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto fast = co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"     },
                {"args",      Json{{"sleepMs", 5}}},
                {"notify",    false               },
                {"sessionId", fx->sessionId       },
        }
        );
        fastId    = parseAsyncId(fast);
        auto slow = co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"       },
                {"args",      Json{{"sleepMs", 900}}},
                {"notify",    false                 },
                {"sessionId", fx->sessionId         },
        }
        );
        slowId = parseAsyncId(slow);
        // 别的会话启动的任务 (直接走容器, 验证归属隔离)
        agentxx::agent::AsyncWorkSpec spec;
        spec.kind     = agentxx::agent::AsyncWorkKind::Tool;
        spec.toolName = "at_test_sleep";
        spec.toolArgs = Json{
            {"sleepMs", 5}
        };
        spec.creatorSessionId = "other-session";
        spec.baseConfig       = fx->cfg;
        otherId               = fx->host->asyncWork().submit(std::move(spec), fx->ctx()).asyncId;

        // 等 fast 结束 (slow 仍在跑)
        co_return co_await waitUntil([&] {
            return fx->host->asyncWork().entryJson(fastId).value("state", std::string{}) == "done";
        });
    }));

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        listAll = co_await execTool(
            query,
            Json{
                {"sessionId", fx->sessionId}
        }
        );
        listRunning = co_await execTool(
            query,
            Json{
                {"group",     "running"    },
                {"sessionId", fx->sessionId}
        }
        );
        listDone = co_await execTool(
            query,
            Json{
                {"group",     "done"       },
                {"sessionId", fx->sessionId}
        }
        );
        detail = co_await execTool(
            query,
            Json{
                {"id",        slowId       },
                {"sessionId", fx->sessionId}
        }
        );
        try {
            (void)co_await query.execute_async(Json{
                {"group",     "bogus"      },
                {"sessionId", fx->sessionId}
            });
        } catch (const std::exception& e) {
            notFound = fmt::format("[threw] {}", e.what());
        }
        foreign = co_await execTool(
            query,
            Json{
                {"id",        otherId      },
                {"sessionId", fx->sessionId}
        }
        );
        co_return true;
    }));

    XX_TEST_EXPECT_TRUE(listAll.starts_with("group=all"));
    XX_TEST_EXPECT_TRUE(contains(listAll, fastId));
    XX_TEST_EXPECT_TRUE(contains(listAll, slowId));
    // 别的会话的任务不出现在本会话清单里
    XX_TEST_EXPECT_FALSE(contains(listAll, otherId));
    XX_TEST_EXPECT_TRUE(listRunning.starts_with("group=running"));
    XX_TEST_EXPECT_TRUE(contains(listRunning, slowId));
    XX_TEST_EXPECT_FALSE(contains(listRunning, fastId));
    XX_TEST_EXPECT_TRUE(listDone.starts_with("group=done"));
    XX_TEST_EXPECT_TRUE(contains(listDone, fastId));
    XX_TEST_EXPECT_FALSE(contains(listDone, slowId));
    XX_TEST_EXPECT_TRUE(detail.starts_with("id=" + slowId));
    XX_TEST_EXPECT_TRUE(contains(detail, "state=running"));
    XX_TEST_EXPECT_TRUE(contains(notFound, "group"));
    XX_TEST_EXPECT_TRUE(foreign.starts_with("[threw] "));
    XX_TEST_EXPECT_TRUE(contains(foreign, "not started by this session"));

    // 等 slow 结束: none 分组为空
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        co_return co_await waitUntil([&] {
            return fx->host->asyncWork().entryJson(slowId).value("state", std::string{}) == "done";
        });
    }));
    std::string listNone;
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        listNone = co_await execTool(
            query,
            Json{
                {"group",     "canceled"   },
                {"sessionId", fx->sessionId}
        }
        );
        co_return true;
    }));
    XX_TEST_EXPECT_TRUE(contains(listNone, "matched=0"));
    co_return;
}

/// 6. 阻塞等待: 已完成立即返回 / 运行中等到结果 / 超时给说明
asio::awaitable<void> test_await() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool   start{fx->ctx()};
    agentxx::tools::AsyncAwaitTool awaitTool{fx->ctx()};
    std::string                    finishedId;
    std::string                    runningId;
    std::string                    doneText;
    std::string                    runningText;
    std::string                    timeoutText;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto a = co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"     },
                {"args",      Json{{"sleepMs", 5}}},
                {"notify",    false               },
                {"sessionId", fx->sessionId       }
        }
        );
        finishedId = parseAsyncId(a);
        auto b     = co_await execTool(
            start,
            Json{
                    {"tool",      "at_test_sleep"       },
                    {"args",      Json{{"sleepMs", 200}}},
                    {"notify",    false                 },
                    {"sessionId", fx->sessionId         }
        }
        );
        runningId = parseAsyncId(b);
        co_return co_await waitUntil([&] {
            return fx->host->asyncWork().entryJson(finishedId).value("state", std::string{}) == "done";
        });
    }));

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        // 已结束: 直接给任务表结果, 不再挂等待
        doneText = co_await execTool(
            awaitTool,
            Json{
                {"id",        finishedId   },
                {"sessionId", fx->sessionId}
        }
        );
        // 运行中: 等到结果 (200ms)
        runningText = co_await execTool(
            awaitTool,
            Json{
                {"id",         runningId    },
                {"timeout_ms", 5000         },
                {"sessionId",  fx->sessionId}
        }
        );
        co_return true;
    }));

    XX_TEST_EXPECT_TRUE(doneText.starts_with("id=" + finishedId));
    XX_TEST_EXPECT_TRUE(contains(doneText, "state=done"));
    XX_TEST_EXPECT_TRUE(contains(doneText, "tool says hi"));
    // 运行中等到结果: 与终态同一份渲染 (任务表条目), 不再是 `[Event]` 文本
    XX_TEST_EXPECT_TRUE(runningText.starts_with("id=" + runningId));
    XX_TEST_EXPECT_TRUE(contains(runningText, "state=done"));
    XX_TEST_EXPECT_TRUE(contains(runningText, "tool says hi"));

    // 超时: 启动一个慢任务, 只等 100ms
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto c = co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"        },
                {"args",      Json{{"sleepMs", 1500}}},
                {"notify",    false                  },
                {"sessionId", fx->sessionId          }
        }
        );
        const auto slowId = parseAsyncId(c);
        timeoutText       = co_await execTool(
            awaitTool,
            Json{
                      {"id",         slowId       },
                      {"timeout_ms", 100          },
                      {"sessionId",  fx->sessionId}
        }
        );
        fx->host->asyncWork().cancel(slowId);
        co_return true;
    }));
    XX_TEST_EXPECT_TRUE(contains(timeoutText, "[Event] await timeout"));
    XX_TEST_EXPECT_TRUE(contains(timeoutText, "waited=0s"));
    co_return;
}

/// 7. 管理工具 cancel: 单条 / id 数组 / 终态 / 归属
asio::awaitable<void> test_manager_cancel() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool     start{fx->ctx()};
    agentxx::tools::AsyncManagerTool manager{fx->ctx()};
    std::string                      idText;
    std::string                      batchText;
    std::string                      finished;
    std::string                      notFound;
    std::string                      badOpt;
    std::string                      missingId;
    std::string                      otherId;
    std::string                      foreign;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto a = co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"        },
                {"args",      Json{{"sleepMs", 3000}}},
                {"notify",    false                  },
                {"sessionId", fx->sessionId          }
        }
        );
        const auto slowId = parseAsyncId(a);
        idText            = co_await execTool(
            manager,
            Json{
                           {"opt",       "cancel"             },
                           {"id",        Json::array({slowId})},
                           {"sessionId", fx->sessionId        },
        }
        );
        auto ok = co_await waitUntil([&] {
            return fx->host->asyncWork().entryJson(slowId).value("state", std::string{}) == "canceled";
        });
        if (!ok) {
            co_return false;
        }

        // id 数组: 两条慢任务一次取消 (重复 id 只处理一次)
        std::vector<std::string> ids;
        for (int i = 0; i < 2; ++i) {
            auto r = co_await execTool(
                start,
                Json{
                    {"tool",      "at_test_sleep"        },
                    {"args",      Json{{"sleepMs", 3000}}},
                    {"notify",    false                  },
                    {"sessionId", fx->sessionId          }
            }
            );
            ids.push_back(parseAsyncId(r));
        }
        co_await waitUntil([&] {
            return fx->host->asyncWork().runningCount() >= 2;
        });
        batchText = co_await execTool(
            manager,
            Json{
                {"opt",       "cancel"                             },
                {"id",        Json::array({ids[0], ids[1], ids[0]})},
                {"sessionId", fx->sessionId                        },
        }
        );
        co_return co_await waitUntil([&] {
            return fx->host->asyncWork().runningCount() == 0;
        });
    }));

    XX_TEST_EXPECT_TRUE(idText.starts_with("opt=cancel ok=1/1"));
    XX_TEST_EXPECT_TRUE(contains(idText, "canceled"));
    // 重复 id 去重 → ok=2/2
    XX_TEST_EXPECT_TRUE(batchText.starts_with("opt=cancel ok=2/2"));

    // 已终态不能取消 (逐条报, 全失败 → 工具失败); 参数错与别会话任务
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto a = co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"     },
                {"args",      Json{{"sleepMs", 5}}},
                {"notify",    false               },
                {"sessionId", fx->sessionId       }
        }
        );
        const auto fastId = parseAsyncId(a);
        co_await waitUntil([&] {
            return fx->host->asyncWork().entryJson(fastId).value("state", std::string{}) == "done";
        });
        finished = co_await execTool(
            manager,
            Json{
                {"opt",       "cancel"             },
                {"id",        Json::array({fastId})},
                {"sessionId", fx->sessionId        }
        }
        );
        notFound = co_await execTool(
            manager,
            Json{
                {"opt",       "cancel"                   },
                {"id",        Json::array({"async-9999"})},
                {"sessionId", fx->sessionId              }
        }
        );
        badOpt = co_await execTool(
            manager,
            Json{
                {"opt",       "bogus"              },
                {"id",        Json::array({fastId})},
                {"sessionId", fx->sessionId        }
        }
        );
        missingId = co_await execTool(
            manager,
            Json{
                {"opt",       "cancel"     },
                {"sessionId", fx->sessionId}
        }
        );
        // 别的会话的任务不能管
        agentxx::agent::AsyncWorkSpec spec;
        spec.kind     = agentxx::agent::AsyncWorkKind::Tool;
        spec.toolName = "at_test_sleep";
        spec.toolArgs = Json{
            {"sleepMs", 2000}
        };
        spec.creatorSessionId = "other-session";
        spec.baseConfig       = fx->cfg;
        otherId               = fx->host->asyncWork().submit(std::move(spec), fx->ctx()).asyncId;
        foreign               = co_await execTool(
            manager,
            Json{
                              {"opt",       "cancel"              },
                              {"id",        Json::array({otherId})},
                              {"sessionId", fx->sessionId         }
        }
        );
        fx->host->asyncWork().cancel(otherId);
        co_return true;
    }));

    XX_TEST_EXPECT_TRUE(finished.starts_with("opt=cancel ok=0/1"));
    XX_TEST_EXPECT_TRUE(contains(finished, "already finished"));
    XX_TEST_EXPECT_TRUE(contains(notFound, "not found"));
    XX_TEST_EXPECT_TRUE(contains(badOpt, "opt"));
    XX_TEST_EXPECT_TRUE(contains(missingId, "id"));
    XX_TEST_EXPECT_TRUE(contains(foreign, "not started by this session"));
    co_return;
}

/// 7b. 管理工具 delay: 调大 / 归零 / 终态不可调
asio::awaitable<void> test_manager_delay() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool     start{fx->ctx()};
    agentxx::tools::AsyncManagerTool manager{fx->ctx()};
    std::string                      asyncId;
    std::string                      setText;
    std::string                      clearedText;
    std::string                      doneText;
    int64_t                          remainingWhileSet = 0;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto r = co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"     },
                {"args",      Json{{"sleepMs", 5}}},
                {"delayMs",   30000               },
                {"notify",    false               },
                {"sessionId", fx->sessionId       }
        }
        );
        asyncId = parseAsyncId(r);
        if (asyncId.empty()) {
            co_return false;
        }
        // 调大到 40s
        setText = co_await execTool(
            manager,
            Json{
                {"opt",       "delay"               },
                {"id",        Json::array({asyncId})},
                {"delayMs",   40000                 },
                {"sessionId", fx->sessionId         }
        }
        );
        remainingWhileSet = fx->host->asyncWork().entryJson(asyncId).value("delayRemainingMs", int64_t{0});
        // 归零 → 立即起跑并跑完
        clearedText = co_await execTool(
            manager,
            Json{
                {"opt",       "delay"               },
                {"id",        Json::array({asyncId})},
                {"delayMs",   0                     },
                {"sessionId", fx->sessionId         }
        }
        );
        if (!co_await waitUntil(
                [&] {
                    return fx->host->asyncWork().entryJson(asyncId).value("state", std::string{}) == "done";
                },
                8000
            )) {
            co_return false;
        }
        // 已终态: 不能再改延时
        doneText = co_await execTool(
            manager,
            Json{
                {"opt",       "delay"               },
                {"id",        Json::array({asyncId})},
                {"delayMs",   100                   },
                {"sessionId", fx->sessionId         }
        }
        );
        co_return true;
    }));

    XX_TEST_EXPECT_TRUE(setText.starts_with("opt=delay ok=1/1 delayMs=40000"));
    XX_TEST_EXPECT_TRUE(remainingWhileSet > 35000);
    XX_TEST_EXPECT_TRUE(contains(clearedText, "delay removed"));
    XX_TEST_EXPECT_TRUE(contains(doneText, "already finished"));
    co_return;
}

/// 7c. 两个任务侧时限: 排队超时 (延时不计入) / 运行超时; 以及列表的 `*` 标记
asio::awaitable<void> test_task_timeouts_and_marker() {
    auto fx = std::make_shared<AtFixture>();
    // 额度 1: 让第二个任务真的排在队列里, 才能验证排队超时
    XX_TEST_EXPECT_TRUE(buildFixture(fx, /*maxConcurrent=*/1));

    agentxx::tools::AsyncRunTool   start{fx->ctx()};
    agentxx::tools::AsyncQueryTool query{fx->ctx()};
    std::string                    queueTimeoutId;
    std::string                    runTimeoutId;
    std::string                    delayExcludedId;
    std::string                    listText;
    std::string                    detailText;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        // 占满额度 1: 一个长任务占着名额, 后面的任务只能排队
        auto blocker = co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"        },
                {"args",      Json{{"sleepMs", 1200}}},
                {"notify",    false                  },
                {"sessionId", fx->sessionId          }
        }
        );
        if (parseAsyncId(blocker).empty()) {
            co_return false;
        }
        if (!co_await waitUntil([&] {
                return fx->host->asyncWork().runningCount() == 1;
            })) {
            co_return false;
        }
        // 名额被占: 排队超时 200ms → 按 failed 收尾
        queueTimeoutId = parseAsyncId(co_await execTool(
            start,
            Json{
                {"tool",           "at_test_sleep"     },
                {"args",           Json{{"sleepMs", 5}}},
                {"queueTimeoutMs", 200                 },
                {"notify",         false               },
                {"sessionId",      fx->sessionId       },
        }
        ));
        {
            const auto snap = fx->host->asyncWork().entryJson(queueTimeoutId);
            XX_TEST_EXPECT_EQ(snap.value("queueTimeoutMs", int64_t{0}), int64_t{200});
            XX_TEST_EXPECT_EQ(snap.value("state", std::string{}), std::string{"queued"});
        }
        // 名额被占: 这条只能在队列里等, 200ms 排队时限到点 → failed
        if (!co_await waitUntil(
                [&] {
                    return fx->host->asyncWork().entryJson(queueTimeoutId).value("state", std::string{})
                           == "failed";
                },
                8000
            )) {
            co_return false;
        }
        // 运行超时: 工具睡 1500ms, runTimeoutMs = 200ms → failed
        runTimeoutId = parseAsyncId(co_await execTool(
            start,
            Json{
                {"tool",         "at_test_sleep"        },
                {"args",         Json{{"sleepMs", 1500}}},
                {"runTimeoutMs", 200                    },
                {"notify",       false                  },
                {"sessionId",    fx->sessionId          },
        }
        ));
        if (!co_await waitUntil(
                [&] {
                    return fx->host->asyncWork().entryJson(runTimeoutId).value("state", std::string{})
                           == "failed";
                },
                8000
            )) {
            co_return false;
        }
        // 延时不计入排队时限: 延时 600ms + 排队时限 200ms, 名额空闲 → 到点正常跑完
        // (若排队从受理时算起, 这条会在 200ms 被误判 queue timeout)
        delayExcludedId = parseAsyncId(co_await execTool(
            start,
            Json{
                {"tool",           "at_test_sleep"      },
                {"args",           Json{{"sleepMs", 30}}},
                {"delayMs",        600                  },
                {"queueTimeoutMs", 200                  },
                {"notify",         false                },
                {"sessionId",      fx->sessionId        },
        }
        ));
        if (!co_await waitUntil(
                [&] {
                    return fx->host->asyncWork().entryJson(delayExcludedId).value("state", std::string{})
                           == "done";
                },
                8000
            )) {
            co_return false;
        }
        // `*` 标记: 延时中的排队项
        (void)co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"     },
                {"args",      Json{{"sleepMs", 5}}},
                {"delayMs",   600000              },
                {"label",     "delayed-marker"    },
                {"notify",    false               },
                {"sessionId", fx->sessionId       },
        }
        );
        co_await waitUntil([&] {
            return fx->host->asyncWork().runningCount() == 0;
        });
        listText = co_await execTool(
            query,
            Json{
                {"group",     "queued"     },
                {"sessionId", fx->sessionId}
        }
        );
        co_return true;
    }));

    const auto queueEntry = fx->host->asyncWork().entryJson(queueTimeoutId);
    XX_TEST_EXPECT_EQ(queueEntry.value("state", std::string{}), std::string{"failed"});
    XX_TEST_EXPECT_TRUE(contains(queueEntry.value("error", std::string{}), "queue timeout"));
    const auto runEntry = fx->host->asyncWork().entryJson(runTimeoutId);
    XX_TEST_EXPECT_EQ(runEntry.value("state", std::string{}), std::string{"failed"});
    XX_TEST_EXPECT_TRUE(contains(runEntry.value("error", std::string{}), "run timeout"));
    // 延时不计入排队时限: 到点跑完, 不是 queue timeout
    const auto delayExcluded = fx->host->asyncWork().entryJson(delayExcludedId);
    XX_TEST_EXPECT_EQ(delayExcluded.value("state", std::string{}), std::string{"done"});
    XX_TEST_EXPECT_EQ(delayExcluded.value("error", std::string{}), std::string{});
    // 列表项开头带 `*`
    XX_TEST_EXPECT_TRUE(contains(listText, "* async-"));
    XX_TEST_EXPECT_TRUE(contains(listText, "delayed-marker"));
    co_return;
}

/// 8. 取消后台任务后工具仍在跑: 它捕获的参数必须仍然有效
/// - 工具执行体是 runToolWork 里 co_spawn 出去的后台协程, 取消时发起方先返回
///   (帧销毁), 工具继续跑到自己的超时
/// - 若 co_spawn 拿的是"内联调用的临时闭包"产生的 awaitable, 后台协程恢复后
///   访问闭包成员 (args/tool/state) 就是 use-after-free (实测 ASan 报 heap-use-after-free)
/// - 断言: 挂起之后再读参数仍能拿到原值 (marker 用长字符串, 让 Json 内部有堆分配,
///   悬垂读取才有实际后果)
asio::awaitable<void> test_tool_closure_lifetime() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool start{fx->ctx()};
    const std::string            marker = "marker-" + std::string(512, 'x');
    std::string                  asyncId;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto text = co_await execTool(
            start,
            Json{
                {"tool",      "at_test_sleep"                           },
                {"args",      Json{{"sleepMs", 400}, {"marker", marker}}},
                {"notify",    false                                     },
                {"sessionId", fx->sessionId                             },
        }
        );
        asyncId = parseAsyncId(text);
        if (asyncId.empty()) {
            co_return false;
        }
        // 等工具进入执行体 (此时它停在睡眠里) 再取消: 发起方 runToolWork 随即返回,
        // 工具协程稍后才会恢复
        if (!co_await waitUntil([&] {
                return fx->sleepTool->callCount() >= 1;
            })) {
            co_return false;
        }
        fx->host->asyncWork().cancel(asyncId);
        co_return co_await waitUntil([&] {
            return fx->sleepTool->finishedOk();
        });
    }));

    XX_TEST_EXPECT_TRUE(fx->sleepTool->finishedOk());
    XX_TEST_EXPECT_EQ(fx->sleepTool->markerAfterSleepText(), marker);
    co_return;
}

/// 15. 后台工具任务的结果按工具自己的声明裁剪一次, 事件投递不再二次卸载
/// - 声明了自动压缩的工具: 只有工具层那一层提示 (旧实现会再套一层事件侧提示)
/// - 没声明的工具: 与前台调用一致, 原样给出
asio::awaitable<void> test_tool_result_offloaded_once() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    // 两个大输出工具: 一个声明自动压缩, 一个不声明
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto ctx = fx->ctx();
        auto big
            = std::make_shared<AtBigOutputTool>("at_test_big_summary", ctx, /*autoSummary=*/true);
        auto raw = std::make_shared<AtBigOutputTool>("at_test_big_raw", ctx, /*autoSummary=*/false);
        co_return ctx->toolRegistry->registerTool(big->get_name(), big)
            && ctx->toolRegistry->registerTool(raw->get_name(), raw);
    }));

    const auto countOf = [](std::string_view hay, std::string_view needle) {
        size_t count = 0;
        for (size_t pos = hay.find(needle); pos != std::string_view::npos;
             pos        = hay.find(needle, pos + needle.size())) {
            ++count;
        }
        return count;
    };

    agentxx::tools::AsyncRunTool tool{fx->ctx()};

    // ---- ① 声明了自动压缩: 工具层裁剪一次, 事件侧不再叠加 ----
    std::string asyncId;
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto text = co_await execTool(
            tool,
            Json{
                {"tool",      "at_test_big_summary"},
                {"args",      Json::object()       },
                {"sessionId", fx->sessionId        },
        }
        );
        asyncId = parseAsyncId(text);
        if (asyncId.empty()) {
            co_return false;
        }
        co_return co_await waitUntil([&] {
            return fx->host->asyncWork().entryJson(asyncId).value("state", std::string{}) == "done";
        });
    }));
    XX_TEST_EXPECT_FALSE(asyncId.empty());
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        co_return co_await waitUntil([&] {
            return !fx->sink->texts.empty();
        });
    }));
    {
        std::string delivered;
        for (const auto& item : fx->sink->texts) {
            if (contains(item, "[Event] agentxx.agent.async.done")) {
                delivered = item;
            }
        }
        XX_TEST_EXPECT_FALSE(delivered.empty());
        // 恰好一个卸载提示 (工具层留下的), 编辑后的正文原样在 `content:` 段里
        XX_TEST_EXPECT_EQ(countOf(delivered, agentxx::util::kOffloadHintPrefix), size_t{1});
        XX_TEST_EXPECT_TRUE(contains(delivered, "`agentxx_share_store`"));
        XX_TEST_EXPECT_TRUE(contains(delivered, "big-output-line-0001"));
    }

    // ---- ② 没声明自动压缩: 与前台调用一致, 原样给出 (事件侧也不裁剪) ----
    fx->sink->texts.clear();
    asyncId.clear();
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto text = co_await execTool(
            tool,
            Json{
                {"tool",      "at_test_big_raw"},
                {"args",      Json::object()   },
                {"sessionId", fx->sessionId    },
        }
        );
        asyncId = parseAsyncId(text);
        if (asyncId.empty()) {
            co_return false;
        }
        co_return co_await waitUntil([&] {
            return fx->host->asyncWork().entryJson(asyncId).value("state", std::string{}) == "done";
        });
    }));
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        co_return co_await waitUntil([&] {
            return !fx->sink->texts.empty();
        });
    }));
    {
        std::string delivered;
        for (const auto& item : fx->sink->texts) {
            if (contains(item, "[Event] agentxx.agent.async.done")) {
                delivered = item;
            }
        }
        XX_TEST_EXPECT_FALSE(delivered.empty());
        XX_TEST_EXPECT_EQ(countOf(delivered, agentxx::util::kOffloadHintPrefix), size_t{0});
        XX_TEST_EXPECT_TRUE(contains(delivered, "big-output-line-0400"));
    }
    co_return;
}

/// 15. 运行中 await: 这次自动通知不插一份 (正文只有工具结果那一份)
asio::awaitable<void> test_await_single_delivery() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool   run{fx->ctx()};
    agentxx::tools::AsyncAwaitTool awaitTool{fx->ctx()};
    const std::string              asyncDone{agentxx::events::naming::kAgentAsyncDoneEvent};
    std::string                    asyncId;
    std::string                    awaitText;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto started = co_await execTool(
            run,
            Json{
                {"tool",      "at_test_sleep"      },
                {"args",      Json{{"sleepMs", 60}}},
                {"sessionId", fx->sessionId        },
        }
        );
        asyncId = parseAsyncId(started);
        if (asyncId.empty()) {
            co_return false;
        }
        // 还在跑的时候等它: 正文交给这次等待, 自动通知不再插一份
        awaitText = co_await execTool(
            awaitTool,
            Json{
                {"id",        asyncId      },
                {"sessionId", fx->sessionId}
        }
        );
        co_return true;
    }));

    XX_TEST_EXPECT_TRUE(contains(awaitText, "tool says hi"));
    // 再让事件循环跑一会儿, 确认没有任何 [Event] 结果输入
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        co_await sleepMs(150);
        co_return true;
    }));
    XX_TEST_EXPECT_EQ(countEventInputs(fx->sink, asyncDone), size_t{0});
    // 任务表保留正文 (查询/诊断要看), 与工具结果同一份来源
    const auto entry = fx->host->asyncWork().entryJson(asyncId);
    XX_TEST_EXPECT_EQ(entry.value("result", std::string{}), std::string{"tool says hi"});

    // 再等一次同一个任务: 已经结束, 直接读任务表再给一份 (工具语义, 不做去重)
    std::string again;
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        again = co_await execTool(
            awaitTool,
            Json{
                {"id",        asyncId      },
                {"sessionId", fx->sessionId}
        }
        );
        co_return true;
    }));
    XX_TEST_EXPECT_TRUE(contains(again, "tool says hi"));
    XX_TEST_EXPECT_EQ(countEventInputs(fx->sink, asyncDone), size_t{0});
    co_return;
}

/// 16. 自动通知先到之后 await: 仍然照实返回正文 (工具语义); notify=false 同理
asio::awaitable<void> test_await_after_notify_returns_body() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool   run{fx->ctx()};
    agentxx::tools::AsyncAwaitTool awaitTool{fx->ctx()};
    const std::string              asyncDone{agentxx::events::naming::kAgentAsyncDoneEvent};
    std::string                    asyncId;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto started = co_await execTool(
            run,
            Json{
                {"tool",      "at_test_sleep"      },
                {"args",      Json{{"sleepMs", 20}}},
                {"sessionId", fx->sessionId        },
        }
        );
        asyncId = parseAsyncId(started);
        if (asyncId.empty()) {
            co_return false;
        }
        // 等任务跑完并且自动通知真的投递到了会话
        co_return co_await waitUntil([&] {
            return fx->host->asyncWork().entryJson(asyncId).value("state", std::string{}) == "done"
                   && !fx->sink->texts.empty();
        });
    }));
    XX_TEST_EXPECT_EQ(countEventInputs(fx->sink, asyncDone), size_t{1});

    // 已经投递过的结果: await 是"读", 照实再给一份 (模型自己又要了一次)
    std::string awaitText;
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        awaitText = co_await execTool(
            awaitTool,
            Json{
                {"id",        asyncId      },
                {"sessionId", fx->sessionId}
        }
        );
        co_return true;
    }));
    XX_TEST_EXPECT_TRUE(contains(awaitText, "tool says hi"));
    XX_TEST_EXPECT_EQ(countEventInputs(fx->sink, asyncDone), size_t{1});

    // notify=false 的任务没有自动投递, await 照常给正文
    std::string noNotifyId;
    std::string noNotifyText;
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto started = co_await execTool(
            run,
            Json{
                {"tool",      "at_test_sleep"      },
                {"args",      Json{{"sleepMs", 10}}},
                {"notify",    false                },
                {"sessionId", fx->sessionId        },
        }
        );
        noNotifyId = parseAsyncId(started);
        if (noNotifyId.empty()) {
            co_return false;
        }
        if (!co_await waitUntil([&] {
                return fx->host->asyncWork().entryJson(noNotifyId).value("state", std::string{}) == "done";
            })) {
            co_return false;
        }
        noNotifyText = co_await execTool(
            awaitTool,
            Json{
                {"id",        noNotifyId   },
                {"sessionId", fx->sessionId}
        }
        );
        co_return true;
    }));
    XX_TEST_EXPECT_TRUE(contains(noNotifyText, "tool says hi"));
    XX_TEST_EXPECT_EQ(countEventInputs(fx->sink, asyncDone), size_t{1});
    co_return;
}

/// 17. 取消 await 的等待 (打断轮次) 只停等待, 不取消后台任务
/// - 后台工具的工具体用 [getSessionCancelToken] 拿令牌 (内置/插件工具同一入口)
/// - 该令牌必须是任务自己的: 会话轮次令牌被取消时任务继续跑完
asio::awaitable<void> test_await_cancel_keeps_task() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool   run{fx->ctx()};
    agentxx::tools::AsyncAwaitTool awaitTool{fx->ctx()};

    std::string asyncId;
    std::string awaitText;
    std::string stateWhileWaiting;
    bool        awaitFinished = false;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        auto session = fx->ctx()->sessions->get(fx->sessionId);
        if (!session) {
            co_return false;
        }
        // 模拟"一轮正在跑": 前台调用拿到的就是这枚轮次令牌
        auto turnToken = std::make_shared<neograph::graph::CancelToken>();
        session->setCancelToken(turnToken);

        asyncId = parseAsyncId(co_await execTool(
            run,
            Json{
                {"tool",      "at_test_token_watch"  },
                {"args",      Json{{"watchMs", 600}}},
                {"sessionId", fx->sessionId           },
        }
        ));
        if (asyncId.empty()) {
            co_return false;
        }
        if (!co_await waitUntil([&] {
                return fx->host->asyncWork().entryJson(asyncId).value("state", std::string{}) == "running";
            })) {
            co_return false;
        }
        // 后台等它: 本次等待会因轮次取消而退出, 任务本身不应受影响
        auto ex = co_await asio::this_coro::executor;
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                awaitText = co_await execTool(
                    awaitTool,
                    Json{
                        {"id",        asyncId      },
                        {"timeoutMs", 5000         },
                        {"sessionId", fx->sessionId},
                }
                );
                awaitFinished = true;
                co_return;
            },
            asio::detached
        );
        co_await sleepMs(60);
        // 打断这一轮 = 取消正在等的 `agentxx_async_await`
        turnToken->cancel();
        if (!co_await waitUntil([&] {
                return awaitFinished;
            }, 5000)) {
            co_return false;
        }
        stateWhileWaiting = fx->host->asyncWork().entryJson(asyncId).value("state", std::string{});
        co_return co_await waitUntil(
            [&] {
                const auto state = fx->host->asyncWork().entryJson(asyncId).value("state", std::string{});
                return state == "done" || state == "failed" || state == "canceled";
            },
            4000
        );
    }));

    // 等待被取消, 任务没被取消: 取消发生时仍在跑, 最后正常跑完
    XX_TEST_EXPECT_TRUE(contains(awaitText, "canceled"));
    XX_TEST_EXPECT_EQ(stateWhileWaiting, std::string{"running"});
    const auto entry = fx->host->asyncWork().entryJson(asyncId);
    XX_TEST_EXPECT_EQ(entry.value("state", std::string{}), std::string{"done"});
    XX_TEST_EXPECT_EQ(entry.value("result", std::string{}), std::string{"watch done"});
    // 工具体拿到的是任务令牌 (拿得到), 且没有被轮次取消影响
    XX_TEST_EXPECT_TRUE(fx->tokenWatchTool->tokenSeen());
    XX_TEST_EXPECT_FALSE(fx->tokenWatchTool->canceled());
    XX_TEST_EXPECT_TRUE(fx->tokenWatchTool->watchedToEnd());
    co_return;
}

/// 18. 管理工具取消任务: 工具体真的收到取消, 结果不再插入会话
/// - 取消会接管结果: 工具结果里已经逐条写明, 会话里不再多一条 `[Event]` 消息
/// - 广播事件照发 (插件/外部订阅者仍能看到), 任务表仍是 canceled
asio::awaitable<void> test_manager_cancel_claims_result() {
    auto fx = std::make_shared<AtFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    agentxx::tools::AsyncRunTool     run{fx->ctx()};
    agentxx::tools::AsyncManagerTool manager{fx->ctx()};
    const std::string                asyncDone{agentxx::events::naming::kAgentAsyncDoneEvent};
    std::string                      asyncId;
    std::string                      cancelText;

    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        // notify 默认开: 没人接管时结果会插回会话
        asyncId = parseAsyncId(co_await execTool(
            run,
            Json{
                {"tool",      "at_test_token_watch"   },
                {"args",      Json{{"watchMs", 5000}}},
                {"sessionId", fx->sessionId           },
        }
        ));
        if (asyncId.empty()) {
            co_return false;
        }
        if (!co_await waitUntil([&] {
                return fx->host->asyncWork().entryJson(asyncId).value("state", std::string{}) == "running";
            })) {
            co_return false;
        }
        cancelText = co_await execTool(
            manager,
            Json{
                {"opt",       "cancel"             },
                {"id",        Json::array({asyncId})},
                {"sessionId", fx->sessionId        },
        }
        );
        if (!co_await waitUntil([&] {
                return fx->host->asyncWork().entryJson(asyncId).value("state", std::string{})
                       == "canceled";
            })) {
            co_return false;
        }
        // 给工具体一点时间看到令牌被置位 (它在后台继续跑)
        co_await sleepMs(120);
        // 再给事件中心一点时间: 若误投递了, 会出现在这里
        co_await sleepMs(120);
        co_return true;
    }));

    XX_TEST_EXPECT_TRUE(cancelText.starts_with("opt=cancel ok=1/1"));
    const auto entry = fx->host->asyncWork().entryJson(asyncId);
    XX_TEST_EXPECT_EQ(entry.value("state", std::string{}), std::string{"canceled"});
    // 广播事件照发 (任务项 delivered = 是否已发布到事件中心)
    XX_TEST_EXPECT_TRUE(entry.value("delivered", false));
    // 会话里没有这条结果: 工具结果已经写明取消, 不再重复
    XX_TEST_EXPECT_EQ(countEventInputs(fx->sink, asyncDone), size_t{0});
    // 工具体确实收到了取消 (取消不再只是"停止等待")
    XX_TEST_EXPECT_TRUE(fx->tokenWatchTool->canceled());
    co_return;
}

asio::awaitable<TestResult> run_async_tools_tests() {
    TestResult result;

    co_await test_start_tool_notify_default();
    co_await test_async_tool_args_normalize();
    co_await test_start_notify_off();
    co_await test_start_subagent_target();
    co_await test_start_subagent_invalid_args();
    co_await test_start_errors();
    co_await test_start_sync_only_target();
    co_await test_start_builtin_and_async_tools();
    co_await test_delay();
    co_await test_await_delayed_task();
    co_await test_query();
    co_await test_await();
    co_await test_manager_cancel();
    co_await test_manager_delay();
    co_await test_task_timeouts_and_marker();
    co_await test_tool_closure_lifetime();
    co_await test_tool_result_offloaded_once();
    co_await test_await_single_delivery();
    co_await test_await_after_notify_returns_body();
    co_await test_await_cancel_keeps_task();
    co_await test_manager_cancel_claims_result();

    result.passed = g_at_passed;
    result.failed = g_at_failed;
    co_return result;
}

} // namespace test
} // namespace agentxx
