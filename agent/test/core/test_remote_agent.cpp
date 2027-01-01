#include "agentxx-test/core/test_remote_agent.h"
#include "agentxx-test/fixtures/llm_simulator.h" // 本地 LLM 模拟器 startDaSimServer/g_da_sim_*
#include "agentxx-test/fixtures/endpoint_fixture.h"
#include "agentxx-test/fixtures/coro_util.h"
#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/io/agent_io.h"
#include "agentxx/agent/io/channel_io_transport.h"
#include "agentxx/agent/io/delta_replay_buffer.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/io/ws_io_transport.h"
#include "agentxx/agent/model_registry.h"
#include "agentxx/control/agent_ws.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/ui_desc/interrupt_presets.h"
#include "utilxx/http_server.h"
#include "utilxx/ws_client.h"
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_remote_passed = 0;
int g_remote_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_remote_passed
#define XX_TEST_FAILED g_remote_failed

namespace agentxx {
namespace test {

// 原 agentxx::util 已拆分: 基础件在 utilxx_base, 重依赖工具在 utilxx
using namespace utilxx_base;
using namespace utilxx;
namespace io = agentxx::agent::io;

// ---------------------------------------------------------------------------
// 测试用 IO: 记录收到的 delta/sync/turnResult/contextStats
// ---------------------------------------------------------------------------

class TestIO : public agentxx::agent::ClientAgentIOBase {
public:

    std::vector<agentxx::agent::WireDelta> deltas;
    std::atomic<int>                       syncCount{0};
    std::atomic<int>                       turnResultCount{0};
    std::atomic<bool>                      lastTurnInterrupted{false};
    std::atomic<uint64_t>                  lastCtxTokens{0};
    std::atomic<uint64_t>                  lastMaxTokens{0};
    std::atomic<double>                    lastTps{0.0};
    std::atomic<uint64_t>                  lastPromptTokens{0};
    std::atomic<uint64_t>                  lastCompletionTokens{0};
    std::atomic<uint64_t>                  lastTotalTokens{0};
    std::atomic<uint64_t>                  lastCachedTokens{0};
    std::mutex                             mu;

    void onDelta(const agentxx::agent::WireDelta& delta) override {
        std::lock_guard<std::mutex> lock(mu);
        deltas.push_back(delta);
    }

    void onSync(const agentxx::agent::WireSyncPayload&) override {
        syncCount.fetch_add(1);
    }

    void onTurnResult(const agentxx::agent::WireTurnResult& r) override {
        turnResultCount.fetch_add(1);
        lastTurnInterrupted.store(r.interrupted);
    }

    void onContextStats(const agentxx::agent::WireContextStats& s) override {
        lastCtxTokens.store(s.contextTokens);
        lastMaxTokens.store(s.maxContextTokens);
        lastTps.store(s.tps);
        lastPromptTokens.store(s.promptTokens);
        lastCompletionTokens.store(s.completionTokens);
        lastTotalTokens.store(s.totalTokens);
        lastCachedTokens.store(s.cachedPromptTokens);
    }

    size_t deltaCount() {
        std::lock_guard<std::mutex> lock(mu);
        return deltas.size();
    }

    std::string deltaText(size_t i) {
        std::lock_guard<std::mutex> lock(mu);
        return i < deltas.size() ? deltas[i].text : std::string{};
    }
};

/// 等一段时间: 期间推进夹具 agent 的 io_context (端点与会话运行时都在它上面跑)
static asio::awaitable<void> testSleep(asio::any_io_executor ex, std::chrono::milliseconds d) {
    const auto deadline = std::chrono::steady_clock::now() + d;
    while (std::chrono::steady_clock::now() < deadline) {
        agentxx::test::pumpEndpointIos();
        asio::steady_timer t(ex);
        t.expires_after(std::chrono::milliseconds{1});
        utilxx_base::AsioErrorCode ec;
        co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
}

// ---------------------------------------------------------------------------
// WS 收发辅助 (服务端 handler 内使用)
// ---------------------------------------------------------------------------

static asio::awaitable<bool> wsSendJson(HttpServer::WsStream& ws, const utilxx_base::Json& j) {
    auto s = j.dump();
    ws.text(true);
    utilxx_base::AsioErrorCode ec;
    co_await ws.async_write(asio::buffer(s), asio::redirect_error(asio::use_awaitable, ec));
    co_return !ec;
}

static asio::awaitable<std::optional<utilxx_base::Json>> wsRecvJson(HttpServer::WsStream& ws) {
    boost::beast::flat_buffer  buf;
    utilxx_base::AsioErrorCode ec;
    co_await ws.async_read(buf, asio::redirect_error(asio::use_awaitable, ec));
    if (ec) {
        co_return std::nullopt;
    }
    try {
        co_return utilxx_base::Json::parse(boost::beast::buffers_to_string(buf.data()));
    } catch (const std::exception&) {
        co_return std::nullopt;
    }
}

static uint16_t startServerAndWait(HttpServer& server, std::thread& th) {
    th = std::thread([&server]() {
        server.start();
    });
    for (int i = 0; i < 100; ++i) {
        auto port = server.port();
        if (port != 0) {
            return port;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return 0;
}

// ---------------------------------------------------------------------------
// 服务端 handler 里用的 JSON 构造辅助 (按 v6 协议直接构造消息再序列化)
// ---------------------------------------------------------------------------

namespace twire {

inline utilxx_base::Json toJson(const agentxx::agent::WireMessage& m) {
    return utilxx_base::Json::parse(agentxx::agent::io::serialize(m));
}

inline utilxx_base::Json helloAck(bool ok, int version = agentxx::agent::WireProtocol::kVersion) {
    agentxx::agent::WireHelloAck ack;
    ack.ok              = ok;
    ack.protocolVersion = version;
    ack.capabilities    = agentxx::agent::serverWireCapabilities();
    return toJson(agentxx::agent::WireMessage{std::move(ack)});
}

inline utilxx_base::Json helloAckEx(
    bool        ok,
    std::string error,
    int         version = agentxx::agent::WireProtocol::kVersion
) {
    agentxx::agent::WireHelloAck ack;
    ack.ok              = ok;
    ack.error           = std::move(error);
    ack.protocolVersion = version;
    ack.capabilities    = agentxx::agent::serverWireCapabilities();
    return toJson(agentxx::agent::WireMessage{std::move(ack)});
}

inline utilxx_base::Json delta(const agentxx::agent::WireDelta& d) {
    return toJson(agentxx::agent::WireMessage{d});
}

inline utilxx_base::Json turnResult(
    const std::string& sessionId,
    bool               hasError,
    std::string        error,
    bool               interrupted
) {
    agentxx::agent::WireTurnResult r;
    r.agentId      = "root";
    r.sessionId    = sessionId;
    r.hasError     = hasError;
    r.errorMessage = std::move(error);
    r.interrupted  = interrupted;
    return toJson(agentxx::agent::WireMessage{std::move(r)});
}

inline utilxx_base::Json contextStats(const agentxx::agent::WireContextStats& s) {
    return toJson(agentxx::agent::WireMessage{s});
}

inline utilxx_base::Json sync(const agentxx::agent::WireSyncPayload& p) {
    return toJson(agentxx::agent::WireMessage{p});
}

} // namespace twire


// ---------------------------------------------------------------------------
// 2. WsAgentIOTransport 回环 (client <-> echo server)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_transport_loopback() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/echo", [](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        // 先回应 helloAck 完成握手, 之后 echo
        auto hello = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            twire::helloAck(true)
        );
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            co_await wsSendJson(ws, *j);
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/echo";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{10};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);

    // 连接阶段: 握手前为 unhandshaken
    XX_TEST_EXPECT_TRUE(transport->stage() == agentxx::agent::WireConnectionStage::Unhandshaken);

    agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);
    // 握手成功且已带 sessionId: ready
    XX_TEST_EXPECT_TRUE(transport->stage() == agentxx::agent::WireConnectionStage::Ready);

    if (ok) {
        agentxx::agent::WireUserInput input;
        input.agentId   = "root";
        input.sessionId = "session";
        input.text      = "ping";
        transport->send(agentxx::agent::WireMessage{input});

        auto recvMsg = co_await transport->recv();
        XX_TEST_EXPECT_TRUE(recvMsg.has_value());
        if (recvMsg) {
            auto* ui = std::get_if<agentxx::agent::WireUserInput>(&*recvMsg);
            XX_TEST_EXPECT_TRUE(ui != nullptr);
            if (ui) {
                XX_TEST_EXPECT_EQ(ui->text, std::string("ping"));
            }
        }
    }
    transport->close();
    // 关闭后进入 draining (不再受理新请求)
    XX_TEST_EXPECT_TRUE(transport->stage() == agentxx::agent::WireConnectionStage::Draining);

    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 3. 客户端握手 + 一轮对话 (WsAgentIOTransport + TestIO vs fake server)
// ---------------------------------------------------------------------------

static asio::awaitable<void> fakeAgentHandler(HttpServer::WsStream& ws) {
    auto hello = co_await wsRecvJson(ws);
    if (!hello) {
        co_return;
    }
    // 与真实服务端同语义: 版本不在 [kMinVersion, kVersion] 内明确拒绝 (判定与原因文案
    // 和服务端共用一份 `WireProtocol::checkVersion`), 并在应答里声明本端版本与能力
    // —— 客户端据此判断可用功能
    const auto clientVersion = static_cast<int>(hello->value("protocolVersion", int64_t{0}));
    const auto versionCheck  = agentxx::agent::WireProtocol::checkVersion(clientVersion);
    if (versionCheck != agentxx::agent::WireProtocol::VersionCheck::Ok) {
        co_await wsSendJson(
            ws,
            twire::helloAckEx(
                false,
                agentxx::agent::WireProtocol::versionRejectReason(versionCheck, clientVersion)
            )
        );
        co_return;
    }
    bool ok = (hello->value("token", std::string{}) == "test-token");
    co_await wsSendJson(ws, twire::helloAckEx(ok, ok ? std::string{} : std::string{"invalid token"}));
    if (!ok) {
        co_return;
    }
    for (;;) {
        auto j = co_await wsRecvJson(ws);
        if (!j) {
            co_return;
        }
        auto t = io::msgType(*j);
        if (t == io::MsgType::UserInput) {
            agentxx::agent::WireDelta d;
            d.type = agentxx::agent::WireDelta::Type::TextToken;
            d.seq  = 1;
            d.text = "hello from server";
            co_await wsSendJson(ws, twire::delta(d));
            co_await wsSendJson(
                ws,
                twire::turnResult(j->value("sessionId", std::string{}), false, "", false)
            );
        } else if (t == io::MsgType::Ping) {
            co_await wsSendJson(ws, io::makePong(j->value("t", int64_t{0})));
        }
    }
}

// 老服务端: 握手回 ok=true, 但声明一个低于 `kMinVersion` 的协议版本
// (老版本服务端不做版本协商, 只会把自己的版本回过来)
static asio::awaitable<void> fakeOldServerHandler(HttpServer::WsStream& ws) {
    auto hello = co_await wsRecvJson(ws);
    if (!hello) {
        co_return;
    }
    co_await wsSendJson(
        ws,
        twire::helloAckEx(true, std::string{}, agentxx::agent::WireProtocol::kMinVersion - 1)
    );
    co_return;
}

static asio::awaitable<void> test_remote_client_handshake() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", fakeAgentHandler);
    // 老服务端: 接受握手, 但应答里声明一个低于 `kMinVersion` 的版本 ——
    // 客户端必须自己拒绝 (老服务端会按旧规则理解请求/数据)
    server.enableWebSocket("/agent-old", fakeOldServerHandler);

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    // ----- 正确 token: 握手成功 + 一轮对话 -----
    {
        agentxx::agent::WsAgentIOTransport::Config cfg;
        cfg.heartbeatInterval = std::chrono::seconds{60};
        utilxx::WsClientConfig wsCfg;
        wsCfg.recvTimeout = std::chrono::seconds{10};

        auto transport = std::make_shared<agentxx::agent::WsAgentIOTransport>(
            ex,
            url,
            "test-token",
            cfg,
            wsCfg
        );
        auto io = std::make_shared<TestIO>();
        io->setTransport(transport);

        agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
        bool                      ok = co_await transport->connect(hello);
        XX_TEST_EXPECT_TRUE(ok);
        // 服务端在 HelloAck 里回传协议版本与能力声明
        if (auto ack = transport->lastHelloAck(); ack.has_value()) {
            XX_TEST_EXPECT_TRUE(ack->ok);
            XX_TEST_EXPECT_EQ(ack->protocolVersion, agentxx::agent::WireProtocol::kVersion);
            XX_TEST_EXPECT_GE(ack->capabilities.size(), size_t{1});
        } else {
            XX_TEST_EXPECT_TRUE(false);
        }

        if (ok) {
            asio::co_spawn(
                ex,
                keepAliveRun([io]() -> asio::awaitable<void> {
                    co_await io->runTransportLoop();
                }),
                asio::detached
            );

            io->sendToPeer(agentxx::agent::WireUserInput{
        .agentId   = "root",
        .sessionId = "session",
        .text      = "hi",
    });
            co_await testSleep(ex, std::chrono::milliseconds{500});

            XX_TEST_EXPECT_TRUE(io->deltaCount() > 0);
            if (io->deltaCount() > 0) {
                XX_TEST_EXPECT_EQ(io->deltaText(0), std::string("hello from server"));
            }
            XX_TEST_EXPECT_TRUE(io->turnResultCount.load() > 0);
        }
        transport->close();
    }

    // ----- 错误 token: 握手失败 -----
    {
        agentxx::agent::WsAgentIOTransport::Config cfg;
        cfg.heartbeatInterval = std::chrono::seconds{60};
        cfg.authTimeout       = std::chrono::seconds{3};
        utilxx::WsClientConfig wsCfg;
        wsCfg.recvTimeout = std::chrono::seconds{5};

        auto transport = std::make_shared<agentxx::agent::WsAgentIOTransport>(
            ex,
            url,
            "wrong-token",
            cfg,
            wsCfg
        );
        agentxx::agent::WireHello hello{"wrong-token", agentxx::agent::WireProtocol::kVersion, {}};
        bool                      ok = co_await transport->connect(hello);
        XX_TEST_EXPECT_FALSE(ok);
        transport->close();
    }

    // ----- 老客户端 (未声明协议版本, 解析为 0): 低于 kMinVersion, 明确拒绝 -----
    // 老客户端按旧规则理解数据 (只看结果文本前缀判断工具成败), 继续跑会得到错误结论
    {
        agentxx::agent::WsAgentIOTransport::Config cfg;
        cfg.heartbeatInterval = std::chrono::seconds{60};
        cfg.authTimeout       = std::chrono::seconds{3};
        utilxx::WsClientConfig wsCfg;
        wsCfg.recvTimeout = std::chrono::seconds{5};

        auto transport = std::make_shared<agentxx::agent::WsAgentIOTransport>(
            ex,
            url,
            "test-token",
            cfg,
            wsCfg
        );
        agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
        hello.protocolVersion = 0; // 老客户端: 不带版本号
        hello.capabilities.clear();
        bool ok = co_await transport->connect(hello);
        XX_TEST_EXPECT_FALSE(ok);
        if (auto ack = transport->lastHelloAck(); ack.has_value()) {
            XX_TEST_EXPECT_FALSE(ack->ok);
            XX_TEST_EXPECT_TRUE(ack->error.find("older") != std::string::npos);
            XX_TEST_EXPECT_EQ(ack->protocolVersion, agentxx::agent::WireProtocol::kVersion);
            XX_TEST_EXPECT_GE(ack->capabilities.size(), size_t{1});
        } else {
            XX_TEST_EXPECT_TRUE(false);
        }
        transport->close();
    }

    // ----- 协议版本高于服务端: 明确拒绝 (不静默降级) -----
    {
        agentxx::agent::WsAgentIOTransport::Config cfg;
        cfg.heartbeatInterval = std::chrono::seconds{60};
        cfg.authTimeout       = std::chrono::seconds{3};
        utilxx::WsClientConfig wsCfg;
        wsCfg.recvTimeout = std::chrono::seconds{5};

        auto transport = std::make_shared<agentxx::agent::WsAgentIOTransport>(
            ex,
            url,
            "test-token",
            cfg,
            wsCfg
        );
        agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
        hello.protocolVersion = agentxx::agent::WireProtocol::kVersion + 1;
        bool ok               = co_await transport->connect(hello);
        XX_TEST_EXPECT_FALSE(ok);
        if (auto ack = transport->lastHelloAck(); ack.has_value()) {
            XX_TEST_EXPECT_FALSE(ack->ok);
            XX_TEST_EXPECT_TRUE(ack->error.find("newer") != std::string::npos);
            XX_TEST_EXPECT_EQ(ack->protocolVersion, agentxx::agent::WireProtocol::kVersion);
        } else {
            XX_TEST_EXPECT_TRUE(false);
        }
        transport->close();
    }

    // ----- 服务端版本过老: 客户端自己拒绝 (老服务端按旧规则理解数据) -----
    {
        agentxx::agent::WsAgentIOTransport::Config cfg;
        cfg.heartbeatInterval = std::chrono::seconds{60};
        cfg.authTimeout       = std::chrono::seconds{3};
        utilxx::WsClientConfig wsCfg;
        wsCfg.recvTimeout = std::chrono::seconds{5};

        auto transport = std::make_shared<agentxx::agent::WsAgentIOTransport>(
            ex,
            "ws://127.0.0.1:" + std::to_string(port) + "/agent-old",
            "test-token",
            cfg,
            wsCfg
        );
        agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
        bool                      ok = co_await transport->connect(hello);
        // 服务端回 ok=true, 但版本低于 kMinVersion: 握手仍按失败处理
        XX_TEST_EXPECT_FALSE(ok);
        if (auto ack = transport->lastHelloAck(); ack.has_value()) {
            XX_TEST_EXPECT_FALSE(ack->ok);
            XX_TEST_EXPECT_TRUE(ack->error.find("older") != std::string::npos);
            XX_TEST_EXPECT_TRUE(ack->error.find("remote program") != std::string::npos);
        } else {
            XX_TEST_EXPECT_TRUE(false);
        }
        transport->close();
    }

    server.stop();
    th.join();
}

/// 最小 agent: 不打网络, 只用于把根挂到端点上 (用例自己驱动会话状态)
static std::shared_ptr<agentxx::agent::BaseAgent> makeBareAgent() {
    auto cfg                = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl      = "http://127.0.0.1:1";
    cfg->model.apiKey       = "EMPTY";
    cfg->model.modelName    = "test-model";
    cfg->enableSessionStore = false;
    return std::make_shared<agentxx::agent::BaseAgent>(cfg);
}

// ---------------------------------------------------------------------------
// 4. delta 环形缓冲 + 增量重放 (关注会话时带 lastSeq)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_replay() {
    auto agent = makeBareAgent();
    co_await agent->init();
    auto fx = EndpointFixture::create(agent, /*deltaBufferCap=*/100);
    auto ep = fx->endpoint()->findAgentEndpointForTest("root");
    XX_TEST_EXPECT_TRUE(ep != nullptr);
    if (!ep) {
        co_return;
    }
    auto rt = ep->getOrCreateSession("session");
    XX_TEST_EXPECT_TRUE(rt != nullptr);
    if (!rt) {
        co_return;
    }

    // 产出 5 条 delta: 逐条写入重放缓冲
    for (uint64_t s = 1; s <= 5; ++s) {
        agentxx::agent::WireDelta d;
        d.type = agentxx::agent::WireDelta::Type::TextToken;
        d.seq  = s;
        d.text = "t" + std::to_string(s);
        rt->publishFromSession(std::move(d));
    }

    // 另一条连接声明已持有到 seq=3 -> 只补 seq 4,5
    auto peer = fx->addConnection();
    peer->hello();
    peer->focus("session", /*historyTail=*/0, "en", /*lastSeq=*/3);

    auto d4 = co_await peer->waitFor<agentxx::agent::WireDelta>(
        [](const agentxx::agent::WireDelta& d) {
            return d.seq == 4;
        },
        3000
    );
    auto d5 = co_await peer->waitFor<agentxx::agent::WireDelta>(
        [](const agentxx::agent::WireDelta& d) {
            return d.seq == 5;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(d4);
    XX_TEST_EXPECT_HAS_VALUE(d5);

    fx->close();
    peer->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 5. 缓冲过旧 -> 回退完整 Sync
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_replay_fallback() {
    auto agent = makeBareAgent();
    co_await agent->init();
    // 缓冲只留 3 条
    auto fx = EndpointFixture::create(agent, /*deltaBufferCap=*/3);
    auto ep = fx->endpoint()->findAgentEndpointForTest("root");
    XX_TEST_EXPECT_TRUE(ep != nullptr);
    if (!ep) {
        co_return;
    }
    auto rt = ep->getOrCreateSession("session");
    XX_TEST_EXPECT_TRUE(rt != nullptr);
    if (!rt) {
        co_return;
    }

    for (uint64_t s = 1; s <= 10; ++s) {
        agentxx::agent::WireDelta d;
        d.type = agentxx::agent::WireDelta::Type::TextToken;
        d.seq  = s;
        d.text = "t" + std::to_string(s);
        rt->publishFromSession(std::move(d));
    }

    // lastSeq=2 -> 缓冲只留 8,9,10; 2+1=3 < 8 -> 回退完整 Sync
    auto peer = fx->addConnection();
    peer->hello();
    peer->focus("session", /*historyTail=*/0, "en", /*lastSeq=*/2);

    auto sync = co_await peer->waitFor<agentxx::agent::WireSyncPayload>(
        [](const agentxx::agent::WireSyncPayload&) {
            return true;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(sync);
    // 不回放 delta
    XX_TEST_EXPECT_EQ(peer->countOf<agentxx::agent::WireDelta>(), size_t{0});

    fx->close();
    peer->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 客户端记录的序号超过服务端当前 seq -> 回退完整 Sync
//   - 服务端进程重启/会话重建后 seq 从 0 重新计数, 而客户端仍带旧序号 (如 100)
//   - 如果只判 "缓冲最旧序号 > 客户端序号" 才回退: 客户端序号高于缓冲尾时返回**空增量**,
//     客户端既收不到 sync 也收不到 delta → 重连成功后界面永不刷新
//   - 当前设计: 客户端序号超过缓冲尾 -> 回退完整 Sync (客户端据 sync.deltaSeq 重置序号)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_seq_regression_fallback() {
    auto agent = makeBareAgent();
    co_await agent->init();
    auto fx = EndpointFixture::create(agent, /*deltaBufferCap=*/100);
    auto ep = fx->endpoint()->findAgentEndpointForTest("root");
    XX_TEST_EXPECT_TRUE(ep != nullptr);
    if (!ep) {
        co_return;
    }
    auto rt = ep->getOrCreateSession("session");
    XX_TEST_EXPECT_TRUE(rt != nullptr);
    if (!rt) {
        co_return;
    }

    for (uint64_t s = 1; s <= 5; ++s) {
        agentxx::agent::WireDelta d;
        d.type = agentxx::agent::WireDelta::Type::TextToken;
        d.seq  = s;
        d.text = "t" + std::to_string(s);
        rt->publishFromSession(std::move(d));
    }

    // 客户端仍带着旧序号 100 (大于服务端当前 seq) -> 回退完整 Sync, 不能回空增量
    auto peer = fx->addConnection();
    peer->hello();
    peer->focus("session", /*historyTail=*/0, "en", /*lastSeq=*/100);

    auto sync = co_await peer->waitFor<agentxx::agent::WireSyncPayload>(
        [](const agentxx::agent::WireSyncPayload&) {
            return true;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(sync);
    XX_TEST_EXPECT_EQ(peer->countOf<agentxx::agent::WireDelta>(), size_t{0});

    fx->close();
    peer->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 6. 请求级超时 (中断询问无响应 -> 超时返回, 待处理列表清空, 提示行记为已超时)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_interrupt_timeout() {
    auto agent = makeBareAgent();
    co_await agent->init();
    auto fx = EndpointFixture::create(agent);
    // 中断等待超时 300ms: 在会话运行时创建之前写进端点配置
    agentxx::agent::EndpointConfig epCfg;
    epCfg.interruptTimeout = std::chrono::milliseconds{300};
    fx->host()->setEndpointConfig(epCfg);

    fx->hello();
    fx->focus("session", /*historyTail=*/0);
    // 中断提示行写在会话的展示历史里: 先把会话对象建出来
    auto sess = agent->agentContext->sessions->getOrCreate("session");
    XX_TEST_EXPECT_TRUE(sess != nullptr);
    auto rt = fx->endpoint()->findSessionRuntime("root", "session");
    XX_TEST_EXPECT_TRUE(rt != nullptr);
    if (!rt) {
        co_return;
    }

    // 中断参数带 UI 描述 (中断结果文本与列表项里的概要会用到)
    agentxx::middleware::InterruptUi ui;
    ui.blocks.push_back(agentxx::middleware::preset::textBlock("Proceed?"));
    ui.blocks.push_back(agentxx::middleware::preset::submitBlock());
    const std::string argJson = utilxx_base::Json{
        {"name", "ask"},
        {"arg", utilxx_base::Json::object()},
        {"resultId", ""},
        {"ui", ui.toJson()},
    }.dump();

    auto start   = std::chrono::steady_clock::now();
    // requestInterrupt 等的是跑在 agent io_context 上的超时定时器: 等它时要推进它
    auto result  = co_await fx->awaitPumping<utilxx_base::Json>([&]() -> asio::awaitable<utilxx_base::Json> {
        co_return co_await rt->requestInterrupt(rt->sessionId(), "node", "val", argJson);
    });
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start
    );

    XX_TEST_EXPECT_TRUE(result.is_array());
    XX_TEST_EXPECT_TRUE(elapsed.count() >= 250 && elapsed.count() < 3000);

    // 连接收到全量待处理中断列表: 中断入表时有一条, 超时后列表清空
    auto list = co_await fx->waitFor<agentxx::agent::WirePendingInterrupts>(
        [](const agentxx::agent::WirePendingInterrupts& l) {
            return !l.items.empty();
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(list);
    int64_t interruptId = 0;
    if (list && !list->items.empty()) {
        interruptId = list->items[0].interruptId;
        XX_TEST_EXPECT_EQ(list->items[0].sessionId, std::string{"session"});
        XX_TEST_EXPECT_EQ(list->items[0].node, std::string{"node"});
        XX_TEST_EXPECT_EQ(list->items[0].handle, std::string{"ask"});
        XX_TEST_EXPECT_TRUE(list->items[0].deadlineMs > list->items[0].createdAtMs);
    }
    const uint64_t afterAdd = list ? list->revision : 0;
    auto cleared = co_await fx->waitFor<agentxx::agent::WirePendingInterrupts>(
        [afterAdd](const agentxx::agent::WirePendingInterrupts& l) {
            return l.revision > afterAdd && l.items.empty();
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(cleared);

    // 超时也是服务端结算提示行: 询问时等待中, 超时后同一条变已超时并折叠
    if (sess) {
        const auto rows = sess->viewWindow();
        XX_TEST_EXPECT_EQ(rows.size(), size_t{1});
        if (!rows.empty() && rows[0].tip && rows[0].tip->interrupt) {
            XX_TEST_EXPECT_EQ(rows[0].role, agentxx::agent::ViewMessage::Role::Tip);
            XX_TEST_EXPECT_EQ(rows[0].tip->interrupt->interruptId, interruptId);
            XX_TEST_EXPECT_EQ(rows[0].tip->interrupt->node, std::string{"node"});
            XX_TEST_EXPECT_TRUE(
                rows[0].tip->interrupt->status
                == agentxx::agent::ViewMessage::TipInterruptStatus::Timeout
            );
            XX_TEST_EXPECT_TRUE(rows[0].collapsed);
        } else {
            XX_TEST_EXPECT_TRUE(false);
        }
    }

    fx->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 6b. 中断提示行由服务端写入与结算
//     - 询问: insert_message 一条等待中的提示行, 并推送待处理列表
//     - 应答: update_message 覆盖同一行 (已处理 + 结果文本 + 折叠)
//     - 取消: 应答带 canceled 标志, 行记为已取消
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_interrupt_row_lifecycle() {
    auto ex    = co_await asio::this_coro::executor;
    auto agent = makeBareAgent();
    co_await agent->init();
    auto fx = EndpointFixture::create(agent);
    agentxx::agent::EndpointConfig epCfg;
    epCfg.interruptTimeout = std::chrono::seconds{10};
    fx->host()->setEndpointConfig(epCfg);

    fx->hello();
    fx->focus("interrupt-rows", /*historyTail=*/0);
    // 中断提示行写在会话的展示历史里: 先把会话对象建出来
    auto sess = agent->agentContext->sessions->getOrCreate("interrupt-rows");
    XX_TEST_EXPECT_TRUE(sess != nullptr);
    auto rt = fx->endpoint()->findSessionRuntime("root", "interrupt-rows");
    XX_TEST_EXPECT_TRUE(rt != nullptr);
    if (!sess || !rt) {
        fx->close();
        co_return;
    }
    // 提示行的增量经会话的 io 发出 (产品里由 runTurnAsync 在轮次开始时设为会话运行时;
    // 这个用例不跑轮次, 直接把运行时交给会话, 与产品里询问时的状态一致)
    sess->io = rt;

    agentxx::middleware::InterruptUi ui;
    ui.blocks.push_back(agentxx::middleware::preset::textBlock("Allow write?"));
    ui.blocks.push_back(agentxx::middleware::preset::textControl("path", "Path", {}, "/tmp/a.txt"));
    ui.blocks.push_back(agentxx::middleware::preset::submitBlock());
    const std::string argJson = utilxx_base::Json{
        {"name", "ask"},
        {"arg", utilxx_base::Json::object()},
        {"resultId", ""},
        {"ui", ui.toJson()},
    }.dump();

    // ---- 1. 提交 ----
    auto done   = std::make_shared<bool>(false);
    auto result = std::make_shared<utilxx_base::Json>();
    asio::co_spawn(
        ex,
        keepAliveRun([rt, argJson, done, result]() -> asio::awaitable<void> {
            *result = co_await rt->requestInterrupt(rt->sessionId(), "ask", "v", argJson);
            *done   = true;
            co_return;
        }),
        asio::detached
    );

    // 待处理列表里有这条中断
    auto list = co_await fx->waitFor<agentxx::agent::WirePendingInterrupts>(
        [](const agentxx::agent::WirePendingInterrupts& l) {
            return !l.items.empty();
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(list);
    const int64_t requestId = (list && !list->items.empty()) ? list->items[0].interruptId : 0;
    XX_TEST_EXPECT_TRUE(requestId > 0);
    if (list && !list->items.empty()) {
        XX_TEST_EXPECT_EQ(list->items[0].sessionId, std::string{"interrupt-rows"});
        XX_TEST_EXPECT_EQ(list->items[0].node, std::string{"ask"});
        XX_TEST_EXPECT_EQ(list->items[0].handle, std::string{"ask"});
    }

    // 提示行先到: insert_message (等待中, 不可点击的提示)
    auto ins = co_await fx->waitFor<agentxx::agent::WireDelta>(
        [requestId](const agentxx::agent::WireDelta& d) {
            return d.type == agentxx::agent::WireDelta::Type::InsertMessage && d.message
                   && d.message->role == agentxx::agent::ViewMessage::Role::Tip
                   && d.message->tip && d.message->tip->interrupt
                   && d.message->tip->interrupt->interruptId == requestId;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(ins);
    if (ins && ins->message && ins->message->tip && ins->message->tip->interrupt) {
        XX_TEST_EXPECT_FALSE(ins->message->id.empty());
        XX_TEST_EXPECT_TRUE(
            ins->message->tip->interrupt->status
            == agentxx::agent::ViewMessage::TipInterruptStatus::Pending
        );
    } else {
        XX_TEST_EXPECT_TRUE(false);
    }
    {
        const auto rows = sess->viewWindow();
        XX_TEST_EXPECT_EQ(rows.size(), size_t{1});
        if (!rows.empty() && rows[0].tip && rows[0].tip->interrupt) {
            XX_TEST_EXPECT_EQ(rows[0].role, agentxx::agent::ViewMessage::Role::Tip);
            XX_TEST_EXPECT_EQ(rows[0].tip->interrupt->interruptId, requestId);
            XX_TEST_EXPECT_TRUE(
                rows[0].tip->interrupt->status
                == agentxx::agent::ViewMessage::TipInterruptStatus::Pending
            );
        } else {
            XX_TEST_EXPECT_TRUE(false);
        }
    }

    // 应答: {"values": {"path": "/tmp/b.txt"}}
    agentxx::agent::WireInterruptResponse resp;
    resp.agentId     = "root";
    resp.sessionId   = "interrupt-rows";
    resp.interruptId = requestId;
    resp.result      = agentxx::middleware::makeInterruptResult(
        utilxx_base::Json{{"path", "/tmp/b.txt"}}
    );
    resp.requestId = fx->nextReqId();
    fx->send(agentxx::agent::WireMessage{std::move(resp)});
    co_await testSleep(ex, std::chrono::milliseconds{100});
    XX_TEST_EXPECT_TRUE(*done);
    if (result->is_object()) {
        XX_TEST_EXPECT_EQ(
            (*result)["values"]["path"].get<std::string>(),
            std::string{"/tmp/b.txt"}
        );
    } else {
        XX_TEST_EXPECT_TRUE(false);
    }

    auto upd = co_await fx->waitFor<agentxx::agent::WireDelta>(
        [requestId](const agentxx::agent::WireDelta& d) {
            return d.type == agentxx::agent::WireDelta::Type::UpdateMessage && d.message
                   && d.message->role == agentxx::agent::ViewMessage::Role::Tip
                   && d.message->tip && d.message->tip->interrupt
                   && d.message->tip->interrupt->interruptId == requestId;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(upd);
    if (upd && upd->message && upd->message->tip && upd->message->tip->interrupt) {
        XX_TEST_EXPECT_TRUE(
            upd->message->tip->interrupt->status
            == agentxx::agent::ViewMessage::TipInterruptStatus::Handled
        );
        XX_TEST_EXPECT_TRUE(upd->message->collapsed);
        XX_TEST_EXPECT_TRUE(
            upd->message->tip->interrupt->resultText.find("Path: /tmp/b.txt")
            != std::string::npos
        );
    } else {
        XX_TEST_EXPECT_TRUE(false);
    }
    // 同一条提示行按 id 原地覆盖 (会话历史里仍是 1 条)
    {
        const auto rows = sess->viewWindow();
        XX_TEST_EXPECT_EQ(rows.size(), size_t{1});
        if (!rows.empty() && rows[0].tip && rows[0].tip->interrupt) {
            XX_TEST_EXPECT_TRUE(
                rows[0].tip->interrupt->status
                == agentxx::agent::ViewMessage::TipInterruptStatus::Handled
            );
            XX_TEST_EXPECT_TRUE(rows[0].collapsed);
            XX_TEST_EXPECT_TRUE(
                rows[0].tip->interrupt->resultText.find("Path: /tmp/b.txt") != std::string::npos
            );
        }
    }

    // ---- 2. 取消: 应答带 canceled 标志, 行记为已取消 ----
    done   = std::make_shared<bool>(false);
    result = std::make_shared<utilxx_base::Json>();
    asio::co_spawn(
        ex,
        keepAliveRun([rt, argJson, done, result]() -> asio::awaitable<void> {
            *result = co_await rt->requestInterrupt(rt->sessionId(), "ask", "v", argJson);
            *done   = true;
            co_return;
        }),
        asio::detached
    );
    auto list2 = co_await fx->waitFor<agentxx::agent::WirePendingInterrupts>(
        [](const agentxx::agent::WirePendingInterrupts& l) {
            return !l.items.empty();
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(list2);
    const int64_t requestId2 = (list2 && !list2->items.empty()) ? list2->items[0].interruptId : 0;
    XX_TEST_EXPECT_TRUE(requestId2 != requestId);
    {
        const auto rows = sess->viewWindow();
        XX_TEST_EXPECT_EQ(rows.size(), size_t{2});
        if (rows.size() == 2 && rows[1].tip && rows[1].tip->interrupt) {
            XX_TEST_EXPECT_TRUE(
                rows[1].tip->interrupt->status
                == agentxx::agent::ViewMessage::TipInterruptStatus::Pending
            );
        }
    }

    agentxx::agent::WireInterruptResponse cancelResp;
    cancelResp.agentId     = "root";
    cancelResp.sessionId   = "interrupt-rows";
    cancelResp.interruptId = requestId2;
    cancelResp.result      = utilxx_base::Json::object();
    cancelResp.requestId       = fx->nextReqId();
    cancelResp.canceled    = true;
    fx->send(agentxx::agent::WireMessage{std::move(cancelResp)});
    co_await testSleep(ex, std::chrono::milliseconds{100});
    XX_TEST_EXPECT_TRUE(*done);
    {
        const auto rows = sess->viewWindow();
        XX_TEST_EXPECT_EQ(rows.size(), size_t{2});
        if (rows.size() == 2 && rows[1].tip && rows[1].tip->interrupt) {
            XX_TEST_EXPECT_TRUE(
                rows[1].tip->interrupt->status
                == agentxx::agent::ViewMessage::TipInterruptStatus::Canceled
            );
            XX_TEST_EXPECT_TRUE(rows[1].collapsed);
        }
    }

    fx->close();
    co_return;
}
// ---------------------------------------------------------------------------
// 7. grace period 断线 -> 宽限期满失败挂起请求
//    (需显式打开 stopWhenAllClientsDisconnected; 默认断线不停止会话见下一用例)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_grace() {
    auto ex    = co_await asio::this_coro::executor;
    auto agent = makeBareAgent();
    co_await agent->init();
    auto fx = EndpointFixture::create(agent);
    agentxx::agent::EndpointConfig epCfg;
    epCfg.stopWhenAllClientsDisconnected = true;
    epCfg.gracePeriod                    = std::chrono::milliseconds{200};
    epCfg.interruptTimeout               = std::chrono::seconds{10};
    fx->host()->setEndpointConfig(epCfg);

    fx->hello();
    fx->focus("session", /*historyTail=*/0);
    auto rt = fx->endpoint()->findSessionRuntime("root", "session");
    XX_TEST_EXPECT_TRUE(rt != nullptr);
    if (!rt) {
        co_return;
    }
    rt->setTurnActiveForTest(true);

    auto done = std::make_shared<bool>(false);
    asio::co_spawn(
        ex,
        keepAliveRun([rt, done]() -> asio::awaitable<void> {
            co_await rt->requestInterrupt(rt->sessionId(), "node", "val", "{}");
            *done = true;
            co_return;
        }),
        asio::detached
    );

    co_await testSleep(ex, std::chrono::milliseconds{50});
    XX_TEST_EXPECT_FALSE(*done);

    // 关闭连接模拟断线 -> 启动 grace (200ms); 期满无重连 -> 取消轮次并结束挂起请求
    fx->close();
    co_await testSleep(ex, std::chrono::milliseconds{500});

    XX_TEST_EXPECT_TRUE(*done);
    co_return;
}

// ---------------------------------------------------------------------------
// 7b. 默认 (stopWhenAllClientsDisconnected 关闭) 断线不停止会话
//     - 全部客户端断开后挂起的中断保持等待, 宽限期过去也不取消
//     - 迟到应答仍能结束本次等待
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_disconnect_keeps_running() {
    auto ex    = co_await asio::this_coro::executor;
    auto agent = makeBareAgent();
    co_await agent->init();
    auto fx = EndpointFixture::create(agent);
    agentxx::agent::EndpointConfig epCfg;
    epCfg.gracePeriod      = std::chrono::milliseconds{50};
    epCfg.interruptTimeout = std::chrono::seconds{10};
    XX_TEST_EXPECT_FALSE(epCfg.stopWhenAllClientsDisconnected);
    fx->host()->setEndpointConfig(epCfg);

    fx->hello();
    fx->focus("session-keep-running", /*historyTail=*/0);
    auto rt = fx->endpoint()->findSessionRuntime("root", "session-keep-running");
    XX_TEST_EXPECT_TRUE(rt != nullptr);
    if (!rt) {
        co_return;
    }
    rt->setTurnActiveForTest(true);

    auto done = std::make_shared<bool>(false);
    asio::co_spawn(
        ex,
        keepAliveRun([rt, done]() -> asio::awaitable<void> {
            co_await rt->requestInterrupt(rt->sessionId(), "node", "val", "{}");
            *done = true;
            co_return;
        }),
        asio::detached
    );

    // 客户端收到待处理中断列表后断开连接
    auto list = co_await fx->waitFor<agentxx::agent::WirePendingInterrupts>(
        [](const agentxx::agent::WirePendingInterrupts& l) {
            return !l.items.empty();
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(list);
    int64_t requestId = 0;
    if (list && !list->items.empty()) {
        requestId = list->items[0].interruptId;
    }
    fx->close();
    XX_TEST_EXPECT_FALSE(fx->endpoint()->hasAliveUiConnection());

    // 超过 gracePeriod 仍不结束: 默认断线不停止会话
    co_await testSleep(ex, std::chrono::milliseconds{300});
    XX_TEST_EXPECT_FALSE(*done);

    // 迟到的应答 (新连接发来) 仍能结束挂起的中断
    auto late = fx->addConnection();
    late->hello();
    agentxx::agent::WireInterruptResponse resp;
    resp.agentId     = "root";
    resp.sessionId   = "session-keep-running";
    resp.interruptId = requestId;
    resp.result      = utilxx_base::Json::array({"true"});
    resp.requestId       = late->nextReqId();
    late->send(agentxx::agent::WireMessage{std::move(resp)});
    co_await testSleep(ex, std::chrono::milliseconds{50});
    XX_TEST_EXPECT_TRUE(*done);

    late->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 7c. 派生会话运行时 (subagent 种类): 能关注 / 收到同步与 delta /
//     断线不进入宽限期取消
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_subagent_session_runtime() {
    auto rootAgent = makeBareAgent();
    co_await rootAgent->init();
    auto fx = EndpointFixture::create(rootAgent);
    agentxx::agent::EndpointConfig epCfg;
    epCfg.stopWhenAllClientsDisconnected = true;
    epCfg.gracePeriod                    = std::chrono::milliseconds{100};
    fx->host()->setEndpointConfig(epCfg);

    // 派生会话自己的 agent
    auto subAgent = makeBareAgent();
    co_await subAgent->init();

    auto ep = fx->endpoint()->findAgentEndpointForTest("root");
    XX_TEST_EXPECT_TRUE(ep != nullptr);
    if (!ep) {
        co_return;
    }
    agentxx::agent::SessionRuntimeOptions options;
    options.agent              = subAgent;
    options.sessionKind        = agentxx::agent::SessionKind::Subagent;
    options.agentType          = "agentxx.agent_task";
    options.creatorAgentId     = "root";
    options.creatorSessionId   = "creator";
    auto rt = ep->getOrCreateSession("derived-session", options);
    XX_TEST_EXPECT_TRUE(rt != nullptr);
    if (!rt) {
        co_return;
    }
    XX_TEST_EXPECT_TRUE(rt->sessionKind() == agentxx::agent::SessionKind::Subagent);
    XX_TEST_EXPECT_FALSE(rt->isRootSession());
    XX_TEST_EXPECT_TRUE(rt->agentType() == "agentxx.agent_task");
    XX_TEST_EXPECT_TRUE(rt->creatorSessionId() == "creator");
    XX_TEST_EXPECT_TRUE(rt->ownAgent() == subAgent);

    // 等会话预热完成 (历史加载)
    co_await fx->awaitPumping<int>([rt]() -> asio::awaitable<int> {
        co_await rt->awaitSessionLoaded();
        co_return 1;
    });

    // 关注派生会话: 收到同步 (空会话也给一份) 与后续 delta
    fx->hello();
    fx->focus("derived-session", /*historyTail=*/0);
    auto sync = co_await fx->waitFor<agentxx::agent::WireSyncPayload>(3000);
    XX_TEST_EXPECT_HAS_VALUE(sync);

    agentxx::agent::WireDelta d;
    d.type = agentxx::agent::WireDelta::Type::TextToken;
    d.seq  = 1;
    d.text = "hello";
    rt->publishFromSession(std::move(d));
    auto got = co_await fx->waitFor<agentxx::agent::WireDelta>(
        [](const agentxx::agent::WireDelta& item) {
            return item.seq == 1 && item.text == "hello";
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(got);

    // 断开连接: 宽限期到点也不取消派生会话的轮次 (宽限期只对根会话生效)
    rt->setTurnActiveForTest(true);
    fx->close();
    XX_TEST_EXPECT_FALSE(fx->endpoint()->hasAliveUiConnection());
    co_await fx->sleepFor(std::chrono::milliseconds{300});
    XX_TEST_EXPECT_FALSE(rt->stopped());
    XX_TEST_EXPECT_FALSE(rt->isQueuePausedForTest());
    XX_TEST_EXPECT_TRUE(rt->idle() == false);
    co_return;
}

// ---------------------------------------------------------------------------
// 8. 客户端断线自动重连 (WsAgentIOTransport) + 重连携带 lastSeq
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_client_reconnect() {
    std::atomic<int>  connCount{0};
    std::atomic<bool> sawReconnectHello{false};

    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [&](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        int  myConn = ++connCount;
        auto hello  = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        // 重连后重新握手: 客户端再次发 hello (协议版本等字段与首次一致)
        if (myConn >= 2) {
            sawReconnectHello
                = hello->value("protocolVersion", int64_t{0})
                  == agentxx::agent::WireProtocol::kVersion;
        }
        co_await wsSendJson(
            ws,
            twire::helloAck(true)
        );
        if (myConn == 1) {
            auto j = co_await wsRecvJson(ws);
            if (j) {
                agentxx::agent::WireDelta d;
                d.type = agentxx::agent::WireDelta::Type::TextToken;
                d.seq  = 1;
                d.text = "before-drop";
                co_await wsSendJson(ws, twire::delta(d));
                co_await wsSendJson(
                    ws,
                    twire::turnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            }
            co_return;
        }
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            if (io::msgType(*j) == io::MsgType::UserInput) {
                co_await wsSendJson(
                    ws,
                    twire::turnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            } else if (io::msgType(*j) == io::MsgType::Ping) {
                co_await wsSendJson(ws, io::makePong(j->value("t", int64_t{0})));
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.reconnectBackoff  = std::chrono::milliseconds{100};
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{5};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        asio::detached
    );

    io->sendToPeer(agentxx::agent::WireUserInput{.agentId = "root", .sessionId = "session", .text = "msg1"});

    bool reconnected = false;
    for (int i = 0; i < 100; ++i) {
        if (connCount.load() >= 2) {
            reconnected = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(reconnected);
    co_await testSleep(ex, std::chrono::milliseconds{300});
    XX_TEST_EXPECT_TRUE(sawReconnectHello.load());

    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 9. ChannelAgentIOTransport 回环 (进程内传输)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_channel_transport_loopback() {
    auto  ex      = co_await asio::this_coro::executor;
    auto  pair    = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto& clientT = *pair.first;
    auto& serverT = *pair.second;

    agentxx::agent::WireUserInput msg1{.agentId = "root", .sessionId = "session", .text = "hello"};
    clientT.send(agentxx::agent::WireMessage{msg1});
    auto r1 = co_await serverT.recv();
    XX_TEST_EXPECT_TRUE(r1.has_value());
    if (r1) {
        auto* ui = std::get_if<agentxx::agent::WireUserInput>(&*r1);
        XX_TEST_EXPECT_TRUE(ui != nullptr);
        if (ui) {
            XX_TEST_EXPECT_EQ(ui->text, std::string("hello"));
        }
    }

    agentxx::agent::WireCancel msg2{.agentId = "root", .sessionId = "session"};
    serverT.send(agentxx::agent::WireMessage{msg2});
    auto r2 = co_await clientT.recv();
    XX_TEST_EXPECT_TRUE(r2.has_value());
    if (r2) {
        auto* c = std::get_if<agentxx::agent::WireCancel>(&*r2);
        XX_TEST_EXPECT_TRUE(c != nullptr);
    }

    clientT.close();
    auto r3 = co_await serverT.recv();
    XX_TEST_EXPECT_FALSE(r3.has_value());
    serverT.close();
    co_return;
}

// ---------------------------------------------------------------------------
// 9a. 发送背压: 传输 send 与 sendToPeer 返回明确结果
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_channel_transport_send_status() {
    auto  ex      = co_await asio::this_coro::executor;
    auto  pair    = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex, 1);
    auto& clientT = *pair.first;
    auto& serverT = *pair.second;

    auto cancelMsg = [] {
        return agentxx::agent::WireMessage{
            agentxx::agent::WireCancel{.agentId = "root", .sessionId = "session"}
        };
    };

    // cap=1: 第一条入队成功, 第二条队列已满 → QueueFull
    XX_TEST_EXPECT_TRUE(
        clientT.send(cancelMsg()) == agentxx::agent::TransportSendStatus::Sent
    );
    XX_TEST_EXPECT_TRUE(
        clientT.send(cancelMsg()) == agentxx::agent::TransportSendStatus::QueueFull
    );

    // 取走第一条后又能发送; 接收端读到的仍是第一条
    auto r1 = co_await serverT.recv();
    XX_TEST_EXPECT_TRUE(r1.has_value());
    if (r1) {
        XX_TEST_EXPECT_TRUE(std::holds_alternative<agentxx::agent::WireCancel>(*r1));
    }
    XX_TEST_EXPECT_TRUE(
        clientT.send(cancelMsg()) == agentxx::agent::TransportSendStatus::Sent
    );

    // 关闭后发送返回 Closed
    clientT.close();
    XX_TEST_EXPECT_TRUE(
        clientT.send(cancelMsg()) == agentxx::agent::TransportSendStatus::Closed
    );

    // ClientAgentIOBase::sendToPeer 把传输状态转成 bool; 未设传输也返回 false
    auto io = std::make_shared<TestIO>();
    XX_TEST_EXPECT_FALSE(io->sendToPeer(agentxx::agent::WireCancel{
        .agentId = "root", .sessionId = "session"
    }));
    auto  pair2 = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex, 1);
    auto& ioEnd = *pair2.first;
    auto& peer  = *pair2.second;
    io->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair2.first)));
    XX_TEST_EXPECT_TRUE(io->sendToPeer(agentxx::agent::WireCancel{
        .agentId = "root", .sessionId = "session"
    }));
    XX_TEST_EXPECT_FALSE(io->sendToPeer(agentxx::agent::WireCancel{
        .agentId = "root", .sessionId = "session"
    }));
    auto r2 = co_await peer.recv();
    XX_TEST_EXPECT_TRUE(r2.has_value());
    XX_TEST_EXPECT_TRUE(io->sendToPeer(agentxx::agent::WireCancel{
        .agentId = "root", .sessionId = "session"
    }));

    ioEnd.close();
    peer.close();
    serverT.close();
    co_return;
}

// ---------------------------------------------------------------------------
// 9b. runTransportLoop 绑定局部 transport (连接替换安全):
// 服务端同一 sessionId 新连接替换旧连接 (端点升级连接时 setTransport + close 旧
// transport) 时, 旧接收循环应随旧 transport 关闭而退出,
// 而不是跟随成员 transport_ 切换到新 transport 上继续 recv (消息被两个循环
// 瓜分 / 旧协程泄漏 / onDisconnect 重复触发)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_run_transport_loop_replace_transport() {
    auto ex = co_await asio::this_coro::executor;

    // 第一次连接的传输对 (controller 端 tA / 对端 tAPeer)
    // - 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    //   (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
    auto pairA  = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto tA     = std::move(pairA.first);
    auto tAPeer = std::move(pairA.second);
    // 替换后的新传输对 (controller 端 tB / 对端 tBPeer)
    auto pairB  = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto tB     = std::move(pairB.first);
    auto tBPeer = std::move(pairB.second);

    auto io = std::make_shared<TestIO>();
    io->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(tA)));

    // 旧接收循环 (对应旧连接的 serveTransport 协程), 完成时置 oldLoopExited
    std::atomic<bool> oldLoopExited{false};
    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        [&oldLoopExited](std::exception_ptr) {
            oldLoopExited.store(true, std::memory_order_release);
        }
    );

    // 旧连接上收一条 WireDelta (确认循环工作)
    agentxx::agent::WireDelta da;
    da.type = agentxx::agent::WireDelta::Type::TextToken;
    da.text = "a";
    tAPeer->send(agentxx::agent::WireMessage{da});
    co_await testSleep(ex, std::chrono::milliseconds{50});
    XX_TEST_EXPECT_EQ(io->deltaCount(), size_t{1});
    XX_TEST_EXPECT_TRUE(io->deltaText(0) == "a");
    XX_TEST_EXPECT_FALSE(oldLoopExited.load()); // 循环仍在运行

    // 模拟连接替换: 换用新 transport, 关闭旧 transport。
    // 注意 tB 是 unique_ptr, move 进 shared_ptr 后原指针为空, 后续 close 须
    // 使用保存的 shared_ptr 副本 (tBShared)
    auto tBShared = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(tB));
    io->setTransport(tBShared);
    tAPeer->close(); // 旧 transport 关闭 → 旧接收循环应退出

    co_await testSleep(ex, std::chrono::milliseconds{100});
    // 修复验证点: 旧循环随旧 transport 关闭而退出
    // (修复前绑定成员 transport_: 旧循环会切到新 transport 继续 recv, 此处为 false)
    XX_TEST_EXPECT_TRUE(oldLoopExited.load(std::memory_order_acquire));
    // 旧对端已不再使用, 立即释放 (避免与协程帧析构的时序竞争导致泄漏)
    tAPeer.reset();

    // 新接收循环 (模拟新连接的 serveTransport 发起): 绑定当前成员 transport_ (tB)
    std::atomic<bool> newLoopExited{false};
    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        [&newLoopExited](std::exception_ptr) {
            newLoopExited.store(true, std::memory_order_release);
        }
    );

    // 新连接上收发消息正常 (无两个循环瓜分)
    agentxx::agent::WireDelta db;
    db.type = agentxx::agent::WireDelta::Type::TextToken;
    db.text = "b";
    tBPeer->send(agentxx::agent::WireMessage{db});
    co_await testSleep(ex, std::chrono::milliseconds{50});
    XX_TEST_EXPECT_EQ(io->deltaCount(), size_t{2});
    XX_TEST_EXPECT_TRUE(io->deltaText(1) == "b");

    // 关闭新 transport, 等待新循环退出: 本测试持有的 io (shared_ptr) 是
    // runTransportLoop 协程的 this, 若协程未退出就返回, io/transport 析构后
    // 挂起的 recv 会访问已析构对象 (use-after-free)
    tBShared->close();
    tBPeer->close();
    for (int i = 0; i < 20 && !newLoopExited.load(std::memory_order_acquire); ++i) {
        co_await testSleep(ex, std::chrono::milliseconds{20});
    }
    XX_TEST_EXPECT_TRUE(newLoopExited.load(std::memory_order_acquire));
    // 等 co_spawn 状态机完全析构接收循环 (flag 在 handler 中置位, 状态机/帧
    // 析构紧随其后; 立即返回会让帧析构与对端/io 析构产生时序竞争, 偶发泄漏)
    co_await testSleep(ex, std::chrono::milliseconds{20});
    // 显式释放对端传输: 确保 tBPeer 在测试帧析构前销毁
    tBPeer.reset();
    co_return;
}

// ---------------------------------------------------------------------------
// 10. 客户端接收上下文统计 (context_stats)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_client_context_stats() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        auto hello = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            twire::helloAck(true)
        );
        // 上下文占用 + 会话累计用量 (输入/输出/缓存) 一并下发
        agentxx::agent::WireContextStats wireStats;
        wireStats.contextTokens      = 1234;
        wireStats.maxContextTokens   = 5678;
        wireStats.tps                = 12.5;
        wireStats.promptTokens       = 900;
        wireStats.completionTokens   = 100;
        wireStats.totalTokens        = 1000;
        wireStats.cachedPromptTokens = 600;
        co_await wsSendJson(ws, twire::contextStats(wireStats));
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{10};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    if (ok) {
        asio::co_spawn(
            ex,
            keepAliveRun([io]() -> asio::awaitable<void> {
                co_await io->runTransportLoop();
            }),
            asio::detached
        );
        co_await testSleep(ex, std::chrono::milliseconds{300});
        XX_TEST_EXPECT_EQ(io->lastCtxTokens.load(), uint64_t{1234});
        XX_TEST_EXPECT_EQ(io->lastMaxTokens.load(), uint64_t{5678});
        // tps 字段 round-trip (WireContextStats::tps)
        XX_TEST_EXPECT_TRUE(io->lastTps.load() > 12.0 && io->lastTps.load() < 13.0);
        // 会话累计用量字段 round-trip (界面据此显示已消耗/输入/输出/缓存 token)
        XX_TEST_EXPECT_EQ(io->lastPromptTokens.load(), uint64_t{900});
        XX_TEST_EXPECT_EQ(io->lastCompletionTokens.load(), uint64_t{100});
        XX_TEST_EXPECT_EQ(io->lastTotalTokens.load(), uint64_t{1000});
        XX_TEST_EXPECT_EQ(io->lastCachedTokens.load(), uint64_t{600});
    }
    transport->close();

    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 11. 进程内集成: ChannelAgentIOTransport + 控制面 `/agent` 入口
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_channel_client_integration() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    // fake server (经 channel 说协议)
    asio::co_spawn(
        ex,
        keepAliveRun([st = std::move(serverT)]() mutable -> asio::awaitable<void> {
            auto hello = co_await st->recv();
            if (!hello) {
                co_return;
            }
            auto* h = std::get_if<agentxx::agent::WireHello>(&*hello);
            if (!h) {
                co_return;
            }
            st->send(agentxx::agent::WireMessage{
                agentxx::agent::WireHelloAck{
                                               .ok              = true,
                                               .protocolVersion = agentxx::agent::WireProtocol::kVersion,
                                               .capabilities    = agentxx::agent::serverWireCapabilities(),
                                               }
            });
            for (;;) {
                auto m = co_await st->recv();
                if (!m) {
                    co_return;
                }
                auto* ui = std::get_if<agentxx::agent::WireUserInput>(&*m);
                if (ui) {
                    agentxx::agent::WireDelta d;
                    d.type = agentxx::agent::WireDelta::Type::TextToken;
                    d.seq  = 1;
                    d.text = "chan-reply";
                    st->send(agentxx::agent::WireMessage{d});
                    st->send(agentxx::agent::WireMessage{
                        agentxx::agent::WireTurnResult{
                                                       .sessionId   = ui->sessionId,
                                                       .hasError    = false,
                                                       .interrupted = false,
                                                       }
                    });
                }
            }
        }),
        asio::detached
    );

    auto io = std::make_shared<TestIO>();
    io->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(clientT)));

    io->sendToPeer(agentxx::agent::WireHello{"", agentxx::agent::WireProtocol::kVersion, {}});
    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        asio::detached
    );

    co_await testSleep(ex, std::chrono::milliseconds{100});

    io->sendToPeer(agentxx::agent::WireUserInput{.agentId = "root", .sessionId = "session", .text = "hi"});
    co_await testSleep(ex, std::chrono::milliseconds{300});

    XX_TEST_EXPECT_TRUE(io->deltaCount() > 0);
    if (io->deltaCount() > 0) {
        XX_TEST_EXPECT_EQ(io->deltaText(0), std::string("chan-reply"));
    }
    XX_TEST_EXPECT_TRUE(io->turnResultCount.load() > 0);
    // 显式关闭 transport: 打破与无限循环 recv 的 detached 协程之间的循环引用,
    // 使其 recv 返回 nullopt 退出, 避免持有 transport 泄漏
    io->transport()->close();
    co_await testSleep(ex, std::chrono::milliseconds{100});
    co_return;
}

// ---------------------------------------------------------------------------
// 12. echo: 多轮输入往返
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_echo() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        auto hello = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            twire::helloAck(true)
        );
        uint64_t seq = 0;
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            if (io::msgType(*j) == io::MsgType::UserInput) {
                auto                      text = j->value("text", std::string{});
                agentxx::agent::WireDelta d;
                d.type = agentxx::agent::WireDelta::Type::TextToken;
                d.seq  = ++seq;
                d.text = "echo:" + text;
                co_await wsSendJson(ws, twire::delta(d));
                co_await wsSendJson(
                    ws,
                    twire::turnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            } else if (io::msgType(*j) == io::MsgType::Ping) {
                co_await wsSendJson(ws, io::makePong(j->value("t", int64_t{0})));
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{10};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    if (ok) {
        asio::co_spawn(
            ex,
            keepAliveRun([io]() -> asio::awaitable<void> {
                co_await io->runTransportLoop();
            }),
            asio::detached
        );

        for (int i = 0; i < 3; ++i) {
            io->sendToPeer(agentxx::agent::WireUserInput{.agentId = "root", .sessionId = "session", .text = "m" + std::to_string(i)});
            co_await testSleep(ex, std::chrono::milliseconds{200});
        }
        co_await testSleep(ex, std::chrono::milliseconds{200});
        XX_TEST_EXPECT_EQ(io->deltaCount(), size_t{3});
        if (io->deltaCount() == 3) {
            XX_TEST_EXPECT_EQ(io->deltaText(0), std::string("echo:m0"));
            XX_TEST_EXPECT_EQ(io->deltaText(2), std::string("echo:m2"));
        }
    }
    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 13. 并发写: 多线程同时 send, 验证无丢失
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_concurrent_writes() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex, 8192);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    const int                numThreads = 4;
    const int                perThread  = 100;
    std::vector<std::thread> threads;
    auto                     clientPtr = clientT.get();
    for (int t = 0; t < numThreads; ++t) {
        threads.emplace_back([clientPtr, t, perThread]() {
            for (int i = 0; i < perThread; ++i) {
                agentxx::agent::WireUserInput msg;
                msg.agentId   = "root";
                msg.sessionId = "session";
                msg.text      = std::to_string(t) + "-" + std::to_string(i);
                clientPtr->send(agentxx::agent::WireMessage{std::move(msg)});
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }

    std::set<std::string> seen;
    for (int i = 0; i < numThreads * perThread; ++i) {
        auto msg = co_await serverT->recv();
        if (!msg) {
            break;
        }
        auto* ui = std::get_if<agentxx::agent::WireUserInput>(&*msg);
        if (ui) {
            seen.insert(ui->text);
        }
    }
    XX_TEST_EXPECT_EQ(seen.size(), size_t{numThreads * perThread});
    // 显式关闭: 使挂起的 recv 完成, 避免挂起协程持有 transport 泄漏
    clientT->close();
    serverT->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 14. 多次断线重连: server 前 N 次连接立即断开, 客户端自动多次重连
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_multi_reconnect() {
    std::atomic<int> connCount{0};
    const int        dropTimes = 3;

    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [&](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        int  myConn = ++connCount;
        auto hello  = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            twire::helloAck(true)
        );
        if (myConn <= dropTimes) {
            co_return;
        }
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            if (io::msgType(*j) == io::MsgType::UserInput) {
                co_await wsSendJson(
                    ws,
                    twire::turnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.reconnectBackoff  = std::chrono::milliseconds{50};
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{5};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        asio::detached
    );

    bool multiReconnect = false;
    for (int i = 0; i < 100; ++i) {
        if (connCount.load() > dropTimes) {
            multiReconnect = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(multiReconnect);
    XX_TEST_EXPECT_TRUE(connCount.load() >= dropTimes + 1);

    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 15. 取消: 轮次进行中客户端发 cancel, server 收到并回 interrupted 结果
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_cancel() {
    std::atomic<bool> gotCancel{false};

    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [&](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        auto hello = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            twire::helloAck(true)
        );
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            auto t = io::msgType(*j);
            if (t == io::MsgType::UserInput) {
                // 不立即回应, 等待 cancel
            } else if (t == io::MsgType::Cancel) {
                gotCancel.store(true);
                co_await wsSendJson(
                    ws,
                    twire::turnResult(j->value("sessionId", std::string{}), false, "", true)
                );
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{10};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    if (ok) {
        asio::co_spawn(
            ex,
            keepAliveRun([io]() -> asio::awaitable<void> {
                co_await io->runTransportLoop();
            }),
            asio::detached
        );

        io->sendToPeer(agentxx::agent::WireUserInput{.agentId = "root", .sessionId = "session", .text = "hi"});
        io->sendToPeer(agentxx::agent::WireCancel{.agentId = "root", .sessionId = "session"});
        co_await testSleep(ex, std::chrono::milliseconds{500});

        XX_TEST_EXPECT_TRUE(gotCancel.load());
        XX_TEST_EXPECT_TRUE(io->lastTurnInterrupted.load());
    }
    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 16. 重连 sync: 重连时 server 下发完整 Sync, 客户端 onSync 被调用
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_reconnect_sync() {
    std::atomic<int> connCount{0};

    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [&](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        int  myConn = ++connCount;
        auto hello  = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            twire::helloAck(true)
        );
        if (myConn == 1) {
            auto j = co_await wsRecvJson(ws);
            if (j) {
                agentxx::agent::WireDelta d;
                d.type = agentxx::agent::WireDelta::Type::TextToken;
                d.seq  = 1;
                d.text = "x";
                co_await wsSendJson(ws, twire::delta(d));
                co_await wsSendJson(
                    ws,
                    twire::turnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            }
            co_return;
        }
        agentxx::agent::WireSyncPayload sp;
        co_await wsSendJson(ws, twire::sync(sp));
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            if (io::msgType(*j) == io::MsgType::UserInput) {
                co_await wsSendJson(
                    ws,
                    twire::turnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.reconnectBackoff  = std::chrono::milliseconds{50};
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{5};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        asio::detached
    );

    io->sendToPeer(agentxx::agent::WireUserInput{.agentId = "root", .sessionId = "session", .text = "m1"});

    bool gotSync = false;
    for (int i = 0; i < 100; ++i) {
        if (io->syncCount.load() > 0) {
            gotSync = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(gotSync);
    XX_TEST_EXPECT_TRUE(connCount.load() >= 2);

    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 16b. 服务端重启后重连: 客户端去重用的序号按 sync 重置, 增量不再被误判为重复
//   - 服务端进程重启/会话重建后 delta seq 从 0 重新计数, 而客户端记录的序号仍停留在
//     旧值 (如 100): 之后 seq=1,2,... 的增量会被全部判为重复丢弃, 表现为
//     "重连成功、历史快照也拿到了, 但界面再也不刷新"
//   - 修复: 客户端收到 Sync 时按快照携带的 deltaSeq 覆盖去重用的序号
//     (快照已含 seq <= deltaSeq 的全部增量, 据此重置既不丢也不重复)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_reconnect_sync_watermark() {
    std::atomic<int> connCount{0};

    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [&](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        int  myConn = ++connCount;
        auto hello  = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            twire::helloAck(true)
        );
        if (myConn == 1) {
            // 旧会话: 客户端在连接 1 上收到的最后一个 delta 序号 = 100 (旧序号)
            agentxx::agent::WireDelta d;
            d.type = agentxx::agent::WireDelta::Type::TextToken;
            d.seq  = 100;
            d.text = "old-session-delta";
            co_await wsSendJson(ws, twire::delta(d));
            // 主动断开 (模拟服务端重启): 客户端自动重连, 重连时携带 lastSeq=100
            co_return;
        }
        // 服务端重启后: 会话重建, delta seq 从 0 重新计数
        // 1) 完整 Sync (快照序号 = 0) 之后的新增量必须被投递
        {
            agentxx::agent::WireSyncPayload sp;
            sp.deltaSeq = 0;
            co_await wsSendJson(ws, twire::sync(sp));

            agentxx::agent::WireDelta d;
            d.type = agentxx::agent::WireDelta::Type::TextToken;
            d.seq  = 1;
            d.text = "new-session-delta-1";
            co_await wsSendJson(ws, twire::delta(d));
        }
        // 2) 快照序号 = 5: 已包含在快照内 (seq=3) 的增量去重丢弃,
        //    序号之后的增量 (seq=6) 正常投递
        {
            agentxx::agent::WireSyncPayload sp;
            sp.deltaSeq = 5;
            co_await wsSendJson(ws, twire::sync(sp));

            agentxx::agent::WireDelta stale;
            stale.type = agentxx::agent::WireDelta::Type::TextToken;
            stale.seq  = 3;
            stale.text = "stale-included-delta";
            co_await wsSendJson(ws, twire::delta(stale));

            agentxx::agent::WireDelta fresh;
            fresh.type = agentxx::agent::WireDelta::Type::TextToken;
            fresh.seq  = 6;
            fresh.text = "new-session-delta-6";
            co_await wsSendJson(ws, twire::delta(fresh));
        }
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.reconnectBackoff  = std::chrono::milliseconds{50};
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{5};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        asio::detached
    );

    // 等待重连完成并收到 (或丢弃) 全部 delta
    std::vector<std::string> texts;
    for (int i = 0; i < 100; ++i) {
        {
            std::lock_guard<std::mutex> lock(io->mu);
            texts.clear();
            for (const auto& d : io->deltas) {
                if (d.type == agentxx::agent::WireDelta::Type::TextToken) {
                    texts.push_back(d.text);
                }
            }
        }
        if (texts.size() >= 3) {
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }

    XX_TEST_EXPECT_TRUE(connCount.load() >= 2);
    auto hasText = [&](std::string_view t) {
        return std::find(texts.begin(), texts.end(), t) != texts.end();
    };
    // 旧会话增量 + 重启后序号重置放行的增量均被投递
    XX_TEST_EXPECT_TRUE(hasText("old-session-delta"));
    XX_TEST_EXPECT_TRUE(hasText("new-session-delta-1"));
    XX_TEST_EXPECT_TRUE(hasText("new-session-delta-6"));
    // 快照序号范围内 (seq=3 <= deltaSeq=5) 的增量去重丢弃, 避免重复渲染
    XX_TEST_EXPECT_FALSE(hasText("stale-included-delta"));

    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 17. 鉴权超时: server 永不回应 hello_ack, 客户端 connect 超时失败
// ---------------------------------------------------------------------------
static asio::awaitable<void> test_remote_auth_timeout() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        auto hello = co_await wsRecvJson(ws);
        if (hello) {
            asio::steady_timer timer(co_await asio::this_coro::executor, std::chrono::seconds{5});
            utilxx_base::AsioErrorCode ec;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.authTimeout       = std::chrono::milliseconds{300};
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{5};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);

    auto                      start = std::chrono::steady_clock::now();
    agentxx::agent::WireHello hello{"test-token", agentxx::agent::WireProtocol::kVersion, {}};
    bool                      ok      = co_await transport->connect(hello);
    auto                      elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start
    );
    XX_TEST_EXPECT_FALSE(ok);
    XX_TEST_EXPECT_TRUE(elapsed.count() >= 250 && elapsed.count() < 3000);
    transport->close();

    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 18. 鉴权失败(服务端): 错误 token -> 服务端回 hello_ack(ok=false)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_auth_rejected() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    // 模拟 `/agent` 入口的鉴权逻辑
    asio::co_spawn(
        ex,
        keepAliveRun([st = std::move(serverT)]() mutable -> asio::awaitable<void> {
            auto msg = co_await st->recv();
            if (!msg) {
                co_return;
            }
            auto* hello = std::get_if<agentxx::agent::WireHello>(&*msg);
            if (!hello) {
                co_return;
            }
            bool authOk = (hello->token == "secret");
            st->send(agentxx::agent::WireMessage{
                agentxx::agent::WireHelloAck{
                                               .ok              = authOk,
                                               .protocolVersion = agentxx::agent::WireProtocol::kVersion,
                                               .capabilities    = agentxx::agent::serverWireCapabilities(),
                                               }
            });
        }),
        asio::detached
    );

    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireHello{"wrong-token", agentxx::agent::WireProtocol::kVersion, {}}
    });
    auto resp = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(resp.has_value());
    if (resp) {
        auto* ack = std::get_if<agentxx::agent::WireHelloAck>(&*resp);
        XX_TEST_EXPECT_TRUE(ack != nullptr);
        if (ack) {
            XX_TEST_EXPECT_FALSE(ack->ok);
        }
    }
    co_await testSleep(ex, std::chrono::milliseconds{100});
    // 显式关闭: 使 detached 协程中挂起的 recv 完成退出, 避免持有 transport 泄漏
    clientT->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 19. init 之前的模型信息
//     客户端握手并关注会话时会立刻要模型清单与当前模型, 此时进程共享的模型注册表
//     已挂到上下文上, 但模型要等 init 才注册 —— 表空着不能当成"表里找不到", 否则
//     当前模型解析成空串, TUI 状态栏显示"未选择", 而配置里的 `model.use.default`
//     明明有值
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_model_info_before_init() {
    // 配置: 两个可用模型, `model.use.default` 指定 beta (客户端加载时填进 currentModelName)
    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = "http://127.0.0.1:1";
    cfg->model.modelName = "upstream-name";
    agentxx::agent::ModelConfig alphaCfg;
    alphaCfg.name                 = "alpha";
    alphaCfg.baseUrl              = "http://127.0.0.1:1";
    alphaCfg.modelName            = "alpha-upstream";
    cfg->availableModels["alpha"] = alphaCfg;
    agentxx::agent::ModelConfig betaCfg;
    betaCfg.name                 = "beta";
    betaCfg.baseUrl              = "http://127.0.0.1:1";
    betaCfg.modelName            = "beta-upstream";
    betaCfg.imageInput           = true;
    cfg->availableModels["beta"] = betaCfg;
    cfg->currentModelName        = "beta";

    auto agent = std::make_shared<agentxx::agent::BaseAgent>(cfg);

    // 模拟 `AgentHost::create` 的早期注入 (主 agent 上下文先挂上容器共享的注册表,
    // 模型条目由后面的 init 注册)
    agent->agentContext->modelRegistry = std::make_shared<agentxx::agent::ModelProviderRegistry>();
    XX_TEST_EXPECT_EQ(agent->agentContext->modelRegistry->size(), size_t{0});

    // ---- init 之前: 名称按配置回退, 不能是空串 ----
    XX_TEST_EXPECT_EQ(agent->getCurrentModelName("early"), std::string("beta"));
    // 模型配置同一条目 (多模态能力 / 上下文上限都读它)
    XX_TEST_EXPECT_TRUE(agent->agentContext->getSessionCurrentModelConfig("early").imageInput);
    XX_TEST_EXPECT_EQ(
        agent->agentContext->getSessionCurrentModelConfig("early").modelName,
        std::string("beta-upstream")
    );

    // ---- 关注会话: 当前模型与模型清单 (含多模态能力) 都按配置给 ----
    auto fx = EndpointFixture::create(agent);
    fx->hello();
    fx->focus("early", /*historyTail=*/0);

    auto mi = co_await fx->waitFor<agentxx::agent::WireModelInfo>(
        [](const agentxx::agent::WireModelInfo& m) {
            return m.sessionId == "early";
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(mi);
    if (mi) {
        XX_TEST_EXPECT_EQ(mi->currentModel, std::string("beta"));
    }
    auto modelList = co_await fx->waitFor<agentxx::agent::WireModelList>(
        [](const agentxx::agent::WireModelList&) {
            return true;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(modelList);
    if (modelList) {
        XX_TEST_EXPECT_EQ(modelList->models.size(), size_t{2});
        // 能力表按模型条目给 (输入栏附件按钮看 image_input)
        bool sawBetaCap = false;
        for (const auto& cap : modelList->capabilities) {
            if (cap.name == "beta") {
                sawBetaCap = true;
                XX_TEST_EXPECT_TRUE(cap.imageInput);
            }
        }
        XX_TEST_EXPECT_TRUE(sawBetaCap);
    }

    // ---- init 之后 (建表 + 定默认模型): 会话没选模型时仍是配置那一个 ----
    for (const auto& [name, mc] : cfg->availableModels) {
        agent->agentContext->modelRegistry->registerModel(name, mc);
    }
    XX_TEST_EXPECT_TRUE(agent->agentContext->modelRegistry->setDefaultModel(
        cfg->defaultModelName()
    ));
    XX_TEST_EXPECT_EQ(agent->getCurrentModelName("early"), std::string("beta"));

    // ---- 会话已选过模型 (从会话库恢复): init 前后都按会话的选择 ----
    agent->agentContext->getSession("picked")->setModelName("alpha");
    XX_TEST_EXPECT_EQ(agent->getCurrentModelName("picked"), std::string("alpha"));

    // ---- 配置没有 `model.use.default` 时按建表规则: 字典序第一个条目 ----
    auto noUse                      = std::make_shared<agentxx::agent::AgentConfig>();
    noUse->model.modelName          = "upstream-name";
    noUse->availableModels["gamma"] = alphaCfg;
    noUse->availableModels["delta"] = betaCfg;
    XX_TEST_EXPECT_EQ(noUse->defaultModelName(), std::string("delta"));
    // 上游名恰好也是条目名时优先用它
    noUse->model.modelName = "gamma";
    XX_TEST_EXPECT_EQ(noUse->defaultModelName(), std::string("gamma"));
    // 没有可用模型列表: 表里只有主模型 (按上游名入表)
    auto single             = std::make_shared<agentxx::agent::AgentConfig>();
    single->model.modelName = "only-model";
    XX_TEST_EXPECT_EQ(single->defaultModelName(), std::string("only-model"));

    fx->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 20. TUI 切模型随下一条用户消息携带 (WireUserInput.model):
//     TUI 不再直接通知端点切换 (WireSelectModel), 而是把选择的模型随下一次发送的
//     用户消息携带; 会话运行时把模型传给 runTurnAsync, BaseAgent 执行新一轮会话
//     (runTurnAsync 开头 selectModel) 时自动切换, 后续轮次沿用该模型 (会话级持久)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_model_switch_with_next_input() {
    auto ex = co_await asio::this_coro::executor;

    // 本地 LLM 模拟器: 记录最近一次 /chat/completions 请求体 (含 model 字段),
    // 可用于断言实际 LLM API 调用使用的模型
    auto       sim            = startDaSimServer();
    const auto baseUrl        = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content = "hello from model switch test";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = baseUrl;
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "default-model";
    auto agent           = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    co_await agent->init();

    // 注册第二个可用模型: 注册表 key="model-b", 发送给 API 的字段 "model-b-api"
    agentxx::agent::ModelConfig second;
    second.name      = "model-b";
    second.modelName = "model-b-api";
    second.baseUrl   = baseUrl;
    second.apiKey    = "EMPTY";
    agent->agentContext->modelRegistry->registerModel("model-b", second);

    // host 端点 + 一条连接: 握手后关注会话 (界面语言随 session_focus 给)
    auto fx = EndpointFixture::create(agent);
    fx->hello();
    fx->focus("model-switch-session", /*historyTail=*/0, "zh-cn");

    // 关注会话后语言生效
    bool langApplied = false;
    for (int i = 0; i < 200; ++i) {
        if (agent->getLanguage("model-switch-session") == "zh-cn") {
            langApplied = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(langApplied);

    // ---- 首条消息携带模型 "model-b": 该轮会话开始时自动切换 ----
    const int req0 = g_da_sim_request_count;
    fx->sendInput("model-switch-session", "switch to model-b", "model-b");

    // 等待会话模型切换生效 (selectModel 在 runTurnAsync 开头同步执行)
    bool switched = false;
    for (int i = 0; i < 200; ++i) {
        if (agent->getCurrentModelName("model-switch-session") == "model-b") {
            switched = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(switched);

    // 等待 LLM API 请求到达: 实际调用应使用切换后的模型 (model-b-api)
    bool sawRequest = false;
    for (int i = 0; i < 200; ++i) {
        if (g_da_sim_request_count > req0) {
            sawRequest = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(sawRequest);
    if (sawRequest) {
        XX_TEST_EXPECT_EQ(
            g_da_sim_last_request.value("model", std::string{}),
            std::string("model-b-api")
        );
    }

    // ---- 第二条消息不携带模型: 沿用会话当前模型 (model-b), 不切回默认 ----
    const int req1 = g_da_sim_request_count;
    fx->sendInput("model-switch-session", "keep model-b");
    bool secondRequest = false;
    for (int i = 0; i < 200; ++i) {
        if (g_da_sim_request_count > req1) {
            secondRequest = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(secondRequest);
    if (secondRequest) {
        XX_TEST_EXPECT_EQ(
            agent->getCurrentModelName("model-switch-session"),
            std::string("model-b")
        );
        XX_TEST_EXPECT_EQ(
            g_da_sim_last_request.value("model", std::string{}),
            std::string("model-b-api")
        );
    }

    // ---- 未注册的模型名: selectModel 拒绝 (会话模型保持不变) ----
    const int req2 = g_da_sim_request_count;
    fx->sendInput("model-switch-session", "invalid model name", "no-such-model");
    bool thirdRequest = false;
    for (int i = 0; i < 200; ++i) {
        if (g_da_sim_request_count > req2) {
            thirdRequest = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(thirdRequest);
    if (thirdRequest) {
        // 拒绝无效模型: 会话模型仍为 model-b, LLM 仍用 model-b-api
        XX_TEST_EXPECT_EQ(
            agent->getCurrentModelName("model-switch-session"),
            std::string("model-b")
        );
        XX_TEST_EXPECT_EQ(
            g_da_sim_last_request.value("model", std::string{}),
            std::string("model-b-api")
        );
    }

    fx->close();
    sim.stop();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

// ---------------------------------------------------------------------------
// 一对多 (1:N) 测试: 多条连接关注同一个会话
// - 客户端 1 和 2 同时关注同一个 session
// - 广播: 实时 Delta 发给所有关注的连接
// - 单播: 新连接关注时按 lastSeq 独立重放, 不重复发给已在线连接
// - 消息队列: 任意连接发送输入, 所有连接都收到队列更新
// - 中断: 所有连接收到全量待处理列表, 某一个响应后全员收到列表清空
// - 宽限期: 单条连接断开不触发宽限期, 只有全部界面连接断开才触发
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_one_to_many() {
    auto ex    = co_await asio::this_coro::executor;
    auto agent = makeBareAgent();
    co_await agent->init();
    auto fx = EndpointFixture::create(agent, /*deltaBufferCap=*/100);
    agentxx::agent::EndpointConfig epCfg;
    epCfg.stopWhenAllClientsDisconnected = true;
    epCfg.gracePeriod                    = std::chrono::milliseconds{400};
    epCfg.interruptTimeout               = std::chrono::seconds{10};
    epCfg.deltaBufferCap                 = 100;
    fx->host()->setEndpointConfig(epCfg);

    // 1. 接入客户端 1 并关注会话
    fx->hello();
    fx->focus("multi-client-session", /*historyTail=*/0);
    auto rt = fx->endpoint()->findSessionRuntime("root", "multi-client-session");
    XX_TEST_EXPECT_TRUE(rt != nullptr);
    if (!rt) {
        co_return;
    }

    // 2. 会话产出 delta 1, 2, 3: 客户端 1 实时收到
    for (uint64_t s = 1; s <= 3; ++s) {
        agentxx::agent::WireDelta d;
        d.type = agentxx::agent::WireDelta::Type::TextToken;
        d.seq  = s;
        d.text = "token-" + std::to_string(s);
        rt->publishFromSession(std::move(d));
    }
    for (uint64_t s = 1; s <= 3; ++s) {
        auto d = co_await fx->waitFor<agentxx::agent::WireDelta>(
            [s](const agentxx::agent::WireDelta& m) {
                return m.seq == s;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(d);
        if (d) {
            XX_TEST_EXPECT_EQ(d->text, "token-" + std::to_string(s));
        }
    }

    // 3. 接入客户端 2 (带 lastSeq=1: 只补 seq 2,3)
    auto peer2 = fx->addConnection();
    peer2->hello();
    peer2->focus("multi-client-session", /*historyTail=*/0, "en", /*lastSeq=*/1);
    for (uint64_t s = 2; s <= 3; ++s) {
        auto d = co_await peer2->waitFor<agentxx::agent::WireDelta>(
            [s](const agentxx::agent::WireDelta& m) {
                return m.seq == s;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(d);
    }
    // 已在线客户端 1 没有重复收到 2,3
    XX_TEST_EXPECT_EQ(fx->countOf<agentxx::agent::WireDelta>(), size_t{0});

    // 4. 广播 Delta 4: 两条连接都实时收到
    {
        agentxx::agent::WireDelta d4;
        d4.type = agentxx::agent::WireDelta::Type::TextToken;
        d4.seq  = 4;
        d4.text = "broadcast-token-4";
        rt->publishFromSession(std::move(d4));
    }
    auto c1d4 = co_await fx->waitFor<agentxx::agent::WireDelta>(
        [](const agentxx::agent::WireDelta& m) {
            return m.seq == 4;
        },
        3000
    );
    auto c2d4 = co_await peer2->waitFor<agentxx::agent::WireDelta>(
        [](const agentxx::agent::WireDelta& m) {
            return m.seq == 4;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(c1d4);
    XX_TEST_EXPECT_HAS_VALUE(c2d4);
    if (c1d4) {
        XX_TEST_EXPECT_EQ(c1d4->text, std::string("broadcast-token-4"));
    }
    if (c2d4) {
        XX_TEST_EXPECT_EQ(c2d4->text, std::string("broadcast-token-4"));
    }

    // 5. 客户端 2 发送输入 (轮次进行中): 两条连接都收到队列更新
    rt->setTurnActiveForTest(true);
    peer2->sendInput("multi-client-session", "input from client2");

    auto c1qu = co_await fx->waitFor<agentxx::agent::WireMessageQueueUpdate>(
        [](const agentxx::agent::WireMessageQueueUpdate& q) {
            return !q.items.empty();
        },
        3000
    );
    auto c2qu = co_await peer2->waitFor<agentxx::agent::WireMessageQueueUpdate>(
        [](const agentxx::agent::WireMessageQueueUpdate& q) {
            return !q.items.empty();
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(c1qu);
    XX_TEST_EXPECT_HAS_VALUE(c2qu);
    if (c1qu && !c1qu->items.empty()) {
        XX_TEST_EXPECT_EQ(c1qu->items[0].text, std::string("input from client2"));
    }
    if (c2qu && !c2qu->items.empty()) {
        XX_TEST_EXPECT_EQ(c2qu->items[0].text, std::string("input from client2"));
    }
    rt->setTurnActiveForTest(false);

    // 6. 中断配合: 两条连接都收到全量待处理列表, 客户端 1 答复后列表清空并推给全员
    auto interruptDone = std::make_shared<bool>(false);
    asio::co_spawn(
        ex,
        keepAliveRun([rt, interruptDone]() -> asio::awaitable<void> {
            auto res = co_await rt->requestInterrupt(rt->sessionId(), "perm", "ask", "{}");
            (void)res;
            *interruptDone = true;
            co_return;
        }),
        asio::detached
    );

    auto c1pl = co_await fx->waitFor<agentxx::agent::WirePendingInterrupts>(
        [](const agentxx::agent::WirePendingInterrupts& l) {
            return !l.items.empty();
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(c1pl);
    int64_t  requestId   = 0;
    uint64_t listRev = 0;
    if (c1pl) {
        requestId   = c1pl->items[0].interruptId;
        listRev = c1pl->revision;
        XX_TEST_EXPECT_EQ(c1pl->items[0].node, std::string("perm"));
    }
    auto c2pl = co_await peer2->waitFor<agentxx::agent::WirePendingInterrupts>(
        [requestId](const agentxx::agent::WirePendingInterrupts& l) {
            return !l.items.empty() && l.items[0].interruptId == requestId;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(c2pl);
    if (c2pl) {
        XX_TEST_EXPECT_EQ(c2pl->items[0].interruptId, requestId);
    }

    // 客户端 1 回复中断允许 (按 agentId + sessionId + interruptId 定位)
    agentxx::agent::WireInterruptResponse resp;
    resp.agentId     = "root";
    resp.sessionId   = "multi-client-session";
    resp.interruptId = requestId;
    resp.result      = utilxx_base::Json::object({
        {"ask", true}
    });
    resp.requestId       = fx->nextReqId();
    fx->send(agentxx::agent::WireMessage{std::move(resp)});

    co_await testSleep(ex, std::chrono::milliseconds{50});
    XX_TEST_EXPECT_TRUE(*interruptDone);

    // 两条连接都收到清空后的全量列表 (修订号比带条目那条更大)
    auto c1clr = co_await fx->waitFor<agentxx::agent::WirePendingInterrupts>(
        [listRev](const agentxx::agent::WirePendingInterrupts& l) {
            return l.items.empty() && l.revision > listRev;
        },
        3000
    );
    auto c2clr = co_await peer2->waitFor<agentxx::agent::WirePendingInterrupts>(
        [listRev](const agentxx::agent::WirePendingInterrupts& l) {
            return l.items.empty() && l.revision > listRev;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(c1clr);
    XX_TEST_EXPECT_HAS_VALUE(c2clr);
    if (c1clr) {
        XX_TEST_EXPECT_TRUE(c1clr->revision > listRev);
    }
    if (c2clr) {
        XX_TEST_EXPECT_TRUE(c2clr->revision > listRev);
    }

    // 7. 多连接断开与宽限期:
    // 客户端 1 断开, 客户端 2 仍在线 -> 轮次活动时不触发宽限期取消
    rt->setTurnActiveForTest(true);
    auto turnCanceled = std::make_shared<bool>(false);
    asio::co_spawn(
        ex,
        keepAliveRun([rt, turnCanceled]() -> asio::awaitable<void> {
            co_await rt->requestInterrupt(rt->sessionId(), "wait", "val", "{}");
            *turnCanceled = true;
            co_return;
        }),
        asio::detached
    );
    // 处理掉两条连接上的全量待处理列表 (含这条等待中的中断)
    (void)co_await fx->waitFor<agentxx::agent::WirePendingInterrupts>(
        [](const agentxx::agent::WirePendingInterrupts& l) {
            return !l.items.empty() && l.items[0].node == "wait";
        },
        3000
    );
    (void)co_await peer2->waitFor<agentxx::agent::WirePendingInterrupts>(
        [](const agentxx::agent::WirePendingInterrupts& l) {
            return !l.items.empty() && l.items[0].node == "wait";
        },
        3000
    );

    // 关闭客户端 1
    fx->close();
    XX_TEST_EXPECT_TRUE(fx->endpoint()->hasAliveUiConnection());

    // 等待 500ms (大于 gracePeriod 400ms): 客户端 2 仍在线, 轮次没有被取消
    co_await testSleep(ex, std::chrono::milliseconds{500});
    XX_TEST_EXPECT_FALSE(*turnCanceled);

    // 关闭客户端 2 (全部界面连接断开): 宽限期满, 轮次被取消, 挂起的询问结束
    peer2->close();
    XX_TEST_EXPECT_FALSE(fx->endpoint()->hasAliveUiConnection());
    co_await testSleep(ex, std::chrono::milliseconds{500});
    XX_TEST_EXPECT_TRUE(*turnCanceled);

    co_return;
}

// ---------------------------------------------------------------------------
// host 端点多连接接入: 两条连接可以并存 (互不踢掉), 握手应答带协议版本与
// 能力清单; 协议版本高于服务端时明确拒绝, 且不影响其它连接
// ---------------------------------------------------------------------------

/// 等一条消息: 等待期间推进夹具登记过的 agent io_context
/// - 服务端跑在 agent 的 io_context 上, 用例线程不跑它就会一直等下去
static asio::awaitable<std::optional<agentxx::agent::WireMessage>> recvPumping(
    asio::any_io_executor                                  ex,
    std::shared_ptr<agentxx::agent::AgentIOTransportBase> transport
) {
    struct State {
        std::optional<agentxx::agent::WireMessage> msg;
        bool                                       done = false;
    };
    auto state = std::make_shared<State>();
    asio::co_spawn(
        ex,
        keepAliveRun([t = std::move(transport), state]() -> asio::awaitable<void> {
            state->msg  = co_await t->recv();
            state->done = true;
        }),
        asio::detached
    );
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (!state->done && std::chrono::steady_clock::now() < deadline) {
        agentxx::test::pumpEndpointIos();
        co_await asio::post(ex, asio::use_awaitable);
    }
    co_return state->msg;
}
static asio::awaitable<void> test_endpoint_multi_client() {
    auto ex    = co_await asio::this_coro::executor;
    auto agent = makeBareAgent();

    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = agent->ioCtx;
    auto host     = agentxx::agent::AgentHost::create(std::move(hostCfg));
    host->attachRoot(agent);
    // 服务端跑在 agent 的 io_context 上: 登记进夹具的推进清单
    agentxx::test::registerEndpointIo(agent->ioCtx);
    // 进程内通道没有对端地址: 端点按本机连接处理, hello 的 token 不参与校验
    auto endpoint = host->endpoint();

    // 客户端一侧在用例线程上收发, 服务端一侧跑在 agent 的 io 线程上
    const auto agentEx = agent->ioCtx->get_executor();

    // 客户端 1 的 transport pair
    // 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    // (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
    auto pair1   = agentxx::agent::ChannelAgentIOTransport::makePair(ex, agentEx);
    auto client1 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair1.first));
    auto server1 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair1.second));

    // 客户端 2 的 transport pair
    auto pair2   = agentxx::agent::ChannelAgentIOTransport::makePair(ex, agentEx);
    auto client2 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair2.first));
    auto server2 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair2.second));

    // 服务端分别服务两条连接
    asio::co_spawn(
        agentEx,
        keepAliveRun([endpoint, server1]() -> asio::awaitable<void> {
            co_await endpoint->serveTransport(server1, {});
        }),
        asio::detached
    );
    asio::co_spawn(
        agentEx,
        keepAliveRun([endpoint, server2]() -> asio::awaitable<void> {
            co_await endpoint->serveTransport(server2, {});
        }),
        asio::detached
    );

    // 客户端 1 握手
    client1->send(
        agentxx::agent::WireHello{"secret-123", agentxx::agent::WireProtocol::kVersion, {}}
    );
    auto ack1 = co_await recvPumping(ex, client1);
    XX_TEST_EXPECT_TRUE(ack1.has_value());
    if (ack1) {
        auto* a = std::get_if<agentxx::agent::WireHelloAck>(&*ack1);
        XX_TEST_EXPECT_TRUE(a != nullptr && a->ok);
        if (a != nullptr) {
            // 服务端应答声明协议版本与能力
            XX_TEST_EXPECT_EQ(a->protocolVersion, agentxx::agent::WireProtocol::kVersion);
            XX_TEST_EXPECT_GE(a->capabilities.size(), size_t{1});
            XX_TEST_EXPECT_TRUE(a->error.empty());
        }
    }

    // 客户端 2 握手同一条服务
    client2->send(
        agentxx::agent::WireHello{"secret-123", agentxx::agent::WireProtocol::kVersion, {}}
    );
    auto ack2 = co_await recvPumping(ex, client2);
    XX_TEST_EXPECT_TRUE(ack2.has_value());
    if (ack2) {
        auto* a = std::get_if<agentxx::agent::WireHelloAck>(&*ack2);
        XX_TEST_EXPECT_TRUE(a != nullptr && a->ok);
    }

    // 两条连接并存: 后接入的连接不踢掉先接入的
    XX_TEST_EXPECT_TRUE(client1->alive());
    XX_TEST_EXPECT_TRUE(client2->alive());

    // 协议版本高于服务端: 明确拒绝, 且不影响其它连接
    {
        // 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
        // (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
        auto pair3 = agentxx::agent::ChannelAgentIOTransport::makePair(ex, agentEx);
        auto client3
            = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair3.first));
        auto server3
            = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair3.second));
        asio::co_spawn(
            agentEx,
            keepAliveRun([endpoint, server3]() -> asio::awaitable<void> {
                co_await endpoint->serveTransport(server3, {});
            }),
            asio::detached
        );
        client3->send(agentxx::agent::WireHello{
            .token           = "secret-123",
            .protocolVersion = agentxx::agent::WireProtocol::kVersion + 1,
        });
        auto ack3 = co_await recvPumping(ex, client3);
        XX_TEST_EXPECT_TRUE(ack3.has_value());
        if (ack3) {
            auto* a = std::get_if<agentxx::agent::WireHelloAck>(&*ack3);
            XX_TEST_EXPECT_TRUE(a != nullptr);
            if (a != nullptr) {
                XX_TEST_EXPECT_FALSE(a->ok);
                XX_TEST_EXPECT_TRUE(a->error.find("newer") != std::string::npos);
                XX_TEST_EXPECT_EQ(a->protocolVersion, agentxx::agent::WireProtocol::kVersion);
                XX_TEST_EXPECT_GE(a->capabilities.size(), size_t{1});
            }
        }
        XX_TEST_EXPECT_TRUE(client1->alive());
        client3->close();
    }

    client1->close();
    client2->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 23. 控制面 `/agent` 入口: 来源与密码鉴权
//     - 非本机来源: 未打开 public 回 not_public; 打开 public 后密码不对或未配置
//       密码回 not_authorized; 密码正确才进到 host 端点并收到 ok 的 hello_ack
//     - peer 为空 (进程内来源) 不做密码检查
// ---------------------------------------------------------------------------

static asio::awaitable<std::optional<agentxx::agent::WireHelloAck>> runAgentWsHandshake(
    const std::shared_ptr<agentxx::agent::AgentHost>& host,
    asio::any_io_executor                              agentEx,
    bool                                               isPublic,
    const std::string&                                 password,
    const std::string&                                 token,
    const std::string&                                 peer
) {
    auto ex = co_await asio::this_coro::executor;

    agentxx::control::ControlPlane::Config cfg;
    cfg.mode              = "tui";
    cfg.enableHttp        = false;
    cfg.enableDiscovery   = false;
    cfg.enableScheme      = false;
    cfg.password          = password;
    cfg.agentServerPublic = isPublic;
    auto plane            = agentxx::control::ControlPlane::create(host, cfg);

    auto pair   = agentxx::agent::ChannelAgentIOTransport::makePair(ex, agentEx);
    auto client = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair.first));
    auto server = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair.second));

    asio::co_spawn(
        agentEx,
        keepAliveRun([plane, server, peer]() -> asio::awaitable<void> {
            co_await agentxx::control::serveAgentWsConnection(*plane, server, peer);
        }),
        asio::detached
    );

    client->send(agentxx::agent::WireMessage{
        agentxx::agent::WireHello{token, agentxx::agent::WireProtocol::kVersion, {}}
    });
    auto                                        msg = co_await recvPumping(ex, client);
    std::optional<agentxx::agent::WireHelloAck> ack;
    if (msg) {
        if (auto* a = std::get_if<agentxx::agent::WireHelloAck>(&*msg)) {
            ack = *a;
        }
    }
    // 关闭连接: 让服务端协程从收包循环里退出
    client->close();
    co_await testSleep(ex, std::chrono::milliseconds{80});
    co_return ack;
}

static asio::awaitable<void> test_agent_ws_auth() {
    auto agent = makeBareAgent();

    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = agent->ioCtx;
    auto host     = agentxx::agent::AgentHost::create(std::move(hostCfg));
    host->attachRoot(agent);
    agentxx::test::registerEndpointIo(agent->ioCtx);
    const auto agentEx = agent->ioCtx->get_executor();

    // 1) 未打开 public: 非本机来源直接拒绝, 与密码对不对无关
    {
        auto ack = co_await runAgentWsHandshake(
            host,
            agentEx,
            /*isPublic=*/false,
            "pw-123",
            "pw-123",
            "203.0.113.5:5555"
        );
        XX_TEST_EXPECT_HAS_VALUE(ack);
        if (ack) {
            XX_TEST_EXPECT_FALSE(ack->ok);
            XX_TEST_EXPECT_TRUE(ack->error.starts_with("not_public"));
        }
    }
    // 2) 打开 public + 错误密码
    {
        auto ack = co_await runAgentWsHandshake(
            host,
            agentEx,
            /*isPublic=*/true,
            "pw-123",
            "wrong",
            "203.0.113.5:5555"
        );
        XX_TEST_EXPECT_HAS_VALUE(ack);
        if (ack) {
            XX_TEST_EXPECT_FALSE(ack->ok);
            XX_TEST_EXPECT_TRUE(ack->error.starts_with("not_authorized"));
        }
    }
    // 3) 打开 public 但没配置密码: 非本机来源同样拒绝
    {
        auto ack = co_await runAgentWsHandshake(
            host,
            agentEx,
            /*isPublic=*/true,
            "",
            "",
            "203.0.113.5:5555"
        );
        XX_TEST_EXPECT_HAS_VALUE(ack);
        if (ack) {
            XX_TEST_EXPECT_FALSE(ack->ok);
            XX_TEST_EXPECT_TRUE(ack->error.starts_with("not_authorized"));
        }
    }
    // 4) 打开 public + 正确密码: 握手成功 (协议版本与能力来自端点)
    {
        auto ack = co_await runAgentWsHandshake(
            host,
            agentEx,
            /*isPublic=*/true,
            "pw-123",
            "pw-123",
            "203.0.113.5:5555"
        );
        XX_TEST_EXPECT_HAS_VALUE(ack);
        if (ack) {
            XX_TEST_EXPECT_TRUE(ack->ok);
            XX_TEST_EXPECT_EQ(ack->protocolVersion, agentxx::agent::WireProtocol::kVersion);
            XX_TEST_EXPECT_GE(ack->capabilities.size(), size_t{1});
        }
    }
    // 5) 进程内来源 (peer 为空): 不做密码检查
    {
        auto ack = co_await runAgentWsHandshake(
            host,
            agentEx,
            /*isPublic=*/false,
            "pw-123",
            "whatever",
            ""
        );
        XX_TEST_EXPECT_HAS_VALUE(ack);
        if (ack) {
            XX_TEST_EXPECT_TRUE(ack->ok);
        }
    }
    co_return;
}

// ---------------------------------------------------------------------------
// 24. 控制面 HTTP 服务同时提供 `/agent`: TUI 配置下远程 WS 连接与进程内
//     channel 连接落到同一个 host 端点与同一个 SessionRuntime
//     - 两条连接各自关注同一会话, 都收到该会话的增量推送
//     - 请求的应答只回发起连接
// ---------------------------------------------------------------------------

/// 一条连接收到的消息 (按顺序保存, 供按类型与条件查找)
struct ConnectionInbox {
    mutable std::mutex                       mu;
    std::vector<agentxx::agent::WireMessage> messages;

    void push(agentxx::agent::WireMessage msg) {
        std::lock_guard<std::mutex> lock(mu);
        messages.push_back(std::move(msg));
    }

    template<typename T, typename Pred>
    bool has(Pred pred) const {
        std::lock_guard<std::mutex> lock(mu);
        for (const auto& m : messages) {
            if (auto* p = std::get_if<T>(&m); p != nullptr && pred(*p)) {
                return true;
            }
        }
        return false;
    }
};

/// 在用例 executor 上起接收循环, 把这条连接收到的消息放进 inbox
static void startInboxReceiver(
    asio::any_io_executor                                 ex,
    std::shared_ptr<agentxx::agent::AgentIOTransportBase> transport,
    std::shared_ptr<ConnectionInbox>                     inbox
) {
    asio::co_spawn(
        ex,
        keepAliveRun([transport, inbox]() -> asio::awaitable<void> {
            for (;;) {
                auto msg = co_await transport->recv();
                if (!msg) {
                    co_return;
                }
                inbox->push(std::move(*msg));
            }
        }),
        asio::detached
    );
}

/// 在用例 executor 上按条件轮询 (期间照常推进用例 executor 上的其它协程)
static asio::awaitable<bool> waitConditionOn(
    asio::any_io_executor  ex,
    std::function<bool()>  cond,
    int                    timeoutMs = 8000
) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) {
            co_return true;
        }
        asio::steady_timer         t(ex);
        t.expires_after(std::chrono::milliseconds{10});
        utilxx_base::AsioErrorCode ec;
        co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    co_return cond();
}

/// 测试收尾: 停控制面与会话运行时, 停掉 agent io 线程
static asio::awaitable<void> stopControlHttpTest(
    asio::any_io_executor                                 ex,
    const std::shared_ptr<agentxx::agent::AgentHost>&     host,
    const std::shared_ptr<agentxx::control::ControlPlane>& plane,
    const std::shared_ptr<asio::io_context>&              agentIoCtx,
    const std::shared_ptr<asio::executor_work_guard<asio::io_context::executor_type>>& work,
    std::thread&                                          ioThread
) {
    std::atomic<bool> planeStopped{false};
    asio::post(*agentIoCtx, [plane, &planeStopped]() {
        plane->stop();
        planeStopped.store(true, std::memory_order_release);
    });
    (void)co_await waitConditionOn(ex, [&]() {
        return planeStopped.load(std::memory_order_acquire);
    });
    std::atomic<bool> sessionsStopped{false};
    asio::post(*agentIoCtx, [host, &sessionsStopped]() {
        host->endpoint()->shutdownSessions();
        sessionsStopped.store(true, std::memory_order_release);
    });
    (void)co_await waitConditionOn(ex, [&]() {
        return sessionsStopped.load(std::memory_order_acquire);
    });
    {
        asio::steady_timer         t(ex);
        t.expires_after(std::chrono::milliseconds{200});
        utilxx_base::AsioErrorCode ec;
        co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    work->reset();
    agentIoCtx->stop();
    if (ioThread.joinable()) {
        ioThread.join();
    }
}

static asio::awaitable<void> test_control_http_agent_ws() {
    auto       ex         = co_await asio::this_coro::executor;
    auto       agent      = makeBareAgent();
    const auto agentIoCtx = agent->ioCtx;

    agentxx::agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx = agentIoCtx;
    auto host     = agentxx::agent::AgentHost::create(std::move(hostCfg));
    host->attachRoot(agent);

    agentxx::control::ControlPlane::Config planeCfg;
    planeCfg.mode            = "tui";
    planeCfg.host            = "127.0.0.1";
    planeCfg.port            = 0;
    planeCfg.password        = "ws-test-pw";
    planeCfg.enableHttp      = true;
    planeCfg.enableDiscovery = false;
    planeCfg.enableScheme    = false;
    auto plane               = agentxx::control::ControlPlane::create(host, planeCfg);

    // agent io 线程: HTTP 服务、端点与会话运行时都在它上面跑
    auto work = std::make_shared<asio::executor_work_guard<asio::io_context::executor_type>>(
        asio::make_work_guard(*agentIoCtx)
    );
    std::thread ioThread([io = agentIoCtx]() {
        io->run();
    });

    // 启动控制面 (在 agent io 线程上) 并等监听端口就绪
    std::atomic<uint16_t> readyPort{0};
    asio::post(*agentIoCtx, [plane, &readyPort]() {
        plane->start();
        readyPort.store(plane->port(), std::memory_order_release);
    });
    if (!(co_await waitConditionOn(ex, [&]() {
              return readyPort.load(std::memory_order_acquire) != 0;
          }))) {
        XX_TEST_EXPECT_TRUE(false);
        co_await stopControlHttpTest(ex, host, plane, agentIoCtx, work, ioThread);
        co_return;
    }
    const uint16_t port = readyPort.load(std::memory_order_acquire);
    XX_TEST_EXPECT_TRUE(port != 0);

    // ---- 连接 1: 进程内 channel (与 TUI 本地连接同一条路) ----
    auto pair = agentxx::agent::ChannelAgentIOTransport::makePair(
        ex,
        agentIoCtx->get_executor()
    );
    auto channelClient
        = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair.first));
    auto channelServer
        = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair.second));
    auto channelInbox = std::make_shared<ConnectionInbox>();
    startInboxReceiver(ex, channelClient, channelInbox);
    asio::post(*agentIoCtx, [host, agentIoCtx, channelServer]() mutable {
        auto endpoint = host->endpoint();
        asio::co_spawn(
            agentIoCtx->get_executor(),
            keepAliveRun([endpoint, channelServer]() -> asio::awaitable<void> {
                co_await endpoint->serveTransport(channelServer, {});
            }),
            asio::detached
        );
    });
    channelClient->send(agentxx::agent::WireMessage{
        agentxx::agent::WireHello{"", agentxx::agent::WireProtocol::kVersion, {}}
    });
    XX_TEST_EXPECT_TRUE(co_await waitConditionOn(ex, [&]() {
        return channelInbox->has<agentxx::agent::WireHelloAck>(
            [](const agentxx::agent::WireHelloAck& ack) {
                return ack.ok;
            }
        );
    }));

    // ---- 连接 2: `/agent` WebSocket (TUI 形态也开着这条路由) ----
    agentxx::agent::WsAgentIOTransport::Config wsCfg;
    wsCfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig clientCfg;
    clientCfg.recvTimeout = std::chrono::seconds{10};
    const auto wsUrl      = "ws://127.0.0.1:" + std::to_string(port) + "/agent";
    auto       ws         = std::make_shared<agentxx::agent::WsAgentIOTransport>(
        ex,
        wsUrl,
        planeCfg.password,
        wsCfg,
        clientCfg
    );
    const bool connected = co_await ws->connect(
        agentxx::agent::WireHello{planeCfg.password, agentxx::agent::WireProtocol::kVersion, {}}
    );
    XX_TEST_EXPECT_TRUE(connected);
    if (!connected) {
        ws->close();
        channelClient->close();
        co_await stopControlHttpTest(ex, host, plane, agentIoCtx, work, ioThread);
        co_return;
    }
    auto wsInbox = std::make_shared<ConnectionInbox>();
    startInboxReceiver(ex, ws, wsInbox);

    // ---- 两条连接关注同一个会话 ----
    const std::string sessionId       = "control-ws-session";
    const uint64_t    focusReqChannel = 7001;
    const uint64_t    focusReqWs      = 7002;
    channelClient->send(agentxx::agent::WireMessage{
        agentxx::agent::WireSessionFocus{
            .agentId     = "root",
            .sessionId   = sessionId,
            .requestId       = focusReqChannel,
            .historyTail = 0,
        }
    });
    ws->send(agentxx::agent::WireMessage{
        agentxx::agent::WireSessionFocus{
            .agentId     = "root",
            .sessionId   = sessionId,
            .requestId       = focusReqWs,
            .historyTail = 0,
        }
    });
    XX_TEST_EXPECT_TRUE(co_await waitConditionOn(ex, [&]() {
        return channelInbox->has<agentxx::agent::WireReply>(
                   [focusReqChannel](const agentxx::agent::WireReply& r) {
                       return r.requestId == focusReqChannel && r.ok;
                   }
               )
               && wsInbox->has<agentxx::agent::WireReply>(
                   [focusReqWs](const agentxx::agent::WireReply& r) {
                       return r.requestId == focusReqWs && r.ok;
                   }
               );
    }));

    // ---- 会话推送: 两条连接都收到同一条 delta ----
    struct RuntimeSlot {
        std::mutex                                      mu;
        std::shared_ptr<agentxx::agent::SessionRuntime> runtime;
    };
    auto slot = std::make_shared<RuntimeSlot>();
    asio::post(*agentIoCtx, [host, slot, sessionId]() {
        auto                        runtime = host->endpoint()->findSessionRuntime("root", sessionId);
        std::lock_guard<std::mutex> lock(slot->mu);
        slot->runtime = std::move(runtime);
    });
    XX_TEST_EXPECT_TRUE(co_await waitConditionOn(ex, [&]() {
        std::lock_guard<std::mutex> lock(slot->mu);
        return slot->runtime != nullptr;
    }));
    asio::post(*agentIoCtx, [slot]() {
        std::shared_ptr<agentxx::agent::SessionRuntime> runtime;
        {
            std::lock_guard<std::mutex> lock(slot->mu);
            runtime = slot->runtime;
        }
        if (!runtime) {
            return;
        }
        agentxx::agent::WireDelta delta;
        delta.type = agentxx::agent::WireDelta::Type::TextToken;
        delta.seq  = 1;
        delta.text = "shared-session-delta";
        runtime->publishFromSession(agentxx::agent::WireMessage{std::move(delta)});
    });
    XX_TEST_EXPECT_TRUE(co_await waitConditionOn(ex, [&]() {
        const auto matchDelta = [](const ConnectionInbox& inbox) {
            return inbox.has<agentxx::agent::WireDelta>(
                [](const agentxx::agent::WireDelta& d) {
                    return d.seq == 1 && d.text == "shared-session-delta";
                }
            );
        };
        return matchDelta(*channelInbox) && matchDelta(*wsInbox);
    }));

    // ---- 应答只回发起连接: WS 发的请求只回 WS ----
    const uint64_t wsReqId = 7010;
    ws->send(agentxx::agent::WireMessage{
        agentxx::agent::WireGetViewMessages{
            .agentId   = "root",
            .sessionId = sessionId,
            .requestId     = wsReqId,
        }
    });
    XX_TEST_EXPECT_TRUE(co_await waitConditionOn(ex, [&]() {
        return wsInbox->has<agentxx::agent::WireReply>(
            [wsReqId](const agentxx::agent::WireReply& r) {
                return r.requestId == wsReqId;
            }
        );
    }));
    {
        // 给可能串线的投递留一段时间
        asio::steady_timer         t(ex);
        t.expires_after(std::chrono::milliseconds{200});
        utilxx_base::AsioErrorCode ec;
        co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    XX_TEST_EXPECT_FALSE(channelInbox->has<agentxx::agent::WireReply>(
        [wsReqId](const agentxx::agent::WireReply& r) {
            return r.requestId == wsReqId;
        }
    ));

    // ---- 反向: channel 发的请求只回 channel ----
    const uint64_t channelReqId = 7011;
    channelClient->send(agentxx::agent::WireMessage{
        agentxx::agent::WireGetContext{
            .agentId   = "root",
            .sessionId = sessionId,
            .requestId     = channelReqId,
        }
    });
    XX_TEST_EXPECT_TRUE(co_await waitConditionOn(ex, [&]() {
        return channelInbox->has<agentxx::agent::WireReply>(
            [channelReqId](const agentxx::agent::WireReply& r) {
                return r.requestId == channelReqId;
            }
        );
    }));
    {
        asio::steady_timer         t(ex);
        t.expires_after(std::chrono::milliseconds{200});
        utilxx_base::AsioErrorCode ec;
        co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    XX_TEST_EXPECT_FALSE(wsInbox->has<agentxx::agent::WireReply>(
        [channelReqId](const agentxx::agent::WireReply& r) {
            return r.requestId == channelReqId;
        }
    ));

    // ---- 收尾 ----
    ws->close();
    channelClient->close();
    // 等两条连接从端点上摘掉 (服务端收包循环退出并撤掉日志转发)
    auto drained = std::make_shared<std::atomic<bool>>(false);
    asio::co_spawn(
        agentIoCtx->get_executor(),
        keepAliveRun([host, drained]() -> asio::awaitable<void> {
            const auto agentEx  = co_await asio::this_coro::executor;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
            while (host->endpoint()->connectionCount() != 0
                   && std::chrono::steady_clock::now() < deadline) {
                asio::steady_timer         t(agentEx);
                t.expires_after(std::chrono::milliseconds{10});
                utilxx_base::AsioErrorCode ec;
                co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
            }
            drained->store(true, std::memory_order_release);
        }),
        asio::detached
    );
    XX_TEST_EXPECT_TRUE(co_await waitConditionOn(ex, [&]() {
        return drained->load(std::memory_order_acquire);
    }));
    {
        asio::steady_timer         t(ex);
        t.expires_after(std::chrono::milliseconds{50});
        utilxx_base::AsioErrorCode ec;
        co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    co_await stopControlHttpTest(ex, host, plane, agentIoCtx, work, ioThread);
    co_return;
}
// ---------------------------------------------------------------------------
// 22. viewMessages 历史分页: 尾窗同步 + WireGetViewMessages 分页拉取
//     (initialSyncTailCount>0 时首次接入仅同步末尾窗口; 客户端按绝对下标
//      向上分页拉取更早历史; beforeIndex==0 回退从末尾取; count==0 用默认页大小;
//      viewMessages append-only 保证绝对下标恒定)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_view_messages_pagination() {
    // 最小 BaseAgent + 预置 250 条历史消息 (msg_000001..msg_000250 / m1..m250)
    auto agent = makeBareAgent();

    const size_t kTotal = 250;
    auto         sess   = agent->agentContext->getSession("pag-session");
    for (size_t i = 1; i <= kTotal; ++i) {
        sess->appendViewMessage(agentxx::agent::ViewMessage::makeText(
            agentxx::agent::ViewMessage::Role::User,
            "m" + std::to_string(i)
        ));
    }

    // 服务端默认尾窗 100 条 (session_focus 未声明 historyTail 时用它)
    auto fx = EndpointFixture::create(agent, /*deltaBufferCap=*/0, /*initialSyncTailCount=*/100);
    fx->hello();
    fx->focus("pag-session", /*historyTail=*/-1);

    // ---- 首次关注 (lastSeq=0): 尾窗 sync [150, 250) ----
    auto sync = co_await fx->waitFor<agentxx::agent::WireSyncPayload>(
        [](const agentxx::agent::WireSyncPayload&) {
            return true;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(sync);
    uint64_t windowStart = 0;
    if (sync) {
        XX_TEST_EXPECT_EQ(sync->messages.size(), size_t{100});
        XX_TEST_EXPECT_EQ(sync->fromIndex, uint64_t{150});
        XX_TEST_EXPECT_EQ(sync->totalMessages, static_cast<uint64_t>(kTotal));
        windowStart = sync->fromIndex;
        if (sync->messages.size() == 100) {
            // 尾窗内容: msg_000151..msg_000250
            XX_TEST_EXPECT_EQ(sync->messages.front().id, std::string("msg_000151"));
            XX_TEST_EXPECT_EQ(sync->messages.back().id, std::string("msg_000250"));
        }
    }
    // 关注后还会收到上下文统计
    XX_TEST_EXPECT_TRUE(fx->has<agentxx::agent::WireContextStats>());

    // 分页请求: 回 WireReply (data = {startIndex, totalCount, messages})
    auto getPage = [&](const std::string& sessionId, uint64_t beforeIndex, uint32_t count)
        -> asio::awaitable<std::optional<agentxx::agent::WireDataViewMessages>> {
        agentxx::agent::WireGetViewMessages req;
        req.agentId     = "root";
        req.sessionId   = sessionId;
        req.beforeIndex = beforeIndex;
        req.count       = count;
        req.requestId       = fx->nextReqId();
        const uint64_t requestId = req.requestId;
        fx->send(agentxx::agent::WireMessage{std::move(req)});
        auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
        if (!reply || !reply->ok) {
            co_return std::nullopt;
        }
        co_return agentxx::agent::io::replyDataViewMessagesFromJson(reply->data);
    };

    // ---- 分页请求: 窗口上方 [50, 150) ----
    auto page1 = co_await getPage("pag-session", windowStart, 100);
    XX_TEST_EXPECT_HAS_VALUE(page1);
    if (page1) {
        XX_TEST_EXPECT_EQ(page1->startIndex, uint64_t{50});
        XX_TEST_EXPECT_EQ(page1->totalCount, static_cast<uint64_t>(kTotal));
        XX_TEST_EXPECT_EQ(page1->messages.size(), size_t{100});
        if (page1->messages.size() == 100) {
            // 绝对下标连续: [50,150) ↔ msg_000051..msg_000150
            XX_TEST_EXPECT_EQ(page1->messages.front().id, std::string("msg_000051"));
            XX_TEST_EXPECT_EQ(page1->messages.back().id, std::string("msg_000150"));
            XX_TEST_EXPECT_EQ(page1->messages.front().text, std::string("m51"));
        }
    }

    // ---- 分页请求: 剩余头部不足一页时截断 [0, 50) ----
    auto page2 = co_await getPage("pag-session", 50, 100);
    XX_TEST_EXPECT_HAS_VALUE(page2);
    if (page2) {
        XX_TEST_EXPECT_EQ(page2->startIndex, uint64_t{0});
        XX_TEST_EXPECT_EQ(page2->totalCount, static_cast<uint64_t>(kTotal));
        XX_TEST_EXPECT_EQ(page2->messages.size(), size_t{50});
        if (page2->messages.size() == 50) {
            XX_TEST_EXPECT_EQ(page2->messages.front().id, std::string("msg_000001"));
            XX_TEST_EXPECT_EQ(page2->messages.back().id, std::string("msg_000050"));
        }
    }

    // ---- beforeIndex == 0 默认语义: 从末尾向前取 count 条 ----
    auto page3 = co_await getPage("pag-session", 0, 3);
    XX_TEST_EXPECT_HAS_VALUE(page3);
    if (page3) {
        XX_TEST_EXPECT_EQ(page3->startIndex, static_cast<uint64_t>(kTotal - 3));
        XX_TEST_EXPECT_EQ(page3->messages.size(), size_t{3});
        if (page3->messages.size() == 3) {
            XX_TEST_EXPECT_EQ(page3->messages.back().text, std::string("m250"));
        }
    }

    // ---- count == 0: 使用服务端默认页大小 (100) ----
    auto page4 = co_await getPage("pag-session", 200, 0);
    XX_TEST_EXPECT_HAS_VALUE(page4);
    if (page4) {
        XX_TEST_EXPECT_EQ(page4->startIndex, uint64_t{100});
        XX_TEST_EXPECT_EQ(page4->messages.size(), size_t{100});
    }

    // ---- 越界 beforeIndex 限制到总数; 不存在的会话回空页 ----
    auto page5 = co_await getPage("pag-session", 99999, 10);
    XX_TEST_EXPECT_HAS_VALUE(page5);
    if (page5) {
        XX_TEST_EXPECT_EQ(page5->startIndex, static_cast<uint64_t>(kTotal - 10));
        XX_TEST_EXPECT_EQ(page5->messages.size(), size_t{10});
    }
    auto page6 = co_await getPage("no-such-session", 10, 5);
    XX_TEST_EXPECT_HAS_VALUE(page6);
    if (page6) {
        XX_TEST_EXPECT_TRUE(page6->messages.empty());
        XX_TEST_EXPECT_EQ(page6->totalCount, uint64_t{0});
    }

    fx->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 24. 展示历史窗口化 + 会话库: 尾窗同步 / 跨窗口分页 / 重启后继续分页 /
//     historyTail 声明 / 增量补拉前先刷展示历史
// - 服务端只常驻尾部窗口 (session.view_window_messages), 更早的页回库读
// - 客户端在 session_focus 里声明首屏要多少条: -1 用服务端默认, 0 完整同步, >0 尾窗
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_view_paging_with_store() {
    auto ex = co_await asio::this_coro::executor;

    const auto dataDir = std::filesystem::temp_directory_path()
                         / fmt::format(
                             "agentxx_view_window_test_{}",
                             std::chrono::steady_clock::now().time_since_epoch().count()
                         );
    {
        std::error_code ec;
        std::filesystem::create_directories(dataDir, ec);
    }

    const size_t kTotal  = 200;
    const size_t kWindow = 50;

    auto makeAgent = [&]() {
        auto cfg                       = std::make_shared<agentxx::agent::AgentConfig>();
        cfg->model.baseUrl             = "http://127.0.0.1:1";
        cfg->model.apiKey              = "EMPTY";
        cfg->model.modelName           = "test-model";
        cfg->dataDir                   = dataDir.string();
        cfg->enableSessionStore        = true;
        cfg->sessionViewWindowMessages = kWindow;
        return std::make_shared<agentxx::agent::BaseAgent>(cfg);
    };

    // 分页请求: 回 WireReply (data = {startIndex, totalCount, messages})
    auto getPage = [](const std::shared_ptr<EndpointFixture>& fx,
                      const std::string&                     sessionId,
                      uint64_t                               beforeIndex,
                      uint32_t                               count)
        -> asio::awaitable<std::optional<agentxx::agent::WireDataViewMessages>> {
        agentxx::agent::WireGetViewMessages req;
        req.agentId     = "root";
        req.sessionId   = sessionId;
        req.beforeIndex = beforeIndex;
        req.count       = count;
        req.requestId       = fx->nextReqId();
        const uint64_t requestId = req.requestId;
        fx->send(agentxx::agent::WireMessage{std::move(req)});
        auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
        if (!reply || !reply->ok) {
            co_return std::nullopt;
        }
        co_return agentxx::agent::io::replyDataViewMessagesFromJson(reply->data);
    };

    // ---- 第一段: 带会话库 + 窗口 50 ----
    {
        auto agent = makeAgent();
        auto sess  = agent->agentContext->getSession("pag-win");
        for (size_t i = 1; i <= kTotal; ++i) {
            sess->appendViewMessage(agentxx::agent::ViewMessage::makeText(
                agentxx::agent::ViewMessage::Role::User,
                "w" + std::to_string(i)
            ));
        }
        sess->flushViewMessages();
        // 内存里只留尾部窗口, 总数仍是全量 (绝对下标 = seq - 1)
        XX_TEST_EXPECT_TRUE(sess->viewWindow().size() <= kWindow);
        XX_TEST_EXPECT_EQ(sess->viewMessageCount(), kTotal);
        XX_TEST_EXPECT_TRUE(sess->viewMessageAt(0) == nullptr);

        // 服务端默认尾窗 100 (session_focus 未声明 historyTail 时用它)
        auto fx = EndpointFixture::create(agent, /*deltaBufferCap=*/0, /*initialSyncTailCount=*/100);
        fx->hello();

        // ---- 首次关注未声明 historyTail: 用服务端默认 100 -> 尾窗 [100, 200) ----
        fx->focus("pag-win", /*historyTail=*/-1);
        auto tailSync = co_await fx->waitFor<agentxx::agent::WireSyncPayload>(
            [](const agentxx::agent::WireSyncPayload&) {
                return true;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(tailSync);
        if (tailSync.has_value()) {
            XX_TEST_EXPECT_EQ(tailSync->fromIndex, uint64_t{100});
            XX_TEST_EXPECT_EQ(tailSync->totalMessages, static_cast<uint64_t>(kTotal));
            XX_TEST_EXPECT_EQ(tailSync->messages.size(), size_t{100});
            if (!tailSync->messages.empty()) {
                XX_TEST_EXPECT_EQ(tailSync->messages.front().text, std::string{"w101"});
                XX_TEST_EXPECT_EQ(tailSync->messages.back().text, std::string{"w200"});
            }
        }

        // ---- 跨窗口边界页 [40, 140): 前半段回库、后半段在内存 ----
        auto page = co_await getPage(fx, "pag-win", 140, 100);
        XX_TEST_EXPECT_HAS_VALUE(page);
        if (page.has_value()) {
            XX_TEST_EXPECT_EQ(page->startIndex, uint64_t{40});
            XX_TEST_EXPECT_EQ(page->totalCount, static_cast<uint64_t>(kTotal));
            XX_TEST_EXPECT_EQ(page->messages.size(), size_t{100});
            if (page->messages.size() == 100) {
                XX_TEST_EXPECT_EQ(page->messages.front().text, std::string{"w41"});
                XX_TEST_EXPECT_EQ(page->messages.front().id, std::string{"msg_000041"});
                XX_TEST_EXPECT_EQ(page->messages.back().text, std::string{"w140"});
            }
        }

        // ---- 最头部一页 [0, 50): 完全回库 ----
        auto head = co_await getPage(fx, "pag-win", 50, 50);
        XX_TEST_EXPECT_HAS_VALUE(head);
        if (head.has_value()) {
            XX_TEST_EXPECT_EQ(head->startIndex, uint64_t{0});
            XX_TEST_EXPECT_EQ(head->messages.size(), size_t{50});
            if (!head->messages.empty()) {
                XX_TEST_EXPECT_EQ(head->messages.front().text, std::string{"w1"});
                XX_TEST_EXPECT_EQ(head->messages.back().text, std::string{"w50"});
            }
        }

        // ---- 增量补拉前先刷展示历史: 刚定稿 (还在节流窗口) 的行不能丢 ----
        // append 后不 flush: 上一行写入数据库距今 <3s, 这一行只进了待写入磁盘队列
        const auto lateId = sess->appendViewMessage(
            agentxx::agent::ViewMessage::makeText(
                agentxx::agent::ViewMessage::Role::Assistant,
                "late-line"
            )
        );
        XX_TEST_EXPECT_EQ(lateId, std::string{"msg_000201"});

        // 客户端已持有 200 条展示历史 (afterViewSeq = 200), delta 缓冲为空
        auto peer3 = fx->addConnection();
        peer3->hello();
        peer3->focus("pag-win", /*historyTail=*/0, "en", /*lastSeq=*/0, /*afterViewSeq=*/kTotal);
        auto incSync = co_await peer3->waitFor<agentxx::agent::WireSyncPayload>(
            [](const agentxx::agent::WireSyncPayload&) {
                return true;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(incSync);
        if (incSync.has_value()) {
            XX_TEST_EXPECT_TRUE(incSync->incremental);
            XX_TEST_EXPECT_EQ(incSync->fromIndex, static_cast<uint64_t>(kTotal));
            XX_TEST_EXPECT_EQ(incSync->messages.size(), size_t{1});
            if (!incSync->messages.empty()) {
                XX_TEST_EXPECT_EQ(incSync->messages.front().text, std::string{"late-line"});
            }
        }
        peer3->close();

        // ---- 声明 historyTail = 0: 完整同步 ----
        auto peer4 = fx->addConnection();
        peer4->hello();
        peer4->focus("pag-win", /*historyTail=*/0);
        auto fullSync = co_await peer4->waitFor<agentxx::agent::WireSyncPayload>(
            [](const agentxx::agent::WireSyncPayload&) {
                return true;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(fullSync);
        if (fullSync.has_value()) {
            XX_TEST_EXPECT_EQ(fullSync->fromIndex, uint64_t{0});
            XX_TEST_EXPECT_EQ(fullSync->totalMessages, static_cast<uint64_t>(kTotal + 1));
            XX_TEST_EXPECT_EQ(fullSync->messages.size(), kTotal + 1);
            if (!fullSync->messages.empty()) {
                XX_TEST_EXPECT_EQ(fullSync->messages.front().text, std::string{"w1"});
                XX_TEST_EXPECT_EQ(fullSync->messages.back().text, std::string{"late-line"});
            }
        }
        peer4->close();

        // ---- 声明 historyTail = 20: 尾窗 ----
        auto peer5 = fx->addConnection();
        peer5->hello();
        peer5->focus("pag-win", /*historyTail=*/20);
        auto tail20 = co_await peer5->waitFor<agentxx::agent::WireSyncPayload>(
            [](const agentxx::agent::WireSyncPayload&) {
                return true;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(tail20);
        if (tail20.has_value()) {
            XX_TEST_EXPECT_EQ(tail20->fromIndex, static_cast<uint64_t>(kTotal + 1 - 20));
            XX_TEST_EXPECT_EQ(tail20->messages.size(), size_t{20});
        }
        peer5->close();

        fx->endpoint()->shutdownSessions();
        fx->close();
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }

    // ---- 第二段: 重启 (新 agent, 同一数据目录) 后继续分页 ----
    {
        auto agent = makeAgent();
        auto sess  = agent->agentContext->getSession("pag-win");
        // 恢复出来的就是尾部窗口, 总数延续
        XX_TEST_EXPECT_EQ(sess->viewMessageCount(), kTotal + 1);
        XX_TEST_EXPECT_TRUE(sess->viewWindow().size() <= kWindow);
        XX_TEST_EXPECT_EQ(sess->viewWindowBase() + sess->viewWindow().size(), kTotal + 1);

        // 默认完整同步 (initialSyncTailCount=0), 全部内容都要从库+内存拼出来
        auto fx = EndpointFixture::create(agent);
        fx->hello();
        fx->focus("pag-win", /*historyTail=*/-1);
        auto fullSync = co_await fx->waitFor<agentxx::agent::WireSyncPayload>(
            [](const agentxx::agent::WireSyncPayload&) {
                return true;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(fullSync);
        if (fullSync.has_value()) {
            XX_TEST_EXPECT_EQ(fullSync->totalMessages, static_cast<uint64_t>(kTotal + 1));
            XX_TEST_EXPECT_EQ(fullSync->messages.size(), kTotal + 1);
            if (fullSync->messages.size() == kTotal + 1) {
                XX_TEST_EXPECT_EQ(fullSync->messages.front().text, std::string{"w1"});
                XX_TEST_EXPECT_EQ(fullSync->messages[100].text, std::string{"w101"});
                XX_TEST_EXPECT_EQ(fullSync->messages.back().text, std::string{"late-line"});
            }
        }
        fx->endpoint()->shutdownSessions();
        fx->close();
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }

    for (int attempt = 0; attempt < 40; ++attempt) {
        std::error_code ec;
        std::filesystem::remove_all(dataDir, ec);
        if (!ec || !std::filesystem::exists(dataDir)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    co_return;
}

// ---------------------------------------------------------------------------
// 22. 服务端消息队列与调度: 排队、成功自动连续执行、取消暂停、插队立即执行
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_message_queue() {
    auto ex = co_await asio::this_coro::executor;

    auto       sim            = startDaSimServer();
    const auto baseUrl        = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content = "echo response from queue test";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = baseUrl;
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "default-model";
    auto agent           = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    co_await agent->init();

    auto fx = EndpointFixture::create(agent);
    fx->hello();
    fx->focus("queue-test-session", /*historyTail=*/0);

    // 发送两轮输入 (第一轮立即执行, 第二轮进入队列)
    fx->sendInput("queue-test-session", "turn 1");
    fx->sendInput("queue-test-session", "turn 2");

    // 两轮均执行完毕 (第一轮成功, 自动执行第二轮)
    auto t1 = co_await fx->waitFor<agentxx::agent::WireTurnResult>(
        [](const agentxx::agent::WireTurnResult&) {
            return true;
        },
        15000
    );
    XX_TEST_EXPECT_HAS_VALUE(t1);
    if (t1) {
        XX_TEST_EXPECT_TRUE(!t1->hasError && !t1->interrupted);
    }
    auto t2 = co_await fx->waitFor<agentxx::agent::WireTurnResult>(
        [](const agentxx::agent::WireTurnResult&) {
            return true;
        },
        15000
    );
    XX_TEST_EXPECT_HAS_VALUE(t2);
    if (t2) {
        XX_TEST_EXPECT_TRUE(!t2->hasError && !t2->interrupted);
    }

    // 取消后暂停自动调度: 发送 turn 3 和 turn 4, 发送取消
    fx->sendInput("queue-test-session", "turn 3");
    fx->sendInput("queue-test-session", "turn 4");
    fx->cancel("queue-test-session");

    // turn 3 被中断
    auto t3 = co_await fx->waitFor<agentxx::agent::WireTurnResult>(
        [](const agentxx::agent::WireTurnResult&) {
            return true;
        },
        15000
    );
    XX_TEST_EXPECT_HAS_VALUE(t3);
    if (t3) {
        XX_TEST_EXPECT_TRUE(t3->interrupted || t3->hasError);
    }
    co_await fx->sleepFor(std::chrono::milliseconds{200});
    // turn 4 没有自动执行
    XX_TEST_EXPECT_EQ(fx->countOf<agentxx::agent::WireTurnResult>(), size_t{0});

    // 插队执行 (WireInterruptAndRunNext) 唤醒执行 turn 4
    {
        agentxx::agent::WireInterruptAndRunNext next;
        next.agentId   = "root";
        next.sessionId = "queue-test-session";
        next.requestId     = fx->nextReqId();
        fx->send(agentxx::agent::WireMessage{std::move(next)});
    }
    auto t4 = co_await fx->waitFor<agentxx::agent::WireTurnResult>(
        [](const agentxx::agent::WireTurnResult&) {
            return true;
        },
        15000
    );
    XX_TEST_EXPECT_HAS_VALUE(t4);
    if (t4) {
        XX_TEST_EXPECT_TRUE(!t4->hasError && !t4->interrupted);
    }

    fx->endpoint()->shutdownSessions();
    fx->close();
    sim.stop();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

// ---------------------------------------------------------------------------
// 23. 异常中断暂停后新输入应立即执行
//     (回归: 轮次错误/取消/中断使队列暂停后, 用户后续从 TUI 发送的
//     新消息曾永久滞留消息队列等待, 只能手动点击 insert 才能恢复)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_queue_resume_after_abort() {
    auto ex = co_await asio::this_coro::executor;

    auto       sim            = startDaSimServer();
    const auto baseUrl        = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content = "echo response from queue resume test";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_fail_count       = 0;

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = baseUrl;
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "default-model";
    // 重试 1 次即停止: 注入失败时轮次确定性地以错误结束 (缩短退避等待)
    cfg->llmMaxRetry = 1;

    auto agent = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    co_await agent->init();

    auto fx = EndpointFixture::create(agent);
    fx->hello();
    fx->focus("queue-resume-test-session", /*historyTail=*/0);

    // 取下一条轮次结果
    auto nextTurn = [&]() -> asio::awaitable<std::optional<agentxx::agent::WireTurnResult>> {
        co_return co_await fx->waitFor<agentxx::agent::WireTurnResult>(
            [](const agentxx::agent::WireTurnResult&) {
                return true;
            },
            15000
        );
    };

    // ---- 1) turn1 正常执行成功 (空闲 + 队列空 -> 立即执行) ----
    fx->sendInput("queue-resume-test-session", "turn 1");
    auto r1 = co_await nextTurn();
    XX_TEST_EXPECT_HAS_VALUE(r1);
    if (r1) {
        XX_TEST_EXPECT_TRUE(!r1->hasError && !r1->interrupted);
    }

    // ---- 2) 注入 LLM 失败 -> turn2 异常结束, 队列进入暂停态 ----
    g_da_sim_fail_count = 2; // 1 次请求失败 + 1 次重试失败
    fx->sendInput("queue-resume-test-session", "turn 2");
    auto r2 = co_await nextTurn();
    XX_TEST_EXPECT_HAS_VALUE(r2);
    if (r2) {
        XX_TEST_EXPECT_TRUE(r2->hasError);
    }
    g_da_sim_fail_count = 0;

    // ---- 3) 回归核心: 异常中断后队列已空且空闲, 用户新输入必须解除暂停立即执行 ----
    fx->sendInput("queue-resume-test-session", "turn 3");
    auto r3 = co_await nextTurn();
    XX_TEST_EXPECT_HAS_VALUE(r3);
    if (r3) {
        XX_TEST_EXPECT_TRUE(!r3->hasError && !r3->interrupted);
    }

    // ---- 4) 空闲时收到取消 (无轮次进行中): 不应使后续新输入滞留队列 ----
    fx->cancel("queue-resume-test-session");
    co_await fx->sleepFor(std::chrono::milliseconds{100});
    fx->sendInput("queue-resume-test-session", "turn 4");
    auto r4 = co_await nextTurn();
    XX_TEST_EXPECT_HAS_VALUE(r4);
    if (r4) {
        XX_TEST_EXPECT_TRUE(!r4->hasError && !r4->interrupted);
    }

    // ---- 5) 回归: 积压消息 (backlog) + 暂停态 + 用户新输入 -> 解除暂停恢复执行, 不死锁 ----
    // 发送 turn 5 开始运行, 同时排队 turn 6 (进入积压队列), 再取消 turn 5
    fx->sendInput("queue-resume-test-session", "turn 5");
    fx->sendInput("queue-resume-test-session", "turn 6 (backlog)");
    fx->cancel("queue-resume-test-session");
    auto r5 = co_await nextTurn();
    XX_TEST_EXPECT_HAS_VALUE(r5);
    if (r5) {
        XX_TEST_EXPECT_TRUE(r5->interrupted || r5->hasError);
    }
    // 等待确认 turn 6 因队列暂停而没有自动执行
    co_await fx->sleepFor(std::chrono::milliseconds{150});
    XX_TEST_EXPECT_EQ(fx->countOf<agentxx::agent::WireTurnResult>(), size_t{0});

    // 此时处于: 空闲 + 队列非空 (含 turn 6) + 队列暂停
    // 用户发送新消息 turn 7: 必须解除暂停并唤醒循环, 使 turn 6 和 turn 7 均得到执行
    fx->sendInput("queue-resume-test-session", "turn 7 (new input)");
    auto r6 = co_await nextTurn();
    auto r7 = co_await nextTurn();
    XX_TEST_EXPECT_HAS_VALUE(r6);
    XX_TEST_EXPECT_HAS_VALUE(r7);
    if (r6) {
        XX_TEST_EXPECT_TRUE(!r6->hasError && !r6->interrupted);
    }
    if (r7) {
        XX_TEST_EXPECT_TRUE(!r7->hasError && !r7->interrupted);
    }

    fx->endpoint()->shutdownSessions();
    fx->close();
    sim.stop();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 新增模型配置 (WireAddModel: 校验 -> 写入 {data_dir}/agentxx-config.yaml ->
// 注册 -> 当前会话立即切换)
// ---------------------------------------------------------------------------

/// 本组测试专用的临时数据目录 (唯一; 用例结束删除)
static std::filesystem::path tempAddModelDataDir() {
    auto path = std::filesystem::temp_directory_path()
                / fmt::format(
                    "agentxx_add_model_test_{}",
                    std::chrono::steady_clock::now().time_since_epoch().count()
                );
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return path;
}

static std::string readWholeFile(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
}

static asio::awaitable<void> test_add_model_config_via_wire() {
    const auto dataDir = tempAddModelDataDir();
    const auto cfgPath = dataDir / "agentxx-config.yaml";

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->dataDir         = dataDir.string();
    cfg->model.baseUrl   = "http://127.0.0.1:1";
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "existing";
    agentxx::agent::ModelConfig existing;
    existing.name                    = "existing";
    existing.baseUrl                 = "http://127.0.0.1:1";
    existing.apiKey                  = "EMPTY";
    existing.modelName               = "existing";
    cfg->availableModels["existing"] = existing;
    auto agent                       = std::make_shared<agentxx::agent::BaseAgent>(cfg);

    // 最小加载: 不跑 agent->init() (测试不需要图/工具), 只补上模型注册表
    // (selectModel 要求注册表里有该模型才会切换会话模型)
    agent->agentContext->modelRegistry = std::make_shared<agentxx::agent::ModelProviderRegistry>();
    agent->agentContext->modelRegistry->registerModel("existing", existing);

    auto fx = EndpointFixture::create(agent);
    fx->hello();
    fx->focus("add-model-session", /*historyTail=*/0);

    // ---- 1. 正常新增: 应答成功 + 模型清单带回新模型 + 当前会话切到新模型 ----
    {
        agentxx::agent::WireModelAdd req;
        req.agentId        = "root";
        req.sessionId      = "add-model-session";
        req.name           = "added-by-wire";
        req.modelType      = "openai";
        req.baseUrl        = "https://api.example.com/v1";
        req.apiKey         = "sk-wire";
        req.modelName      = "gpt-wire";
        req.imageInput     = true;
        req.sendThinking   = true;
        req.extraApiConfig = utilxx_base::Json::parse(R"({"reasoning_effort":"high"})");
        req.requestId          = fx->nextReqId();
        const uint64_t requestId = req.requestId;
        fx->send(agentxx::agent::WireMessage{std::move(req)});

        auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(reply);
        if (reply) {
            XX_TEST_EXPECT_TRUE(reply->ok);
            XX_TEST_EXPECT_TRUE(reply->error.empty());
            auto data = agentxx::agent::io::replyDataNameFromJson(reply->data);
            XX_TEST_EXPECT_EQ(data.name, std::string("added-by-wire"));
        }

        // 当前会话已切到新模型
        auto mi = co_await fx->waitFor<agentxx::agent::WireModelInfo>(
            [](const agentxx::agent::WireModelInfo& m) {
                return m.currentModel == "added-by-wire";
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(mi);

        // 模型清单广播: 两个模型, 多模态能力随列表回推 (客户端据此决定是否显示附件按钮)
        auto modelList = co_await fx->waitFor<agentxx::agent::WireModelList>(
            [](const agentxx::agent::WireModelList& l) {
                for (const auto& n : l.models) {
                    if (n == "added-by-wire") {
                        return true;
                    }
                }
                return false;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(modelList);
        if (modelList) {
            XX_TEST_EXPECT_EQ(modelList->models.size(), size_t{2});
            for (const auto& cap : modelList->capabilities) {
                if (cap.name == "added-by-wire") {
                    XX_TEST_EXPECT_TRUE(cap.imageInput);
                }
            }
        }

        // 运行时状态: 注册进配置与注册表, 且当前会话已切换到新模型
        XX_TEST_EXPECT_TRUE(
            agent->agentContext->agentConfig->availableModels.contains("added-by-wire")
        );
        XX_TEST_EXPECT_TRUE(agent->agentContext->modelRegistry->hasModel("added-by-wire"));
        XX_TEST_EXPECT_EQ(
            agent->getCurrentModelName("add-model-session"),
            std::string("added-by-wire")
        );

        // 配置文件落在数据目录下 (文件不存在时创建, 内容含新条目)
        XX_TEST_EXPECT_TRUE(std::filesystem::exists(cfgPath));
        const std::string text = readWholeFile(cfgPath);
        XX_TEST_EXPECT_TRUE(text.find("added-by-wire") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("gpt-wire") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("reasoning_effort") != std::string::npos);
    }

    // ---- 2. 非法配置 (地址与 Key 都缺省): 应答失败, 不注册也不写入磁盘 ----
    {
        agentxx::agent::WireModelAdd bad;
        bad.agentId   = "root";
        bad.sessionId = "add-model-session";
        bad.name      = "bad-model";
        bad.modelType = "openai";
        bad.requestId     = fx->nextReqId();
        const uint64_t requestId = bad.requestId;
        fx->send(agentxx::agent::WireMessage{std::move(bad)});

        auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(reply);
        if (reply) {
            XX_TEST_EXPECT_FALSE(reply->ok);
            XX_TEST_EXPECT_FALSE(reply->error.empty());
        }
        XX_TEST_EXPECT_FALSE(agent->agentContext->agentConfig->availableModels.contains("bad-model")
        );
        XX_TEST_EXPECT_EQ(
            agent->getCurrentModelName("add-model-session"),
            std::string("added-by-wire")
        );
    }

    // ---- 3. 重名: 应答失败, 配置文件保持原样 ----
    {
        const std::string            before = readWholeFile(cfgPath);
        agentxx::agent::WireModelAdd dup;
        dup.agentId   = "root";
        dup.sessionId = "add-model-session";
        dup.name      = "added-by-wire";
        dup.baseUrl   = "https://other.example.com";
        dup.apiKey    = "sk-other";
        dup.requestId     = fx->nextReqId();
        const uint64_t requestId = dup.requestId;
        fx->send(agentxx::agent::WireMessage{std::move(dup)});

        auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(reply);
        if (reply) {
            XX_TEST_EXPECT_FALSE(reply->ok);
        }
        XX_TEST_EXPECT_EQ(readWholeFile(cfgPath), before);
    }

    fx->close();
    std::error_code ec;
    std::filesystem::remove_all(dataDir, ec);
    co_return;
}

// ---------------------------------------------------------------------------
// 多连接同步: 同一个根上接入两条连接, 选模型 / 增删模型这类状态变更由端点执行
// 后转发给两条连接; 每条连接在 session_focus 里声明的历史尾窗只影响它自己的
// 同步窗口
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_multi_client_sync() {
    // 增删模型会写 {dataDir}/agentxx-config.yaml: 用临时目录
    const auto dataDir = tempAddModelDataDir();

    // 最小 BaseAgent (不跑 init): 可用模型 + 模型注册表 (selectModel 要求已注册)
    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->dataDir         = dataDir.string();
    cfg->model.baseUrl   = "http://127.0.0.1:1";
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "model-a";
    agentxx::agent::ModelConfig modelA;
    modelA.name                     = "model-a";
    modelA.modelName                = "model-a";
    modelA.baseUrl                  = cfg->model.baseUrl;
    modelA.apiKey                   = cfg->model.apiKey;
    agentxx::agent::ModelConfig modelB;
    modelB.name                     = "model-b";
    modelB.modelName                = "model-b";
    modelB.baseUrl                  = cfg->model.baseUrl;
    modelB.apiKey                   = cfg->model.apiKey;
    cfg->availableModels["model-a"] = modelA;
    cfg->availableModels["model-b"] = modelB;
    auto agent                      = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    agent->agentContext->modelRegistry
        = std::make_shared<agentxx::agent::ModelProviderRegistry>();
    agent->agentContext->modelRegistry->registerModel("model-a", modelA);
    agent->agentContext->modelRegistry->registerModel("model-b", modelB);

    // 另一个会话: 预置 3 条展示历史 (两条连接声明的尾窗不同 -> 收到的条数不同)
    auto target = agent->agentContext->getSession("target-session");
    target->appendViewMessage(
        agentxx::agent::ViewMessage::makeText(agentxx::agent::ViewMessage::Role::User, "m1")
    );
    target->appendViewMessage(
        agentxx::agent::ViewMessage::makeText(agentxx::agent::ViewMessage::Role::User, "m2")
    );
    target->appendViewMessage(
        agentxx::agent::ViewMessage::makeText(agentxx::agent::ViewMessage::Role::User, "m3")
    );

    auto fx    = EndpointFixture::create(agent);
    auto peer2 = fx->addConnection();
    fx->hello();
    peer2->hello();

    // 客户端 1 要完整同步 (historyTail=0), 客户端 2 只要末尾 1 条 (historyTail=1)
    fx->focus("multi-client-sync-session", /*historyTail=*/0);
    peer2->focus("multi-client-sync-session", /*historyTail=*/1);
    // 关注会话后各自收到当前模型 (默认 model-a)
    for (const auto& peer : {fx, peer2}) {
        auto mi = co_await peer->waitFor<agentxx::agent::WireModelInfo>(
            [](const agentxx::agent::WireModelInfo& m) {
                return m.currentModel == "model-a";
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(mi);
    }

    // ---- 1. 客户端 1 选模型: 应答只回发起方; 模型变更推给两条连接 ----
    {
        agentxx::agent::WireSelectModel req;
        req.agentId   = "root";
        req.sessionId = "multi-client-sync-session";
        req.model     = "model-b";
        req.requestId     = fx->nextReqId();
        const uint64_t requestId = req.requestId;
        fx->send(agentxx::agent::WireMessage{std::move(req)});

        auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(reply);
        if (reply) {
            XX_TEST_EXPECT_TRUE(reply->ok);
            XX_TEST_EXPECT_EQ(
                agentxx::agent::io::replyDataModelFromJson(reply->data).model,
                std::string("model-b")
            );
        }
        // 另一条连接没发请求, 也收到这次模型变更
        for (const auto& peer : {fx, peer2}) {
            auto mi = co_await peer->waitFor<agentxx::agent::WireModelInfo>(
                [](const agentxx::agent::WireModelInfo& m) {
                    return m.currentModel == "model-b";
                },
                3000
            );
            XX_TEST_EXPECT_HAS_VALUE(mi);
        }
    }
    XX_TEST_EXPECT_EQ(
        agent->getCurrentModelName("multi-client-sync-session"),
        std::string("model-b")
    );

    // ---- 2. 客户端 1 新增模型: 应答带回模型名; 模型清单推给两条连接 ----
    {
        agentxx::agent::WireModelAdd req;
        req.agentId   = "root";
        req.sessionId = "multi-client-sync-session";
        req.name      = "model-added";
        req.modelType = "openai";
        req.baseUrl   = "https://api.example.com/v1";
        req.apiKey    = "sk-wire";
        req.modelName = "gpt-wire";
        req.requestId     = fx->nextReqId();
        const uint64_t requestId = req.requestId;
        fx->send(agentxx::agent::WireMessage{std::move(req)});

        auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(reply);
        if (reply) {
            XX_TEST_EXPECT_TRUE(reply->ok);
            auto data = agentxx::agent::io::replyDataNameFromJson(reply->data);
            XX_TEST_EXPECT_EQ(data.name, std::string("model-added"));
        }
        for (const auto& peer : {fx, peer2}) {
            auto list = co_await peer->waitFor<agentxx::agent::WireModelList>(
                [](const agentxx::agent::WireModelList& l) {
                    for (const auto& n : l.models) {
                        if (n == "model-added") {
                            return true;
                        }
                    }
                    return false;
                },
                3000
            );
            XX_TEST_EXPECT_HAS_VALUE(list);
            if (list) {
                XX_TEST_EXPECT_EQ(list->models.size(), size_t{3});
            }
        }
        // 带 sessionId 新增: 该会话立即切到新模型
        XX_TEST_EXPECT_EQ(
            agent->getCurrentModelName("multi-client-sync-session"),
            std::string("model-added")
        );
    }

    // ---- 3. 客户端 1 删除模型: 两条连接都收到更新后的模型清单 ----
    {
        agentxx::agent::WireModelRemove req;
        req.agentId   = "root";
        req.sessionId = "multi-client-sync-session";
        req.name      = "model-b";
        req.requestId     = fx->nextReqId();
        const uint64_t requestId = req.requestId;
        fx->send(agentxx::agent::WireMessage{std::move(req)});

        auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(reply);
        if (reply) {
            XX_TEST_EXPECT_TRUE(reply->ok);
            auto data = agentxx::agent::io::replyDataNameFromJson(reply->data);
            XX_TEST_EXPECT_EQ(data.name, std::string("model-b"));
        }
        for (const auto& peer : {fx, peer2}) {
            auto list = co_await peer->waitFor<agentxx::agent::WireModelList>(
                [](const agentxx::agent::WireModelList& l) {
                    return l.models.size() == 2;
                },
                3000
            );
            XX_TEST_EXPECT_HAS_VALUE(list);
        }
    }

    // ---- 4. 两条连接各自切到 target-session: 按各自声明的尾窗下发同步 ----
    peer2->unfocus("multi-client-sync-session");
    fx->unfocus("multi-client-sync-session");
    peer2->focus("target-session", /*historyTail=*/1);
    fx->focus("target-session", /*historyTail=*/0);

    auto sync1 = co_await fx->waitFor<agentxx::agent::WireSyncPayload>(
        [](const agentxx::agent::WireSyncPayload& p) {
            return p.sessionId == "target-session";
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(sync1);
    if (sync1) {
        // 客户端 1 声明 historyTail=0: 完整同步, 3 条全给
        XX_TEST_EXPECT_EQ(sync1->messages.size(), size_t{3});
        XX_TEST_EXPECT_EQ(sync1->fromIndex, uint64_t{0});
    }
    auto sync2 = co_await peer2->waitFor<agentxx::agent::WireSyncPayload>(
        [](const agentxx::agent::WireSyncPayload& p) {
            return p.sessionId == "target-session";
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(sync2);
    if (sync2) {
        // 客户端 2 声明 historyTail=1: 只给末尾 1 条
        XX_TEST_EXPECT_EQ(sync2->messages.size(), size_t{1});
        XX_TEST_EXPECT_EQ(sync2->fromIndex, uint64_t{2});
    }

    // ---- 5. 关闭一条连接: 另一条仍算存活界面连接, 两条都关掉才算没有 ----
    auto ep = fx->endpoint();
    fx->close();
    XX_TEST_EXPECT_TRUE(
        co_await peer2->waitUntil(
            [ep]() {
                return ep->connectionCount() == 1;
            },
            3000
        )
    );
    XX_TEST_EXPECT_TRUE(ep->hasAliveUiConnection());

    peer2->close();
    XX_TEST_EXPECT_TRUE(
        co_await fx->waitUntil(
            [ep]() {
                return ep->connectionCount() == 0;
            },
            3000
        )
    );
    XX_TEST_EXPECT_FALSE(ep->hasAliveUiConnection());

    std::error_code ec;
    std::filesystem::remove_all(dataDir, ec);
    co_return;
}

// ---------------------------------------------------------------------------
// 地址校验: 会话级请求按 agentId + sessionId 寻址
// - agentId 没挂载 -> 回 WireReply(agent_not_found)
// - sessionId 为空 -> 回 WireReply(invalid_args)
// - 没被关注过的 sessionId 照常受理: 运行时按需建出, 上下文为空
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_scope_validation() {
    auto agent = makeBareAgent();
    auto fx    = EndpointFixture::create(agent);
    fx->hello();

    // 1) agentId 不是已挂载的根: 拒绝, 原因码供程序判断, 文本给人看
    {
        agentxx::agent::WireGetContext req;
        req.agentId   = "no-such-agent";
        req.sessionId = "some-session";
        req.requestId     = fx->nextReqId();
        const uint64_t requestId = req.requestId;
        fx->send(agentxx::agent::WireMessage{std::move(req)});

        auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(reply);
        if (reply) {
            XX_TEST_EXPECT_FALSE(reply->ok);
            XX_TEST_EXPECT_EQ(
                reply->reason,
                std::string(agentxx::agent::WireReplyReason::AgentNotFound)
            );
            XX_TEST_EXPECT_FALSE(reply->error.empty());
        }
    }

    // 2) sessionId 为空: 拒绝 (会话级请求必须指明会话)
    {
        agentxx::agent::WireGetContext req;
        req.agentId   = "root";
        req.sessionId = "";
        req.requestId     = fx->nextReqId();
        const uint64_t requestId = req.requestId;
        fx->send(agentxx::agent::WireMessage{std::move(req)});

        auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(reply);
        if (reply) {
            XX_TEST_EXPECT_FALSE(reply->ok);
            XX_TEST_EXPECT_EQ(
                reply->reason,
                std::string(agentxx::agent::WireReplyReason::InvalidArgs)
            );
        }
    }

    // 3) 没被关注过的会话: 照常受理, 运行时按需建出, 上下文里没有对话消息
    {
        auto ep = fx->endpoint();
        XX_TEST_EXPECT_TRUE(ep->findSessionRuntime("root", "never-seen") == nullptr);

        agentxx::agent::WireGetContext req;
        req.agentId   = "root";
        req.sessionId = "never-seen";
        req.requestId     = fx->nextReqId();
        const uint64_t requestId = req.requestId;
        fx->send(agentxx::agent::WireMessage{std::move(req)});

        auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
            [requestId](const agentxx::agent::WireReply& r) {
                return r.requestId == requestId;
            },
            3000
        );
        XX_TEST_EXPECT_HAS_VALUE(reply);
        if (reply) {
            XX_TEST_EXPECT_TRUE(reply->ok);
            auto data = agentxx::agent::io::replyDataContextMessagesFromJson(reply->data);
            XX_TEST_EXPECT_TRUE(data.messages.is_array());
            size_t userMessages = 0;
            if (data.messages.is_array()) {
                for (const auto& m : data.messages) {
                    if (m.value("role", std::string{}) == "user") {
                        ++userMessages;
                    }
                }
            }
            XX_TEST_EXPECT_EQ(userMessages, size_t{0});
        }
        XX_TEST_EXPECT_TRUE(ep->findSessionRuntime("root", "never-seen") != nullptr);
    }

    fx->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 24. wire user_input 附件传输与超限拒绝
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_user_input_attachments() {
    auto ex    = co_await asio::this_coro::executor;
    auto agent = makeBareAgent();
    co_await agent->init();
    auto fx = EndpointFixture::create(agent);
    fx->hello();
    fx->focus("att-session", /*historyTail=*/0);

    // 发送携带合法图片附件的 user_input
    agentxx::agent::WireUserInput input;
    input.agentId   = "root";
    input.sessionId = "att-session";
    input.text      = "请分析这张图";
    input.requestId     = 88;
    input.attachments.push_back(agentxx::agent::MediaAttachment{
        .type        = agentxx::agent::MediaType::Image,
        .displayName = "diagram.png",
        .mimeType    = "image/png",
        .dataUrl
        = "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==",
        .sizeBytes = 68,
    });
    fx->send(agentxx::agent::WireMessage{std::move(input)});

    auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
        [](const agentxx::agent::WireReply& r) {
            return r.requestId == 88;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(reply);
    if (reply) {
        XX_TEST_EXPECT_TRUE(reply->ok);
        auto data = agentxx::agent::io::replyDataUserInputFromJson(reply->data);
        XX_TEST_EXPECT_EQ(data.status, std::string(agentxx::agent::InputStatus::Started));
    }

    fx->close();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

static asio::awaitable<void> test_remote_user_input_attachment_oversize() {
    auto ex    = co_await asio::this_coro::executor;
    auto agent = makeBareAgent();
    co_await agent->init();
    auto fx = EndpointFixture::create(agent);
    fx->hello();
    fx->focus("att-oversize-session", /*historyTail=*/0);

    // 发送携带超大附件 (图片上限为 10MB, 这里指定 15MB)
    agentxx::agent::WireUserInput input;
    input.agentId   = "root";
    input.sessionId = "att-oversize-session";
    input.text      = "超大文件";
    input.requestId     = 99;
    input.attachments.push_back(agentxx::agent::MediaAttachment{
        .type        = agentxx::agent::MediaType::Image,
        .displayName = "too_large.png",
        .sizeBytes   = 15 * 1024 * 1024,
    });
    fx->send(agentxx::agent::WireMessage{std::move(input)});

    // 应答 rejected 且原因 = attachment_too_large (参数类错误: reason=invalid_args)
    auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
        [](const agentxx::agent::WireReply& r) {
            return r.requestId == 99;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(reply);
    if (reply) {
        XX_TEST_EXPECT_FALSE(reply->ok);
        XX_TEST_EXPECT_EQ(
            reply->reason,
            std::string{agentxx::agent::WireReplyReason::InvalidArgs}
        );
        auto data = agentxx::agent::io::replyDataUserInputFromJson(reply->data);
        XX_TEST_EXPECT_EQ(data.status, std::string(agentxx::agent::InputStatus::Rejected));
        XX_TEST_EXPECT_EQ(
            data.reason,
            std::string{agentxx::agent::InputRejectReason::AttachmentTooLarge}
        );
        XX_TEST_EXPECT_FALSE(data.detail.empty());
    }

    fx->close();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

// 附件条数上限: 一次带 6 个附件 (上限 5) 应被拒绝, 不进入轮次
static asio::awaitable<void> test_remote_user_input_attachment_count_limit() {
    auto ex    = co_await asio::this_coro::executor;
    auto agent = makeBareAgent();
    co_await agent->init();
    auto fx = EndpointFixture::create(agent);
    fx->hello();
    fx->focus("att-count-session", /*historyTail=*/0);

    agentxx::agent::WireUserInput input;
    input.agentId   = "root";
    input.sessionId = "att-count-session";
    input.text      = "太多附件";
    input.requestId     = 120;
    for (size_t i = 0; i < agentxx::agent::kMaxAttachmentsPerMessage + 1; ++i) {
        input.attachments.push_back(agentxx::agent::MediaAttachment{
            .type        = agentxx::agent::MediaType::Image,
            .displayName = fmt::format("img{}.png", i),
            .mimeType    = "image/png",
            .sizeBytes   = 1024,
        });
    }
    fx->send(agentxx::agent::WireMessage{std::move(input)});

    auto reply = co_await fx->waitFor<agentxx::agent::WireReply>(
        [](const agentxx::agent::WireReply& r) {
            return r.requestId == 120;
        },
        3000
    );
    XX_TEST_EXPECT_HAS_VALUE(reply);
    if (reply) {
        XX_TEST_EXPECT_FALSE(reply->ok);
        auto data = agentxx::agent::io::replyDataUserInputFromJson(reply->data);
        XX_TEST_EXPECT_EQ(data.status, std::string(agentxx::agent::InputStatus::Rejected));
        XX_TEST_EXPECT_EQ(
            data.reason,
            std::string{agentxx::agent::InputRejectReason::TooManyAttachments}
        );
        XX_TEST_EXPECT_FALSE(data.detail.empty());
    }

    fx->close();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

// 带附件的一轮对话: 附件必须拼接进 LLM 请求体 (mock LLM 断言请求内容)
static asio::awaitable<void> test_remote_user_input_attachment_to_llm() {
    auto ex = co_await asio::this_coro::executor;

    auto       sim            = startDaSimServer();
    const auto baseUrl        = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content = "attachment received";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    auto cfg              = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl    = baseUrl;
    cfg->model.apiKey     = "EMPTY";
    cfg->model.modelName  = "att-model";
    // 图片输入能力: 客户端据此展示附件入口; 服务端拼接请求体不依赖本开关
    cfg->model.imageInput = true;
    auto agent            = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    co_await agent->init();

    auto fx = EndpointFixture::create(agent);
    fx->hello();
    fx->focus("att-llm-session", /*historyTail=*/0, "zh-cn");

    // 1x1 PNG (Base64): 走 dataUrl 直传, 服务端无需读文件
    const std::string dataUrl
        = "data:image/png;base64,"
          "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9"
          "awAAAABJRU5ErkJggg==";
    const int req0 = g_da_sim_request_count;

    agentxx::agent::WireUserInput input;
    input.agentId   = "root";
    input.sessionId = "att-llm-session";
    input.text      = "看一下这张图";
    input.requestId     = 501;
    input.attachments.push_back(agentxx::agent::MediaAttachment{
        .type        = agentxx::agent::MediaType::Image,
        .displayName = "diagram.png",
        .mimeType    = "image/png",
        .dataUrl     = dataUrl,
        .sizeBytes   = 68,
    });
    fx->send(agentxx::agent::WireMessage{std::move(input)});

    // 关注会话后会先收到同步/统计/权限状态等下行消息, 这里只等 LLM 请求到达
    // (轮次真的开跑即证明输入被受理); 受理应答本身由附件用例单独覆盖
    bool sawRequest = false;
    for (int i = 0; i < 200; ++i) {
        if (g_da_sim_request_count > req0) {
            sawRequest = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(sawRequest);
    if (sawRequest) {
        // 请求体里应出现带图片内容段的 user 消息: content 为数组,
        // 含 {type:"image_url", image_url:{url:<dataUrl>}} (见 provider_common.h)
        const auto& msgs  = g_da_sim_last_request["messages"];
        bool        found = false;
        if (msgs.is_array()) {
            for (const auto& m : msgs) {
                if (!m.contains("content") || !m["content"].is_array()) {
                    continue;
                }
                for (const auto& part : m["content"]) {
                    if (!part.is_object() || !part.contains("type")
                        || part["type"].get<std::string>() != "image_url") {
                        continue;
                    }
                    if (part.contains("image_url") && part["image_url"].is_object()
                        && part["image_url"].value("url", std::string{}) == dataUrl) {
                        found = true;
                    }
                    // 文本段与图片段同一条消息 (文本不丢)
                    XX_TEST_EXPECT_TRUE(m["content"].size() >= 2);
                    XX_TEST_EXPECT_EQ(
                        m["content"][0].value("type", std::string{}),
                        std::string("text")
                    );
                }
            }
        }
        XX_TEST_EXPECT_TRUE(found);
    }

    fx->close();
    sim.stop();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

/// 增量重放缓冲: 超大消息没进缓冲时记下缺口, 更早的起点回退完整同步
static asio::awaitable<void> test_delta_replay_oversized_gap() {
    using agentxx::agent::DeltaReplayBuffer;
    using agentxx::agent::WireDelta;
    DeltaReplayBuffer buf(8);

    WireDelta first;
    first.type = WireDelta::Type::InsertMessage;
    first.seq  = 1;
    first.text = "first";
    buf.push(first, "s");

    WireDelta big;
    big.type = WireDelta::Type::InsertMessage;
    big.seq  = 2;
    big.text = std::string(70 * 1024, 'x');
    buf.push(big, "s");

    WireDelta last;
    last.type = WireDelta::Type::InsertMessage;
    last.seq  = 3;
    last.text = "last";
    buf.push(last, "s");

    // 起点早于缺口: 重放会缺 seq 2, 返回空让调用方走完整同步
    XX_TEST_EXPECT_FALSE(buf.since(0, "s").has_value());
    XX_TEST_EXPECT_FALSE(buf.since(1, "s").has_value());
    // 客户端已收到 seq 2: 从它之后补发
    auto replayed = buf.since(2, "s");
    XX_TEST_EXPECT_TRUE(replayed.has_value());
    if (replayed) {
        XX_TEST_EXPECT_EQ(replayed->size(), size_t{1});
        if (!replayed->empty()) {
            XX_TEST_EXPECT_EQ(replayed->front().seq, uint64_t{3});
        }
    }
    co_return;
}

asio::awaitable<TestResult> run_remote_agent_tests() {
    g_remote_passed = 0;
    g_remote_failed = 0;

    EndpointIoScope endpointIoScope;
    TEST_INFO << "  [remote] transport loopback..." << std::endl;
    co_await test_remote_transport_loopback();

    TEST_INFO << "  [remote] client handshake..." << std::endl;
    co_await test_remote_client_handshake();

    TEST_INFO << "  [remote] session controller replay..." << std::endl;
    co_await test_session_controller_replay();

    TEST_INFO << "  [remote] session controller replay fallback..." << std::endl;
    co_await test_session_controller_replay_fallback();

    TEST_INFO << "  [remote] session controller seq regression fallback..." << std::endl;
    co_await test_session_controller_seq_regression_fallback();

    TEST_INFO << "  [remote] delta replay oversized gap..." << std::endl;
    co_await test_delta_replay_oversized_gap();

    TEST_INFO << "  [remote] session controller interrupt timeout..." << std::endl;
    co_await test_session_controller_interrupt_timeout();
    co_await test_session_controller_interrupt_row_lifecycle();

    TEST_INFO << "  [remote] session controller grace period..." << std::endl;
    co_await test_session_controller_grace();

    TEST_INFO << "  [remote] session controller disconnect keeps running..." << std::endl;
    co_await test_session_controller_disconnect_keeps_running();

    TEST_INFO << "  [remote] subagent session runtime..." << std::endl;
    co_await test_subagent_session_runtime();

    TEST_INFO << "  [remote] session scope validation..." << std::endl;
    co_await test_session_scope_validation();

    TEST_INFO << "  [remote] client auto-reconnect..." << std::endl;
    co_await test_remote_client_reconnect();

    TEST_INFO << "  [remote] channel transport loopback..." << std::endl;
    co_await test_channel_transport_loopback();
    co_await test_channel_transport_send_status();

    TEST_INFO << "  [remote] run transport loop replace transport..." << std::endl;
    co_await test_run_transport_loop_replace_transport();

    TEST_INFO << "  [remote] client context stats..." << std::endl;
    co_await test_remote_client_context_stats();

    TEST_INFO << "  [remote] channel client integration..." << std::endl;
    co_await test_channel_client_integration();

    TEST_INFO << "  [remote] echo multi-turn..." << std::endl;
    co_await test_remote_echo();

    TEST_INFO << "  [remote] concurrent writes..." << std::endl;
    co_await test_remote_concurrent_writes();

    TEST_INFO << "  [remote] multi reconnect..." << std::endl;
    co_await test_remote_multi_reconnect();

    TEST_INFO << "  [remote] cancel..." << std::endl;
    co_await test_remote_cancel();

    TEST_INFO << "  [remote] reconnect sync..." << std::endl;
    co_await test_remote_reconnect_sync();
    co_await test_remote_reconnect_sync_watermark();

    TEST_INFO << "  [remote] auth timeout..." << std::endl;
    co_await test_remote_auth_timeout();

    TEST_INFO << "  [remote] auth rejected..." << std::endl;
    co_await test_remote_auth_rejected();

    TEST_INFO << "  [remote] model info before init..." << std::endl;
    co_await test_model_info_before_init();

    TEST_INFO << "  [remote] model switch with next input..." << std::endl;
    co_await test_model_switch_with_next_input();

    TEST_INFO << "  [remote] session controller message queue..." << std::endl;
    co_await test_session_controller_message_queue();

    TEST_INFO << "  [remote] session controller queue resume after abort..." << std::endl;
    co_await test_session_controller_queue_resume_after_abort();

    TEST_INFO << "  [remote] session controller one to many..." << std::endl;
    co_await test_session_controller_one_to_many();

    TEST_INFO << "  [remote] endpoint multi client..." << std::endl;
    co_await test_endpoint_multi_client();

    TEST_INFO << "  [remote] agent ws auth..." << std::endl;
    co_await test_agent_ws_auth();

    TEST_INFO << "  [remote] control http agent ws..." << std::endl;
    co_await test_control_http_agent_ws();

    TEST_INFO << "  [remote] view messages pagination..." << std::endl;
    co_await test_view_messages_pagination();

    TEST_INFO << "  [remote] view paging with session store..." << std::endl;
    co_await test_view_paging_with_store();

    TEST_INFO << "  [remote] add model config via wire..." << std::endl;
    co_await test_add_model_config_via_wire();

    TEST_INFO << "  [remote] session controller multi client sync..." << std::endl;
    co_await test_session_controller_multi_client_sync();

    TEST_INFO << "  [remote] user input attachments..." << std::endl;
    co_await test_remote_user_input_attachments();

    TEST_INFO << "  [remote] user input attachment oversize..." << std::endl;
    co_await test_remote_user_input_attachment_oversize();

    TEST_INFO << "  [remote] user input attachment count limit..." << std::endl;
    co_await test_remote_user_input_attachment_count_limit();

    TEST_INFO << "  [remote] user input attachment to llm..." << std::endl;
    co_await test_remote_user_input_attachment_to_llm();

    co_return TestResult{g_remote_passed, g_remote_failed};
}

} // namespace test
} // namespace agentxx
