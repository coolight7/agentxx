#include "agentxx/control/control_client_io.h"

#include "agentxx/control/constants.h"
#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/log.h"
#include <type_traits>
#include <utility>

namespace agentxx {
namespace control {

namespace {

/// 各应答消息里与请求相关的序号 (0 = 不带序号, 属于广播)
template<typename T>
uint64_t reqIdOf(const T&) {
    return 0;
}

uint64_t reqIdOf(const agent::WireAck& m) {
    return m.reqId;
}
uint64_t reqIdOf(const agent::WireModelInfo& m) {
    return m.reqId;
}
uint64_t reqIdOf(const agent::WireContextMessages& m) {
    return m.reqId;
}
uint64_t reqIdOf(const agent::WireSessionList& m) {
    return m.reqId;
}
uint64_t reqIdOf(const agent::WireViewMessagesPage& m) {
    return m.reqId;
}
uint64_t reqIdOf(const agent::WirePermissionState& m) {
    return m.reqId;
}
uint64_t reqIdOf(const agent::WireAppendComponentInfo& m) {
    return m.reqId;
}
uint64_t reqIdOf(const agent::WireAddModelResult& m) {
    return m.reqId;
}
uint64_t reqIdOf(const agent::WireRemoveModelResult& m) {
    return m.reqId;
}
uint64_t reqIdOf(const agent::WireRenameSessionResult& m) {
    return m.reqId;
}
uint64_t reqIdOf(const agent::WireListDirResult& m) {
    return m.reqId;
}
uint64_t reqIdOf(const agent::WireInputAck& m) {
    // 输入受理应答按 requestId 关联 (WireUserInput 只有 requestId)
    return m.requestId;
}

} // namespace

uint64_t wireMessageReqId(const agent::WireMessage& msg) {
    return std::visit(
        [](const auto& m) -> uint64_t {
            return reqIdOf(m);
        },
        msg
    );
}

ControlClientAgentIO::ControlClientAgentIO(asio::any_io_executor ex) :
    agent::EmbeddedClientAgentIO(std::move(ex)) {
    // 控制面逐条转发增量, 不合批
    setDeltaBatch(0);
    statsSignal_ = std::make_shared<
        asio::experimental::concurrent_channel<void(utilxx_base::AsioErrorCode, int)>>(
        ex_,
        1
    );
}

ControlClientAgentIO::~ControlClientAgentIO() {
    for (auto& [id, ch] : pending_) {
        if (ch) {
            ch->close();
        }
    }
    pending_.clear();
    if (statsSignal_) {
        statsSignal_->close();
    }
}

void ControlClientAgentIO::setEventHandler(EventHandler handler) {
    eventHandler_ = std::move(handler);
}

bool ControlClientAgentIO::hasEventHandler() const {
    return static_cast<bool>(eventHandler_);
}

uint64_t ControlClientAgentIO::nextRequestId() {
    const uint64_t id = nextReqId_++;
    if (nextReqId_ == 0) {
        nextReqId_ = 1; // 回绕: 0 保留给"不需要应答"
    }
    return id;
}

std::optional<agent::WireContextStats> ControlClientAgentIO::lastContextStats() const {
    return lastStats_;
}

std::optional<agent::WireTurnResult> ControlClientAgentIO::lastTurnResult() const {
    return lastTurnResult_;
}

int64_t ControlClientAgentIO::currentPendingInterrupt() const {
    return pendingInterruptId_.load(std::memory_order_acquire);
}

bool ControlClientAgentIO::respondInterrupt(int64_t id, utilxx_base::Json values) {
    return submitInterruptResponse(id, std::move(values));
}

void ControlClientAgentIO::completeRequest(uint64_t reqId, std::optional<agent::WireMessage> reply) {
    auto it = pending_.find(reqId);
    if (it == pending_.end()) {
        return;
    }
    if (it->second) {
        it->second->try_send(utilxx_base::AsioErrorCode{}, std::move(reply));
    }
    pending_.erase(it);
}

asio::awaitable<std::optional<agent::WireMessage>> ControlClientAgentIO::request(
    agent::WireMessage msg,
    uint64_t          reqId,
    int64_t           timeoutMs
) {
    if (reqId == 0) {
        co_return std::nullopt;
    }
    auto ch      = std::make_shared<RespChannel>(ex_, 1);
    pending_[reqId] = ch;
    sendToPeer(std::move(msg));

    std::shared_ptr<asio::steady_timer> timer;
    if (timeoutMs > 0) {
        // 超时只是让等待方先回去; 迟到/不来的应答在这里丢弃 (不再有人等)
        timer = std::make_shared<asio::steady_timer>(ex_);
        timer->expires_after(std::chrono::milliseconds{timeoutMs});
        // 只捕获弱引用: 端点可能在等待期间被关闭, 定时器不能因此访问已释放对象
        timer->async_wait([weak = weak_from_this(), reqId](const utilxx_base::AsioErrorCode& ec) {
            if (ec) {
                return;
            }
            if (auto self = weak.lock()) {
                self->completeRequest(reqId, std::nullopt);
            }
        });
    }

    std::optional<agent::WireMessage> reply;
    co_await agentxx::util::catchErrorAsync<bool>(
        [&]() -> asio::awaitable<bool> {
            reply = co_await ch->async_receive(asio::use_awaitable);
            co_return true;
        },
        [&](std::string errmsg) -> asio::awaitable<bool> {
            XX_LOGW("[control] request #{} ended early: {}", reqId, errmsg);
            co_return false;
        }
    );
    if (timer) {
        // 取消挂起的等待; 迟到的回调看到 error 就什么都不做
        timer->cancel();
    }
    pending_.erase(reqId);
    co_return reply;
}

asio::awaitable<std::optional<agent::WireContextStats>>
    ControlClientAgentIO::waitContextStats(int64_t timeoutMs) {
    if (lastStats_.has_value()) {
        co_return lastStats_;
    }
    auto timer = std::make_shared<asio::steady_timer>(ex_);
    if (timeoutMs > 0) {
        timer->expires_after(std::chrono::milliseconds{timeoutMs});
        timer->async_wait([weak = weak_from_this()](const utilxx_base::AsioErrorCode& ec) {
            if (ec) {
                return;
            }
            if (auto self = weak.lock(); self && self->statsSignal_) {
                self->statsSignal_->try_send(utilxx_base::AsioErrorCode{}, 0);
            }
        });
    }
    if (statsSignal_) {
        co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                co_await statsSignal_->async_receive(asio::use_awaitable);
                co_return true;
            },
            [&](std::string) -> asio::awaitable<bool> {
                co_return false;
            }
        );
    }
    timer->cancel();
    co_return lastStats_;
}

void ControlClientAgentIO::onContextStats(const agent::WireContextStats& stats) {
    lastStats_ = stats;
    if (statsSignal_) {
        statsSignal_->try_send(utilxx_base::AsioErrorCode{}, 0);
    }
    dispatchEvent(agent::WireMessage{stats});
}

void ControlClientAgentIO::onTurnResult(const agent::WireTurnResult& result) {
    flushDeltaBatch();
    lastTurnResult_ = result;
    dispatchEvent(agent::WireMessage{result});
}

void ControlClientAgentIO::emitDeltaEvent(const agent::WireDelta& delta) {
    dispatchEvent(agent::WireMessage{delta});
}

void ControlClientAgentIO::dispatchEvent(const agent::WireMessage& msg) {
    if (eventHandler_) {
        eventHandler_(msg);
    }
}

void ControlClientAgentIO::shutdown() {
    onRuntimeStopping();
}

void ControlClientAgentIO::onRuntimeStopping() {
    agent::EmbeddedClientAgentIO::onRuntimeStopping();
    for (auto& [id, ch] : pending_) {
        if (ch) {
            ch->try_send(utilxx_base::AsioErrorCode{}, std::nullopt);
        }
    }
    pending_.clear();
}

std::optional<agent::WireMessageQueueUpdate> ControlClientAgentIO::lastQueueUpdate() const {
    std::lock_guard<std::mutex> lock(queueMutex_);
    return lastQueueUpdate_;
}

void ControlClientAgentIO::onPeerMessage(agent::WireMessage msg) {
    const uint64_t reqId = wireMessageReqId(msg);
    if (reqId != 0 && pending_.contains(reqId)) {
        completeRequest(reqId, std::move(msg));
        return;
    }

    const bool isInterrupt = std::holds_alternative<agent::WireInterruptRequest>(msg);
    if (isInterrupt) {
        auto&        request = std::get<agent::WireInterruptRequest>(msg);
        const int64_t id     = request.id;
        pendingInterruptId_.store(id, std::memory_order_release);
        auto          ch = beginInterrupt(id);
        // 中断询问没有基类的分发回调, 这里直接交给事件订阅者; 其余消息由基类分发到
        // onDelta / onTurnResult / onContextStats, 那些回调里发事件 (不能在这里重复发)
        dispatchEvent(msg);
        // 有订阅者就等它回话; 没有订阅者按超时拒绝, 避免一次远程命令把会话永久卡在询问上
        const int64_t waitMs = hasEventHandler() ? 0 : kInterruptWaitMs;
        auto          self   = shared_from_this();
        asio::co_spawn(
            ex_,
            [self, id, ch, waitMs]() -> asio::awaitable<void> {
                if (waitMs > 0) {
                    auto timer = std::make_shared<asio::steady_timer>(self->ex_);
                    timer->expires_after(std::chrono::milliseconds{waitMs});
                    bool fired = co_await agentxx::util::catchErrorAsync<bool>(
                        [&]() -> asio::awaitable<bool> {
                            co_await timer->async_wait(asio::use_awaitable);
                            co_return true;
                        },
                        [&](std::string) -> asio::awaitable<bool> {
                            co_return false;
                        }
                    );
                    if (fired) {
                        // 空对象表示取消/拒绝 (与界面上关闭询问卡片同义)
                        self->submitInterruptResponse(id, utilxx_base::Json::object());
                        co_return;
                    }
                }
                co_await self->awaitInterruptResponse(id, ch);
            },
            asio::detached
        );
        return;
    }

    if (std::holds_alternative<agent::WireSyncPayload>(msg)) {
        agent::EmbeddedClientAgentIO::onPeerMessage(std::move(msg));
        return;
    }
    if (std::holds_alternative<agent::WireMessageQueueUpdate>(msg)) {
        // 排队内容由服务端主动推送, 没有对应的请求消息: 留一份最近快照,
        // `input.queue.list` 直接回它 (界面与命令行看到的是同一份)
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            lastQueueUpdate_ = std::get<agent::WireMessageQueueUpdate>(msg);
        }
        return;
    }
    if (std::holds_alternative<agent::WireInterruptExpired>(msg)) {
        auto& expired = std::get<agent::WireInterruptExpired>(msg);
        expireInterrupt(expired.id);
        // 过期通知同样没有基类的分发回调
        dispatchEvent(msg);
        return;
    }

    agent::EmbeddedClientAgentIO::onPeerMessage(std::move(msg));
}

} // namespace control
} // namespace agentxx
