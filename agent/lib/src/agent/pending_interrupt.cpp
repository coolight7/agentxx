#include "agentxx/agent/pending_interrupt.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/context.h"
#include "agentxx/middlewares/interrupt_handle_arg.h"
#include "agentxx/util/exception.h"
#include "asio/bind_cancellation_slot.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "neograph/graph/cancel.h"
#include "utilxx_base/log.h"
#include <algorithm>

namespace agentxx {
namespace agent {

namespace {

/// 当前时间 (毫秒时间戳)
int64_t nowMs() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch()
    )
                                   .count());
}

} // namespace

std::string_view pendingInterruptStatusText(PendingInterruptStatus status) noexcept {
    switch (status) {
        case PendingInterruptStatus::Pending:
            return "pending";
        case PendingInterruptStatus::Handled:
            return "handled";
        case PendingInterruptStatus::Canceled:
            return "canceled";
        case PendingInterruptStatus::Timeout:
            return "timeout";
        case PendingInterruptStatus::Invalid:
            return "invalid";
    }
    return "unknown";
}

PendingInterruptCenter::PendingInterruptCenter(AgentHost& host) : host_(host) {}

PendingInterruptCenter::~PendingInterruptCenter() = default;

std::string PendingInterruptCenter::tipText(std::string_view node, std::string_view handle) {
    if (handle.empty()) {
        return fmt::format("Waiting for interrupt handling (node: {})", node);
    }
    return fmt::format("Waiting for interrupt handling (node: {}, handle: {})", node, handle);
}

void PendingInterruptCenter::writeTip(
    const std::shared_ptr<Session>& session,
    const std::string&              tipMsgId,
    int64_t                         interruptId,
    ViewMessage::TipInterruptStatus status,
    std::string_view                node,
    std::string_view                handle,
    std::string_view                resultText
) {
    if (!session || tipMsgId.empty()) {
        return;
    }
    ViewMessage vm = ViewMessage::makeText(
        ViewMessage::Role::Tip,
        tipText(node, handle)
    );
    vm.id                       = tipMsgId;
    vm.collapsed                = true;
    vm.tip->interrupt           = ViewMessage::TipInterrupt{};
    vm.tip->interrupt->interruptId = interruptId;
    vm.tip->interrupt->node     = std::string{node};
    vm.tip->interrupt->handle   = std::string{handle};
    vm.tip->interrupt->status   = status;
    vm.tip->interrupt->resultText = std::string{resultText};
    session->updateViewMessage(vm);
    // 展示增量由提交后的日志派生: 把这一条写出去, 写成功才会发 UpdateMessage
    session->flushViewMessages();
}

asio::awaitable<utilxx_base::Json> PendingInterruptCenter::ask(
    PendingInterruptAsk                           ask,
    std::shared_ptr<Session>                      session,
    std::shared_ptr<neograph::graph::CancelToken> cancelToken
) {
    // 中断参数里带 ui 描述与 handle 名: 结果展示文本与提示正文都要用到
    utilxx_base::Json uiJson;
    utilxx_base::Json argObj;
    utilxx_base::catchError<bool>(
        [&]() -> bool {
            argObj = utilxx_base::Json::parse(ask.argJson);
            const auto arg = middleware::InterruptHandleArg::fromJson(argObj);
            if (arg.has_value()) {
                if (!arg->ui.empty()) {
                    uiJson = arg->ui.toJson();
                }
                if (ask.handle.empty()) {
                    ask.handle = arg->name;
                }
            }
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGW(
                "[interrupt] args parse failed (session={} node={}): {}",
                ask.sessionId,
                ask.node,
                errmsg
            );
            return true;
        }
    );

    const int64_t id = nextId_++;

    Entry entry;
    entry.info.agentId     = ask.agentId;
    entry.info.sessionId   = ask.sessionId;
    entry.info.interruptId = id;
    entry.info.agentType   = ask.agentType;
    entry.info.sessionTitle = session ? session->title() : std::string{};
    entry.info.node        = ask.node;
    entry.info.handle      = ask.handle;
    entry.info.argJson     = ask.argJson;
    entry.info.createdAtMs = nowMs();
    entry.info.deadlineMs
        = ask.timeout.count() > 0
              ? entry.info.createdAtMs
                    + static_cast<int64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(ask.timeout).count()
                    )
              : 0;
    entry.session = session;
    entry.ui      = std::move(uiJson);
    entry.channel = std::make_shared<Channel>(host_.ioCtx()->get_executor(), 1);

    // 先往源会话展示历史写一条不可点击的等待提示, 再入表并推全量列表:
    // 客户端看到列表条目时对应提示已经存在
    if (session) {
        ViewMessage vm = ViewMessage::makeText(
            ViewMessage::Role::Tip,
            tipText(entry.info.node, entry.info.handle)
        );
        vm.collapsed                   = true;
        vm.tip->interrupt              = ViewMessage::TipInterrupt{};
        vm.tip->interrupt->interruptId = id;
        vm.tip->interrupt->node        = entry.info.node;
        vm.tip->interrupt->handle      = entry.info.handle;
        vm.tip->interrupt->status      = ViewMessage::TipInterruptStatus::Pending;
        vm.id                          = session->appendViewMessage(vm);
        entry.tipMsgId                 = vm.id;
        session->flushViewMessages();
    }
    auto channel = entry.channel;
    entries_.emplace(id, std::move(entry));
    order_.push_back(id);
    publishList();

    // ---- 等应答 ----
    // 取消令牌用 fork 出来的子令牌: 它单独绑到本容器的 io 线程上, 不干扰原令牌
    // 在引擎里已有的绑定
    auto waitOp = std::shared_ptr<neograph::graph::CancelToken>{};
    if (cancelToken) {
        waitOp = cancelToken->fork();
        static_cast<void>(waitOp->bind_executor(host_.ioCtx()->get_executor()));
    }

    // 超时定时器: 到点后把这条中断记为超时并叫醒等待方
    std::shared_ptr<asio::steady_timer> timer;
    if (ask.timeout.count() > 0) {
        timer = std::make_shared<asio::steady_timer>(host_.ioCtx()->get_executor(), ask.timeout);
        timer->async_wait([this, id, channel](const ErrorCode& ec) {
            if (ec) {
                return; // 已收到答案或已停止
            }
            finish(
                id,
                PendingInterruptStatus::Timeout,
                ViewMessage::TipInterruptStatus::Timeout,
                "timed out waiting for an answer"
            );
            if (channel) {
                channel->try_send(ErrorCode{}, Answer{});
            }
        });
    }

    Answer answer;
    bool   gotAnswer = false;
    co_await agentxx::util::catchErrorAsync<bool>(
        [&]() -> asio::awaitable<bool> {
            if (waitOp) {
                answer = co_await channel->async_receive(
                    asio::bind_cancellation_slot(waitOp->slot(), asio::use_awaitable)
                );
            } else {
                answer = co_await channel->async_receive(asio::use_awaitable);
            }
            gotAnswer = true;
            co_return true;
        },
        [&](std::string errmsg) -> asio::awaitable<bool> {
            XX_LOGW(
                "[interrupt] #{} ended before an answer arrived (session={}): {}",
                id,
                ask.sessionId,
                errmsg
            );
            co_return false;
        },
        nullptr,
        waitOp
    );

    if (timer) {
        timer->cancel();
    }
    if (waitOp) {
        waitOp->unbind_executor();
    }

    if (!gotAnswer) {
        if (waitOp && waitOp->is_cancelled()) {
            // 轮次被取消: 这条中断记为已取消
            finish(
                id,
                PendingInterruptStatus::Canceled,
                ViewMessage::TipInterruptStatus::Canceled,
                "canceled with the turn"
            );
            co_return utilxx_base::Json{
                {"__Canceled__", true}
            };
        }
        // 超时或条目已失效 (源会话终止): 结果都在 finish 里写过了
        co_return utilxx_base::Json::array();
    }
    if (!answer.matched) {
        // 条目已失效 (源会话终止): 按中断未处理返回
        co_return utilxx_base::Json::array();
    }
    if (answer.canceled) {
        co_return utilxx_base::Json{
            {"__Canceled__", true}
        };
    }
    co_return utilxx_base::Json{
        {"values", answer.values}
    };
}

bool PendingInterruptCenter::resolve(
    std::string_view        agentId,
    std::string_view        sessionId,
    int64_t                 interruptId,
    utilxx_base::Json       values,
    bool                    canceled,
    PendingInterruptStatus* outStatus
) {
    auto it = entries_.find(interruptId);
    if (it == entries_.end()) {
        if (outStatus) {
            *outStatus = PendingInterruptStatus::Invalid;
        }
        return false;
    }
    Entry entry = it->second;
    // 客户端只发值对象; 非对象按空对象处理
    const auto valuesObj
        = values.is_object() ? std::move(values) : utilxx_base::Json::object();

    std::string resultText;
    if (canceled) {
        resultText = "canceled by user";
    } else {
        const auto ui = middleware::InterruptUi::fromJson(entry.ui);
        resultText    = middleware::interruptResultText(
            ui,
            utilxx_base::Json{{"values", valuesObj}}
        );
    }
    const auto status = canceled ? PendingInterruptStatus::Canceled
                                 : PendingInterruptStatus::Handled;
    finish(
        interruptId,
        status,
        canceled ? ViewMessage::TipInterruptStatus::Canceled
                 : ViewMessage::TipInterruptStatus::Handled,
        resultText
    );
    if (entry.channel) {
        entry.channel->try_send(ErrorCode{}, Answer{valuesObj, canceled, true});
    }
    if (outStatus) {
        *outStatus = status;
    }
    // 中断 id 全局唯一: 地址只用于日志对照 (外部调用可能带不上准确的会话地址)
    if ((!sessionId.empty() && sessionId != entry.info.sessionId)
        || (!agentId.empty() && agentId != entry.info.agentId)) {
        XX_LOGD(
            "[interrupt] #{} answered at a different address (got {}:{} want {}:{})",
            interruptId,
            agentId,
            sessionId,
            entry.info.agentId,
            entry.info.sessionId
        );
    }
    return true;
}

void PendingInterruptCenter::invalidateSession(std::string_view sessionId) {
    std::vector<int64_t> ids;
    for (const auto& [id, entry] : entries_) {
        if (entry.info.sessionId == sessionId) {
            ids.push_back(id);
        }
    }
    for (const auto id : ids) {
        auto it = entries_.find(id);
        if (it == entries_.end()) {
            continue;
        }
        auto channel = it->second.channel;
        finish(
            id,
            PendingInterruptStatus::Invalid,
            ViewMessage::TipInterruptStatus::Invalid,
            "source session ended"
        );
        if (channel) {
            channel->try_send(ErrorCode{}, Answer{});
        }
    }
}

void PendingInterruptCenter::cancelSession(std::string_view sessionId) {
    std::vector<int64_t> ids;
    for (const auto& [id, entry] : entries_) {
        if (entry.info.sessionId == sessionId) {
            ids.push_back(id);
        }
    }
    for (const auto id : ids) {
        auto it = entries_.find(id);
        if (it == entries_.end()) {
            continue;
        }
        auto channel = it->second.channel;
        finish(
            id,
            PendingInterruptStatus::Canceled,
            ViewMessage::TipInterruptStatus::Canceled,
            "canceled with the turn"
        );
        if (channel) {
            channel->try_send(ErrorCode{}, Answer{utilxx_base::Json::object(), true, true});
        }
    }
}

bool PendingInterruptCenter::hasPendingForSession(std::string_view sessionId) const {
    return std::any_of(
        entries_.begin(),
        entries_.end(),
        [&](const auto& item) {
            return item.second.info.sessionId == sessionId;
        }
    );
}

std::vector<WirePendingInterrupt> PendingInterruptCenter::pendingList() const {
    std::vector<WirePendingInterrupt> out;
    out.reserve(entries_.size());
    for (const auto id : order_) {
        auto it = entries_.find(id);
        if (it == entries_.end()) {
            continue;
        }
        WirePendingInterrupt item = it->second.info;
        if (it->second.session) {
            item.sessionTitle = it->second.session->title();
        }
        out.push_back(std::move(item));
    }
    return out;
}

WirePendingInterrupts PendingInterruptCenter::listMessage() const {
    return WirePendingInterrupts{
        .revision = revision_,
        .items    = pendingList(),
    };
}

void PendingInterruptCenter::publishList() {
    ++revision_;
    host_.broadcastToClients(WireMessage{listMessage()});
}

void PendingInterruptCenter::finish(
    int64_t                            interruptId,
    PendingInterruptStatus             status,
    ViewMessage::TipInterruptStatus    tipStatus,
    const std::string&                 resultText
) {
    auto it = entries_.find(interruptId);
    if (it == entries_.end()) {
        return;
    }
    Entry entry = std::move(it->second);
    entries_.erase(it);
    order_.erase(std::remove(order_.begin(), order_.end(), interruptId), order_.end());
    if (entry.session) {
        writeTip(
            entry.session,
            entry.tipMsgId,
            interruptId,
            tipStatus,
            entry.info.node,
            entry.info.handle,
            resultText
        );
    }
    XX_LOGI(
        "[interrupt] #{} finished as {} (session={} node={})",
        interruptId,
        pendingInterruptStatusText(status),
        entry.info.sessionId,
        entry.info.node
    );
    publishList();
}

} // namespace agent
} // namespace agentxx
