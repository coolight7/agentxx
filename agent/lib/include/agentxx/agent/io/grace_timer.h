#pragma once

#include "asio/any_io_executor.hpp"
#include "asio/steady_timer.hpp"
#include "utilxx_base/asio_error.h"
#include <chrono>
#include <functional>
#include <memory>

namespace agentxx {
namespace agent {

/// 断线宽限定时器: 全部界面连接断开后等待一段时间再执行一次回调
///
/// - start 只在当前没有未清除的定时器时建新定时, 重复调用忽略
/// - 定时到期后对象仍算"占用", 直到 cancel 清掉它 (与原来的
///   `graceTimer_ && !expired` 语义一致: 宽限期满后要等一次 cancel 才能重新启动)
/// - 不持有回调以外的资源; 析构时取消未到期的定时
class GraceTimer {
public:
    using Expired = std::function<void()>;

    GraceTimer(asio::any_io_executor ex, Expired onExpired);
    ~GraceTimer();

    GraceTimer(const GraceTimer&)            = delete;
    GraceTimer& operator=(const GraceTimer&) = delete;

    /// 启动一次宽限等待
    void start(std::chrono::milliseconds delay);

    /// 取消等待并清掉定时器 (没有定时器时无操作)
    void cancel();

    /// 是否有未清除的定时器 (等待中或已到期未清除)
    bool armed() const noexcept {
        return static_cast<bool>(timer_);
    }

private:
    asio::any_io_executor               ex_;
    std::shared_ptr<asio::steady_timer> timer_;
    Expired                             onExpired_;
};

} // namespace agent
} // namespace agentxx
