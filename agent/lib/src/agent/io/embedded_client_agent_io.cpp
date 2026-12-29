#include "agentxx/agent/io/embedded_client_agent_io.h"

#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/log.h"
#include <utility>

namespace agentxx {
namespace agent {

EmbeddedClientAgentIO::EmbeddedClientAgentIO(asio::any_io_executor ex) :
    ex_(std::move(ex)) {}

EmbeddedClientAgentIO::~EmbeddedClientAgentIO() {
    // 上层对象已销毁: 挂起的中断不再有人应答, 直接失败掉 (避免协程帧卡在 channel 上)
    failAllPendingInterrupts();
}

void EmbeddedClientAgentIO::setSessionId(std::string sessionId) {
    sessionId_ = std::move(sessionId);
}

void EmbeddedClientAgentIO::setClientThreadId(std::thread::id tid) {
    clientThreadId_ = tid;
}

void EmbeddedClientAgentIO::setAgentThreadId(std::thread::id tid) {
    agentThreadId_ = tid;
}

bool EmbeddedClientAgentIO::isOnClientThread() const {
    return clientThreadId_ != std::thread::id{} && std::this_thread::get_id() == clientThreadId_;
}

bool EmbeddedClientAgentIO::isOnAgentThread() const {
    return agentThreadId_ != std::thread::id{} && std::this_thread::get_id() == agentThreadId_;
}

void EmbeddedClientAgentIO::initSelf(const std::shared_ptr<EmbeddedClientAgentIO>& self) {
    self_ = self;
}

void EmbeddedClientAgentIO::postToClientThread(std::function<void()> fn) {
    if (!fn) {
        return;
    }
    if (isOnClientThread()) {
        fn();
        return;
    }
    asio::post(ex_, std::move(fn));
}

// ---------------------------------------------------------------------------
// AgentIOBase 实现
// ---------------------------------------------------------------------------

asio::awaitable<std::optional<std::string>> EmbeddedClientAgentIO::getInput() {
    // 嵌入式端点的输入由上层主动投递, 不从这里拉取; 驱动循环不会用本返回值
    co_return std::nullopt;
}

asio::awaitable<utilxx_base::Json> EmbeddedClientAgentIO::handleInterrupt(
    std::string_view /*sessionId*/,
    std::string_view /*interruptNode*/,
    std::string_view /*interruptValue*/,
    std::string_view /*interruptArgJson*/
) {
    // 本端点不注册会话总线: HIL 走 onPeerMessage → awaitInterruptResponse
    co_return utilxx_base::Json::array();
}

void EmbeddedClientAgentIO::onRuntimeStopping() {
    failAllPendingInterrupts();
}

// ---------------------------------------------------------------------------
// 中断应答
// ---------------------------------------------------------------------------

void EmbeddedClientAgentIO::addPendingInterruptId(int64_t id) {
    std::lock_guard<std::mutex> lock(pendingIdsMutex_);
    pendingIds_.insert(id);
}

void EmbeddedClientAgentIO::removePendingInterruptId(int64_t id) {
    std::lock_guard<std::mutex> lock(pendingIdsMutex_);
    pendingIds_.erase(id);
}

bool EmbeddedClientAgentIO::hasPendingInterrupt(int64_t interruptId) const {
    if (interruptId <= 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(pendingIdsMutex_);
    return pendingIds_.contains(interruptId);
}

std::shared_ptr<EmbeddedClientAgentIO::RespChannel>
    EmbeddedClientAgentIO::beginInterrupt(std::string agentId, std::string sessionId, int64_t id) {
    // 容量 1: 上层重复应答被丢弃 (以首次为准)
    auto ch = std::make_shared<RespChannel>(ex_, 1);
    pending_[id] = PendingInterrupt{
        std::move(agentId),
        std::move(sessionId),
        ch
    };
    addPendingInterruptId(id);
    return ch;
}

bool EmbeddedClientAgentIO::submitInterruptResponse(
    int64_t            interruptId,
    utilxx_base::Json  values
) {
    {
        std::lock_guard<std::mutex> lock(pendingIdsMutex_);
        if (pendingIds_.erase(interruptId) == 0) {
            // 不存在、已应答或已过期: 以首次应答为准
            return false;
        }
    }
    auto it = pending_.find(interruptId);
    if (it == pending_.end()) {
        return false;
    }
    it->second.ch->try_send(utilxx_base::AsioErrorCode{}, std::move(values));
    return true;
}

void EmbeddedClientAgentIO::expireInterrupt(int64_t id) {
    removePendingInterruptId(id);
    auto it = pending_.find(id);
    if (it != pending_.end()) {
        it->second.ch->close();
        pending_.erase(it);
    }
}

void EmbeddedClientAgentIO::failAllPendingInterrupts() {
    {
        std::lock_guard<std::mutex> lock(pendingIdsMutex_);
        pendingIds_.clear();
    }
    for (auto& [id, entry] : pending_) {
        (void)id;
        if (entry.ch) {
            entry.ch->close();
        }
    }
    pending_.clear();
    flushDeltaBatch();
}

asio::awaitable<void> EmbeddedClientAgentIO::awaitInterruptResponse(
    int64_t                                    id,
    std::shared_ptr<EmbeddedClientAgentIO::RespChannel> ch
) {
    utilxx_base::Json result  = utilxx_base::Json::array();
    bool              gotResp = false;
    co_await agentxx::util::catchErrorAsync<bool>(
        [&]() -> asio::awaitable<bool> {
            result  = co_await ch->async_receive(asio::use_awaitable);
            gotResp = true;
            co_return true;
        },
        [&](std::string errmsg) -> asio::awaitable<bool> {
            XX_LOGW("[io] interrupt #{} ended early: {}", id, errmsg);
            co_return false;
        }
    );
    removePendingInterruptId(id);
    // 应答要带地址 (中断属于哪个会话): 先取出来再移除登记
    std::string agentId;
    std::string sessionId;
    if (auto it = pending_.find(id); it != pending_.end()) {
        agentId   = it->second.agentId;
        sessionId = it->second.sessionId;
        pending_.erase(it);
    }
    if (gotResp) {
        agent::WireInterruptResponse resp;
        resp.agentId      = std::move(agentId);
        resp.sessionId    = std::move(sessionId);
        resp.interruptId  = id;
        resp.result       = std::move(result);
        resp.reqId        = nextReqId();
        sendToPeer(agent::WireMessage{std::move(resp)});
    }
    co_return;
}

// ---------------------------------------------------------------------------
// 增量合批
// ---------------------------------------------------------------------------

void EmbeddedClientAgentIO::setDeltaBatch(int32_t maxDelayMs) {
    deltaBatchMs_ = maxDelayMs;
    if (deltaBatchMs_ <= 0) {
        flushDeltaBatch();
        if (deltaBatchTimer_) {
            deltaBatchTimer_->cancel();
        }
    } else if (!deltaBatchTimer_) {
        deltaBatchTimer_ = std::make_shared<asio::steady_timer>(ex_);
    }
}

void EmbeddedClientAgentIO::flushDeltaBatch() {
    if (pendingDeltaText_.empty()) {
        return;
    }
    auto msgId = std::move(pendingDeltaMsgId_);
    auto kind  = std::move(pendingDeltaKind_);
    auto text  = std::move(pendingDeltaText_);
    pendingDeltaMsgId_.clear();
    pendingDeltaKind_.clear();
    pendingDeltaText_.clear();
    emitDeltaText(msgId, kind, text);
}

void EmbeddedClientAgentIO::onDelta(const agent::WireDelta& delta) {
    using T = agent::WireDelta::Type;
    if (deltaBatchMs_ > 0 && (delta.type == T::TextToken || delta.type == T::ThinkToken)) {
        const std::string kind = (delta.type == T::TextToken) ? "text" : "thinking";
        // 按 (msgId, kind) 合批: 不允许跨 id 拼接 (每段是一条独立消息)
        if (!pendingDeltaText_.empty()
            && (pendingDeltaKind_ != kind || pendingDeltaMsgId_ != delta.msgId)) {
            flushDeltaBatch();
        }
        pendingDeltaMsgId_ = delta.msgId;
        pendingDeltaKind_  = kind;
        pendingDeltaText_ += delta.text;
        if (deltaBatchTimer_) {
            deltaBatchTimer_->expires_after(std::chrono::milliseconds(deltaBatchMs_));
            deltaBatchTimer_->async_wait([self = self_](const utilxx_base::AsioErrorCode& ec) {
                if (ec) {
                    return;
                }
                if (auto sp = self.lock()) {
                    sp->flushDeltaBatch();
                }
            });
        }
        return;
    }
    flushDeltaBatch();
    emitDeltaEvent(delta);
}

} // namespace agent
} // namespace agentxx
