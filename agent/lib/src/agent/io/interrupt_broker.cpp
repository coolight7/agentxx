#include "agentxx/agent/io/interrupt_broker.h"

#include "agentxx/util/exception.h"
#include "asio/bind_cancellation_slot.hpp"
#include "asio/cancel_after.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "neograph/graph/cancel.h"
#include "utilxx_base/log.h"
#include <algorithm>

namespace agentxx {
namespace agent {

InterruptBroker::InterruptBroker(Port port) : port_(std::move(port)) {}

InterruptBroker::~InterruptBroker() = default;

void InterruptBroker::publishExpired(int64_t id) {
    port_.publish(WireInterruptExpired{
        .agentId   = port_.agentId,
        .sessionId = port_.sessionId,
        .id        = id,
    });
}

void InterruptBroker::settle(int64_t id, Outcome outcome, const utilxx_base::Json& result) {
    if (port_.onSettled) {
        port_.onSettled(id, outcome, result);
    }
}

asio::awaitable<utilxx_base::Json> InterruptBroker::ask(
    std::string_view interruptNode,
    std::string_view interruptValue,
    std::string_view interruptArgJson
) {
    const auto timeout = port_.timeout;
    if (!port_.hasAliveUiClient() && timeout.count() <= 0) {
        // 没有界面连接且未设超时: 这次询问要等到客户端重新接入或端点停止/取消
        XX_LOGW(
            "[session] interrupt requested with no connected ui client and no timeout; "
            "it waits until a client reconnects or the runtime stops (session={})",
            port_.sessionId
        );
    }

    auto    ch   = std::make_shared<RespChannel>(port_.ex, 1);
    int64_t id   = nextReqId_++;
    pending_[id] = PendingInterrupt{
        ch,
        std::string{interruptNode},
        std::string{interruptValue},
        std::string{interruptArgJson}
    };
    // 先由会话运行时写入展示历史 (中断表单行), 再发询问请求: 客户端收到请求时
    // 对应行已经存在
    if (port_.onAsked) {
        port_.onAsked(id, interruptArgJson);
    }

    port_.publish(WireInterruptRequest{
        .agentId   = port_.agentId,
        .sessionId = port_.sessionId,
        .id        = id,
        .node      = std::string{interruptNode},
        .value     = std::string{interruptValue},
        .argJson   = std::string{interruptArgJson},
    });

    utilxx_base::Json result      = utilxx_base::Json::array();
    bool              gotResponse = false;
    bool              canceled    = false;
    std::shared_ptr<neograph::graph::CancelToken> waitOp;
    if (port_.cancelToken) {
        if (auto token = port_.cancelToken(); token) {
            waitOp = token->fork();
            static_cast<void>(waitOp->bind_executor(port_.ex));
            if (waitOp->is_cancelled()) {
                canceled = true;
            }
        }
    }
    if (!canceled) {
        co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                if (timeout.count() > 0) {
                    if (waitOp) {
                        result = co_await ch->async_receive(asio::bind_cancellation_slot(
                            waitOp->slot(),
                            asio::cancel_after(timeout, asio::use_awaitable)
                        ));
                    } else {
                        result = co_await ch->async_receive(
                            asio::cancel_after(timeout, asio::use_awaitable)
                        );
                    }
                } else {
                    if (waitOp) {
                        result = co_await ch->async_receive(
                            asio::bind_cancellation_slot(waitOp->slot(), asio::use_awaitable)
                        );
                    } else {
                        result = co_await ch->async_receive(asio::use_awaitable);
                    }
                }
                gotResponse = true;
                co_return true;
            },
            [&](std::string errmsg) -> asio::awaitable<bool> {
                if (waitOp && waitOp->is_cancelled()) {
                    canceled = true;
                    co_return false;
                }
                XX_LOGW("[session] interrupt #{} ended early: {}", id, errmsg);
                co_return false;
            },
            nullptr,
            waitOp
        );
    }
    pending_.erase(id);
    if (canceled) {
        // 本轮取消: 展示历史里的中断行按过期结算 (用户不会再回答这条询问)
        settle(id, Outcome::Expired, utilxx_base::Json{});
        co_return utilxx_base::Json{
            {"__Canceled__", true}
        };
    }
    if (!gotResponse) {
        // 超时/异常结束 (用户未响应): 先更新展示历史里的中断行, 再通知客户端过期
        settle(id, Outcome::Expired, utilxx_base::Json{});
        if (port_.hasAliveUiClient()) {
            publishExpired(id);
        }
    }
    co_return result;
}

bool InterruptBroker::resolve(int64_t id, utilxx_base::Json result, bool canceled) {
    auto it = pending_.find(id);
    if (it == pending_.end()) {
        return false;
    }
    // 先结算展示历史里的中断行 (提交/取消), 再唤醒等待方并通知其它关注者
    settle(id, canceled ? Outcome::Canceled : Outcome::Confirmed, result);
    it->second.ch->try_send(ErrorCode{}, std::move(result));
    // 该中断已被某一客户端处理解决, 通知所有关注者此中断已结束
    publishExpired(id);
    return true;
}

void InterruptBroker::failAllPending() {
    // 运行时停止: 把还在等的中断全部结束掉, 避免 BaseAgent 的协程一直卡在等待上
    for (auto& [id, p] : pending_) {
        settle(id, Outcome::Expired, utilxx_base::Json{});
        p.ch->try_send(ErrorCode{}, utilxx_base::Json::array());
    }
    pending_.clear();
}

std::vector<WireInterruptRequest> InterruptBroker::pendingRequests() const {
    std::vector<WireInterruptRequest> out;
    out.reserve(pending_.size());
    for (const auto& [id, p] : pending_) {
        out.push_back(WireInterruptRequest{
            .agentId   = port_.agentId,
            .sessionId = port_.sessionId,
            .id        = id,
            .node      = p.node,
            .value     = p.value,
            .argJson   = p.argJson,
        });
    }
    return out;
}

void InterruptBroker::addCompactAck(
    uint64_t                                     reqId,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    pendingCompactAcks_.push_back(PendingCompactAck{reqId, sender});
}

std::optional<InterruptBroker::PendingCompactAck> InterruptBroker::popCompactAck() {
    if (pendingCompactAcks_.empty()) {
        return std::nullopt;
    }
    auto front = std::move(pendingCompactAcks_.front());
    pendingCompactAcks_.pop_front();
    return front;
}

std::optional<InterruptBroker::PendingCompactAck> InterruptBroker::takeCompactAck(uint64_t reqId) {
    auto it = std::find_if(
        pendingCompactAcks_.begin(),
        pendingCompactAcks_.end(),
        [reqId](const PendingCompactAck& ack) {
            return ack.reqId == reqId;
        }
    );
    if (it == pendingCompactAcks_.end()) {
        return std::nullopt;
    }
    auto ack = std::move(*it);
    pendingCompactAcks_.erase(it);
    return ack;
}

std::deque<InterruptBroker::PendingCompactAck> InterruptBroker::takeAllCompactAcks() {
    auto out = std::move(pendingCompactAcks_);
    pendingCompactAcks_.clear();
    return out;
}

} // namespace agent
} // namespace agentxx
