/// test_permission —— 权限判定理由与执行前目标复验
///
/// 覆盖:
/// - 判定理由 (PermissionReason): 同一套判定规则下每个分支都给出理由 ——
///   未解析的目标、工作区隔离写拒绝、配置显式拒绝(优先于完全授权)、完全授权、
///   命中规则、未命中规则按模式默认动作决定; 理由文本与命中规则/目标一并给出
/// - 执行前目标复验: 判定阶段记录"已批准目标", 执行前用当前参数按同一套规则
///   复验 —— 参数被改写时拒绝执行; 未声明权限的工具无约束
/// - 判定规则正确性 (收窄用例集): 配置拒绝优先于完全授权、工作区隔离写拒绝
///   优先于白名单、未声明权限的工具直接放行
#include "agentxx-test/core/test_permission.h"

#include "agentxx/agent/context.h"
#include "agentxx/feature/points.h"
#include "agentxx/feature/points_interrupt.h"
#include "agentxx/feature/registry.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/permission.h"
#include "asio/io_context.hpp"
#include "asio/this_coro.hpp"
#include "utilxx_base/json.h"
#include <memory>
#include <string>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_perm_passed = 0;
int g_perm_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_perm_passed
#define XX_TEST_FAILED g_perm_failed

namespace agentxx {
namespace test {

using namespace agentxx::middleware;

namespace {

/// 造一个只含权限中间件所需字段的 AgentContext (无需会话/插件)
std::shared_ptr<agentxx::agent::AgentContext> makePermContext() {
    auto ctx                     = std::make_shared<agentxx::agent::AgentContext>();
    ctx->agentConfig             = std::make_shared<agentxx::agent::AgentConfig>();
    ctx->middlewareHandleContext = std::make_shared<agentxx::middleware::MiddlewareContext>();
    return ctx;
}

/// 声明一个"路径目标 + 读作用域"的测试工具权限
void declareReadTool(
    const std::shared_ptr<PermissionMiddlewareHandle>& perm,
    std::string_view                                   toolName
) {
    ToolPermissionSpec spec;
    spec.scope      = PermissionMiddlewareHandle::FilesystemPermissionREAD;
    spec.targetKind = ToolPermissionTargetKind::Path;
    spec.targetArgs = {"path"};
    spec.category   = "read";
    perm->registerToolPermission(toolName, std::move(spec));
}

} // namespace

asio::awaitable<TestResult> run_permission_tests() {
    g_perm_passed = 0;
    g_perm_failed = 0;

    auto ctx  = makePermContext();
    auto perm = std::make_shared<PermissionMiddlewareHandle>(ctx);

    const auto readScope  = PermissionMiddlewareHandle::FilesystemPermissionREAD;
    const auto writeScope = PermissionMiddlewareHandle::FilesystemPermissionWRITE;

    // 规范化基准 (工作目录): 用会话工作目录下的路径做判定
    const auto baseDir     = perm->normalizePermissionPath("./perm_test_base/", "");
    const auto allowedFile = perm->normalizePermissionPath("./perm_test_base/allowed.txt", "");
    const auto deniedFile  = perm->normalizePermissionPath("./perm_test_base/secret.txt", "");
    const auto otherFile   = perm->normalizePermissionPath("./perm_test_other/file.txt", "");
    const auto worktreeDir = perm->normalizePermissionPath("./perm_test_base/.wt/", "");
    XX_TEST_EXPECT_FALSE(baseDir.empty());

    // ---------------- 未解析的目标 ----------------

    {
        const auto d = perm->explainTarget("", readScope, "");
        XX_TEST_EXPECT_TRUE(d.decision == PathDecision::Ask);
        XX_TEST_EXPECT_TRUE(d.reason == PermissionReason::Unresolved);
        XX_TEST_EXPECT_TRUE(d.describe().find("could not be resolved") != std::string::npos);
    }

    // ---------------- 未命中规则 → 按模式默认动作决定 ----------------

    {
        perm->group().noRuleOperator = PermissionOperator::ALLOW;
        auto d               = perm->explainTarget(otherFile, readScope, "");
        XX_TEST_EXPECT_TRUE(d.decision == PathDecision::Allow);
        XX_TEST_EXPECT_TRUE(d.reason == PermissionReason::NoRuleDefault);
        XX_TEST_EXPECT_TRUE(d.rule.empty());

        perm->group().noRuleOperator = PermissionOperator::INTERRUPT;
        d                    = perm->explainTarget(otherFile, readScope, "");
        XX_TEST_EXPECT_TRUE(d.decision == PathDecision::Ask);
        XX_TEST_EXPECT_TRUE(d.reason == PermissionReason::NoRuleDefault);

        perm->group().noRuleOperator = PermissionOperator::DENY;
        d                    = perm->explainTarget(otherFile, readScope, "");
        XX_TEST_EXPECT_TRUE(d.decision == PathDecision::Deny);
        XX_TEST_EXPECT_TRUE(d.reason == PermissionReason::NoRuleDefault);
        perm->group().noRuleOperator = PermissionOperator::ALLOW;
    }

    // ---------------- 命中规则 (允许 / 拒绝 / 询问) ----------------

    {
        perm->setFilesystemPermission(allowedFile, PermissionOperator::ALLOW, readScope);
        const auto d = perm->explainTarget(allowedFile, readScope, "");
        XX_TEST_EXPECT_TRUE(d.decision == PathDecision::Allow);
        XX_TEST_EXPECT_TRUE(d.reason == PermissionReason::Rule);
        XX_TEST_EXPECT_FALSE(d.rule.empty());
        XX_TEST_EXPECT_EQ(d.target, allowedFile);
        XX_TEST_EXPECT_TRUE(
            d.describe().find("matched a registered permission rule") != std::string::npos
        );
    }
    {
        perm->setFilesystemPermission(deniedFile, PermissionOperator::DENY, readScope);
        const auto d = perm->explainTarget(deniedFile, readScope, "");
        XX_TEST_EXPECT_TRUE(d.decision == PathDecision::Deny);
        XX_TEST_EXPECT_TRUE(d.reason == PermissionReason::Rule);

        perm->setFilesystemPermission(otherFile, PermissionOperator::INTERRUPT, readScope);
        const auto ask = perm->explainTarget(otherFile, readScope, "");
        XX_TEST_EXPECT_TRUE(ask.decision == PathDecision::Ask);
        XX_TEST_EXPECT_TRUE(ask.reason == PermissionReason::Rule);
    }

    // ---------------- 完全授权 ----------------

    {
        perm->setRootAccessPolicy(agentxx::base::AccessPolicy::Allow);
        const auto d = perm->explainTarget(otherFile, readScope, "");
        XX_TEST_EXPECT_TRUE(d.decision == PathDecision::Allow);
        XX_TEST_EXPECT_TRUE(d.reason == PermissionReason::AccessAllow);
        perm->setRootAccessPolicy(agentxx::base::AccessPolicy::Ask);
    }

    // ---------------- 配置显式拒绝优先于完全授权 ----------------

    {
        perm->addConfigDenyPath(deniedFile);
        perm->setRootAccessPolicy(agentxx::base::AccessPolicy::Allow);
        const auto d = perm->explainTarget(deniedFile, readScope, "");
        XX_TEST_EXPECT_TRUE(d.decision == PathDecision::Deny);
        XX_TEST_EXPECT_TRUE(d.reason == PermissionReason::ConfigDeny);
        XX_TEST_EXPECT_TRUE(d.describe().find("configuration deny") != std::string::npos);
        perm->setRootAccessPolicy(agentxx::base::AccessPolicy::Ask);
    }

    // ---------------- 工作区隔离写拒绝优先于白名单 ----------------

    {
        // worktree 子树内允许写, 主检出其余位置拒绝写 (读不受限)
        perm->setFilesystemPermission(baseDir, PermissionOperator::ALLOW, writeScope);
        SessionFsIsolation iso;
        iso.allowPath     = worktreeDir;
        iso.denyWritePath = baseDir;
        perm->setSessionIsolation("sess-wt", iso);

        const auto writeMain = perm->explainTarget(allowedFile, writeScope, "sess-wt");
        XX_TEST_EXPECT_TRUE(writeMain.decision == PathDecision::Deny);
        XX_TEST_EXPECT_TRUE(writeMain.reason == PermissionReason::WorktreeIsolation);

        const auto writeWt = perm->explainTarget(
            perm->normalizePermissionPath("./perm_test_base/.wt/a.txt", ""),
            writeScope,
            "sess-wt"
        );
        XX_TEST_EXPECT_TRUE(writeWt.decision == PathDecision::Allow);
        XX_TEST_EXPECT_TRUE(writeWt.reason == PermissionReason::Rule);

        // 读不受隔离约束 (同一路径读仍是白名单允许)
        const auto readMain = perm->explainTarget(allowedFile, readScope, "sess-wt");
        XX_TEST_EXPECT_TRUE(readMain.decision == PathDecision::Allow);

        perm->clearSessionIsolation("sess-wt");
        const auto writeAfterClear = perm->explainTarget(allowedFile, writeScope, "sess-wt");
        XX_TEST_EXPECT_TRUE(writeAfterClear.decision == PathDecision::Allow);
    }

    // ---------------- 判定与策略代次 ----------------

    {
        declareReadTool(perm, "perm_test_read");

        utilxx_base::Json args = utilxx_base::Json::object();
        args["sessionId"]      = "sess-reverify";
        args["tool_call_id"]   = "call-1";
        args["path"]           = "./perm_test_base/allowed.txt";

        const uint64_t genBefore = perm->policy().policy_generation();
        std::string    reason;
        const bool     allow = co_await perm->checkToolPermission("perm_test_read", args, &reason);
        XX_TEST_EXPECT_TRUE(allow);
        // 判定通过的检查本身不改规则，因此不推进策略代次
        XX_TEST_EXPECT_EQ(perm->policy().policy_generation(), genBefore);
        // 规则变更推进策略代次，旧代次上的判定按过期处理
        perm->setFilesystemPermission(
            "./perm_test_base/allowed.txt",
            PermissionOperator::ALLOW,
            readScope
        );
        XX_TEST_EXPECT_TRUE(perm->policy().policy_generation() > genBefore);

        // 未声明权限的工具: 直接放行 (收窄用例)
        utilxx_base::Json unknownArgs = utilxx_base::Json::object();
        unknownArgs["path"]           = "./perm_test_other/other.txt";
        std::string unknownReason;
        XX_TEST_EXPECT_TRUE(
            co_await perm->checkToolPermission("no_such_tool", unknownArgs, &unknownReason)
        );

        // 声明过权限但被规则拒绍的工具: 判定不成立
        utilxx_base::Json deniedArgs = utilxx_base::Json::object();
        deniedArgs["sessionId"]      = "sess-reverify";
        deniedArgs["tool_call_id"]   = "call-2";
        deniedArgs["path"]           = "./perm_test_base/secret.txt";
        std::string deniedReason;
        XX_TEST_EXPECT_FALSE(
            co_await perm->checkToolPermission("perm_test_read", deniedArgs, &deniedReason)
        );
        XX_TEST_EXPECT_FALSE(deniedReason.empty());

        // 批量路径查询 (check_paths 一致): 明确允许 / 明确拒绝 / 未获批准
        const std::vector<std::string> batch{
            "./perm_test_base/allowed.txt",
            "./perm_test_base/secret.txt",
            "./perm_test_other/file.txt",
        };
        const auto decisions = perm->decidePaths(batch, readScope, "sess-reverify");
        XX_TEST_EXPECT_EQ(decisions.size(), size_t{3});
        if (decisions.size() == 3) {
            XX_TEST_EXPECT_TRUE(decisions[0] == PathDecision::Allow);
            XX_TEST_EXPECT_TRUE(decisions[1] == PathDecision::Deny);
            XX_TEST_EXPECT_TRUE(decisions[2] == PathDecision::Ask);
        }
    }

    // ---------------- 授权策略: 会话覆盖与继承 ----------------

    {
        // 根默认是 ask; 给一个会话写覆盖后它生效, 清掉覆盖又回到继承
        auto& g = perm->group();
        XX_TEST_EXPECT_TRUE(g.rootAccessPolicy() == agentxx::base::AccessPolicy::Ask);
        XX_TEST_EXPECT_TRUE(
            g.effectiveAccessPolicy("sess-a") == agentxx::base::AccessPolicy::Ask
        );

        g.setSessionAccessPolicy("sess-a", agentxx::base::AccessPolicy::Deny);
        XX_TEST_EXPECT_TRUE(
            g.effectiveAccessPolicy("sess-a") == agentxx::base::AccessPolicy::Deny
        );
        // 其它会话不受影响
        XX_TEST_EXPECT_TRUE(
            g.effectiveAccessPolicy("sess-b") == agentxx::base::AccessPolicy::Ask
        );

        // 子会话没有自己的覆盖时沿创建者会话继承
        g.noteSessionCreator("sess-child", "sess-a");
        XX_TEST_EXPECT_TRUE(
            g.effectiveAccessPolicy("sess-child") == agentxx::base::AccessPolicy::Deny
        );
        // 孙会话继续往上找
        g.noteSessionCreator("sess-grand", "sess-child");
        XX_TEST_EXPECT_TRUE(
            g.effectiveAccessPolicy("sess-grand") == agentxx::base::AccessPolicy::Deny
        );
        // 子会话自己的覆盖盖住创建者
        g.setSessionAccessPolicy("sess-grand", agentxx::base::AccessPolicy::Allow);
        XX_TEST_EXPECT_TRUE(
            g.effectiveAccessPolicy("sess-grand") == agentxx::base::AccessPolicy::Allow
        );

        // 根默认一改, 没覆盖的会话立即跟着变
        g.setRootAccessPolicy(agentxx::base::AccessPolicy::Allow);
        XX_TEST_EXPECT_TRUE(
            g.effectiveAccessPolicy("sess-b") == agentxx::base::AccessPolicy::Allow
        );
        XX_TEST_EXPECT_TRUE(
            g.effectiveAccessPolicy("sess-a") == agentxx::base::AccessPolicy::Deny
        );
        g.setRootAccessPolicy(agentxx::base::AccessPolicy::Ask);

        // 清掉覆盖回到继承
        g.setSessionAccessPolicy("sess-a", std::nullopt);
        XX_TEST_EXPECT_TRUE(
            g.effectiveAccessPolicy("sess-a") == agentxx::base::AccessPolicy::Ask
        );
        XX_TEST_EXPECT_TRUE(
            g.effectiveAccessPolicy("sess-child") == agentxx::base::AccessPolicy::Ask
        );

        // 会话移除: 覆盖与创建者关系都清掉
        g.setSessionAccessPolicy("sess-grand", agentxx::base::AccessPolicy::Deny);
        g.forgetSession("sess-grand");
        XX_TEST_EXPECT_FALSE(g.sessionAccessPolicy("sess-grand").has_value());
        XX_TEST_EXPECT_TRUE(
            g.effectiveAccessPolicy("sess-grand") == agentxx::base::AccessPolicy::Ask
        );
    }

    // ---------------- 授权策略: deny 把需要询问的判成拒绝 ----------------

    {
        auto& g = perm->group();
        g.noRuleOperator = PermissionOperator::INTERRUPT;
        g.setSessionAccessPolicy("sess-deny", agentxx::base::AccessPolicy::Deny);

        // 需要询问 → 拒绝
        const auto needAsk = perm->explainTarget(otherFile, readScope, "sess-deny");
        XX_TEST_EXPECT_TRUE(needAsk.decision == PathDecision::Deny);
        XX_TEST_EXPECT_TRUE(needAsk.reason == PermissionReason::AccessDeny);
        XX_TEST_EXPECT_TRUE(
            needAsk.describe().find("access policy (deny)") != std::string::npos
        );
        // 批量路径查询同样按会话反映授权策略
        const std::vector<std::string> batch{otherFile};
        XX_TEST_EXPECT_TRUE(
            perm->decidePaths(batch, readScope, "sess-deny")[0] == PathDecision::Deny
        );
        XX_TEST_EXPECT_TRUE(
            perm->decidePaths(batch, readScope, "sess-ask")[0] == PathDecision::Ask
        );

        // 规则表里明确允许的仍然允许
        const auto allowed = perm->explainTarget(allowedFile, readScope, "sess-deny");
        XX_TEST_EXPECT_TRUE(allowed.decision == PathDecision::Allow);
        XX_TEST_EXPECT_TRUE(allowed.reason == PermissionReason::Rule);
        // 规则表里明确拒绝的仍然拒绝
        const auto ruleDenyFile = perm->normalizePermissionPath("./perm_test_base/rule_deny.txt", "");
        perm->setFilesystemPermission(ruleDenyFile, PermissionOperator::DENY, readScope);
        const auto denied = perm->explainTarget(ruleDenyFile, readScope, "sess-deny");
        XX_TEST_EXPECT_TRUE(denied.decision == PathDecision::Deny);
        XX_TEST_EXPECT_TRUE(denied.reason == PermissionReason::Rule);

        // 根默认切成 deny: 没有覆盖的会话一样按 deny 判
        g.setRootAccessPolicy(agentxx::base::AccessPolicy::Deny);
        const auto rootDeny = perm->explainTarget(otherFile, readScope, "sess-ask");
        XX_TEST_EXPECT_TRUE(rootDeny.decision == PathDecision::Deny);
        XX_TEST_EXPECT_TRUE(rootDeny.reason == PermissionReason::AccessDeny);
        g.setRootAccessPolicy(agentxx::base::AccessPolicy::Ask);
        g.setSessionAccessPolicy("sess-deny", std::nullopt);
    }

    // ---------------- 授权策略: allow 盖过规则表, 但不盖过配置拒绝与隔离 ----------------

    {
        auto& g = perm->group();
        g.setSessionAccessPolicy("sess-allow", agentxx::base::AccessPolicy::Allow);
        // 规则表里的拒绝规则在 allow 下不参与
        const auto ruleDenyFile = perm->normalizePermissionPath("./perm_test_base/rule_deny.txt", "");
        const auto ruleDenied   = perm->explainTarget(ruleDenyFile, readScope, "sess-allow");
        XX_TEST_EXPECT_TRUE(ruleDenied.decision == PathDecision::Allow);
        XX_TEST_EXPECT_TRUE(ruleDenied.reason == PermissionReason::AccessAllow);
        // 配置拒绝路径仍然拒绝 (前面的用例已经把它加进配置拒绝表)
        const auto configDenied = perm->explainTarget(deniedFile, readScope, "sess-allow");
        XX_TEST_EXPECT_TRUE(configDenied.decision == PathDecision::Deny);
        XX_TEST_EXPECT_TRUE(configDenied.reason == PermissionReason::ConfigDeny);
        // 工作区隔离的写拒绝也在 allow 之上
        SessionFsIsolation iso;
        iso.allowPath     = worktreeDir;
        iso.denyWritePath = baseDir;
        perm->setSessionIsolation("sess-allow-iso", iso);
        g.setSessionAccessPolicy("sess-allow-iso", agentxx::base::AccessPolicy::Allow);
        const auto isoWrite = perm->explainTarget(allowedFile, writeScope, "sess-allow-iso");
        XX_TEST_EXPECT_TRUE(isoWrite.decision == PathDecision::Deny);
        XX_TEST_EXPECT_TRUE(isoWrite.reason == PermissionReason::WorktreeIsolation);
        perm->clearSessionIsolation("sess-allow-iso");
        g.setSessionAccessPolicy("sess-allow", std::nullopt);
    }

    // ---------------- 权限组按根共享: 两个中间件看到同一份规则与策略 ----------------

    {
        auto sharedCtx                     = makePermContext();
        auto first                         = std::make_shared<PermissionMiddlewareHandle>(sharedCtx);
        auto secondCtx                     = makePermContext();
        secondCtx->permissionGroup         = sharedCtx->permissionGroup;
        auto second                        = std::make_shared<PermissionMiddlewareHandle>(secondCtx);
        XX_TEST_EXPECT_TRUE(&first->group() == &second->group());

        // 一个中间件注册的规则, 另一个立即看到
        first->setFilesystemPermission("/data/shared_rule", PermissionOperator::ALLOW, readScope);
        const auto d = second->explainTarget(
            second->normalizePermissionPath("/data/shared_rule/a.txt", ""),
            readScope,
            ""
        );
        XX_TEST_EXPECT_TRUE(d.decision == PathDecision::Allow);
        XX_TEST_EXPECT_TRUE(d.reason == PermissionReason::Rule);

        // 一个中间件改根默认授权策略, 另一个立即跟着变
        second->setRootAccessPolicy(agentxx::base::AccessPolicy::Allow);
        XX_TEST_EXPECT_TRUE(
            first->rootAccessPolicy() == agentxx::base::AccessPolicy::Allow
        );
        XX_TEST_EXPECT_TRUE(
            first->effectiveAccessPolicy("any-session")
            == agentxx::base::AccessPolicy::Allow
        );
        second->setRootAccessPolicy(agentxx::base::AccessPolicy::Ask);
        XX_TEST_EXPECT_TRUE(
            first->rootAccessPolicy() == agentxx::base::AccessPolicy::Ask
        );

        // 会话隔离边界也共享
        first->setSessionIsolation(
            "sess-shared",
            SessionFsIsolation{.allowPath = "/data/shared_rule", .denyWritePath = "/data"}
        );
        XX_TEST_EXPECT_TRUE(second->sessionIsolation("sess-shared") != nullptr);
    }

    // ---------------- 授权策略: 直接回答询问 (不发总线) ----------------

    {
        auto& g = perm->group();
        // 没有权限组的上下文答不出结果 (交给处理链与界面)
        auto plainCtx = std::make_shared<agentxx::agent::AgentContext>();
        XX_TEST_EXPECT_FALSE(accessPolicyAnswer(plainCtx, "sess-x").has_value());

        // 默认 ask: 不直接回答
        XX_TEST_EXPECT_FALSE(accessPolicyAnswer(ctx, "sess-ask").has_value());

        // 根默认 allow 直接答允许; 会话覆盖 deny 直接答拒绝
        g.setRootAccessPolicy(agentxx::base::AccessPolicy::Allow);
        XX_TEST_EXPECT_TRUE(accessPolicyAnswer(ctx, "sess-any") == std::optional<bool>{true});
        g.setSessionAccessPolicy("sess-deny", agentxx::base::AccessPolicy::Deny);
        XX_TEST_EXPECT_TRUE(accessPolicyAnswer(ctx, "sess-deny") == std::optional<bool>{false});
        // 子会话没有覆盖时沿创建者会话继承
        g.noteSessionCreator("sess-deny-child", "sess-deny");
        XX_TEST_EXPECT_TRUE(
            accessPolicyAnswer(ctx, "sess-deny-child") == std::optional<bool>{false}
        );
        g.forgetSession("sess-deny-child");
        g.setSessionAccessPolicy("sess-deny", std::nullopt);
        g.setRootAccessPolicy(agentxx::base::AccessPolicy::Ask);
    }

    // ---------------- 授权策略: 权限询问按策略直接作答 ----------------

    {
        auto&             g    = perm->group();
        utilxx_base::Json args = utilxx_base::Json::object();
        args["sessionId"]      = "sess-auto-allow";
        PermissionAskInfo ask;

        // allow: 直接允许 (没有会话总线也成立), 记为已允许一次
        g.setSessionAccessPolicy("sess-auto-allow", agentxx::base::AccessPolicy::Allow);
        XX_TEST_EXPECT_TRUE(
            co_await perm->requestPermission("auto_tool", args, readScope, "/tmp/x", "read", &ask)
        );
        XX_TEST_EXPECT_TRUE(ask.asked);
        XX_TEST_EXPECT_TRUE(ask.outcome == verify::AskOutcome::AllowedOnce);

        // deny: 直接拒绝, 记为已拒绝
        args["sessionId"] = "sess-auto-deny";
        g.setSessionAccessPolicy("sess-auto-deny", agentxx::base::AccessPolicy::Deny);
        ask = PermissionAskInfo{};
        XX_TEST_EXPECT_FALSE(
            co_await perm->requestPermission("auto_tool", args, readScope, "/tmp/x", "read", &ask)
        );
        XX_TEST_EXPECT_TRUE(ask.asked);
        XX_TEST_EXPECT_TRUE(ask.outcome == verify::AskOutcome::Rejected);

        g.setSessionAccessPolicy("sess-auto-allow", std::nullopt);
        g.setSessionAccessPolicy("sess-auto-deny", std::nullopt);
    }

    // ---------------- 中断处理链 (agentxx.agent.interrupt) ----------------

    {
        auto& g = perm->group();
        // 上下文还没声明处理链点: 交回界面 (nullopt)
        feature::InterruptRequest chainReq;
        chainReq.sessionId = "sess-chain";
        chainReq.agentName = "root";
        chainReq.toolName  = "chain_tool";
        XX_TEST_EXPECT_FALSE((co_await askInterruptChain(ctx, chainReq)).has_value());

        // 建注册表与点: 核心实现按会话 id 给不同回答
        ctx->features       = std::make_shared<feature::Registry>();
        ctx->interruptPoint = feature::registerInterruptPoint(*ctx->features);
        ctx->interruptPoint->addCoreImpl(
            "core:test:chain",
            0,
            [](const feature::InterruptRequest& req,
               const feature::ImplContext&)
                -> asio::awaitable<std::optional<feature::InterruptValue>> {
                if (req.sessionId == "sess-chain-allow") {
                    co_return feature::InterruptValue{"allow", "test"};
                }
                if (req.sessionId == "sess-chain-deny") {
                    co_return feature::InterruptValue{"deny", "test"};
                }
                if (req.sessionId == "sess-chain-unknown") {
                    co_return feature::InterruptValue{"maybe", "test"};
                }
                co_return std::nullopt;
            }
        );

        chainReq.sessionId = "sess-chain-allow";
        XX_TEST_EXPECT_TRUE(
            (co_await askInterruptChain(ctx, chainReq)) == std::optional<bool>{true}
        );
        chainReq.sessionId = "sess-chain-deny";
        XX_TEST_EXPECT_TRUE(
            (co_await askInterruptChain(ctx, chainReq)) == std::optional<bool>{false}
        );
        // 未知取值 / 没有实现: 都交回界面
        chainReq.sessionId = "sess-chain-unknown";
        XX_TEST_EXPECT_FALSE((co_await askInterruptChain(ctx, chainReq)).has_value());
        chainReq.sessionId = "sess-chain-none";
        XX_TEST_EXPECT_FALSE((co_await askInterruptChain(ctx, chainReq)).has_value());

        // 回答无法解码: 同样交回界面
        feature::ImplSpec badSpec;
        badSpec.owner = "plugin:bad-chain";
        badSpec.fn    = [](std::string) -> asio::awaitable<std::optional<std::string>> {
            co_return std::string{R"({"value":{"decision":123}})"};
        };
        ctx->features->addImpl(feature::points::kInterrupt, std::move(badSpec));
        chainReq.sessionId = "sess-chain-allow";
        XX_TEST_EXPECT_FALSE((co_await askInterruptChain(ctx, chainReq)).has_value());
        ctx->features->removeImpl(feature::points::kInterrupt, "plugin:bad-chain");

        // 权限询问: 策略 ask 时由处理链作答, 不到总线, 不写规则表
        g.setRootAccessPolicy(agentxx::base::AccessPolicy::Ask);
        utilxx_base::Json args = utilxx_base::Json::object();
        args["sessionId"]      = "sess-chain-allow";
        PermissionAskInfo ask;
        const size_t      rulesBefore = g.ruleHistory().size();
        XX_TEST_EXPECT_TRUE(
            co_await perm->requestPermission("chain_tool", args, readScope, "/tmp/x", "read", &ask)
        );
        XX_TEST_EXPECT_TRUE(ask.asked);
        XX_TEST_EXPECT_TRUE(ask.outcome == verify::AskOutcome::AllowedOnce);
        XX_TEST_EXPECT_EQ(g.ruleHistory().size(), rulesBefore);

        args["sessionId"] = "sess-chain-deny";
        ask               = PermissionAskInfo{};
        XX_TEST_EXPECT_FALSE(
            co_await perm->requestPermission("chain_tool", args, readScope, "/tmp/x", "read", &ask)
        );
        XX_TEST_EXPECT_TRUE(ask.outcome == verify::AskOutcome::Rejected);

        // 链上没人决定: 回到界面 (没有会话总线 → 记不可用并拒绝)
        args["sessionId"] = "sess-chain-none";
        ask               = PermissionAskInfo{};
        XX_TEST_EXPECT_FALSE(
            co_await perm->requestPermission("chain_tool", args, readScope, "/tmp/x", "read", &ask)
        );
        XX_TEST_EXPECT_TRUE(ask.outcome == verify::AskOutcome::Unavailable);
    }

    co_return TestResult{g_perm_passed, g_perm_failed};
}

} // namespace test
} // namespace agentxx
