/// test_session_admin —— 会话列表检索与改名
///
/// 覆盖存储层之上的两个入口 (存储层 API 已在 `session_schema` 覆盖):
/// - 重命名: `WireRenameSession` → 写 `meta.title` + `titleSource=user`,
///   回 `WireReply` (data 带新标题) 并向关注该会话的连接推 `session_title`;
///   空标题 / 会话不存在 / 无持久化各回可读原因,
///   且**不**因为改名把不存在的会话目录建出来
/// - 检索: `WireListSessions.keyword` 非空时按标题或正文子串检索, 命中片段随
///   `SessionInfo.snippet` 回传; 检索结果不参与 keyset 续取
#include "agentxx-test/core/test_session_admin.h"

#include "agentxx-test/fixtures/llm_simulator.h" // 本地 LLM 模拟器 startDaSimServer
#include "agentxx-test/fixtures/endpoint_fixture.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/base/access_policy.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx_base/string_util.h"
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_sa_passed = 0;
int g_sa_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_sa_passed
#define XX_TEST_FAILED g_sa_failed

namespace agentxx {
namespace test {

namespace fs = std::filesystem;

namespace {

/// 测试夹具: 数据目录 + agent + host 端点 + 一条客户端连接
struct Fixture {
    DaSimServer                                  sim;
    std::shared_ptr<agentxx::agent::AgentConfig> cfg;
    std::shared_ptr<agentxx::agent::BaseAgent>   agent;
    std::shared_ptr<EndpointFixture>             ep;
    std::string                                  root;

    ~Fixture() {
        if (ep) {
            ep->close();
        }
        sim.stop();
    }

    std::shared_ptr<agentxx::agent::SessionStore> store() {
        return agent->agentContext->sessions->sessionStore;
    }

    /// 发一条请求并等它的应答 (requestId 自动分配)
    template<typename Msg>
    asio::awaitable<std::optional<agentxx::agent::WireReply>> call(Msg msg) {
        msg.requestId            = ep->nextReqId();
        const uint64_t requestId = msg.requestId;
        ep->send(agentxx::agent::WireMessage{std::move(msg)});
        co_return co_await ep->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
    }
};

std::string makeTempRoot() {
    auto dir = fs::temp_directory_path()
               / fmt::format(
                   "agentxx_sa_test_{}",
                   std::chrono::steady_clock::now().time_since_epoch().count()
               );
    fs::create_directories(dir);
    return dir.string();
}

void removeTempRoot(const std::string& root) {
    for (int attempt = 0; attempt < 20; ++attempt) {
        std::error_code ec;
        fs::remove_all(utilxx_base::utf8ToPath(root), ec);
        if (!ec) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
}

asio::awaitable<std::shared_ptr<Fixture>> makeFixture(bool persist = true) {
    auto fx                   = std::make_shared<Fixture>();
    fx->root                  = makeTempRoot();
    fx->sim                   = startDaSimServer();
    g_da_sim_response_content = "ok response";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_delay_ms         = 0;

    fx->cfg                     = std::make_shared<agentxx::agent::AgentConfig>();
    fx->cfg->model.baseUrl      = "http://127.0.0.1:" + std::to_string(fx->sim.port);
    fx->cfg->model.apiKey       = "EMPTY";
    fx->cfg->model.modelName    = "default-model";
    fx->cfg->dataDir            = fx->root;
    fx->cfg->enableSessionStore = persist; // 列表/改名用例要求写入磁盘

    fx->agent = std::make_shared<agentxx::agent::BaseAgent>(fx->cfg);
    co_await fx->agent->init();

    fx->ep = EndpointFixture::create(fx->agent);
    fx->ep->hello();
    co_return fx;
}

/// 端口事件循环让出若干毫秒 (等异步应答/写入磁盘完成)
/// - 期间推进夹具 agent 的 io_context: 端点与会话运行时都在它上面跑
asio::awaitable<void> spin(std::chrono::milliseconds total) {
    const auto deadline = std::chrono::steady_clock::now() + total;
    while (std::chrono::steady_clock::now() < deadline) {
        agentxx::test::pumpEndpointIos();
        auto timer = asio::steady_timer{co_await asio::this_coro::executor};
        timer.expires_after(std::chrono::milliseconds{1});
        co_await timer.async_wait(asio::use_awaitable);
    }
}

/// 轮询等待条件成立 (超时返回条件当时取值)
asio::awaitable<bool> waitFor(std::function<bool()> cond, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) {
            co_return true;
        }
        co_await spin(std::chrono::milliseconds{5});
    }
    co_return cond();
}

/// 会话在库里是否已创建目录
bool sessionExists(const std::shared_ptr<Fixture>& fx, const std::string& sessionId) {
    return fx->store()->sessionDataDirExists(sessionId);
}

/// 列表里按 sessionId 找条目 (无则返回 nullopt)
std::optional<agentxx::agent::SessionInfo>
    findSession(const agentxx::agent::WireDataSessionList& list, std::string_view sessionId) {
    for (const auto& s : list.sessions) {
        if (s.sessionId == sessionId) {
            return s;
        }
    }
    return std::nullopt;
}

} // namespace

/// 用例: 改名 + 检索 (标题/正文) + 客户端 API 入口
asio::awaitable<void> test_rename_and_search() {
    auto fx = co_await makeFixture();
    XX_TEST_EXPECT_TRUE(fx->store() != nullptr);

    // 先跑两轮对话: 两个会话各自写入磁盘 (正文不同, 便于验证正文检索与命中片段)
    // 注: 回复正文用 ASCII — 本地模拟器按字节切片推送 SSE 片段, 多字节字符会被
    // 切在中间产生非法 UTF-8 片段 (真实 provider 不会这样切), 与本次验证无关
    g_da_sim_response_content = "first session reply";
    (void)co_await fx->agent->runTurnAsync("alpha", "讨论 编译期 优化 方案", nullptr);
    g_da_sim_response_content = "second session reply";
    (void)co_await fx->agent->runTurnAsync("beta", "记录清单", nullptr);
    // 第二轮的正文里才出现检索词: 标题 (首条用户消息预览) 不含它, 因此命中来自正文
    (void)co_await fx->agent->runTurnAsync("beta", "部署 步骤 的细节补充", nullptr);
    // 写入磁盘是轮末权威写 + 节流刷新的组合: 稍等一会儿再断言 (超时即失败)
    const bool persisted = co_await waitFor(
        [&] {
            return sessionExists(fx, "alpha") && sessionExists(fx, "beta");
        },
        std::chrono::seconds{5}
    );
    if (!persisted) {
        TEST_FAIL << "session write error: " << fx->store()->lastWriteError() << std::endl;
    }
    XX_TEST_EXPECT_TRUE(persisted);
    XX_TEST_EXPECT_TRUE(sessionExists(fx, "alpha"));
    XX_TEST_EXPECT_TRUE(sessionExists(fx, "beta"));
    // 直接跑轮次不会写会话种类 (生产路径由会话运行时写): 测试里补上根会话标记
    XX_TEST_EXPECT_TRUE(fx->store()->setMetaText("alpha", "session_kind", "agent"));
    XX_TEST_EXPECT_TRUE(fx->store()->setMetaText("beta", "session_kind", "agent"));

    // ---- 1) 改名成功: 标题与来源都写入数据库 ----
    auto renameReply = co_await fx->call(agentxx::agent::WireRenameSession{
        .agentId   = "root",
        .sessionId = "alpha",
        .title     = "编译优化会话",
    });
    XX_TEST_EXPECT_HAS_VALUE(renameReply);
    if (renameReply) {
        XX_TEST_EXPECT_TRUE(renameReply->ok);
        XX_TEST_EXPECT_TRUE(renameReply->error.empty());
        auto title = agentxx::agent::io::replyDataTitleFromJson(renameReply->data);
        XX_TEST_EXPECT_EQ(title.title, std::string{"编译优化会话"});
    }
    XX_TEST_EXPECT_EQ(fx->store()->sessionTitle("alpha"), std::string{"编译优化会话"});
    XX_TEST_EXPECT_EQ(fx->store()->sessionTitleSource("alpha"), std::string{"user"});

    // ---- 2) 空标题被拒: 保留原标题 ----
    auto emptyReply = co_await fx->call(agentxx::agent::WireRenameSession{
        .agentId   = "root",
        .sessionId = "alpha",
        .title     = "   ",
    });
    XX_TEST_EXPECT_HAS_VALUE(emptyReply);
    if (emptyReply) {
        XX_TEST_EXPECT_FALSE(emptyReply->ok);
        XX_TEST_EXPECT_TRUE(!emptyReply->error.empty());
        XX_TEST_EXPECT_EQ(
            emptyReply->reason,
            std::string{agentxx::agent::WireReplyReason::InvalidArgs}
        );
    }
    XX_TEST_EXPECT_EQ(fx->store()->sessionTitle("alpha"), std::string{"编译优化会话"});

    // ---- 3) 不存在的会话被拒, 且不会因此建出目录 ----
    auto missingReply = co_await fx->call(agentxx::agent::WireRenameSession{
        .agentId   = "root",
        .sessionId = "not-exist",
        .title     = "随便",
    });
    XX_TEST_EXPECT_HAS_VALUE(missingReply);
    if (missingReply) {
        XX_TEST_EXPECT_FALSE(missingReply->ok);
        XX_TEST_EXPECT_TRUE(missingReply->error.find("not-exist") != std::string::npos);
    }
    XX_TEST_EXPECT_FALSE(sessionExists(fx, "not-exist"));

    // ---- 4) 标题检索: 只回命中项 ----
    auto titleHitReply = co_await fx->call(agentxx::agent::WireListSessions{
        .agentId = "root",
        .limit   = 50,
        .keyword = "编译优化",
    });
    XX_TEST_EXPECT_HAS_VALUE(titleHitReply);
    if (titleHitReply) {
        XX_TEST_EXPECT_TRUE(titleHitReply->ok);
        auto titleHit = agentxx::agent::io::replyDataSessionListFromJson(titleHitReply->data);
        XX_TEST_EXPECT_EQ(titleHit.sessions.size(), size_t{1});
        if (titleHit.sessions.size() == 1) {
            XX_TEST_EXPECT_EQ(titleHit.sessions[0].sessionId, std::string{"alpha"});
            XX_TEST_EXPECT_EQ(titleHit.sessions[0].title, std::string{"编译优化会话"});
            // 标题命中不产生未使用片段
            XX_TEST_EXPECT_TRUE(titleHit.sessions[0].snippet.empty());
        }
        // 检索结果是一次性结果集: 不再续取
        XX_TEST_EXPECT_FALSE(titleHit.hasMore);
    }

    // ---- 5) 正文检索: 命中片段随条目回传 ----
    auto contentHitReply = co_await fx->call(agentxx::agent::WireListSessions{
        .agentId = "root",
        .limit   = 50,
        .keyword = "部署 步骤",
    });
    XX_TEST_EXPECT_HAS_VALUE(contentHitReply);
    if (contentHitReply) {
        XX_TEST_EXPECT_TRUE(contentHitReply->ok);
        auto contentHit = agentxx::agent::io::replyDataSessionListFromJson(contentHitReply->data);
        XX_TEST_EXPECT_EQ(contentHit.sessions.size(), size_t{1});
        if (contentHit.sessions.size() == 1) {
            XX_TEST_EXPECT_EQ(contentHit.sessions[0].sessionId, std::string{"beta"});
            XX_TEST_EXPECT_TRUE(!contentHit.sessions[0].snippet.empty());
            XX_TEST_EXPECT_TRUE(contentHit.sessions[0].snippet.find("部署") != std::string::npos);
        }
    }

    // ---- 6) 空关键词 = 普通列表: 两个会话都在 (改名后的标题生效) ----
    auto plainReply = co_await fx->call(agentxx::agent::WireListSessions{
        .agentId = "root",
        .limit   = 50,
    });
    XX_TEST_EXPECT_HAS_VALUE(plainReply);
    if (plainReply) {
        XX_TEST_EXPECT_TRUE(plainReply->ok);
        // 正常响应不带失败原因 (error 只用于取数失败)
        XX_TEST_EXPECT_TRUE(plainReply->error.empty());
        auto plain = agentxx::agent::io::replyDataSessionListFromJson(plainReply->data);
        XX_TEST_EXPECT_EQ(plain.sessions.size(), size_t{2});
        auto alphaInfo = findSession(plain, "alpha");
        XX_TEST_EXPECT_HAS_VALUE(alphaInfo);
        if (alphaInfo) {
            XX_TEST_EXPECT_EQ(alphaInfo->title, std::string{"编译优化会话"});
        }
    }

    removeTempRoot(fx->root);
}

/// 用例: 会话列表按种类过滤 (默认只列根会话, kinds 带 subagent 时一并列出派生会话)
asio::awaitable<void> test_list_sessions_kinds() {
    auto fx = co_await makeFixture();
    XX_TEST_EXPECT_TRUE(fx->store() != nullptr);

    g_da_sim_response_content = "kind reply";
    (void)co_await fx->agent->runTurnAsync("root-a", "根会话提问", nullptr);
    (void)co_await fx->agent->runTurnAsync("child-a", "派生会话提问", nullptr);
    const bool persisted = co_await waitFor(
        [&] {
            return sessionExists(fx, "root-a") && sessionExists(fx, "child-a");
        },
        std::chrono::seconds{5}
    );
    XX_TEST_EXPECT_TRUE(persisted);
    // 直接跑轮次不会写会话种类 (生产路径由会话运行时写): 测试里补上
    XX_TEST_EXPECT_TRUE(fx->store()->setMetaText("root-a", "session_kind", "agent"));
    XX_TEST_EXPECT_TRUE(fx->store()->setMetaText("child-a", "session_kind", "subagent"));
    XX_TEST_EXPECT_TRUE(fx->store()->setMetaText("child-a", "agent_type", "agentxx.agent_task"));
    XX_TEST_EXPECT_TRUE(fx->store()->setMetaText("child-a", "creator_session_id", "root-a"));

    // 默认 (不传 kinds): 只列根会话
    auto rootReply = co_await fx->call(agentxx::agent::WireListSessions{
        .agentId = "root",
        .limit   = 50,
    });
    XX_TEST_EXPECT_HAS_VALUE(rootReply);
    if (rootReply) {
        XX_TEST_EXPECT_TRUE(rootReply->ok);
        auto list = agentxx::agent::io::replyDataSessionListFromJson(rootReply->data);
        XX_TEST_EXPECT_EQ(list.sessions.size(), size_t{1});
        if (list.sessions.size() == 1) {
            XX_TEST_EXPECT_EQ(list.sessions[0].sessionId, std::string{"root-a"});
            XX_TEST_EXPECT_EQ(list.sessions[0].kind, std::string{"agent"});
            XX_TEST_EXPECT_TRUE(list.sessions[0].agentType.empty());
            XX_TEST_EXPECT_TRUE(list.sessions[0].creatorSessionId.empty());
        }
    }
    // kinds 带 subagent: 列出派生会话及其类型与创建者
    auto subReply = co_await fx->call(agentxx::agent::WireListSessions{
        .agentId = "root",
        .limit   = 50,
        .kinds   = {"subagent"},
    });
    XX_TEST_EXPECT_HAS_VALUE(subReply);
    if (subReply) {
        XX_TEST_EXPECT_TRUE(subReply->ok);
        auto list = agentxx::agent::io::replyDataSessionListFromJson(subReply->data);
        XX_TEST_EXPECT_EQ(list.sessions.size(), size_t{1});
        if (list.sessions.size() == 1) {
            XX_TEST_EXPECT_EQ(list.sessions[0].sessionId, std::string{"child-a"});
            XX_TEST_EXPECT_EQ(list.sessions[0].kind, std::string{"subagent"});
            XX_TEST_EXPECT_EQ(list.sessions[0].agentType, std::string{"agentxx.agent_task"});
            XX_TEST_EXPECT_EQ(list.sessions[0].creatorSessionId, std::string{"root-a"});
        }
    }
    removeTempRoot(fx->root);
}

/// 用例: 无持久化 (内存模式) 时改名明确失败, 而不是静默成功
asio::awaitable<void> test_rename_without_persistence() {
    auto fx = co_await makeFixture(/*persist=*/false);
    XX_TEST_EXPECT_TRUE(fx->store() == nullptr);

    auto reply = co_await fx->call(agentxx::agent::WireRenameSession{
        .agentId   = "root",
        .sessionId = "alpha",
        .title     = "内存模式",
    });
    XX_TEST_EXPECT_HAS_VALUE(reply);
    if (reply) {
        XX_TEST_EXPECT_FALSE(reply->ok);
        XX_TEST_EXPECT_TRUE(!reply->error.empty());
        XX_TEST_EXPECT_EQ(
            reply->reason,
            std::string{agentxx::agent::WireReplyReason::Unsupported}
        );
    }
    removeTempRoot(fx->root);
}

/// 用例: 改名成功后, 关注该会话的其它连接也收到 `session_title` 推送; 失败不推送
asio::awaitable<void> test_rename_broadcast_to_other_clients() {
    auto fx = co_await makeFixture();

    // 先把会话写入磁盘 (改名要求会话已存在)
    g_da_sim_response_content = "rename broadcast reply";
    (void)co_await fx->agent->runTurnAsync("alpha", "first message", nullptr);
    const bool persisted = co_await waitFor(
        [&] {
            return sessionExists(fx, "alpha");
        },
        std::chrono::seconds{5}
    );
    XX_TEST_EXPECT_TRUE(persisted);

    // 第二条连接 (同一端点): 标题推送只发给关注该会话的连接, 两条都关注
    auto peer2 = fx->ep->addConnection();
    peer2->hello();
    fx->ep->focus("alpha", /*historyTail=*/0);
    peer2->focus("alpha", /*historyTail=*/0);
    // 等会话运行时建起来 (关注后才会推标题)
    XX_TEST_EXPECT_TRUE(co_await fx->ep->waitUntil([&] {
        return fx->ep->endpoint()->findSessionRuntime("root", "alpha") != nullptr;
    }));

    // 发起方带 requestId: 收到带同一个 requestId 的应答
    auto own = co_await fx->call(agentxx::agent::WireRenameSession{
        .agentId   = "root",
        .sessionId = "alpha",
        .title     = "多端同步会话",
    });
    XX_TEST_EXPECT_HAS_VALUE(own);
    if (own) {
        XX_TEST_EXPECT_TRUE(own->ok);
        auto title = agentxx::agent::io::replyDataTitleFromJson(own->data);
        XX_TEST_EXPECT_EQ(title.title, std::string{"多端同步会话"});
    }

    // 另一条连接收到标题推送 (没有 requestId: 不是应答, 是会话级推送)
    auto notice = co_await peer2->waitFor<agentxx::agent::WireSessionTitle>(
        [](const agentxx::agent::WireSessionTitle& t) {
            return t.sessionId == "alpha";
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(notice);
    if (notice) {
        XX_TEST_EXPECT_EQ(notice->agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(notice->sessionId, std::string{"alpha"});
        XX_TEST_EXPECT_EQ(notice->title, std::string{"多端同步会话"});
    }

    // 失败 (空标题) 不推送
    const size_t titlesBefore = peer2->countOf<agentxx::agent::WireSessionTitle>();
    auto bad = co_await fx->call(agentxx::agent::WireRenameSession{
        .agentId   = "root",
        .sessionId = "alpha",
        .title     = "   ",
    });
    XX_TEST_EXPECT_HAS_VALUE(bad);
    if (bad) {
        XX_TEST_EXPECT_FALSE(bad->ok);
    }
    co_await fx->ep->sleepFor(std::chrono::milliseconds{100});
    XX_TEST_EXPECT_EQ(peer2->countOf<agentxx::agent::WireSessionTitle>(), titlesBefore);

    peer2->close();
    removeTempRoot(fx->root);
}

/// 用例: 线协议设置 / 清掉会话授权策略覆盖; 根默认不变, 其它会话不受影响
asio::awaitable<void> test_session_access_policy_override() {
    auto fx      = co_await makeFixture(/*persist=*/false);
    auto agentEp = fx->ep->endpoint()->findAgentEndpointForTest("root");
    XX_TEST_EXPECT_TRUE(agentEp != nullptr);
    if (!agentEp) {
        removeTempRoot(fx->root);
        co_return;
    }
    const std::string sid = "sess-access-override";
    XX_TEST_EXPECT_TRUE(agentEp->hasPermissionMiddleware());
    XX_TEST_EXPECT_FALSE(agentEp->sessionAccessPolicy(sid).has_value());
    XX_TEST_EXPECT_TRUE(
        agentEp->effectiveAccessPolicy(sid) == agentxx::base::AccessPolicy::Ask
    );

    // 设会话覆盖: 根默认不变, 只影响这个会话
    auto setReply = co_await fx->call(agentxx::agent::WireSetAccessPolicy{
        .agentId      = "root",
        .sessionId    = sid,
        .accessPolicy = "deny",
    });
    XX_TEST_EXPECT_HAS_VALUE(setReply);
    if (setReply) {
        XX_TEST_EXPECT_TRUE(setReply->ok);
        auto perm = agentxx::agent::io::replyDataPermissionFromJson(setReply->data);
        XX_TEST_EXPECT_EQ(perm.accessPolicy, std::string{"ask"});
    }
    auto own = agentEp->sessionAccessPolicy(sid);
    XX_TEST_EXPECT_TRUE(own.has_value() && *own == agentxx::base::AccessPolicy::Deny);
    XX_TEST_EXPECT_TRUE(
        agentEp->effectiveAccessPolicy(sid) == agentxx::base::AccessPolicy::Deny
    );
    XX_TEST_EXPECT_EQ(
        agentEp->permissionStateSnapshot().accessPolicy,
        std::string{"ask"}
    );
    XX_TEST_EXPECT_FALSE(agentEp->sessionAccessPolicy("sess-other").has_value());
    XX_TEST_EXPECT_TRUE(
        agentEp->effectiveAccessPolicy("sess-other") == agentxx::base::AccessPolicy::Ask
    );

    // `inherit` 清掉覆盖, 回到继承
    auto clearReply = co_await fx->call(agentxx::agent::WireSetAccessPolicy{
        .agentId      = "root",
        .sessionId    = sid,
        .accessPolicy = "inherit",
    });
    XX_TEST_EXPECT_HAS_VALUE(clearReply);
    if (clearReply) {
        XX_TEST_EXPECT_TRUE(clearReply->ok);
    }
    XX_TEST_EXPECT_FALSE(agentEp->sessionAccessPolicy(sid).has_value());
    XX_TEST_EXPECT_TRUE(
        agentEp->effectiveAccessPolicy(sid) == agentxx::base::AccessPolicy::Ask
    );

    // 非法取值被拒, 状态不变
    auto badReply = co_await fx->call(agentxx::agent::WireSetAccessPolicy{
        .agentId      = "root",
        .sessionId    = sid,
        .accessPolicy = "whatever",
    });
    XX_TEST_EXPECT_HAS_VALUE(badReply);
    if (badReply) {
        XX_TEST_EXPECT_FALSE(badReply->ok);
        XX_TEST_EXPECT_EQ(
            badReply->reason,
            std::string{agentxx::agent::WireReplyReason::InvalidArgs}
        );
    }
    XX_TEST_EXPECT_FALSE(agentEp->sessionAccessPolicy(sid).has_value());

    removeTempRoot(fx->root);
}

asio::awaitable<TestResult> run_session_admin_tests() {
    g_sa_passed = 0;
    g_sa_failed = 0;

    EndpointIoScope endpointIoScope;
    co_await test_rename_and_search();
    co_await test_list_sessions_kinds();
    co_await test_rename_without_persistence();
    co_await test_rename_broadcast_to_other_clients();
    co_await test_session_access_policy_override();
    co_return TestResult{g_sa_passed, g_sa_failed};
}

} // namespace test
} // namespace agentxx
