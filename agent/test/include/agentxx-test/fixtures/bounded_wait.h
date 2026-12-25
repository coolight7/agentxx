#pragma once

/// 有界等待辅助: 给测试里的 io_context 泵送与条件轮询加上限
///
/// 测试等待循环没有截止时间时, 被测协程一旦不置完成标志, 整个测试进程会一直挂住
/// (只能靠外部超时发现)。这里统一提供带截止时间的版本, 由调用方在返回 false 时
/// 记一条断言失败。

#include "asio/io_context.hpp"
#include "utilxx_base/asio_error.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>

namespace agentxx {
namespace test {

/// 默认等待上限: 30 秒 (单条用例的正常耗时远小于此)
inline constexpr std::chrono::milliseconds kDefaultWaitTimeout{30000};

/// 推进 io 直到 done 置位; 超过 timeout 返回 false。
/// 完成后再非阻塞地排空已就绪的回调 (不等待未来的定时器)。
bool waitIoUntil(
    std::shared_ptr<asio::io_context>       io,
    const std::atomic<bool>&                done,
    std::chrono::milliseconds               timeout = kDefaultWaitTimeout
);

/// 推进 io 直到 cond() 为真; 超过 timeout 返回 false。
bool waitIoUntilCond(
    std::shared_ptr<asio::io_context>       io,
    const std::function<bool()>&            cond,
    std::chrono::milliseconds               timeout = kDefaultWaitTimeout
);

} // namespace test
} // namespace agentxx
