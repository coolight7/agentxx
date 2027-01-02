#include "agentxx-test/fixtures/llm_simulator.h" // 本地 LLM 模拟器 startDaSimServer/g_da_sim_*
#include "agentxx-test/core/test_event_hub.h"
#include "agentxx-test/core/test_event_naming.h"
#include "agentxx-test/fixtures/coro_util.h"
#include "agentxx-test/fixtures/bounded_wait.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/session_event_target.h"
#include "agentxx/agent/session_input_sink.h"
#include "agentxx/event/events.h"
#include "agentxx/event/hub.h"
#include "agentxx/tools/subagent.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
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
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_es_passed = 0;
int g_es_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_es_passed
#define XX_TEST_FAILED g_es_failed

namespace agentxx {
namespace test {

using namespace utilxx_base;
using Json = utilxx_base::Json;

namespace {

/// 假驱动端: 记录事件投递进来的输入 (异步子代理结果落到会话时用)
class FakeSink : public agentxx::agent::SessionInputSink {
public:

    bool                     busy   = false;
    bool                     accept = true;
    std::vector<std::string> texts;
    std::vector<std::string> sources;

    bool turnActive() const override {
        return busy;
    }

    bool submitTurnInput(std::string_view text, std::string_view source, bool /*unpausePaused*/)
        override {
        if (!accept) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mu);
        texts.emplace_back(text);
        sources.emplace_back(source);
        return true;
    }

    std::string lastText() {
        std::lock_guard<std::mutex> lock(mu);
        return texts.empty() ? std::string{} : texts.back();
    }

    std::string lastSource() {
        std::lock_guard<std::mutex> lock(mu);
        return sources.empty() ? std::string{} : sources.back();
    }

    size_t count() {
        std::lock_guard<std::mutex> lock(mu);
        return texts.size();
    }

private:

    std::mutex mu;
};

/// 异步子代理夹具: 模拟 LLM + AgentHost + 一个根 CodeAgent
///
/// 整个用例的协程都跑在 `io` 上, 由 pumpIoUntil 泵送 (子代理运行期间事件队列
/// 可能为空, io_context::run() 会提前返回)
struct SubagentFixture {
    DaSimServer                                sim;
    std::shared_ptr<asio::io_context>          io;
    std::shared_ptr<agentxx::agent::AgentHost> host;
    std::shared_ptr<agentxx::agent::CodeAgent> agent;
    std::shared_ptr<FakeSink>                  sink;
    std::string                                sessionId = "parent-session";

    ~SubagentFixture() {
        sim.stop();
    }

    agentxx::agent::AgentContext* ctx() const {
        auto c = agent ? agent->getContext() : nullptr;
        return c.get();
    }

    agentxx::events::EventHub* hub() const {
        auto* c = ctx();
        return c && c->eventHub ? c->eventHub.get() : nullptr;
    }
};

/// 按夹具会话生成投递目标后登记等待
std::expected<agentxx::events::EventWait, std::string> watchSubagent(
    const std::shared_ptr<SubagentFixture>& fx,
    agentxx::events::EventWaitSpec          spec
) {
    return fx->hub()->watch(
        std::move(spec),
        agentxx::events::makeSessionEventTarget(fx->agent->getContext(), fx->sessionId)
    );
}

/// 驱动 io 直到 done 置位 (5ms 定时器保活, 见 test_agent_host.cpp)
void pumpIoUntil(const std::shared_ptr<asio::io_context>& io, const std::atomic<bool>& done) {
    if (!agentxx::test::waitIoUntil(io, done)) {
        TEST_FAIL << "pumpIoUntil timed out after 30s (event_subagent)" << std::endl;
        ++XX_TEST_FAILED;
    }
}

/// 在 io 上跑一段协程并等它结束 (其余用例都这么用, 避免线程切换)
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

/// 建夹具 + 挂根 (在 io 上完成, 内部自己泵 io)
bool buildFixture(const std::shared_ptr<SubagentFixture>& fx) {
    fx->sim                       = startDaSimServer();
    g_da_sim_response_content     = "async child result";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_request_count        = 0;

    fx->io                   = std::make_shared<asio::io_context>();
    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = "http://127.0.0.1:" + std::to_string(fx->sim.port);
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";
    cfg->permissionMode      = agentxx::agent::PermissionMode::Pass;
    cfg->llmMaxRetry         = 1;

    return runOnIo(fx->io, [fx, cfg]() -> asio::awaitable<bool> {
        agentxx::agent::AgentHost::Config hostCfg;
        hostCfg.ioCtx = fx->io;
        fx->host      = agentxx::agent::AgentHost::create(hostCfg);
        fx->agent     = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await fx->agent->init();
        fx->host->attachRoot(fx->agent);
        // 父会话 (事件投递与子代理继承总线都要用到)
        auto session       = fx->agent->getContext()->getSession(fx->sessionId);
        fx->sink           = std::make_shared<FakeSink>();
        session->inputSink = fx->sink;
        co_return true;
    });
}

asio::awaitable<void> sleepMs(int64_t ms) {
    asio::steady_timer timer(co_await asio::this_coro::executor, std::chrono::milliseconds{ms});
    AsioErrorCode      ec;
    co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
}

/// 轮询等待条件成立 (最多 timeoutMs)
asio::awaitable<bool> waitUntil(std::function<bool()> cond, int64_t timeoutMs = 4000) {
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

/// 异步任务结果事件名 (单一事件名, 靠值里的 `asyncId` 区分任务)
constexpr std::string_view kAsyncDone = "agentxx.protect.event.async.done";

} // namespace

/// 3. 工具层: 父轮次拿到 `Async started,` 文本, 结果经事件随之回到会话
/// - 子代理本身已回到同步语义, 后台执行只能经 `agentxx_async_run` (参数与直接调用一致)
asio::awaitable<void> test_async_tool_result_text() {
    auto fx = std::make_shared<SubagentFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));

    // 模型派发后会盯这个事件 (事件名固定), 结果到达时把会话叫醒
    auto* hub     = fx->hub();
    auto  watched = watchSubagent(fx, agentxx::events::EventWaitSpec{
         .event         = std::string{kAsyncDone},
         .mode          = "first",
         .delivery      = "next-step",
         .owner         = "test",
    });
    XX_TEST_EXPECT_TRUE(watched.has_value());

    // 第一次请求让模型发起后台子代理任务, 之后返回纯文本
    g_da_sim_tool_calls_remaining = 1;
    g_da_sim_tool_calls           = Json::array({
        Json{
             {"index", 0},
             {"id", "call_async_1"},
             {"type", "function"},
             {"function",
                       Json{
                           {"name", "agentxx_async_run"},
                           {"arguments",
                            R"({"tool":"agentxx_agent_run","args":{"agent_type":"agentxx.agent_task","message":"work"}})"
                 },
             }},
             },
    });

    agentxx::agent::BaseAgent::TurnResult turnResult;
    runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        turnResult = co_await fx->agent->runTurnAsync(fx->sessionId, "dispatch async", nullptr);
        co_return true;
    });

    XX_TEST_EXPECT_FALSE(turnResult.hasError);

    // 工具的返回文本 (模型看到的) 是受理提示, 不是子代理结果
    bool sawStarted = false;
    for (const auto& req : g_da_sim_requests.get()) {
        if (contains(req.dump(), "Async started,")) {
            sawStarted = true;
        }
    }
    XX_TEST_EXPECT_TRUE(sawStarted);
    XX_TEST_EXPECT_TRUE(contains(g_da_sim_last_request.get().dump(), "agentxx_agent_run"));

    // 结果事件随后到达事件中心, 会话被叫醒
    runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        co_return co_await waitUntil([&] {
            auto rec = hub->queryEvent(kAsyncDone);
            return rec.has_value() && !rec->history.empty();
        });
    });
    auto rec = hub->queryEvent(kAsyncDone);
    XX_TEST_EXPECT_TRUE(rec.has_value());
    if (rec.has_value() && !rec->history.empty()) {
        // 结果正文来自这条工具调用, 末尾附它的 agent 会话 id 行
        const auto content = rec->history.front().value.value("content", std::string{});
        XX_TEST_EXPECT_TRUE(contains(content, "async child result"));
        XX_TEST_EXPECT_TRUE(contains(content, "[agent session: "));
    }
    // 事件把父会话叫醒: 结果要么已作为输入投给驱动端 (轮次已结束), 要么已排成
    // 待注入输入 (任务跑得快、父轮次还在跑 -> next-step 排队)
    XX_TEST_EXPECT_TRUE(runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        co_return co_await waitUntil([&] {
            auto session = fx->agent->getContext()->getSession(fx->sessionId);
            return fx->sink->count() >= 1 || (session && session->pendingInputCount("event:") >= 1);
        });
    }));
    const auto pending = [&]() -> size_t {
        auto session = fx->agent->getContext()->getSession(fx->sessionId);
        return session ? session->pendingInputCount("event:") : 0;
    };
    XX_TEST_EXPECT_TRUE(fx->sink->count() >= 1 || pending() >= 1);
    if (fx->sink->count() >= 1) {
        XX_TEST_EXPECT_TRUE(contains(fx->sink->lastText(), "[Event] " + std::string{kAsyncDone}));
    }

    g_da_sim_tool_calls_remaining = -1;
    co_return;
}

/// 4. 子代理内 `agentxx_async_emit` 发布的值, 父会话能等到
/// - 子代理沿用根的一份事件中心 (父与子共一张事件表), 不另建 hub
/// - 同时确认子代理节点的上下文拿到的就是这个共享 hub, 且不是它自己创建的
asio::awaitable<void> test_subagent_emit_reaches_parent_watch() {
    auto fx = std::make_shared<SubagentFixture>();
    XX_TEST_EXPECT_TRUE(buildFixture(fx));
    auto* hub = fx->hub();
    XX_TEST_EXPECT_TRUE(hub != nullptr);

    const std::string eventName = "agentxx.agent.event.child.ping";
    // 事件先由父侧定义并允许模型工具发布 (子代理的 `agentxx_async_emit` 归属 `tool`)
    {
        agentxx::events::EventDefineSpec def;
        def.name        = eventName;
        def.owner       = "test";
        def.publishMask = agentxx::events::PublishMask::Model;
        std::string err;
        XX_TEST_EXPECT_TRUE(hub->define(def, &err));
    }
    auto watched = watchSubagent(fx, agentxx::events::EventWaitSpec{
        .event    = eventName,
        .mode     = "first",
        .delivery = "next-step",
        .owner    = "test",
    });
    XX_TEST_EXPECT_TRUE(watched.has_value());

    // 子代理脚本: 先调工具发值, 再给最终回答
    const Json emitCall = Json{
        {"index", 0},
        {"id", "call_child_emit"},
        {"type", "function"},
        {"function",
                   Json{
                       {"name", "agentxx_async_emit"},
                       {"arguments",
                        R"({"event":"agentxx.agent.event.child.ping","value":{"ok":true}})"},
                   }},
    };
    g_da_sim_response_script = std::vector<Json>{
        Json{{"content", ""}, {"tool_calls", Json::array({emitCall})}},
        Json{{"content", "child done"}},
    };
    // 让子代理在跑完前停留一会儿: 期间才能从节点表看到它的上下文
    g_da_sim_delay_ms = 80;

    struct RunState {
        bool        done     = false;
        bool        hasError = false;
        std::string content;
        std::string error;
    };
    auto state         = std::make_shared<RunState>();
    bool gotPing       = false;
    bool childSharesHub = false;
    bool childBorrowed  = false;

    runOnIo(fx->io, [&]() -> asio::awaitable<bool> {
        asio::co_spawn(
            *fx->io,
            [fx, state]() -> asio::awaitable<void> {
                agentxx::events::RequestSubagentBatch req{
                    .parentAgentName = "root",
                    .parentSessionId = fx->sessionId,
                    .cancelToken     = nullptr,
                };
                agentxx::events::SubagentBatchItem task;
                task.agentType    = "subagent_task";
                task.systemPrompt = "You are a worker.";
                task.message      = "emit a ping";
                task.resultId     = "emit-job";
                req.tasks.push_back(std::move(task));
                auto resp
                    = co_await fx->agent->getContext()
                          ->bus
                          ->request<agentxx::events::RequestSubagentBatch, agentxx::events::RespSubagentBatch>(
                              agentxx::events::Topic::Subagent,
                              std::move(req),
                              std::chrono::seconds(30)
                          );
                if (resp.has_value() && !resp->results.empty()) {
                    state->hasError = resp->results[0].hasError;
                    state->content  = resp->results[0].content;
                    state->error    = resp->results[0].errorMessage;
                } else {
                    state->hasError = true;
                    state->error    = "batch request failed";
                }
                state->done = true;
                co_return;
            },
            asio::detached
        );
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            // 子代理在运行中: 从根节点下找到它, 确认它用的就是根这份 hub
            auto nodes = fx->host->registry().childrenOf("root");
            for (const auto& node : nodes) {
                if (!node || !node->agent) {
                    continue;
                }
                auto ctx = node->agent->getContext();
                if (ctx) {
                    childSharesHub = ctx->eventHub.get() == hub;
                    childBorrowed  = !ctx->eventHubOwned;
                }
            }
            for (const auto& text : fx->sink->texts) {
                if (contains(text, "[Event] " + eventName)) {
                    gotPing = true;
                }
            }
            if (gotPing && state->done) {
                break;
            }
            co_await sleepMs(10);
        }
        co_return true;
    });

    XX_TEST_EXPECT_TRUE(gotPing);
    XX_TEST_EXPECT_TRUE(childSharesHub);
    XX_TEST_EXPECT_TRUE(childBorrowed);
    XX_TEST_EXPECT_TRUE(state->done);
    XX_TEST_EXPECT_FALSE(state->hasError);
    XX_TEST_EXPECT_TRUE(contains(state->content, "child done"));
    if (watched.has_value()) {
        auto finishedWait = hub->queryWait(watched->waitId);
        XX_TEST_EXPECT_TRUE(finishedWait.has_value());
        if (finishedWait.has_value()) {
            XX_TEST_EXPECT_TRUE(finishedWait->state == agentxx::events::WaitState::Satisfied);
        }
    }
    XX_TEST_EXPECT_TRUE(hub->queryEvent(eventName).has_value());
    if (auto rec = hub->queryEvent(eventName); rec.has_value()) {
        XX_TEST_EXPECT_EQ(rec->published, uint64_t{1});
    }
    XX_TEST_EXPECT_FALSE(hub->closed());

    g_da_sim_delay_ms        = 0;
    g_da_sim_response_script = std::vector<Json>{};
    co_return;
}

asio::awaitable<TestResult> run_event_subagent_tests() {
    TestResult result;

    co_await test_async_tool_result_text();
    co_await test_subagent_emit_reaches_parent_watch();

    result.passed = g_es_passed;
    result.failed = g_es_failed;
    co_return result;
}

} // namespace test
} // namespace agentxx
