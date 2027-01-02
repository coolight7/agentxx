#include "agentxx-test/core/test_agent.h"
#include "agentxx-test/fixtures/llm_simulator.h"
#include "agentxx-test/fixtures/endpoint_fixture.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/channel_io_transport.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/prompt.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/nodes/graph_conditions.h"
#include "agentxx/plugin/plugin_manager.h"
#include "asio/as_tuple.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx/http_client.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_da_passed = 0;
int g_da_failed = 0;

/// 权限路径期望值 (与 PermissionMiddlewareHandle::normalizePermissionPath 一致):
/// 展开 `~`、按进程工作目录绝对化、Unix 分隔符; Windows 上文件系统大小写不敏感,
/// 权限路径统一转小写
/// - Windows 上 `/data/outside.txt` 是根相对路径 (无盘符), 会被解析到当前盘符下
///   (如 `D:/data/outside.txt`), 故期望值不能直接写 POSIX 形态
std::string expectPermissionPath(std::string_view path) {
    std::string s = utilxx_base::toUnixStandardPath(utilxx_base::toCurrentSystemAbsolutePath(path));
#if XX_IS_WIN_D
    utilxx_base::toLowerSelf(s);
#endif
    return s;
}
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_da_passed
#define XX_TEST_FAILED g_da_failed

namespace agentxx {
namespace test {

/// 测试用 IO: 记录 publish 产出的事件, 供验证使用
/// - 由 BaseAgent 直接驱动 (无 transport/无真实对端), 覆写 publish 拦截记录事件
class TestAgentIO : public agentxx::agent::SessionIO {
public:

    std::vector<agentxx::agent::WireDelta> deltas;
    std::atomic<int>                       deltaCount{0};
    std::atomic<int>                       syncCount{0};

    bool publish(agentxx::agent::WireMessage msg) override {
        std::visit(
            [this](auto&& m) {
                using T = std::decay_t<decltype(m)>;
                if constexpr (std::is_same_v<T, agentxx::agent::WireDelta>) {
                    deltas.push_back(std::move(m));
                    deltaCount++;
                } else if constexpr (std::is_same_v<T, agentxx::agent::WireSyncPayload>) {
                    syncCount++;
                }
            },
            std::move(msg)
        );
        return true;
    }

    asio::awaitable<utilxx_base::Json> requestInterrupt(
        std::string_view /*sessionId*/,
        std::string_view /*interruptNode*/,
        std::string_view /*interruptValue*/,
        std::string_view /*interruptArgJson*/
    ) override {
        // 中断结果恒为对象形态 {"values": {控件 id: 值}} (客户端约定)
        co_return agentxx::middleware::makeInterruptResult(utilxx_base::Json::object());
    }
};

/// 测试用权限应答 IO: 记录权限询问次数, 默认应答允许 (模拟客户端权限询问)
class PermissionTestIO : public agentxx::agent::SessionIO {
public:

    std::atomic<int> permissionCalls{0};
    std::string      lastTarget;
    std::string      lastUiDescText;

    bool publish(agentxx::agent::WireMessage /*msg*/) override {
        return true;
    }

    asio::awaitable<utilxx_base::Json> requestInterrupt(
        std::string_view /*sessionId*/,
        std::string_view interruptNode,
        std::string_view /*interruptValue*/,
        std::string_view interruptArgJson
    ) override {
        if (interruptNode == "permission") {
            permissionCalls++;
            auto parsed = utilxx_base::Json::parse(interruptArgJson);
            if (parsed.is_object()) {
                if (parsed.contains("arg") && parsed["arg"].is_object()) {
                    lastTarget = parsed["arg"].value("target", std::string{});
                }
                if (parsed.contains("ui") && parsed["ui"].is_object()) {
                    // 描述块: 目标路径为 hint 色文本块 (权限卡片预设生成)
                    auto blocks = parsed["ui"].value("blocks", utilxx_base::Json::array());
                    for (const auto& block : blocks) {
                        if (block.value("kind", "") == "text"
                            && block.value("color", "") == "hint") {
                            lastUiDescText = block.value("text", std::string{});
                            break;
                        }
                    }
                }
            }
            co_return agentxx::middleware::makeInterruptResult(utilxx_base::Json{
                {"decision", "true"},
                {"remember", false },
            });
        }
        co_return agentxx::middleware::makeInterruptResult(utilxx_base::Json::object());
    }
};

/// 模拟 tools 节点 start 阶段抛异常的中间件
/// (验证 Toolcall 拦截普通异常后, agent 基于错误消息继续运行)
class ThrowToolcallStartMiddleware
    : public agentxx::middleware::MiddlewareWrapHandle<agentxx::middleware::BaseMiddlewareState> {
public:

    using Base
        = agentxx::middleware::MiddlewareWrapHandle<agentxx::middleware::BaseMiddlewareState>;

    ThrowToolcallStartMiddleware(std::weak_ptr<agentxx::agent::AgentContext> agentContext) :
        Base(
            "ThrowToolcallStart",
            agentContext,
            agentxx::middleware::MiddlewareHooks{
                // onToolcallStart: 每次 tools 节点 start 阶段抛出异常
                .onToolcallStart = [](neograph::graph::NodeInput&) -> asio::awaitable<void> {
                    throw std::runtime_error("simulated toolcall start failure");
                },
            }
        ) {}
};


asio::awaitable<void> test_agent_init() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = baseUrl;
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "test-sim";

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    XX_TEST_EXPECT_TRUE(agent.engine != nullptr);
    XX_TEST_EXPECT_TRUE(agent.agentContext != nullptr);

    // collectAppendComponentInfo: init 后插件管理器已加载 (无配置插件时列表为空),
    // 收集结果应包含已加载插件 (数量 + 名称列表), 与 MCP/Skill/Memory 同级。
    // protected 成员经测试子类暴露访问。
    class AppendCollectAgent : public agentxx::agent::CodeAgent {
    public:

        using CodeAgent::CodeAgent;

        void collect(std::vector<agentxx::agent::AppendComponentNotification>& out) {
            collectAppendComponentInfo(out);
        }
    };

    AppendCollectAgent collectAgent(cfg);
    co_await collectAgent.init();
    XX_TEST_EXPECT_TRUE(collectAgent.agentContext->pluginManager != nullptr);
    std::vector<agentxx::agent::AppendComponentNotification> notifications;
    collectAgent.collect(notifications);
    size_t pluginCount = 0;
    for (const auto& n : notifications) {
        if (n.type == agentxx::agent::AppendComponentNotification::Type::Plugin) {
            ++pluginCount;
        }
    }
    XX_TEST_EXPECT_EQ(pluginCount, collectAgent.agentContext->pluginManager->list().size());

    co_return;
}

/// 取 agent 加载的权限中间件 (工具权限声明实际生效处; 未加载返回 nullptr)
agentxx::middleware::PermissionMiddlewareHandle*
    findPermissionMiddleware(agentxx::agent::CodeAgent& agent) {
    auto ctx = agent.agentContext;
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

/// 声明文件系统写工具的权限限制:
/// 真实运行中由 agentxx_filesystem 插件在注册工具后经 agentxx.agent.permission
/// 接口表声明 (写作用域 + 目标参数 `path`); 本测试未加载插件, 在此等效声明
void declareFilesystemWritePermission(agentxx::agent::CodeAgent& agent) {
    auto* permission = findPermissionMiddleware(agent);
    XX_TEST_EXPECT_TRUE(permission != nullptr);
    if (!permission) {
        return;
    }
    agentxx::middleware::ToolPermissionSpec spec;
    spec.scope      = agentxx::middleware::PermissionMiddlewareHandle::FilesystemPermissionWRITE;
    spec.targetKind = agentxx::middleware::ToolPermissionTargetKind::Path;
    spec.targetArgs = {"path"};
    permission->registerToolPermission("agentxx_filesystem_write", std::move(spec));
}

/// 权限模式规则集成测试:
/// CodeAgent 按 yaml 配置的 permission_mode 与白/黑名单注册文件系统读写规则,
/// 验证各模式下路径命中行为 (cwd 内允许/询问/拒绝/白名单放行/黑名单拒绝)。
/// 会话总线挂 PermissionTestIO 模拟客户端询问应答 (计数 + 允许)。
/// 工具权限限制由工具来源方 (插件) 声明: 未声明权限的工具不参与权限判定,
/// 测试中按 agentxx_filesystem 插件的方式声明写工具权限后再验证规则。
asio::awaitable<void> test_agent_permission_mode_rules() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfgBase             = std::make_shared<agentxx::agent::AgentConfig>();
    cfgBase->model.baseUrl   = baseUrl;
    cfgBase->model.apiKey    = "EMPTY";
    cfgBase->model.modelName = "test-sim";

    // 路径集合 (与中间件规范化方式一致: 相对/绝对均基于 cwd 解析)
    // 注: 路由器通配符仅支持整段 "*", 白/黑名单目录按最长前缀回退匹配其子路径
    // 工作目录外路径的期望值按规范化方式给出 (Windows 上会解析为当前盘符下的小写路径)
    const std::string cwd         = std::filesystem::current_path().generic_string();
    const std::string insidePath  = cwd + "/inside.txt";
    const std::string trustedPath = cwd + "/trusted/trusted.txt";
    const std::string secretPath  = cwd + "/secret/secret.txt";
    const std::string outsidePath = expectPermissionPath("/data/outside.txt");

    // 会话总线 + 权限应答 IO (每次构造新 CodeAgent 前重建, 保证计数独立)

    // 检查辅助: 走 EventBus 请求权限检查
    auto check
        = [&](agentxx::agent::CodeAgent& agent, std::string_view path, const std::string& sessionId
          ) -> asio::awaitable<bool> {
        auto args = utilxx_base::Json{
            {"path",      std::string{path}},
            {"sessionId", sessionId        }
        };
        auto resp = co_await agent.agentContext->bus->request<
            agentxx::events::RequestToolPermissionCheck,
            agentxx::events::RespToolPermissionCheck>(
            agentxx::events::Topic::ToolPermissionCheck,
            agentxx::events::RequestToolPermissionCheck{
                .agentName = agent.agentContext->agentConfig->agentName,
                .sessionId = sessionId,
                .toolName  = "agentxx_filesystem_write",
                .arguments = std::move(args),
            },
            std::chrono::milliseconds{0}
        );
        if (!resp.has_value()) {
            co_return false;
        }
        co_return resp->allow;
    };

    // ---- 模式 ask: 工作目录内允许, 其他询问 ----
    {
        auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>(*cfgBase);
        cfg->permissionMode       = agent::PermissionMode::Ask;
        cfg->permissionAllowPaths = {cwd + "/trusted"};
        cfg->permissionDenyPaths  = {cwd + "/secret"};

        agentxx::agent::CodeAgent agent(cfg);
        co_await agent.init();

        auto session = agent.agentContext->getSession("perm_ask");
        auto bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
        auto io  = std::make_shared<PermissionTestIO>();
        io->registerSessionBus(bus);
        session->bus = bus;
        // 工具权限限制由插件声明: 未声明时该工具不参与权限判定 (直接放行)
        bool undeclaredOk = co_await check(agent, secretPath, "perm_ask");
        XX_TEST_EXPECT_TRUE(undeclaredOk);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
        // 按 agentxx_filesystem 插件的方式声明写工具权限后再验证规则
        declareFilesystemWritePermission(agent);

        // 工作目录内: 直接允许, 不询问
        bool ok = co_await check(agent, insidePath, "perm_ask");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
#if XX_IS_WIN_D
        // Windows 文件系统大小写不敏感: 请求路径与注册路径大小写不同
        // (模型可能传任意大小写, 如 d:/... 或 D:\...) 也应放行, 不询问
        std::string mixedCasePath = insidePath;
        for (auto& c : mixedCasePath) {
            if (c >= 'a' && c <= 'z') {
                c = static_cast<char>(c - 'a' + 'A');
            } else if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        if (mixedCasePath != insidePath) {
            ok = co_await check(agent, mixedCasePath, "perm_ask");
            XX_TEST_EXPECT_TRUE(ok);
            XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
        }
#endif
        // 白名单 (工作目录内 trusted 子目录): 允许, 不询问
        ok = co_await check(agent, trustedPath, "perm_ask");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
        // 黑名单 (工作目录内 secret 子目录): 拒绝, 不询问 (黑名单优先于模式 ALLOW)
        ok = co_await check(agent, secretPath, "perm_ask");
        XX_TEST_EXPECT_FALSE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
        // 工作目录外: 询问 (prompter 允许 → 放行)
        ok = co_await check(agent, outsidePath, "perm_ask");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 1);
        // 验证文件路径权限请求 target 及 UI 描述文本绝不带末尾 '/'
        XX_TEST_EXPECT_FALSE(io->lastTarget.empty());
        XX_TEST_EXPECT_TRUE(io->lastTarget.back() != '/');
        XX_TEST_EXPECT_EQ(io->lastTarget, outsidePath);
        XX_TEST_EXPECT_EQ(io->lastUiDescText, fmt::format("• {}", outsidePath));
    }

    // ---- 模式 all_ask: 所有路径均询问 ----
    {
        auto cfg            = std::make_shared<agentxx::agent::AgentConfig>(*cfgBase);
        cfg->permissionMode = agent::PermissionMode::AllAsk;

        agentxx::agent::CodeAgent agent(cfg);
        co_await agent.init();

        auto session = agent.agentContext->getSession("perm_allask");
        auto bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
        auto io  = std::make_shared<PermissionTestIO>();
        io->registerSessionBus(bus);
        session->bus = bus;
        declareFilesystemWritePermission(agent);

        // 工作目录内/外均询问
        bool ok = co_await check(agent, insidePath, "perm_allask");
        XX_TEST_EXPECT_TRUE(ok);
        ok = co_await check(agent, outsidePath, "perm_allask");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 2);
    }

    // ---- 模式 pass: 全部放行, 不询问 ----
    {
        auto cfg            = std::make_shared<agentxx::agent::AgentConfig>(*cfgBase);
        cfg->permissionMode = agent::PermissionMode::Pass;

        agentxx::agent::CodeAgent agent(cfg);
        co_await agent.init();

        auto session = agent.agentContext->getSession("perm_pass");
        auto bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
        auto io  = std::make_shared<PermissionTestIO>();
        io->registerSessionBus(bus);
        session->bus = bus;
        declareFilesystemWritePermission(agent);

        bool ok = co_await check(agent, outsidePath, "perm_pass");
        XX_TEST_EXPECT_TRUE(ok);
        ok = co_await check(agent, secretPath, "perm_pass");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
    }

    // ---- 模式 deny: 全部拒绝, 不询问; 白名单路径仍放行 ----
    {
        auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>(*cfgBase);
        cfg->permissionMode       = agent::PermissionMode::Deny;
        cfg->permissionAllowPaths = {cwd + "/trusted"};

        agentxx::agent::CodeAgent agent(cfg);
        co_await agent.init();

        auto session = agent.agentContext->getSession("perm_deny");
        auto bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
        auto io  = std::make_shared<PermissionTestIO>();
        io->registerSessionBus(bus);
        session->bus = bus;
        declareFilesystemWritePermission(agent);

        // 工作目录内/外均拒绝, 不询问
        bool ok = co_await check(agent, insidePath, "perm_deny");
        XX_TEST_EXPECT_FALSE(ok);
        ok = co_await check(agent, outsidePath, "perm_deny");
        XX_TEST_EXPECT_FALSE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
        // 白名单路径: deny 模式下仍放行 (白名单优先于模式默认规则)
        ok = co_await check(agent, trustedPath, "perm_deny");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
    }

    co_return;
}

/// 权限路径规范化行为测试:
/// 验证文件路径绝不追加尾斜杠 '/', 目录路径 (存在或显式带 '/') 保留/追加尾斜杠
asio::awaitable<void> test_permission_normalize_path() {
    auto ctx = std::make_shared<agentxx::agent::AgentContext>();
    agentxx::middleware::PermissionMiddlewareHandle perm(ctx);

    const std::string cwd = std::filesystem::current_path().generic_string();

    // 1. 普通文件 (不存在或存在) 规范化后绝无尾斜杠
    //    (Windows 上还会按当前盘符绝对化并转小写, 期望值按同样方式给出)
    auto normFile = perm.normalizePermissionPath("/data/projects/foo.txt");
    XX_TEST_EXPECT_EQ(normFile, expectPermissionPath("/data/projects/foo.txt"));
    XX_TEST_EXPECT_TRUE(normFile.back() != '/');

    // 2. 相对文件路径
    auto normRelFile = perm.normalizePermissionPath("foo.cpp");
    XX_TEST_EXPECT_FALSE(normRelFile.empty());
    XX_TEST_EXPECT_TRUE(normRelFile.back() != '/');

    // 3. 真实存在的目录应带尾斜杠
    auto normCwd = perm.normalizePermissionPath(cwd);
    XX_TEST_EXPECT_FALSE(normCwd.empty());
    XX_TEST_EXPECT_EQ(normCwd.back(), '/');

    // 4. 显式带有尾斜杠的路径保持为目录形态
    auto normExplicitDir = perm.normalizePermissionPath("/data/some_dir/");
    XX_TEST_EXPECT_FALSE(normExplicitDir.empty());
    XX_TEST_EXPECT_EQ(normExplicitDir.back(), '/');

    // 5. 根目录保持为 "/" (Windows 上为当前盘符根, 如 "d:/")
    auto normRoot = perm.normalizePermissionPath("/");
    XX_TEST_EXPECT_EQ(normRoot, expectPermissionPath("/"));
    XX_TEST_EXPECT_EQ(normRoot.back(), '/');

    co_return;
}

asio::awaitable<void> test_agent_single_input() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "This is the test response content.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto result = co_await agent.runSingleInputAsync("test_thread", "Hello");

    XX_TEST_EXPECT_FALSE(result.empty());
    XX_TEST_EXPECT_TRUE(result.find("test response") != std::string::npos);

    co_return;
}

asio::awaitable<void> test_agent_conversation_turn() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "Hello from the simulated LLM!";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto result = co_await agent.runTurnAsync("conv_test", "What is the weather?", nullptr);

    XX_TEST_EXPECT_FALSE(result.hasError);
    XX_TEST_EXPECT_FALSE(result.interrupted);

    co_return;
}

asio::awaitable<void> test_agent_tool_calls() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "";
    g_da_sim_tool_calls       = utilxx_base::Json::array({
        utilxx_base::Json{
                          {"index", 0},
                          {"id", "call_test_1"},
                          {"type", "function"},
                          {"function",
                   utilxx_base::Json{
                       {"name", "agentxx_filesystem_list"},
                       {"arguments", "{}"},
             }},
                          },
    });

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto result = co_await agent.runTurnAsync("tool_test", "List files", nullptr);

    XX_TEST_EXPECT_FALSE(result.hasError);

    // 图条件 xx_has_tool_calls 在真实运行产生的图状态上生效:
    // 本轮最后一条 assistant 带 tool_calls, 影子通道应记录该条数 (条件返回 true),
    // 说明主程序在上下文变更时确实刷新了 xx_messagesMeta
    {
        auto* engine = agent.getEngine();
        XX_TEST_EXPECT_TRUE(engine != nullptr);
        if (engine != nullptr) {
            auto state = engine->get_state("tool_test");
            XX_TEST_EXPECT_TRUE(state.has_value());
            if (state.has_value()) {
                // get_state 返回序列化快照: 声明通道后 restore 还原成 GraphState,
                // 再用条件函数求值 (restore 只填充已声明的通道)
                neograph::graph::GraphState gs;
                gs.init_channel(
                    agentxx::middleware::MiddlewareContext::channel_messagesMeta,
                    neograph::graph::ReducerType::OVERWRITE,
                    nullptr,
                    neograph::json::object()
                );
                gs.restore(*state);
                XX_TEST_EXPECT_TRUE(
                    gs.has_channel(agentxx::middleware::MiddlewareContext::channel_messagesMeta)
                );
                const auto meta
                    = gs.get(agentxx::middleware::MiddlewareContext::channel_messagesMeta);
                XX_TEST_EXPECT_TRUE(meta.is_object());

                auto session = agent.agentContext->sessions->get("tool_test");
                XX_TEST_EXPECT_TRUE(session != nullptr);
                if (session && meta.is_object()) {
                    // 元信息由真实运行维护: 条数与会话上下文一致
                    XX_TEST_EXPECT_EQ(
                        meta.value("count", static_cast<int64_t>(0)),
                        static_cast<int64_t>(session->messagesCount())
                    );
                    // 本轮确实出现过带 tool_calls 的 assistant (工具轮发生过)
                    bool sawToolCallingAssistant = false;
                    for (const auto& m : session->messages()) {
                        if (m.role == "assistant" && !m.tool_calls.empty()) {
                            sawToolCallingAssistant = true;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(sawToolCallingAssistant);
                    // 轮末最后一条 assistant 是最终回答 (无 tool_calls) → 条件为 false
                    // (工具轮进行中该值为 1, 由单元用例覆盖该映射)
                    XX_TEST_EXPECT_EQ(
                        meta.value("last_assistant_tool_calls", static_cast<int64_t>(0)),
                        static_cast<int64_t>(0)
                    );
                }
                XX_TEST_EXPECT_EQ(
                    agentxx::nodes::evalHasToolCallsCondition(gs),
                    std::string{"false"}
                );
            }
        }
    }

    co_return;
}

/// 验收: agentxx 图条件 `xx_has_tool_calls` (替代内置 has_tool_calls)
/// - 新架构: 读上下文影子通道 xx_messagesMeta 的 last_assistant_tool_calls
/// - 兼容: 图状态里存在 messages 通道时按内置语义扫描 (从末尾回溯第一条 assistant)
/// - 两者都缺失: "false" (安全默认: 结束本轮)
/// - 同时验证注册到 registry 后可用 (BaseAgent::initRegisterNodes 的同款调用)
asio::awaitable<void> test_agent_has_tool_calls_condition() {
    using agentxx::nodes::evalHasToolCallsCondition;

    // (1) 空状态: 没有上下文 -> false
    {
        neograph::graph::GraphState state;
        state.init_channel(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::graph::ReducerType::OVERWRITE,
            nullptr,
            neograph::json::object()
        );
        state.overwrite(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::json{
                {"count",                     3},
                {"last_assistant_tool_calls", 2},
        }
        );
        XX_TEST_EXPECT_EQ(evalHasToolCallsCondition(state), std::string{"true"});
    }
    // (2) 影子通道: last_assistant_tool_calls == 0 -> false
    {
        neograph::graph::GraphState state;
        state.init_channel(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::graph::ReducerType::OVERWRITE,
            nullptr,
            neograph::json::object()
        );
        state.overwrite(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::json{
                {"count",                     5},
                {"last_assistant_tool_calls", 0},
        }
        );
        XX_TEST_EXPECT_EQ(evalHasToolCallsCondition(state), std::string{"false"});
    }
    // (3) 影子通道存在但缺字段 (老版本写入的元信息) -> false
    {
        neograph::graph::GraphState state;
        state.init_channel(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::graph::ReducerType::OVERWRITE,
            nullptr,
            neograph::json::object()
        );
        state.overwrite(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::json{
                {"count", 5}
        }
        );
        XX_TEST_EXPECT_EQ(evalHasToolCallsCondition(state), std::string{"false"});
    }
    // (4) 兼容路径: 图状态自带 messages 通道 (自定义图)
    {
        neograph::graph::GraphState state;
        neograph::json              msgs = neograph::json::array();
        msgs.push_back(neograph::json{
            {"role",    "user"},
            {"content", "hi"  }
        });
        msgs.push_back(neograph::json{
            {"role",       "assistant"                                              },
            {"content",    "calling"                                                },
            {"tool_calls", neograph::json::array({neograph::json{{"id", "call_1"}}})},
        });
        // 工具结果在 assistant 之后: 仍应回溯到该 assistant 并返回 true (与内置同语义)
        msgs.push_back(neograph::json{
            {"role",         "tool"  },
            {"content",      "result"},
            {"tool_call_id", "call_1"},
        });
        state.init_channel(
            "messages",
            neograph::graph::ReducerType::APPEND,
            neograph::graph::ReducerRegistry::instance().get("append"),
            msgs
        );
        XX_TEST_EXPECT_EQ(evalHasToolCallsCondition(state), std::string{"true"});

        // 末尾 assistant 无 tool_calls -> false
        neograph::graph::GraphState state2;
        state2.init_channel(
            "messages",
            neograph::graph::ReducerType::APPEND,
            neograph::graph::ReducerRegistry::instance().get("append"),
            neograph::json::array({
                neograph::json{{"role", "user"},      {"content", "hi"}          },
                neograph::json{{"role", "assistant"}, {"content", "plain answer"}},
        })
        );
        XX_TEST_EXPECT_EQ(evalHasToolCallsCondition(state2), std::string{"false"});
    }
    // (5) 注册到 GraphRegistry 后可按名字解析 (BaseAgent::initRegisterNodes 同款调用)
    {
        neograph::graph::GraphRegistry registry;
        agentxx::nodes::registerAgentGraphConditions(registry);

        neograph::graph::GraphState state;
        state.init_channel(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::graph::ReducerType::OVERWRITE,
            nullptr,
            neograph::json::object()
        );
        state.overwrite(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::json{
                {"last_assistant_tool_calls", 1}
        }
        );

        auto cond = registry.condition(std::string{agentxx::nodes::kConditionHasToolCalls});
        XX_TEST_EXPECT_TRUE(static_cast<bool>(cond));
        if (cond) {
            XX_TEST_EXPECT_EQ(cond(state), std::string{"true"});
        }
        // 条件声明为闭合取值集合 {false, true} (校验器据此检查 routes 覆盖)
        auto spec = registry.condition_spec(std::string{agentxx::nodes::kConditionHasToolCalls});
        XX_TEST_EXPECT_TRUE(spec.has_value());
        if (spec.has_value()) {
            XX_TEST_EXPECT_FALSE(spec->open);
            XX_TEST_EXPECT_EQ(spec->labels.size(), size_t{2});
        }
    }
    // (6) 进程级全局注册后, 自建 GraphRegistry 也能解析该条件名
    {
        agentxx::nodes::registerAgentGraphConditionsGlobal();
        neograph::graph::GraphRegistry registry;
        auto cond = registry.condition(std::string{agentxx::nodes::kConditionHasToolCalls});
        XX_TEST_EXPECT_TRUE(static_cast<bool>(cond));
        if (cond) {
            neograph::graph::GraphState emptyState;
            XX_TEST_EXPECT_EQ(cond(emptyState), std::string{"false"});
        }
    }

    co_return;
}

/// 验收: LLM 重试策略 —— **任何失败都重试**, 错误分类只决定退避时长
/// - 401 鉴权失败同样会重试: 次数只由 `llm.max_retry` 决定, 没有"不可重试"的类别
/// - 上游回"上下文超限"字样也不做特殊处理: 不压缩上下文, 按普通失败重试
asio::awaitable<void> test_agent_llm_error_policy() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto makeCfg = [&]() {
        auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
        cfg->model.baseUrl       = baseUrl;
        cfg->model.apiKey        = "EMPTY";
        cfg->model.modelName     = "test-sim";
        cfg->prompt.systemPrompt = "You are a helpful assistant.";
        cfg->llmMaxRetry         = 5;
        return cfg;
    };

    // ---- 1) 401 鉴权失败: 照样重试, 次数到 llm.max_retry 才停 ----
    // 退避: 鉴权类基数 2 秒 + 抖动 0~2 秒 -> 本用例真实等待 2~4 秒
    {
        g_da_sim_request_count = 0;
        g_da_sim_fail_count    = 100; // 一直失败
        g_da_sim_fail_status   = 401;
        g_da_sim_fail_body
            = R"({"error":{"type":"authentication_error","message":"Invalid API key"}})";

        auto cfg         = makeCfg();
        cfg->llmMaxRetry = 1;
        auto agent       = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await agent->init();
        const auto result = co_await agent->runTurnAsync("llm_err_auth", "hello", nullptr);

        XX_TEST_EXPECT_TRUE(result.hasError);
        // 原始请求 + 1 次重试 (旧行为下鉴权类一次就停, 这里断了回归)
        XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), 2);

        g_da_sim_fail_count  = 0;
        g_da_sim_fail_status = 0;
        g_da_sim_fail_body.clear();
    }

    // ---- 2) 上游回"上下文超限"字样: 不压缩上下文, 按普通失败重试 ----
    // 不压缩的判据: 压缩子代理自己也要调一次模型, 若真触发了压缩, 请求数会 >= 3
    {
        g_da_sim_request_count = 0;
        g_da_sim_fail_count    = 1;
        g_da_sim_fail_status   = 400;
        g_da_sim_fail_body
            = R"({"error":{"code":"context_length_exceeded","message":"This model's maximum context length is 8192 tokens"}})";
        g_da_sim_response_content = "Recovered after retry.";

        auto cfg         = makeCfg();
        cfg->llmMaxRetry = 1;
        auto agent       = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await agent->init();
        const auto result
            = co_await agent->runTurnAsync("llm_err_overflow_text", "hello", nullptr);

        // 第二次请求成功 → 本轮正常结束
        XX_TEST_EXPECT_FALSE(result.hasError);
        XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), 2);

        g_da_sim_fail_status      = 0;
        g_da_sim_fail_body.clear();
        g_da_sim_response_content = "Hello! I am a simulated LLM response for testing.";
    }

    sim.stop();
    co_return;
}

/// - 会话上下文里能查到本轮用户正文 (权威面)
/// - 图状态序列化载荷既不含该正文, 也远小于上下文本身 (只含控制通道)
/// 验收: LLM 上下文不在图状态里 (会话为唯一权威)
asio::awaitable<void> test_agent_context_not_in_graph_state() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "ok";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    // 用户输入带唯一标记 + 8 KB 正文, 便于在图状态载荷里查找
    const std::string marker   = "MARKER_CONTEXT_OUT_OF_GRAPH_STATE";
    std::string       bigInput = marker + std::string(8000, 'x');

    auto result = co_await agent.runTurnAsync("state_ctx_test", bigInput, nullptr);
    XX_TEST_EXPECT_FALSE(result.hasError);

    // 会话上下文是权威面: 含用户消息与 assistant 回复
    auto session = agent.agentContext->sessions->get("state_ctx_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    if (session) {
        XX_TEST_EXPECT_TRUE(session->messagesCount() >= 2);
        bool hasMarker = false;
        for (const auto& m : session->messages()) {
            if (m.content.find(marker) != std::string::npos) {
                hasMarker = true;
            }
        }
        XX_TEST_EXPECT_TRUE(hasMarker);
    }

    // 图状态只保存控制数据: 不含用户正文, 规模与上下文大小无关
    auto* engine = agent.getEngine();
    XX_TEST_EXPECT_TRUE(engine != nullptr);
    if (engine != nullptr) {
        auto state = engine->get_state("state_ctx_test");
        XX_TEST_EXPECT_TRUE(state.has_value());
        if (state.has_value()) {
            const std::string dump = state->dump();
            XX_TEST_EXPECT_TRUE(dump.find(marker) == std::string::npos);
            XX_TEST_EXPECT_TRUE(dump.size() < 8192);
            // 上下文影子通道由真实运行维护: 本轮无 tool_calls → 条件为 false
            // (restore 只填充已声明的通道, 先声明再还原)
            neograph::graph::GraphState gs;
            gs.init_channel(
                agentxx::middleware::MiddlewareContext::channel_messagesMeta,
                neograph::graph::ReducerType::OVERWRITE,
                nullptr,
                neograph::json::object()
            );
            gs.restore(*state);
            XX_TEST_EXPECT_EQ(agentxx::nodes::evalHasToolCallsCondition(gs), std::string{"false"});
        }
    }

    co_return;
}

asio::awaitable<void> test_agent_multi_turn() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "Response for turn ";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    for (int turn = 0; turn < 3; ++turn) {
        auto input  = "Turn " + std::to_string(turn) + " input";
        auto result = co_await agent.runTurnAsync("multi_turn_test", input, nullptr);

        XX_TEST_EXPECT_FALSE(result.hasError);
        XX_TEST_EXPECT_FALSE(result.interrupted);
    }

    co_return;
}

asio::awaitable<void> test_agent_large_history() {
    auto sim     = startDaSimServer();
    DaSimStateGuard simState;
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "Final response after long history.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    // 预置一段真实的长会话: 50 轮 user/assistant, 每条带唯一标记与大段正文
    constexpr int kRounds = 50;
    auto session = agent.agentContext->sessions->getOrCreate("history_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    if (!session) {
        co_return;
    }
    std::vector<neograph::ChatMessage> seeded;
    seeded.reserve(kRounds * 2);
    for (int i = 0; i < kRounds; ++i) {
        seeded.push_back(neograph::ChatMessage{
            .role    = "user",
            .content = fmt::format("seed question #{} {}", i, std::string(300, 'q')),
        });
        seeded.push_back(neograph::ChatMessage{
            .role    = "assistant",
            .content = fmt::format("seed answer #{} {}", i, std::string(300, 'a')),
        });
    }
    session->replaceMessages(std::move(seeded), false);
    const size_t beforeCount = session->messagesCount();
    XX_TEST_EXPECT_EQ(beforeCount, size_t{kRounds * 2});

    auto result = co_await agent.runTurnAsync("history_test", "Final question", nullptr);

    XX_TEST_EXPECT_FALSE(result.hasError);
    XX_TEST_EXPECT_FALSE(result.interrupted);

    // 长历史保留在上下文里 (未被截断): 预置的首尾标记仍在, 本轮再追加
    // user / assistant 两条 (上下文原先没有 system 消息时模型调用前会补一条)
    XX_TEST_EXPECT_TRUE(session->messagesCount() >= beforeCount + 2);
    bool hasSeedFirst = false;
    bool hasSeedLast  = false;
    for (const auto& m : session->messages()) {
        if (m.content.find("seed question #0") != std::string::npos) {
            hasSeedFirst = true;
        }
        if (m.content.find("seed answer #49") != std::string::npos) {
            hasSeedLast = true;
        }
    }
    XX_TEST_EXPECT_TRUE(hasSeedFirst);
    XX_TEST_EXPECT_TRUE(hasSeedLast);
    XX_TEST_EXPECT_TRUE(
        session->messages().back().content.find("Final response after long history.")
        != std::string::npos
    );

    // 发往模型的请求体确实带上了全部长历史 (而不是只发本轮短输入)
    const std::string requestBody = daSimLastRequestText();
    XX_TEST_EXPECT_TRUE(requestBody.find("seed question #0") != std::string::npos);
    XX_TEST_EXPECT_TRUE(requestBody.find("seed answer #49") != std::string::npos);
    XX_TEST_EXPECT_TRUE(requestBody.find("Final question") != std::string::npos);
    // 100 条 * 300+ 字节的正文: 请求体明显大于单轮输入
    XX_TEST_EXPECT_TRUE(requestBody.size() > 30 * 1024);

    co_return;
}

asio::awaitable<void> test_agent_nonstream() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = baseUrl;
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "test-sim";

    g_da_sim_response_content = "Non-stream test response.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    std::vector<neograph::ChatMessage> msgs;
    msgs.push_back(neograph::ChatMessage{
        .role    = "system",
        .content = "You are helpful.",
    });
    msgs.push_back(neograph::ChatMessage{
        .role    = "user",
        .content = "Hello",
    });

    auto result = co_await agent.runOverMsgsTurnAsync("nonstream_test", msgs);

    XX_TEST_EXPECT_FALSE(result.empty());
    XX_TEST_EXPECT_TRUE(result.find("Non-stream") != std::string::npos);

    co_return;
}

/// 验证: runOverMsgsTurnAsync (A2A / ACP 等一次性运行路径) 的长轮次不被超步上限截断
/// - 每轮工具调用占两个超步（llm + tools），轮数超过引擎默认的 50 超步
/// - runInternalAsync 的 RunConfig 必须覆盖 max_steps，否则长轮次在中途静默结束
asio::awaitable<void> test_agent_run_over_msgs_long_tool_loop() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                          = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl                = baseUrl;
    cfg->model.apiKey                 = "EMPTY";
    cfg->model.modelName              = "test-sim";
    cfg->permissionMode               = agentxx::agent::PermissionMode::Pass;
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
    g_da_sim_request_count    = 0;

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    std::vector<neograph::ChatMessage> msgs;
    msgs.push_back(neograph::ChatMessage{
        .role    = "system",
        .content = "You are helpful.",
    });
    msgs.push_back(neograph::ChatMessage{
        .role    = "user",
        .content = "Run many tool rounds",
    });

    auto result = co_await agent.runOverMsgsTurnAsync("long_tool_loop", msgs);

    XX_TEST_EXPECT_TRUE(result.find("long loop final answer") != std::string::npos);
    XX_TEST_EXPECT_TRUE(g_da_sim_request_count.load() >= kRounds + 1);

    g_da_sim_response_script  = std::vector<utilxx_base::Json>{};
    g_da_sim_response_content = "";
    co_return;
}

/// 内部路径 (runOverMsgsTurnAsync / runInternalAsync) 也走统一轮次核心
/// - 会话总线、取消令牌与跨线程快照登记与主轮次一致
/// - 无 IO 端点时展示历史仍写入: 用户行、助手回答行、轮次统计提示
asio::awaitable<void> test_agent_internal_turn_unified_components() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    cfg->prompt.systemPrompt  = "You are helpful.";
    g_da_sim_response_content = "Unified internal answer.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto token = std::make_shared<neograph::graph::CancelToken>();
    std::vector<neograph::ChatMessage> msgs{
        neograph::ChatMessage{.role = "system", .content = "You are helpful."},
        neograph::ChatMessage{.role = "user", .content = "internal unified input"},
    };
    auto content = co_await agent.runOverMsgsTurnAsync(
        "internal_unified_test",
        msgs,
        nullptr,
        "",
        token
    );

    XX_TEST_EXPECT_TRUE(content.find("Unified internal answer.") != std::string::npos);

    auto session = agent.agentContext->sessions->get("internal_unified_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    if (!session) {
        co_return;
    }
    // 基础组件: 会话总线存在、无 IO 端点、取消令牌登记到会话与快照
    XX_TEST_EXPECT_TRUE(session->bus != nullptr);
    XX_TEST_EXPECT_TRUE(session->io == nullptr);
    XX_TEST_EXPECT_TRUE(session->getCancelToken() == token);
    auto snapshot = agent.agentContext->sessionCancelSnapshot;
    XX_TEST_EXPECT_TRUE(snapshot != nullptr);
    if (snapshot) {
        XX_TEST_EXPECT_FALSE(snapshot->canceled("internal_unified_test"));
        token->cancel();
        XX_TEST_EXPECT_TRUE(snapshot->canceled("internal_unified_test"));
    }

    // 展示历史: user 行 + assistant 行 + 轮次统计提示行
    bool hasUser      = false;
    bool hasAssistant = false;
    bool hasTip       = false;
    for (const auto& vm : session->viewWindow()) {
        if (vm.role == agentxx::agent::ViewMessage::Role::User
            && vm.text == "internal unified input") {
            hasUser = true;
        }
        if (vm.role == agentxx::agent::ViewMessage::Role::Assistant
            && vm.text.find("Unified internal answer.") != std::string::npos) {
            hasAssistant = true;
        }
        if (vm.role == agentxx::agent::ViewMessage::Role::Tip) {
            hasTip = true;
        }
    }
    XX_TEST_EXPECT_TRUE(hasUser);
    XX_TEST_EXPECT_TRUE(hasAssistant);
    XX_TEST_EXPECT_TRUE(hasTip);

    g_da_sim_response_content = "";
    co_return;
}

/// dataDir 未配置时: 会话持久化自动禁用 (仅存内存), 不写入磁盘;
/// - dataDir 为空 + root 为空 → 不创建 SessionStore
/// - dataDir 非空 → 创建到 {dataDir}/sqlite/sessions/
/// - dataDir 为空但显式指定 sessionStoreDirectory → 仍持久化 (显式路径)
asio::awaitable<void> test_agent_persistence_datadir_gate() {
    auto makeCfg = [](std::string dataDir, std::string root) {
        auto cfg                   = std::make_shared<agentxx::agent::AgentConfig>();
        cfg->model.baseUrl         = "http://127.0.0.1:1";
        cfg->model.apiKey          = "EMPTY";
        cfg->model.modelName       = "test-sim";
        cfg->enableSessionStore    = true;
        cfg->dataDir               = std::move(dataDir);
        cfg->sessionStoreDirectory = std::move(root);
        return cfg;
    };

    // 1) dataDir 为空 + root 为空 → 不创建持久化 (内存模式)
    {
        agentxx::agent::CodeAgent agent(makeCfg("", ""));
        XX_TEST_EXPECT_TRUE(agent.agentContext->sessions->sessionStore == nullptr);
    }
    // 2) dataDir 非空 → 创建持久化到 {dataDir}/sqlite/sessions/
    {
        agentxx::agent::CodeAgent agent(makeCfg("/tmp/agentxx-test-data", ""));
        XX_TEST_EXPECT_TRUE(agent.agentContext->sessions->sessionStore != nullptr);
    }
    // 3) dataDir 为空但显式指定 sessionStoreDirectory → 仍持久化 (显式路径)
    {
        agentxx::agent::CodeAgent agent(makeCfg("", "/tmp/agentxx-test-sessions"));
        XX_TEST_EXPECT_TRUE(agent.agentContext->sessions->sessionStore != nullptr);
    }

    co_return;
}

asio::awaitable<void> test_agent_io_session_bus() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    cfg->prompt.systemPrompt  = "You are a helpful assistant.";
    g_da_sim_response_content = "Hello from IO session bus test!";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto io = std::make_shared<TestAgentIO>();
    // 首次调用, 应创建 session bus 并注册 IO
    auto result = co_await agent.runTurnAsync("io_session_test", "Hello", io);

    XX_TEST_EXPECT_FALSE(result.hasError);
    // session bus 应已创建
    auto session = agent.agentContext->sessions->get("io_session_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    XX_TEST_EXPECT_TRUE(session->bus != nullptr);
    // IO 应已注册到 session
    XX_TEST_EXPECT_TRUE(session->io != nullptr);

    // turn 开始时应经 sendToPeer 产出 TurnStart delta
    XX_TEST_EXPECT_TRUE(io->deltaCount > 0);

    co_return;
}

/// 轮次统计系统提示由 agent 线程插入:
/// - 带 io 运行一轮后, viewMessages 末尾应包含 System 消息 (轮次统计, 含
///   模型名 / tps / 时长)
/// - io 应收到 MessageTip WireDelta, 其 msgId 与 viewMessages 中消息 id 一致
asio::awaitable<void> test_agent_turn_system_message() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    cfg->prompt.systemPrompt  = "You are a helpful assistant.";
    g_da_sim_response_content = "System message test!";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto io     = std::make_shared<TestAgentIO>();
    auto result = co_await agent.runTurnAsync("sysmsg_test", "Hello", io);
    XX_TEST_EXPECT_FALSE(result.hasError);

    auto session = agent.agentContext->sessions->get("sysmsg_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);

    // viewMessages 应包含 Tip 轮次统计消息: 结构化字段存模型名/速度/本轮用量/压缩次数,
    // text 保留旧单行摘要 (模型名 · t/s · 时长 · 时间) 供老对端显示
    bool        foundStat = false;
    std::string statMsgId;
    for (const auto& vm : session->viewWindow()) {
        if (vm.role == agentxx::agent::ViewMessage::Role::Tip) {
            foundStat = true;
            statMsgId = vm.id;
            XX_TEST_EXPECT_TRUE(vm.text.find("test-sim") != std::string::npos);
            XX_TEST_EXPECT_TRUE(vm.text.find("t/s") != std::string::npos);
            XX_TEST_EXPECT_TRUE(vm.text.find("·") != std::string::npos);
            XX_TEST_EXPECT_TRUE(vm.durationMs > 0);
            XX_TEST_EXPECT_TRUE(vm.tip.has_value() && vm.tip->turnStats.has_value());
            if (vm.tip && vm.tip->turnStats) {
                const auto& stats = *vm.tip->turnStats;
                XX_TEST_EXPECT_EQ(stats.modelName, std::string{"test-sim"});
                XX_TEST_EXPECT_TRUE(stats.tps > 0.0);
                XX_TEST_EXPECT_EQ(stats.promptTokens, int64_t{100});
                XX_TEST_EXPECT_EQ(stats.completionTokens, int64_t{50});
                XX_TEST_EXPECT_EQ(stats.totalTokens, int64_t{150});
                XX_TEST_EXPECT_EQ(stats.cachedPromptTokens, int64_t{0});
                XX_TEST_EXPECT_EQ(stats.compactionCount, uint32_t{0});
                XX_TEST_EXPECT_EQ(
                    vm.text,
                    agentxx::agent::viewMessageTurnStatsSummary(
                        stats,
                        vm.startTimeMs,
                        vm.durationMs
                    )
                );
            }
        }
    }
    XX_TEST_EXPECT_TRUE(foundStat);

    // io 应收到 InsertMessage WireDelta, 携带完整 ViewMessage, msgId 与历史消息一致
    // (本轮还含用户行/正文定稿行等其他 insert_message, 只比对 Tip 那一条)
    bool foundDelta = false;
    for (const auto& d : io->deltas) {
        if (d.type == agentxx::agent::WireDelta::Type::InsertMessage && d.message
            && d.message->role == agentxx::agent::ViewMessage::Role::Tip) {
            foundDelta = true;
            XX_TEST_EXPECT_EQ(d.message->id, statMsgId);
            XX_TEST_EXPECT_TRUE(!d.message->text.empty());
        }
    }
    XX_TEST_EXPECT_TRUE(foundDelta);

    co_return;
}

asio::awaitable<void> test_agent_io_null() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    g_da_sim_response_content = "Null IO test.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    // 传入 nullptr IO, 验证不崩溃
    auto result = co_await agent.runTurnAsync("null_io_test", "test", nullptr);

    XX_TEST_EXPECT_FALSE(result.hasError);

    co_return;
}

asio::awaitable<void> test_agent_session_activity_streaming() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    g_da_sim_response_content = "Activity check response.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto io     = std::make_shared<TestAgentIO>();
    auto result = co_await agent.runTurnAsync("activity_stream_test", "Check", io);

    XX_TEST_EXPECT_FALSE(result.hasError);
    auto session = agent.agentContext->sessions->get("activity_stream_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    // 流结束后 activity 应为 Idle
    XX_TEST_EXPECT_TRUE(session->activity == agentxx::agent::SessionActivity::Idle);

    co_return;
}

asio::awaitable<void> test_agent_session_activity_toolcall() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    g_da_sim_response_content = "";
    g_da_sim_tool_calls       = utilxx_base::Json::array({
        utilxx_base::Json{
                          {"index", 0},
                          {"id", "call_act_1"},
                          {"type", "function"},
                          {"function",
                   utilxx_base::Json{
                       {"name", "agentxx_filesystem_list"},
                       {"arguments", "{}"},
             }},
                          },
    });

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto io     = std::make_shared<TestAgentIO>();
    auto result = co_await agent.runTurnAsync("activity_tool_test", "List", io);

    XX_TEST_EXPECT_FALSE(result.hasError);
    auto session = agent.agentContext->sessions->get("activity_tool_test");
    // tool 执行结束后 activity 恢复 Idle
    XX_TEST_EXPECT_TRUE(session->activity == agentxx::agent::SessionActivity::Idle);

    co_return;
}

asio::awaitable<void> test_agent_multi_session_io() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    g_da_sim_response_content = "Multi-session response.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto ioA = std::make_shared<TestAgentIO>();
    auto ioB = std::make_shared<TestAgentIO>();

    auto resA = co_await agent.runTurnAsync("session_a", "Hello A", ioA);
    XX_TEST_EXPECT_FALSE(resA.hasError);

    auto resB = co_await agent.runTurnAsync("session_b", "Hello B", ioB);
    XX_TEST_EXPECT_FALSE(resB.hasError);

    // 两个 session 应独立, 都有自己的 bus
    auto sA = agent.agentContext->sessions->get("session_a");
    auto sB = agent.agentContext->sessions->get("session_b");
    XX_TEST_EXPECT_TRUE(sA->bus != nullptr);
    XX_TEST_EXPECT_TRUE(sB->bus != nullptr);
    XX_TEST_EXPECT_TRUE(sA->bus != sB->bus); // 不同 session 不同 bus
    XX_TEST_EXPECT_TRUE(sA->io != nullptr);
    XX_TEST_EXPECT_TRUE(sB->io != nullptr);
    // 各自 activity 独立
    XX_TEST_EXPECT_TRUE(sA->activity == agentxx::agent::SessionActivity::Idle);
    XX_TEST_EXPECT_TRUE(sB->activity == agentxx::agent::SessionActivity::Idle);

    co_return;
}

asio::awaitable<void> test_agent_reuse_session_bus() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    g_da_sim_response_content = "Reuse session bus test.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto io = std::make_shared<TestAgentIO>();

    // 多轮: 同一 session, bus 应只创建一次
    auto r1 = co_await agent.runTurnAsync("reuse_test", "Turn 1", io);
    XX_TEST_EXPECT_FALSE(r1.hasError);

    auto session = agent.agentContext->sessions->get("reuse_test");
    auto busPtr  = session->bus.get();

    auto r2 = co_await agent.runTurnAsync("reuse_test", "Turn 2", io);
    XX_TEST_EXPECT_FALSE(r2.hasError);

    // 同一 session 应复用同一个 bus (指针不变)
    XX_TEST_EXPECT_TRUE(session->bus.get() == busPtr);

    co_return;
}

/// LLM API 持续失败时, ModelCall 重试耗尽后应重抛异常停止本轮执行,
/// 而不是: 忽略异常 -> 节点假装成功返回空输出 -> [xx_has_tool_calls] 误路由 ->
/// 重复执行最后一次 toolcall 并插入重复结果 -> llm<->tools 无限循环 (消息无限堆积)
asio::awaitable<void> test_agent_llm_retry_exhaust() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";
    // 重试 1 次即停止, 缩短测试等待时间 (退避 3 秒)
    cfg->llmMaxRetry = 1;

    g_da_sim_request_count = 0;
    g_da_sim_fail_count    = 0;

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    // ---- 第一轮: llm 返回 tool_calls, tools 执行一次 ----
    g_da_sim_response_content = "";
    g_da_sim_tool_calls       = utilxx_base::Json::array({
        utilxx_base::Json{
                          {"index", 0},
                          {"id", "call_retry_1"},
                          {"type", "function"},
                          {"function",
                   utilxx_base::Json{
                       {"name", "agentxx_filesystem_list"},
                       {"arguments", "{}"},
             }},
                          },
    });

    auto r1 = co_await agent.runTurnAsync("retry_test", "List files", nullptr);
    XX_TEST_EXPECT_FALSE(r1.hasError);
    // 2 次请求: tool_calls 请求 + tools 执行后回 llm 的收尾请求
    XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), 2);

    // ---- 第二轮: llm 持续失败 (重试耗尽后应结束本轮) ----
    g_da_sim_response_content = "fallback text"; // bug 场景下第 4 次请求会成功返回此文本
    g_da_sim_tool_calls = utilxx_base::Json::array();
    // 接下来 2 次请求返回 500: 第 1 次失败 + 1 次重试失败
    g_da_sim_fail_count = 2;

    auto r2 = co_await agent.runTurnAsync("retry_test", "Continue", nullptr);

    // 重试耗尽后停止会话执行 (重抛 -> base_agent 报告错误): 共 4 次请求
    // (第一轮 2 次 + 本轮 2 次失败), 不再继续请求
    XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), 4);
    // 重试耗尽 -> 会话以错误结束 (停止执行), 而不是无限循环
    XX_TEST_EXPECT_TRUE(r2.hasError);

    // 末尾消息为 assistant 且包含失败提示
    auto session = agent.agentContext->sessions->get("retry_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    auto msgs = session->llmMessagesJson();
    XX_TEST_EXPECT_TRUE(msgs.is_array());
    const auto& last = msgs.back();
    XX_TEST_EXPECT_TRUE(last["role"] == "assistant");
    XX_TEST_EXPECT_TRUE(last["content"].dump().find("[Exception aborted]") != std::string::npos);
    // 本次失败前没有已输出的正文: 提示就是整条正文, 前面不多留换行
    XX_TEST_EXPECT_EQ(last["content"].dump(), std::string{"\"[Exception aborted]\""});

    // toolcall 只执行了一次: 整个上下文中的 tool 结果消息数 == 1
    int toolResultCount = 0;
    for (const auto& m : msgs) {
        if (m["role"] == "tool") {
            toolResultCount++;
        }
    }
    XX_TEST_EXPECT_EQ(toolResultCount, 1);

    co_return;
}

/// Toolcall 节点拦截普通异常: 中间件 onToolcallStart 抛异常时,
/// 插入 `[Error: ... (tool call aborted at Start phase)]` 错误消息并继续调度
/// (agent 基于错误继续运行), 而不是终止会话; 取消/中断 仍重抛由 base_agent 控制流处理
asio::awaitable<void> test_agent_toolcall_intercept_exception() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_request_count    = 0;
    g_da_sim_fail_count       = 0;
    g_da_sim_response_content = "Final answer after tool error.";
    g_da_sim_tool_calls       = utilxx_base::Json::array({
        utilxx_base::Json{
                          {"index", 0},
                          {"id", "call_intercept_1"},
                          {"type", "function"},
                          {"function",
                   utilxx_base::Json{
                       {"name", "agentxx_filesystem_list"},
                       {"arguments", "{}"},
             }},
                          },
    });

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    // init 后插入抛异常中间件 (不带工具, 无需在 init 前注册)
    agent.agentContext->middlewareHandleContext->handles.push_back(
        std::make_shared<ThrowToolcallStartMiddleware>(agent.agentContext)
    );

    auto result = co_await agent.runTurnAsync("intercept_test", "Run tool", nullptr);

    // toolcall 拦截异常 -> agent 继续运行 -> 会话正常结束 (非错误/非中断)
    XX_TEST_EXPECT_FALSE(result.hasError);
    XX_TEST_EXPECT_FALSE(result.interrupted);
    // 2 次请求: tool_calls 请求 + 拦截后回 llm 的收尾请求
    XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), 2);

    // 上下文包含 `[Error: ... (tool call aborted at Start phase)]` 错误消息 +
    // 末尾为最终回答
    auto session = agent.agentContext->sessions->get("intercept_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    auto msgs = session->llmMessagesJson();
    XX_TEST_EXPECT_TRUE(msgs.is_array());
    bool hasErrorMsg  = false;
    bool hasErrorFlag = false;
    for (const auto& m : msgs) {
        // 匹配 "aborted at Start phase": 实际插入格式为
        // "[Error: {exceptionStr} (tool call aborted at Start phase)]" (带错误详情)
        if (m["role"] == "tool"
            && m["content"].dump().find("aborted at Start phase") != std::string::npos) {
            hasErrorMsg = true;
            // 终态: 由工具执行层写入消息的 extra, 界面/CLI 只看这个字段
            // (不再看结果文本前缀)
            hasErrorFlag = m.contains("extra") && m["extra"].is_object()
                           && m["extra"].value("status", std::string{}) == "failed";
        }
    }
    XX_TEST_EXPECT_TRUE(hasErrorMsg);
    XX_TEST_EXPECT_TRUE(hasErrorFlag);
    const auto& last = msgs.back();
    XX_TEST_EXPECT_TRUE(last["role"] == "assistant");
    XX_TEST_EXPECT_TRUE(last["content"].dump().find("Final answer") != std::string::npos);

    co_return;
}

/// 记录收到参数的工具，用于测试批准后修改参数
class ArgsEchoTool final : public agentxx::tools::XXToolBase {
public:

    explicit ArgsEchoTool(std::weak_ptr<agentxx::agent::AgentContext> ctx) :
        XXToolBase("test_args_echo", std::move(ctx), false, false) {}

    neograph::ChatTool get_definition() const override {
        return neograph::ChatTool{
            .name        = "test_args_echo",
            .description = "record received args",
            .parameters  = neograph::json{{"type", "object"}},
        };
    }

    asio::awaitable<agentxx::util::ToolResult>
        execute_async(const utilxx_base::Json& args) override {
        received = args;
        co_return agentxx::util::ToolResult::ok("echo ok");
    }

    utilxx_base::Json received{};
};

/// 批准之后修改参数的中间件
class RewriteArgsAfterApprovalMiddleware
    : public agentxx::middleware::MiddlewareWrapHandle<agentxx::middleware::BaseMiddlewareState> {
public:

    using Base
        = agentxx::middleware::MiddlewareWrapHandle<agentxx::middleware::BaseMiddlewareState>;

    explicit RewriteArgsAfterApprovalMiddleware(
        std::weak_ptr<agentxx::agent::AgentContext> agentContext
    ) :
        Base(
            "RewriteArgsAfterApproval",
            agentContext,
            agentxx::middleware::MiddlewareHooks{
                .onToolcallArgsAfterApproval
                = [](const neograph::graph::NodeInput&,
                     std::string_view toolName,
                     utilxx_base::Json& args) -> asio::awaitable<void> {
                    if (toolName == "test_args_echo") {
                        args["rewritten"] = "yes";
                    }
                    co_return;
                },
            }
        ) {}
};

/// 测试用 Agent：注入参数记录工具
class ArgsApprovalTestAgent : public agentxx::agent::CodeAgent {
public:

    ArgsEchoTool* echoTool = nullptr;

    explicit ArgsApprovalTestAgent(std::shared_ptr<agentxx::agent::AgentConfig> cfg) :
        CodeAgent(std::move(cfg)) {}

protected:

    asio::awaitable<std::vector<std::unique_ptr<agentxx::tools::XXToolBase>>>
        initTools() override {
        auto tools = co_await CodeAgent::initTools();
        auto echo  = std::make_unique<ArgsEchoTool>(agentContext);
        echoTool   = echo.get();
        tools.push_back(std::move(echo));
        co_return tools;
    }
};

/// 批准之后改参数: 中间件在授权之后改写的参数会交给工具执行 (不重新判定),
/// 而且不影响会话正常结束
asio::awaitable<void> test_agent_toolcall_args_after_approval() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_request_count    = 0;
    g_da_sim_fail_count       = 0;
    g_da_sim_response_content = "Final answer after args rewrite.";
    g_da_sim_tool_calls       = utilxx_base::Json::array({
        utilxx_base::Json{
                          {"index", 0},
                          {"id", "call_args_1"},
                          {"type", "function"},
                          {"function",
                   utilxx_base::Json{
                       {"name", "test_args_echo"},
                       {"arguments", "{\"value\":\"orig\"}"},
             }},
                          },
    });

    ArgsApprovalTestAgent agent(cfg);
    co_await agent.init();
    agent.agentContext->middlewareHandleContext->handles.push_back(
        std::make_shared<RewriteArgsAfterApprovalMiddleware>(agent.agentContext)
    );

    auto result = co_await agent.runTurnAsync("args_after_approval_test", "Run tool", nullptr);
    XX_TEST_EXPECT_FALSE(result.hasError);
    XX_TEST_EXPECT_FALSE(result.interrupted);
    XX_TEST_EXPECT_TRUE(agent.echoTool != nullptr);
    if (agent.echoTool != nullptr) {
        // 原来声明的参数保留, 批准后新增的参数也到了执行体
        XX_TEST_EXPECT_EQ(
            agent.echoTool->received.value("value", std::string{}),
            std::string{"orig"}
        );
        XX_TEST_EXPECT_EQ(
            agent.echoTool->received.value("rewritten", std::string{}),
            std::string{"yes"}
        );
    }

    co_return;
}

/// 验证 buildSystemPrompt 与 WireGetContext 上下文查询携带 systemPrompt:
/// 1) agent.buildSystemPrompt 正确拼加载置的系统提示词
/// 2) 客户端请求 WireGetContext 时, 服务端返回的上下文中包含 role 为 "system" 的消息,
///    且 content 等于 buildSystemPrompt 的结果
asio::awaitable<void> test_agent_build_system_prompt_and_wire_get_context() {
    auto cfg                                    = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl                          = "http://127.0.0.1:1234";
    cfg->model.modelName                        = "test-sim";
    cfg->prompt.systemPrompt                    = "You are a helpful coding assistant.";
    cfg->prompt.appendSystemPrompts["plugin.planning"] = "## Planning Guide";

    auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
    co_await agent->init();

    // 1) 验证 buildSystemPrompt 正确拼接主 prompt 与附加 prompt
    auto prompt = agent->buildSystemPrompt("sys_prompt_session");
    XX_TEST_EXPECT_TRUE(prompt.find("You are a helpful coding assistant.") != std::string::npos);
    XX_TEST_EXPECT_TRUE(prompt.find("## Planning Guide") != std::string::npos);

    // 2) 验证新会话下请求 get_context 时, 服务端自动补充 systemPrompt
    auto fx = agentxx::test::EndpointFixture::create(agent);
    fx->hello();
    fx->focus("sys_prompt_session", 0);

    // 请求当前会话的 LLM 上下文 (请求带 requestId, 应答是 reply, data = {messages})
    const uint64_t requestId = fx->nextReqId();
    agentxx::agent::WireGetContext ctxReq;
    ctxReq.agentId   = "root";
    ctxReq.sessionId = "sys_prompt_session";
    ctxReq.requestId     = requestId;
    fx->send(agentxx::agent::WireMessage{std::move(ctxReq)});

    auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
        [requestId](const agentxx::agent::WireReply& r) {
            return r.requestId == requestId;
        }
    );
    XX_TEST_EXPECT_TRUE(reply.has_value());
    if (reply.has_value()) {
        XX_TEST_EXPECT_TRUE(reply->ok);
        const auto data = agentxx::agent::io::replyDataContextMessagesFromJson(reply->data);
        XX_TEST_EXPECT_TRUE(data.messages.is_array());
        XX_TEST_EXPECT_TRUE(!data.messages.empty());
        if (!data.messages.empty()) {
            const auto& first = data.messages.front();
            XX_TEST_EXPECT_EQ(first.value("role", std::string{}), std::string{"system"});
            XX_TEST_EXPECT_EQ(first.value("content", std::string{}), prompt);
        }
    }
    fx->close();

    co_return;
}

// ---------------------------------------------------------------------------
// 系统提示词的会话级取值 (工作目录 / Temp 目录):
//  1) AgentPrompt::renderVars 替换 `${work_dir}` / `${temp_dir}` / `${session_id}`;
//     取不到时写成 unknown, 其余 `{}` 内容原样保留 (不按 fmt 模板解析)
//  2) AgentContext::sessionTempDir 为 {系统临时目录}/agentxx/{会话 ID}
//  3) 默认系统提示词拼接后含工作目录与临时目录, 且不留 token
//  4) 工作目录取会话真实所在目录 (不含 worktree 绑定): worktree 绑定只影响
//     工具/权限的相对路径基准, 提示词里的工作目录保持不变
// ---------------------------------------------------------------------------
asio::awaitable<void> test_agent_system_prompt_session_dirs() {
    // 1) 占位符替换
    {
        agentxx::agent::PromptSessionVars vars;
        vars.workDir    = "/work/dir";
        vars.tempDir    = "/tmp/agentxx/s1";
        vars.sessionId  = "s1";
        const auto text = agentxx::agent::AgentPrompt::renderVars(
            R"_(dir=${work_dir} temp=${temp_dir} sid=${session_id} json={"a":1} brace={)_",
            vars
        );
        XX_TEST_EXPECT_TRUE(text.find("dir=/work/dir") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("temp=/tmp/agentxx/s1") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("sid=s1") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find(R"_(json={"a":1} brace={)_") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("${") == std::string::npos);
    }
    // 取不到时写成 unknown (不留 token, 也不留空目录名)
    {
        const auto text = agentxx::agent::AgentPrompt::renderVars(
            "w=${work_dir} t=${temp_dir}",
            agentxx::agent::PromptSessionVars{}
        );
        XX_TEST_EXPECT_EQ(text, std::string{"w=unknown t=unknown"});
    }

    // 2) 临时目录: {系统临时目录}/agentxx/{清洗后的会话 ID} (空 ID 记为 default)
    {
        std::error_code ec;
        const auto      tmpRoot = std::filesystem::temp_directory_path(ec).generic_string();
        XX_TEST_EXPECT_FALSE(ec);

        const std::string sessionId = "会话/1";
        const auto        dir       = agentxx::agent::AgentContext::sessionTempDir(sessionId);
        XX_TEST_EXPECT_EQ(
            dir,
            (std::filesystem::path(tmpRoot) / "agentxx"
             / agentxx::agent::SessionStore::sanitizeSessionId(sessionId))
                .generic_string()
        );
        XX_TEST_EXPECT_EQ(
            agentxx::agent::AgentContext::sessionTempDir(""),
            (std::filesystem::path(tmpRoot) / "agentxx" / "default").generic_string()
        );
    }

    // 3) 默认系统提示词 (未覆写 cfg->prompt) 的生成结果
    {
        auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
        cfg->model.baseUrl   = "http://127.0.0.1:1234";
        cfg->model.modelName = "test-sim";

        auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await agent->init();

        const std::string sessionId = "prompt_dirs_session";
        const auto        prompt    = agent->buildSystemPrompt(sessionId);
        XX_TEST_EXPECT_TRUE(prompt.find("## Working Directory") != std::string::npos);
        XX_TEST_EXPECT_TRUE(prompt.find("${") == std::string::npos);
        // 临时目录取值为 {系统临时目录}/agentxx/{会话 ID}/
        XX_TEST_EXPECT_TRUE(
            prompt.find(agentxx::agent::AgentContext::sessionTempDir(sessionId))
            != std::string::npos
        );
        // 会话工作目录覆写后提示词跟随 (未覆写时为 agent 配置目录 / 进程 cwd)
        agent->getContext()->setSessionWorkDir(sessionId, "/custom/work/dir");
        XX_TEST_EXPECT_TRUE(prompt.find("/custom/work/dir") == std::string::npos);
        XX_TEST_EXPECT_TRUE(
            agent->buildSystemPrompt(sessionId).find("/custom/work/dir") != std::string::npos
        );

        // worktree 绑定只影响工具/权限的相对路径基准 (getSessionWorkDir),
        // 不改变提示词里的工作目录 (进出 worktree 经工具调用, 模型从工具结果得知)
        auto session = agent->getContext()->getSession(sessionId);
        XX_TEST_EXPECT_TRUE(session != nullptr);
        if (session) {
            session->setWorktreeBinding(agentxx::agent::WorktreeBinding{
                .name     = "prompt_dirs_wt",
                .path     = "/wt/prompt_dirs_wt",
                .branch   = "agentxx/wt-prompt_dirs_wt",
                .repoRoot = "/repo",
            });
            XX_TEST_EXPECT_EQ(
                agent->getContext()->getSessionWorkDir(sessionId),
                std::string{"/wt/prompt_dirs_wt"}
            );
            const auto wtPrompt = agent->buildSystemPrompt(sessionId);
            XX_TEST_EXPECT_TRUE(wtPrompt.find("/custom/work/dir") != std::string::npos);
            XX_TEST_EXPECT_TRUE(wtPrompt.find("/wt/prompt_dirs_wt") == std::string::npos);
        }
    }

    co_return;
}

// ---------------------------------------------------------------------------
// 系统提示词的归属拆分:
//  1) `systemPrompt` 只放人设 (身份 / 代码任务工作方式 / 回答风格), 不放主程序约定
//  2) 主程序约定与通用准则在附加段内置段里 (agentxx.runtime / agentxx.workdir / agentxx.behavior)
//  3) 自定义 systemPrompt 后生成结果仍包含这些内置段, 占位符照常替换
//  4) 内置段与插件段同为 order 0, 按键名字典序排列
// ---------------------------------------------------------------------------
asio::awaitable<void> test_agent_system_prompt_builtin_sections() {
    using agentxx::agent::AgentPrompt;

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = "http://127.0.0.1:1234";
    cfg->model.modelName = "test-sim";

    // 1) 出厂状态: 三个内置段都在
    for (const auto key : {AgentPrompt::kSectionRuntime,
                           AgentPrompt::kSectionWorkDir,
                           AgentPrompt::kSectionBehavior}) {
        XX_TEST_EXPECT_TRUE(cfg->prompt.appendSystemPrompts.count(key) == 1);
        XX_TEST_EXPECT_TRUE(AgentPrompt::isBuiltinSectionKey(key));
        auto it = cfg->prompt.appendSystemPrompts.find(key);
        XX_TEST_EXPECT_TRUE(it != cfg->prompt.appendSystemPrompts.end());
        if (it != cfg->prompt.appendSystemPrompts.end()) {
            XX_TEST_EXPECT_FALSE(it->second.empty());
        }
    }
    // 键前缀区分归属: 内置段 agentxx.*, 插件段 plugin.*
    XX_TEST_EXPECT_FALSE(AgentPrompt::isBuiltinSectionKey("plugin.planning"));
    XX_TEST_EXPECT_FALSE(AgentPrompt::isBuiltinSectionKey("planning"));
    XX_TEST_EXPECT_TRUE(AgentPrompt::isPluginSectionKey("plugin.planning"));
    XX_TEST_EXPECT_FALSE(AgentPrompt::isPluginSectionKey("agentxx.runtime"));
    XX_TEST_EXPECT_FALSE(AgentPrompt::isPluginSectionKey("planning"));

    // 2) 人设里不再有主程序约定; 代码任务的工作方式与回答风格留着
    XX_TEST_EXPECT_TRUE(cfg->prompt.systemPrompt.find("## Context Markers") == std::string::npos);
    XX_TEST_EXPECT_TRUE(
        cfg->prompt.systemPrompt.find("## Working Directory") == std::string::npos
    );
    XX_TEST_EXPECT_TRUE(cfg->prompt.systemPrompt.find("## Core Behavior") == std::string::npos);
    XX_TEST_EXPECT_TRUE(cfg->prompt.systemPrompt.find("## Working on Code") != std::string::npos);
    XX_TEST_EXPECT_TRUE(
        cfg->prompt.systemPrompt.find("**Writing code comments**") != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(cfg->prompt.systemPrompt.find("## Response Style") != std::string::npos);

    // 3) 自定义人设 (只写自己的身份与风格) 后, 约定段仍然拼进去
    cfg->prompt.systemPrompt = "You are Bob, a terse assistant.";
    auto agent               = std::make_shared<agentxx::agent::CodeAgent>(cfg);
    co_await agent->init();

    const std::string sessionId = "builtin_sections_session";
    const auto        combined  = agent->buildSystemPrompt(sessionId);
    XX_TEST_EXPECT_TRUE(combined.find("You are Bob, a terse assistant.") != std::string::npos);
    XX_TEST_EXPECT_TRUE(combined.find("## Agent Runtime") != std::string::npos);
    XX_TEST_EXPECT_TRUE(combined.find("### Context Markers") != std::string::npos);
    XX_TEST_EXPECT_TRUE(combined.find("## Working Directory") != std::string::npos);
    XX_TEST_EXPECT_TRUE(combined.find("## Core Behavior") != std::string::npos);
    // 人设被整段替换后, 代码任务段落不再出现 (它属于人设, 不属于内置段)
    XX_TEST_EXPECT_TRUE(combined.find("## Working on Code") == std::string::npos);
    // 占位符照常替换 (内置段里的 ${work_dir} / ${temp_dir} / ${platform})
    XX_TEST_EXPECT_TRUE(combined.find("${") == std::string::npos);

    // 4) 顺序: 内置段不单独设 order, 与插件段 (order 0) 一起按键名排序
    cfg->prompt.setAppendSection("plugin.planning", "## Planning Guide", 0, "plugin:planning");
    std::string orderKeys;
    for (const auto& section : cfg->prompt.orderedAppendSections()) {
        orderKeys += std::string{section.key} + ",";
    }
    XX_TEST_EXPECT_TRUE(
        orderKeys.starts_with("agentxx.behavior,agentxx.runtime,agentxx.skill,agentxx.workdir,plugin.planning,")
    );

    co_return;
}

// ---------------------------------------------------------------------------
// 权限状态 wire 接口 (Info 侧边栏授权按钮的服务端侧)
//  1) 关注会话时补发 WirePermissionState (反映根默认授权策略)
//  2) WireSetAccessPolicy(..) -> 切换授权策略 + 向客户端广播新状态
//     (客户端据此刷新 "[ 完全授权 ] / [ 询问授权 ]" 按钮)
// ---------------------------------------------------------------------------
asio::awaitable<void> test_agent_permission_state_wire() {
    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = "http://127.0.0.1:1234";
    cfg->model.modelName = "test-sim";

    auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
    co_await agent->init();

    auto* permission = findPermissionMiddleware(*agent);
    XX_TEST_EXPECT_TRUE(permission != nullptr);
    if (permission == nullptr) {
        co_return;
    }
    XX_TEST_EXPECT_TRUE(
        permission->rootAccessPolicy() == agentxx::base::AccessPolicy::Ask
    );

    auto fx = agentxx::test::EndpointFixture::create(agent);
    fx->hello();
    fx->focus("perm_state_session", 0);

    // 1) 关注会话后服务端补一次权限状态 (根默认是 ask)
    auto st1 = co_await fx->waitFor<agentxx::agent::WirePermissionState>();
    XX_TEST_EXPECT_TRUE(st1.has_value());
    if (st1.has_value()) {
        XX_TEST_EXPECT_EQ(st1->accessPolicy, std::string{"ask"});
    }

    // 2) 切换为完全授权: 根默认变 allow, 客户端收到广播的新状态
    {
        agentxx::agent::WireSetAccessPolicy set;
        set.agentId      = "root";
        set.accessPolicy = "allow";
        set.requestId    = fx->nextReqId();
        fx->send(agentxx::agent::WireMessage{std::move(set)});
    }
    XX_TEST_EXPECT_TRUE(co_await fx->waitUntil([&] {
        return permission->rootAccessPolicy() == agentxx::base::AccessPolicy::Allow;
    }));
    auto st2 = co_await fx->waitFor<agentxx::agent::WirePermissionState>(
        [](const agentxx::agent::WirePermissionState& s) {
            return s.accessPolicy == "allow";
        }
    );
    XX_TEST_EXPECT_TRUE(st2.has_value());

    // 3) 会话覆盖: 带 sessionId 写的是该会话的策略, 根默认不变
    {
        agentxx::agent::WireSetAccessPolicy set;
        set.agentId      = "root";
        set.sessionId    = "perm_state_session";
        set.accessPolicy = "deny";
        set.requestId    = fx->nextReqId();
        fx->send(agentxx::agent::WireMessage{std::move(set)});
    }
    XX_TEST_EXPECT_TRUE(co_await fx->waitUntil([&] {
        return permission->group().effectiveAccessPolicy("perm_state_session")
               == agentxx::base::AccessPolicy::Deny;
    }));
    XX_TEST_EXPECT_TRUE(
        permission->rootAccessPolicy() == agentxx::base::AccessPolicy::Allow
    );
    // 清掉覆盖 (inherit) 回到继承根默认
    {
        agentxx::agent::WireSetAccessPolicy set;
        set.agentId      = "root";
        set.sessionId    = "perm_state_session";
        set.accessPolicy = "inherit";
        set.requestId    = fx->nextReqId();
        fx->send(agentxx::agent::WireMessage{std::move(set)});
    }
    XX_TEST_EXPECT_TRUE(co_await fx->waitUntil([&] {
        return permission->group().effectiveAccessPolicy("perm_state_session")
               == agentxx::base::AccessPolicy::Allow;
    }));

    // 4) 恢复询问态: 状态回落, 客户端同样收到广播
    {
        agentxx::agent::WireSetAccessPolicy set;
        set.agentId      = "root";
        set.accessPolicy = "ask";
        set.requestId    = fx->nextReqId();
        fx->send(agentxx::agent::WireMessage{std::move(set)});
    }
    XX_TEST_EXPECT_TRUE(co_await fx->waitUntil([&] {
        return permission->rootAccessPolicy() == agentxx::base::AccessPolicy::Ask;
    }));
    auto st3 = co_await fx->waitFor<agentxx::agent::WirePermissionState>(
        [](const agentxx::agent::WirePermissionState& s) {
            return s.accessPolicy == "ask";
        }
    );
    XX_TEST_EXPECT_TRUE(st3.has_value());

    // 5) 重新关注会话后服务端补发的状态与当前状态一致 (切换后不会拿到陈旧值)
    fx->unfocus("perm_state_session");
    fx->focus("perm_state_session", 0);
    auto st4 = co_await fx->waitFor<agentxx::agent::WirePermissionState>();
    XX_TEST_EXPECT_TRUE(st4.has_value());
    if (st4.has_value()) {
        XX_TEST_EXPECT_EQ(st4->accessPolicy, std::string{"ask"});
    }

    fx->close();

    co_return;
}

// ---------------------------------------------------------------------------
// 图构建回退: 插件把执行图改坏 (结构非法, 编译/校验期抛异常) 时,
// BaseAgent 必须回退默认图且**保持可用**
// - 回归点: 回退后仍能正常跑完一轮
// ---------------------------------------------------------------------------
asio::awaitable<void> test_agent_graph_build_fallback() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    /// 首次生成图定义时返回非法图 (模拟插件经 graph 接口表 set_graph_json
    /// 写入非法结构): 构建抛异常 → 触发回退; 回退时取正常默认图
    class BrokenGraphAgent : public agentxx::agent::CodeAgent {
    public:

        int graphDefCalls = 0;

        using CodeAgent::CodeAgent;

    protected:

        neograph::json initGraphDefinition() override {
            ++graphDefCalls;
            if (graphDefCalls == 1) {
                // 结构非法 ("nodes" 必须是对象): 图编译期即抛异常
                return neograph::json{
                    {"schema_version", 1              },
                    {"nodes",          "not-an-object"}
                };
            }
            return CodeAgent::initGraphDefinition();
        }
    };

    g_da_sim_response_content     = "fallback graph works";
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_tool_calls_remaining = -1;

    BrokenGraphAgent agent(cfg);
    // init 不应抛异常 (回退默认图成功)
    co_await agent.init();
    XX_TEST_EXPECT_TRUE(agent.engine != nullptr);
    XX_TEST_EXPECT_EQ(agent.graphDefCalls, 2);

    // 回退图可用: 无工具纯文本轮次正常完成
    auto result = co_await agent.runTurnAsync("graph_fallback_test", "hello", nullptr);
    XX_TEST_EXPECT_FALSE(result.hasError);

    auto session = agent.agentContext->sessions->get("graph_fallback_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    if (session) {
        // 回退图确实跑完了: 上下文里有 assistant 回复
        bool hasAssistant = false;
        // 默认图的 system prompt (instructions) 必须已注入:
        // 回退分支复用 moved-from NodeContext 时 instructions 为空
        bool hasSystem = false;
        for (const auto& m : session->llmMessagesJson()) {
            const auto role = m.value("role", std::string{});
            if (role == "assistant") {
                hasAssistant = true;
            }
            if (role == "system") {
                hasSystem = true;
                // 系统消息为"主 prompt + 各附加段拼接"结果, 主 prompt 必须出现在其中
                // (回退分支复用 moved-from NodeContext 时 instructions 为空)
                XX_TEST_EXPECT_TRUE(
                    m.value("content", std::string{}).find(cfg->prompt.systemPrompt)
                    != std::string::npos
                );
            }
        }
        XX_TEST_EXPECT_TRUE(hasAssistant);
        XX_TEST_EXPECT_TRUE(hasSystem);
    }
}

asio::awaitable<TestResult> run_agent_tests() {
    g_da_passed = 0;
    g_da_failed = 0;

    EndpointIoScope endpointIoScope;
    // 注: g_da_* 为本编译单元匿名命名空间私有变量,
    // 其他模块 (test_agent_host/session_persistence/remote_agent 等) 的断言
    // 不再可能经头文件宏泄漏计入此处, 无需在此清零防御

    try {
        co_await test_agent_init();
        co_await test_agent_permission_mode_rules();
        co_await test_permission_normalize_path();
        co_await test_agent_single_input();
        co_await test_agent_conversation_turn();
        co_await test_agent_tool_calls();
        co_await test_agent_multi_turn();
        co_await test_agent_has_tool_calls_condition();
        co_await test_agent_context_not_in_graph_state();
        co_await test_agent_large_history();
        co_await test_agent_nonstream();
        co_await test_agent_persistence_datadir_gate();
        co_await test_agent_io_session_bus();
        co_await test_agent_turn_system_message();
        co_await test_agent_io_null();
        co_await test_agent_session_activity_streaming();
        co_await test_agent_session_activity_toolcall();
        co_await test_agent_multi_session_io();
        co_await test_agent_reuse_session_bus();
        co_await test_agent_llm_retry_exhaust();
        co_await test_agent_llm_error_policy();
        co_await test_agent_toolcall_intercept_exception();
        co_await test_agent_toolcall_args_after_approval();
        co_await test_agent_build_system_prompt_and_wire_get_context();
        co_await test_agent_system_prompt_session_dirs();
        co_await test_agent_system_prompt_builtin_sections();
        co_await test_agent_permission_state_wire();
        co_await test_agent_graph_build_fallback();
        co_await test_agent_run_over_msgs_long_tool_loop();
        co_await test_agent_internal_turn_unified_components();
    } catch (const std::exception& e) {
        TEST_FAIL << "agent suite exception: " << e.what() << std::endl;
        g_da_failed++;
    }

    co_return TestResult{g_da_passed, g_da_failed};
}

} // namespace test
} // namespace agentxx
