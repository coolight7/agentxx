#include "agentxx-test/core/test_session_sync.h"
#include "agentxx-test/fixtures/llm_simulator.h" // 本地 LLM 模拟器 startDaSimServer/g_da_sim_*
#include "agentxx-test/fixtures/endpoint_fixture.h"
#include "agentxx-test/fixtures/coro_util.h"

#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/channel_io_transport.h"
#include "agentxx/agent/io/wire_protocol.h"
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fmt/format.h>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_sy_passed = 0;
int g_sy_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_sy_passed
#define XX_TEST_FAILED g_sy_failed

namespace agentxx {
namespace test {

using namespace utilxx_base;
namespace fs = std::filesystem;

namespace {

/// 客户端收到的消息记录 (由测试协程从传输层读入)
struct Recorder {
    std::mutex                                   mu;
    std::vector<agentxx::agent::WireSyncPayload>   syncs;
    std::vector<agentxx::agent::WireHelloAck>      acks;
    std::vector<agentxx::agent::WireSessionTitle>  titles;
    std::atomic<int>                               turnResults{0};
    /// 第一条轮次结果到达时是否已经收到过标题 (自动标题应在轮次结束前推到)
    bool titleBeforeFirstTurnResult = false;

    void handle(agentxx::agent::WireMessage msg) {
        std::visit(
            [this](auto&& m) {
                using T = std::decay_t<decltype(m)>;
                if constexpr (std::is_same_v<T, agentxx::agent::WireSyncPayload>) {
                    std::lock_guard<std::mutex> lock(mu);
                    syncs.push_back(m);
                } else if constexpr (std::is_same_v<T, agentxx::agent::WireHelloAck>) {
                    std::lock_guard<std::mutex> lock(mu);
                    acks.push_back(m);
                } else if constexpr (std::is_same_v<T, agentxx::agent::WireSessionTitle>) {
                    std::lock_guard<std::mutex> lock(mu);
                    titles.push_back(m);
                } else if constexpr (std::is_same_v<T, agentxx::agent::WireTurnResult>) {
                    std::lock_guard<std::mutex> lock(mu);
                    if (turnResults.load() == 0 && !titles.empty()) {
                        titleBeforeFirstTurnResult = true;
                    }
                    turnResults.fetch_add(1);
                }
            },
            std::move(msg)
        );
    }

    size_t syncCount() {
        std::lock_guard<std::mutex> lock(mu);
        return syncs.size();
    }

    /// 丢掉已记录的同步 (夹具用它清掉建会话时那份同步, 内容已在 initialSync 里)
    void clearSyncs() {
        std::lock_guard<std::mutex> lock(mu);
        syncs.clear();
    }

    std::optional<agentxx::agent::WireSyncPayload> sync(size_t index) {
        std::lock_guard<std::mutex> lock(mu);
        return index < syncs.size() ? std::optional<agentxx::agent::WireSyncPayload>{syncs[index]}
                                    : std::nullopt;
    }

    size_t titleCount() {
        std::lock_guard<std::mutex> lock(mu);
        return titles.size();
    }

    std::optional<agentxx::agent::WireSessionTitle> title(size_t index) {
        std::lock_guard<std::mutex> lock(mu);
        return index < titles.size()
                   ? std::optional<agentxx::agent::WireSessionTitle>{titles[index]}
                   : std::nullopt;
    }

    bool hadTitleBeforeFirstTurnResult() {
        std::lock_guard<std::mutex> lock(mu);
        return titleBeforeFirstTurnResult;
    }
};

/// 测试夹具: 模拟器 + BaseAgent + 会话端点 + 客户端传输
struct Fixture {
    DaSimServer                                           sim;
    std::shared_ptr<agentxx::agent::AgentConfig>          cfg;
    std::shared_ptr<agentxx::agent::BaseAgent>            agent;
    std::shared_ptr<agentxx::test::EndpointFixture>       endpoint;
    std::shared_ptr<Recorder>                             recorder;
    std::shared_ptr<agentxx::agent::AgentIOTransportBase> clientT;
    std::string                                           sessionId;
    uint64_t                                              reqSeq = 0;

    ~Fixture() {
        if (clientT) {
            clientT->close();
        }
        if (endpoint) {
            endpoint->close();
        }
        sim.stop();
    }

    void sendInput(std::string text) {
        agentxx::agent::WireUserInput input;
        input.agentId   = "root";
        input.sessionId = sessionId;
        input.text      = std::move(text);
        input.requestId     = ++reqSeq;
        clientT->send(agentxx::agent::WireMessage{std::move(input)});
    }

    /// 关注会话 (afterViewSeq = 客户端已持有的展示历史序号; v6 里这些字段在
    /// session_focus 上, hello 不带会话地址)
    void sendHello(uint64_t afterViewSeq, uint64_t lastSeq = 0) {
        if (!helloDone) {
            helloDone = true;
            agentxx::agent::WireHello hello;
            hello.protocolVersion = agentxx::agent::WireProtocol::kVersion;
            clientT->send(agentxx::agent::WireMessage{std::move(hello)});
        }
        agentxx::agent::WireSessionFocus focus;
        focus.agentId      = "root";
        focus.sessionId    = sessionId;
        focus.requestId        = ++reqSeq;
        focus.lastSeq      = lastSeq;
        focus.afterViewSeq = afterViewSeq;
        focus.historyTail  = tailCount;
        focus.language     = "en";
        clientT->send(agentxx::agent::WireMessage{std::move(focus)});
    }

    uint64_t lastViewSeq() {
        auto session = agent->agentContext->sessions->get(sessionId);
        return session ? session->lastViewSeq() : 0;
    }

    bool     helloDone = false;
    int32_t  tailCount = -1; ///< -1 = 用服务端默认值
    /// 夹具建完会话后的首份同步 (见 makeFixture)
    std::optional<agentxx::agent::WireSyncPayload> initialSync;
};

asio::awaitable<bool> waitFor(std::function<bool()> cond, int timeoutMs = 8000, int pollMs = 15) {
    auto ex       = co_await asio::this_coro::executor;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
    while (std::chrono::steady_clock::now() < deadline) {
        // 轮询期间推进夹具 agent 的 io_context (端点与会话运行时在它上面跑)
        agentxx::test::pumpEndpointIos();
        if (cond()) {
            co_return true;
        }
        asio::steady_timer t(ex);
        t.expires_after(std::chrono::milliseconds{pollMs});
        utilxx_base::AsioErrorCode ec;
        co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    co_return cond();
}

std::string makeTempRoot() {
    auto dir = fs::temp_directory_path()
               / fmt::format(
                   "agentxx_sy_test_{}",
                   std::chrono::steady_clock::now().time_since_epoch().count()
               );
    fs::create_directories(dir);
    return dir.string();
}

void removeTempRoot(const std::string& root) {
    for (int attempt = 0; attempt < 40; ++attempt) {
        std::error_code ec;
        fs::remove_all(utilxx_base::utf8ToPath(root), ec);
        if (!ec) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
}

/// 创建夹具 (dataDir 非空时开启会话持久化)
asio::awaitable<std::shared_ptr<Fixture>>
    makeFixture(std::string sessionId, std::string dataDir = {}, size_t tailCount = 0) {
    auto fx                   = std::make_shared<Fixture>();
    fx->sim                   = startDaSimServer();
    g_da_sim_response_content = "sync test response";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_fail_count       = 0;
    g_da_sim_delay_ms         = 0;

    const auto baseUrl       = "http://127.0.0.1:" + std::to_string(fx->sim.port);
    fx->cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    fx->cfg->model.baseUrl   = baseUrl;
    fx->cfg->model.apiKey    = "EMPTY";
    fx->cfg->model.modelName = "default-model";
    fx->cfg->llmMaxRetry     = 1;
    if (!dataDir.empty()) {
        fx->cfg->dataDir            = dataDir;
        fx->cfg->enableSessionStore = true;
    }

    fx->agent = std::make_shared<agentxx::agent::BaseAgent>(fx->cfg);
    co_await fx->agent->init();

    auto ex = co_await asio::this_coro::executor;

    fx->sessionId = sessionId;
    fx->tailCount = (tailCount > 0) ? static_cast<int32_t>(tailCount) : -1;
    // host 端点 + 一条连接 (初始同步尾窗条数写进端点配置)
    // delta 缓冲用默认容量: 本模块要验证 delta 序号有效时走重放而不是同步快照
    fx->endpoint = agentxx::test::EndpointFixture::create(fx->agent, 4096, tailCount);
    fx->recorder = std::make_shared<Recorder>();
    fx->clientT  = fx->endpoint->client();

    asio::co_spawn(
        ex,
        keepAliveRun([clientT = fx->clientT, recorder = fx->recorder]() -> asio::awaitable<void> {
            while (clientT->alive()) {
                auto msg = co_await clientT->recv();
                if (!msg) {
                    break;
                }
                recorder->handle(std::move(*msg));
            }
        }),
        asio::detached
    );
    // 握手 + 关注会话 (之后客户端才能发输入; 空会话也回一份空快照): 首份同步
    // 留在 initialSync 供用例断言 (关注空会话/还没加载的会话时回的内容), 并从
    // 记录里清掉, 后续用例只数自己发起的关注所产生的同步
    fx->sendHello(0);
    co_await waitFor([&] {
        return fx->endpoint->endpoint()->findSessionRuntime("root", sessionId) != nullptr;
    });
    co_await waitFor([&] {
        return fx->recorder->syncCount() >= 1;
    });
    fx->initialSync = fx->recorder->sync(0);
    fx->recorder->clearSyncs();
    co_return fx;
}

/// 跑一轮会话 (等到轮次结果), 保证展示历史有新消息
asio::awaitable<void> runOneTurn(const std::shared_ptr<Fixture>& fx, std::string text) {
    const int before = fx->recorder->turnResults.load();
    fx->sendInput(std::move(text));
    co_await waitFor([&] {
        return fx->recorder->turnResults.load() > before;
    });
}

// ---------------------------------------------------------------------------
// 1. 增量补拉: 序号在服务端历史范围内只补差量
// ---------------------------------------------------------------------------

asio::awaitable<void> test_incremental_replay() {
    const auto root = makeTempRoot();
    auto       fx   = co_await makeFixture("sync-inc-session", root);

    co_await runOneTurn(fx, "first turn");
    const uint64_t seqAfterTurn = fx->lastViewSeq();
    XX_TEST_EXPECT_TRUE(seqAfterTurn > 0);

    // ① 客户端持有 seqAfterTurn-1: 只补最后一条
    fx->sendHello(seqAfterTurn - 1);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->syncCount() >= 1;
    }));
    if (auto sync = fx->recorder->sync(0)) {
        XX_TEST_EXPECT_TRUE(sync->incremental);
        XX_TEST_EXPECT_EQ(sync->messages.size(), size_t{1});
        XX_TEST_EXPECT_EQ(sync->lastViewSeq, seqAfterTurn);
        if (!sync->messages.empty()) {
            XX_TEST_EXPECT_FALSE(sync->messages[0].id.empty());
        }
    }

    // ② 客户端已是最新: 空增量 (仍标记 incremental, 客户端保持本地历史)
    fx->sendHello(seqAfterTurn);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->syncCount() >= 2;
    }));
    if (auto sync = fx->recorder->sync(1)) {
        XX_TEST_EXPECT_TRUE(sync->incremental);
        XX_TEST_EXPECT_EQ(sync->messages.size(), size_t{0});
    }

    // ③ 序号超前 (另一份历史): 回退常规同步 (整体替换语义)
    fx->sendHello(seqAfterTurn + 5);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->syncCount() >= 3;
    }));
    if (auto sync = fx->recorder->sync(2)) {
        XX_TEST_EXPECT_FALSE(sync->incremental);
        XX_TEST_EXPECT_TRUE(!sync->messages.empty());
    }

    // ④ 未提供序号: 常规同步 (旧客户端行为不变)
    fx->sendHello(0);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->syncCount() >= 4;
    }));
    if (auto sync = fx->recorder->sync(3)) {
        XX_TEST_EXPECT_FALSE(sync->incremental);
    }

    // ⑤ delta 序号有效时优先 delta 重放 (更省): 不再下发 Sync 快照
    const size_t syncsBeforeDelta = fx->recorder->syncCount();
    fx->sendHello(fx->lastViewSeq(), fx->lastViewSeq());
    co_await waitFor(
        [&] {
            return fx->recorder->syncCount() > syncsBeforeDelta;
        },
        300
    );
    XX_TEST_EXPECT_EQ(fx->recorder->syncCount(), syncsBeforeDelta);

    removeTempRoot(root);
}

// ---------------------------------------------------------------------------
// 2. 记忆模式回退: 无会话库 (内存模式) 时不走增量补拉
// ---------------------------------------------------------------------------

asio::awaitable<void> test_incremental_requires_store() {
    auto fx = co_await makeFixture("sync-memory-session");
    co_await runOneTurn(fx, "memory turn");
    const uint64_t seq = fx->lastViewSeq();
    XX_TEST_EXPECT_TRUE(seq > 0);

    fx->sendHello(seq > 0 ? seq - 1 : 0);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->syncCount() >= 1;
    }));
    if (auto sync = fx->recorder->sync(0)) {
        // 内存模式无持久化序号: 回退常规同步 (整体替换)
        XX_TEST_EXPECT_FALSE(sync->incremental);
    }
}

// ---------------------------------------------------------------------------
// 3. 重启后增量补拉: 序号跨进程 (会话重建) 仍然有效
// ---------------------------------------------------------------------------

asio::awaitable<void> test_incremental_after_restart() {
    const auto        root          = makeTempRoot();
    const std::string sid           = "sync-restart-session";
    uint64_t          seqAfterFirst = 0;
    {
        auto fx = co_await makeFixture(sid, root);
        co_await runOneTurn(fx, "before restart");
        seqAfterFirst = fx->lastViewSeq();
        XX_TEST_EXPECT_TRUE(seqAfterFirst > 0);
    }
    {
        // 新端点 (= 重启): 会话从库内恢复, 序号继续
        auto fx = co_await makeFixture(sid, root);
        // 会话加载是异步预热: 等它完成后再断言 (等价"重启后首次读取")
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->lastViewSeq() == seqAfterFirst;
        }));

        // 已持有全部历史: 空增量
        fx->sendHello(seqAfterFirst);
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->recorder->syncCount() >= 1;
        }));
        if (auto sync = fx->recorder->sync(0)) {
            XX_TEST_EXPECT_TRUE(sync->incremental);
            XX_TEST_EXPECT_EQ(sync->messages.size(), size_t{0});
            XX_TEST_EXPECT_EQ(sync->lastViewSeq, seqAfterFirst);
        }

        // 再跑一轮后补拉: 只回补新消息
        co_await runOneTurn(fx, "after restart");
        const uint64_t seqAfterSecond = fx->lastViewSeq();
        XX_TEST_EXPECT_TRUE(seqAfterSecond > seqAfterFirst);
        fx->sendHello(seqAfterFirst);
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->recorder->syncCount() >= 2;
        }));
        if (auto sync = fx->recorder->sync(1)) {
            XX_TEST_EXPECT_TRUE(sync->incremental);
            XX_TEST_EXPECT_EQ(sync->lastViewSeq, seqAfterSecond);
            XX_TEST_EXPECT_TRUE(!sync->messages.empty());
            // 补拉内容只含序号更大的消息 (不含客户端已持有的部分)
            bool onlyNew = true;
            for (const auto& m : sync->messages) {
                if (m.text.find("before restart") != std::string::npos) {
                    onlyNew = false;
                }
            }
            XX_TEST_EXPECT_TRUE(onlyNew);
        }
    }
    removeTempRoot(root);
}

// ---------------------------------------------------------------------------
// 4. 自动标题推送: 首条输入后的预览标题变化才推 session_title, 重复不变不推
// ---------------------------------------------------------------------------

asio::awaitable<void> test_auto_title_push() {
    const auto root = makeTempRoot();
    auto       fx   = co_await makeFixture("sync-auto-title", root);

    // 首轮对话: 首条用户消息写入时生成自动标题并立即推给客户端
    co_await runOneTurn(fx, "自动标题第一行\n第二行");
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->titleCount() >= 1;
    }));
    if (auto title = fx->recorder->title(0)) {
        XX_TEST_EXPECT_EQ(title->agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(title->sessionId, std::string{"sync-auto-title"});
        XX_TEST_EXPECT_EQ(title->title, std::string{"自动标题第一行"});
    }

    // 标题没变: 后续轮次不再重复推 (列表长度保持 1)
    co_await runOneTurn(fx, "第二轮不改标题");
    co_await waitFor([] {
        return false;
    }, 400);
    XX_TEST_EXPECT_EQ(fx->recorder->titleCount(), size_t{1});

    // 改名推新标题; publishTitle 同步更新已推值, 之后回合不会把旧标题再推一遍
    fx->clientT->send(agentxx::agent::WireMessage{agentxx::agent::WireRenameSession{
        .agentId   = "root",
        .sessionId = "sync-auto-title",
        .title     = "改名后的标题",
        .requestId     = ++fx->reqSeq,
    }});
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->titleCount() >= 2;
    }));
    if (auto title = fx->recorder->title(1)) {
        XX_TEST_EXPECT_EQ(title->title, std::string{"改名后的标题"});
    }
    co_await runOneTurn(fx, "改名后再跑一轮");
    co_await waitFor([] {
        return false;
    }, 400);
    XX_TEST_EXPECT_EQ(fx->recorder->titleCount(), size_t{2});

    removeTempRoot(root);
}

// ---------------------------------------------------------------------------
// 5. 自动标题在轮次结束前推送: 首条用户消息写入时就推 session_title,
//    收到轮次结果时标题已经到达; 轮末统计推送不再重复推
// ---------------------------------------------------------------------------

asio::awaitable<void> test_auto_title_before_turn_end() {
    const auto root = makeTempRoot();
    auto       fx   = co_await makeFixture("sync-title-early", root);

    co_await runOneTurn(fx, "首条输入就推标题");
    XX_TEST_EXPECT_TRUE(fx->recorder->hadTitleBeforeFirstTurnResult());
    XX_TEST_EXPECT_EQ(fx->recorder->titleCount(), size_t{1});
    if (auto title = fx->recorder->title(0)) {
        XX_TEST_EXPECT_EQ(title->sessionId, std::string{"sync-title-early"});
        XX_TEST_EXPECT_EQ(title->title, std::string{"首条输入就推标题"});
    }

    // 轮次结束后的统计推送不会再推一遍同一标题
    co_await waitFor([] {
        return false;
    }, 400);
    XX_TEST_EXPECT_EQ(fx->recorder->titleCount(), size_t{1});

    removeTempRoot(root);
}

// ---------------------------------------------------------------------------
// 6. 从会话库恢复的标题: 关注应答已带给客户端, 后续增量不再重复推同一标题
// ---------------------------------------------------------------------------

asio::awaitable<void> test_restored_title_not_repushed() {
    const auto        root = makeTempRoot();
    const std::string sid  = "sync-title-restored";
    {
        auto fx = co_await makeFixture(sid, root);
        co_await runOneTurn(fx, "重启前的标题");
    }
    {
        auto fx = co_await makeFixture(sid, root);
        // 会话从库里异步加载: 等加载完成后再跑一轮
        XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
            return fx->lastViewSeq() > 0;
        }));
        XX_TEST_EXPECT_EQ(fx->recorder->titleCount(), size_t{0});
        co_await runOneTurn(fx, "重启后的一轮");
        co_await waitFor([] {
            return false;
        }, 400);
        XX_TEST_EXPECT_EQ(fx->recorder->titleCount(), size_t{0});
    }
    removeTempRoot(root);
}

// ---------------------------------------------------------------------------
// 7. 关注空会话 (新建会话 / 还没写入消息): 照样回一份空同步
// ---------------------------------------------------------------------------

asio::awaitable<void> test_empty_session_focus_sync() {
    auto fx = co_await makeFixture("sync-empty-session");

    // 首次关注 (lastSeq = 0): 空快照, 不是增量
    XX_TEST_EXPECT_TRUE(fx->initialSync.has_value());
    if (fx->initialSync) {
        XX_TEST_EXPECT_EQ(fx->initialSync->sessionId, std::string{"sync-empty-session"});
        XX_TEST_EXPECT_FALSE(fx->initialSync->incremental);
        XX_TEST_EXPECT_TRUE(fx->initialSync->messages.empty());
        XX_TEST_EXPECT_EQ(fx->initialSync->fromIndex, uint64_t{0});
        XX_TEST_EXPECT_EQ(fx->initialSync->totalMessages, uint64_t{0});
        XX_TEST_EXPECT_EQ(fx->initialSync->lastViewSeq, uint64_t{0});
    }

    // 会话还没产出任何展示消息时再次关注: 同样回空快照
    fx->sendHello(0);
    XX_TEST_EXPECT_TRUE(co_await waitFor([&] {
        return fx->recorder->syncCount() >= 1;
    }));
    if (auto sync = fx->recorder->sync(0)) {
        XX_TEST_EXPECT_FALSE(sync->incremental);
        XX_TEST_EXPECT_TRUE(sync->messages.empty());
    }
}

// ---------------------------------------------------------------------------
// 8. 关注还没加载的持久化会话 (服务端新进程): 等会话加载完再推同步
//    - 会话历史要从会话库读, 没读完就推会把空会话当成结果推给客户端
// ---------------------------------------------------------------------------

asio::awaitable<void> test_focus_unloaded_persisted_session() {
    const auto        root = makeTempRoot();
    const std::string sid  = "sync-unloaded-session";
    {
        auto fx = co_await makeFixture(sid, root);
        co_await runOneTurn(fx, "persisted turn");
    }
    {
        // 新端点里会话还没加载: 夹具的首个关注请求应拿到库里的展示历史
        auto fx = co_await makeFixture(sid, root);
        XX_TEST_EXPECT_TRUE(fx->initialSync.has_value());
        if (fx->initialSync) {
            XX_TEST_EXPECT_FALSE(fx->initialSync->incremental);
            // 一轮对话至少留下用户消息与模型回复两条展示历史
            XX_TEST_EXPECT_TRUE(fx->initialSync->messages.size() >= 2);
            XX_TEST_EXPECT_EQ(
                fx->initialSync->totalMessages,
                static_cast<uint64_t>(fx->initialSync->messages.size())
            );
            bool hasUserText = false;
            for (const auto& m : fx->initialSync->messages) {
                if (m.text.find("persisted turn") != std::string::npos) {
                    hasUserText = true;
                    break;
                }
            }
            XX_TEST_EXPECT_TRUE(hasUserText);
        }
    }
    removeTempRoot(root);
}

} // namespace

asio::awaitable<TestResult> run_session_sync_tests() {
    g_sy_passed = 0;
    g_sy_failed = 0;

    EndpointIoScope endpointIoScope;
    co_await test_incremental_replay();
    co_await test_incremental_requires_store();
    co_await test_incremental_after_restart();
    co_await test_auto_title_push();
    co_await test_auto_title_before_turn_end();
    co_await test_restored_title_not_repushed();
    co_await test_empty_session_focus_sync();
    co_await test_focus_unloaded_persisted_session();
    co_return TestResult{g_sy_passed, g_sy_failed};
}

} // namespace test
} // namespace agentxx
