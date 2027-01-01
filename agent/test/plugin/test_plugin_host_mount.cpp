/// test_plugin_host_mount —— 一份插件主程序 + 多个 agent 挂载
///
/// 这一层是"加载一次是进程的事, 注册一次是 agent 的事"的正面验证:
/// 插件实例只 `create`/`start` 一次, 每个 agent 各有一份挂载, 挂在某个 agent 上的
/// 工具 / 提示词贡献 / 功能埋点实现行 / 事件订阅互不影响, 拆挂载只影响被拆的那一个。
///
/// 覆盖 (编号对应设计文档 `04-implementation.md` §3.1):
/// 1 一主程序两 agent / 2 工具隔离 / 3 提示词只影响本 agent / 4 功能埋点实现行只对本 agent 生效 /
/// 5 卸载一个 agent / 6 主程序关闭 / 7 挂载失败只回滚该 agent / 8 事件订阅按挂载分开 /
/// 9 无引用的注册被拒 / 10 重复挂载幂等 / 11 工具名冲突 / 12 第三个 agent /
/// 13 版本门槛 / 14 引用校验 (空 / 未知 id / 过期序号) / 15 20 张表与挂载表查询
#include "agentxx-test/plugin/test_plugin_host_mount.h"
#include "agentxx-test/fixtures/plugin_fixture.h"

using agentxx::test::findPluginDir;
#include "agentxx-test/fixtures/plugin_thread_fixture.h"
#include "agentxx-test/fixtures/table_op.h"

#include "agentxx/agent/context.h"
#include "agentxx/agent/assembly_snapshot.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/feature/points.h"
#include "agentxx/feature/registry.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/plugin/api/agentxx_point_ids.h"
#include "agentxx/plugin/api/plugin_interface_meta.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/tool_registry.h"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "neograph/graph/node.h"
#include "neograph/graph/registry.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {
int g_phm_passed = 0;
int g_phm_failed = 0;
} // namespace

#define XX_TEST_PASSED g_phm_passed
#define XX_TEST_FAILED g_phm_failed

namespace agentxx {
namespace test {

namespace fs = std::filesystem;

namespace {

/// 测试用管理器: 把受保护的 `hostVtable` 拿出来, 直接经插件侧接口表验证拒绝路径
struct TestHost : public plugin::PluginManager {
    using plugin::PluginManager::PluginManager;
    using plugin::PluginManager::hostVtable;
};

/// 建一个 agent 上下文 (共用同一份插件主程序)
std::shared_ptr<agent::AgentContext>
    makeAgent(asio::any_io_executor ex, std::shared_ptr<TestHost> host, std::string agentId) {
    auto ctx                          = std::make_shared<agent::AgentContext>();
    ctx->agentId                      = std::move(agentId);
    ctx->agentConfig                  = std::make_shared<agent::AgentConfig>();
    ctx->middlewareHandleContext      = std::make_shared<middleware::MiddlewareContext>();
    ctx->bus                          = std::make_shared<events::EventBus>(ex);
    ctx->toolRegistry                 = std::make_shared<plugin::ToolRegistry>();
    ctx->graphRegistry                = std::make_shared<neograph::graph::GraphRegistry>();
    ctx->features                     = std::make_shared<feature::Registry>();
    feature::ContextPointOptions pointOptions;
    feature::registerContextPoints(*ctx->features, pointOptions);
    ctx->pluginManager      = host;
    ctx->pluginManagerOwned = false; ///< 主程序由本模块持有, agent 退出时不能关掉它
    return ctx;
}

/// 调用一个工具并返回结果文本 (工具不存在返回空串)
asio::awaitable<std::string> callTool(
    const std::shared_ptr<agent::AgentContext>& ctx,
    std::string_view                            name,
    std::string_view                            argsJson = "{}"
) {
    auto tool = ctx->toolRegistry ? ctx->toolRegistry->find(name) : nullptr;
    if (!tool) {
        co_return std::string{};
    }
    utilxx_base::Json args = utilxx_base::Json::object();
    if (!argsJson.empty()) {
        args = utilxx_base::Json::parse(std::string{argsJson});
    }
    co_return (co_await tool->execute_async(args)).text;
}

/// 某个 agent 上注册表里的工具名出现次数 (验证重复登记)
size_t toolCount(const std::shared_ptr<agent::AgentContext>& ctx, std::string_view name) {
    if (!ctx->toolRegistry) {
        return 0;
    }
    size_t hits = 0;
    for (const auto& item : ctx->toolRegistry->names()) {
        if (item == name) {
            ++hits;
        }
    }
    return hits;
}

/// 用 agentId + 挂载序号造一个引用 (给 mountOf / 接口表校验用)
PluginxxScopeRef scopeRefOf(std::string_view agentId, uint64_t seq) {
    PluginxxScopeRef ref{};
    ref.struct_size = sizeof(PluginxxScopeRef);
    ref.id          = agentxx::plugin::PluginStringView::from(agentId.data(), agentId.size());
    ref.seq         = seq;
    return ref;
}

/// 某个挂载该实例上还活着的订阅数 (按作用域标识筛)
size_t subscriptionsOf(const plugin::PluginInstance& inst, std::string_view scopeId) {
    size_t hits = 0;
    for (const auto& sub : inst.subscriptions) {
        if (sub && sub->scopeId == scopeId) {
            ++hits;
        }
    }
    return hits;
}

/// 直接经插件侧接口表登记一个工具时的回调 (只为验证 vtable 入口的引用校验)
void* PLUGINXX_CALL probeToolStart(
    void*,
    const PluginxxStringView*,
    const PluginxxStringView*,
    const PluginxxStringView*,
    const AgentxxPluginToolNotify* notify,
    PluginxxString*
) {
    if (notify && notify->done) {
        const auto result  = agentxx::plugin::PluginStringView::fromCstr(R"({"ok":true})");
        const auto emptySv = agentxx::plugin::PluginStringView::from(nullptr, 0);
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &result, &emptySv);
    }
    return nullptr;
}

/// 取插件侧看到的某张接口表 (hostView + query_interface)
const void* queryTable(const PluginxxHost* host, const char* iid) {
    if (!host || !host->vtable || !host->vtable->query_interface) {
        return nullptr;
    }
    auto view = agentxx::plugin::PluginStringView::fromCstr(iid);
    return host->vtable->query_interface(host, &view);
}

/// 一个功能埋点实现行: 只为验证"实现行只对登记它的 agent 生效"
void* PLUGINXX_CALL probePointImpl(
    void*,
    const PluginxxHost*,
    const PluginxxStringView*,
    const PluginxxStringView*,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    if (notify && notify->done) {
        const auto payload
            = agentxx::plugin::PluginStringView::fromCstr(R"({"value":{"probe":true}})");
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &payload);
    }
    return nullptr;
}

} // namespace

asio::awaitable<TestResult> run_plugin_host_mount_tests() {
    g_phm_passed = 0;
    g_phm_failed = 0;

    const auto exampleDir = findPluginDir("example_plugin");
    XX_TEST_EXPECT_TRUE(!exampleDir.empty());
    if (exampleDir.empty()) {
        co_return TestResult{g_phm_passed, g_phm_failed};
    }

    auto ex = co_await asio::this_coro::executor;

    // 生产同款线程模型: 插件代码跑在插件执行线程上, 阻塞工具与 dlopen 走工作池
    agentxx::test::PluginThreadFixture threads;
    XX_TEST_EXPECT_TRUE(threads.start("agentxx-test-host-mount"));

    // 先建 A, 再用它当主程序的主 agent (插件在 `start` 里的进程级订阅取它的总线)
    auto agentA = makeAgent(ex, nullptr, "agent_a");
    auto host   = std::make_shared<TestHost>(agentA);
    host->setIoExecutor(ex);
    threads.attach(*host);
    agentA->pluginManager = host;

    auto agentB = makeAgent(ex, host, "agent_b");
    agentA->pluginMount = co_await host->mountAgentAsync(agentA);
    agentB->pluginMount = co_await host->mountAgentAsync(agentB);
    XX_TEST_EXPECT_TRUE(agentA->pluginMount != nullptr);
    XX_TEST_EXPECT_TRUE(agentB->pluginMount != nullptr);
    if (!agentA->pluginMount || !agentB->pluginMount) {
        co_return TestResult{g_phm_passed, g_phm_failed};
    }
    const uint64_t seqA = agentA->pluginMount->mountSeq();
    const uint64_t seqB = agentB->pluginMount->mountSeq();
    XX_TEST_EXPECT_TRUE(seqA != seqB); ///< 每份挂载有自己的序号

    // ================= 1. 一主程序两 agent: 实例只有一份, 两处都挂上了 =================
    auto inst = co_await host->loadPluginAsync(exampleDir);
    XX_TEST_EXPECT_TRUE(inst != nullptr);
    if (!inst) {
        co_return TestResult{g_phm_passed, g_phm_failed};
    }
    XX_TEST_EXPECT_EQ(host->list().size(), size_t{1});
    XX_TEST_EXPECT_TRUE(inst->anyMounted());
    XX_TEST_EXPECT_EQ(inst->mounts.size(), size_t{2}); ///< 两个 agent 各一条挂载记录
    XX_TEST_EXPECT_EQ(agentA->pluginMount->mountedCount(), size_t{1});
    XX_TEST_EXPECT_EQ(agentB->pluginMount->mountedCount(), size_t{1});
    XX_TEST_EXPECT_TRUE(agentA->toolRegistry->contains("example_echo"));
    XX_TEST_EXPECT_TRUE(agentB->toolRegistry->contains("example_echo"));

    // 加载快照: 进程角度 (`plugins`) 与本 agent 角度 (`plugins_agent`) 各报告自己的数字
    {
        const auto snapshot = agent::buildRuntimeSnapshot(*agentA);
        XX_TEST_EXPECT_TRUE(snapshot["plugins"].is_array());
        XX_TEST_EXPECT_EQ(snapshot["plugins"].size(), size_t{1});
        XX_TEST_EXPECT_EQ(snapshot["plugins"][0].value("mount_count", 0), 2);
        XX_TEST_EXPECT_EQ(snapshot["plugins"][0]["mount_agents"].size(), size_t{2});

        XX_TEST_EXPECT_TRUE(snapshot["plugins_agent"].is_object());
        XX_TEST_EXPECT_EQ(
            snapshot["plugins_agent"].value("agent_id", std::string{}),
            std::string{"agent_a"}
        );
        XX_TEST_EXPECT_EQ(snapshot["plugins_agent"].value("mount_seq", 0), 1);
        XX_TEST_EXPECT_EQ(
            snapshot["plugins_agent"].value("mount_policy", std::string{}),
            std::string{"all"}
        );
        XX_TEST_EXPECT_EQ(snapshot["plugins_agent"].value("count", 0), 1);
        const auto& mountPlugin = snapshot["plugins_agent"]["plugins"][0];
        XX_TEST_EXPECT_EQ(mountPlugin.value("name", std::string{}), std::string{"example_plugin"});
        XX_TEST_EXPECT_GE(mountPlugin.value("tool_count", 0), 1);
        XX_TEST_EXPECT_GE(mountPlugin.value("registration_total", 0), 1);
    }

    // ================= 2. 工具状态隔离: 各调各的, 结果不串 =================
    {
        const auto outA = co_await callTool(agentA, "example_echo", R"({"from":"host-A"})");
        const auto outB = co_await callTool(agentB, "example_echo", R"({"from":"host-B"})");
        XX_TEST_EXPECT_TRUE(outA.find("host-A") != std::string::npos);
        XX_TEST_EXPECT_TRUE(outB.find("host-B") != std::string::npos);
        XX_TEST_EXPECT_TRUE(outA.find("host-B") == std::string::npos);
        XX_TEST_EXPECT_TRUE(outB.find("host-A") == std::string::npos);
    }

    // ================= 3. 提示词只影响本 agent =================
    {
        const auto promptA = agentA->pluginMount->getPromptJson();
        const auto promptB = agentB->pluginMount->getPromptJson();
        XX_TEST_EXPECT_TRUE(promptA.find("example_echo") != std::string::npos);
        XX_TEST_EXPECT_TRUE(promptB.find("example_echo") != std::string::npos);

        // 拆掉 B 上的这一个实例: B 的提示词贡献随之撤销, A 不受影响
        co_await host->unmountOneAsync(agentB->pluginMount, inst);
        const auto promptAAfter = agentA->pluginMount->getPromptJson();
        const auto promptBAfter = agentB->pluginMount->getPromptJson();
        XX_TEST_EXPECT_TRUE(promptAAfter.find("example_echo") != std::string::npos);
        XX_TEST_EXPECT_TRUE(promptBAfter.find("example_echo") == std::string::npos);
        XX_TEST_EXPECT_FALSE(agentB->toolRegistry->contains("example_echo"));

        // 重新挂到 B: 插件在自己的 mount 回调里重新声明
        XX_TEST_EXPECT_TRUE(co_await host->mountOneAsync(agentB->pluginMount, inst));
        XX_TEST_EXPECT_TRUE(agentB->toolRegistry->contains("example_echo"));
        XX_TEST_EXPECT_TRUE(agentB->pluginMount->getPromptJson().find("example_echo")
                            != std::string::npos);
    }

    // ================= 4. 功能埋点实现行只对登记它的 agent 生效 =================
    {
        const PluginxxHost* hostView = inst->hostView();
        const auto*         caps     = static_cast<const PluginxxCapabilitiesInterface*>(
            queryTable(hostView, PLUGINXX_INTERFACE_CAPABILITIES)
        );
        XX_TEST_EXPECT_TRUE(caps != nullptr);
        if (caps != nullptr && caps->register_capability != nullptr
            && caps->unregister_capability != nullptr) {
            const auto pointId = agentxx::plugin::PluginStringView::from(
                agentxx::plugin::points::ContextCountTokens.data(),
                agentxx::plugin::points::ContextCountTokens.size()
            );
            PluginxxCapabilitySpec spec{};
            spec.version     = PLUGINXX_API_VERSION;
            spec.struct_size = sizeof(PluginxxCapabilitySpec);
            spec.id          = pointId;
            spec.impls       = PLUGINXX_CAPABILITY_IMPLEMENTATIONS_MANY;
            spec.merge       = PLUGINXX_CAPABILITY_MERGE_FIRST;
            spec.phases      = PLUGINXX_CAPABILITY_PHASE_MASK_IMPLEMENTATION;
            spec.phase       = PLUGINXX_CAPABILITY_PHASE_IMPLEMENTATION;
            spec.run_start   = &probePointImpl;
            spec.user_data   = nullptr;

            // 只挂在 A 上
            // 表成员是异步约定: 用例跑在主程序 IO 线程上, 主程序内联完成
            auto refA = scopeRefOf("agent_a", seqA);
            const auto regOp = agentxx::test::tableOpWait(
                hostView,
                static_cast<const PluginxxCancelInterface*>(
                    queryTable(hostView, PLUGINXX_INTERFACE_CANCEL)
                ),
                static_cast<const PluginxxSchedulerInterface*>(
                    queryTable(hostView, PLUGINXX_INTERFACE_SCHEDULER)
                ),
                [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return caps->register_capability(hostView, &refA, &spec, cb, ud, err);
                }
            );
            XX_TEST_EXPECT_TRUE(regOp.ok());

            const auto pointIdSv = agentxx::plugin::points::ContextCountTokens;
            // A 上: 实现行给出结果
            const auto valueA = co_await host->emitPoint("agent_a", pointIdSv, "{}");
            XX_TEST_EXPECT_TRUE(valueA.has_value());
            // B 上没有这一行: 没有结果 (实现行按挂载的作用域过滤)
            const auto valueB = co_await host->emitPoint("agent_b", pointIdSv, "{}");
            XX_TEST_EXPECT_FALSE(valueB.has_value());

            // 收尾: 注销后 A 上也拿不到结果 (证明上面拿到的结果确实来自这行)
            const auto unregOp = agentxx::test::tableOpWait(
                hostView,
                static_cast<const PluginxxCancelInterface*>(
                    queryTable(hostView, PLUGINXX_INTERFACE_CANCEL)
                ),
                static_cast<const PluginxxSchedulerInterface*>(
                    queryTable(hostView, PLUGINXX_INTERFACE_SCHEDULER)
                ),
                [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return caps->unregister_capability(hostView, &pointId, nullptr, cb, ud, err);
                }
            );
            XX_TEST_EXPECT_TRUE(unregOp.ok());
            const auto valueAfter = co_await host->emitPoint("agent_a", pointIdSv, "{}");
            XX_TEST_EXPECT_FALSE(valueAfter.has_value());
        }
    }

    // ================= 8. 事件订阅按挂载分开 =================
    {
        // example_plugin 在 mount 里订阅三处: 自己的演示频道、client 下行主题,
        // 以及通知型功能埋点 `agentxx.agent.notify.tool.end` —— 每个挂载各一份 (作用域标识区分)
        const size_t subA = subscriptionsOf(*inst, "agent_a");
        const size_t subB = subscriptionsOf(*inst, "agent_b");
        XX_TEST_EXPECT_EQ(subA, size_t{3});
        XX_TEST_EXPECT_EQ(subB, size_t{3});
        XX_TEST_EXPECT_TRUE(subA + subB <= inst->subscriptions.size());

        // 拆掉 A 的一个实例: 只有 A 那份订阅被撤销
        co_await host->unmountOneAsync(agentA->pluginMount, inst);
        XX_TEST_EXPECT_EQ(subscriptionsOf(*inst, "agent_a"), size_t{0});
        XX_TEST_EXPECT_EQ(subscriptionsOf(*inst, "agent_b"), size_t{3});
        XX_TEST_EXPECT_TRUE(co_await host->mountOneAsync(agentA->pluginMount, inst));
        XX_TEST_EXPECT_EQ(subscriptionsOf(*inst, "agent_a"), size_t{3});
    }

    // ================= 10. 重复挂载幂等 =================
    {
        auto sameMount = co_await host->mountAgentAsync(agentA);
        XX_TEST_EXPECT_TRUE(sameMount == agentA->pluginMount);
        XX_TEST_EXPECT_EQ(sameMount->mountSeq(), seqA); ///< 序号没有重新分配
        XX_TEST_EXPECT_EQ(sameMount->mountedCount(), size_t{1});
        XX_TEST_EXPECT_EQ(toolCount(agentA, "example_echo"), size_t{1});
        XX_TEST_EXPECT_EQ(host->mounts().size(), size_t{2});
    }

    // ================= 11. 工具名冲突只影响本 agent =================
    {
        AgentxxPluginToolSpec spec{};
        spec.struct_size     = sizeof(AgentxxPluginToolSpec);
        spec.name            = agentxx::plugin::PluginStringView::fromCstr("example_echo");
        spec.description     = agentxx::plugin::PluginStringView::fromCstr("duplicate name probe");
        spec.parameters_json = agentxx::plugin::PluginStringView::fromCstr("{}");
        spec.execute_start   = &probeToolStart;
        // 同名工具已在本挂载的注册表里 → 拒绝, 不产生第二个
        XX_TEST_EXPECT_TRUE(agentB->pluginMount->registerTool(inst.get(), &spec) != 0);
        XX_TEST_EXPECT_EQ(toolCount(agentB, "example_echo"), size_t{1});
        XX_TEST_EXPECT_EQ(toolCount(agentA, "example_echo"), size_t{1});
    }

    // ================= 12. 第三个 agent =================
    auto agentC = makeAgent(ex, host, "agent_c");
    {
        agentC->pluginMount = co_await host->mountAgentAsync(agentC);
        XX_TEST_EXPECT_TRUE(agentC->pluginMount != nullptr);
        if (agentC->pluginMount) {
            XX_TEST_EXPECT_EQ(agentC->pluginMount->mountedCount(), size_t{1});
            XX_TEST_EXPECT_TRUE(agentC->toolRegistry->contains("example_echo"));
            XX_TEST_EXPECT_EQ(host->mounts().size(), size_t{3});
            const auto outC = co_await callTool(agentC, "example_echo", R"({"from":"host-C"})");
            XX_TEST_EXPECT_TRUE(outC.find("host-C") != std::string::npos);
            XX_TEST_EXPECT_EQ(toolCount(agentA, "example_echo"), size_t{1});
        }
    }

    // ================= 7. 挂载失败只回滚该 agent =================
#ifdef AGENTXX_TEST_START_FAIL_PLUGIN_PATH
    {
        auto bad = co_await host->loadPluginAsync(AGENTXX_TEST_START_FAIL_PLUGIN_PATH);
        XX_TEST_EXPECT_TRUE(bad != nullptr); ///< 插件本身加载成功 (create/start 没问题)
        if (bad) {
            // mount 回调主动失败: 该实例在所有 agent 上都没有生效注册
            XX_TEST_EXPECT_FALSE(bad->anyMounted());
            for (const auto& ctx : {agentA, agentB, agentC}) {
                XX_TEST_EXPECT_FALSE(ctx->toolRegistry->contains("dso_rollback_tool"));
            }
            // 其他插件不受影响
            XX_TEST_EXPECT_TRUE(agentA->toolRegistry->contains("example_echo"));
            XX_TEST_EXPECT_TRUE(agentB->toolRegistry->contains("example_echo"));
            XX_TEST_EXPECT_TRUE(co_await host->unloadAsync("test_start_fail_plugin"));
            XX_TEST_EXPECT_TRUE(host->find("test_start_fail_plugin") == nullptr);
        }
    }
#else
    TEST_SKIP << "[plugin_host_mount] mount failure rollback: AGENTXX_TEST_START_FAIL_PLUGIN_PATH "
                 "not defined, skipped"
              << std::endl;
#endif

    // ================= 9 / 14. 引用校验: 空 / 未知 id / 过期序号 =================
    {
        const PluginxxHost* hostView = inst->hostView();
        XX_TEST_EXPECT_TRUE(hostView != nullptr);
        const auto* tools = static_cast<const AgentxxPluginToolsInterface*>(
            queryTable(hostView, AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS)
        );
        XX_TEST_EXPECT_TRUE(tools != nullptr);
        if (tools != nullptr && tools->register_tool != nullptr) {
            AgentxxPluginToolSpec spec{};
            spec.struct_size     = sizeof(AgentxxPluginToolSpec);
            spec.name            = agentxx::plugin::PluginStringView::fromCstr("host_mount_probe");
            spec.description     = agentxx::plugin::PluginStringView::fromCstr("ref probe");
            spec.parameters_json = agentxx::plugin::PluginStringView::fromCstr("{}");
            spec.execute_start   = &probeToolStart;

            // 表成员是异步约定: 测试要在同一个栈上断言结果, 用阻塞形态等完成
            // (调用线程就是主程序 IO 线程时是内联完成, 不会真等)
            const auto* cancelTbl = static_cast<const PluginxxCancelInterface*>(
                queryTable(hostView, PLUGINXX_INTERFACE_CANCEL)
            );
            const auto* schedTbl = static_cast<const PluginxxSchedulerInterface*>(
                queryTable(hostView, PLUGINXX_INTERFACE_SCHEDULER)
            );
            auto probeName = agentxx::plugin::PluginStringView::fromCstr("host_mount_probe");
            auto registerSync = [&](const PluginxxScopeRef* ref) {
                return agentxx::test::tableOpWait(
                    hostView,
                    cancelTbl,
                    schedTbl,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        return tools->register_tool(hostView, ref, &spec, cb, ud, err);
                    }
                );
            };
            auto unregisterSync = [&](const PluginxxScopeRef* ref) {
                return agentxx::test::tableOpWait(
                    hostView,
                    cancelTbl,
                    schedTbl,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        return tools->unregister_tool(hostView, ref, &probeName, cb, ud, err);
                    }
                );
            };

            // 9. 不带引用 = 引用形状无效: 未受理 (没有完成回调), 且无副作用
            XX_TEST_EXPECT_FALSE(registerSync(nullptr).accepted());
            XX_TEST_EXPECT_FALSE(agentA->toolRegistry->contains("host_mount_probe"));

            // 14. 未知 agentId: 已受理但判定失败 (挂载表只在 IO 线程上看得到)
            auto unknown = scopeRefOf("agent_zzz", seqA);
            XX_TEST_EXPECT_TRUE(host->mountOf(&unknown) == nullptr);
            {
                auto res = registerSync(&unknown);
                XX_TEST_EXPECT_TRUE(res.accepted());
                XX_TEST_EXPECT_FALSE(res.ok());
            }
            XX_TEST_EXPECT_FALSE(agentA->toolRegistry->contains("host_mount_probe"));

            // 14. 过期序号: 拆掉再挂上, 上一轮的序号不再匹配
            auto        refA     = scopeRefOf("agent_a", seqA);
            const auto* mountNow = host->mountOf(&refA);
            XX_TEST_EXPECT_TRUE(mountNow == agentA->pluginMount.get());
            co_await host->unmountAgentAsync("agent_a");
            agentA->pluginMount = co_await host->mountAgentAsync(agentA);
            XX_TEST_EXPECT_TRUE(agentA->pluginMount != nullptr);
            if (agentA->pluginMount) {
                const uint64_t seqA2 = agentA->pluginMount->mountSeq();
                XX_TEST_EXPECT_TRUE(seqA2 > seqA);
                auto stale = scopeRefOf("agent_a", seqA);
                auto fresh = scopeRefOf("agent_a", seqA2);
                XX_TEST_EXPECT_TRUE(host->mountOf(&stale) == nullptr);
                XX_TEST_EXPECT_TRUE(host->mountOf(&fresh) == agentA->pluginMount.get());
                // 过期引用登记被拒, 新引用登记成功 (证明拒绝不是"永远失败")
                {
                    auto res = registerSync(&stale);
                    XX_TEST_EXPECT_TRUE(res.accepted());
                    XX_TEST_EXPECT_FALSE(res.ok());
                }
                XX_TEST_EXPECT_TRUE(registerSync(&fresh).ok());
                XX_TEST_EXPECT_TRUE(agentA->toolRegistry->contains("host_mount_probe"));
                // 收尾: 撤销这个探针工具
                XX_TEST_EXPECT_TRUE(unregisterSync(&fresh).ok());
                XX_TEST_EXPECT_FALSE(agentA->toolRegistry->contains("host_mount_probe"));
            }
        }
    }

    // ================= 13. 版本门槛 =================
    {
        XX_TEST_EXPECT_TRUE(PLUGINXX_API_VERSION >= 2); ///< 全局约定: 旧插件在加载期被拒
        XX_TEST_EXPECT_TRUE(PLUGINXX_MIN_API_VERSION >= 2);

        AgentxxPluginToolsInterface probe{};
        probe.version     = 1;
        probe.struct_size = sizeof(AgentxxPluginToolsInterface);
        XX_TEST_EXPECT_TRUE(
            pluginxx::validateInterface<AgentxxPluginToolsInterface>(&probe) == nullptr
        );
        probe.version = AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_VERSION;
        XX_TEST_EXPECT_TRUE(
            pluginxx::validateInterface<AgentxxPluginToolsInterface>(&probe) != nullptr
        );
        // 基线字节数不足同样被拒
        probe.struct_size = AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_BASELINE_SIZE - 1;
        XX_TEST_EXPECT_TRUE(
            pluginxx::validateInterface<AgentxxPluginToolsInterface>(&probe) == nullptr
        );
    }

    // ================= 14b. agent 类型模板登记 (agentxx.agent.agent_type) =================
    {
        const PluginxxHost* hostView = inst->hostView();
        const auto*         typeTbl  = static_cast<const AgentxxPluginAgentTypeInterface*>(
            queryTable(hostView, AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE)
        );
        XX_TEST_EXPECT_TRUE(typeTbl != nullptr);
        XX_TEST_EXPECT_TRUE(
            typeTbl == nullptr || (typeTbl->register_agent_type != nullptr
                                   && typeTbl->unregister_agent_type != nullptr)
        );
        XX_TEST_EXPECT_TRUE(agentA->agentTypes != nullptr);
        if (typeTbl != nullptr && typeTbl->register_agent_type != nullptr
            && typeTbl->unregister_agent_type != nullptr && agentA->agentTypes != nullptr
            && agentA->pluginMount != nullptr) {
            const auto* cancelTbl = static_cast<const PluginxxCancelInterface*>(
                queryTable(hostView, PLUGINXX_INTERFACE_CANCEL)
            );
            const auto* schedTbl = static_cast<const PluginxxSchedulerInterface*>(
                queryTable(hostView, PLUGINXX_INTERFACE_SCHEDULER)
            );
            const auto ref = scopeRefOf("agent_a", agentA->pluginMount->mountSeq());
            auto       registerSync = [&](std::string_view name,
                                    std::string_view depict = "template",
                                    std::string_view prompt = {}) {
                AgentxxPluginAgentTypeSpec spec{};
                spec.struct_size   = sizeof(AgentxxPluginAgentTypeSpec);
                spec.name          = agentxx::plugin::PluginStringView::from(name.data(), name.size());
                spec.depict        = agentxx::plugin::PluginStringView::from(depict.data(), depict.size());
                spec.system_prompt = agentxx::plugin::PluginStringView::from(prompt.data(), prompt.size());
                return agentxx::test::tableOpWait(
                    hostView,
                    cancelTbl,
                    schedTbl,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        return typeTbl->register_agent_type(hostView, &ref, &spec, cb, ud, err);
                    }
                );
            };
            auto unregisterSync = [&](std::string_view name) {
                auto sv = agentxx::plugin::PluginStringView::from(name.data(), name.size());
                return agentxx::test::tableOpWait(
                    hostView,
                    cancelTbl,
                    schedTbl,
                    [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                        return typeTbl->unregister_agent_type(hostView, &ref, &sv, cb, ud, err);
                    }
                );
            };

            // 插件登记的名字必须是 `plugin.<插件名>.<名字>`
            XX_TEST_EXPECT_FALSE(registerSync("agentxx.not_plugin").ok());
            XX_TEST_EXPECT_FALSE(registerSync("plugin_only").ok());
            XX_TEST_EXPECT_FALSE(registerSync("plugin.example_plugin").ok());
            XX_TEST_EXPECT_TRUE(agentA->agentTypes->find("agentxx.not_plugin") == nullptr);

            // 合法登记: 立刻在本 agent 的类型表里可见 (带 owner), 其他 agent 看不到
            auto res = registerSync("plugin.example_plugin.worker", "worker template", "you are a worker");
            XX_TEST_EXPECT_TRUE(res.accepted());
            XX_TEST_EXPECT_TRUE(res.ok());
            const auto* typeSpec = agentA->agentTypes->find("plugin.example_plugin.worker");
            XX_TEST_EXPECT_TRUE(typeSpec != nullptr);
            if (typeSpec != nullptr) {
                XX_TEST_EXPECT_EQ(typeSpec->owner, std::string{"example_plugin"});
                XX_TEST_EXPECT_EQ(typeSpec->depict, std::string{"worker template"});
                XX_TEST_EXPECT_EQ(typeSpec->systemPrompt, std::string{"you are a worker"});
            }
            XX_TEST_EXPECT_TRUE(
                agentB->agentTypes->find("plugin.example_plugin.worker") == nullptr
            );
            // 同名重复登记 → 冲突; 注销别人的 / 不存在的 → 失败
            XX_TEST_EXPECT_TRUE(registerSync("plugin.example_plugin.worker").accepted());
            XX_TEST_EXPECT_FALSE(registerSync("plugin.example_plugin.worker").ok());
            XX_TEST_EXPECT_FALSE(unregisterSync("plugin.example_plugin.other").ok());
            // 注销自己的 → 从类型表移除
            XX_TEST_EXPECT_TRUE(unregisterSync("plugin.example_plugin.worker").ok());
            XX_TEST_EXPECT_TRUE(
                agentA->agentTypes->find("plugin.example_plugin.worker") == nullptr
            );

            // 拆挂载自动撒销: 重新登记, 拆掉这张挂载上的实例后类型消失
            XX_TEST_EXPECT_TRUE(registerSync("plugin.example_plugin.worker").ok());
            co_await host->unmountOneAsync(agentA->pluginMount, inst);
            XX_TEST_EXPECT_TRUE(
                agentA->agentTypes->find("plugin.example_plugin.worker") == nullptr
            );
            // 重新挂上 (后续用例还要用 agent_a 的挂载)
            XX_TEST_EXPECT_TRUE(co_await host->mountOneAsync(agentA->pluginMount, inst));
            XX_TEST_EXPECT_TRUE(agentA->toolRegistry->contains("example_echo"));
        }
    }

    // ================= 15. 20 张表可查 + 挂载表内容 =================
    {
        XX_TEST_EXPECT_EQ(plugin::PluginManager::kInterfaceTableCount, size_t{20});
        const PluginxxHost* hostView = inst->hostView();
        const char*         iids[]   = {
            PLUGINXX_INTERFACE_LOG,
            PLUGINXX_INTERFACE_JSON,
            PLUGINXX_INTERFACE_CONFIG,
            PLUGINXX_INTERFACE_PLUGINS,
            PLUGINXX_INTERFACE_BROADCASTS,
            PLUGINXX_INTERFACE_SCHEDULER,
            PLUGINXX_INTERFACE_TASKS,
            PLUGINXX_INTERFACE_CANCEL,
            PLUGINXX_INTERFACE_CAPABILITIES,
            AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS,
            AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL,
            AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION,
            AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION,
            AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL,
            AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT,
            AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES,
            AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH,
            AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE,
            AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT,
            AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME,
        };
        XX_TEST_EXPECT_EQ(sizeof(iids) / sizeof(iids[0]), plugin::PluginManager::kInterfaceTableCount);
        for (const char* iid : iids) {
            XX_TEST_EXPECT_TRUE(queryTable(hostView, iid) != nullptr);
        }

        // 挂载表: 三份挂载都能查到, 各自报自己的 agentId / 已挂插件
        utilxx_base::Json mounts = utilxx_base::Json::parse(host->listMountsJson());
        XX_TEST_EXPECT_TRUE(mounts.is_array());
        XX_TEST_EXPECT_EQ(mounts.size(), size_t{3});
        for (const auto& item : mounts) {
            XX_TEST_EXPECT_TRUE(item.contains("agentId"));
            XX_TEST_EXPECT_TRUE(item.contains("mountSeq"));
            const auto names = item.value("plugins", utilxx_base::Json::array());
            XX_TEST_EXPECT_TRUE(names.is_array());
            XX_TEST_EXPECT_FALSE(names.empty());
        }
        utilxx_base::Json info = utilxx_base::Json::parse(host->mountInfoJson("agent_b"));
        XX_TEST_EXPECT_TRUE(info.is_object());
        XX_TEST_EXPECT_TRUE(info.value("agentId", std::string{}) == "agent_b");
        XX_TEST_EXPECT_TRUE(host->mountInfoJson("agent_zzz").empty());
    }

    // ================= 5. 卸载一个 agent: 只影响它自己 =================
    {
        co_await host->unmountAgentAsync("agent_b");
        XX_TEST_EXPECT_FALSE(agentB->toolRegistry->contains("example_echo"));
        XX_TEST_EXPECT_TRUE(agentA->toolRegistry->contains("example_echo"));
        XX_TEST_EXPECT_TRUE(agentC->toolRegistry->contains("example_echo"));
        XX_TEST_EXPECT_TRUE(host->find("example_plugin") != nullptr); ///< 主程序没有关掉实例
        XX_TEST_EXPECT_FALSE(inst->lifecycleStopped);
        XX_TEST_EXPECT_EQ(host->mounts().size(), size_t{2});
        XX_TEST_EXPECT_TRUE(host->findMountById("agent_b") == nullptr);
    }

    // ================= 6. 主程序关闭: stop/destroy 一次, 挂载表清空 =================
    {
        co_await host->unmountAgentAsync("agent_a");
        co_await host->unmountAgentAsync("agent_c");
        XX_TEST_EXPECT_TRUE(host->mounts().empty());
        XX_TEST_EXPECT_FALSE(agentA->toolRegistry->contains("example_echo"));
        XX_TEST_EXPECT_FALSE(agentC->toolRegistry->contains("example_echo"));

        XX_TEST_EXPECT_TRUE(co_await host->shutdownAsync(std::chrono::seconds{15}));
        XX_TEST_EXPECT_TRUE(host->list().empty());
        XX_TEST_EXPECT_TRUE(inst->lifecycleStopped);
    }

    // 上下文里的挂载句柄要随 agent 一起放掉 (真实路径是 AgentContext::shutdownPluginsAsync)
    agentA->pluginMount.reset();
    agentB->pluginMount.reset();
    agentC->pluginMount.reset();

    // 管理器先析构, 再停插件线程与工作池 (必须按这个顺序)
    agentA->pluginManager.reset();
    host.reset();
    threads.stop();

    TEST_INFO << "host mount done: passed=" << g_phm_passed << " failed=" << g_phm_failed
              << std::endl;
    co_return TestResult{g_phm_passed, g_phm_failed};
}

} // namespace test
} // namespace agentxx
