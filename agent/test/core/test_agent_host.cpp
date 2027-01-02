#include "agentxx-test/core/test_agent_host.h"
#include "agentxx-test/fixtures/llm_simulator.h"
#include "agentxx-test/fixtures/coro_util.h"
#include "agentxx-test/fixtures/bounded_wait.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/pending_interrupt.h"
#include "agentxx/agent/session_event_target.h"
#include "agentxx/agent/io/agent_io.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/view_replica.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/event/events.h"
#include "agentxx/feature/points_interrupt.h"
#include "agentxx/ui_desc/interrupt_presets.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/protocol/a2a_client.h"
#include "agentxx/protocol/a2a_server.h"
#include "agentxx/tools/subagent.h"
#include "agentxx/util/tool_result.h"
#include "neograph/graph/cancel.h"
#include "asio/co_spawn.hpp"
#include "asio/executor_work_guard.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx/http_server.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_host_passed = 0;
int g_host_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_host_passed
#define XX_TEST_FAILED g_host_failed

namespace agentxx {
namespace test {

namespace {

std::shared_ptr<agentxx::agent::AgentConfig> makeSimConfig(std::string_view baseUrl) {
    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = std::string{baseUrl};
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";
    // 测试内不触发权限询问
    cfg->permissionMode = agentxx::agent::PermissionMode::Pass;
    return cfg;
}

/// 驱动 io 直到 done 置位:
/// - 子代理运行期间存在外部异步等待 (mock LLM HTTP 在独立线程),
///   此时 io 事件队列可能为空, io_context::run() 会提前返回;
///   以 5ms 定时器泵送保活, 保证在飞行协程全部完成前测试帧不被销毁
void pumpIoUntil(std::shared_ptr<asio::io_context> io, const std::atomic<bool>& done) {
    if (!agentxx::test::waitIoUntil(std::move(io), done)) {
        TEST_FAIL << "pumpIoUntil timed out after 30s (agent_host)" << std::endl;
        ++XX_TEST_FAILED;
    }
}

/// 脚本化模型响应项里的一次工具调用: 调用 id / 工具名 / 参数
using HostScriptCall = std::tuple<std::string, std::string, utilxx_base::Json>;

/// 脚本化模型响应项: 正文 + 若干工具调用
utilxx_base::Json hostScriptCalls(std::string content, std::vector<HostScriptCall> calls) {
    utilxx_base::Json tcs = utilxx_base::Json::array();
    int               idx = 0;
    for (auto& [id, name, args] : calls) {
        utilxx_base::Json tc = utilxx_base::Json::object();
        tc["index"]          = idx++;
        tc["id"]             = id;
        tc["type"]           = "function";
        tc["function"]       = utilxx_base::Json{
            {"name", std::move(name)},
            {"arguments", args.dump()},
        };
        tcs.push_back(std::move(tc));
    }
    utilxx_base::Json item = utilxx_base::Json::object();
    item["content"]        = std::move(content);
    item["tool_calls"]     = std::move(tcs);
    return item;
}

/// 脚本化模型响应项: 只有正文
utilxx_base::Json hostScriptText(std::string content) {
    return utilxx_base::Json{{"content", std::move(content)}};
}

/// `agentxx_async_run` 的参数: 把一次工具调用放到后台
utilxx_base::Json
    hostAsyncRunArgs(std::string_view tool, utilxx_base::Json args, bool notify = true) {
    utilxx_base::Json out = utilxx_base::Json::object();
    out["tool"]           = std::string{tool};
    out["args"]           = std::move(args);
    out["notify"]         = notify;
    return out;
}

/// 从 `Async started, id=async-N` 的工具结果里取出后台任务 id
std::string hostAsyncIdFromText(std::string_view text) {
    constexpr std::string_view kMarker = "Async started, id=";
    const auto                 pos     = text.find(kMarker);
    if (pos == std::string_view::npos) {
        return {};
    }
    auto rest = text.substr(pos + kMarker.size());
    return std::string{rest.substr(0, rest.find_first_of(" \r\n"))};
}

/// 轮询等待条件成立 (最多 timeoutMs)
asio::awaitable<bool> hostWaitUntil(std::function<bool()> cond, int64_t timeoutMs = 20000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) {
            co_return true;
        }
        asio::steady_timer timer(co_await asio::this_coro::executor, std::chrono::milliseconds{10});
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    co_return cond();
}

/// 用例收尾: 关掉 agent, 再把插件实例的 stop/destroy 走完
///
/// 插件的 stop/destroy 是异步的 owner 路径 (派发在插件线程上): 不等它走完就析构,
/// 框架按设计保留插件上下文与 DSO (日志 `keeping plugin context and DSO loaded`),
/// 进程退出时 ASan 会把它们算成泄漏。加载过插件的用例都要在 io 还转着时 await 完这两步。
asio::awaitable<void>
    shutdownHostAgent(const std::shared_ptr<agentxx::agent::AgentHost>&  host,
                      const std::shared_ptr<agentxx::agent::BaseAgent>& agent) {
    if (agent) {
        (void)co_await agent->shutdownAsync(std::chrono::seconds{5});
    }
    if (auto mgr = host ? host->pluginHost() : nullptr) {
        (void)co_await mgr->shutdownAsync(std::chrono::seconds{15});
    }
}

} // namespace

/// 验证: AgentRegistry 基本操作 (insert/get/remove/childrenOf)
asio::awaitable<void> test_host_registry() {
    agentxx::agent::AgentRegistry reg;

    auto makeNode = [](std::string id, std::string parent) {
        auto n           = std::make_shared<agentxx::agent::AgentNode>();
        n->agentId       = id;
        n->parentAgentId = parent;
        return n;
    };

    XX_TEST_EXPECT_EQ(reg.size(), 0u);
    reg.insert(makeNode("root", ""));
    reg.insert(makeNode("a", "root"));
    reg.insert(makeNode("b", "root"));
    reg.insert(makeNode("a1", "a"));
    XX_TEST_EXPECT_EQ(reg.size(), 4u);
    XX_TEST_EXPECT_TRUE(reg.contains("a"));
    XX_TEST_EXPECT_FALSE(reg.contains("nope"));
    XX_TEST_EXPECT_TRUE(reg.get("b") != nullptr);

    auto kids = reg.childrenOf("root");
    XX_TEST_EXPECT_EQ(kids.size(), 2u);
    auto grandKids = reg.childrenOf("a");
    XX_TEST_EXPECT_EQ(grandKids.size(), 1u);
    XX_TEST_EXPECT_EQ(grandKids[0]->agentId, std::string{"a1"});

    reg.remove("b");
    XX_TEST_EXPECT_EQ(reg.size(), 3u);
    reg.clear();
    XX_TEST_EXPECT_EQ(reg.size(), 0u);

    co_return;
}

/// 验证: agent 节点容器派生子代理全流程 (根 agent 总线 service.subagent → agent 节点容器 → 独立
/// agent)
/// - 子代理使用独立 AgentContext (配置为轻量: 不建 MCP 连接)
/// - 输出 = 模拟 LLM 响应; 子代理节点运行后回收 (registry 仅剩 root)
asio::awaitable<void> test_host_spawn_e2e() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    auto cfg     = makeSimConfig(baseUrl);

    g_da_sim_response_content = "Host spawn result";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx                                   = io;
    auto                                       host = agentxx::agent::AgentHost::create(hostCfg);
    std::shared_ptr<agentxx::agent::CodeAgent> agent;
    std::expected<agentxx::events::RespSubagentBatch, std::string> resp;
    std::atomic<bool>                                              finished{false};

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            // 父会话: 供子代理继承 bus (HIL 冒泡路径)
            auto parentSession = agent->getContext()->getSession("parent-session");
            parentSession->bus
                = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);

            // [workaround] 聚合提取为具名变量, 绕过 g++ 16.1 ICE (gimplify.cc:841)
            agentxx::events::RequestSubagentBatch e2eReq{
                .parentAgentName = "root",
                .parentSessionId  = "parent-session",
                .cancelToken     = nullptr,
                .tasks           = {
                    agentxx::events::SubagentBatchItem{
                        .agentType = "subagent_task",
                        .systemPrompt = "You are a worker.",
                        .message      = "do the thing",
                        .resultId     = "call_1",
                    },
                },
            };
            resp = co_await agent->getContext()
                       ->bus->request<
                           agentxx::events::RequestSubagentBatch,
                           agentxx::events::RespSubagentBatch>(
                           agentxx::events::Topic::Subagent,
                           e2eReq,
                           std::chrono::seconds(30)
                       );
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(resp.has_value());
    if (resp.has_value()) {
        XX_TEST_EXPECT_EQ(resp->results.size(), size_t{1});
        XX_TEST_EXPECT_FALSE(resp->results[0].hasError);
        XX_TEST_EXPECT_EQ(resp->results[0].content, std::string{"Host spawn result"});
        XX_TEST_EXPECT_TRUE(!resp->results[0].agentId.empty());
    }
    // 子代理节点已回收 (仅剩 root 节点)
    XX_TEST_EXPECT_EQ(host->registry().size(), 1u);
    XX_TEST_EXPECT_TRUE(host->registry().contains("root"));
    XX_TEST_EXPECT_EQ(host->asyncWork().runningCount(), 0u);

    co_return;
}

/// 验证: 子代理的构造与运行时接线跟主 agent 一致
/// - 子代理共用容器的 io_context, 事件总线也建在它上面
///   (自建的 io_context 从不 run, 投到总线 executor 上的任务不会执行)
/// - 子代理会话登记取消令牌与跨线程取消快照, 工具与插件能查到当前会话的取消状态
asio::awaitable<void> test_host_subagent_runtime_wiring() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    auto cfg     = makeSimConfig(baseUrl);

    g_da_sim_response_content = "wiring ok";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;

    auto io = std::make_shared<asio::io_context>();

    struct CapturedWiring {
        std::shared_ptr<asio::io_context>             ioCtx;
        std::shared_ptr<agentxx::events::EventBus>    bus;
        std::shared_ptr<agentxx::agent::AgentContext> ctx;
    } captured;

    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx        = io;
    hostCfg.agentFactory = [&captured](
                               std::shared_ptr<agentxx::agent::AgentConfig> inCfg,
                               std::shared_ptr<asio::io_context>            inIoCtx,
                               std::shared_ptr<agentxx::events::EventBus>   inBus
                           ) -> std::shared_ptr<agentxx::agent::BaseAgent> {
        captured.ioCtx = inIoCtx;
        captured.bus   = inBus;
        auto subagent  = std::make_shared<agentxx::agent::CodeAgent>(
            std::move(inCfg),
            std::move(inIoCtx),
            std::move(inBus)
        );
        captured.ctx = subagent->getContext();
        return subagent;
    };
    auto host = agentxx::agent::AgentHost::create(hostCfg);

    auto token = std::make_shared<neograph::graph::CancelToken>();
    std::expected<agentxx::events::RespSubagentBatch, std::string> resp;
    std::atomic<bool>                                              finished{false};

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto rootAgent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
            co_await rootAgent->init();
            host->attachRoot(rootAgent);
            auto parentSession = rootAgent->getContext()->getSession("parent-session");
            parentSession->bus
                = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);

            agentxx::events::RequestSubagentBatch req{
                .parentAgentName = "root",
                .parentSessionId = "parent-session",
                .cancelToken     = token,
                .tasks           = {
                    agentxx::events::SubagentBatchItem{
                        .agentType    = "subagent_task",
                        .systemPrompt = "You are a worker.",
                        .message      = "say ok",
                        .resultId     = "call_wiring",
                    },
                },
            };
            resp = co_await rootAgent->getContext()
                       ->bus->request<
                           agentxx::events::RequestSubagentBatch,
                           agentxx::events::RespSubagentBatch>(
                           agentxx::events::Topic::Subagent,
                           req,
                           std::chrono::seconds(30)
                       );
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(resp.has_value());
    if (resp.has_value()) {
        XX_TEST_EXPECT_EQ(resp->results.size(), size_t{1});
        XX_TEST_EXPECT_FALSE(resp->results[0].hasError);
        XX_TEST_EXPECT_EQ(resp->results[0].content, std::string{"wiring ok"});
    }
    XX_TEST_EXPECT_TRUE(captured.ioCtx == io);
    XX_TEST_EXPECT_TRUE(captured.bus != nullptr);
    if (captured.bus) {
        XX_TEST_EXPECT_TRUE(captured.bus->executor() == io->get_executor());
    }
    XX_TEST_EXPECT_TRUE(captured.ctx != nullptr);
    if (captured.ctx) {
        const auto& sessions = captured.ctx->sessions->all();
        XX_TEST_EXPECT_EQ(sessions.size(), size_t{1});
        if (!sessions.empty()) {
            const auto& sessionId  = sessions.begin()->first;
            auto        subSession = sessions.begin()->second;
            XX_TEST_EXPECT_TRUE(subSession->getCancelToken() == token);
            auto snapshot = captured.ctx->sessionCancelSnapshot;
            XX_TEST_EXPECT_TRUE(snapshot != nullptr);
            if (snapshot) {
                XX_TEST_EXPECT_FALSE(snapshot->canceled(sessionId));
                token->cancel();
                XX_TEST_EXPECT_TRUE(snapshot->canceled(sessionId));
            }
            // 统一轮次核心: 子代理展示历史含用户输入、助手回答与轮次统计提示
            // (无 IO 端点时只写入自己的会话, 不向父会话推实时增量)
            XX_TEST_EXPECT_TRUE(subSession->io == nullptr);
            bool hasUser      = false;
            bool hasAssistant = false;
            bool hasTip       = false;
            for (const auto& vm : subSession->viewWindow()) {
                if (vm.role == agentxx::agent::ViewMessage::Role::User
                    && vm.text == "say ok") {
                    hasUser = true;
                }
                if (vm.role == agentxx::agent::ViewMessage::Role::Assistant
                    && vm.text.find("wiring ok") != std::string::npos) {
                    hasAssistant = true;
                }
                if (vm.role == agentxx::agent::ViewMessage::Role::Tip) {
                    hasTip = true;
                }
            }
            XX_TEST_EXPECT_TRUE(hasUser);
            XX_TEST_EXPECT_TRUE(hasAssistant);
            XX_TEST_EXPECT_TRUE(hasTip);
        }
    }

    g_da_sim_response_content = "";
    co_return;
}

/// 验证: 同上下文模式派生子代理 (messages 结构化原样转发 + sessionId 指定)
/// - messages 原样转发为子代理初始上下文 (含 system, 不做文本转录,
///   不插入子代理默认提示)
/// - 子代理运行在指定 thread, 强制使用父会话当前模型 (忽略子代理 config 模型)
/// - 对照: 默认模式使用独立 subagent 线程 + 配置的 subagent 模型 (不受父会话
///   运行时选择影响), 消息回退为 systemPrompt + message 文本
/// - 三者共同保证"相同上下文前缀 + 相同 threadid + 相同模型"命中 KV cache
asio::awaitable<void> test_host_spawn_same_context() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    auto cfg     = makeSimConfig(baseUrl);

    // 多模型: config 默认与父会话运行时选择区分开, 验证模型强制路径
    auto makeModel = [&](std::string name) {
        agentxx::agent::ModelConfig mc;
        mc.name      = name;
        mc.baseUrl   = baseUrl;
        mc.apiKey    = "EMPTY";
        mc.modelName = name;
        return mc;
    };
    cfg->availableModels["config-default-model"] = makeModel("config-default-model");
    cfg->availableModels["parent-model"]         = makeModel("parent-model");
    cfg->availableModels["sub-model"]            = makeModel("sub-model");
    cfg->currentModelName                        = "config-default-model";
    cfg->subagentModel                           = makeModel("sub-model");

    g_da_sim_response_content = "same-context result";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;
    g_da_sim_last_request     = utilxx_base::Json::object();
    g_da_sim_requests.clear();

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    auto host     = agentxx::agent::AgentHost::create(hostCfg);
    std::expected<agentxx::events::RespSubagentBatch, std::string> sameCtxResp;
    std::expected<agentxx::events::RespSubagentBatch, std::string> normalResp;
    std::atomic<bool>                                              finished{false};

    // 原样转发的结构化消息前缀 (模拟压缩场景: 父 system + 历史消息)
    const utilxx_base::Json prefix = utilxx_base::Json::array({
        {{"role", "system"},    {"content", "PARENT SYSTEM PROMPT"}},
        {{"role", "user"},      {"content", "user old msg"}        },
        {{"role", "assistant"}, {"content", "assistant old reply"} },
    });

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            // 父会话: 显式选择模型 (模拟用户运行时切换, 与 config 默认不同) + 供子代理继承 bus
            auto parentSession = agent->getContext()->getSession("parent-session");
            parentSession->setModelName("parent-model");
            parentSession->bus
                = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);

            // [workaround] 聚合提取为具名变量, 绕过 g++ 16.1 ICE (gimplify.cc:8406)
            agentxx::events::RequestSubagentBatch sameCtxReq{
                .parentAgentName = "root",
                .parentSessionId  = "parent-session",
                .cancelToken     = nullptr,
                .tasks           = {
                    agentxx::events::SubagentBatchItem{
                        .agentType = "subagent_task",
                        .systemPrompt = "",
                        .message      = "",
                        // 结构化消息原样转发 (可含 system, 原样转发)
                        .messages = prefix,
                        // 同上下文: 运行在父线程, 共享上下文前缀
                        .sameContextSessionId = "parent-session",
                        .resultId = "call_same_ctx",
                    },
                },
            };
            sameCtxResp = co_await agent->getContext()
                              ->bus->request<
                                  agentxx::events::RequestSubagentBatch,
                                  agentxx::events::RespSubagentBatch>(
                                  agentxx::events::Topic::Subagent,
                                  sameCtxReq,
                                  std::chrono::seconds(30)
                              );

            // 对照: 默认模式 (无 messages/sessionId) → 独立线程 + config 默认模型
            agentxx::events::RequestSubagentBatch normalReq{
                .parentAgentName = "root",
                .parentSessionId  = "parent-session",
                .cancelToken     = nullptr,
                .tasks           = {
                    agentxx::events::SubagentBatchItem{
                        .agentType   = "subagent_task",
                        .systemPrompt        = "You are a worker.",
                        .message             = "plain task",
                        .messages            = std::nullopt,
                        .sameContextSessionId  = "",
                        .tools               = std::nullopt,
                        .enableSummarization = std::nullopt,
                        .resultId            = "call_normal",
                    },
                },
            };
            normalResp = co_await agent->getContext()
                             ->bus->request<
                                 agentxx::events::RequestSubagentBatch,
                                 agentxx::events::RespSubagentBatch>(
                                 agentxx::events::Topic::Subagent,
                                 normalReq,
                                 std::chrono::seconds(30)
                             );
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    // ① 同上下文模式: 派生成功, 输出正常
    XX_TEST_EXPECT_TRUE(sameCtxResp.has_value());
    if (sameCtxResp.has_value()) {
        XX_TEST_EXPECT_EQ(sameCtxResp->results.size(), size_t{1});
        XX_TEST_EXPECT_FALSE(sameCtxResp->results[0].hasError);
        XX_TEST_EXPECT_EQ(sameCtxResp->results[0].content, std::string{"same-context result"});
    }

    // 两次请求按顺序记录: [0]=同上下文, [1]=默认对照
    XX_TEST_EXPECT_EQ(g_da_sim_requests.size(), size_t{2});
    const auto& sameCtxReqBody = g_da_sim_requests[0];
    const auto& normalReqBody  = g_da_sim_requests[1];

    // ② 模型强制: 同上下文请求使用父会话当前模型 (parent-model), 而非 config 默认
    XX_TEST_EXPECT_EQ(sameCtxReqBody.value("model", std::string{}), std::string{"parent-model"});

    // ③ 消息前缀: system 由引擎统一替换为 (子 config 拷贝自父的) systemPrompt,
    //    与父会话请求前缀一致 (这正是 KV cache 前缀一致的关键);
    //    其余消息原样转发 (无默认提示插入, 无文本转录);
    //    原样转发段以 assistant 结尾时, 引擎按与父会话相同的 repairMessages 规则
    //    补充 user "[Please continue]" (两边一致, 前缀仍命中)
    {
        const auto& reqMsgs = sameCtxReqBody["messages"];
        XX_TEST_EXPECT_TRUE(reqMsgs.is_array());
        XX_TEST_EXPECT_EQ(reqMsgs.size(), prefix.size() + 1);
        // system: 统一为 config systemPrompt (+ 附加 system prompt, 与父会话同款)
        XX_TEST_EXPECT_EQ(reqMsgs[0].value("role", std::string{}), std::string{"system"});
        XX_TEST_EXPECT_TRUE(
            reqMsgs[0].value("content", std::string{}).find("You are a helpful assistant.")
            != std::string::npos
        );
        // 其余消息原样转发
        for (size_t i = 1; i < prefix.size(); ++i) {
            XX_TEST_EXPECT_EQ(
                reqMsgs[i].value("role", std::string{}),
                prefix[i].value("role", std::string{})
            );
            XX_TEST_EXPECT_EQ(
                reqMsgs[i].value("content", std::string{}),
                prefix[i].value("content", std::string{})
            );
        }
        // 末尾: repairMessages 补齐的 user 提示 (与父会话同规则)
        XX_TEST_EXPECT_EQ(reqMsgs.back().value("role", std::string{}), std::string{"user"});
        XX_TEST_EXPECT_EQ(
            reqMsgs.back().value("content", std::string{}),
            std::string{"[Please continue]"}
        );
    }

    // ④ 对照: 默认模式独立运行 — 配置的 subagent 模型 + systemPrompt/message 文本
    //    (子代理模型在创建时固定, 不再回落到进程共享表的默认模型;
    //     system 同样被引擎替换为 config systemPrompt)
    XX_TEST_EXPECT_TRUE(normalResp.has_value());
    if (normalResp.has_value()) {
        XX_TEST_EXPECT_EQ(normalResp->results.size(), size_t{1});
        XX_TEST_EXPECT_FALSE(normalResp->results[0].hasError);
    }
    XX_TEST_EXPECT_EQ(
        normalReqBody.value("model", std::string{}),
        std::string{"sub-model"}
    );
    {
        const auto& reqMsgs = normalReqBody["messages"];
        XX_TEST_EXPECT_TRUE(reqMsgs.is_array());
        XX_TEST_EXPECT_EQ(reqMsgs.size(), size_t{2});
        XX_TEST_EXPECT_TRUE(
            reqMsgs[0].value("content", std::string{}).find("You are a helpful assistant.")
            != std::string::npos
        );
        XX_TEST_EXPECT_EQ(reqMsgs[1].value("content", std::string{}), std::string{"plain task"});
    }

    // ⑤ 回收: 子代理节点已清理 (含同上下文共享父线程场景, 不残留深度记录)
    XX_TEST_EXPECT_EQ(host->asyncWork().runningCount(), 0u);
    XX_TEST_EXPECT_EQ(host->registry().size(), 1u);

    co_return;
}

/// 验证: 独立运行的子代理保留调用方给的 system 消息 (keepProvidedSystemMessage)
/// - 模型派发的子代理靠这一项把调用会话的系统提示词固定下来, 不再按子代理配置重建
/// - 对照: 没有这个开关时 system 消息按子代理配置重建 (默认行为不变)
asio::awaitable<void> test_host_spawn_keep_provided_system() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    auto cfg     = makeSimConfig(baseUrl);

    g_da_sim_response_content = "keep system result";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;
    g_da_sim_requests.clear();

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    auto host     = agentxx::agent::AgentHost::create(hostCfg);
    std::expected<agentxx::events::RespSubagentBatch, std::string> keptResp;
    std::expected<agentxx::events::RespSubagentBatch, std::string> rebuiltResp;
    std::atomic<bool>                                              finished{false};

    const std::string callerPrompt = "CALLER SESSION SYSTEM PROMPT";

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            auto parentSession = agent->getContext()->getSession("parent-session");
            parentSession->bus
                = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);

            // [workaround] 聚合提取为具名变量, 绕过 g++ 16.1 ICE (gimplify.cc:841)
            agentxx::events::RequestSubagentBatch keptReq{
                .parentAgentName = "root",
                .parentSessionId  = "parent-session",
                .cancelToken     = nullptr,
                .tasks           = {
                    agentxx::events::SubagentBatchItem{
                        .agentType = "subagent_task",
                        .systemPrompt = callerPrompt,
                        .message      = "kept system task",
                        .keepProvidedSystemMessage = true,
                        .resultId     = "call_keep",
                    },
                },
            };
            keptResp = co_await agent->getContext()
                           ->bus->request<
                               agentxx::events::RequestSubagentBatch,
                               agentxx::events::RespSubagentBatch>(
                               agentxx::events::Topic::Subagent,
                               keptReq,
                               std::chrono::seconds(30)
                           );

            // 对照: 同样的 systemPrompt, 但不要保留 → 按子代理配置重建
            agentxx::events::RequestSubagentBatch rebuiltReq{
                .parentAgentName = "root",
                .parentSessionId  = "parent-session",
                .cancelToken     = nullptr,
                .tasks           = {
                    agentxx::events::SubagentBatchItem{
                        .agentType = "subagent_task",
                        .systemPrompt = callerPrompt,
                        .message      = "rebuilt system task",
                        .resultId     = "call_rebuild",
                    },
                },
            };
            rebuiltResp = co_await agent->getContext()
                              ->bus->request<
                                  agentxx::events::RequestSubagentBatch,
                                  agentxx::events::RespSubagentBatch>(
                                  agentxx::events::Topic::Subagent,
                                  rebuiltReq,
                                  std::chrono::seconds(30)
                              );
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(keptResp.has_value());
    if (keptResp.has_value()) {
        XX_TEST_EXPECT_EQ(keptResp->results.size(), size_t{1});
        XX_TEST_EXPECT_FALSE(keptResp->results[0].hasError);
        XX_TEST_EXPECT_EQ(keptResp->results[0].content, std::string{"keep system result"});
    }
    XX_TEST_EXPECT_TRUE(rebuiltResp.has_value());
    if (rebuiltResp.has_value()) {
        XX_TEST_EXPECT_EQ(rebuiltResp->results.size(), size_t{1});
        XX_TEST_EXPECT_FALSE(rebuiltResp->results[0].hasError);
    }

    XX_TEST_EXPECT_EQ(g_da_sim_requests.size(), size_t{2});
    // 请求记录按下标取到的是副本 (DaSimValue::operator[]), 先存成局部变量再取字段
    const auto keptReqBody    = g_da_sim_requests[0];
    const auto rebuiltReqBody = g_da_sim_requests[1];
    // ① 开关打开: 请求里的 system 就是调用方给的原文
    {
        const auto& reqMsgs = keptReqBody["messages"];
        XX_TEST_EXPECT_TRUE(reqMsgs.is_array());
        XX_TEST_EXPECT_EQ(reqMsgs.size(), size_t{2});
        XX_TEST_EXPECT_EQ(reqMsgs[0].value("role", std::string{}), std::string{"system"});
        XX_TEST_EXPECT_EQ(reqMsgs[0].value("content", std::string{}), callerPrompt);
        XX_TEST_EXPECT_EQ(
            reqMsgs[1].value("content", std::string{}),
            std::string{"kept system task"}
        );
    }
    // ② 开关关闭: 按子代理配置重建 (默认行为不变)
    {
        const auto& reqMsgs = rebuiltReqBody["messages"];
        XX_TEST_EXPECT_TRUE(reqMsgs.is_array());
        XX_TEST_EXPECT_TRUE(
            reqMsgs[0].value("content", std::string{}).find("You are a helpful assistant.")
            != std::string::npos
        );
    }

    co_return;
}

/// 验证: 子代理工具策略 (tools 参数)
/// - [] = 无工具; ["agentxx_share_store"] = 自定义白名单;
///   ["*"] = 全部继承父 agent 工具; 缺省 = 子代理默认全部
asio::awaitable<void> test_host_spawn_tool_policy() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    auto cfg     = makeSimConfig(baseUrl);

    g_da_sim_response_content = "tool policy result";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;
    g_da_sim_requests.clear();

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx          = io;
    auto              host = agentxx::agent::AgentHost::create(hostCfg);
    std::atomic<bool> finished{false};

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
            co_await agent->init();
            host->attachRoot(agent);

            // 顺序派生 4 次 (不同工具策略), 请求体按到达顺序记录
            auto spawnOne = [&](std::optional<utilxx_base::Json> tools,
                                std::string                      tag) -> asio::awaitable<void> {
                // [workaround] 聚合提取为具名变量, 绕过 g++ 16.1 ICE
                agentxx::events::RequestSubagentBatch req{
                    .parentAgentName = "root",
                    .parentSessionId  = "parent-session",
                    .cancelToken     = nullptr,
                    .tasks           = {
                        agentxx::events::SubagentBatchItem{
                            .agentType   = "subagent_task",
                            .systemPrompt        = "You are a worker.",
                            .message             = "do " + tag,
                            .messages            = std::nullopt,
                            .sameContextSessionId  = "",
                            .tools               = tools,
                            .enableSummarization = std::nullopt,
                            .resultId            = "call_" + tag,
                        },
                    },
                };
                auto resp = co_await agent->getContext()
                                ->bus->request<
                                    agentxx::events::RequestSubagentBatch,
                                    agentxx::events::RespSubagentBatch>(
                                    agentxx::events::Topic::Subagent,
                                    req,
                                    std::chrono::seconds(30)
                                );
                if (resp.has_value() && !resp->results.empty() && resp->results[0].hasError) {
                    XX_LOGE(
                        "spawn tool-policy `{}` failed: {}",
                        tag,
                        resp->results[0].errorMessage
                    );
                }
            };

            // ① 无工具
            co_await spawnOne(utilxx_base::Json::array(), "none");
            // ② 自定义白名单
            co_await spawnOne(utilxx_base::Json::array({"agentxx_share_store"}), "custom");
            // ③ 全部继承父工具
            co_await spawnOne(utilxx_base::Json::array({"*"}), "inherit");
            // ④ 缺省 (子代理默认全部)
            co_await spawnOne(std::nullopt, "default");
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    // 4 次请求按顺序记录
    XX_TEST_EXPECT_EQ(g_da_sim_requests.size(), size_t{4});

    // 父工具名集合 (继承断言基准)
    std::vector<std::string> parentToolNames;
    if (auto rootNode = host->registry().get("root")) {
        if (rootNode->agent && rootNode->agent->getContext()) {
            parentToolNames = rootNode->agent->getContext()->toolNames;
        }
    }
    XX_TEST_EXPECT_FALSE(parentToolNames.empty());

    auto toolsOf = [](const utilxx_base::Json& req) -> std::vector<std::string> {
        std::vector<std::string> names;
        if (req.contains("tools") && req["tools"].is_array()) {
            for (const auto& t : req["tools"]) {
                if (t.is_object() && t["function"].is_object()
                    && t["function"]["name"].is_string()) {
                    names.push_back(t["function"]["name"].get<std::string>());
                }
            }
        }
        return names;
    };

    // ① 无工具: tools 为空 (缺失或空数组)
    {
        const auto& names = toolsOf(g_da_sim_requests[0]);
        XX_TEST_EXPECT_TRUE(names.empty());
    }
    // ② 自定义: 仅 agentxx_share_store
    {
        const auto& names = toolsOf(g_da_sim_requests[1]);
        XX_TEST_EXPECT_EQ(names.size(), size_t{1});
        XX_TEST_EXPECT_EQ(names[0], std::string{"agentxx_share_store"});
    }
    // ③ 继承: 工具集 == 父工具名集合
    {
        const auto& names = toolsOf(g_da_sim_requests[2]);
        XX_TEST_EXPECT_TRUE(names.size() >= parentToolNames.size());
        // 父工具全部保留
        for (const auto& name : parentToolNames) {
            XX_TEST_EXPECT_TRUE(std::find(names.begin(), names.end(), name) != names.end());
        }
    }
    // ④ 缺省: 与继承一致 (无 MCP/插件差异时等于父工具集)
    {
        const auto& names = toolsOf(g_da_sim_requests[3]);
        XX_TEST_EXPECT_TRUE(names.size() >= parentToolNames.size());
        for (const auto& name : parentToolNames) {
            XX_TEST_EXPECT_TRUE(std::find(names.begin(), names.end(), name) != names.end());
        }
    }

    // 回收
    XX_TEST_EXPECT_EQ(host->asyncWork().runningCount(), 0u);
    XX_TEST_EXPECT_EQ(host->registry().size(), 1u);

    co_return;
}

/// 验证: 子代理上下文压缩 (summarization) 开关
/// - enableSummarization=false → init 后无 summarization 中间件
/// - 缺省/true → 存在 (summarization 发起的压缩子代理必须显式 false)
asio::awaitable<void> test_subagent_summarization_switch() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    g_da_sim_response_content = "ok";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    // ① enableSummarization = false → 无 summarization 服务
    {
        auto cfg                 = makeSimConfig(baseUrl);
        cfg->enableSummarization = false;
        auto agent               = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await agent->init();
        XX_TEST_EXPECT_FALSE(agent->getContext()->bus->hasService(agentxx::events::Topic::TokenCount
        ));
    }
    // ② 缺省 (true) → 存在
    {
        auto cfg   = makeSimConfig(baseUrl);
        auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await agent->init();
        XX_TEST_EXPECT_TRUE(agent->getContext()->bus->hasService(agentxx::events::Topic::TokenCount)
        );
    }
    // ③ 显式 true → 存在
    {
        auto cfg                 = makeSimConfig(baseUrl);
        cfg->enableSummarization = true;
        auto agent               = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await agent->init();
        XX_TEST_EXPECT_TRUE(agent->getContext()->bus->hasService(agentxx::events::Topic::TokenCount)
        );
    }

    co_return;
}

/// 验证: 嵌套委派 (子代理再派生子代理, 扁平化总线路径)
/// - 根总线委派 → agent 节点容器派生 A
/// - A 的模型经 `agentxx_async_run` 启动 `agentxx_agent_run` (直接调用被拒):
///   `agentxx_async_run` 提交后台任务, 同一条消息里的 `agentxx_async_await` 等它跑完
/// - 后台任务在 A 自身总线上的 agent 会话服务 (由 agent 节点容器 registerServer)
///   派生 B; B 纯文本回复 → 任务结果带回 A → A 再回复
/// - 全部节点回收 (registry 仅剩 root, runningCount == 0): A 销毁时它创建的 agent 会话
///   B 一并销毁
asio::awaitable<void> test_host_spawn_nested_delegation() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    auto cfg     = makeSimConfig(baseUrl);
    cfg->enableAsyncWork = true;

    g_da_sim_response_content = "nested leaf result";
    g_da_sim_requests.clear();
    utilxx_base::Json leafArgs = utilxx_base::Json::object();
    leafArgs["agent_type"]     = "agentxx.agent_task";
    leafArgs["message"]        = "leaf task";
    // 脚本按请求到达顺序取用:
    // 1) A 发起异步子代理并等待任务 async-1; 2) B 回复; 3) A 收尾回复
    g_da_sim_response_script = std::vector<utilxx_base::Json>{
        hostScriptCalls(
            "",
            {
                {"call_nested_1",
                 "agentxx_async_run",
                 hostAsyncRunArgs("agentxx_agent_run", leafArgs, /*notify=*/false)},
                {"call_nested_2", "agentxx_async_await", utilxx_base::Json{{"id", "async-1"}}},
            }
        ),
        hostScriptText("nested leaf result"),
        hostScriptText("nested leaf result"),
    };

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    auto host     = agentxx::agent::AgentHost::create(hostCfg);
    std::expected<agentxx::events::RespSubagentBatch, std::string> resp;
    std::atomic<bool>                                              finished{false};

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            // 父会话: 供子代理继承 bus (HIL 冒泡路径; 本测试无 HIL 中断,
            // 空总线即可)
            auto parentSession = agent->getContext()->getSession("parent-session");
            parentSession->bus
                = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);

            // [workaround] 聚合提取为具名变量, 绕过 g++ 16.1 ICE (gimplify.cc:841)
            agentxx::events::RequestSubagentBatch nestedReq{
                .parentAgentName = "root",
                .parentSessionId  = "parent-session",
                .cancelToken     = nullptr,
                .tasks           = {
                    agentxx::events::SubagentBatchItem{
                        .agentType = "subagent_task",
                        .systemPrompt = "You are a worker.",
                        .message      = "root task",
                        .resultId     = "call_root",
                    },
                },
            };
            resp = co_await agent->getContext()
                       ->bus->request<
                           agentxx::events::RequestSubagentBatch,
                           agentxx::events::RespSubagentBatch>(
                           agentxx::events::Topic::Subagent,
                           nestedReq,
                           std::chrono::seconds(30)
                       );
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    // ① 嵌套委派结果: 孙 B 的回复经任务结果带回 A, A 收尾回复沿两级写回
    //   (脚本首条的正文为空, 模拟器按最小回复 "done" 流式返回, 所以只看结尾)
    XX_TEST_EXPECT_TRUE(resp.has_value());
    if (resp.has_value()) {
        XX_TEST_EXPECT_EQ(resp->results.size(), size_t{1});
        XX_TEST_EXPECT_FALSE(resp->results[0].hasError);
        XX_TEST_EXPECT_TRUE(resp->results[0].content.ends_with("nested leaf result"));
    }
    // ② 请求序列: 根(1) + 子代理 A(2) + 孙 B(3)
    XX_TEST_EXPECT_EQ(g_da_sim_requests.size(), size_t{3});
    // ③ 节点回收: 嵌套的 A/B 均已随运行结束回收
    XX_TEST_EXPECT_EQ(host->registry().size(), 1u);
    XX_TEST_EXPECT_TRUE(host->registry().contains("root"));
    XX_TEST_EXPECT_EQ(host->asyncWork().runningCount(), 0u);

    g_da_sim_response_script = std::vector<utilxx_base::Json>{};
    co_return;
}

/// 验证: 批量派生 (spawnBatch, wait_for_all, 结果顺序一致)
asio::awaitable<void> test_host_spawn_batch() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    auto cfg     = makeSimConfig(baseUrl);

    g_da_sim_response_content = "batch result";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;
    g_da_sim_requests.clear();

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    auto host     = agentxx::agent::AgentHost::create(hostCfg);
    std::expected<agentxx::events::RespSubagentBatch, std::string> resp;
    std::atomic<bool>                                              finished{false};

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
            co_await agent->init();
            host->attachRoot(agent);

            // [workaround] 提取聚合为具名变量, 绕过 g++ 16.1 对
            // request<Req,Resp>(topic, 复杂聚合字面量, timeout) 的 ICE
            // (gimplify.cc:8406 internal compiler error)
            agentxx::events::RequestSubagentBatch batchReq{
                .parentAgentName = "root",
                .parentSessionId  = "",
                .cancelToken     = nullptr,
                .tasks           = {
                    agentxx::events::SubagentBatchItem{
                        .agentType = "subagent_task",
                        .systemPrompt = "",
                        .message      = "task 1",
                        .resultId     = "r1",
                    },
                    agentxx::events::SubagentBatchItem{
                        .agentType = "subagent_task",
                        .systemPrompt = "",
                        .message      = "task 2",
                        .resultId     = "r2",
                    },
                },
            };
            resp = co_await agent->getContext()
                       ->bus->request<
                           agentxx::events::RequestSubagentBatch,
                           agentxx::events::RespSubagentBatch>(
                           agentxx::events::Topic::Subagent,
                           batchReq,
                           std::chrono::seconds(30)
                       );
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(resp.has_value());
    if (resp.has_value()) {
        XX_TEST_EXPECT_EQ(resp->results.size(), 2u);
        if (resp->results.size() == 2) {
            XX_TEST_EXPECT_EQ(resp->results[0].resultId, std::string{"r1"});
            XX_TEST_EXPECT_EQ(resp->results[0].content, std::string{"batch result"});
            XX_TEST_EXPECT_FALSE(resp->results[0].hasError);
            XX_TEST_EXPECT_EQ(resp->results[1].resultId, std::string{"r2"});
            XX_TEST_EXPECT_EQ(resp->results[1].content, std::string{"batch result"});
        }
    }
    // 未配置 `model.use.subagent` 时沿用主模型 (回落到进程共享表的默认条目)
    const auto subagentRequests = g_da_sim_requests.get();
    XX_TEST_EXPECT_FALSE(subagentRequests.empty());
    for (const auto& body : subagentRequests) {
        XX_TEST_EXPECT_EQ(body.value("model", std::string{}), std::string{"test-sim"});
    }
    XX_TEST_EXPECT_EQ(host->asyncWork().runningCount(), 0u);
    XX_TEST_EXPECT_EQ(host->registry().size(), 1u);

    co_return;
}

/// 验证: 跨 agent 消息 (mailbox 路由) 与未注册目标
asio::awaitable<void> test_host_mailbox_message() {
    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    auto host     = agentxx::agent::AgentHost::create(hostCfg);

    host->messaging().setMailbox(
        "worker",
        [](const agentxx::events::RequestHostMessage& req
        ) -> asio::awaitable<agentxx::events::RespHostMessage> {
            co_return agentxx::events::RespHostMessage{
                .content = "echo: " + req.message,
            };
        }
    );

    std::expected<agentxx::events::RespHostMessage, std::string> okResp;
    std::expected<agentxx::events::RespHostMessage, std::string> missResp;
    std::atomic<bool>                                            finished{false};

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            okResp
                = co_await host->hostBus()
                      ->request<agentxx::events::RequestHostMessage, agentxx::events::RespHostMessage>(
                          agentxx::events::HostTopic::AgentMessage,
                          agentxx::events::RequestHostMessage{
                              .fromAgentId = "root",
                              .toAgentId   = "worker",
                              .message     = "hello",
                              .cancelToken = nullptr,
                          },
                          std::chrono::seconds(5)
                      );
            missResp
                = co_await host->hostBus()
                      ->request<agentxx::events::RequestHostMessage, agentxx::events::RespHostMessage>(
                          agentxx::events::HostTopic::AgentMessage,
                          agentxx::events::RequestHostMessage{
                              .fromAgentId = "root",
                              .toAgentId   = "nobody",
                              .message     = "hi",
                              .cancelToken = nullptr,
                          },
                          std::chrono::seconds(5)
                      );
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(okResp.has_value());
    if (okResp.has_value()) {
        XX_TEST_EXPECT_FALSE(okResp->hasError);
        XX_TEST_EXPECT_EQ(okResp->content, std::string{"echo: hello"});
    }
    XX_TEST_EXPECT_TRUE(missResp.has_value());
    if (missResp.has_value()) {
        XX_TEST_EXPECT_TRUE(missResp->hasError);
    }

    co_return;
}

/// 验证: 远程 agent (A2A 桥接) — sendMessage 目标不在本地 mailbox 时
/// 经 A2A 协议 (SendMessage + GetTask 轮询) 转发, 本地与远程 agent 消息面同构
asio::awaitable<void> test_host_remote_a2a() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    auto cfg     = makeSimConfig(baseUrl);

    g_da_sim_response_content = "Remote agent result";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;

    auto io = std::make_shared<asio::io_context>();
    std::expected<agentxx::events::RespHostMessage, std::string> resp;
    std::atomic<bool>                                            finished{false};
    std::thread                                                  serverThread;
    std::shared_ptr<agentxx::protocol::A2aServer>                a2aServer;
    std::shared_ptr<agentxx::agent::BaseAgent>                   remoteAgent;
    std::shared_ptr<asio::executor_work_guard<asio::io_context::executor_type>>
                                         remoteAgentGuard;
    std::thread                          remoteAgentThread;

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            // 远程 agent: 独立 CodeAgent + 进程内 A2A 服务
            // A2A 服务把任务投递到 agent 的 io 线程执行, 这里起线程驱动 agent->ioCtx
            remoteAgent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
            remoteAgentGuard
                = std::make_shared<asio::executor_work_guard<asio::io_context::executor_type>>(
                    asio::make_work_guard(*remoteAgent->ioCtx)
                );
            remoteAgentThread = std::thread([agent = remoteAgent]() {
                agent->ioCtx->run();
            });
            co_await asio::co_spawn(
                *remoteAgent->ioCtx,
                remoteAgent->init(),
                asio::use_awaitable
            );

            agentxx::protocol::A2aServer::Config scfg;
            scfg.httpConfig.address = "127.0.0.1";
            scfg.httpConfig.port    = 0;
            scfg.serverName         = "remote-worker";
            a2aServer
                = std::make_shared<agentxx::protocol::A2aServer>(remoteAgent, std::move(scfg));
            serverThread = std::thread([s = a2aServer]() {
                s->start();
            });
            // 协作式等待端口就绪 (不阻塞 io 事件循环; 10 秒上限)
            const auto a2aDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (a2aServer->port() == 0 && !a2aServer->isStopped()) {
                if (std::chrono::steady_clock::now() >= a2aDeadline) {
                    break;
                }
                asio::steady_timer t(co_await asio::this_coro::executor);
                t.expires_after(std::chrono::milliseconds(5));
                co_await t.async_wait(asio::use_awaitable);
            }
            if (a2aServer->port() == 0) {
                TEST_FAIL << "a2a server port not ready within 10s" << std::endl;
                ++XX_TEST_FAILED;
                finished = true;
                co_return;
            }

            agentxx::protocol::A2aClient::Config cc;
            cc.baseUrl  = "http://127.0.0.1:" + std::to_string(a2aServer->port());
            auto client = std::make_shared<agentxx::protocol::A2aClient>(std::move(cc));

            // agent 节点容器 + 根 agent + 远程注册
            agentxx::agent::AgentHost::Config hostCfg;
            hostCfg.ioCtx  = io;
            auto host      = agentxx::agent::AgentHost::create(hostCfg);
            auto rootAgent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
            co_await rootAgent->init();
            host->attachRoot(rootAgent);
            host->messaging().registerRemoteAgent("remote-worker", client);

            resp = co_await host->hostBus()
                       ->request<agentxx::events::RequestHostMessage, agentxx::events::RespHostMessage>(
                           agentxx::events::HostTopic::AgentMessage,
                           agentxx::events::RequestHostMessage{
                               .fromAgentId = "root",
                               .toAgentId   = "remote-worker",
                               .message     = "hi remote",
                               .cancelToken = nullptr,
                           },
                           std::chrono::seconds(60)
                       );
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);
    // 停止 A2A 服务; 服务器线程分离不 join:
    // utilxx::HttpServer 在已执行过 agent 任务的场景存在 worker 线程回收边界问题
    // (ioCtx.stop 后仍有 handler 未退出), 不影响 A2A 转发功能验证
    if (a2aServer) {
        auto stopDone = std::make_shared<std::atomic<bool>>(false);
        asio::co_spawn(
            *io,
            keepAliveRun([s = a2aServer, stopDone]() -> asio::awaitable<void> {
                co_await s->stop();
                stopDone->store(true);
            }),
            asio::detached
        );
        if (!agentxx::test::waitIoUntil(io, *stopDone, std::chrono::seconds(10))) {
            TEST_FAIL << "a2a server stop timed out after 10s" << std::endl;
            ++XX_TEST_FAILED;
        }
    }
    if (serverThread.joinable()) {
        serverThread.detach();
    }
    // 停止远程 agent 的 io 线程 (任务已结束, 关闭其 ioCtx)
    if (remoteAgentGuard) {
        remoteAgentGuard->reset();
    }
    if (remoteAgent && remoteAgent->ioCtx) {
        remoteAgent->ioCtx->stop();
    }
    if (remoteAgentThread.joinable()) {
        remoteAgentThread.join();
    }

    XX_TEST_EXPECT_TRUE(resp.has_value());
    if (resp.has_value()) {
        XX_TEST_EXPECT_FALSE(resp->hasError);
        XX_TEST_EXPECT_EQ(resp->content, std::string{"Remote agent result"});
    }

    co_return;
}

/// 验证: 会话存储根独占
///
/// 同一份磁盘会话只能由一个 agent 写: 进程内的会话写租约可重入, 撞了不报错只会串数据，
/// 所以第二个 agent 要开同一存储根时必须在开头就拒绝；相对路径、大小写与
/// 末尾分隔符规范化后相同也算冲突。
asio::awaitable<void> test_host_store_root_conflict() {
    auto io = std::make_shared<asio::io_context>();
    auto host = agentxx::agent::AgentHost::create({.ioCtx = io});

    // 临时目录做存储根 (SessionStore 会在目录里建库文件)
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto      base = fs::temp_directory_path(ec) / "agentxx_store_root_test";
    fs::create_directories(base, ec);
    const std::string rootA = (base / "a").string();
    const std::string rootB = (base / "b").string();
    const std::string rootATrailing = rootA + "/"; ///< 仅写法不同, 规范化后相同

    auto makeCtxWithStore = [](std::string_view root) {
        auto ctx = std::make_shared<agentxx::agent::AgentContext>();
        ctx->sessions->sessionStore
            = std::make_shared<agentxx::agent::SessionStore>(std::string{root});
        return ctx;
    };

    auto ctxRoot = makeCtxWithStore(rootA);
    auto ctxSub  = makeCtxWithStore(rootATrailing);

    // 第一个 agent 占用成功并登记
    XX_TEST_EXPECT_TRUE(host->sessionClaims().claimStoreRoot(*ctxRoot, "root"));
    XX_TEST_EXPECT_EQ(host->sessionClaims().storeOwnersJson().size(), size_t{1});
    // 同一存储根给别的 agent: 拒绝 (相对/绝对写法规范化后相同也算冲突)
    XX_TEST_EXPECT_FALSE(host->sessionClaims().claimStoreRoot(*ctxSub, "agent_2"));
    XX_TEST_EXPECT_EQ(host->sessionClaims().storeOwnersJson().size(), size_t{1});
    // 同一 agent 重复占用 = 幂等
    XX_TEST_EXPECT_TRUE(host->sessionClaims().claimStoreRoot(*ctxRoot, "root"));
    // 没有会话存储的 agent: 不占用, 直接通过
    {
        auto bare = std::make_shared<agentxx::agent::AgentContext>();
        XX_TEST_EXPECT_TRUE(host->sessionClaims().claimStoreRoot(*bare, "agent_3"));
    }
    // 不同存储根: 各自可用
    auto ctxOther = makeCtxWithStore(rootB);
    XX_TEST_EXPECT_TRUE(host->sessionClaims().claimStoreRoot(*ctxOther, "agent_4"));
    XX_TEST_EXPECT_EQ(host->sessionClaims().storeOwnersJson().size(), size_t{2});
    // 释放后另一 agent 可以用同一存储根
    host->sessionClaims().releaseStoreRoot("root");
    XX_TEST_EXPECT_EQ(host->sessionClaims().storeOwnersJson().size(), size_t{1});
    XX_TEST_EXPECT_TRUE(host->sessionClaims().claimStoreRoot(*ctxSub, "agent_2"));
    XX_TEST_EXPECT_EQ(host->sessionClaims().storeOwnersJson().size(), size_t{2});
    fs::remove_all(base, ec);
    co_return;
}

/// 多根委派用的子代理批量请求
///
/// 写成具名函数而不是在 `co_await` 处直接写带指定初始化器的临时量: GCC 16 在
/// 协程帧里为这种临时量建变量时会报内部错误 (gimple_add_tmp_var)。
agentxx::events::RequestSubagentBatch makeQqBatchRequest(std::string_view rootId) {
    agentxx::events::SubagentBatchItem item;
    item.agentType = "qq_worker";
    item.systemPrompt = "You are a QQ worker.";
    item.message      = "do it";
    item.resultId     = "c1";

    agentxx::events::RequestSubagentBatch req;
    req.parentAgentName = std::string{rootId};
    req.parentSessionId = "qq_group_1";
    req.cancelToken     = nullptr;
    req.tasks.push_back(item);
    return req;
}

/// 验证: 多根并存 (内置根 + 两个挂载根)
///
/// 每根一份独立 `AgentConfig` (提示词/工具/模型), 互不影响; 节点均为 depth=0
/// 且没有父节点; 根可各自种上/卸下, 内置根不可卸载; 归属者批量卸载与根数预算
/// 也在这里一起验。
asio::awaitable<void> test_host_multi_root() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    g_da_sim_response_content = "multi-root answer";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;

    auto io = std::make_shared<asio::io_context>();
    // 根数上限 3 (内置 1 + 挂载 2)
    auto host = agentxx::agent::AgentHost::create({.ioCtx = io, .maxRoots = 3});

    std::string primaryId;   // 内置根 id (`root`)
    std::string qqRootId;    // 第一个挂载根
    std::string opsRootId;   // 第二个挂载根
    std::string autoRootId;  // agentId 留空时自动生成
    std::string owner2Id;    // 第二个归属者的根 (预算拒绝前的那一个)
    std::atomic<bool> finished{false};

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            // ---- 内置根 ----
            auto primaryCfg      = makeSimConfig(baseUrl);
            primaryCfg->agentName = "内置";
            auto primary          = std::make_shared<agentxx::agent::CodeAgent>(primaryCfg);
            primary->getContext()->agentId = "root";
            co_await primary->init();
            host->attachRoot(primary);
            primaryId = "root";

            // ---- 挂载根 1: 自己的提示词与工具白名单 ----
            auto qqCfg                 = makeSimConfig(baseUrl);
            qqCfg->agentName           = "QQ群助手";
            qqCfg->prompt.systemPrompt = "你只在 QQ 群里回答问题。";
            qqCfg->toolWhitelist       = {"agentxx_share_store"};
            qqCfg->pluginMountPolicy   = agentxx::agent::PluginMountPolicy::None;
            auto qq                    = std::make_shared<agentxx::agent::CodeAgent>(qqCfg);
            qq->getContext()->agentId  = "ext:qq:1";
            co_await qq->init();
            qqRootId = host->mountRoot(
                qq,
                {.agentId = "ext:qq:1", .owner = "qq", .registerSubagentService = true}
            );

            // ---- 挂载根 2: agentId 留空 (自动生成 `ext:<owner>:<n>`) ----
            auto opsCfg               = makeSimConfig(baseUrl);
            opsCfg->agentName         = "运维助手";
            opsCfg->pluginMountPolicy = agentxx::agent::PluginMountPolicy::None;
            auto ops                  = std::make_shared<agentxx::agent::CodeAgent>(opsCfg);
            co_await ops->init();
            autoRootId = host->mountRoot(ops, {.owner = "ops"});

            // ---- 重复 id 拒绝 (不覆盖现有节点) ----
            {
                auto dupCfg               = makeSimConfig(baseUrl);
                dupCfg->pluginMountPolicy = agentxx::agent::PluginMountPolicy::None;
                auto dup                  = std::make_shared<agentxx::agent::CodeAgent>(dupCfg);
                co_await dup->init();
                auto rejected = host->mountRoot(dup, {.agentId = "ext:qq:1", .owner = "qq"});
                XX_TEST_EXPECT_TRUE(rejected.empty());
            }

            // ---- 超预算拒绝 (maxRoots=3 已满) ----
            {
                auto overCfg               = makeSimConfig(baseUrl);
                overCfg->pluginMountPolicy = agentxx::agent::PluginMountPolicy::None;
                auto over                  = std::make_shared<agentxx::agent::CodeAgent>(overCfg);
                co_await over->init();
                auto rejected = host->mountRoot(over, {.agentId = "ext:over:1", .owner = "over"});
                XX_TEST_EXPECT_TRUE(rejected.empty());
                // 被拒的根不应留下任何记录
                XX_TEST_EXPECT_FALSE(host->registry().contains("ext:over:1"));
                XX_TEST_EXPECT_TRUE(host->findRoot("ext:over:1") == nullptr);
            }

            // ---- 第二个归属者的根 (给批量卸载用) ----
            // 先把 ops 根卸掉腾出一个位置, 再种一个同归属者的根
            XX_TEST_EXPECT_TRUE(host->unmountRoot(autoRootId));
            XX_TEST_EXPECT_TRUE(host->findRoot(autoRootId) == nullptr);
            {
                auto o2Cfg               = makeSimConfig(baseUrl);
                o2Cfg->pluginMountPolicy = agentxx::agent::PluginMountPolicy::None;
                auto o2                  = std::make_shared<agentxx::agent::CodeAgent>(o2Cfg);
                co_await o2->init();
                owner2Id = host->mountRoot(o2, {.owner = "qq"});
                XX_TEST_EXPECT_TRUE(owner2Id.rfind("ext:qq:", 0) == 0);
            }

            // ---- 挂载根委派: 子节点父 id 指向该根, 用量记到该根的会话 ----
            auto qqAgent = host->findRoot(qqRootId);
            XX_TEST_EXPECT_TRUE(qqAgent != nullptr);
            XX_TEST_EXPECT_EQ(
                qqAgent->getContext()->agentConfig->prompt.systemPrompt,
                std::string{"你只在 QQ 群里回答问题。"}
            );
            if (qqAgent) {
                auto parentSession = qqAgent->getContext()->getSession("qq_group_1");
                parentSession->bus = std::make_shared<agentxx::events::EventBus>(
                    co_await asio::this_coro::executor
                );
                auto resp = co_await qqAgent->getContext()
                                ->bus->request<
                                    agentxx::events::RequestSubagentBatch,
                                    agentxx::events::RespSubagentBatch>(
                                    agentxx::events::Topic::Subagent,
                                    makeQqBatchRequest(qqRootId),
                                    std::chrono::seconds(30)
                                );
                finished = true;
                XX_TEST_EXPECT_TRUE(resp.has_value());
                if (resp.has_value() && !resp->results.empty()) {
                    XX_TEST_EXPECT_FALSE(resp->results[0].hasError);
                    XX_TEST_EXPECT_FALSE(resp->results[0].agentId.empty());
                }
            } else {
                finished = true;
            }
            co_return;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    // ---- 节点结构: 三个根都登记且 depth=0 / 无父节点 ----
    XX_TEST_EXPECT_EQ(host->roots().size(), size_t{3});
    XX_TEST_EXPECT_EQ(host->rootCount(), size_t{3});
    XX_TEST_EXPECT_TRUE(host->findRoot(primaryId) != nullptr);
    XX_TEST_EXPECT_TRUE(host->findRoot(qqRootId) != nullptr);
    XX_TEST_EXPECT_EQ(host->rootAgent()->getContext()->agentId, std::string{"root"});
    for (const auto& id : {primaryId, qqRootId, owner2Id}) {
        auto node = host->registry().get(id);
        XX_TEST_EXPECT_TRUE(node != nullptr);
        if (node) {
            XX_TEST_EXPECT_TRUE(node->parentAgentId.empty());
            XX_TEST_EXPECT_EQ(node->depth, size_t{0});
        }
    }
    // 子代理运行完已回收 (只剩三个根)
    XX_TEST_EXPECT_EQ(host->registry().size(), size_t{3});
    XX_TEST_EXPECT_EQ(host->asyncWork().runningCount(), size_t{0});

    // ---- 内置根不可卸载; 未知 id 也不可 ----
    XX_TEST_EXPECT_FALSE(host->unmountRoot(primaryId));
    XX_TEST_EXPECT_FALSE(host->unmountRoot("no-such-root"));
    XX_TEST_EXPECT_TRUE(host->findRoot(primaryId) != nullptr);

    // ---- 释放内建根以便后续用例; 按归属者批量卸载 ----
    size_t removed = host->unmountRootsByOwner("qq");
    XX_TEST_EXPECT_EQ(removed, size_t{2});
    XX_TEST_EXPECT_TRUE(host->findRoot(qqRootId) == nullptr);
    XX_TEST_EXPECT_TRUE(host->findRoot(owner2Id) == nullptr);
    XX_TEST_EXPECT_FALSE(host->registry().contains(qqRootId));
    XX_TEST_EXPECT_EQ(host->roots().size(), size_t{1});
    // 再卸一次: 已经没了, 返回 0
    XX_TEST_EXPECT_EQ(host->unmountRootsByOwner("qq"), size_t{0});
    co_return;
}

/// 验证: 会话占用表 (跨通道互斥)
///
/// 会话以 (存储根, sessionId) 定位: 不同存储根下的同名会话是两份, 不该互相拒绍;
/// 同存储根下的同名会话只能有一个驱动者 (另一个通道会静默互盖数据)。
asio::awaitable<void> test_host_session_claim() {
    auto io   = std::make_shared<asio::io_context>();
    auto host = agentxx::agent::AgentHost::create({.ioCtx = io});

    // ---- 同存储根 + 同名会话: 第二个被拒 ----
    XX_TEST_EXPECT_TRUE(host->sessionClaims().claim("D:/sessions", "qq_group_1", "plugin:qq"));
    XX_TEST_EXPECT_FALSE(host->sessionClaims().claim("D:/sessions", "qq_group_1", "plugin:wx"));
    // 同一归属者重复占用 = 幂等
    XX_TEST_EXPECT_TRUE(host->sessionClaims().claim("D:/sessions", "qq_group_1", "plugin:qq"));
    XX_TEST_EXPECT_EQ(host->sessionClaims().occupancyJson().size(), size_t{1});

    // ---- 不同存储根 + 同名会话: 两份, 都成功 ----
    XX_TEST_EXPECT_TRUE(host->sessionClaims().claim("D:/sessions_b", "qq_group_1", "plugin:wx"));
    XX_TEST_EXPECT_EQ(host->sessionClaims().occupancyJson().size(), size_t{2});

    // ---- 不同会话名: 都成功 ----
    XX_TEST_EXPECT_TRUE(host->sessionClaims().claim("D:/sessions", "qq_group_2", "plugin:qq"));
    XX_TEST_EXPECT_EQ(host->sessionClaims().occupancyJson().size(), size_t{3});

    // ---- 空会话 id: 拒绢 ----
    XX_TEST_EXPECT_FALSE(host->sessionClaims().claim("D:/sessions", "", "plugin:qq"));

    // ---- 只有占用者能释放 ----
    host->sessionClaims().release("D:/sessions", "qq_group_1", "plugin:wx");
    XX_TEST_EXPECT_EQ(host->sessionClaims().occupancyJson().size(), size_t{3}); // 没被误释放
    host->sessionClaims().release("D:/sessions", "qq_group_1", "plugin:qq");
    XX_TEST_EXPECT_EQ(host->sessionClaims().occupancyJson().size(), size_t{2});
    // 释放后可被另一个占用
    XX_TEST_EXPECT_TRUE(host->sessionClaims().claim("D:/sessions", "qq_group_1", "plugin:wx"));
    XX_TEST_EXPECT_EQ(host->sessionClaims().occupancyJson().size(), size_t{3});
    co_return;
}

/// 验证: 模型注册表是容器级共享 (所有 AgentNode 一份)
///
/// - 首个 agent `init` 把自己的 `availableModels` 填进共享表; 默认模型由它定
/// - 后挂的根只补自己认识、表里没有的模型, 不抢默认模型、不重建 provider
/// - 同一个模型名在两个 agent 上拿到**同一个** provider 实例 (连接池与缓存真正共用)
/// - 运行时增删模型对所有人立即可见
asio::awaitable<void> test_host_shared_model_registry() {
    auto io = std::make_shared<asio::io_context>();

    agentxx::agent::ModelConfig first;
    first.baseUrl   = "http://127.0.0.1:1";
    first.apiKey    = "EMPTY";
    first.modelName = "model-a";

    agentxx::agent::ModelConfig second = first;
    second.modelName                   = "model-b";

    auto primaryCfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    primaryCfg->model               = first;
    primaryCfg->agentName           = "shared-primary";
    primaryCfg->availableModels     = { { "a", first }, { "b", second } };
    primaryCfg->currentModelName    = "b";
    primaryCfg->permissionMode      = agentxx::agent::PermissionMode::Pass;
    primaryCfg->enableSessionStore  = false;

    auto primary = std::make_shared<agentxx::agent::CodeAgent>(primaryCfg);

    // 后挂的根: 自己多认识一个模型 c, 并想把它当默认 (共享表已定默认时不抢)
    agentxx::agent::ModelConfig third = first;
    third.modelName                   = "model-c";
    auto rootCfg                = std::make_shared<agentxx::agent::AgentConfig>();
    rootCfg->model              = third;
    rootCfg->agentName          = "shared-root";
    rootCfg->availableModels    = { { "a", first }, { "c", third } };
    rootCfg->currentModelName   = "c";
    rootCfg->permissionMode     = agentxx::agent::PermissionMode::Pass;
    rootCfg->enableSessionStore = false;
    auto other                  = std::make_shared<agentxx::agent::CodeAgent>(rootCfg);

    auto host = agentxx::agent::AgentHost::create(
        {.ioCtx = io,
         .primaryAgent
         = std::weak_ptr<agentxx::agent::AgentContext>(primary->getContext())}
    );
    XX_TEST_EXPECT_TRUE(host != nullptr);
    if (!host) {
        co_return;
    }

    // init 会用到容器那条 io (真实 `co_await`): 必须在它的 io 线程上跑
    std::string        otherId;
    std::atomic<bool>  finished{false};
    asio::co_spawn(
        *io,
        [&]() -> asio::awaitable<void> {
            try {
                co_await primary->init();
                auto primaryCtx = primary->getContext();
                XX_TEST_EXPECT_TRUE(primaryCtx != nullptr);
                XX_TEST_EXPECT_TRUE(primaryCtx->modelRegistry != nullptr);
                // 容器那一份就是 agent 那一份
                XX_TEST_EXPECT_TRUE(primaryCtx->modelRegistry == host->modelRegistry());
                if (primaryCtx->modelRegistry) {
                    XX_TEST_EXPECT_EQ(primaryCtx->modelRegistry->size(), size_t{2});
                    XX_TEST_EXPECT_EQ(
                        primaryCtx->modelRegistry->getDefaultModelName(),
                        std::string{"b"}
                    );
                }

                // ---- 后挂的根: 自己多认识一个模型 + 一份共享 provider ----
                co_await other->init();
                otherId = host->mountRoot(other, {.owner = "shared-test"});
            } catch (const std::exception& e) {
                XX_TEST_EXPECT_TRUE(false && "shared model registry: init threw");
                TEST_FAIL << "shared model registry: " << e.what() << std::endl;
            }
            finished = true;
            co_return;
        }(),
        asio::detached
    );
    pumpIoUntil(io, finished);

    auto primaryCtx = primary->getContext();
    XX_TEST_EXPECT_FALSE(otherId.empty());
    auto otherCtx = other->getContext();
    XX_TEST_EXPECT_TRUE(otherCtx != nullptr);
    XX_TEST_EXPECT_TRUE(primaryCtx != nullptr);
    if (primaryCtx == nullptr || otherCtx == nullptr) {
        co_return;
    }
    {
        // 同一份注册表: 三张模型都在, 默认仍是先 init 的那个 agent 定的 `b`
        XX_TEST_EXPECT_TRUE(otherCtx->modelRegistry == host->modelRegistry());
        XX_TEST_EXPECT_TRUE(otherCtx->modelRegistry == primaryCtx->modelRegistry);
        const auto& registry = otherCtx->modelRegistry;
        XX_TEST_EXPECT_TRUE(registry->hasModel("a"));
        XX_TEST_EXPECT_TRUE(registry->hasModel("b"));
        XX_TEST_EXPECT_TRUE(registry->hasModel("c"));
        XX_TEST_EXPECT_EQ(registry->getDefaultModelName(), std::string{"b"});
        // provider 实例也是同一个 (同一个模型不会建两套 HTTP 客户端/连接池)
        auto fromPrimary = registry->getProvider("a");
        auto fromOther   = registry->getProvider("a");
        XX_TEST_EXPECT_TRUE(fromPrimary != nullptr);
        XX_TEST_EXPECT_TRUE(fromPrimary == fromOther);
    }

    // ---- 运行时增删模型: 两个 agent 立即可见 ----
    {
        agentxx::agent::ModelConfig runtimeModel = first;
        runtimeModel.modelName                   = "model-d";
        primaryCtx->modelRegistry->registerModel("d", runtimeModel);
        XX_TEST_EXPECT_TRUE(otherCtx->modelRegistry->hasModel("d"));
        XX_TEST_EXPECT_TRUE(otherCtx->modelRegistry->removeModel("d"));
        XX_TEST_EXPECT_FALSE(primaryCtx->modelRegistry->hasModel("d"));
    }

    // ---- 独立 BaseAgent (没有容器): 仍然自建一份, 不影响容器那份 ----
    {
        auto standaloneCfg                = std::make_shared<agentxx::agent::AgentConfig>();
        standaloneCfg->model              = first;
        standaloneCfg->agentName          = "standalone";
        standaloneCfg->permissionMode     = agentxx::agent::PermissionMode::Pass;
        standaloneCfg->enableSessionStore = false;
        auto             standalone       = std::make_shared<agentxx::agent::CodeAgent>(standaloneCfg);
        std::atomic<bool> standaloneDone{false};
        asio::co_spawn(
            *io,
            [&]() -> asio::awaitable<void> {
                try {
                    co_await standalone->init();
                } catch (const std::exception& e) {
                    TEST_FAIL << "standalone init: " << e.what() << std::endl;
                }
                standaloneDone = true;
                co_return;
            }(),
            asio::detached
        );
        pumpIoUntil(io, standaloneDone);
        auto standaloneCtx = standalone->getContext();
        XX_TEST_EXPECT_TRUE(standaloneCtx->modelRegistry != nullptr);
        XX_TEST_EXPECT_FALSE(standaloneCtx->modelRegistry == host->modelRegistry());
    }

    if (!otherId.empty()) {
        XX_TEST_EXPECT_TRUE(host->unmountRoot(otherId));
    }
    co_return;
}

/// 定位插件目录 (与 test_plugins.cpp / test_plugin_cleanup.cpp 同一策略)
/// - 独立动态库模式: 目录里有 .dll/.so/.dylib
/// - 内置合并模式: 目录里只有 plugin.yaml
std::string findPluginDirForHost(std::string_view pluginName) {
    namespace fs = std::filesystem;
    const std::string     name{pluginName};
    std::error_code       ec;
    std::vector<fs::path> candidates;
    if (auto exeDir = executableDir()) {
        candidates.push_back(*exeDir / "plugins" / name);
    }
    candidates.push_back(fs::current_path(ec) / "plugins" / name);
    auto hasPluginFiles = [](const fs::path& dir) {
        std::error_code                     ec2;
        std::filesystem::directory_iterator it(dir, ec2);
        std::filesystem::directory_iterator end;
        for (; it != end; it.increment(ec2)) {
            const auto ext = it->path().extension().string();
            if (ext == ".dll" || ext == ".so" || ext == ".dylib") {
                return true;
            }
        }
        return fs::exists(dir / "plugin.yaml", ec2);
    };
    for (const auto& dir : candidates) {
        if (fs::is_directory(dir, ec) && hasPluginFiles(dir)) {
            return dir.string();
        }
    }
    return {};
}

/// 验证: 子代理环境继承 (`SubagentInherit`)
/// - 全开 (`agentxx_agent_run` 的默认) ⇒ agent 会话挂同一批插件, 请求里带插件工具
/// - 全关 (包装/内部路径的缺省) ⇒ 不挂插件, 请求里没有插件工具
/// - 父 agent 自己先要持有该插件工具, 否则断言无意义 (先断言父侧)
asio::awaitable<void> test_host_spawn_inherit_env() {
    const std::string pluginDir = findPluginDirForHost("agentxx_math");
    if (pluginDir.empty()) {
        TEST_INFO << "agentxx_math plugin not found, skip inherit-env test" << std::endl;
        co_return;
    }
    const std::string pluginTool = "agentxx_math_calculate";

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    g_da_sim_response_content = "inherit result";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;
    g_da_sim_requests.clear();

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    hostCfg.pluginList.push_back(agentxx::agent::PluginConfig{.path = pluginDir});
    auto              host = agentxx::agent::AgentHost::create(hostCfg);
    std::atomic<bool> finished{false};

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            co_await host->loadPluginsAsync();
            auto cfg = makeSimConfig(baseUrl);
            // 经容器构造: 才会上注入共享插件管理器 (直接 new 会在 init 里自建一份空管理器)
            auto agent = host->createAgent(cfg);
            XX_TEST_EXPECT_TRUE(agent != nullptr);
            if (!agent) {
                finished = true;
                co_return;
            }
            co_await agent->init();
            host->attachRoot(agent);

            // 父 agent 必须真的持有插件工具 (否则下面的对比没意义)
            auto              ctx = agent->getContext();
            const std::string toolName{pluginTool};
            XX_TEST_EXPECT_TRUE(
                std::find(ctx->toolNames.begin(), ctx->toolNames.end(), toolName)
                != ctx->toolNames.end()
            );

            auto spawnOne = [&](agentxx::agent::SubagentInherit inherit,
                                std::string                      tag) -> asio::awaitable<void> {
                // [workaround] 聚合提取为具名变量, 绕过 g++ 16.1 ICE
                agentxx::events::SubagentBatchItem item{
                    .agentType = "subagent_task",
                    .systemPrompt = "You are a worker.",
                    .message      = "do " + tag,
                    .resultId     = "call_" + tag,
                };
                item.inherit = inherit;
                agentxx::events::RequestSubagentBatch req{
                    .parentAgentName = "root",
                    .parentSessionId  = "parent-session",
                    .cancelToken     = nullptr,
                    .tasks           = {item},
                };
                auto resp = co_await ctx->bus->request<
                    agentxx::events::RequestSubagentBatch,
                    agentxx::events::RespSubagentBatch>(
                    agentxx::events::Topic::Subagent,
                    req,
                    std::chrono::seconds(30)
                );
                if (resp.has_value() && !resp->results.empty() && resp->results[0].hasError) {
                    TEST_FAIL << "spawn `" << tag << "` failed: " << resp->results[0].errorMessage
                              << std::endl;
                }
            };

            co_await spawnOne(agentxx::agent::SubagentInherit::full(), "inherit");
            co_await spawnOne(agentxx::agent::SubagentInherit::none(), "plain");
            co_await shutdownHostAgent(host, agent);
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    // 两次子代理请求按顺序记录: 继承带插件工具, 不继承不带
    auto toolsOf = [](const utilxx_base::Json& req) -> std::vector<std::string> {
        std::vector<std::string> names;
        if (req.contains("tools") && req["tools"].is_array()) {
            for (const auto& t : req["tools"]) {
                if (t.is_object() && t["function"].is_object()
                    && t["function"]["name"].is_string()) {
                    names.push_back(t["function"]["name"].get<std::string>());
                }
            }
        }
        return names;
    };
    auto hasTool = [](const std::vector<std::string>& names, const std::string& tool) {
        return std::find(names.begin(), names.end(), tool) != names.end();
    };

    XX_TEST_EXPECT_EQ(g_da_sim_requests.size(), size_t{2});
    if (g_da_sim_requests.size() >= 2) {
        const auto inherited = toolsOf(g_da_sim_requests[0]);
        const auto plain     = toolsOf(g_da_sim_requests[1]);
        XX_TEST_EXPECT_TRUE(hasTool(inherited, pluginTool));
        XX_TEST_EXPECT_FALSE(hasTool(plain, pluginTool));
        // 内置工具两边都在
        XX_TEST_EXPECT_TRUE(hasTool(inherited, "agentxx_share_store"));
        XX_TEST_EXPECT_TRUE(hasTool(plain, "agentxx_share_store"));
    }

    XX_TEST_EXPECT_EQ(host->asyncWork().runningCount(), 0u);
    XX_TEST_EXPECT_EQ(host->registry().size(), 1u);
    co_return;
}

// ---- 子代理: 权限 / 工作目录继承与展示消息归属 ----

namespace {

/// 在 agent 上下文里找权限中间件 (没挂载或还没初始化完返回空)
agentxx::middleware::PermissionMiddlewareHandle*
    hostPermissionHandle(const std::shared_ptr<agentxx::agent::AgentContext>& ctx) {
    if (!ctx || !ctx->middlewareHandleContext) {
        return nullptr;
    }
    for (auto& handle : ctx->middlewareHandleContext->handles) {
        if (auto* permission
            = dynamic_cast<agentxx::middleware::PermissionMiddlewareHandle*>(handle.get())) {
            return permission;
        }
    }
    return nullptr;
}

/// 测试用会话端点: 记录收到的展示增量, 并自动应答权限/中断询问
struct HostMockIO : agentxx::agent::SessionIO {
    /// 权限询问次数
    int permissionCalls = 0;
    /// 其他 HIL 中断次数 (不含权限)
    int interruptCalls = 0;
    /// 为 true 时第一次权限询问回答"记住本次选择"
    bool rememberFirstPermission = false;
    /// 收到的展示增量 (与真实客户端入口一致)
    std::vector<agentxx::agent::WireDelta> deltas;

    bool publish(agentxx::agent::WireMessage msg) override {
        if (const auto* d = std::get_if<agentxx::agent::WireDelta>(&msg)) {
            deltas.push_back(*d);
        }
        return true;
    }

    asio::awaitable<utilxx_base::Json> requestInterrupt(
        std::string_view,
        std::string_view node,
        std::string_view,
        std::string_view
    ) override {
        if (node == "permission") {
            ++permissionCalls;
            const bool remember = rememberFirstPermission && permissionCalls == 1;
            co_return agentxx::middleware::makeInterruptResult(
                utilxx_base::Json{
                    {"decision", "true"},
                    {"remember", remember},
                    {"allowAll", false},
                }
            );
        }
        ++interruptCalls;
        co_return agentxx::middleware::makeInterruptResult(utilxx_base::Json{{"allow", "true"}});
    }
};

/// 测试用客户端: 轮询容器的待处理中断表并代为作答
///
/// 模型派生的 agent 会话在自己的会话总线上注册应答器, 中断进容器待处理中断表
/// 等客户端回答 (与真客户端同一路径); 这里用轮询协程代替客户端:
/// - permission: 回答允许; 第一次可勾选「记住本次选择」
/// - 其它: 回答 allow
class HostPendingResponder {
public:

    struct State {
        std::atomic<bool> stopped{false};
        std::atomic<int>  permissionCalls{0};
        std::atomic<int>  interruptCalls{0};
        bool              rememberFirstPermission = false;
    };

    HostPendingResponder(std::shared_ptr<agentxx::agent::AgentHost> host, bool rememberFirst) :
        host_(std::move(host)) {
        state->rememberFirstPermission = rememberFirst;
    }

    void start(const std::shared_ptr<asio::io_context>& io) {
        std::weak_ptr<agentxx::agent::AgentHost> weakHost  = host_;
        auto                                     sharedSt = state;
        asio::co_spawn(
            *io,
            [weakHost, sharedSt]() -> asio::awaitable<void> {
                asio::steady_timer timer(co_await asio::this_coro::executor);
                while (!sharedSt->stopped.load()) {
                    (void)timer.expires_after(std::chrono::milliseconds{5});
                    utilxx_base::AsioErrorCode ec;
                    co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                    if (sharedSt->stopped.load()) {
                        break;
                    }
                    auto hostPtr = weakHost.lock();
                    if (!hostPtr) {
                        continue;
                    }
                    const auto items = hostPtr->interrupts().pendingList();
                    for (const auto& item : items) {
                        utilxx_base::Json values = utilxx_base::Json::object();
                        if (item.node == "permission") {
                            const int n = ++sharedSt->permissionCalls;
                            values["decision"]
                                = "true";
                            values["remember"] = (sharedSt->rememberFirstPermission && n == 1)
                                                      ? "true"
                                                      : "false";
                            values["allowAll"] = "false";
                        } else {
                            ++sharedSt->interruptCalls;
                            values["allow"] = "true";
                        }
                        agentxx::agent::PendingInterruptStatus status
                            = agentxx::agent::PendingInterruptStatus::Pending;
                        hostPtr->interrupts().resolve(
                            item.agentId,
                            item.sessionId,
                            item.interruptId,
                            std::move(values),
                            false,
                            &status
                        );
                    }
                }
            },
            asio::detached
        );
    }

    void stop() {
        state->stopped.store(true);
    }

    int permissionCalls() const {
        return state->permissionCalls.load();
    }

    int interruptCalls() const {
        return state->interruptCalls.load();
    }

    std::shared_ptr<State> state = std::make_shared<State>();

private:

    std::shared_ptr<agentxx::agent::AgentHost> host_;
};

/// 把端点收到的展示增量依次应用到客户端副本 (与真实客户端同一套 ViewReplica)
agentxx::agent::ViewReplica hostReplicaFromDeltas(
    const std::vector<agentxx::agent::WireDelta>& deltas
) {
    agentxx::agent::ViewReplica replica;
    for (const auto& delta : deltas) {
        replica.applyDelta(delta);
    }
    return replica;
}

/// 展示增量的消息正文里是否出现过指定文本
bool hostDeltasContainText(
    const std::vector<agentxx::agent::WireDelta>& deltas,
    std::string_view                              text
) {
    for (const auto& delta : deltas) {
        if (delta.message && delta.message->text.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// 读取文件全文 (断言文件内容用)
std::string hostReadFile(const std::filesystem::path& path) {
    std::ifstream      ifs(path, std::ios::binary);
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

/// 主会话展示历史里指定工具调用的终态结果 (找不到/未完成返回空)
std::string hostToolResultOf(
    const std::shared_ptr<agentxx::agent::Session>& session,
    std::string_view                                toolCallId
) {
    if (!session) {
        return {};
    }
    for (const auto& vm : session->viewWindow()) {
        if (vm.role == agentxx::agent::ViewMessage::Role::Tool && vm.tool
            && vm.tool->toolCallId == toolCallId && vm.tool->toolFinished) {
            return vm.tool->toolResult;
        }
    }
    return {};
}

/// 客户端副本的行与主会话展示历史逐条一致 (id 与正文; 工具行同时比对结果)
bool hostReplicaMatchesSession(
    const agentxx::agent::ViewReplica&               replica,
    const std::shared_ptr<agentxx::agent::Session>&  session
) {
    if (!session) {
        return false;
    }
    const auto& window = session->viewWindow();
    if (replica.rows().size() != window.size()) {
        return false;
    }
    for (size_t i = 0; i < window.size(); ++i) {
        const auto& row = replica.rows()[i];
        if (!row) {
            return false;
        }
        if (row->id != window[i].id || row->text != window[i].text) {
            return false;
        }
        if (window[i].tool) {
            if (!row->tool || row->tool->toolResult != window[i].tool->toolResult
                || row->tool->toolFinished != window[i].tool->toolFinished) {
                return false;
            }
        }
    }
    return true;
}

} // namespace

/// 一次性子代理遇到权限询问: 询问冒泡到创建者会话端点, 批准后子代理继续
/// - 子代理运行在独立会话: 展示增量不进父会话端点, 父会话展示历史保持为空
/// - 一次运行的结果同时包含中断前正文与恢复后正文, 且不带会话 id (没有会话存储)
asio::awaitable<void> test_host_subagent_permission_bubble() {
    const std::string pluginDir = findPluginDirForHost("agentxx_filesystem");
    if (pluginDir.empty()) {
        TEST_INFO << "agentxx_filesystem plugin not found, skip" << std::endl;
        co_return;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto      base = fs::temp_directory_path(ec) / "agentxx_subagent_perm_bubble";
    fs::remove_all(base, ec);
    const auto workDir = base / "wd";
    fs::create_directories(workDir, ec);
    const auto target = base / "outside" / "a.txt";

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM_CONTENT";
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_requests.clear();

    utilxx_base::Json writeArgs = utilxx_base::Json::object();
    writeArgs["path"]           = target.string();
    writeArgs["content"]        = "hello";
    g_da_sim_response_script    = std::vector<utilxx_base::Json>{
        hostScriptCalls("SUB_PRE", {{"call_w1", "agentxx_filesystem_write", writeArgs}}),
        hostScriptText("SUB_FINAL"),
    };

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    hostCfg.pluginList.push_back(agentxx::agent::PluginConfig{.path = pluginDir});
    auto                                                           host   = agentxx::agent::AgentHost::create(hostCfg);
    auto                                                           mockIO = std::make_shared<HostMockIO>();
    std::shared_ptr<agentxx::agent::Session>                       parentSession;
    std::expected<agentxx::events::RespSubagentBatch, std::string> batchResp;
    std::atomic<bool>                                              finished{false};
    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            co_await host->loadPluginsAsync();
            auto cfg                          = makeSimConfig(baseUrl);
            cfg->permissionMode               = agentxx::agent::PermissionMode::Ask;
            cfg->workDir                      = workDir.string();
            cfg->toolcallRepeatCheckThreshold = 0;
            auto agent                        = host->createAgent(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            parentSession = agent->getContext()->getSession("parent-session");
            parentSession->bus = std::make_shared<agentxx::events::EventBus>(
                co_await asio::this_coro::executor
            );
            mockIO->registerSessionBus(parentSession->bus);

            agentxx::events::SubagentBatchItem item{
                .agentType    = "subagent_task",
                .systemPrompt = "You are a worker.",
                .message      = "write file",
                .resultId     = "call_perm",
            };
            item.inherit = agentxx::agent::SubagentInherit::full();
            agentxx::events::RequestSubagentBatch req{
                .parentAgentName = "root",
                .parentSessionId = "parent-session",
                .cancelToken     = nullptr,
                .tasks           = {item},
            };
            batchResp = co_await agent->getContext()
                            ->bus
                            ->request<
                                agentxx::events::RequestSubagentBatch,
                                agentxx::events::RespSubagentBatch>(
                                agentxx::events::Topic::Subagent,
                                req,
                                std::chrono::seconds(30)
                            );
            co_await shutdownHostAgent(host, agent);
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(batchResp.has_value());
    if (batchResp.has_value()) {
        XX_TEST_EXPECT_EQ(batchResp->results.size(), size_t{1});
        if (!batchResp->results.empty()) {
            const auto& item = batchResp->results[0];
            XX_TEST_EXPECT_FALSE(item.hasError);
            XX_TEST_EXPECT_TRUE(item.content.find("SUB_PRE") != std::string::npos);
            XX_TEST_EXPECT_TRUE(item.content.find("SUB_FINAL") != std::string::npos);
            // 一次性子代理不写会话库: 结果不带会话 id
            XX_TEST_EXPECT_TRUE(item.sessionId.empty());
        }
    }
    XX_TEST_EXPECT_EQ(mockIO->permissionCalls, 1);
    XX_TEST_EXPECT_EQ(mockIO->interruptCalls, 0);
    // 父会话没跑过轮次: 父端点不应收到子代理的展示增量
    XX_TEST_EXPECT_TRUE(mockIO->deltas.empty());
    if (parentSession) {
        XX_TEST_EXPECT_TRUE(parentSession->viewWindow().empty());
    }
    XX_TEST_EXPECT_TRUE(fs::exists(target, ec));

    fs::remove_all(base, ec);
    g_da_sim_response_script = std::vector<utilxx_base::Json>{};
    co_return;
}

/// 后台 agent 会话遇到权限询问: 询问进容器待处理中断表, 批准后子代理继续
/// - 模型只能经 `agentxx_async_run` 启动 `agentxx_agent_run`: 工具行是受理提示
/// - 后台任务结果 = 子代理最终结果 (中断前正文 + 恢复后正文), 末尾附会话标识行
/// - 主会话 LLM 上下文里的工具结果消息与展示一致; 最后一条 assistant = ROOT_FINAL
/// - 子代理的正文不出现在主会话端点收到的展示增量里, 客户端副本与主会话展示一致
asio::awaitable<void> test_host_subagent_foreground_permission_result() {
    const std::string pluginDir = findPluginDirForHost("agentxx_filesystem");
    if (pluginDir.empty()) {
        TEST_INFO << "agentxx_filesystem plugin not found, skip" << std::endl;
        co_return;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto      base = fs::temp_directory_path(ec) / "agentxx_subagent_fg_perm";
    fs::remove_all(base, ec);
    const auto workDir = base / "wd";
    fs::create_directories(workDir, ec);
    const auto target = base / "outside" / "a.txt";

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM_CONTENT";
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_requests.clear();

    utilxx_base::Json writeArgs = utilxx_base::Json::object();
    writeArgs["path"]           = target.string();
    writeArgs["content"]        = "hello";
    utilxx_base::Json subArgs   = utilxx_base::Json::object();
    subArgs["agent_type"]      = "agentxx.agent_task";
    subArgs["message"]         = "write file";
    g_da_sim_response_script    = std::vector<utilxx_base::Json>{
        hostScriptCalls(
            "ROOT_PRE",
            {{"call_sub",
              "agentxx_async_run",
              hostAsyncRunArgs("agentxx_agent_run", subArgs, /*notify=*/false)}}
        ),
        hostScriptText("ROOT_FINAL"),
        hostScriptCalls("SUB_PRE", {{"call_w1", "agentxx_filesystem_write", writeArgs}}),
        hostScriptText("SUB_FINAL"),
    };

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    hostCfg.pluginList.push_back(agentxx::agent::PluginConfig{.path = pluginDir});
    auto                                     host   = agentxx::agent::AgentHost::create(hostCfg);
    auto                                     mockIO = std::make_shared<HostMockIO>();
    // agent 会话的权限询问进容器的待处理中断表, 由这个轮询应答端代替客户端回答
    auto pendingResponder = std::make_shared<HostPendingResponder>(host, false);
    pendingResponder->start(io);
    std::shared_ptr<agentxx::agent::Session> parentSession;
    std::atomic<bool>                        finished{false};
    bool                                     turnHasError = false;
    std::string                              subContent;
    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            co_await host->loadPluginsAsync();
            auto cfg                          = makeSimConfig(baseUrl);
            cfg->permissionMode               = agentxx::agent::PermissionMode::Ask;
            cfg->workDir                      = workDir.string();
            cfg->toolcallRepeatCheckThreshold = 0;
            auto agent                        = host->createAgent(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            parentSession = agent->getContext()->getSession("parent-session");
            auto turn     = co_await agent->runTurnAsync("parent-session", "delegate write", mockIO);
            turnHasError  = turn.hasError;
            // 后台任务在父轮次结束后继续跑 (权限询问由待处理中断表应答)
            const auto asyncId = hostAsyncIdFromText(hostToolResultOf(parentSession, "call_sub"));
            if (!asyncId.empty()) {
                co_await hostWaitUntil([&] {
                    const auto state
                        = host->asyncWork().entryJson(asyncId).value("state", std::string{});
                    return state == "done" || state == "failed" || state == "canceled";
                });
            }
            subContent = asyncId.empty()
                             ? std::string{}
                             : host->asyncWork().entryJson(asyncId).value("result", std::string{});
            co_await shutdownHostAgent(host, agent);
            finished   = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_FALSE(turnHasError);
    // 只有子代理写外部文件的那一次询问; 主会话端点自己不接 (它走待处理中断表)
    XX_TEST_EXPECT_EQ(pendingResponder->permissionCalls(), 1);
    XX_TEST_EXPECT_EQ(mockIO->permissionCalls, 0);
    XX_TEST_EXPECT_EQ(mockIO->interruptCalls, 0);
    XX_TEST_EXPECT_TRUE(fs::exists(target, ec));

    // 模型发起的工具行是 `agentxx_async_run` 的受理提示 (不是子代理结果)
    const std::string startResult = hostToolResultOf(parentSession, "call_sub");
    XX_TEST_EXPECT_TRUE(startResult.find("Async started") != std::string::npos);
    XX_TEST_EXPECT_TRUE(startResult.find("tool=agentxx_agent_run") != std::string::npos);
    // 后台任务结果 = 中断前正文 + 恢复后正文, 末尾附 agent 会话标识行
    XX_TEST_EXPECT_TRUE(subContent.starts_with("SUB_PRESUB_FINAL"));
    XX_TEST_EXPECT_TRUE(subContent.find("[agent session: ") != std::string::npos);
    if (parentSession) {
        // 主会话 LLM 上下文: 工具结果消息 = 受理提示, 最后一条 assistant = ROOT_FINAL
        bool hasToolResult = false;
        for (const auto& m : parentSession->messages()) {
            if (m.role == "tool" && m.tool_call_id == "call_sub") {
                hasToolResult = m.content == startResult;
            }
        }
        XX_TEST_EXPECT_TRUE(hasToolResult);
        const auto& msgs = parentSession->messages();
        XX_TEST_EXPECT_FALSE(msgs.empty());
        if (!msgs.empty()) {
            XX_TEST_EXPECT_EQ(msgs.back().role, std::string{"assistant"});
            XX_TEST_EXPECT_EQ(msgs.back().content, std::string{"ROOT_FINAL"});
        }
    }
    // 子代理的正文不进主会话端点; 客户端副本与主会话展示历史一致
    XX_TEST_EXPECT_FALSE(hostDeltasContainText(mockIO->deltas, "SUB_PRE"));
    XX_TEST_EXPECT_FALSE(hostDeltasContainText(mockIO->deltas, "SUB_FINAL"));
    auto replica = hostReplicaFromDeltas(mockIO->deltas);
    XX_TEST_EXPECT_TRUE(hostReplicaMatchesSession(replica, parentSession));

    pendingResponder->stop();
    fs::remove_all(base, ec);
    g_da_sim_response_script = std::vector<utilxx_base::Json>{};
    co_return;
}

/// 子代理继承主会话的运行时权限状态与工作目录:
/// - 主会话权限询问里"记住本次选择"注册的规则, 子代理沿用 (不再询问)
/// - 主会话的完全授权状态对子代理生效
/// - 主会话的会话工作目录覆写成为子代理的生效工作目录: 子代理相对路径写在该目录,
///   不落在 agent 配置的工作目录
/// - 主会话的 worktree 会话隔离边界复制给子代理会话: 写主检出被拒, 写隔离允许目录放行
asio::awaitable<void> test_host_subagent_inherit_permission_and_workdir() {
    const std::string pluginDir = findPluginDirForHost("agentxx_filesystem");
    if (pluginDir.empty()) {
        TEST_INFO << "agentxx_filesystem plugin not found, skip" << std::endl;
        co_return;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto      base = fs::temp_directory_path(ec) / "agentxx_subagent_inherit_env";
    fs::remove_all(base, ec);
    const auto configWd  = base / "config_wd";
    const auto sessionWd = base / "session_wd";
    const auto outside   = base / "outside";
    fs::create_directories(configWd, ec);
    fs::create_directories(sessionWd, ec);
    fs::create_directories(outside, ec);

    auto writeArgs = [](const std::string& path, const std::string& content) {
        utilxx_base::Json a = utilxx_base::Json::object();
        a["path"]           = path;
        a["content"]        = content;
        // 写已存在的文件时必须显式声明可覆盖 (省略按 false 处理)
        a["overwrite"]      = true;
        return a;
    };

    const std::string parentFile   = (outside / "parent.txt").string();
    const std::string fullAuthFile = (outside / "fullauth.txt").string();
    const std::string blockedFile  = (base / "blocked.txt").string();
    const std::string insideFile   = (sessionWd / "inside.txt").string();

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM_CONTENT";
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<utilxx_base::Json>{
        // 第一轮主会话: 写外部文件 -> 权限询问, 应答"记住本次选择"
        hostScriptCalls(
            "PARENT_ASK",
            {{"call_p1", "agentxx_filesystem_write", writeArgs(parentFile, "P1")}}
        ),
        hostScriptText("PARENT_R1"),
        // 子代理 1: 写相对路径 + 已记住的外部文件 (都不应再询问)
        hostScriptCalls(
            "SUB_PRE",
            {
                {"call_rel", "agentxx_filesystem_write", writeArgs("child.txt", "C")},
                {"call_mem", "agentxx_filesystem_write", writeArgs(parentFile, "P2")},
            }
        ),
        hostScriptText("SUB_OK1"),
        // 子代理 2: 主会话完全授权后, 子代理写外部新文件也不询问
        hostScriptCalls(
            "SUB_FULL_PRE",
            {{"call_fa", "agentxx_filesystem_write", writeArgs(fullAuthFile, "F")}}
        ),
        hostScriptText("SUB_OK2"),
        // 子代理 3: 主会话 worktree 隔离, 子代理写主检出被拒, 写允许目录放行
        hostScriptCalls(
            "SUB_ISO_PRE",
            {
                {"call_blocked", "agentxx_filesystem_write", writeArgs(blockedFile, "B")},
                {"call_inside", "agentxx_filesystem_write", writeArgs(insideFile, "I")},
            }
        ),
        hostScriptText("SUB_OK3"),
    };

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    hostCfg.pluginList.push_back(agentxx::agent::PluginConfig{.path = pluginDir});
    auto                                     host   = agentxx::agent::AgentHost::create(hostCfg);
    auto                                     mockIO = std::make_shared<HostMockIO>();
    // 子代理不应再询问; 万一启了询问由这个应答端接住, 不会卡死超时
    auto pendingResponder = std::make_shared<HostPendingResponder>(host, false);
    pendingResponder->start(io);
    std::shared_ptr<agentxx::agent::Session> parentSession;
    std::atomic<bool>                        finished{false};
    bool turn1Error = false;
    bool run1Error  = false;
    bool run2Error  = false;
    bool run3Error  = false;
    std::string run1Content;
    std::string run2Content;
    std::string run3Content;
    mockIO->rememberFirstPermission = true;
    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            co_await host->loadPluginsAsync();
            auto cfg                          = makeSimConfig(baseUrl);
            cfg->permissionMode               = agentxx::agent::PermissionMode::Ask;
            cfg->workDir                      = configWd.string();
            cfg->toolcallRepeatCheckThreshold = 0;
            auto agent                        = host->createAgent(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            auto ctx      = agent->getContext();
            parentSession = ctx->getSession("parent-session");
            ctx->setSessionWorkDir("parent-session", sessionWd.string());

            // 子代理走统一创建与运行入口 (与 `agentxx_agent_run` 工具同一份请求)
            auto runSubagent
                = [&](std::string message) -> asio::awaitable<agentxx::events::RespAgentRun> {
                agentxx::events::RequestAgentRun req;
                req.agentType       = "agentxx.agent_task";
                req.message         = std::move(message);
                req.callerSessionId = "parent-session";
                co_return co_await host->runAgentSession(std::move(req), agent->getContext());
            };

            auto t1     = co_await agent->runTurnAsync("parent-session", "remember rule", mockIO);
            turn1Error  = t1.hasError;
            auto r1     = co_await runSubagent("inherit rules");
            run1Error   = r1.hasError;
            run1Content = r1.content;

            if (auto* perm = hostPermissionHandle(ctx)) {
                perm->setRootAccessPolicy(agentxx::base::AccessPolicy::Allow);
            }
            auto r2     = co_await runSubagent("full auth");
            run2Error   = r2.hasError;
            run2Content = r2.content;

            if (auto* perm = hostPermissionHandle(ctx)) {
                perm->setSessionIsolation(
                    "parent-session",
                    agentxx::middleware::SessionFsIsolation{
                        .allowPath     = sessionWd.string(),
                        .denyWritePath = base.string(),
                    }
                );
            }
            auto r3     = co_await runSubagent("isolation");
            run3Error   = r3.hasError;
            run3Content = r3.content;
            co_await shutdownHostAgent(host, agent);
            finished    = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_FALSE(turn1Error);
    XX_TEST_EXPECT_FALSE(run1Error);
    XX_TEST_EXPECT_FALSE(run2Error);
    XX_TEST_EXPECT_FALSE(run3Error);
    // 只有第一轮主会话自己的写入问过一次 (选了"记住选择"); 三次子代理都没有再询问
    XX_TEST_EXPECT_EQ(mockIO->permissionCalls, 1);
    XX_TEST_EXPECT_EQ(pendingResponder->permissionCalls(), 0);
    // 工作目录覆写: 子代理写相对路径落在会话工作目录, 不落在 agent 配置目录
    XX_TEST_EXPECT_EQ(hostReadFile(sessionWd / "child.txt"), std::string{"C"});
    XX_TEST_EXPECT_FALSE(fs::exists(configWd / "child.txt", ec));
    // 记住的规则: 子代理写同一外部文件不再询问, 内容被覆盖
    XX_TEST_EXPECT_EQ(hostReadFile(outside / "parent.txt"), std::string{"P2"});
    // 完全授权状态: 子代理写外部新文件直接放行
    XX_TEST_EXPECT_EQ(hostReadFile(outside / "fullauth.txt"), std::string{"F"});
    // worktree 会话隔离: 写主检出被拒, 写允许目录放行
    XX_TEST_EXPECT_FALSE(fs::exists(base / "blocked.txt", ec));
    XX_TEST_EXPECT_EQ(hostReadFile(sessionWd / "inside.txt"), std::string{"I"});

    XX_TEST_EXPECT_TRUE(run1Content.find("SUB_OK1") != std::string::npos);
    XX_TEST_EXPECT_TRUE(run2Content.find("SUB_OK2") != std::string::npos);
    XX_TEST_EXPECT_TRUE(run3Content.find("SUB_OK3") != std::string::npos);

    pendingResponder->stop();
    fs::remove_all(base, ec);
    g_da_sim_response_script = std::vector<utilxx_base::Json>{};
    co_return;
}

/// 子代理里创建的后台任务: 结果投递给子代理会话
/// - 结果在子代理下一次模型调用前注入上下文 (有事件输入消息)
/// - 该展示消息只在子代理自己的会话里: 主会话端点收不到, 主会话展示历史保持为空,
///   客户端副本 (ViewReplica) 与主会话展示历史逐条一致
/// - 子代理的权限询问由容器待处理中断表应答, 最终结果完整
asio::awaitable<void> test_host_subagent_async_task_view_not_leaked() {
    const std::string pluginDir = findPluginDirForHost("agentxx_filesystem");
    if (pluginDir.empty()) {
        TEST_INFO << "agentxx_filesystem plugin not found, skip" << std::endl;
        co_return;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto      base = fs::temp_directory_path(ec) / "agentxx_subagent_async_leak";
    fs::remove_all(base, ec);
    const auto workDir = base / "wd";
    fs::create_directories(workDir, ec);
    const auto target = base / "outside" / "leak.txt";

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM_CONTENT";
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_requests.clear();

    utilxx_base::Json storeArgs = utilxx_base::Json::object();
    storeArgs["opt"]            = "new";
    storeArgs["text"]           = "ASYNC_PAYLOAD";
    utilxx_base::Json runArgs   = utilxx_base::Json::object();
    runArgs["tool"]             = "agentxx_share_store";
    runArgs["args"]             = storeArgs;
    utilxx_base::Json writeArgs = utilxx_base::Json::object();
    writeArgs["path"]           = target.string();
    writeArgs["content"]        = "hello";
    g_da_sim_response_script    = std::vector<utilxx_base::Json>{
        hostScriptCalls("SUB_STEP1", {{"call_async", "agentxx_async_run", runArgs}}),
        hostScriptCalls("SUB_PRE", {{"call_write", "agentxx_filesystem_write", writeArgs}}),
        hostScriptCalls("SUB_STEP2", {{"call_store", "agentxx_share_store", storeArgs}}),
        hostScriptText("SUB_FINAL"),
    };

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    hostCfg.pluginList.push_back(agentxx::agent::PluginConfig{.path = pluginDir});
    auto                                     host   = agentxx::agent::AgentHost::create(hostCfg);
    auto                                     mockIO = std::make_shared<HostMockIO>();
    // 子代理写外部文件的权限询问进容器待处理中断表, 由这个应答端作答
    auto pendingResponder = std::make_shared<HostPendingResponder>(host, false);
    pendingResponder->start(io);
    std::shared_ptr<agentxx::agent::Session> parentSession;
    std::atomic<bool>                        finished{false};
    bool                                     turnHasError = false;
    std::string                              subContent;
    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            co_await host->loadPluginsAsync();
            auto cfg                          = makeSimConfig(baseUrl);
            cfg->permissionMode               = agentxx::agent::PermissionMode::Ask;
            cfg->workDir                      = workDir.string();
            cfg->toolcallRepeatCheckThreshold = 0;
            cfg->enableAsyncWork              = true;
            auto agent                        = host->createAgent(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            parentSession = agent->getContext()->getSession("parent-session");
            agentxx::events::RequestAgentRun req;
            req.agentType       = "agentxx.agent_task";
            req.message         = "async then write";
            req.callerSessionId = "parent-session";
            auto resp           = co_await host->runAgentSession(std::move(req), agent->getContext());
            turnHasError        = resp.hasError;
            subContent          = resp.content;
            co_await shutdownHostAgent(host, agent);
            finished            = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_FALSE(turnHasError);
    XX_TEST_EXPECT_EQ(pendingResponder->permissionCalls(), 1);
    XX_TEST_EXPECT_EQ(mockIO->permissionCalls, 0);

    // 子代理上下文收到过后台任务结果 (证明待注入输入确实在子代理里落过展示历史)
    bool subagentGotAsyncEvent = false;
    for (const auto& req : daSimRequestsSnapshot()) {
        const auto& msgs = req["messages"];
        if (!msgs.is_array()) {
            continue;
        }
        for (const auto& m : msgs) {
            if (m.value("role", std::string{}) != "user") {
                continue;
            }
            if (m.value("content", std::string{}).find("agentxx.protect.event.async.done")
                != std::string::npos) {
                subagentGotAsyncEvent = true;
            }
        }
    }
    XX_TEST_EXPECT_TRUE(subagentGotAsyncEvent);

    // 主会话端点没有收到后台任务的展示消息; 主会话展示历史里也没有事件输入行
    XX_TEST_EXPECT_FALSE(hostDeltasContainText(mockIO->deltas, "agentxx.protect.event.async.done"));
    if (parentSession) {
        for (const auto& vm : parentSession->viewWindow()) {
            XX_TEST_EXPECT_FALSE(vm.role == agentxx::agent::ViewMessage::Role::Event);
        }
    }
    // 子代理结果 = 中断前正文 + 恢复后正文, 主会话展示历史未被写入
    XX_TEST_EXPECT_TRUE(subContent.find("SUB_PRE") != std::string::npos);
    XX_TEST_EXPECT_TRUE(subContent.find("SUB_FINAL") != std::string::npos);
    if (parentSession) {
        XX_TEST_EXPECT_TRUE(parentSession->viewWindow().empty());
    }
    // 客户端副本 (ViewReplica) 与主会话展示历史逐条一致: 没有被子代理的行覆盖
    auto replica = hostReplicaFromDeltas(mockIO->deltas);
    XX_TEST_EXPECT_TRUE(hostReplicaMatchesSession(replica, parentSession));
    if (parentSession) {
        XX_TEST_EXPECT_EQ(replica.rows().size(), parentSession->viewWindow().size());
    }

    pendingResponder->stop();
    fs::remove_all(base, ec);
    g_da_sim_response_script = std::vector<utilxx_base::Json>{};
    co_return;
}

/// 子代理的普通 HIL 中断 (非权限, 这里是重复调用确认) 经会话总线冒泡到主会话端点
/// - 中断被应答后子代理继续执行, 结果完整
/// - 子代理运行期间不向主会话端点发展示增量
asio::awaitable<void> test_host_subagent_hil_bubble() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM_CONTENT";
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_requests.clear();

    utilxx_base::Json storeArgs = utilxx_base::Json::object();
    storeArgs["opt"]            = "new";
    storeArgs["text"]           = "hello";
    g_da_sim_response_script    = std::vector<utilxx_base::Json>{
        hostScriptCalls("SUB_PRE", {{"call_s1", "agentxx_share_store", storeArgs}}),
        hostScriptText("SUB_FINAL"),
    };

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    auto                                     host   = agentxx::agent::AgentHost::create(hostCfg);
    auto                                     mockIO = std::make_shared<HostMockIO>();
    // 普通 HIL 中断进容器待处理中断表, 由这个应答端回答允许
    auto pendingResponder = std::make_shared<HostPendingResponder>(host, false);
    pendingResponder->start(io);
    std::shared_ptr<agentxx::agent::Session> parentSession;
    std::atomic<bool>                        finished{false};
    bool                                     turnHasError = false;
    std::string                              subContent;
    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto cfg                          = makeSimConfig(baseUrl);
            cfg->permissionMode               = agentxx::agent::PermissionMode::Pass;
            cfg->toolcallRepeatCheckThreshold = 1;
            auto agent                        = host->createAgent(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            parentSession = agent->getContext()->getSession("parent-session");
            agentxx::events::RequestAgentRun req;
            req.agentType       = "agentxx.agent_task";
            req.message         = "save note";
            req.callerSessionId = "parent-session";
            auto resp           = co_await host->runAgentSession(std::move(req), agent->getContext());
            turnHasError        = resp.hasError;
            subContent          = resp.content;
            finished            = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_FALSE(turnHasError);
    XX_TEST_EXPECT_EQ(pendingResponder->interruptCalls(), 1);
    XX_TEST_EXPECT_EQ(mockIO->interruptCalls, 0);
    XX_TEST_EXPECT_EQ(mockIO->permissionCalls, 0);
    XX_TEST_EXPECT_TRUE(subContent.find("SUB_PRE") != std::string::npos);
    XX_TEST_EXPECT_TRUE(subContent.find("SUB_FINAL") != std::string::npos);
    XX_TEST_EXPECT_TRUE(mockIO->deltas.empty());

    pendingResponder->stop();
    g_da_sim_response_script = std::vector<utilxx_base::Json>{};
    co_return;
}

/// 子代理授权策略: 创建参数覆盖、清掉覆盖回继承、创建者已销毁按拒绝
/// - `access_policy=allow`: 写外部文件不经询问直接通过
/// - 清掉会话覆盖后回到根默认 ask: 再写要经待处理中断表询问
/// - `access_policy=deny`: 没有允许规则的目标直接拒绝, 文件不写、不询问
/// - 根默认 allow: 没给覆盖的子代理继承根默认, 直接放行
/// - 一次性子代理的创建者会话已不在: 会话覆盖写成 deny, 写外部文件被拒绝、不询问
/// - 无法识别的 access_policy 值在创建时报错
asio::awaitable<void> test_host_subagent_access_policy() {
    const std::string pluginDir = findPluginDirForHost("agentxx_filesystem");
    if (pluginDir.empty()) {
        TEST_INFO << "agentxx_filesystem plugin not found, skip" << std::endl;
        co_return;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto      base    = fs::temp_directory_path(ec) / "agentxx_subagent_access_policy";
    fs::remove_all(base, ec);
    const auto wd      = base / "wd";
    const auto outside = base / "outside";
    fs::create_directories(wd, ec);
    fs::create_directories(outside, ec);

    auto writeArgs = [](const std::string& path, const std::string& content) {
        utilxx_base::Json a = utilxx_base::Json::object();
        a["path"]           = path;
        a["content"]        = content;
        a["overwrite"]      = true;
        return a;
    };

    const std::string allowFile   = (outside / "allow.txt").string();
    const std::string clearedFile = (outside / "cleared.txt").string();
    const std::string denyFile    = (outside / "deny.txt").string();
    const std::string inheritFile = (outside / "inherit.txt").string();
    const std::string goneFile    = (outside / "gone.txt").string();

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM_CONTENT";
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_requests.clear();
    g_da_sim_response_script      = std::vector<utilxx_base::Json>{
        hostScriptCalls(
            "A_PRE",
            {{"call_a", "agentxx_filesystem_write", writeArgs(allowFile, "A")}}
        ),
        hostScriptText("RUN_ALLOW_OK"),
        hostScriptCalls(
            "C_PRE",
            {{"call_c", "agentxx_filesystem_write", writeArgs(clearedFile, "C")}}
        ),
        hostScriptText("RUN_CLEAR_OK"),
        hostScriptCalls(
            "D_PRE",
            {{"call_d", "agentxx_filesystem_write", writeArgs(denyFile, "D")}}
        ),
        hostScriptText("RUN_DENY_OK"),
        hostScriptCalls(
            "I_PRE",
            {{"call_i", "agentxx_filesystem_write", writeArgs(inheritFile, "I")}}
        ),
        hostScriptText("RUN_INHERIT_OK"),
        hostScriptCalls(
            "G_PRE",
            {{"call_g", "agentxx_filesystem_write", writeArgs(goneFile, "G")}}
        ),
        hostScriptText("RUN_GONE_OK"),
    };

    auto                                     io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    hostCfg.pluginList.push_back(agentxx::agent::PluginConfig{.path = pluginDir});
    auto host             = agentxx::agent::AgentHost::create(hostCfg);
    auto pendingResponder = std::make_shared<HostPendingResponder>(host, false);
    pendingResponder->start(io);

    std::atomic<bool> finished{false};
    bool              badHasError  = false;
    std::string       badError;
    bool              allowHasError   = false;
    bool              allowCanceled   = false;
    std::string       allowContent;
    std::string       allowSessionId;
    bool              allowPolicyIsAllow = false;
    int               pendingAfterAllow  = -1;
    bool              clearPolicyIsAsk  = false;
    bool              clearHasError     = false;
    bool              clearCanceled     = false;
    std::string       clearContent;
    int               pendingAfterClear = -1;
    bool              denyHasError   = false;
    bool              denyCanceled   = false;
    std::string       denyContent;
    bool              denyPolicyIsDeny = false;
    int               pendingAfterDeny = -1;
    bool              inheritHasError   = false;
    bool              inheritCanceled   = false;
    std::string       inheritContent;
    bool              inheritPolicyIsAllow = false;
    int               pendingAfterInherit = -1;
    bool              goneBatchOk     = false;
    bool              goneHasError    = true;
    bool              goneCanceled    = true;
    std::string       goneContent;
    int               pendingAfterGone = -1;

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            co_await host->loadPluginsAsync();
            auto cfg                          = makeSimConfig(baseUrl);
            cfg->permissionMode               = agentxx::agent::PermissionMode::Ask;
            cfg->workDir                      = wd.string();
            cfg->toolcallRepeatCheckThreshold = 0;
            auto agent                        = host->createAgent(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            auto ctx = agent->getContext();
            (void)ctx->getSession("parent-session");
            auto* perm = hostPermissionHandle(ctx);

            // 0) 无法识别的 access_policy 值: 创建时报错, 不发起模型请求
            {
                agentxx::events::RequestAgentRun req;
                req.agentType       = "agentxx.agent_task";
                req.message         = "bad policy";
                req.callerSessionId = "parent-session";
                req.accessPolicy    = "bogus";
                auto resp = co_await host->runAgentSession(std::move(req), ctx);
                badHasError = resp.hasError;
                badError    = resp.errorMessage;
            }

            // 1) access_policy=allow 覆盖
            {
                agentxx::events::RequestAgentRun req;
                req.agentType       = "agentxx.agent_task";
                req.message         = "write allow";
                req.callerSessionId = "parent-session";
                req.accessPolicy    = "allow";
                auto resp           = co_await host->runAgentSession(std::move(req), ctx);
                allowHasError       = resp.hasError;
                allowCanceled       = resp.canceled;
                allowContent        = resp.content;
                allowSessionId      = resp.agentSessionId;
                allowPolicyIsAllow  = perm != nullptr && !allowSessionId.empty()
                                   && perm->group().effectiveAccessPolicy(allowSessionId)
                                          == agentxx::base::AccessPolicy::Allow;
                pendingAfterAllow = pendingResponder->permissionCalls();
            }

            // 2) 清掉会话覆盖: 回到继承 (根默认 ask), 再写外部文件要询问
            {
                if (perm != nullptr && !allowSessionId.empty()) {
                    perm->setSessionAccessPolicy(allowSessionId, std::nullopt);
                    clearPolicyIsAsk = perm->group().effectiveAccessPolicy(allowSessionId)
                                       == agentxx::base::AccessPolicy::Ask;
                }
                agentxx::events::RequestAgentRun req;
                req.agentSessionId  = allowSessionId;
                req.agentType       = "agentxx.agent_task";
                req.message         = "write cleared";
                req.callerSessionId = "parent-session";
                auto resp           = co_await host->runAgentSession(std::move(req), ctx);
                clearHasError       = resp.hasError;
                clearCanceled       = resp.canceled;
                clearContent        = resp.content;
                pendingAfterClear   = pendingResponder->permissionCalls();
            }

            // 3) access_policy=deny 覆盖: 需要询问的目标直接拒绝, 不问人
            {
                agentxx::events::RequestAgentRun req;
                req.agentType       = "agentxx.agent_task";
                req.message         = "write deny";
                req.callerSessionId = "parent-session";
                req.accessPolicy    = "deny";
                auto resp           = co_await host->runAgentSession(std::move(req), ctx);
                denyHasError        = resp.hasError;
                denyCanceled        = resp.canceled;
                denyContent         = resp.content;
                denyPolicyIsDeny    = perm != nullptr && !resp.agentSessionId.empty()
                                   && perm->group().effectiveAccessPolicy(resp.agentSessionId)
                                          == agentxx::base::AccessPolicy::Deny;
                pendingAfterDeny = pendingResponder->permissionCalls();
            }

            // 4) 根默认 allow: 子代理没给覆盖时继承, 直接放行
            if (perm != nullptr) {
                perm->setRootAccessPolicy(agentxx::base::AccessPolicy::Allow);
            }
            {
                agentxx::events::RequestAgentRun req;
                req.agentType       = "agentxx.agent_task";
                req.message         = "write inherit";
                req.callerSessionId = "parent-session";
                auto resp           = co_await host->runAgentSession(std::move(req), ctx);
                inheritHasError     = resp.hasError;
                inheritCanceled     = resp.canceled;
                inheritContent      = resp.content;
                inheritPolicyIsAllow
                    = perm != nullptr && !resp.agentSessionId.empty()
                      && perm->group().effectiveAccessPolicy(resp.agentSessionId)
                             == agentxx::base::AccessPolicy::Allow;
                pendingAfterInherit = pendingResponder->permissionCalls();
            }
            if (perm != nullptr) {
                perm->setRootAccessPolicy(agentxx::base::AccessPolicy::Ask);
            }

            // 5) 创建者已销毁的一次性子代理: 会话覆盖写成 deny
            {
                agentxx::events::SubagentBatchItem item{
                    .agentType    = "subagent_task",
                    .systemPrompt = "You are a worker.",
                    .message      = "write gone",
                    .resultId     = "call_gone",
                };
                item.inherit = agentxx::agent::SubagentInherit::full();
                agentxx::events::RequestSubagentBatch batchReq{
                    .parentAgentName = "root",
                    .parentSessionId = "gone-parent",
                    .cancelToken     = nullptr,
                    .tasks           = {item},
                };
                auto batch = co_await ctx->bus->request<
                    agentxx::events::RequestSubagentBatch,
                    agentxx::events::RespSubagentBatch>(
                    agentxx::events::Topic::Subagent,
                    batchReq,
                    std::chrono::seconds(30)
                );
                goneBatchOk = batch.has_value() && batch->results.size() == 1;
                if (goneBatchOk) {
                    const auto& itemResult = batch->results[0];
                    goneHasError           = itemResult.hasError;
                    goneCanceled           = itemResult.Canceled;
                    goneContent            = itemResult.content;
                }
                pendingAfterGone = pendingResponder->permissionCalls();
            }

            co_await shutdownHostAgent(host, agent);
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(badHasError);
    XX_TEST_EXPECT_TRUE(badError.find("access_policy") != std::string::npos);

    XX_TEST_EXPECT_FALSE(allowHasError);
    XX_TEST_EXPECT_FALSE(allowCanceled);
    XX_TEST_EXPECT_TRUE(allowPolicyIsAllow);
    XX_TEST_EXPECT_TRUE(allowContent.find("RUN_ALLOW_OK") != std::string::npos);
    XX_TEST_EXPECT_EQ(hostReadFile(allowFile), std::string{"A"});
    XX_TEST_EXPECT_EQ(pendingAfterAllow, 0);

    XX_TEST_EXPECT_TRUE(clearPolicyIsAsk);
    XX_TEST_EXPECT_FALSE(clearHasError);
    XX_TEST_EXPECT_FALSE(clearCanceled);
    XX_TEST_EXPECT_TRUE(clearContent.find("RUN_CLEAR_OK") != std::string::npos);
    XX_TEST_EXPECT_EQ(hostReadFile(clearedFile), std::string{"C"});
    // 覆盖清掉后回到根默认 ask: 这一次走界面询问 (由待处理中断表应答)
    XX_TEST_EXPECT_EQ(pendingAfterClear, 1);

    XX_TEST_EXPECT_FALSE(denyHasError);
    XX_TEST_EXPECT_FALSE(denyCanceled);
    XX_TEST_EXPECT_TRUE(denyPolicyIsDeny);
    XX_TEST_EXPECT_TRUE(denyContent.find("RUN_DENY_OK") != std::string::npos);
    XX_TEST_EXPECT_FALSE(fs::exists(denyFile, ec));
    XX_TEST_EXPECT_EQ(pendingAfterDeny, 1);

    XX_TEST_EXPECT_FALSE(inheritHasError);
    XX_TEST_EXPECT_FALSE(inheritCanceled);
    XX_TEST_EXPECT_TRUE(inheritPolicyIsAllow);
    XX_TEST_EXPECT_TRUE(inheritContent.find("RUN_INHERIT_OK") != std::string::npos);
    XX_TEST_EXPECT_EQ(hostReadFile(inheritFile), std::string{"I"});
    XX_TEST_EXPECT_EQ(pendingAfterInherit, 1);

    XX_TEST_EXPECT_TRUE(goneBatchOk);
    XX_TEST_EXPECT_FALSE(goneHasError);
    XX_TEST_EXPECT_FALSE(goneCanceled);
    XX_TEST_EXPECT_TRUE(goneContent.find("RUN_GONE_OK") != std::string::npos);
    XX_TEST_EXPECT_FALSE(fs::exists(goneFile, ec));
    XX_TEST_EXPECT_EQ(pendingAfterGone, 1);

    pendingResponder->stop();
    fs::remove_all(base, ec);
    g_da_sim_response_script = std::vector<utilxx_base::Json>{};
    co_return;
}

/// 子代理授权策略与中断询问: allow 按已处理 (空结果) 恢复, deny 按取消收尾,
/// 两者都不发界面询问
asio::awaitable<void> test_host_subagent_access_policy_hil() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM_CONTENT";
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_requests.clear();

    utilxx_base::Json storeArgs = utilxx_base::Json::object();
    storeArgs["opt"]            = "new";
    storeArgs["text"]           = "hello";
    g_da_sim_response_script    = std::vector<utilxx_base::Json>{
        hostScriptCalls("SUB_A_PRE", {{"call_sa", "agentxx_share_store", storeArgs}}),
        hostScriptText("SUB_A_FINAL"),
        // deny 那次在中断处取消, 不会再请求下一条回复
        hostScriptCalls("SUB_D_PRE", {{"call_sd", "agentxx_share_store", storeArgs}}),
        hostScriptCalls("SUB_I_PRE", {{"call_si", "agentxx_share_store", storeArgs}}),
        hostScriptText("SUB_I_FINAL"),
    };

    auto io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    auto host             = agentxx::agent::AgentHost::create(hostCfg);
    auto pendingResponder = std::make_shared<HostPendingResponder>(host, false);
    pendingResponder->start(io);

    std::atomic<bool> finished{false};
    bool              allowHasError    = true;
    bool              allowCanceled    = true;
    std::string       allowContent;
    bool              denyHasError  = true;
    bool              denyCanceled  = false;
    std::string       denyContent;
    bool              inheritHasError = true;
    bool              inheritCanceled = true;
    std::string       inheritContent;
    int               interruptCalls  = -1;
    int               permissionCalls = -1;

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto cfg                          = makeSimConfig(baseUrl);
            cfg->permissionMode               = agentxx::agent::PermissionMode::Pass;
            cfg->toolcallRepeatCheckThreshold = 1;
            auto agent                        = host->createAgent(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            auto ctx   = agent->getContext();
            auto* perm = hostPermissionHandle(ctx);

            auto runSubagent = [&](std::string message, std::string accessPolicy)
                -> asio::awaitable<agentxx::events::RespAgentRun> {
                agentxx::events::RequestAgentRun req;
                req.agentType       = "agentxx.agent_task";
                req.message         = std::move(message);
                req.callerSessionId = "parent-session";
                req.accessPolicy    = std::move(accessPolicy);
                co_return co_await host->runAgentSession(std::move(req), ctx);
            };

            // allow: 中断按已处理 (空结果) 恢复, 回合继续跑完
            auto r1          = co_await runSubagent("save note a", "allow");
            allowHasError    = r1.hasError;
            allowCanceled    = r1.canceled;
            allowContent     = r1.content;

            // deny: 中断按取消收尾
            auto r2       = co_await runSubagent("save note d", "deny");
            denyHasError  = r2.hasError;
            denyCanceled  = r2.canceled;
            denyContent   = r2.content;

            // 根默认 allow: 没给覆盖的子代理继承, 同样按已处理恢复
            if (perm != nullptr) {
                perm->setRootAccessPolicy(agentxx::base::AccessPolicy::Allow);
            }
            auto r3          = co_await runSubagent("save note i", "");
            inheritHasError  = r3.hasError;
            inheritCanceled  = r3.canceled;
            inheritContent   = r3.content;
            if (perm != nullptr) {
                perm->setRootAccessPolicy(agentxx::base::AccessPolicy::Ask);
            }

            interruptCalls  = pendingResponder->interruptCalls();
            permissionCalls = pendingResponder->permissionCalls();
            co_await shutdownHostAgent(host, agent);
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_FALSE(allowHasError);
    XX_TEST_EXPECT_FALSE(allowCanceled);
    XX_TEST_EXPECT_TRUE(allowContent.find("SUB_A_PRE") != std::string::npos);
    XX_TEST_EXPECT_TRUE(allowContent.find("SUB_A_FINAL") != std::string::npos);

    XX_TEST_EXPECT_FALSE(denyHasError);
    XX_TEST_EXPECT_TRUE(denyCanceled);
    XX_TEST_EXPECT_TRUE(denyContent.find("SUB_I_FINAL") == std::string::npos);

    XX_TEST_EXPECT_FALSE(inheritHasError);
    XX_TEST_EXPECT_FALSE(inheritCanceled);
    XX_TEST_EXPECT_TRUE(inheritContent.find("SUB_I_PRE") != std::string::npos);
    XX_TEST_EXPECT_TRUE(inheritContent.find("SUB_I_FINAL") != std::string::npos);

    // 三次询问全由授权策略自动作答, 没有发到界面
    XX_TEST_EXPECT_EQ(interruptCalls, 0);
    XX_TEST_EXPECT_EQ(permissionCalls, 0);
    // 模型请求次数: allow 2 次 (调用 + 收尾), deny 1 次 (在中断处取消), 继承 2 次
    XX_TEST_EXPECT_EQ(g_da_sim_requests.size(), size_t{5});

    pendingResponder->stop();
    g_da_sim_response_script = std::vector<utilxx_base::Json>{};
    co_return;
}

/// 中断处理链 (核心实现): 权限询问按处理链自动允许 / 拒绝, 不需要界面应答
/// - 自动允许: 没有界面应答也通过, 不写规则表
/// - 自动拒绝: 工具结果按权限拒绝, 文件不创建
asio::awaitable<void> test_host_interrupt_chain_permission() {
    const std::string pluginDir = findPluginDirForHost("agentxx_filesystem");
    if (pluginDir.empty()) {
        TEST_INFO << "agentxx_filesystem plugin not found, skip" << std::endl;
        co_return;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto      base
        = fs::temp_directory_path(ec) / "agentxx_interrupt_chain_permission";
    fs::remove_all(base, ec);
    const auto wd      = base / "wd";
    const auto outside = base / "outside";
    fs::create_directories(wd, ec);
    fs::create_directories(outside, ec);

    auto writeArgs = [](const std::string& path, const std::string& content) {
        utilxx_base::Json a = utilxx_base::Json::object();
        a["path"]           = path;
        a["content"]        = content;
        a["overwrite"]      = true;
        return a;
    };
    const std::string allowFile = (outside / "chain_allow.txt").string();
    const std::string denyFile  = (outside / "chain_deny.txt").string();

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM_CONTENT";
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_requests.clear();
    g_da_sim_response_script      = std::vector<utilxx_base::Json>{
        hostScriptCalls(
            "P_ALLOW_PRE",
            {{"call_pa", "agentxx_filesystem_write", writeArgs(allowFile, "A")}}
        ),
        hostScriptText("P_ALLOW_FINAL"),
        hostScriptCalls(
            "P_DENY_PRE",
            {{"call_pd", "agentxx_filesystem_write", writeArgs(denyFile, "D")}}
        ),
        hostScriptText("P_DENY_FINAL"),
    };

    auto io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    hostCfg.pluginList.push_back(agentxx::agent::PluginConfig{.path = pluginDir});
    auto host = agentxx::agent::AgentHost::create(hostCfg);

    std::atomic<bool> finished{false};
    bool              allowHasError = true;
    bool              denyHasError  = true;
    size_t            rulesBefore   = 0;
    size_t            rulesAfter    = 0;

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            co_await host->loadPluginsAsync();
            auto cfg                          = makeSimConfig(baseUrl);
            cfg->permissionMode               = agentxx::agent::PermissionMode::Ask;
            cfg->workDir                      = wd.string();
            cfg->toolcallRepeatCheckThreshold = 0;
            auto agent                        = host->createAgent(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            auto  ctx  = agent->getContext();
            auto* perm = hostPermissionHandle(ctx);
            rulesBefore = perm != nullptr ? perm->group().ruleHistory().size() : 0;

            // 核心实现: 按会话 id 自动作答
            if (ctx->interruptPoint != nullptr) {
                ctx->interruptPoint->addCoreImpl(
                    "core:test:chain",
                    0,
                    [](const agentxx::feature::InterruptRequest& req,
                       const agentxx::feature::ImplContext&)
                        -> asio::awaitable<std::optional<agentxx::feature::InterruptValue>> {
                        if (req.sessionId == "chain_perm_allow") {
                            co_return agentxx::feature::InterruptValue{"allow", "test"};
                        }
                        if (req.sessionId == "chain_perm_deny") {
                            co_return agentxx::feature::InterruptValue{"deny", "test"};
                        }
                        co_return std::nullopt;
                    }
                );
            }

            // 两次轮次都不传界面 IO: 权限询问只能由处理链应答
            auto t1         = co_await agent->runTurnAsync("chain_perm_allow", "write allow", nullptr);
            allowHasError   = t1.hasError;
            rulesAfter      = perm != nullptr ? perm->group().ruleHistory().size() : 0;
            auto t2         = co_await agent->runTurnAsync("chain_perm_deny", "write deny", nullptr);
            denyHasError    = t2.hasError;
            co_await shutdownHostAgent(host, agent);
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_FALSE(allowHasError);
    XX_TEST_EXPECT_TRUE(fs::exists(allowFile, ec));
    XX_TEST_EXPECT_EQ(hostReadFile(allowFile), std::string{"A"});
    // 自动允许不写规则表 (没有记住的选择)
    XX_TEST_EXPECT_EQ(rulesAfter, rulesBefore);

    XX_TEST_EXPECT_FALSE(denyHasError);
    XX_TEST_EXPECT_FALSE(fs::exists(denyFile, ec));
    // 两次轮次各两次模型请求: 工具调用 + 收尾
    XX_TEST_EXPECT_EQ(g_da_sim_requests.size(), size_t{4});

    fs::remove_all(base, ec);
    g_da_sim_response_script = std::vector<utilxx_base::Json>{};
    co_return;
}

/// 中断处理链 (处理普通中断询问): 核心实现与根上挂载的插件实现行
/// - 核心实现按会话 id 自动允许 (已处理、空结果恢复) 与拒绝 (取消)
/// - 插件实现行 (example_feature) 按会话 id 给 allow / deny, 处理子代理会话的询问
/// - 自动应答都不发到界面 (待处理中断表没有收到任何询问)
asio::awaitable<void> test_host_interrupt_chain_hil() {
    const std::string pluginDir = findPluginDirForHost("example_feature");
    if (pluginDir.empty()) {
        TEST_INFO << "example_feature plugin not found, skip" << std::endl;
        co_return;
    }
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM_CONTENT";
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_requests.clear();

    utilxx_base::Json storeArgs = utilxx_base::Json::object();
    storeArgs["opt"]            = "new";
    storeArgs["text"]           = "hello";
    g_da_sim_response_script    = std::vector<utilxx_base::Json>{
        hostScriptCalls("INT_ALLOW_PRE", {{"call_ia", "agentxx_share_store", storeArgs}}),
        hostScriptText("INT_ALLOW_FINAL"),
        // 拒绝那次在中断处取消, 不会再请求下一条回复
        hostScriptCalls("INT_DENY_PRE", {{"call_id", "agentxx_share_store", storeArgs}}),
        hostScriptCalls(
            "INT_PLUGIN_ALLOW_PRE",
            {{"example_interrupt.allow", "agentxx_share_store", storeArgs}}
        ),
        hostScriptText("INT_PLUGIN_ALLOW_FINAL"),
        hostScriptCalls(
            "INT_PLUGIN_DENY_PRE",
            {{"example_interrupt.deny", "agentxx_share_store", storeArgs}}
        ),
    };

    auto io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    hostCfg.pluginList.push_back(agentxx::agent::PluginConfig{.path = pluginDir});
    auto host             = agentxx::agent::AgentHost::create(hostCfg);
    auto pendingResponder = std::make_shared<HostPendingResponder>(host, false);
    pendingResponder->start(io);

    std::atomic<bool> finished{false};
    bool              coreAllowHasError    = true;
    bool              coreAllowCanceled    = true;
    std::string       coreAllowContent;
    bool              coreDenyHasError     = true;
    bool              coreDenyCanceled     = false;
    std::string       coreDenyContent;
    bool              pluginAllowHasError  = true;
    bool              pluginAllowCanceled  = true;
    std::string       pluginAllowContent;
    bool              pluginDenyHasError   = true;
    bool              pluginDenyCanceled   = false;
    std::string       pluginDenyContent;
    int               interruptCalls       = -1;
    int               permissionCalls      = -1;

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            co_await host->loadPluginsAsync();
            auto cfg                          = makeSimConfig(baseUrl);
            cfg->permissionMode               = agentxx::agent::PermissionMode::Pass;
            // example_feature 的 countTokens 实现行固定返回一个很大的值; 关掉上下文压缩,
            // 这样压缩流程发起的模型中断不会混进本用例的 HIL 询问
            cfg->enableSummarization          = false;
            cfg->toolcallRepeatCheckThreshold = 1;
            auto agent                        = host->createAgent(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            auto ctx = agent->getContext();

            // 核心实现: 按工具调用 id 作答 (插件行没意见时落到这里)
            if (ctx->interruptPoint != nullptr) {
                ctx->interruptPoint->addCoreImpl(
                    "core:test:hil",
                    0,
                    [](const agentxx::feature::InterruptRequest& req,
                       const agentxx::feature::ImplContext&)
                        -> asio::awaitable<std::optional<agentxx::feature::InterruptValue>> {
                        if (req.resultId == "call_ia") {
                            co_return agentxx::feature::InterruptValue{"allow", "test"};
                        }
                        if (req.resultId == "call_id") {
                            co_return agentxx::feature::InterruptValue{"deny", "test"};
                        }
                        co_return std::nullopt;
                    }
                );
            }

            auto runSubagent = [&](std::string message)
                -> asio::awaitable<agentxx::events::RespAgentRun> {
                agentxx::events::RequestAgentRun req;
                req.agentType       = "agentxx.agent_task";
                req.message         = std::move(message);
                req.callerSessionId = "parent-session";
                co_return co_await host->runAgentSession(std::move(req), ctx);
            };

            auto r1             = co_await runSubagent("save core allow");
            coreAllowHasError   = r1.hasError;
            coreAllowCanceled   = r1.canceled;
            coreAllowContent    = r1.content;
            auto r2             = co_await runSubagent("save core deny");
            coreDenyHasError    = r2.hasError;
            coreDenyCanceled    = r2.canceled;
            coreDenyContent     = r2.content;
            auto r3             = co_await runSubagent("save plugin allow");
            pluginAllowHasError = r3.hasError;
            pluginAllowCanceled = r3.canceled;
            pluginAllowContent  = r3.content;
            auto r4             = co_await runSubagent("save plugin deny");
            pluginDenyHasError  = r4.hasError;
            pluginDenyCanceled  = r4.canceled;
            pluginDenyContent   = r4.content;

            interruptCalls  = pendingResponder->interruptCalls();
            permissionCalls = pendingResponder->permissionCalls();
            co_await shutdownHostAgent(host, agent);
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_FALSE(coreAllowHasError);
    XX_TEST_EXPECT_FALSE(coreAllowCanceled);
    XX_TEST_EXPECT_TRUE(coreAllowContent.find("INT_ALLOW_PRE") != std::string::npos);
    XX_TEST_EXPECT_TRUE(coreAllowContent.find("INT_ALLOW_FINAL") != std::string::npos);

    XX_TEST_EXPECT_FALSE(coreDenyHasError);
    XX_TEST_EXPECT_TRUE(coreDenyCanceled);
    XX_TEST_EXPECT_TRUE(coreDenyContent.find("INT_ALLOW_FINAL") == std::string::npos);

    XX_TEST_EXPECT_FALSE(pluginAllowHasError);
    XX_TEST_EXPECT_FALSE(pluginAllowCanceled);
    XX_TEST_EXPECT_TRUE(
        pluginAllowContent.find("INT_PLUGIN_ALLOW_PRE") != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(
        pluginAllowContent.find("INT_PLUGIN_ALLOW_FINAL") != std::string::npos
    );

    XX_TEST_EXPECT_FALSE(pluginDenyHasError);
    XX_TEST_EXPECT_TRUE(pluginDenyCanceled);
    XX_TEST_EXPECT_TRUE(
        pluginDenyContent.find("INT_PLUGIN_ALLOW_FINAL") == std::string::npos
    );

    // 四次询问全由处理链自动作答, 没有发到界面
    XX_TEST_EXPECT_EQ(interruptCalls, 0);
    XX_TEST_EXPECT_EQ(permissionCalls, 0);
    // 模型请求次数: 2 + 1 + 2 + 1
    XX_TEST_EXPECT_EQ(g_da_sim_requests.size(), size_t{6});

    pendingResponder->stop();
    g_da_sim_response_script = std::vector<utilxx_base::Json>{};
    co_return;
}

/// 模型直接调用 `asynchronous_only` 工具 (`agentxx_agent_run`): 返回失败结果, 不执行
/// - 失败文本说明只能经 `agentxx_async_run` 启动
/// - 不创建 agent 会话, 不再发起模型请求 (只有父会话自己的两次)
asio::awaitable<void> test_host_agent_run_direct_call_rejected() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM_CONTENT";
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_requests.clear();

    utilxx_base::Json subArgs = utilxx_base::Json::object();
    subArgs["agent_type"]    = "agentxx.agent_task";
    subArgs["message"]       = "should not run";
    g_da_sim_response_script = std::vector<utilxx_base::Json>{
        hostScriptCalls("ROOT_PRE", {{"call_direct", "agentxx_agent_run", subArgs}}),
        hostScriptText("ROOT_FINAL"),
    };

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    auto                                     host   = agentxx::agent::AgentHost::create(hostCfg);
    auto                                     mockIO = std::make_shared<HostMockIO>();
    std::shared_ptr<agentxx::agent::Session> parentSession;
    std::atomic<bool>                        finished{false};
    bool                                     turnHasError = false;
    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto cfg                          = makeSimConfig(baseUrl);
            cfg->toolcallRepeatCheckThreshold = 0;
            auto agent                        = host->createAgent(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            parentSession = agent->getContext()->getSession("parent-session");
            auto turn     = co_await agent->runTurnAsync("parent-session", "direct call", mockIO);
            turnHasError  = turn.hasError;
            finished      = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_FALSE(turnHasError);
    const std::string directResult = hostToolResultOf(parentSession, "call_direct");
    XX_TEST_EXPECT_TRUE(directResult.find("[Error:") != std::string::npos);
    XX_TEST_EXPECT_TRUE(
        directResult.find("can only be started asynchronously") != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(directResult.find("agentxx_async_run") != std::string::npos);
    // 没创建 agent 会话; 请求只有父会话的两次
    XX_TEST_EXPECT_EQ(host->registry().size(), 1u);
    XX_TEST_EXPECT_EQ(g_da_sim_requests.size(), size_t{2});

    g_da_sim_response_script = std::vector<utilxx_base::Json>{};
    co_return;
}

/// 验证: 每个根一份事件中心 (跨根隔离)
/// - 同一 AgentHost 上的两个根各自创建自己的 hub, 均标记为自有
/// - 根与子代理共用一份 hub 的行为由 event_subagent 的 emit 用例覆盖
asio::awaitable<void> test_host_root_event_hub_isolation() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content = "multi-root answer";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;

    auto io   = std::make_shared<asio::io_context>();
    auto host = agentxx::agent::AgentHost::create({.ioCtx = io});

    std::atomic<bool> finished{false};
    std::shared_ptr<agentxx::agent::AgentContext> ctx1, ctx2;
    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto cfg1 = makeSimConfig(baseUrl);
            cfg1->pluginMountPolicy = agentxx::agent::PluginMountPolicy::None;
            auto root1 = std::make_shared<agentxx::agent::CodeAgent>(cfg1);
            root1->getContext()->agentId = "root";
            co_await root1->init();
            host->attachRoot(root1);
            ctx1 = root1->getContext();

            auto cfg2 = makeSimConfig(baseUrl);
            cfg2->pluginMountPolicy = agentxx::agent::PluginMountPolicy::None;
            auto root2 = std::make_shared<agentxx::agent::CodeAgent>(cfg2);
            co_await root2->init();
            host->mountRoot(root2, {.owner = "other"});
            ctx2 = root2->getContext();
            finished = true;
            co_return;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(ctx1 != nullptr && ctx2 != nullptr);
    if (ctx1 && ctx2) {
        XX_TEST_EXPECT_TRUE(ctx1->eventHub != nullptr);
        XX_TEST_EXPECT_TRUE(ctx2->eventHub != nullptr);
        XX_TEST_EXPECT_TRUE(ctx1->eventHub != ctx2->eventHub);
        XX_TEST_EXPECT_TRUE(ctx1->eventHubOwned);
        XX_TEST_EXPECT_TRUE(ctx2->eventHubOwned);
    }
    co_return;
}

/// 验证: 借用共享事件中心的 agent 关停时按约定分组取消自己的等待
/// - 主程序约定 groupKey = `session:<sessionId>`，目标创建时自动填；watch 未指定则采用
/// - 关停借用者只取消自己会话分组的等待，不动根 hub 所有者的等待，也不关闭共享 hub
asio::awaitable<void> test_host_borrowed_hub_cancels_session_waits() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content = "ok";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;

    auto io   = std::make_shared<asio::io_context>();
    auto host = agentxx::agent::AgentHost::create({.ioCtx = io});

    std::atomic<bool> finished{false};
    std::string       childGroup;
    std::string       rootGroup;
    std::string       childWaitId;
    std::string       rootWaitId;
    bool              childBorrowed = false;
    bool              rootOwned     = false;
    bool              childCanceled = false;
    bool              rootArmed     = false;
    bool              hubAlive      = false;

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto cfg1 = makeSimConfig(baseUrl);
            cfg1->pluginMountPolicy = agentxx::agent::PluginMountPolicy::None;
            auto root = host->createAgent(cfg1);
            root->getContext()->agentId = "root";
            co_await root->init();
            host->attachRoot(root);

            auto hub = root->getContext()->eventHub;
            rootOwned = root->getContext()->eventHubOwned;

            auto cfg2 = makeSimConfig(baseUrl);
            cfg2->pluginMountPolicy = agentxx::agent::PluginMountPolicy::None;
            auto child = host->createAgent(cfg2);
            child->getContext()->agentId      = "child";
            child->getContext()->eventHub     = hub; // spawnOneTask 注入父/根 hub 的同一位置
            co_await child->init();
            childBorrowed = !child->getContext()->eventHubOwned;

            child->getContext()->getSession("child-s1");
            root->getContext()->getSession("root-s1");

            auto childTarget = agentxx::events::makeSessionEventTarget(
                child->getContext(),
                "child-s1"
            );
            auto rootTarget = agentxx::events::makeSessionEventTarget(
                root->getContext(),
                "root-s1"
            );
            childGroup = childTarget.groupKey;
            rootGroup  = rootTarget.groupKey;

            const std::string eventName = "agentxx.agent.event.borrow.wait";
            auto childWait = hub->watch(
                agentxx::events::EventWaitSpec{
                    .event    = eventName,
                    .delivery = "none",
                    .owner    = "test",
                },
                std::move(childTarget)
            );
            auto rootWait = hub->watch(
                agentxx::events::EventWaitSpec{
                    .event    = eventName,
                    .delivery = "none",
                    .owner    = "test",
                },
                std::move(rootTarget)
            );
            if (childWait) {
                childWaitId = childWait->waitId;
            }
            if (rootWait) {
                rootWaitId = rootWait->waitId;
            }

            (void)co_await child->shutdownAsync(std::chrono::milliseconds{2000});
            if (auto q = hub->queryWait(childWaitId); q) {
                childCanceled = q->state == agentxx::events::WaitState::Canceled
                                && q->closeReason == "shutdown";
            }
            if (auto q = hub->queryWait(rootWaitId); q) {
                rootArmed = q->state == agentxx::events::WaitState::Armed;
            }
            hubAlive = !hub->closed();

            if (!rootWaitId.empty()) {
                hub->cancelWait(rootWaitId);
            }
            (void)co_await root->shutdownAsync(std::chrono::milliseconds{2000});
            finished = true;
            co_return;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(rootOwned);
    XX_TEST_EXPECT_TRUE(childBorrowed);
    XX_TEST_EXPECT_EQ(childGroup, agentxx::events::sessionGroupKey("child-s1"));
    XX_TEST_EXPECT_EQ(rootGroup, agentxx::events::sessionGroupKey("root-s1"));
    XX_TEST_EXPECT_FALSE(childWaitId.empty());
    XX_TEST_EXPECT_FALSE(rootWaitId.empty());
    XX_TEST_EXPECT_TRUE(childCanceled);
    XX_TEST_EXPECT_TRUE(rootArmed);
    XX_TEST_EXPECT_TRUE(hubAlive);
    co_return;
}

/// 验证: 容器与端点不互相保活
///
/// `AgentHost::endpoint_` 持有端点、`HostEndpoint::agents_` 持有根分组; 反向引用都是弱引用,
/// 容器释放后端点与根分组随之释放 (任一反向引用是强引用就形成环, 三者到进程退出才释放)。
asio::awaitable<void> test_host_endpoint_ownership() {
    auto io = std::make_shared<asio::io_context>();

    std::weak_ptr<agentxx::agent::AgentHost>     weakHost;
    std::weak_ptr<agentxx::agent::HostEndpoint>  weakEndpoint;
    std::weak_ptr<agentxx::agent::AgentEndpoint> weakAgentEndpoint;
    {
        auto host     = agentxx::agent::AgentHost::create({.ioCtx = io});
        weakHost      = host;
        auto endpoint = host->endpoint();
        weakEndpoint  = endpoint;
        auto agentEndpoint = endpoint->getOrCreateAgentEndpoint("root");
        weakAgentEndpoint  = agentEndpoint;
        XX_TEST_EXPECT_TRUE(endpoint->host() != nullptr);
        XX_TEST_EXPECT_TRUE(agentEndpoint->endpoint() != nullptr);

        // 端点还拿着时容器也能释放: 端点不保活容器
        host.reset();
        XX_TEST_EXPECT_TRUE(weakHost.expired());
        XX_TEST_EXPECT_FALSE(weakEndpoint.expired());
        XX_TEST_EXPECT_FALSE(weakAgentEndpoint.expired());
    }
    XX_TEST_EXPECT_TRUE(weakHost.expired());
    XX_TEST_EXPECT_TRUE(weakEndpoint.expired());
    XX_TEST_EXPECT_TRUE(weakAgentEndpoint.expired());
    co_return;
}

/// 验证: 子代理的多轮工具调用不被图引擎默认超步上限截断
/// - 每轮工具调用占两个超步（llm + tools），轮数超过引擎默认的 50 超步
/// - 子代理的 RunConfig 必须覆盖 max_steps，否则二十几轮后引擎静默停止，
///   返回的只是中途收集的叙述文本，没有最终回答
asio::awaitable<void> test_host_subagent_long_tool_loop() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    auto cfg     = makeSimConfig(baseUrl);
    cfg->toolcallRepeatCheckThreshold = 0;

    constexpr int kRounds = 30;

    // 脚本: 前 kRounds 次请求各返回一次未知工具调用，最后一次返回最终回答
    std::vector<utilxx_base::Json> script;
    script.reserve(kRounds + 1);
    for (int i = 1; i <= kRounds; ++i) {
        script.push_back(utilxx_base::Json{
            {"content", "round " + std::to_string(i) + " "},
            {"tool_calls",
             utilxx_base::Json::array({
                 utilxx_base::Json{
                     {"index", 0},
                     {"id", "call_long_" + std::to_string(i)},
                     {"type", "function"},
                     {"function",
                      utilxx_base::Json{
                          {"name", "no_such_tool"},
                          {"arguments", "{}"},
                      }},
                 },
             })},
        });
    }
    script.push_back(utilxx_base::Json{{"content", "long loop final answer"}});
    g_da_sim_response_script  = std::move(script);
    g_da_sim_response_content = "";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_requests.clear();

    auto                              io = std::make_shared<asio::io_context>();
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    auto host     = agentxx::agent::AgentHost::create(hostCfg);
    std::expected<agentxx::events::RespSubagentBatch, std::string> resp;
    std::atomic<bool>                                              finished{false};

    asio::co_spawn(
        *io,
        keepAliveRun([&]() -> asio::awaitable<void> {
            auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
            co_await agent->init();
            host->attachRoot(agent);
            auto parentSession = agent->getContext()->getSession("parent-session");
            parentSession->bus
                = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);

            agentxx::events::RequestSubagentBatch req{
                .parentAgentName = "root",
                .parentSessionId = "parent-session",
                .cancelToken     = nullptr,
                .tasks           = {
                    agentxx::events::SubagentBatchItem{
                        .agentType    = "subagent_task",
                        .systemPrompt = "You are a worker.",
                        .message      = "run many tool rounds",
                        .resultId     = "call_long_loop",
                    },
                },
            };
            resp = co_await agent->getContext()
                       ->bus->request<
                           agentxx::events::RequestSubagentBatch,
                           agentxx::events::RespSubagentBatch>(
                           agentxx::events::Topic::Subagent,
                           req,
                           std::chrono::seconds(60)
                       );
            finished = true;
        }),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(resp.has_value());
    if (resp.has_value()) {
        XX_TEST_EXPECT_EQ(resp->results.size(), size_t{1});
        XX_TEST_EXPECT_FALSE(resp->results[0].hasError);
        XX_TEST_EXPECT_TRUE(
            resp->results[0].content.find("long loop final answer") != std::string::npos
        );
    }
    // 每轮一次工具调用，最后再来一次纯文本回复
    XX_TEST_EXPECT_TRUE(g_da_sim_requests.size() >= static_cast<size_t>(kRounds + 1));
    XX_TEST_EXPECT_EQ(host->registry().size(), 1u);
    XX_TEST_EXPECT_EQ(host->asyncWork().runningCount(), 0u);

    g_da_sim_response_script  = std::vector<utilxx_base::Json>{};
    g_da_sim_response_content = "";
    co_return;
}

/// 验证: 一次性子代理不写会话库、不进会话列表; agent 会话仍写入会话库并支持续跑
/// - 创建者开启会话存储: 一次性子代理正常返回结果, 但不带会话 id,
///   存储根下不新增会话目录, 会话列表前后一致
/// - 同一上下文模式同样不建子代理自己的会话库
/// - `agentxx_agent_run` 建的 agent 会话落到 `{会话存储根}/{会话 id}/session.db`,
///   结果末尾带会话标识行, 传入 agentSessionId 可续跑同一会话
/// - 创建者未开会话存储: 一次性子代理照常运行, 不返回会话 id
asio::awaitable<void> test_host_oneoff_subagent_not_stored() {
#if XX_IS_WIN_D
    const long pid = static_cast<long>(::GetCurrentProcessId());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    const auto baseDir = std::filesystem::temp_directory_path()
                         / fmt::format("agentxx_host_oneoff_store_{}", static_cast<uint64_t>(pid));
    std::error_code ec;
    std::filesystem::remove_all(baseDir, ec);
    const std::string storeRoot = (baseDir / "sessions").string();
    std::filesystem::create_directories(storeRoot, ec);

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    g_da_sim_response_content = "first answer";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;
    g_da_sim_requests.clear();

    struct Outcome {
        bool        hasError = true;
        std::string error;
        std::string content;
        std::string sessionId;
    };
    Outcome                  first, sameCtxRun, bgTool, bgResumed, noStoreFirst;
    bool                     sameCtxNoNewStoreDir = false;
    std::vector<std::string> listBefore, listAfter;
    std::vector<std::string> dirsBeforeOneOff, dirsAfterOneOff;

    // ---- 1) 创建者开启会话存储 ----
    {
        auto cfg                   = makeSimConfig(baseUrl);
        cfg->enableSessionStore    = true;
        cfg->sessionStoreDirectory = storeRoot;

        auto                              io = std::make_shared<asio::io_context>();
        agentxx::agent::AgentHost::Config hostCfg;
        hostCfg.ioCtx = io;
        auto              host = agentxx::agent::AgentHost::create(hostCfg);
        std::atomic<bool> finished{false};

        asio::co_spawn(
            *io,
            keepAliveRun([&]() -> asio::awaitable<void> {
                auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
                co_await agent->init();
                host->attachRoot(agent);
                auto ctx           = agent->getContext();
                auto parentSession = ctx->getSession("parent-session");
                parentSession->bus = std::make_shared<agentxx::events::EventBus>(
                    co_await asio::this_coro::executor
                );

                const auto listSessionIds = [&ctx]() {
                    std::vector<std::string> ids;
                    if (ctx->sessions && ctx->sessions->sessionStore) {
                        for (const auto& info : ctx->sessions->sessionStore->listSessions()) {
                            ids.push_back(info.sessionId);
                        }
                    }
                    std::sort(ids.begin(), ids.end());
                    return ids;
                };
                const auto listSessionDirs = [&storeRoot]() {
                    std::vector<std::string> names;
                    std::error_code          listEc;
                    for (const auto& entry :
                         std::filesystem::directory_iterator(storeRoot, listEc)) {
                        if (entry.is_directory(listEc)) {
                            names.push_back(entry.path().filename().string());
                        }
                    }
                    std::sort(names.begin(), names.end());
                    return names;
                };

                const auto request = [&](events::SubagentBatchItem task
                                       ) -> asio::awaitable<Outcome> {
                    Outcome out;
                    auto    resp = co_await ctx->bus
                                     ->request<
                                         events::RequestSubagentBatch,
                                         events::RespSubagentBatch>(
                                         events::Topic::Subagent,
                                         events::RequestSubagentBatch{
                                             .parentAgentName = "root",
                                             .parentSessionId = "parent-session",
                                             .tasks           = {std::move(task)},
                                         },
                                         std::chrono::seconds(30)
                                     );
                    if (resp.has_value() && resp->results.size() == 1) {
                        const auto& item = resp->results[0];
                        out.hasError     = item.hasError;
                        out.error        = item.errorMessage;
                        out.content      = item.content;
                        out.sessionId    = item.sessionId;
                    }
                    co_return out;
                };

                // 一次性子代理: 独立会话跑一轮, 不写会话库、不进列表
                listBefore       = listSessionIds();
                dirsBeforeOneOff = listSessionDirs();
                first            = co_await request(events::SubagentBatchItem{
                    .agentType    = "subagent_task",
                    .systemPrompt = "You are a worker.",
                    .message      = "first question",
                    .resultId     = "call_1",
                });
                listAfter        = listSessionIds();
                dirsAfterOneOff  = listSessionDirs();

                // 同一上下文模式: 与父会话共用会话 id, 不建子代理自己的库
                g_da_sim_response_content = "same context answer";
                sameCtxRun                = co_await request(events::SubagentBatchItem{
                    .agentType           = "subagent_task",
                    .systemPrompt        = "You are a worker.",
                    .message             = "same context question",
                    .sameContextSessionId = "parent-session",
                    .resultId            = "call_2",
                });
                sameCtxNoNewStoreDir = dirsAfterOneOff == listSessionDirs();

                // agentxx_agent_run 建的 agent 会话: 有会话库, 结果带会话标识行, 可续跑
                g_da_sim_response_content = "background answer";
                agentxx::tools::AgentRunTool runTool{"agent_run", ctx};
                utilxx_base::Json        toolArgs{
                    {"agent_type", "agentxx.agent_task"  },
                    {"message", "background question"    },
                    {"sessionId", "parent-session"       },
                    {"tool_call_id", "call_bg"           },
                };
                auto toolResult = co_await runTool.execute_async(toolArgs);
                bgTool.hasError = toolResult.status != agentxx::util::ToolStatus::Ok;
                bgTool.content  = toolResult.text;

                // 结果文本末尾的会话标识行里取出会话 id, 用它续跑
                const std::string marker = "[agent session: ";
                const auto        at     = bgTool.content.rfind(marker);
                if (at != std::string::npos) {
                    const auto begin = at + marker.size();
                    const auto end   = bgTool.content.find(']', begin);
                    if (end != std::string::npos) {
                        bgTool.sessionId = bgTool.content.substr(begin, end - begin);
                    }
                }
                if (!bgTool.sessionId.empty()) {
                    g_da_sim_response_content = "background follow-up answer";
                    utilxx_base::Json followArgs{
                        {"agentSessionId", bgTool.sessionId        },
                        {"message", "background follow-up"        },
                        {"sessionId", "parent-session"           },
                        {"tool_call_id", "call_bg2"             },
                    };
                    auto followResult   = co_await runTool.execute_async(followArgs);
                    bgResumed.hasError  = followResult.status != agentxx::util::ToolStatus::Ok;
                    bgResumed.content   = followResult.text;
                    bgResumed.sessionId = bgTool.sessionId;
                }
                finished = true;
            }),
            asio::detached
        );
        pumpIoUntil(io, finished);
    }

    // ---- 一次性子代理: 不写会话库、不进会话列表 ----
    XX_TEST_EXPECT_FALSE(first.hasError);
    XX_TEST_EXPECT_EQ(first.content, std::string{"first answer"});
    XX_TEST_EXPECT_TRUE(first.sessionId.empty());
    // 子代理不写库: 存储根下只可能出现父会话目录 (用量记账落在父会话上)
    for (const auto& name : dirsAfterOneOff) {
        if (std::find(dirsBeforeOneOff.begin(), dirsBeforeOneOff.end(), name)
            == dirsBeforeOneOff.end()) {
            XX_TEST_EXPECT_EQ(name, std::string{"parent-session"});
        }
    }
    for (const auto& name : dirsAfterOneOff) {
        XX_TEST_EXPECT_TRUE(name.rfind("subagent_", 0) != 0);
    }
    // 会话列表里没有一次性子代理登记的会话
    for (const auto& id : listAfter) {
        if (std::find(listBefore.begin(), listBefore.end(), id) == listBefore.end()) {
            XX_TEST_EXPECT_EQ(id, std::string{"parent-session"});
        }
        XX_TEST_EXPECT_TRUE(id.rfind("subagent_", 0) != 0);
    }
    // 同一上下文模式同样不新增会话目录
    XX_TEST_EXPECT_FALSE(sameCtxRun.hasError);
    XX_TEST_EXPECT_EQ(sameCtxRun.content, std::string{"same context answer"});
    XX_TEST_EXPECT_TRUE(sameCtxRun.sessionId.empty());
    XX_TEST_EXPECT_TRUE(sameCtxNoNewStoreDir);

    // ---- agentxx_agent_run: 会话写入会话库, 结果带会话标识行, 可续跑 ----
    XX_TEST_EXPECT_FALSE(bgTool.hasError);
    XX_TEST_EXPECT_TRUE(bgTool.content.find("background answer") != std::string::npos);
    XX_TEST_EXPECT_FALSE(bgTool.sessionId.empty());
    XX_TEST_EXPECT_TRUE(
        bgTool.content.find("[agent session: " + bgTool.sessionId + "]") != std::string::npos
    );
    std::error_code existsEc;
    XX_TEST_EXPECT_TRUE(std::filesystem::exists(
        std::filesystem::path{storeRoot} / bgTool.sessionId / "session.db",
        existsEc
    ));
    XX_TEST_EXPECT_FALSE(bgResumed.hasError);
    XX_TEST_EXPECT_TRUE(
        bgResumed.content.find("background follow-up answer") != std::string::npos
    );
    XX_TEST_EXPECT_EQ(bgResumed.sessionId, bgTool.sessionId);

    // ---- 2) 创建者未开会话存储: 不写库, 响应不带会话 id ----
    {
        g_da_sim_response_content = "no store answer";
        auto cfg                  = makeSimConfig(baseUrl);
        cfg->enableSessionStore   = false;
        cfg->sessionStoreDirectory.clear();

        auto                              io = std::make_shared<asio::io_context>();
        agentxx::agent::AgentHost::Config hostCfg;
        hostCfg.ioCtx = io;
        auto              host = agentxx::agent::AgentHost::create(hostCfg);
        std::atomic<bool> finished{false};

        asio::co_spawn(
            *io,
            keepAliveRun([&]() -> asio::awaitable<void> {
                auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
                co_await agent->init();
                host->attachRoot(agent);
                auto ctx           = agent->getContext();
                auto parentSession = ctx->getSession("parent-session");
                parentSession->bus = std::make_shared<agentxx::events::EventBus>(
                    co_await asio::this_coro::executor
                );
                const auto request = [&](events::SubagentBatchItem task
                                       ) -> asio::awaitable<Outcome> {
                    Outcome out;
                    auto    resp = co_await ctx->bus
                                     ->request<
                                         events::RequestSubagentBatch,
                                         events::RespSubagentBatch>(
                                         events::Topic::Subagent,
                                         events::RequestSubagentBatch{
                                             .parentAgentName = "root",
                                             .parentSessionId = "parent-session",
                                             .tasks           = {std::move(task)},
                                         },
                                         std::chrono::seconds(30)
                                     );
                    if (resp.has_value() && resp->results.size() == 1) {
                        const auto& item = resp->results[0];
                        out.hasError     = item.hasError;
                        out.error        = item.errorMessage;
                        out.content      = item.content;
                        out.sessionId    = item.sessionId;
                    }
                    co_return out;
                };
                noStoreFirst = co_await request(events::SubagentBatchItem{
                    .agentType    = "subagent_task",
                    .systemPrompt = "You are a worker.",
                    .message      = "no store question",
                    .resultId     = "call_nostore_1",
                });
                finished = true;
            }),
            asio::detached
        );
        pumpIoUntil(io, finished);
    }
    // 没开存储: 正常跑完但不返回会话 id
    XX_TEST_EXPECT_FALSE(noStoreFirst.hasError);
    XX_TEST_EXPECT_EQ(noStoreFirst.content, std::string{"no store answer"});
    XX_TEST_EXPECT_TRUE(noStoreFirst.sessionId.empty());

    std::filesystem::remove_all(baseDir, ec);
    g_da_sim_response_content = "";
    co_return;
}

asio::awaitable<TestResult> run_agent_host_tests() {
    g_host_passed = 0;
    g_host_failed = 0;
    try {
        co_await test_host_registry();
        co_await test_host_endpoint_ownership();
        co_await test_host_store_root_conflict();
        co_await test_host_spawn_e2e();
        co_await test_host_subagent_runtime_wiring();
        co_await test_host_spawn_same_context();
        co_await test_host_spawn_keep_provided_system();
        co_await test_host_spawn_tool_policy();
        co_await test_host_spawn_inherit_env();
        co_await test_host_subagent_permission_bubble();
        co_await test_host_subagent_foreground_permission_result();
        co_await test_host_subagent_inherit_permission_and_workdir();
        co_await test_host_subagent_async_task_view_not_leaked();
        co_await test_host_subagent_hil_bubble();
        co_await test_host_subagent_access_policy();
        co_await test_host_subagent_access_policy_hil();
        co_await test_host_interrupt_chain_permission();
        co_await test_host_interrupt_chain_hil();
        co_await test_host_agent_run_direct_call_rejected();
        co_await test_subagent_summarization_switch();
        co_await test_host_spawn_nested_delegation();
        co_await test_host_spawn_batch();
        co_await test_host_subagent_long_tool_loop();
        co_await test_host_oneoff_subagent_not_stored();
        co_await test_host_mailbox_message();
        co_await test_host_remote_a2a();
        co_await test_host_multi_root();
        co_await test_host_session_claim();
        co_await test_host_shared_model_registry();
        co_await test_host_root_event_hub_isolation();
        co_await test_host_borrowed_hub_cancels_session_waits();
    } catch (const std::exception& e) {
        TEST_FAIL << "agent_host suite exception: " << e.what() << std::endl;
        g_host_failed++;
    }
    co_return TestResult{g_host_passed, g_host_failed};
}

} // namespace test
} // namespace agentxx
