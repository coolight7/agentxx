#include "agentxx/control/control_client_io.h"

#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/log.h"
#include <utility>

namespace agentxx {
namespace control {

ControlClientAgentIO::ControlClientAgentIO(asio::any_io_executor ex) :
    agent::EmbeddedClientAgentIO(std::move(ex)) {
    // 控制面逐条转发增量, 不合批
    setDeltaBatch(0);
}

ControlClientAgentIO::~ControlClientAgentIO() {
    for (auto& [id, ch] : pending_) {
        if (ch) {
            ch->close();
        }
    }
    pending_.clear();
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

void ControlClientAgentIO::completeRequest(
    uint64_t                 reqId,
    std::optional<agent::WireReply> reply
) {
    auto it = pending_.find(reqId);
    if (it == pending_.end()) {
        return;
    }
    if (it->second) {
        it->second->try_send(utilxx_base::AsioErrorCode{}, std::move(reply));
    }
    pending_.erase(it);
}

asio::awaitable<std::optional<agent::WireReply>> ControlClientAgentIO::request(
    agent::WireMessage msg,
    uint64_t          reqId,
    int64_t           timeoutMs
) {
    if (reqId == 0) {
        co_return std::nullopt;
    }
    auto ch         = std::make_shared<ReplyChannel>(ex_, 1);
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

    std::optional<agent::WireReply> reply;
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

asio::awaitable<std::optional<agent::WireHelloAck>>
    ControlClientAgentIO::handshake(const agent::WireHello& hello, int64_t timeoutMs) {
    if (helloAck_.has_value()) {
        co_return helloAck_;
    }
    if (!helloSent_) {
        helloSent_ = true;
        sendToPeer(agent::WireMessage{hello});
    }
    // 轮询等待: 允许并发调用 (多个命令同时发起时只发一次 hello)
    const auto deadline = timeoutMs > 0
                              ? std::chrono::steady_clock::now()
                                    + std::chrono::milliseconds{timeoutMs}
                              : std::chrono::steady_clock::time_point::max();
    for (;;) {
        if (helloAck_.has_value()) {
            co_return helloAck_;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            co_return std::nullopt;
        }
        asio::steady_timer timer(ex_);
        timer.expires_after(std::chrono::milliseconds{25});
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        if (ec) {
            co_return std::nullopt;
        }
    }
}

std::optional<agent::WireHelloAck> ControlClientAgentIO::helloAck() const {
    return helloAck_;
}

asio::awaitable<std::optional<agent::WireDataFocus>> ControlClientAgentIO::focusSession(
    const std::string& agentId,
    const std::string& sessionId,
    int64_t            timeoutMs
) {
    const uint64_t reqId = nextRequestId();
    agent::WireSessionFocus req;
    req.agentId     = agentId;
    req.sessionId   = sessionId;
    req.reqId       = reqId;
    req.lastSeq     = 0;
    req.afterViewSeq = 0;
    // 控制面不需要历史窗口: 0 = 完整同步
    req.historyTail = 0;
    req.language    = "en";
    auto reply      = co_await request(agent::WireMessage{req}, reqId, timeoutMs);
    if (!reply.has_value() || !reply->ok) {
        if (reply.has_value()) {
            XX_LOGW(
                "[control] session_focus {}/{} failed: {} ({})",
                agentId,
                sessionId,
                reply->reason,
                reply->error
            );
        }
        co_return std::nullopt;
    }
    focused_.emplace(agentId, sessionId);
    co_return agent::io::replyDataFocusFromJson(reply->data);
}

asio::awaitable<bool> ControlClientAgentIO::unfocusSession(
    const std::string& agentId,
    const std::string& sessionId,
    int64_t            timeoutMs
) {
    const uint64_t reqId = nextRequestId();
    agent::WireSessionUnfocus req;
    req.agentId   = agentId;
    req.sessionId = sessionId;
    req.reqId     = reqId;
    auto reply    = co_await request(agent::WireMessage{req}, reqId, timeoutMs);
    focused_.erase({agentId, sessionId});
    co_return reply.has_value() && reply->ok;
}

bool ControlClientAgentIO::isFocused(const std::string& agentId, const std::string& sessionId) const {
    return focused_.contains({agentId, sessionId});
}

std::vector<std::pair<std::string, std::string>> ControlClientAgentIO::focusedSessions() const {
    return {focused_.begin(), focused_.end()};
}

ControlClientAgentIO::SessionState&
    ControlClientAgentIO::sessionState(const std::string& agentId, const std::string& sessionId) {
    return sessions_[{agentId, sessionId}];
}

std::optional<agent::WireContextStats>
    ControlClientAgentIO::lastContextStats(const std::string& agentId, const std::string& sessionId) const {
    auto it = sessions_.find({agentId, sessionId});
    if (it == sessions_.end()) {
        return std::nullopt;
    }
    return it->second.lastStats;
}

std::optional<agent::WireMessageQueueUpdate> ControlClientAgentIO::lastQueueUpdate(
    const std::string& agentId,
    const std::string& sessionId
) const {
    auto it = sessions_.find({agentId, sessionId});
    if (it == sessions_.end()) {
        return std::nullopt;
    }
    return it->second.lastQueueUpdate;
}

std::optional<agent::WireTurnResult> ControlClientAgentIO::lastTurnResult(
    const std::string& agentId,
    const std::string& sessionId
) const {
    auto it = sessions_.find({agentId, sessionId});
    if (it == sessions_.end()) {
        return std::nullopt;
    }
    return it->second.lastTurnResult;
}

std::optional<agent::WireAsyncWorks> ControlClientAgentIO::lastAsyncWorks(
    const std::string& agentId,
    const std::string& sessionId
) const {
    auto it = sessions_.find({agentId, sessionId});
    if (it == sessions_.end()) {
        return std::nullopt;
    }
    return it->second.lastAsyncWorks;
}

asio::awaitable<std::optional<agent::WireContextStats>> ControlClientAgentIO::waitContextStats(
    const std::string& agentId,
    const std::string& sessionId,
    int64_t            timeoutMs
) {
    const auto deadline = timeoutMs > 0
                              ? std::chrono::steady_clock::now()
                                    + std::chrono::milliseconds{timeoutMs}
                              : std::chrono::steady_clock::time_point::max();
    for (;;) {
        if (auto stats = lastContextStats(agentId, sessionId); stats.has_value()) {
            co_return stats;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            co_return std::nullopt;
        }
        asio::steady_timer timer(ex_);
        timer.expires_after(std::chrono::milliseconds{25});
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        if (ec) {
            co_return std::nullopt;
        }
    }
}

std::vector<std::string> ControlClientAgentIO::modelsOf(const std::string& agentId) const {
    auto it = models_.find(agentId);
    if (it == models_.end()) {
        return {};
    }
    return it->second;
}

std::string ControlClientAgentIO::currentModelOf(
    const std::string& agentId,
    const std::string& sessionId
) const {
    auto it = sessions_.find({agentId, sessionId});
    if (it == sessions_.end()) {
        return {};
    }
    return it->second.currentModel;
}

std::optional<bool> ControlClientAgentIO::fullAuthOf(const std::string& agentId) const {
    auto it = fullAuth_.find(agentId);
    if (it == fullAuth_.end()) {
        return std::nullopt;
    }
    return it->second;
}

asio::awaitable<std::optional<bool>> ControlClientAgentIO::waitFullAuth(
    const std::string& agentId,
    int64_t            timeoutMs
) {
    const auto deadline = timeoutMs > 0
                              ? std::chrono::steady_clock::now()
                                    + std::chrono::milliseconds{timeoutMs}
                              : std::chrono::steady_clock::time_point::max();
    for (;;) {
        if (auto state = fullAuthOf(agentId); state.has_value()) {
            co_return state;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            co_return std::nullopt;
        }
        asio::steady_timer timer(ex_);
        timer.expires_after(std::chrono::milliseconds{25});
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        if (ec) {
            co_return std::nullopt;
        }
    }
}

int64_t ControlClientAgentIO::pendingInterrupt(
    const std::string& agentId,
    const std::string& sessionId
) const {
    auto it = sessions_.find({agentId, sessionId});
    if (it == sessions_.end()) {
        return 0;
    }
    return it->second.pendingInterruptId;
}

bool ControlClientAgentIO::hasPendingInterrupt(
    const std::string& agentId,
    const std::string& sessionId,
    int64_t            id
) const {
    return id > 0 && pendingInterrupt(agentId, sessionId) == id;
}

bool ControlClientAgentIO::respondInterrupt(
    const std::string& agentId,
    const std::string& sessionId,
    int64_t            id,
    utilxx_base::Json  values
) {
    if (!hasPendingInterrupt(agentId, sessionId, id)) {
        return false;
    }
    sessionState(agentId, sessionId).pendingInterruptId = 0;
    agent::WireInterruptResponse resp;
    resp.agentId   = agentId;
    resp.sessionId = sessionId;
    resp.id        = id;
    resp.result    = std::move(values);
    resp.reqId     = nextRequestId();
    sendToPeer(agent::WireMessage{std::move(resp)});
    return true;
}

void ControlClientAgentIO::onContextStats(const agent::WireContextStats& stats) {
    sessionState(stats.agentId, stats.sessionId).lastStats = stats;
    dispatchEvent(agent::WireMessage{stats});
}

void ControlClientAgentIO::onTurnResult(const agent::WireTurnResult& result) {
    flushDeltaBatch();
    sessionState(result.agentId, result.sessionId).lastTurnResult = result;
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

void ControlClientAgentIO::onPeerMessage(agent::WireMessage msg) {
    if (auto* reply = std::get_if<agent::WireReply>(&msg)) {
        if (reply->reqId != 0 && pending_.contains(reply->reqId)) {
            completeRequest(reply->reqId, std::move(*reply));
        }
        // 没人等的应答 (如中断应答) 直接丢弃
        return;
    }
    if (auto* ack = std::get_if<agent::WireHelloAck>(&msg)) {
        helloAck_ = *ack;
        if (ack->ok) {
            agents_ = ack->agents;
        }
        return;
    }
    if (auto* list = std::get_if<agent::WireAgentList>(&msg)) {
        agents_ = list->agents;
        return;
    }
    if (auto* req = std::get_if<agent::WireInterruptRequest>(&msg)) {
        sessionState(req->agentId, req->sessionId).pendingInterruptId = req->id;
        // 中断询问没有基类的分发回调, 这里直接交给事件订阅者
        dispatchEvent(msg);
        return;
    }
    if (auto* expired = std::get_if<agent::WireInterruptExpired>(&msg)) {
        auto& state = sessionState(expired->agentId, expired->sessionId);
        if (state.pendingInterruptId == expired->id) {
            state.pendingInterruptId = 0;
        }
        dispatchEvent(msg);
        return;
    }
    if (auto* queue = std::get_if<agent::WireMessageQueueUpdate>(&msg)) {
        // 排队内容由服务端主动推送, 没有对应的请求消息: 留一份最近快照,
        // `input.queue.list` 直接回它 (界面与命令行看到的是同一份)
        sessionState(queue->agentId, queue->sessionId).lastQueueUpdate = *queue;
        return;
    }
    if (auto* works = std::get_if<agent::WireAsyncWorks>(&msg)) {
        sessionState(works->agentId, works->sessionId).lastAsyncWorks = *works;
        return;
    }
    if (auto* models = std::get_if<agent::WireModelList>(&msg)) {
        models_[models->agentId] = models->models;
        return;
    }
    if (auto* permission = std::get_if<agent::WirePermissionState>(&msg)) {
        fullAuth_[permission->agentId] = permission->fullAuth;
        return;
    }
    if (auto* info = std::get_if<agent::WireModelInfo>(&msg)) {
        sessionState(info->agentId, info->sessionId).currentModel = info->currentModel;
        return;
    }
    if (std::holds_alternative<agent::WireSessionTitle>(msg)) {
        // 标题变化只推给界面; 控制面取标题时按需读
        return;
    }
    if (std::holds_alternative<agent::WireSyncPayload>(msg)) {
        agent::EmbeddedClientAgentIO::onPeerMessage(std::move(msg));
        return;
    }
    agent::EmbeddedClientAgentIO::onPeerMessage(std::move(msg));
}

} // namespace control
} // namespace agentxx
