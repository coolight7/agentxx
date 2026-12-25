#include "agentxx-test/fixtures/bounded_wait.h"

#include "asio/steady_timer.hpp"
#include "utilxx_base/asio_error.h"

namespace agentxx {
namespace test {

namespace {

/// 非阻塞地跑完当前已就绪的回调 (有上限, 避免用例里的事件风暴卡住)
void drainReady(std::shared_ptr<asio::io_context> io) {
    for (int i = 0; i < 2000; ++i) {
        if (io->poll_one() == 0) {
            break;
        }
    }
}

/// 泵送一次: 挂一个 5ms 定时器并跑最多 5ms, 让已就绪的回调与到点定时器都执行
void pumpOnce(std::shared_ptr<asio::io_context> io) {
    asio::steady_timer t(*io);
    t.expires_after(std::chrono::milliseconds(5));
    t.async_wait([](const utilxx_base::AsioErrorCode&) {});
    io->run_for(std::chrono::milliseconds(5));
}

} // namespace

bool waitIoUntil(
    std::shared_ptr<asio::io_context> io,
    const std::atomic<bool>&          done,
    std::chrono::milliseconds         timeout
) {
    if (!io) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!done.load()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        pumpOnce(io);
    }
    drainReady(std::move(io));
    return true;
}

bool waitIoUntilCond(
    std::shared_ptr<asio::io_context> io,
    const std::function<bool()>&      cond,
    std::chrono::milliseconds         timeout
) {
    if (!io || !cond) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (cond()) {
            drainReady(std::move(io));
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        pumpOnce(io);
    }
}

} // namespace test
} // namespace agentxx
