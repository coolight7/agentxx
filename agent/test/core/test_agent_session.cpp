/// agent 会话 (`agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query`) 在主程序里的行为
///
/// 覆盖计划 §5.5 的用例:
/// 1. 等待中断的 agent 会话收到消息: 只登记 next-step 待注入输入, 不新开轮次;
///    中断被回答、轮次恢复后, 下一次 modelcall 把这条消息作为 user 消息加入上下文
/// 2. 运行中的 agent 会话收到消息: 在本次轮次的下一次 modelcall 注入, 不另开一轮
/// 3. 取消只取消当前轮: 队列不清空、置为暂停且不自动开下一轮; 下一次调用解除暂停后排队输入继续
/// 4. 空闲回收: 超时后会话被销毁, 冷会话查询报 not_found
/// 5. LRU 上限: 新增超过上限时淘汰最久未用的空闲会话; 正在跑的会话不被回收
/// 6. 父销毁级联: 销毁创建者 agent 时它创建的 agent 会话立即销毁
/// 7. 从会话库加载: 回收/重启后带 agentSessionId 调用时恢复历史并继续运行, 冷会话也能查询
/// 8. 重启恢复中断: 会话库里的持久 checkpoint 与待处理中断记录恢复成待处理列表,
///    回答后从中断处继续执行, 对应 Tip 更新为已处理
/// 9. 主会话重启恢复中断: 主会话的轮次停在中断处后, 把会话库拷到另一目录模拟重启;
///    新容器的会话运行时加载会话时恢复待处理列表 (原中断 id / 时间), 应答后
///    主会话从检查点续跑, 展示历史里的 Tip 更新为已处理
/// 10. agentxx_agent_run 附件: 工具参数里的路径/对象随消息进入 agent 会话的展示历史
///     与 LLM 输入 (模型未声明该类型时正文里补未投递说明); 超过 5 个报参数错误
/// 11. agent 类型模板: 代码登记的模板带系统提示词 (新会话用它); 未知 agent_type
///     在工具参数校验与主程序两侧都被拒绝并列出可用名
/// 12. 会话事件: agent 会话能被关注, 收到同步与流式 delta / 轮次结果;
///     运行中能经线协议取消; 能收到待处理中断列表并在线应答
/// 13. 平级存储与全局会话表: agent 会话落在 {会话存储根}/{会话 id}, 只登记在 list.db
///     (kind=agent) 不进会话列表; 从这个 agent 会话的 agent 再建立会话也落同一层
#include "agentxx-test/fixtures/bounded_wait.h"
#include "agentxx-test/fixtures/coro_util.h"
#include "agentxx-test/fixtures/endpoint_fixture.h"
#include "agentxx-test/fixtures/llm_simulator.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/base/media_attachment.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/pending_interrupt.h"
#include "agentxx/agent/session_queue.h"
#include "agentxx/agent/session_list_db.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/event_host.h"
#include "agentxx/middlewares/permission_group.h"
#include "agentxx/middlewares/subagent_manager.h"
#include "agentxx/tools/subagent.h"
#include "agentxx/util/tool_result.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见)
int g_as_passed = 0;
int g_as_failed = 0;
} // namespace

#define XX_TEST_PASSED g_as_passed
#define XX_TEST_FAILED g_as_failed

namespace agentxx {
namespace test {

using Json = utilxx_base::Json;

namespace {

/// 驱动 io 直到 done 置位 (超时记一条失败)
void pumpIoUntil(std::shared_ptr<asio::io_context> io, const std::atomic<bool>& done) {
    if (!agentxx::test::waitIoUntil(std::move(io), done)) {
        TEST_FAIL << "pumpIoUntil timed out after 30s (agent_session)" << std::endl;
        ++XX_TEST_FAILED;
    }
}

/// 协程里睡一段 (在 io 线程上, 不阻塞别的协程)
asio::awaitable<void> asSleepMs(int ms) {
    asio::steady_timer timer(co_await asio::this_coro::executor, std::chrono::milliseconds{ms});
    utilxx_base::AsioErrorCode ec;
    co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
}

/// 轮询等待条件成立 (最多 timeoutMs)
asio::awaitable<bool> asWaitUntil(std::function<bool()> cond, int timeoutMs = 8000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) {
            co_return true;
        }
        co_await asSleepMs(5);
    }
    co_return cond();
}

bool contains(std::string_view hay, std::string_view needle) {
    return hay.find(needle) != std::string_view::npos;
}

/// 模拟模型服务地址上的测试配置 (权限全放行, 固定模拟模型)
std::shared_ptr<agentxx::agent::AgentConfig> makeSimConfig(std::string_view baseUrl) {
    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = std::string{baseUrl};
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";
    cfg->permissionMode      = agentxx::agent::PermissionMode::Pass;
    return cfg;
}

/// 脚本化模型响应项: 正文 + 若干工具调用 (id / 工具名 / 参数)
using ScriptCall = std::tuple<std::string, std::string, Json>;

/// 脚本化模型响应: 一次工具调用
Json scriptToolCall(std::string content, std::string toolCallId, std::string toolName, Json args) {
    Json tc = Json::object();
    tc["index"]    = 0;
    tc["id"]       = std::move(toolCallId);
    tc["type"]     = "function";
    tc["function"] = Json{
        {"name", std::move(toolName)},
        {"arguments", args.dump()},
    };
    Json item = Json::object();
    item["content"]    = std::move(content);
    item["tool_calls"] = Json::array({std::move(tc)});
    return item;
}

/// 脚本化模型响应: 只有正文
Json scriptText(std::string content) {
    return Json{{"content", std::move(content)}};
}

/// 从工具结果文本末尾的 `[agent session: <id>]` 行取出会话 id (没有返回空)
std::string footerSessionId(std::string_view text) {
    constexpr std::string_view marker = "[agent session: ";
    const auto                 at     = text.rfind(marker);
    if (at == std::string_view::npos) {
        return {};
    }
    const auto begin = at + marker.size();
    const auto end   = text.find(']', begin);
    if (end == std::string_view::npos) {
        return {};
    }
    return std::string{text.substr(begin, end - begin)};
}

/// 容器 + 内置根 agent 的测试夹具
struct HostFixture {
    std::shared_ptr<agentxx::agent::AgentHost>   host;
    std::shared_ptr<agentxx::agent::BaseAgent>  root;
    std::shared_ptr<agentxx::agent::AgentContext> ctx;
    std::shared_ptr<agentxx::agent::AgentConfig> cfg;
    std::shared_ptr<agentxx::tools::SubAgentManagerTool> manager;
};

/// 取上下文里 subagent 管理中间件持有的工具 (agent 模板清单在它上面)
std::shared_ptr<agentxx::tools::SubAgentManagerTool>
    subagentToolOf(const std::shared_ptr<agentxx::agent::AgentContext>& ctx) {
    if (!ctx || !ctx->middlewareHandleContext) {
        return nullptr;
    }
    for (auto& handle : ctx->middlewareHandleContext->handles) {
        if (auto* m = dynamic_cast<agentxx::middleware::SubagentManagerMiddlewareHandle*>(
                handle.get()
            )) {
            return m->tool;
        }
    }
    return nullptr;
}

/// 建容器与内置根 (在 io 线程上调用)
asio::awaitable<HostFixture> buildHost(
    const std::shared_ptr<asio::io_context>&        io,
    std::string_view                                baseUrl,
    const std::function<void(agentxx::agent::AgentConfig&)>&  tweakCfg,
    const std::function<void(agentxx::agent::AgentHost::Config&)>& tweakHost
) {
    HostFixture fx;
    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = io;
    if (tweakHost) {
        tweakHost(hostCfg);
    }
    fx.host = agentxx::agent::AgentHost::create(hostCfg);
    fx.cfg  = makeSimConfig(baseUrl);
    if (tweakCfg) {
        tweakCfg(*fx.cfg);
    }
    fx.root = fx.host->createAgent(fx.cfg);
    if (!fx.root) {
        co_return fx;
    }
    co_await fx.root->init();
    fx.host->attachRoot(fx.root);
    fx.ctx     = fx.root->getContext();
    fx.manager = subagentToolOf(fx.ctx);
    co_return fx;
}

/// 三个 agent 会话工具 (与中间件注入的是同一套实现, 这里直接构造用于调用)
struct AgentTools {
    std::shared_ptr<agentxx::tools::AgentRunTool>    run;
    std::shared_ptr<agentxx::tools::AgentCancelTool> cancel;
    std::shared_ptr<agentxx::tools::AgentQueryTool>  query;
};

AgentTools toolsOf(const HostFixture& fx) {
    AgentTools tools;
    tools.run = std::make_shared<agentxx::tools::AgentRunTool>("agent_run", fx.ctx);
    tools.cancel
        = std::make_shared<agentxx::tools::AgentCancelTool>("agent_cancel", fx.ctx);
    tools.query
        = std::make_shared<agentxx::tools::AgentQueryTool>("agent_query", fx.ctx);
    return tools;
}

/// 一次 `agentxx_agent_run` 调用的结果 (分离协程写, 测试轮询等)
struct RunCall {
    std::shared_ptr<std::string>        text   = std::make_shared<std::string>();
    std::shared_ptr<int>                status = std::make_shared<int>(-1);
    std::shared_ptr<std::atomic<bool>>  done   = std::make_shared<std::atomic<bool>>(false);
};

/// 在 io 上起一次 `agentxx_agent_run` 调用 (不等它结束)
void spawnRun(
    const std::shared_ptr<asio::io_context>&            io,
    const std::shared_ptr<agentxx::tools::AgentRunTool>& tool,
    Json                                                args,
    const std::shared_ptr<RunCall>&                     call
) {
    asio::co_spawn(
        *io,
        keepAliveRun(
            [tool, args = std::move(args), call]() -> asio::awaitable<void> {
                try {
                    auto res      = co_await tool->execute_async(args);
                    *call->text   = res.text;
                    *call->status = static_cast<int>(res.status);
                } catch (const std::exception& e) {
                    *call->text   = std::string{"[threw] "} + e.what();
                    *call->status = -2;
                }
                call->done->store(true);
            }
        ),
        asio::detached
    );
}

/// 执行一次 agentxx_agent_query 并解析返回的 JSON
asio::awaitable<Json> queryData(
    const std::shared_ptr<agentxx::tools::AgentQueryTool>& tool,
    std::string_view                                      agentSessionId,
    std::string_view                                      opt
) {
    auto res = co_await tool->execute_async(
        Json{
            {"agentSessionId", std::string{agentSessionId}},
            {"opt", std::string{opt}},
            {"sessionId", "parent-session"},
        }
    );
    Json out;
    utilxx_base::catchError<bool>(
        [&]() -> bool {
            out = Json::parse(res.text);
            return true;
        },
        [&](std::string) -> bool { return false; }
    );
    if (!out.is_object()) {
        out = Json::object();
    }
    co_return out;
}

/// 根创建的第一个 agent 会话节点 (agent 会话节点的 sessionId 非空)
std::shared_ptr<agentxx::agent::AgentNode>
    firstAgentSessionNode(const std::shared_ptr<agentxx::agent::AgentHost>& host) {
    for (auto& node : host->registry().childrenOf("root")) {
        if (node && !node->sessionId.empty()) {
            return node;
        }
    }
    return nullptr;
}

/// 根创建的全部 agent 会话节点的会话 id (按节点顺序)
std::vector<std::string>
    agentSessionNodeIds(const std::shared_ptr<agentxx::agent::AgentHost>& host) {
    std::vector<std::string> ids;
    for (auto& node : host->registry().childrenOf("root")) {
        if (node && !node->sessionId.empty()) {
            ids.push_back(node->sessionId);
        }
    }
    return ids;
}

/// `share_store` 的参数 (触发工具调用用)
Json storeNewArgs(std::string_view text) {
    return Json{{"opt", "new"}, {"text", std::string{text}}};
}

} // namespace

/// 1. 等待中断的 agent 会话收到消息: 不新开轮次, 恢复后在下一次 modelcall 注入
asio::awaitable<void> test_agent_session_interrupted_next_step() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{
        scriptToolCall("STEP1", "call_s1", "agentxx_share_store", storeNewArgs("payload")),
        scriptText("FINAL ANSWER"),
    };

    auto io = std::make_shared<asio::io_context>();
    std::atomic<bool> finished{false};
    asio::co_spawn(
        *io,
        keepAliveRun(
            [&]() -> asio::awaitable<void> {
                auto fx = co_await buildHost(
                    io,
                    baseUrl,
                    [](agentxx::agent::AgentConfig& cfg) {
                        // 阈值 1: 工具调用前发起重复调用确认 (HIL 中断)
                        cfg.toolcallRepeatCheckThreshold = 1;
                    },
                    nullptr
                );
                XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.ctx != nullptr && fx.manager != nullptr);
                if (!fx.host || !fx.ctx || !fx.manager) {
                    finished = true;
                    co_return;
                }
                auto tools = toolsOf(fx);

                // 第一次调用: 新建 agent 会话, 模型调用 share_store 时进入 HIL 中断
                auto run1 = std::make_shared<RunCall>();
                spawnRun(
                    io,
                    tools.run,
                    Json{
                        {"agent_type", "agentxx.agent_task"},
                        {"message", "first message"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_1"},
                    },
                    run1
                );

                const bool gotPending = co_await asWaitUntil(
                    [&] { return !fx.host->interrupts().pendingList().empty(); },
                    5000
                );
                XX_TEST_EXPECT_TRUE(gotPending);
                if (!gotPending) {
                    finished = true;
                    co_return;
                }
                const auto items = fx.host->interrupts().pendingList();
                const auto item  = items.front();
                const std::string aId = item.sessionId;
                XX_TEST_EXPECT_FALSE(aId.empty());
                XX_TEST_EXPECT_EQ(item.node, std::string{"tools"});
                XX_TEST_EXPECT_EQ(item.handle, std::string{"repeat_toolcall"});

                // 查询: info 报 interrupted, interrupt 报出这一条
                {
                    const auto info = co_await queryData(tools.query, aId, "info");
                    XX_TEST_EXPECT_EQ(
                        info.value("state", std::string{}),
                        std::string{"interrupted"}
                    );
                    XX_TEST_EXPECT_EQ(
                        info.value("agent_type", std::string{}),
                        std::string{"agentxx.agent_task"}
                    );
                    const auto ints = co_await queryData(tools.query, aId, "interrupt");
                    const auto& arr = ints["interrupts"];
                    XX_TEST_EXPECT_TRUE(arr.is_array());
                    if (arr.is_array()) {
                        XX_TEST_EXPECT_EQ(arr.size(), size_t{1});
                        if (!arr.empty()) {
                            XX_TEST_EXPECT_EQ(
                                arr[0].value("node", std::string{}),
                                std::string{"tools"}
                            );
                            XX_TEST_EXPECT_EQ(
                                arr[0].value("handle", std::string{}),
                                std::string{"repeat_toolcall"}
                            );
                        }
                    }
                }

                // 目标会话对象 (看待注入输入)
                auto node = firstAgentSessionNode(fx.host);
                XX_TEST_EXPECT_TRUE(node != nullptr && node->agent != nullptr);
                auto subSession
                    = (node && node->agent) ? node->agent->getContext()->getSession(aId) : nullptr;
                XX_TEST_EXPECT_TRUE(subSession != nullptr);

                const int requestsBefore = g_da_sim_request_count.load();

                // 第二次调用: 目标在等待中断应答 → 只登记 next-step 待注入输入
                auto run2 = std::make_shared<RunCall>();
                spawnRun(
                    io,
                    tools.run,
                    Json{
                        {"agentSessionId", aId},
                        {"message", "second message"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_2"},
                    },
                    run2
                );
                co_await asSleepMs(80);
                XX_TEST_EXPECT_FALSE(run1->done->load());
                XX_TEST_EXPECT_FALSE(run2->done->load());
                // 没有新开轮次: 模型请求数不变
                XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), requestsBefore);
                if (subSession) {
                    XX_TEST_EXPECT_EQ(subSession->pendingInputCount(), size_t{1});
                }
                {
                    const auto info = co_await queryData(tools.query, aId, "info");
                    XX_TEST_EXPECT_EQ(
                        info.value("state", std::string{}),
                        std::string{"interrupted"}
                    );
                }

                // 回答中断 (允许这次重复调用)
                auto sts = agentxx::agent::PendingInterruptStatus::Pending;
                XX_TEST_EXPECT_TRUE(fx.host->interrupts().resolve(
                    item.agentId,
                    aId,
                    item.interruptId,
                    Json{{"allow", "true"}},
                    false,
                    &sts
                ));
                XX_TEST_EXPECT_TRUE(sts == agentxx::agent::PendingInterruptStatus::Handled);

                const bool bothDone = co_await asWaitUntil(
                    [&] { return run1->done->load() && run2->done->load(); },
                    8000
                );
                XX_TEST_EXPECT_TRUE(bothDone);
                XX_TEST_EXPECT_TRUE(
                    *run1->status == static_cast<int>(agentxx::util::ToolStatus::Ok)
                );
                XX_TEST_EXPECT_TRUE(contains(*run1->text, "FINAL ANSWER"));
                XX_TEST_EXPECT_TRUE(
                    contains(*run1->text, "[agent session: " + aId + "]")
                );
                XX_TEST_EXPECT_TRUE(
                    *run2->status == static_cast<int>(agentxx::util::ToolStatus::Ok)
                );
                XX_TEST_EXPECT_TRUE(contains(*run2->text, "FINAL ANSWER"));
                // 轮次只多了一次模型请求 (恢复后继续的那次), 没有为第二条消息另开一轮
                XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), requestsBefore + 1);

                // 第二条消息在恢复后的下一次 modelcall 开头注入, 作为 user 消息
                {
                    const auto reqs = daSimRequestsSnapshot();
                    XX_TEST_EXPECT_EQ(reqs.size(), size_t{2});
                    bool injected = false;
                    if (reqs.size() >= 2) {
                        const auto& msgs = reqs.back()["messages"];
                        if (msgs.is_array()) {
                            for (const auto& m : msgs) {
                                if (m.value("role", std::string{}) == "user"
                                    && m.value("content", std::string{})
                                           .find("second message") != std::string::npos) {
                                    injected = true;
                                }
                            }
                        }
                    }
                    XX_TEST_EXPECT_TRUE(injected);
                }
                // 提示行: 同一中断先等待后已处理
                if (subSession) {
                    bool sawHandledTip = false;
                    for (const auto& vm : subSession->viewWindow()) {
                        if (vm.role == agentxx::agent::ViewMessage::Role::Tip && vm.tip
                            && vm.tip->interrupt
                            && vm.tip->interrupt->interruptId == item.interruptId
                            && vm.tip->interrupt->status
                                   == agentxx::agent::ViewMessage::TipInterruptStatus::Handled) {
                            sawHandledTip = true;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(sawHandledTip);
                }
                {
                    const auto info = co_await queryData(tools.query, aId, "info");
                    XX_TEST_EXPECT_EQ(info.value("state", std::string{}), std::string{"idle"});
                    XX_TEST_EXPECT_EQ(
                        info.value("lastOutcome", std::string{}),
                        std::string{"completed"}
                    );
                    const auto result = co_await queryData(tools.query, aId, "result");
                    XX_TEST_EXPECT_EQ(
                        result.value("resultText", std::string{}),
                        std::string{"FINAL ANSWER"}
                    );
                }
                finished = true;
            }
        ),
        asio::detached
    );
    pumpIoUntil(io, finished);
    g_da_sim_response_script = std::vector<Json>{};
    co_return;
}

/// 2. 运行中的 agent 会话收到消息: 在本次轮次的下一次 modelcall 注入, 不另开一轮
asio::awaitable<void> test_agent_session_next_step_while_running() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_delay_ms = 300;
    g_da_sim_response_script = std::vector<Json>{
        scriptToolCall("STEP1", "call_s1", "agentxx_share_store", storeNewArgs("v")),
        scriptText("RUN FINAL"),
    };

    auto io = std::make_shared<asio::io_context>();
    std::atomic<bool> finished{false};
    asio::co_spawn(
        *io,
        keepAliveRun(
            [&]() -> asio::awaitable<void> {
                auto fx = co_await buildHost(io, baseUrl, nullptr, nullptr);
                XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.manager != nullptr);
                if (!fx.host || !fx.manager) {
                    finished = true;
                    co_return;
                }
                auto tools = toolsOf(fx);
                auto run1  = std::make_shared<RunCall>();
                spawnRun(
                    io,
                    tools.run,
                    Json{
                        {"agent_type", "agentxx.agent_task"},
                        {"message", "first message"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_1"},
                    },
                    run1
                );
                // 第一个模型请求已在路上 (模拟服务延迟 300ms)
                const bool inFlight = co_await asWaitUntil(
                    [&] { return g_da_sim_request_count.load() >= 1; },
                    5000
                );
                XX_TEST_EXPECT_TRUE(inFlight);
                auto node = firstAgentSessionNode(fx.host);
                XX_TEST_EXPECT_TRUE(node != nullptr);
                if (!node) {
                    finished = true;
                    co_return;
                }
                const std::string aId = node->sessionId;
                auto subSession       = node->agent->getContext()->getSession(aId);
                XX_TEST_EXPECT_TRUE(subSession != nullptr);

                const int requestsBefore = g_da_sim_request_count.load();
                auto      run2           = std::make_shared<RunCall>();
                spawnRun(
                    io,
                    tools.run,
                    Json{
                        {"agentSessionId", aId},
                        {"message", "injected while running"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_2"},
                    },
                    run2
                );
                // 等第二条消息登记成 next-step 待注入输入
                bool gotPendingInput = false;
                if (subSession) {
                    gotPendingInput = co_await asWaitUntil(
                        [&] { return subSession->pendingInputCount() >= 1; },
                        2000
                    );
                }
                XX_TEST_EXPECT_TRUE(gotPendingInput);
                XX_TEST_EXPECT_FALSE(run1->done->load());
                XX_TEST_EXPECT_FALSE(run2->done->load());
                // 没有为第二条消息另开一轮 (模型请求数还是原来的)
                XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), requestsBefore);

                const bool bothDone = co_await asWaitUntil(
                    [&] { return run1->done->load() && run2->done->load(); },
                    10000
                );
                XX_TEST_EXPECT_TRUE(bothDone);
                XX_TEST_EXPECT_TRUE(contains(*run1->text, "RUN FINAL"));
                XX_TEST_EXPECT_TRUE(contains(*run2->text, "RUN FINAL"));
                XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), requestsBefore + 1);

                // 第二次模型请求里, 第二条消息作为 user 消息出现
                {
                    const auto reqs = daSimRequestsSnapshot();
                    XX_TEST_EXPECT_EQ(reqs.size(), size_t{2});
                    bool injected = false;
                    if (reqs.size() >= 2) {
                        const auto& msgs = reqs.back()["messages"];
                        if (msgs.is_array()) {
                            for (const auto& m : msgs) {
                                if (m.value("role", std::string{}) == "user"
                                    && m.value("content", std::string{})
                                           .find("injected while running")
                                           != std::string::npos) {
                                    injected = true;
                                }
                            }
                        }
                    }
                    XX_TEST_EXPECT_TRUE(injected);
                }
                if (subSession) {
                    XX_TEST_EXPECT_EQ(subSession->pendingInputCount(), size_t{0});
                }
                finished = true;
            }
        ),
        asio::detached
    );
    pumpIoUntil(io, finished);
    g_da_sim_delay_ms        = 0;
    g_da_sim_response_script = std::vector<Json>{};
    co_return;
}

/// 3. 取消只取消当前轮: 队列不清空、置为暂停, 下一次调用解除暂停后排队输入继续
asio::awaitable<void> test_agent_session_cancel_pauses_queue() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "after cancel answer";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{};
    g_da_sim_delay_ms        = 400;

    auto io = std::make_shared<asio::io_context>();
    std::atomic<bool> finished{false};
    asio::co_spawn(
        *io,
        keepAliveRun(
            [&]() -> asio::awaitable<void> {
                auto fx = co_await buildHost(io, baseUrl, nullptr, nullptr);
                XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.manager != nullptr);
                if (!fx.host || !fx.manager) {
                    finished = true;
                    co_return;
                }
                auto tools = toolsOf(fx);
                auto run1  = std::make_shared<RunCall>();
                spawnRun(
                    io,
                    tools.run,
                    Json{
                        {"agent_type", "agentxx.agent_task"},
                        {"message", "turn one"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_1"},
                    },
                    run1
                );
                const bool inFlight = co_await asWaitUntil(
                    [&] { return g_da_sim_request_count.load() >= 1; },
                    5000
                );
                XX_TEST_EXPECT_TRUE(inFlight);
                auto node = firstAgentSessionNode(fx.host);
                XX_TEST_EXPECT_TRUE(node != nullptr);
                if (!node) {
                    finished = true;
                    co_return;
                }
                const std::string aId = node->sessionId;
                auto subSession       = node->agent->getContext()->getSession(aId);
                XX_TEST_EXPECT_TRUE(subSession != nullptr);

                // 运行期间再往队列里放一条输入 (暂停后它要留在队列里)
                auto hostEp = fx.host->endpoint();
                auto agentEp = hostEp ? hostEp->findAgentEndpoint("root") : nullptr;
                auto runtime = agentEp ? agentEp->findSession(aId) : nullptr;
                XX_TEST_EXPECT_TRUE(runtime != nullptr);
                if (runtime) {
                    XX_TEST_EXPECT_TRUE(runtime->submitTurnInput("queued message", "test", false));
                }

                // 取消当前轮
                auto cancelRes = co_await tools.cancel->execute_async(
                    Json{{"agentSessionId", aId}, {"reason", "test cancel"}}
                );
                XX_TEST_EXPECT_TRUE(
                    cancelRes.status == agentxx::util::ToolStatus::Ok
                );
                XX_TEST_EXPECT_TRUE(contains(cancelRes.text, "Cancel requested"));

                const bool run1Done = co_await asWaitUntil(
                    [&] { return run1->done->load(); },
                    8000
                );
                XX_TEST_EXPECT_TRUE(run1Done);
                XX_TEST_EXPECT_TRUE(
                    *run1->status == static_cast<int>(agentxx::util::ToolStatus::Canceled)
                );
                XX_TEST_EXPECT_TRUE(contains(*run1->text, "Canceled"));
                // 队列没被清空, 状态是暂停; 没有自动开下一轮
                if (subSession) {
                    XX_TEST_EXPECT_EQ(subSession->queue().size(), size_t{1});
                    XX_TEST_EXPECT_TRUE(
                        subSession->queue().state() == agentxx::agent::SessionQueueState::Paused
                    );
                    XX_TEST_EXPECT_TRUE(subSession->queue().isHalted());
                }
                const int requestsAfterCancel = g_da_sim_request_count.load();
                co_await asSleepMs(60);
                XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), requestsAfterCancel);
                {
                    const auto info = co_await queryData(tools.query, aId, "info");
                    XX_TEST_EXPECT_EQ(info.value("state", std::string{}), std::string{"idle"});
                    XX_TEST_EXPECT_EQ(
                        info.value("lastOutcome", std::string{}),
                        std::string{"canceled"}
                    );
                }

                // 下一次调用: 解除暂停, 队列里的输入随后继续 (先 queued message, 再本次输入)
                g_da_sim_delay_ms = 0;
                auto res          = co_await tools.run->execute_async(
                    Json{
                        {"agentSessionId", aId},
                        {"message", "after cancel"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_2"},
                    }
                );
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                XX_TEST_EXPECT_TRUE(contains(res.text, "after cancel answer"));
                // 两次新轮次: queued message 与 after cancel
                XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), requestsAfterCancel + 2);
                {
                    const auto reqs = daSimRequestsSnapshot();
                    bool sawQueued  = false;
                    bool sawAfter   = false;
                    for (const auto& req : reqs) {
                        const auto& msgs = req["messages"];
                        if (!msgs.is_array()) {
                            continue;
                        }
                        // 只看最后一条 user 消息 (本次轮次的输入)
                        std::string lastUser;
                        for (const auto& m : msgs) {
                            if (m.value("role", std::string{}) == "user") {
                                lastUser = m.value("content", std::string{});
                            }
                        }
                        if (lastUser == "queued message") {
                            sawQueued = true;
                        }
                        if (lastUser == "after cancel") {
                            sawAfter = true;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(sawQueued);
                    XX_TEST_EXPECT_TRUE(sawAfter);
                }
                if (subSession) {
                    XX_TEST_EXPECT_EQ(subSession->queue().size(), size_t{0});
                    XX_TEST_EXPECT_TRUE(
                        subSession->queue().state() == agentxx::agent::SessionQueueState::Idle
                    );
                }
                finished = true;
            }
        ),
        asio::detached
    );
    pumpIoUntil(io, finished);
    g_da_sim_delay_ms        = 0;
    g_da_sim_response_script = std::vector<Json>{};
    co_return;
}

/// 4. 空闲回收: 超过空闲时长的会话被销毁; 之后查询报 not_found
asio::awaitable<void> test_agent_session_idle_sweep() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "answer";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{};

    auto io = std::make_shared<asio::io_context>();
    std::atomic<bool> finished{false};
    asio::co_spawn(
        *io,
        keepAliveRun(
            [&]() -> asio::awaitable<void> {
                auto fx = co_await buildHost(
                    io,
                    baseUrl,
                    nullptr,
                    [](agentxx::agent::AgentHost::Config& hostCfg) {
                        hostCfg.agentSessionIdleTimeout = std::chrono::milliseconds{60};
                        hostCfg.maxAgentSessions        = 5;
                    }
                );
                XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.manager != nullptr);
                if (!fx.host || !fx.manager) {
                    finished = true;
                    co_return;
                }
                auto tools = toolsOf(fx);
                auto res   = co_await tools.run->execute_async(
                    Json{
                        {"agent_type", "agentxx.agent_task"},
                        {"message", "one"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_1"},
                    }
                );
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                const std::string aId = footerSessionId(res.text);
                XX_TEST_EXPECT_FALSE(aId.empty());
                XX_TEST_EXPECT_EQ(fx.host->agentSessionCount(), size_t{1});

                // 等空闲回收 (定时器或手工 sweep 都行)
                co_await asSleepMs(120);
                (void)fx.host->sweepAgentSessions();
                const bool gone = co_await asWaitUntil(
                    [&] {
                        return fx.host->agentSessionCount() == 0
                               && fx.host->registry().size() == 1
                               && fx.host->registry().contains("root");
                    },
                    5000
                );
                XX_TEST_EXPECT_TRUE(gone);

                // 已经不在内存: 没有会话库的会话查询报 not_found
                const auto info = co_await queryData(tools.query, aId, "info");
                XX_TEST_EXPECT_EQ(info.value("state", std::string{}), std::string{"not_found"});
                XX_TEST_EXPECT_EQ(fx.host->sweepAgentSessions(), size_t{0});
                finished = true;
            }
        ),
        asio::detached
    );
    pumpIoUntil(io, finished);
    co_return;
}

/// 4b. 会话回收: 权限组里的策略覆盖与创建者关系一并清掉, 不留残留
asio::awaitable<void> test_agent_session_permission_cleanup() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "answer";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{};

    auto io = std::make_shared<asio::io_context>();
    std::atomic<bool> finished{false};
    asio::co_spawn(
        *io,
        keepAliveRun(
            [&]() -> asio::awaitable<void> {
                auto fx = co_await buildHost(
                    io,
                    baseUrl,
                    nullptr,
                    [](agentxx::agent::AgentHost::Config& hostCfg) {
                        hostCfg.agentSessionIdleTimeout = std::chrono::milliseconds{60};
                        hostCfg.maxAgentSessions        = 5;
                    }
                );
                XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.manager != nullptr);
                if (!fx.host || !fx.manager || !fx.ctx || !fx.ctx->permissionGroup) {
                    finished = true;
                    co_return;
                }
                auto group = fx.ctx->permissionGroup;
                // 创建者会话的覆盖: 派生会话没有自己的覆盖时沿创建者继承
                group->setSessionAccessPolicy(
                    "parent-session",
                    agentxx::base::AccessPolicy::Allow
                );
                auto tools = toolsOf(fx);
                auto res   = co_await tools.run->execute_async(
                    Json{
                        {"agent_type", "agentxx.agent_task"},
                        {"message", "one"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_1"},
                    }
                );
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                const std::string aId = footerSessionId(res.text);
                XX_TEST_EXPECT_FALSE(aId.empty());
                if (!aId.empty()) {
                    // 新会话没有自己的覆盖, 有效策略跟着创建者会话
                    XX_TEST_EXPECT_FALSE(group->sessionAccessPolicy(aId).has_value());
                    XX_TEST_EXPECT_TRUE(
                        group->effectiveAccessPolicy(aId) == agentxx::base::AccessPolicy::Allow
                    );
                    // 写一个自己的覆盖
                    group->setSessionAccessPolicy(aId, agentxx::base::AccessPolicy::Deny);
                    XX_TEST_EXPECT_TRUE(
                        group->effectiveAccessPolicy(aId) == agentxx::base::AccessPolicy::Deny
                    );
                }

                // 等空闲回收 (会销毁派生 agent 节点并停掉会话运行时)
                co_await asSleepMs(120);
                (void)fx.host->sweepAgentSessions();
                const bool gone = co_await asWaitUntil(
                    [&] {
                        return fx.host->agentSessionCount() == 0
                               && fx.host->registry().size() == 1
                               && fx.host->registry().contains("root");
                    },
                    5000
                );
                XX_TEST_EXPECT_TRUE(gone);
                if (!aId.empty()) {
                    // 覆盖与创建者关系都清掉: 既没有自己的覆盖, 也回不到创建者的 allow
                    XX_TEST_EXPECT_FALSE(group->sessionAccessPolicy(aId).has_value());
                    XX_TEST_EXPECT_TRUE(
                        group->effectiveAccessPolicy(aId) == agentxx::base::AccessPolicy::Ask
                    );
                }
                finished = true;
            }
        ),
        asio::detached
    );
    pumpIoUntil(io, finished);
    co_return;
}

/// 5. LRU 上限: 超过上限淘汰最久未用的空闲会话; 正在跑的会话不被回收
asio::awaitable<void> test_agent_session_lru_and_running() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "answer";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{};

    // ---- 5a. 上限 2: 新增的第三个会话淘汰最久未用的空闲会话 ----
    {
        auto io = std::make_shared<asio::io_context>();
        std::atomic<bool> finished{false};
        asio::co_spawn(
            *io,
            keepAliveRun(
                [&]() -> asio::awaitable<void> {
                    auto fx = co_await buildHost(
                        io,
                        baseUrl,
                        nullptr,
                        [](agentxx::agent::AgentHost::Config& hostCfg) {
                            hostCfg.maxAgentSessions = 2;
                        }
                    );
                    XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.manager != nullptr);
                    if (!fx.host || !fx.manager) {
                        finished = true;
                        co_return;
                    }
                    auto tools = toolsOf(fx);
                    const auto runOnce = [&](const std::string& message) -> asio::awaitable<std::string> {
                        auto res = co_await tools.run->execute_async(
                            Json{
                                {"agent_type", "agentxx.agent_task"},
                                {"message", message},
                                {"sessionId", "parent-session"},
                                {"tool_call_id", "call"},
                            }
                        );
                        XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                        co_return footerSessionId(res.text);
                    };
                    const std::string aId = co_await runOnce("a");
                    const std::string bId = co_await runOnce("b");
                    const std::string cId = co_await runOnce("c");
                    XX_TEST_EXPECT_FALSE(aId.empty() || bId.empty() || cId.empty());
                    XX_TEST_EXPECT_EQ(fx.host->agentSessionCount(), size_t{2});
                    {
                        const auto infoA = co_await queryData(tools.query, aId, "info");
                        XX_TEST_EXPECT_EQ(
                            infoA.value("state", std::string{}),
                            std::string{"not_found"}
                        );
                        const auto infoC = co_await queryData(tools.query, cId, "info");
                        XX_TEST_EXPECT_EQ(
                            infoC.value("state", std::string{}),
                            std::string{"idle"}
                        );
                        const auto infoB = co_await queryData(tools.query, bId, "info");
                        XX_TEST_EXPECT_EQ(
                            infoB.value("state", std::string{}),
                            std::string{"idle"}
                        );
                    }
                    // 刷新 b 的最近使用时间 (上面最后一次查询是 b): 再新增一个会淘汰 c
                    const std::string dId = co_await runOnce("d");
                    XX_TEST_EXPECT_EQ(fx.host->agentSessionCount(), size_t{2});
                    {
                        const auto infoB = co_await queryData(tools.query, bId, "info");
                        XX_TEST_EXPECT_EQ(
                            infoB.value("state", std::string{}),
                            std::string{"idle"}
                        );
                        const auto infoC = co_await queryData(tools.query, cId, "info");
                        XX_TEST_EXPECT_EQ(
                            infoC.value("state", std::string{}),
                            std::string{"not_found"}
                        );
                        const auto infoD = co_await queryData(tools.query, dId, "info");
                        XX_TEST_EXPECT_EQ(
                            infoD.value("state", std::string{}),
                            std::string{"idle"}
                        );
                    }
                    finished = true;
                }
            ),
            asio::detached
        );
        pumpIoUntil(io, finished);
    }

    // ---- 5b. 上限 1: 正在等待中断的会话不算空闲, 不会被淘汰 ----
    {
        g_da_sim_response_script = std::vector<Json>{
            scriptToolCall("HOLD", "call_s1", "agentxx_share_store", storeNewArgs("v")),
            scriptText("B ANSWER"),
            scriptText("A FINAL"),
        };
        auto io = std::make_shared<asio::io_context>();
        std::atomic<bool> finished{false};
        asio::co_spawn(
            *io,
            keepAliveRun(
                [&]() -> asio::awaitable<void> {
                    auto fx = co_await buildHost(
                        io,
                        baseUrl,
                        [](agentxx::agent::AgentConfig& cfg) {
                            cfg.toolcallRepeatCheckThreshold = 1;
                        },
                        [](agentxx::agent::AgentHost::Config& hostCfg) {
                            hostCfg.maxAgentSessions = 1;
                        }
                    );
                    XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.manager != nullptr);
                    if (!fx.host || !fx.manager) {
                        finished = true;
                        co_return;
                    }
                    auto tools = toolsOf(fx);
                    auto runA  = std::make_shared<RunCall>();
                    spawnRun(
                        io,
                        tools.run,
                        Json{
                            {"agent_type", "agentxx.agent_task"},
                            {"message", "hold"},
                            {"sessionId", "parent-session"},
                            {"tool_call_id", "call_a"},
                        },
                        runA
                    );
                    const bool gotPending = co_await asWaitUntil(
                        [&] { return !fx.host->interrupts().pendingList().empty(); },
                        5000
                    );
                    XX_TEST_EXPECT_TRUE(gotPending);
                    if (!gotPending) {
                        finished = true;
                        co_return;
                    }
                    const auto item = fx.host->interrupts().pendingList().front();
                    const std::string aId = item.sessionId;

                    // 第二个会话跑完就被淘汰 (a 还在等待中断, 不算空闲)
                    auto resB = co_await tools.run->execute_async(
                        Json{
                            {"agent_type", "agentxx.agent_task"},
                            {"message", "short"},
                            {"sessionId", "parent-session"},
                            {"tool_call_id", "call_b"},
                        }
                    );
                    XX_TEST_EXPECT_TRUE(resB.status == agentxx::util::ToolStatus::Ok);
                    XX_TEST_EXPECT_TRUE(contains(resB.text, "B ANSWER"));
                    const std::string bId = footerSessionId(resB.text);
                    XX_TEST_EXPECT_FALSE(bId.empty());
                    XX_TEST_EXPECT_EQ(fx.host->agentSessionCount(), size_t{1});
                    XX_TEST_EXPECT_FALSE(fx.host->interrupts().pendingList().empty());
                    {
                        const auto infoA = co_await queryData(tools.query, aId, "info");
                        XX_TEST_EXPECT_EQ(
                            infoA.value("state", std::string{}),
                            std::string{"interrupted"}
                        );
                        const auto infoB = co_await queryData(tools.query, bId, "info");
                        XX_TEST_EXPECT_EQ(
                            infoB.value("state", std::string{}),
                            std::string{"not_found"}
                        );
                    }

                    // 回答中断: a 的轮次恢复并跑完
                    auto sts = agentxx::agent::PendingInterruptStatus::Pending;
                    XX_TEST_EXPECT_TRUE(fx.host->interrupts().resolve(
                        item.agentId,
                        aId,
                        item.interruptId,
                        Json{{"allow", "true"}},
                        false,
                        &sts
                    ));
                    const bool doneA = co_await asWaitUntil(
                        [&] { return runA->done->load(); },
                        8000
                    );
                    XX_TEST_EXPECT_TRUE(doneA);
                    XX_TEST_EXPECT_TRUE(contains(*runA->text, "A FINAL"));
                    XX_TEST_EXPECT_EQ(fx.host->agentSessionCount(), size_t{1});
                    const auto infoA = co_await queryData(tools.query, aId, "info");
                    XX_TEST_EXPECT_EQ(infoA.value("state", std::string{}), std::string{"idle"});
                    finished = true;
                }
            ),
            asio::detached
        );
        pumpIoUntil(io, finished);
    }
    g_da_sim_response_script = std::vector<Json>{};
    co_return;
}

/// 6. 父销毁级联: 销毁创建者 agent 时它创建的 agent 会话立即销毁
asio::awaitable<void> test_agent_session_parent_destroy_cascade() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "answer";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{};

    auto io = std::make_shared<asio::io_context>();
    std::atomic<bool> finished{false};
    asio::co_spawn(
        *io,
        keepAliveRun(
            [&]() -> asio::awaitable<void> {
                auto fx = co_await buildHost(io, baseUrl, nullptr, nullptr);
                XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.manager != nullptr);
                if (!fx.host || !fx.manager) {
                    finished = true;
                    co_return;
                }
                auto tools = toolsOf(fx);
                auto res   = co_await tools.run->execute_async(
                    Json{
                        {"agent_type", "agentxx.agent_task"},
                        {"message", "x"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_1"},
                    }
                );
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                XX_TEST_EXPECT_EQ(fx.host->agentSessionCount(), size_t{1});
                XX_TEST_EXPECT_EQ(fx.host->registry().size(), size_t{2});

                // 销毁创建者 (内置根): 它创建的 agent 会话一并销毁
                const bool destroyed = co_await fx.host->destroyAgentAsync("root");
                XX_TEST_EXPECT_TRUE(destroyed);
                XX_TEST_EXPECT_EQ(fx.host->agentSessionCount(), size_t{0});
                XX_TEST_EXPECT_EQ(fx.host->registry().size(), size_t{0});
                finished = true;
            }
        ),
        asio::detached
    );
    pumpIoUntil(io, finished);
    co_return;
}

/// 7. 从会话库加载: 换了容器 (模拟重启) 后带 agentSessionId 调用可继续运行; 冷会话可查询
asio::awaitable<void> test_agent_session_reload_from_store() {
#if XX_IS_WIN_D
    const long pid = static_cast<long>(::GetCurrentProcessId());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    const auto baseDir = std::filesystem::temp_directory_path()
                         / fmt::format("agentxx_as_reload_{}", static_cast<uint64_t>(pid));
    std::error_code ec;
    std::filesystem::remove_all(baseDir, ec);
    const std::string storeRoot = (baseDir / "sessions").string();
    std::filesystem::create_directories(storeRoot, ec);

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{
        scriptText("first answer"),
        scriptText("second answer"),
    };
    const auto storeTweak = [&](agentxx::agent::AgentConfig& cfg) {
        cfg.enableSessionStore    = true;
        cfg.sessionStoreDirectory = storeRoot;
    };

    std::shared_ptr<std::string> aId    = std::make_shared<std::string>();
    std::shared_ptr<std::string> first  = std::make_shared<std::string>();

    // ---- 阶段 1: 建会话并跑一轮 (写入磁盘) ----
    {
        auto io = std::make_shared<asio::io_context>();
        std::atomic<bool> finished{false};
        asio::co_spawn(
            *io,
            keepAliveRun(
                [&]() -> asio::awaitable<void> {
                    auto fx = co_await buildHost(io, baseUrl, storeTweak, nullptr);
                    XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.manager != nullptr);
                    if (!fx.host || !fx.manager) {
                        finished = true;
                        co_return;
                    }
                    auto tools = toolsOf(fx);
                    auto res   = co_await tools.run->execute_async(
                        Json{
                            {"agent_type", "agentxx.agent_task"},
                            {"message", "first question"},
                            {"sessionId", "parent-session"},
                            {"tool_call_id", "call_1"},
                        }
                    );
                    XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                    *first = res.text;
                    *aId   = footerSessionId(res.text);
                    XX_TEST_EXPECT_FALSE(aId->empty());
                    finished = true;
                }
            ),
            asio::detached
        );
        pumpIoUntil(io, finished);
    }
    XX_TEST_EXPECT_TRUE(contains(*first, "first answer"));
    XX_TEST_EXPECT_FALSE(aId->empty());
    // 会话文件与会话同层, 落在会话存储根下
    const auto sessionDb
        = std::filesystem::path{storeRoot} / *aId / "session.db";
    XX_TEST_EXPECT_TRUE(std::filesystem::exists(sessionDb, ec));

    // ---- 阶段 2: 新容器 (模拟重启), 先查冷会话, 再带 agentSessionId 继续运行 ----
    {
        auto io = std::make_shared<asio::io_context>();
        std::atomic<bool> finished{false};
        asio::co_spawn(
            *io,
            keepAliveRun(
                [&]() -> asio::awaitable<void> {
                    auto fx = co_await buildHost(io, baseUrl, storeTweak, nullptr);
                    XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.manager != nullptr);
                    if (!fx.host || !fx.manager) {
                        finished = true;
                        co_return;
                    }
                    auto tools = toolsOf(fx);
                    // 冷会话查询 (不加载 agent)
                    XX_TEST_EXPECT_EQ(fx.host->agentSessionCount(), size_t{0});
                    {
                        const auto info = co_await queryData(tools.query, *aId, "info");
                        XX_TEST_EXPECT_EQ(
                            info.value("state", std::string{}),
                            std::string{"idle"}
                        );
                        XX_TEST_EXPECT_EQ(
                            info.value("agent_type", std::string{}),
                            std::string{"agentxx.agent_task"}
                        );
                        XX_TEST_EXPECT_FALSE(info.value("title", std::string{}).empty());
                        const auto result = co_await queryData(tools.query, *aId, "result");
                        XX_TEST_EXPECT_EQ(
                            result.value("resultText", std::string{}),
                            std::string{"first answer"}
                        );
                    }
                    XX_TEST_EXPECT_EQ(fx.host->agentSessionCount(), size_t{0});

                    // 带 agentSessionId 继续运行: 从会话库加载历史再跑一轮
                    auto res = co_await tools.run->execute_async(
                        Json{
                            {"agentSessionId", *aId},
                            {"message", "second question"},
                            {"sessionId", "parent-session"},
                            {"tool_call_id", "call_2"},
                        }
                    );
                    XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                    XX_TEST_EXPECT_TRUE(contains(res.text, "second answer"));
                    XX_TEST_EXPECT_EQ(footerSessionId(res.text), *aId);
                    XX_TEST_EXPECT_EQ(fx.host->agentSessionCount(), size_t{1});
                    {
                        const auto info = co_await queryData(tools.query, *aId, "info");
                        XX_TEST_EXPECT_EQ(
                            info.value("state", std::string{}),
                            std::string{"idle"}
                        );
                    }
                    // 这一轮的模型请求里带着上一轮的历史与本次输入
                    {
                        const auto reqs = daSimRequestsSnapshot();
                        bool       checked = false;
                        if (!reqs.empty()) {
                            const auto text = reqs.back().dump();
                            checked = text.find("first question") != std::string::npos
                                      && text.find("first answer") != std::string::npos
                                      && text.find("second question") != std::string::npos;
                        }
                        XX_TEST_EXPECT_TRUE(checked);
                    }
                    finished = true;
                }
            ),
            asio::detached
        );
        pumpIoUntil(io, finished);
    }

    std::filesystem::remove_all(baseDir, ec);
    g_da_sim_response_script = std::vector<Json>{};
    co_return;
}

/// 8. 重启恢复中断: 持久 checkpoint 与待处理中断记录在换了容器后恢复成待处理列表,
///    回答后从中断处继续执行, 对应 Tip 更新为已处理
asio::awaitable<void> test_agent_session_restart_restores_interrupt() {
#if XX_IS_WIN_D
    const long pid = static_cast<long>(::GetCurrentProcessId());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    const auto baseDir = std::filesystem::temp_directory_path()
                         / fmt::format("agentxx_as_restart_{}", static_cast<uint64_t>(pid));
    std::error_code ec;
    std::filesystem::remove_all(baseDir, ec);
    const std::string storeRoot1 = (baseDir / "sessions1").string();
    const std::string storeRoot2 = (baseDir / "sessions2").string();
    std::filesystem::create_directories(storeRoot1, ec);
    std::filesystem::create_directories(storeRoot2, ec);

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{
        scriptToolCall("SUB_PRE", "call_s1", "agentxx_share_store", storeNewArgs("restart")),
        scriptText("PHASE2_FINAL"),
        scriptText("CLEANUP_FINAL"),
    };

    struct PendingSnapshot {
        std::string agentId;
        std::string sessionId;
        int64_t     interruptId = 0;
        std::string node;
        std::string handle;
        int64_t     createdAtMs = 0;
        int64_t     deadlineMs  = 0;
    };
    auto pending1 = std::make_shared<PendingSnapshot>();

    // ---- 阶段 1: 进入中断 (会话库里有 checkpoint 与待处理中断记录) ----
    auto io1      = std::make_shared<asio::io_context>();
    auto fx1      = std::make_shared<HostFixture>();
    auto run1     = std::make_shared<RunCall>();
    std::atomic<bool> p1Ready{false};
    asio::co_spawn(
        *io1,
        keepAliveRun(
            [&]() -> asio::awaitable<void> {
                *fx1 = co_await buildHost(
                    io1,
                    baseUrl,
                    [&](agentxx::agent::AgentConfig& cfg) {
                        cfg.toolcallRepeatCheckThreshold = 1;
                        cfg.enableSessionStore           = true;
                        cfg.sessionStoreDirectory        = storeRoot1;
                    },
                    nullptr
                );
                if (!fx1->host || !fx1->manager) {
                    p1Ready = true;
                    co_return;
                }
                auto tools = toolsOf(*fx1);
                spawnRun(
                    io1,
                    tools.run,
                    Json{
                        {"agent_type", "agentxx.agent_task"},
                        {"message", "do work"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_1"},
                    },
                    run1
                );
                const bool gotPending = co_await asWaitUntil(
                    [&] { return !fx1->host->interrupts().pendingList().empty(); },
                    5000
                );
                XX_TEST_EXPECT_TRUE(gotPending);
                if (gotPending) {
                    const auto item = fx1->host->interrupts().pendingList().front();
                    pending1->agentId     = item.agentId;
                    pending1->sessionId   = item.sessionId;
                    pending1->interruptId = item.interruptId;
                    pending1->node        = item.node;
                    pending1->handle      = item.handle;
                    pending1->createdAtMs = item.createdAtMs;
                    pending1->deadlineMs  = item.deadlineMs;
                }
                p1Ready = true;
            }
        ),
        asio::detached
    );
    pumpIoUntil(io1, p1Ready);
    XX_TEST_EXPECT_FALSE(pending1->sessionId.empty());
    XX_TEST_EXPECT_TRUE(pending1->interruptId > 0);
    XX_TEST_EXPECT_EQ(pending1->handle, std::string{"repeat_toolcall"});
    if (pending1->sessionId.empty()) {
        std::filesystem::remove_all(baseDir, ec);
        co_return;
    }

    // 把会话库文件复制一份当作"重启后的磁盘状态" (原进程的轮次还挂着等应答)
    const auto srcDir = std::filesystem::path{storeRoot1}
                        / agentxx::agent::SessionStore::sanitizeSessionId(pending1->sessionId);
    const auto dstDir = std::filesystem::path{storeRoot2}
                        / agentxx::agent::SessionStore::sanitizeSessionId(pending1->sessionId);
    std::filesystem::create_directories(dstDir, ec);
    XX_TEST_EXPECT_TRUE(std::filesystem::exists(srcDir / "session.db", ec));
    for (const auto& entry : std::filesystem::directory_iterator(srcDir, ec)) {
        if (entry.is_regular_file()) {
            std::filesystem::copy_file(
                entry.path(),
                dstDir / entry.path().filename(),
                std::filesystem::copy_options::overwrite_existing,
                ec
            );
        }
    }
    XX_TEST_EXPECT_TRUE(std::filesystem::exists(dstDir / "session.db", ec));

    // ---- 阶段 2: 新容器从复制出来的会话库恢复: 待处理列表、回答后继续执行、Tip 已处理 ----
    {
        auto io = std::make_shared<asio::io_context>();
        auto run2 = std::make_shared<RunCall>();
        std::atomic<bool> finished{false};
        asio::co_spawn(
            *io,
            keepAliveRun(
                [&]() -> asio::awaitable<void> {
                    auto fx = co_await buildHost(
                        io,
                        baseUrl,
                        [&](agentxx::agent::AgentConfig& cfg) {
                            cfg.toolcallRepeatCheckThreshold = 1;
                            cfg.enableSessionStore           = true;
                            cfg.sessionStoreDirectory        = storeRoot2;
                        },
                        nullptr
                    );
                    XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.manager != nullptr);
                    if (!fx.host || !fx.manager) {
                        finished = true;
                        co_return;
                    }
                    auto tools = toolsOf(fx);
                    XX_TEST_EXPECT_TRUE(fx.host->interrupts().pendingList().empty());

                    // 带 agentSessionId 调用: 加载会话并重进中断处理
                    spawnRun(
                        io,
                        tools.run,
                        Json{
                            {"agentSessionId", pending1->sessionId},
                            {"message", "resume message"},
                            {"sessionId", "parent-session"},
                            {"tool_call_id", "call_2"},
                        },
                        run2
                    );
                    const bool gotPending = co_await asWaitUntil(
                        [&] { return !fx.host->interrupts().pendingList().empty(); },
                        5000
                    );
                    XX_TEST_EXPECT_TRUE(gotPending);
                    if (!gotPending) {
                        finished = true;
                        co_return;
                    }
                    const auto item = fx.host->interrupts().pendingList().front();
                    // 恢复出来的条目沿用原来的中断 id、节点、handle 与时间
                    XX_TEST_EXPECT_EQ(item.interruptId, pending1->interruptId);
                    XX_TEST_EXPECT_EQ(item.sessionId, pending1->sessionId);
                    XX_TEST_EXPECT_EQ(item.node, pending1->node);
                    XX_TEST_EXPECT_EQ(item.handle, pending1->handle);
                    XX_TEST_EXPECT_EQ(item.createdAtMs, pending1->createdAtMs);
                    XX_TEST_EXPECT_EQ(item.deadlineMs, pending1->deadlineMs);
                    XX_TEST_EXPECT_FALSE(run2->done->load());

                    auto sts = agentxx::agent::PendingInterruptStatus::Pending;
                    XX_TEST_EXPECT_TRUE(fx.host->interrupts().resolve(
                        item.agentId,
                        item.sessionId,
                        item.interruptId,
                        Json{{"allow", "true"}},
                        false,
                        &sts
                    ));
                    const bool done2 = co_await asWaitUntil(
                        [&] { return run2->done->load(); },
                        8000
                    );
                    XX_TEST_EXPECT_TRUE(done2);
                    XX_TEST_EXPECT_TRUE(
                        *run2->status == static_cast<int>(agentxx::util::ToolStatus::Ok)
                    );
                    XX_TEST_EXPECT_TRUE(contains(*run2->text, "PHASE2_FINAL"));
                    XX_TEST_EXPECT_TRUE(
                        contains(*run2->text, "[agent session: " + pending1->sessionId + "]")
                    );
                    XX_TEST_EXPECT_TRUE(fx.host->interrupts().pendingList().empty());

                    // 源会话展示历史里的等待提示更新为已处理
                    auto node = firstAgentSessionNode(fx.host);
                    bool sawHandled = false;
                    if (node && node->agent) {
                        auto sess = node->agent->getContext()->getSession(pending1->sessionId);
                        if (sess) {
                            for (const auto& vm : sess->viewWindow()) {
                                if (vm.role == agentxx::agent::ViewMessage::Role::Tip && vm.tip
                                    && vm.tip->interrupt
                                    && vm.tip->interrupt->interruptId
                                           == pending1->interruptId
                                    && vm.tip->interrupt->status
                                           == agentxx::agent::ViewMessage::TipInterruptStatus::
                                               Handled) {
                                    sawHandled = true;
                                }
                            }
                        }
                    }
                    XX_TEST_EXPECT_TRUE(sawHandled);
                    finished = true;
                }
            ),
            asio::detached
        );
        pumpIoUntil(io, finished);
    }

    // ---- 收尾: 阶段 1 的进程也把中断答掉, 让它的轮次正常结束 ----
    {
        std::atomic<bool> cleaned{false};
        auto cleanup = std::make_shared<RunCall>();
        asio::co_spawn(
            *io1,
            keepAliveRun(
                [&]() -> asio::awaitable<void> {
                    auto sts = agentxx::agent::PendingInterruptStatus::Pending;
                    (void)fx1->host->interrupts().resolve(
                        pending1->agentId,
                        pending1->sessionId,
                        pending1->interruptId,
                        Json{{"allow", "true"}},
                        false,
                        &sts
                    );
                    (void)co_await asWaitUntil([&] { return run1->done->load(); }, 8000);
                    cleaned = true;
                }
            ),
            asio::detached
        );
        pumpIoUntil(io1, cleaned);
    }
    XX_TEST_EXPECT_TRUE(contains(*run1->text, "CLEANUP_FINAL"));

    // 先放掉容器 (销毁挂在 io 上的对象) 再放 io
    fx1->host.reset();
    fx1->root.reset();
    fx1->ctx.reset();
    fx1->manager.reset();
    io1.reset();

    std::filesystem::remove_all(baseDir, ec);
    g_da_sim_response_script = std::vector<Json>{};
    co_return;
}

/// 9. 主会话重启恢复中断: 主会话的轮次停在中断处后, 把会话库拷到另一目录模拟重启;
///    新容器的会话运行时加载会话时恢复待处理列表 (原中断 id / 时间), 应答后
///    主会话从检查点续跑, 展示历史里的 Tip 更新为已处理
asio::awaitable<void> test_root_session_restart_restores_interrupt() {
#if XX_IS_WIN_D
    const long pid = static_cast<long>(::GetCurrentProcessId());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    const auto baseDir = std::filesystem::temp_directory_path()
                         / fmt::format("agentxx_root_restart_{}", static_cast<uint64_t>(pid));
    std::error_code ec;
    std::filesystem::remove_all(baseDir, ec);
    const std::string storeRoot1 = (baseDir / "sessions1").string();
    const std::string storeRoot2 = (baseDir / "sessions2").string();
    std::filesystem::create_directories(storeRoot1, ec);
    std::filesystem::create_directories(storeRoot2, ec);

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{
        scriptToolCall(
            "ROOT_PRE",
            "call_r1",
            "agentxx_share_store",
            storeNewArgs("root-restart")
        ),
        scriptText("ROOT_CLEANUP_FINAL"),
        scriptText("ROOT_PHASE2_FINAL"),
    };

    const std::string sessionId = "root-session";

    struct PendingSnapshot {
        std::string agentId;
        std::string sessionId;
        int64_t     interruptId = 0;
        std::string node;
        std::string handle;
        int64_t     createdAtMs = 0;
        int64_t     deadlineMs  = 0;
    };
    auto pending1 = std::make_shared<PendingSnapshot>();

    // ---- 阶段 1: 根会话的轮次停在 HIL 中断处 (会话库已有检查点与待处理中断记录) ----
    {
        agentxx::test::EndpointIoScope endpointIoScope;
        auto                          cfg = makeSimConfig(baseUrl);
        cfg->toolcallRepeatCheckThreshold = 1;
        cfg->enableSessionStore           = true;
        cfg->sessionStoreDirectory        = storeRoot1;
        auto agent                        = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await agent->init();
        auto fx = agentxx::test::EndpointFixture::create(agent);
        fx->hello();
        fx->focus(sessionId, /*historyTail=*/0);
        fx->sendInput(sessionId, "do root work");

        const bool gotPending = co_await fx->waitUntil(
            [&] {
                return !fx->host()->interrupts().pendingList().empty();
            },
            8000
        );
        XX_TEST_EXPECT_TRUE(gotPending);
        if (gotPending) {
            const auto item       = fx->host()->interrupts().pendingList().front();
            pending1->agentId     = item.agentId;
            pending1->sessionId   = item.sessionId;
            pending1->interruptId = item.interruptId;
            pending1->node        = item.node;
            pending1->handle      = item.handle;
            pending1->createdAtMs = item.createdAtMs;
            pending1->deadlineMs  = item.deadlineMs;
        }
        XX_TEST_EXPECT_EQ(pending1->sessionId, sessionId);
        XX_TEST_EXPECT_EQ(pending1->handle, std::string{"repeat_toolcall"});

        // 把会话库文件复制一份当作"重启后的磁盘状态" (原轮次还挂在中断处等应答)
        const auto srcDir = std::filesystem::path{storeRoot1}
                            / agentxx::agent::SessionStore::sanitizeSessionId(sessionId);
        const auto dstDir = std::filesystem::path{storeRoot2}
                            / agentxx::agent::SessionStore::sanitizeSessionId(sessionId);
        std::filesystem::create_directories(dstDir, ec);
        XX_TEST_EXPECT_TRUE(std::filesystem::exists(srcDir / "session.db", ec));
        for (const auto& entry : std::filesystem::directory_iterator(srcDir, ec)) {
            if (entry.is_regular_file()) {
                std::filesystem::copy_file(
                    entry.path(),
                    dstDir / entry.path().filename(),
                    std::filesystem::copy_options::overwrite_existing,
                    ec
                );
            }
        }
        XX_TEST_EXPECT_TRUE(std::filesystem::exists(dstDir / "session.db", ec));
        {
            // 拷过来的会话库里带着中断时的持久 checkpoint (含 graphData)
            agentxx::agent::SessionStore copiedStore(storeRoot2, /*enableWriterLease=*/false);
            const auto                       cpJson = copiedStore.metaText(
                sessionId,
                "graph_checkpoint"
            );
            XX_TEST_EXPECT_FALSE(cpJson.empty());
            XX_TEST_EXPECT_TRUE(cpJson.find("xx_savedGraphData") != std::string::npos);
        }

        // 阶段 1 收尾: 回答中断, 让这一轮正常跑完
        if (pending1->interruptId > 0) {
            (void)fx->host()->interrupts().resolve(
                pending1->agentId,
                pending1->sessionId,
                pending1->interruptId,
                Json{{"allow", "true"}},
                false
            );
            const bool cleaned = co_await fx->waitUntil(
                [&] {
                    return fx->host()->interrupts().pendingList().empty()
                           && fx->countOf<agentxx::agent::WireTurnResult>() > 0;
                },
                8000
            );
            XX_TEST_EXPECT_TRUE(cleaned);
        }
    }

    // ---- 阶段 2: 新容器从复制出来的会话库加载会话: 待处理列表恢复、应答续跑、Tip 已处理 ----
    {
        agentxx::test::EndpointIoScope endpointIoScope;
        auto                          cfg = makeSimConfig(baseUrl);
        cfg->toolcallRepeatCheckThreshold = 1;
        cfg->enableSessionStore           = true;
        cfg->sessionStoreDirectory        = storeRoot2;
        auto agent                        = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await agent->init();
        auto fx = agentxx::test::EndpointFixture::create(agent);
        fx->hello();

        XX_TEST_EXPECT_TRUE(fx->host()->interrupts().pendingList().empty());
        // 会话库里的持久 checkpoint 带着中断时的 graphData: 加载前后都能判定为可恢复
        XX_TEST_EXPECT_TRUE(agent->hasInterruptedTurn(sessionId));
        fx->focus(sessionId, /*historyTail=*/0);

        const bool gotPending = co_await fx->waitUntil(
            [&] {
                return !fx->host()->interrupts().pendingList().empty();
            },
            8000
        );
        XX_TEST_EXPECT_TRUE(gotPending);
        if (!gotPending) {
            std::filesystem::remove_all(baseDir, ec);
            co_return;
        }
        const auto item = fx->host()->interrupts().pendingList().front();
        // 恢复出来的条目沿用原来的中断 id、节点、handle 与时间
        XX_TEST_EXPECT_EQ(item.interruptId, pending1->interruptId);
        XX_TEST_EXPECT_EQ(item.sessionId, pending1->sessionId);
        XX_TEST_EXPECT_EQ(item.node, pending1->node);
        XX_TEST_EXPECT_EQ(item.handle, pending1->handle);
        XX_TEST_EXPECT_EQ(item.createdAtMs, pending1->createdAtMs);
        XX_TEST_EXPECT_EQ(item.deadlineMs, pending1->deadlineMs);

        // 全量待处理列表已推给连接的客户端
        auto list = co_await fx->waitFor<agentxx::agent::WirePendingInterrupts>(
            [&](const agentxx::agent::WirePendingInterrupts& l) {
                return !l.items.empty() && l.items.front().sessionId == sessionId;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(list);

        // 应答: 恢复出来的条目没有在等的轮次, 主会话应从这里跑一轮恢复轮次
        auto sts = agentxx::agent::PendingInterruptStatus::Pending;
        XX_TEST_EXPECT_TRUE(fx->host()->interrupts().resolve(
            item.agentId,
            item.sessionId,
            item.interruptId,
            Json{{"allow", "true"}},
            false,
            &sts
        ));
        XX_TEST_EXPECT_TRUE(sts == agentxx::agent::PendingInterruptStatus::Handled);

        // 等恢复轮次跑完: 收到这一轮的轮次结果
        auto turnResult = co_await fx->waitFor<agentxx::agent::WireTurnResult>(
            [&](const agentxx::agent::WireTurnResult& r) {
                return r.sessionId == sessionId;
            },
            10000
        );
        XX_TEST_EXPECT_HAS_VALUE(turnResult);
        if (turnResult) {
            XX_TEST_EXPECT_FALSE(turnResult->hasError);
        }
        XX_TEST_EXPECT_TRUE(fx->host()->interrupts().pendingList().empty());

        // 会话从检查点续跑: 第二轮模型输出进入展示历史
        auto sess = agent->getContext()->getSession(sessionId);
        XX_TEST_EXPECT_TRUE(sess != nullptr);
        bool sawPhase2  = false;
        bool sawHandled = false;
        if (sess) {
            for (const auto& vm : sess->viewWindow()) {
                if (vm.role == agentxx::agent::ViewMessage::Role::Assistant
                    && contains(vm.text, "ROOT_PHASE2_FINAL")) {
                    sawPhase2 = true;
                }
                if (vm.role == agentxx::agent::ViewMessage::Role::Tip && vm.tip
                    && vm.tip->interrupt
                    && vm.tip->interrupt->interruptId == item.interruptId
                    && vm.tip->interrupt->status
                           == agentxx::agent::ViewMessage::TipInterruptStatus::Handled) {
                    sawHandled = true;
                }
            }
        }
        XX_TEST_EXPECT_TRUE(sawPhase2);
        XX_TEST_EXPECT_TRUE(sawHandled);
    }

    std::filesystem::remove_all(baseDir, ec);
    g_da_sim_response_script = std::vector<Json>{};
    co_return;
}

/// 10. agentxx_agent_run 附件: 工具参数里的路径/对象随消息进入 agent 会话的展示历史
///     与 LLM 输入 (模型未声明该类型时正文里补未投递说明); 超过 5 个报参数错误
asio::awaitable<void> test_agent_session_run_attachments() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{scriptText("WITH ATTACHMENT")};

    auto              io = std::make_shared<asio::io_context>();
    std::atomic<bool> finished{false};
    auto              runCall     = std::make_shared<RunCall>();
    auto              tooManyCall = std::make_shared<RunCall>();
    bool              sawUserRow  = false;
    bool              sawImageAtt = false;
    bool              sawAudioAtt = false;
    bool              sawSkipNote = false;

    asio::co_spawn(
        *io,
        keepAliveRun(
            [&]() -> asio::awaitable<void> {
                auto fx = co_await buildHost(io, baseUrl, nullptr, nullptr);
                XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.ctx != nullptr && fx.manager != nullptr);
                if (!fx.host || !fx.ctx || !fx.manager) {
                    finished = true;
                    co_return;
                }
                auto tools = toolsOf(fx);
                spawnRun(
                    io,
                    tools.run,
                    Json{
                        {"agent_type", "agentxx.agent_task"                                    },
                        {"message", "look at this"                                      },
                        {"attachments",
                         Json::array({
                             "/tmp/agentxx-pic.png",
                             Json{
                                 {"type", "audio"},
                                 {"path_or_url", "/tmp/agentxx-voice.wav"},
                             },
                         })                                                           },
                        {"sessionId", "parent-session"                                 },
                        {"tool_call_id", "call_att"                                    },
                    },
                    runCall
                );
                const bool done = co_await asWaitUntil(
                    [&] { return runCall->done->load(); },
                    8000
                );
                XX_TEST_EXPECT_TRUE(done);
                XX_TEST_EXPECT_TRUE(
                    *runCall->status == static_cast<int>(agentxx::util::ToolStatus::Ok)
                );
                XX_TEST_EXPECT_TRUE(contains(*runCall->text, "WITH ATTACHMENT"));
                const auto aId = footerSessionId(*runCall->text);
                XX_TEST_EXPECT_FALSE(aId.empty());

                // 目标会话的展示历史: 用户行带两个附件
                auto node = firstAgentSessionNode(fx.host);
                auto sess = (node && node->agent) ? node->agent->getContext()->getSession(aId)
                                                  : nullptr;
                XX_TEST_EXPECT_TRUE(sess != nullptr);
                if (sess) {
                    for (const auto& vm : sess->viewWindow()) {
                        if (vm.role != agentxx::agent::ViewMessage::Role::User || vm.attachments.empty()) {
                            continue;
                        }
                        sawUserRow = true;
                        for (const auto& att : vm.attachments) {
                            if (att.pathOrUrl == "/tmp/agentxx-pic.png"
                                && att.type == agentxx::agent::MediaType::Image
                                && att.mimeType == "image/png"
                                && att.displayName == "agentxx-pic.png") {
                                sawImageAtt = true;
                            }
                            if (att.pathOrUrl == "/tmp/agentxx-voice.wav"
                                && att.type == agentxx::agent::MediaType::Audio) {
                                sawAudioAtt = true;
                            }
                        }
                    }
                    // 模型未声明图片/音频输入: 正文里补未投递说明
                    for (const auto& msg : sess->messages()) {
                        if (msg.role == "user" && contains(msg.content, "Unsupport media")) {
                            sawSkipNote = true;
                        }
                    }
                }

                // 超过单条上限: 工具参数校验拒绝
                spawnRun(
                    io,
                    tools.run,
                    Json{
                        {"agent_type", "agentxx.agent_task"                },
                        {"message", "too many"                    },
                        {"attachments",
                         Json::array({
                             "/tmp/a1.png",
                             "/tmp/a2.png",
                             "/tmp/a3.png",
                             "/tmp/a4.png",
                             "/tmp/a5.png",
                             "/tmp/a6.png",
                         })                                  },
                        {"sessionId", "parent-session"           },
                        {"tool_call_id", "call_att_many"        },
                    },
                    tooManyCall
                );
                const bool rejected = co_await asWaitUntil(
                    [&] { return tooManyCall->done->load(); },
                    8000
                );
                XX_TEST_EXPECT_TRUE(rejected);
                XX_TEST_EXPECT_TRUE(*tooManyCall->status == -2);
                XX_TEST_EXPECT_TRUE(contains(*tooManyCall->text, "too many items"));
                finished = true;
            }
        ),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(sawUserRow);
    XX_TEST_EXPECT_TRUE(sawImageAtt);
    XX_TEST_EXPECT_TRUE(sawAudioAtt);
    XX_TEST_EXPECT_TRUE(sawSkipNote);
    g_da_sim_response_script = std::vector<Json>{};
    co_return;
}

/// 11. agent 类型模板: 代码登记的模板带系统提示词; 未知 agent_type 报错
asio::awaitable<void> test_agent_session_agent_type_templates() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{scriptText("TEMPLATE ANSWER")};

    auto              io = std::make_shared<asio::io_context>();
    std::atomic<bool> finished{false};
    auto              runCall = std::make_shared<RunCall>();
    auto              badCall = std::make_shared<RunCall>();
    bool              enumHasReviewer     = false;
    bool              enumDepictsReviewer = false;
    bool              templatePromptUsed  = false;
    bool              hostRejectsUnknown  = false;

    asio::co_spawn(
        *io,
        keepAliveRun(
            [&]() -> asio::awaitable<void> {
                auto fx = co_await buildHost(io, baseUrl, nullptr, nullptr);
                XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.ctx != nullptr);
                if (!fx.host || !fx.ctx) {
                    finished = true;
                    co_return;
                }

                // 代码登记一个模板 (名字在 agentxx. 族下, 带系统提示词)
                agentxx::agent::AgentTypeSpec spec;
                spec.name         = "agentxx.reviewer";
                spec.depict       = "Reviewer template";
                spec.systemPrompt = "TEMPLATE_SYSTEM_PROMPT";
                std::string err;
                XX_TEST_EXPECT_TRUE(fx.ctx->agentTypes->registerType(spec, &err));

                auto tools = toolsOf(fx);
                // 工具定义: enum 与说明里带上新模板
                {
                    const auto  def = tools.run->get_definition();
                    const auto& en  = def.parameters["properties"]["agent_type"]["enum"];
                    for (const auto& e : en) {
                        if (e.is_string() && e.get<std::string>() == "agentxx.reviewer") {
                            enumHasReviewer = true;
                        }
                    }
                    const auto desc
                        = def.parameters["properties"]["agent_type"]["description"]
                              .get<std::string>();
                    enumDepictsReviewer = contains(desc, "Reviewer template");
                }

                spawnRun(
                    io,
                    tools.run,
                    Json{
                        {"agent_type", "agentxx.reviewer"},
                        {"message", "review this"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_review"},
                    },
                    runCall
                );
                const bool done = co_await asWaitUntil(
                    [&] { return runCall->done->load(); },
                    8000
                );
                XX_TEST_EXPECT_TRUE(done);
                XX_TEST_EXPECT_TRUE(
                    *runCall->status == static_cast<int>(agentxx::util::ToolStatus::Ok)
                );
                XX_TEST_EXPECT_TRUE(contains(*runCall->text, "TEMPLATE ANSWER"));
                const auto aId = footerSessionId(*runCall->text);
                XX_TEST_EXPECT_FALSE(aId.empty());

                // 新会话的系统提示词来自模板
                auto node = firstAgentSessionNode(fx.host);
                auto sess = (node && node->agent)
                                ? node->agent->getContext()->getSession(aId)
                                : nullptr;
                XX_TEST_EXPECT_TRUE(sess != nullptr);
                if (sess) {
                    for (const auto& msg : sess->messages()) {
                        if (msg.role == "system" && msg.content == "TEMPLATE_SYSTEM_PROMPT") {
                            templatePromptUsed = true;
                            break;
                        }
                    }
                }

                // 未知 agent_type: 工具参数校验拒绝
                spawnRun(
                    io,
                    tools.run,
                    Json{
                        {"agent_type", "agentxx.no_such_type"},
                        {"message", "x"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_bad"},
                    },
                    badCall
                );
                const bool badDone = co_await asWaitUntil(
                    [&] { return badCall->done->load(); },
                    8000
                );
                XX_TEST_EXPECT_TRUE(badDone);
                XX_TEST_EXPECT_TRUE(*badCall->status == -2);
                XX_TEST_EXPECT_TRUE(contains(*badCall->text, "`agent_type` is not one of"));

                // 绕过工具直接请求主程序: 主程序同样拒绝并列出可用模板
                {
                    events::RequestAgentRun req;
                    req.agentType       = "agentxx.no_such_type2";
                    req.message         = "x";
                    req.callerSessionId = "parent-session";
                    auto resp           = co_await fx.host->runAgentSession(req, fx.ctx);
                    hostRejectsUnknown
                        = resp.hasError && contains(resp.errorMessage, "not one of");
                }
                finished = true;
            }
        ),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_TRUE(enumHasReviewer);
    XX_TEST_EXPECT_TRUE(enumDepictsReviewer);
    XX_TEST_EXPECT_TRUE(templatePromptUsed);
    XX_TEST_EXPECT_TRUE(hostRejectsUnknown);
    g_da_sim_response_script = std::vector<Json>{};
    co_return;
}

/// 12. agent 会话经会话运行时推送会话事件: 关注后收到同步与流式 delta / 轮次结果;
///     运行中能经线协议取消; 中断能收到待处理列表并在线应答应答
asio::awaitable<void> test_agent_session_wire_events() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{
        scriptText("FIRST ANSWER"),
        scriptText("SECOND ANSWER"),
        scriptText("CANCEL ME"),
        scriptToolCall("HIL_PRE", "call_h1", "agentxx_share_store", storeNewArgs("wire-hil")),
        scriptText("WIRE_HIL_FINAL"),
    };

    agentxx::test::EndpointIoScope endpointIoScope;
    auto                          cfg = makeSimConfig(baseUrl);
    // 工具调用前发起重复调用确认 (HIL 中断)
    cfg->toolcallRepeatCheckThreshold = 1;
    auto agent                        = std::make_shared<agentxx::agent::CodeAgent>(cfg);
    co_await agent->init();
    auto fx = agentxx::test::EndpointFixture::create(agent);
    XX_TEST_EXPECT_TRUE(fx != nullptr && fx->host() != nullptr);
    fx->hello();
    const auto ex  = co_await asio::this_coro::executor;
    auto       ctx = agent->getContext();

    // ---- 阶段 A: 建立一个 agent 会话, 拿到会话 id ----
    agentxx::events::RespAgentRun firstResp;
    co_await fx->awaitPumping<int>([&]() -> asio::awaitable<int> {
        agentxx::events::RequestAgentRun req;
        req.agentType       = "agentxx.agent_task";
        req.message         = "first message";
        req.callerSessionId = "parent-session";
        firstResp           = co_await fx->host()->runAgentSession(std::move(req), ctx);
        co_return 1;
    });
    XX_TEST_EXPECT_FALSE(firstResp.hasError);
    XX_TEST_EXPECT_TRUE(contains(firstResp.content, "FIRST ANSWER"));
    const std::string aId = firstResp.agentSessionId;
    XX_TEST_EXPECT_FALSE(aId.empty());
    if (aId.empty()) {
        g_da_sim_response_script = std::vector<Json>{};
        co_return;
    }
    {
        auto agentEp = fx->endpoint()->findAgentEndpointForTest("root");
        XX_TEST_EXPECT_TRUE(agentEp != nullptr);
        auto rt = agentEp ? agentEp->findSession(aId) : nullptr;
        XX_TEST_EXPECT_TRUE(rt != nullptr);
        if (rt) {
            XX_TEST_EXPECT_TRUE(rt->sessionKind() == agentxx::agent::SessionKind::Subagent);
            XX_TEST_EXPECT_EQ(rt->agentType(), std::string{"agentxx.agent_task"});
            XX_TEST_EXPECT_TRUE(rt->hasOwnAgent());
        }
    }

    // ---- 阶段 B: 关注会话 -> 收到同步; 再跑一轮 -> 收到流式 delta 与轮次结果 ----
    fx->focus(aId, /*historyTail=*/0);
    auto sync = co_await fx->waitFor<agentxx::agent::WireSyncPayload>(
        [&](const agentxx::agent::WireSyncPayload& payload) {
            return payload.agentId == "root" && payload.sessionId == aId;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(sync);

    agentxx::events::RespAgentRun secondResp;
    co_await fx->awaitPumping<int>([&]() -> asio::awaitable<int> {
        agentxx::events::RequestAgentRun req;
        req.agentSessionId  = aId;
        req.message         = "second question";
        req.callerSessionId = "parent-session";
        secondResp          = co_await fx->host()->runAgentSession(std::move(req), ctx);
        co_return 1;
    });
    XX_TEST_EXPECT_FALSE(secondResp.hasError);
    XX_TEST_EXPECT_TRUE(contains(secondResp.content, "SECOND ANSWER"));
    {
        auto turnResult = co_await fx->waitFor<agentxx::agent::WireTurnResult>(
            [&](const agentxx::agent::WireTurnResult& r) {
                return r.agentId == "root" && r.sessionId == aId;
            },
            5000
        );
        XX_TEST_EXPECT_HAS_VALUE(turnResult);
        if (turnResult) {
            XX_TEST_EXPECT_FALSE(turnResult->hasError);
        }
        co_await fx->sleepFor(std::chrono::milliseconds{30});
        bool        sawTurnEnd = false;
        std::string tokenText;
        for (;;) {
            auto msg = fx->take();
            if (!msg.has_value()) {
                break;
            }
            if (const auto* d = std::get_if<agentxx::agent::WireDelta>(&*msg)) {
                if (d->agentId == "root" && d->sessionId == aId) {
                    if (d->type == agentxx::agent::WireDelta::Type::TextToken) {
                        tokenText += d->text;
                    } else if (d->type == agentxx::agent::WireDelta::Type::TurnEnd) {
                        sawTurnEnd = true;
                    }
                }
            }
        }
        XX_TEST_EXPECT_TRUE(sawTurnEnd);
        XX_TEST_EXPECT_TRUE(contains(tokenText, "SECOND ANSWER"));
    }

    // ---- 阶段 C: 运行中经线协议取消当前轮 ----
    {
        g_da_sim_delay_ms          = 300;
        const int requestsBefore   = g_da_sim_request_count.load();
        agentxx::events::RespAgentRun cancelResp;
        auto cancelDone = std::make_shared<bool>(false);
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                agentxx::events::RequestAgentRun req;
                req.agentSessionId  = aId;
                req.message         = "cancel me";
                req.callerSessionId = "parent-session";
                cancelResp = co_await fx->host()->runAgentSession(std::move(req), ctx);
                *cancelDone = true;
                co_return;
            },
            asio::detached
        );
        const bool inFlight = co_await fx->waitUntil(
            [&] { return g_da_sim_request_count.load() > requestsBefore; },
            5000
        );
        XX_TEST_EXPECT_TRUE(inFlight);
        g_da_sim_delay_ms = 0;
        fx->cancel(aId);
        const bool done = co_await fx->waitUntil([&] { return *cancelDone; }, 8000);
        XX_TEST_EXPECT_TRUE(done);
        XX_TEST_EXPECT_TRUE(cancelResp.canceled);
        XX_TEST_EXPECT_TRUE(contains(cancelResp.errorMessage, "Canceled"));
    }

    // ---- 阶段 D: 运行中触发 HIL 中断 -> 收到待处理中断列表 -> 在线应答应答 ----
    {
        agentxx::events::RespAgentRun hilResp;
        auto hilDone = std::make_shared<bool>(false);
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                agentxx::events::RequestAgentRun req;
                req.agentSessionId  = aId;
                req.message         = "trigger interrupt";
                req.callerSessionId = "parent-session";
                hilResp = co_await fx->host()->runAgentSession(std::move(req), ctx);
                *hilDone = true;
                co_return;
            },
            asio::detached
        );
        auto pending = co_await fx->waitFor<agentxx::agent::WirePendingInterrupts>(
            [&](const agentxx::agent::WirePendingInterrupts& list) {
                for (const auto& item : list.items) {
                    if (item.sessionId == aId) {
                        return true;
                    }
                }
                return false;
            },
            8000
        );
        XX_TEST_EXPECT_HAS_VALUE(pending);
        int64_t interruptId = 0;
        if (pending) {
            for (const auto& item : pending->items) {
                if (item.sessionId == aId) {
                    XX_TEST_EXPECT_EQ(item.agentId, std::string{"root"});
                    XX_TEST_EXPECT_EQ(item.agentType, std::string{"agentxx.agent_task"});
                    interruptId = item.interruptId;
                    break;
                }
            }
        }
        XX_TEST_EXPECT_TRUE(interruptId > 0);
        XX_TEST_EXPECT_FALSE(*hilDone);

        fx->drain();
        agentxx::agent::WireInterruptResponse answer;
        answer.agentId     = "root";
        answer.sessionId   = aId;
        answer.interruptId = interruptId;
        answer.result      = Json{{"allow", "true"}};
        answer.requestId       = fx->nextReqId();
        fx->send(agentxx::agent::WireMessage{std::move(answer)});

        const bool done = co_await fx->waitUntil([&] { return *hilDone; }, 10000);
        XX_TEST_EXPECT_TRUE(done);
        XX_TEST_EXPECT_FALSE(hilResp.hasError);
        XX_TEST_EXPECT_TRUE(contains(hilResp.content, "WIRE_HIL_FINAL"));
        XX_TEST_EXPECT_TRUE(fx->host()->interrupts().pendingList().empty());
    }

    g_da_sim_response_script = std::vector<Json>{};
    co_return;
}

/// 13. 平级存储与全局会话表: agent 会话与主会话同层, 只登记在 list.db (kind=subagent)
///     不进会话列表; 从 agent 会话的 agent 再建立 agent 会话也落同一层
asio::awaitable<void> test_agent_session_flat_store_and_list() {
#if XX_IS_WIN_D
    const long pid = static_cast<long>(::GetCurrentProcessId());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    const auto baseDir = std::filesystem::temp_directory_path()
                         / fmt::format("agentxx_as_flat_{}", static_cast<uint64_t>(pid));
    std::error_code ec;
    std::filesystem::remove_all(baseDir, ec);
    const std::string storeRoot = (baseDir / "sessions").string();
    std::filesystem::create_directories(storeRoot, ec);

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content     = "SIM";
    g_da_sim_tool_calls           = Json::array();
    g_da_sim_delay_ms             = 0;
    g_da_sim_fail_count           = 0;
    g_da_sim_tool_calls_remaining = -1;
    g_da_sim_requests.clear();
    g_da_sim_response_script = std::vector<Json>{
        scriptText("FIRST ANSWER"),
        scriptText("NESTED ANSWER"),
    };

    std::shared_ptr<std::string> firstId  = std::make_shared<std::string>();
    std::shared_ptr<std::string> nestedId = std::make_shared<std::string>();
    bool                         firstListed  = false;
    bool                         nestedListed = false;
    bool                         indexHasAgentRow = false;
    bool                         nestedIndexHasRow = false;
    bool                         nestedColdExists  = false;

    auto io = std::make_shared<asio::io_context>();
    std::atomic<bool> finished{false};
    asio::co_spawn(
        *io,
        keepAliveRun(
            [&]() -> asio::awaitable<void> {
                auto fx = co_await buildHost(
                    io,
                    baseUrl,
                    [&](agentxx::agent::AgentConfig& cfg) {
                        cfg.enableSessionStore    = true;
                        cfg.sessionStoreDirectory = storeRoot;
                    },
                    nullptr
                );
                XX_TEST_EXPECT_TRUE(fx.host != nullptr && fx.ctx != nullptr);
                if (!fx.host || !fx.ctx) {
                    finished = true;
                    co_return;
                }
                auto tools = toolsOf(fx);
                auto res   = co_await tools.run->execute_async(
                    Json{
                        {"agent_type", "agentxx.agent_task"},
                        {"message", "first question"},
                        {"sessionId", "parent-session"},
                        {"tool_call_id", "call_flat_1"},
                    }
                );
                XX_TEST_EXPECT_TRUE(res.status == agentxx::util::ToolStatus::Ok);
                *firstId = footerSessionId(res.text);
                XX_TEST_EXPECT_FALSE(firstId->empty());

                // 会话文件与会话同层: {存储根}/{清洗后的会话 id}/session.db
                const auto dbFile = std::filesystem::path{storeRoot}
                                    / agentxx::agent::SessionStore::sanitizeSessionId(*firstId)
                                    / "session.db";
                XX_TEST_EXPECT_TRUE(std::filesystem::exists(dbFile, ec));

                // 普通会话列表不包含 agent 会话; list.db 里有一条 kind=subagent 的行
                {
                    agentxx::agent::SessionStore store{storeRoot, /*enableWriterLease=*/false};
                    for (const auto& item : store.listSessions()) {
                        if (item.sessionId == *firstId) {
                            firstListed = true;
                        }
                    }
                    auto rows = agentxx::agent::SessionListDb{storeRoot}.loadAll();
                    if (rows.status == agentxx::agent::SessionListDb::LoadStatus::Ok) {
                        for (const auto& row : rows.rows) {
                            if (row.sessionId == *firstId && row.kind == "subagent"
                                && row.agentType == "agentxx.agent_task") {
                                indexHasAgentRow = true;
                            }
                        }
                    }
                }

                // 从这个 agent 会话的 agent 再建立一个新的 agent 会话 (任意 agent 都能建会话):
                // 经它自己总线上的工具请求, 也落同一层
                auto node = firstAgentSessionNode(fx.host);
                XX_TEST_EXPECT_TRUE(node != nullptr && node->agent != nullptr);
                if (node && node->agent) {
                    auto subCtx = node->agent->getContext();
                    XX_TEST_EXPECT_TRUE(subCtx != nullptr);
                    if (subCtx) {
                        auto         nestedTool
                            = std::make_shared<agentxx::tools::AgentRunTool>("agent_run", subCtx);
                        auto nestedRes = co_await nestedTool->execute_async(
                            Json{
                                {"agent_type", "agentxx.agent_task"},
                                {"message", "nested question"},
                                {"sessionId", *firstId},
                                {"tool_call_id", "call_flat_2"},
                            }
                        );
                        XX_TEST_EXPECT_TRUE(
                            nestedRes.status == agentxx::util::ToolStatus::Ok
                        );
                        XX_TEST_EXPECT_TRUE(contains(nestedRes.text, "NESTED ANSWER"));
                        *nestedId = footerSessionId(nestedRes.text);
                        XX_TEST_EXPECT_FALSE(nestedId->empty());
                    }
                }
                XX_TEST_EXPECT_FALSE(nestedId->empty());
                if (!nestedId->empty()) {
                    const auto nestedDb = std::filesystem::path{storeRoot}
                                          / agentxx::agent::SessionStore::sanitizeSessionId(*nestedId)
                                          / "session.db";
                    nestedColdExists = std::filesystem::exists(nestedDb, ec);
                    // 不再嵌套在父会话目录下
                    XX_TEST_EXPECT_FALSE(std::filesystem::exists(
                        std::filesystem::path{storeRoot}
                            / agentxx::agent::SessionStore::sanitizeSessionId(*firstId) / "agent",
                        ec
                    ));
                    agentxx::agent::SessionStore store{storeRoot, /*enableWriterLease=*/false};
                    for (const auto& item : store.listSessions()) {
                        if (item.sessionId == *nestedId) {
                            nestedListed = true;
                        }
                    }
                    auto rows = agentxx::agent::SessionListDb{storeRoot}.loadAll();
                    if (rows.status == agentxx::agent::SessionListDb::LoadStatus::Ok) {
                        for (const auto& row : rows.rows) {
                            if (row.sessionId == *nestedId && row.kind == "subagent") {
                                nestedIndexHasRow = true;
                            }
                        }
                    }
                }
                XX_TEST_EXPECT_EQ(fx.host->agentSessionCount(), size_t{2});
                finished = true;
            }
        ),
        asio::detached
    );
    pumpIoUntil(io, finished);

    XX_TEST_EXPECT_FALSE(firstId->empty());
    XX_TEST_EXPECT_FALSE(nestedId->empty());
    XX_TEST_EXPECT_FALSE(firstListed);
    XX_TEST_EXPECT_FALSE(nestedListed);
    XX_TEST_EXPECT_TRUE(indexHasAgentRow);
    XX_TEST_EXPECT_TRUE(nestedIndexHasRow);
    XX_TEST_EXPECT_TRUE(nestedColdExists);

    g_da_sim_response_script = std::vector<Json>{};
    std::filesystem::remove_all(baseDir, ec);
    co_return;
}

asio::awaitable<TestResult> run_agent_session_tests() {
    g_as_passed = 0;
    g_as_failed = 0;
    try {
        co_await test_agent_session_interrupted_next_step();
        co_await test_agent_session_next_step_while_running();
        co_await test_agent_session_cancel_pauses_queue();
        co_await test_agent_session_idle_sweep();
        co_await test_agent_session_permission_cleanup();
        co_await test_agent_session_lru_and_running();
        co_await test_agent_session_parent_destroy_cascade();
        co_await test_agent_session_reload_from_store();
        co_await test_agent_session_restart_restores_interrupt();
        co_await test_root_session_restart_restores_interrupt();
        co_await test_agent_session_run_attachments();
        co_await test_agent_session_agent_type_templates();
        co_await test_agent_session_wire_events();
        co_await test_agent_session_flat_store_and_list();
    } catch (const std::exception& e) {
        TEST_FAIL << "agent_session suite exception: " << e.what() << std::endl;
        ++g_as_failed;
    }
    co_return TestResult{g_as_passed, g_as_failed};
}

} // namespace test
} // namespace agentxx
