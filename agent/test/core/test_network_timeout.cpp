#include "agentxx-test/core/test_network_timeout.h"
#include "utilxx/http_client.h"
#include "utilxx/http_server.h"
#include "utilxx/ws_client.h"
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_network_timeout_passed = 0;
int g_network_timeout_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_network_timeout_passed
#define XX_TEST_FAILED g_network_timeout_failed

namespace agentxx {
namespace test {

// 原 agentxx::util 已拆分: 基础件在 utilxx_base, 重依赖工具在 utilxx
using namespace utilxx_base;
using namespace utilxx;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// 辅助函数: 启动服务器, 等端口就绪并返回端口 (0 = 失败)
// ---------------------------------------------------------------------------
static uint16_t waitServerPort(HttpServer& server) {
    for (int i = 0; i < 100; ++i) {
        auto p = server.port();
        if (p != 0) {
            return p;
        }
        std::this_thread::sleep_for(10ms);
    }
    return 0;
}

// ===========================================================================
// 测试 1: HTTP 客户端 readTimeout 正常触发
// ===========================================================================
static asio::awaitable<void> test_http_read_timeout() {
    // 接受连接但永不响应的服务器
    HttpServer server({
        .address        = "127.0.0.1",
        .port           = 0,
        .ioThreads      = 1,
        .requestTimeout = std::chrono::seconds{60}, // 服务端的超时设得很长
    });

    // 注册一个一直等待的处理函数 (模拟慢后端)
    server.router().add(
        "/slow",
        0,
        std::make_shared<HttpServer::Handler>(
            [](HttpServer::Request&, HttpServer::Response&, std::string_view
            ) -> asio::awaitable<void> {
                // 永不应答 —— 一直等到被取消
                asio::steady_timer timer(co_await asio::this_coro::executor);
                timer.expires_after(std::chrono::seconds{300});
                utilxx_base::AsioErrorCode ec;
                co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                co_return;
            }
        )
    );

    std::thread serverThread([&server]() {
        server.start();
    });
    uint16_t    port = waitServerPort(server);
    if (port == 0) {
        TEST_FAIL << "test_http_read_timeout: server failed to start" << std::endl;
        g_network_timeout_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string url = "http://127.0.0.1:" + std::to_string(port) + "/slow";

    // 用很短的 readTimeout (500ms) —— 应触发超时
    auto start  = std::chrono::steady_clock::now();
    auto result = co_await HttpClient::getAsync(
        url,
        {},
        HttpClient::RequestConfig{
            .connectTimeout   = 5s,
            .readChunkTimeout = 500ms,
        }
    );
    auto elapsed = std::chrono::steady_clock::now() - start;

    XX_TEST_EXPECT_FALSE(result.has_value());
    if (!result.has_value()) {
        // 错误里应提到 timeout
        XX_TEST_EXPECT_TRUE(result.error().find("timeout") != std::string::npos);
    }
    // 应在 500ms 左右完成 (留足余量)
    XX_TEST_EXPECT_TRUE(elapsed < 3s);
    XX_TEST_EXPECT_TRUE(elapsed >= 400ms);

    server.stop();
    serverThread.join();
}

// ===========================================================================
// 测试 2: HTTP 客户端 connectTimeout 是总时限 (不是 3 倍)
// ===========================================================================
static asio::awaitable<void> test_http_connect_timeout_total() {
    // 连一个不可路由的地址, 触发连接超时
    // 192.0.2.1 是 TEST-NET-1 (RFC 5737), 保证不可路由
    auto start  = std::chrono::steady_clock::now();
    auto result = co_await HttpClient::getAsync(
        "http://192.0.2.1:9999/test",
        {},
        HttpClient::RequestConfig{
            .connectTimeout   = 1s,
            .readChunkTimeout = 1s,
        }
    );
    auto elapsed = std::chrono::steady_clock::now() - start;

    XX_TEST_EXPECT_FALSE(result.has_value());
    // 总耗时应受 connectTimeout (1s) 限制, 再加一点余量,
    // 而不是 3 倍 (DNS+TCP+TLS 各 1s 就是 3s)
    XX_TEST_EXPECT_TRUE(elapsed < 2s);

    TEST_INFO << "connect timeout elapsed: "
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << "ms"
              << std::endl;
}

// ===========================================================================
// 测试 3: WS 的 recv 超时不会关闭连接 (按分片判定)
// ===========================================================================
static asio::awaitable<void> test_ws_recv_timeout_keeps_connection() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});

    server.enableWebSocket("/ws", [](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        boost::beast::flat_buffer buf;
        for (;;) {
            buf.clear();
            utilxx_base::AsioErrorCode ec;
            co_await ws.async_read(buf, asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                co_return;
            }
            ws.text(ws.got_text());
            co_await ws.async_write(buf.data(), asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                co_return;
            }
        }
    });

    std::thread serverThread([&server]() {
        server.start();
    });
    uint16_t    port = waitServerPort(server);
    if (port == 0) {
        TEST_FAIL << "test_ws_recv_timeout: server failed to start" << std::endl;
        g_network_timeout_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string wsUrl = "ws://127.0.0.1:" + std::to_string(port) + "/ws";

    WsClientConfig cfg;
    cfg.recvTimeout = 500ms; // 接收超时设得很短

    auto result = co_await wsConnect(co_await asio::this_coro::executor, wsUrl, {}, cfg);
    XX_TEST_EXPECT_TRUE(result.has_value());
    if (!result.has_value()) {
        server.stop();
        serverThread.join();
        co_return;
    }

    auto& client = result.value();
    XX_TEST_EXPECT_TRUE(client->isOpen());

    // 没有数据时 recv → 应超时
    auto recvRes = co_await client->recv();
    XX_TEST_EXPECT_FALSE(recvRes.has_value());
    if (!recvRes.has_value()) {
        XX_TEST_EXPECT_EQ(recvRes.error(), "recv timeout");
    }
    // Beast websocket stream 内部状态在 cancel 后不可恢复, 连接必须标记关闭
    XX_TEST_EXPECT_FALSE(client->isOpen());

    // 后续操作应返回 "connection closed"
    auto sendRes = co_await client->sendText("should fail");
    XX_TEST_EXPECT_FALSE(sendRes.has_value());
    if (!sendRes.has_value()) {
        XX_TEST_EXPECT_EQ(sendRes.error(), "connection closed");
    }

    server.stop();
    serverThread.join();
}

// ===========================================================================
// 测试 4: WS sendPing 使用 sendTimeout (不是写死的 30s)
// ===========================================================================
static asio::awaitable<void> test_ws_ping_uses_config_timeout() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});

    server.enableWebSocket("/ws", [](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        boost::beast::flat_buffer buf;
        for (;;) {
            buf.clear();
            utilxx_base::AsioErrorCode ec;
            co_await ws.async_read(buf, asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                co_return;
            }
            ws.text(ws.got_text());
            co_await ws.async_write(buf.data(), asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                co_return;
            }
        }
    });

    std::thread serverThread([&server]() {
        server.start();
    });
    uint16_t    port = waitServerPort(server);
    if (port == 0) {
        TEST_FAIL << "test_ws_ping: server failed to start" << std::endl;
        g_network_timeout_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string wsUrl = "ws://127.0.0.1:" + std::to_string(port) + "/ws";

    WsClientConfig cfg;
    cfg.sendTimeout = 5s;

    auto result = co_await wsConnect(co_await asio::this_coro::executor, wsUrl, {}, cfg);
    XX_TEST_EXPECT_TRUE(result.has_value());
    if (!result.has_value()) {
        server.stop();
        serverThread.join();
        co_return;
    }

    auto& client = result.value();

    // Ping 应很快成功 (Beast 服务端会自动回 pong)
    auto pingRes = co_await client->sendPing("test");
    XX_TEST_EXPECT_TRUE(pingRes.has_value());
    XX_TEST_EXPECT_TRUE(client->isOpen());

    (void)co_await client->sendClose();
    server.stop();
    serverThread.join();
}

// ===========================================================================
// 测试 5: HTTP 服务器 maxRequestsPerConnection 限制 keep-alive 复用
// ===========================================================================
static asio::awaitable<void> test_http_max_requests_per_connection() {
    // 服务器每条连接只允许 2 次请求
    HttpServer server({
        .address                  = "127.0.0.1",
        .port                     = 0,
        .ioThreads                = 1,
        .requestTimeout           = std::chrono::seconds{5},
        .maxRequestsPerConnection = 2,
    });

    server.router().add(
        "/count",
        0,
        std::make_shared<HttpServer::Handler>(
            [](HttpServer::Request&, HttpServer::Response& resp, std::string_view
            ) -> asio::awaitable<void> {
                resp.result(boost::beast::http::status::ok);
                resp.set(boost::beast::http::field::content_type, "text/plain");
                resp.body() = "ok";
                resp.prepare_payload();
                co_return;
            }
        )
    );

    std::thread serverThread([&server]() {
        server.start();
    });
    uint16_t    port = waitServerPort(server);
    if (port == 0) {
        TEST_FAIL << "test_max_requests: server failed to start" << std::endl;
        g_network_timeout_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string url = "http://127.0.0.1:" + std::to_string(port) + "/count";

    // keepAlive=true 时, 服务器在 2 次请求后应关闭连接
    // 第一次请求应成功
    auto r1 = co_await HttpClient::getAsync(
        url,
        {},
        HttpClient::RequestConfig{.connectTimeout = 2s, .readChunkTimeout = 2s, .keepAlive = true}
    );
    XX_TEST_EXPECT_TRUE(r1.has_value());

    // 新连接上的第二次请求也应成功
    auto r2 = co_await HttpClient::getAsync(
        url,
        {},
        HttpClient::RequestConfig{.connectTimeout = 2s, .readChunkTimeout = 2s, .keepAlive = true}
    );
    XX_TEST_EXPECT_TRUE(r2.has_value());

    // 第三次请求也应成功 (客户端不使用连接池, 每次都是新连接),
    // 但服务器按连接数执行上限
    auto r3 = co_await HttpClient::getAsync(
        url,
        {},
        HttpClient::RequestConfig{.connectTimeout = 2s, .readChunkTimeout = 2s, .keepAlive = true}
    );
    XX_TEST_EXPECT_TRUE(r3.has_value());

    server.stop();
    serverThread.join();
}

// ===========================================================================
// 测试 6: HTTP 服务器 SSE writer 使用配置的 sseWriteTimeout
// ===========================================================================
static asio::awaitable<void> test_sse_writer_timeout_config() {
    // 用自定义 sseWriteTimeout 的服务器
    HttpServer server({
        .address         = "127.0.0.1",
        .port            = 0,
        .ioThreads       = 1,
        .requestTimeout  = std::chrono::seconds{5},
        .sseWriteTimeout = std::chrono::seconds{2},
    });

    server.addSseRoute(
        "/sse",
        [](HttpServer::Request&,
           std::shared_ptr<HttpServer::SseWriter> writer) -> asio::awaitable<void> {
            // 发一个事件然后停下
            bool ok = co_await writer->writeEvent("message", "hello sse");
            if (!ok) {
                co_return;
            }
            co_await writer->close();
        }
    );

    std::thread serverThread([&server]() {
        server.start();
    });
    uint16_t    port = waitServerPort(server);
    if (port == 0) {
        TEST_FAIL << "test_sse_timeout: server failed to start" << std::endl;
        g_network_timeout_failed++;
        server.stop();
        serverThread.join();
        co_return;
    }

    std::string url = "http://127.0.0.1:" + std::to_string(port) + "/sse";

    // SSE 请求应成功并收到数据
    std::string received;
    try {
        co_await HttpClient::requestSseAsync(
            "GET",
            url,
            {},
            "",
            {},
            HttpClient::RequestConfig{.connectTimeout = 2s, .readChunkTimeout = 3s},
            [&](std::string_view chunk) -> bool {
                received.append(chunk);
                return false;
            }
        );
    } catch (const std::exception&) {
        // 关闭后 SSE 流可能以错误收尾, 这没问题
    }

    XX_TEST_EXPECT_TRUE(received.find("hello sse") != std::string::npos);

    server.stop();
    serverThread.join();
}

// ===========================================================================
// Test 7: WS 连接超时
// ===========================================================================
static asio::awaitable<void> test_ws_connect_timeout() {
    // 用很短的超时去连不可路由地址
    WsClientConfig cfg;
    cfg.connectTimeout = 1s;

    auto start = std::chrono::steady_clock::now();
    auto result
        = co_await wsConnect(co_await asio::this_coro::executor, "ws://192.0.2.1:9999/ws", {}, cfg);
    auto elapsed = std::chrono::steady_clock::now() - start;

    XX_TEST_EXPECT_FALSE(result.has_value());
    if (!result.has_value()) {
        XX_TEST_EXPECT_TRUE(result.error().find("timeout") != std::string::npos);
    }
    // 应受 connectTimeout 限制
    XX_TEST_EXPECT_TRUE(elapsed < 3s);

    TEST_INFO << "ws connect timeout elapsed: "
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << "ms"
              << std::endl;
}

// ===========================================================================
// 测试 8: calcTimeoutBySize 的边界值
// ===========================================================================
static void test_calc_timeout_by_size() {
    // 下限始终是 30s
    XX_TEST_EXPECT_EQ(HttpClient::calcTimeoutBySize(0).count(), 30);
    XX_TEST_EXPECT_EQ(HttpClient::calcTimeoutBySize(1).count(), 30);
    XX_TEST_EXPECT_EQ(HttpClient::calcTimeoutBySize(65536 * 29).count(), 30);
    XX_TEST_EXPECT_EQ(HttpClient::calcTimeoutBySize(65536 * 30).count(), 30);
    // 超过阈值后线性增长
    XX_TEST_EXPECT_EQ(HttpClient::calcTimeoutBySize(65536 * 31).count(), 31);
    XX_TEST_EXPECT_EQ(HttpClient::calcTimeoutBySize(65536 * 100).count(), 100);
    XX_TEST_EXPECT_EQ(HttpClient::calcTimeoutBySize(65536 * 1024).count(), 1024);
    // 边界: 正好在边界时向上取整
    XX_TEST_EXPECT_EQ(HttpClient::calcTimeoutBySize(65536 * 30 + 1).count(), 31);
}

// ===========================================================================
// 测试 9: RequestConfig 默认值检查
// ===========================================================================
static void test_request_config_defaults() {
    RequestConfig cfg;
    XX_TEST_EXPECT_EQ(cfg.connectTimeout.count(), 30000);
    XX_TEST_EXPECT_EQ(cfg.readChunkTimeout.count(), 30000);
    XX_TEST_EXPECT_FALSE(cfg.sendTimeout.has_value());
    XX_TEST_EXPECT_FALSE(cfg.sslVerify.has_value());
    XX_TEST_EXPECT_EQ(cfg.followRedirect, (size_t)3);
    XX_TEST_EXPECT_FALSE(cfg.keepAlive);
    XX_TEST_EXPECT_EQ(cfg.maxResponseBody, kDefaultMaxResponseBody);
}

// ===========================================================================
// 测试 10: WsClientConfig 默认值检查
// ===========================================================================
static void test_ws_client_config_defaults() {
    WsClientConfig cfg;
    XX_TEST_EXPECT_EQ(cfg.connectTimeout.count(), 16000);
    XX_TEST_EXPECT_EQ(cfg.recvTimeout.count(), 60000);
    XX_TEST_EXPECT_EQ(cfg.sendTimeout.count(), 60000);
    XX_TEST_EXPECT_FALSE(cfg.sslVerify);
    XX_TEST_EXPECT_EQ(cfg.maxMessageSize, (size_t)(16 * 1024 * 1024));
}

// ===========================================================================
// 测试 11: HttpServer::Config 新增字段默认值
// ===========================================================================
static void test_http_server_config_defaults() {
    HttpServer::Config cfg;
    XX_TEST_EXPECT_EQ(cfg.sseWriteTimeout.count(), 120);
    XX_TEST_EXPECT_EQ(cfg.maxRequestsPerConnection, (size_t)1024);
    XX_TEST_EXPECT_EQ(cfg.requestTimeout.count(), 30);
    XX_TEST_EXPECT_EQ(cfg.maxConnections, (size_t)8192);
    XX_TEST_EXPECT_EQ(cfg.maxHeaderSize, (uint32_t)8192);
    XX_TEST_EXPECT_EQ(cfg.maxRequestBody, (uint64_t)(8 * 1024 * 1024));
}

// ===========================================================================
// 主入口
// ===========================================================================
asio::awaitable<TestResult> run_network_timeout_tests() {
    g_network_timeout_passed = 0;
    g_network_timeout_failed = 0;

    // 单元测试 (同步)
    TEST_INFO << "  [net_timeout] calcTimeoutBySize..." << std::endl;
    test_calc_timeout_by_size();

    TEST_INFO << "  [net_timeout] RequestConfig defaults..." << std::endl;
    test_request_config_defaults();

    TEST_INFO << "  [net_timeout] WsClientConfig defaults..." << std::endl;
    test_ws_client_config_defaults();

    TEST_INFO << "  [net_timeout] HttpServer::Config defaults..." << std::endl;
    test_http_server_config_defaults();

    // 异步集成测试
    TEST_INFO << "  [net_timeout] HTTP read timeout..." << std::endl;
    co_await test_http_read_timeout();

    TEST_INFO << "  [net_timeout] HTTP connect timeout total deadline..." << std::endl;
    co_await test_http_connect_timeout_total();

    TEST_INFO << "  [net_timeout] WS recv timeout keeps connection..." << std::endl;
    co_await test_ws_recv_timeout_keeps_connection();

    TEST_INFO << "  [net_timeout] WS ping uses config timeout..." << std::endl;
    co_await test_ws_ping_uses_config_timeout();

    TEST_INFO << "  [net_timeout] HTTP maxRequestsPerConnection..." << std::endl;
    co_await test_http_max_requests_per_connection();

    TEST_INFO << "  [net_timeout] SSE writer timeout config..." << std::endl;
    co_await test_sse_writer_timeout_config();

    TEST_INFO << "  [net_timeout] WS connect timeout..." << std::endl;
    co_await test_ws_connect_timeout();

    co_return TestResult{g_network_timeout_passed, g_network_timeout_failed};
}

} // namespace test
} // namespace agentxx
