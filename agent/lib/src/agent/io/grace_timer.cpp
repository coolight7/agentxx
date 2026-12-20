#include "agentxx/agent/io/grace_timer.h"

#include <utility>

namespace agentxx {
namespace agent {

GraceTimer::GraceTimer(asio::any_io_executor ex, Expired onExpired) :
    ex_(std::move(ex)),
    onExpired_(std::move(onExpired)) {}

GraceTimer::~GraceTimer() {
    cancel();
}

void GraceTimer::start(std::chrono::milliseconds delay) {
    if (timer_) {
        return;
    }
    timer_ = std::make_shared<asio::steady_timer>(ex_);
    timer_->expires_after(delay);
    timer_->async_wait([this](utilxx_base::AsioErrorCode ec) {
        if (ec) {
            return;
        }
        if (onExpired_) {
            onExpired_();
        }
    });
}

void GraceTimer::cancel() {
    auto t = std::move(timer_);
    if (t) {
        t->cancel();
    }
}

} // namespace agent
} // namespace agentxx
