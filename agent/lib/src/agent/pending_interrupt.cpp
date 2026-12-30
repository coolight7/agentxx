#include "agentxx/agent/pending_interrupt.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/session_input_sink.h"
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

/// 会话库 meta 键: 待处理中断记录
constexpr std::string_view kMetaPendingInterrupts = "pending_interrupts";

/// 已答复但还没人重新询问的中断结果的键
std::string answerKeyOf(std::string_view sessionId, std::string_view node, std::string_view handle) {
    std::string key;
    key.reserve(sessionId.size() + node.size() + handle.size() + 2);
    key += sessionId;
    key += '\n';
    key += node;
    key += '\n';
    key += handle;
    return key;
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

    // 恢复后用户已先答复了这个会话的中断: 直接取用那个结果
    {
        const auto key = answerKeyOf(ask.sessionId, ask.node, ask.handle);
        auto       it  = storedAnswers_.find(key);
        if (it != storedAnswers_.end()) {
            StoredAnswer answer = std::move(it->second);
            storedAnswers_.erase(it);
            if (answer.canceled) {
                co_return utilxx_base::Json{
                    {"__Canceled__", true}
                };
            }
            co_return utilxx_base::Json{
                {"values", answer.values}
            };
        }
    }

    // ---- 复用重启前留下的待处理条目 (同会话 + 同一节点 + 同一 handle, 还没人问) ----
    int64_t                  id         = 0;
    int64_t                  deadlineMs = 0;
    std::shared_ptr<Channel> channel;
    for (auto& [existingId, existing] : entries_) {
        if (!existing.info.sessionId.empty() && existing.info.sessionId == ask.sessionId
            && existing.info.node == ask.node && existing.info.handle == ask.handle
            && !existing.channel) {
            id            = existingId;
            deadlineMs    = existing.info.deadlineMs;
            existing.channel = std::make_shared<Channel>(host_.ioCtx()->get_executor(), 1);
            if (session) {
                existing.session         = session;
                existing.info.sessionTitle = session->title();
            }
            if (!uiJson.empty()) {
                existing.ui = std::move(uiJson);
            }
            channel = existing.channel;
            break;
        }
    }
    if (id != 0) {
        // 已过期: 直接按超时结束 (不再等)
        if (deadlineMs > 0 && deadlineMs <= nowMs()) {
            finish(
                id,
                PendingInterruptStatus::Timeout,
                ViewMessage::TipInterruptStatus::Timeout,
                "timed out waiting for an answer"
            );
            co_return utilxx_base::Json::array();
        }
        // 条目一直在列表里, 不新建 Tip, 也不再推列表
    } else {
        id = nextId_++;

        Entry entry;
        entry.info.agentId      = ask.agentId;
        entry.info.sessionId    = ask.sessionId;
        entry.info.interruptId  = id;
        entry.info.agentType    = ask.agentType;
        entry.info.sessionTitle = session ? session->title() : std::string{};
        entry.info.node         = ask.node;
        entry.info.handle       = ask.handle;
        entry.info.argJson      = ask.argJson;
        entry.info.createdAtMs  = nowMs();
        entry.info.deadlineMs
            = ask.timeout.count() > 0
                  ? entry.info.createdAtMs
                        + static_cast<int64_t>(
                            std::chrono::duration_cast<std::chrono::milliseconds>(ask.timeout)
                                .count()
                        )
                  : 0;
        deadlineMs    = entry.info.deadlineMs;
        entry.session = session;
        entry.ui      = std::move(uiJson);
        entry.channel = std::make_shared<Channel>(host_.ioCtx()->get_executor(), 1);
        channel       = entry.channel;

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
        entries_.emplace(id, std::move(entry));
        order_.push_back(id);
        publishList();
        // 待处理记录随会话写入会话库: 重启 / 重新加载后还能接着处理
        persistSession(ask.sessionId, session);
    }

    // 超时定时器: 有截止时间就按剩余时长等 (重启恢复后接着原截止时间算)
    armTimeoutTimer(id, deadlineMs);

    // ---- 等应答 ----
    // 取消令牌用 fork 出来的子令牌: 它单独绑到本容器的 io 线程上, 不干扰原令牌
    // 在引擎里已有的绑定
    auto waitOp = std::shared_ptr<neograph::graph::CancelToken>{};
    if (cancelToken) {
        waitOp = cancelToken->fork();
        static_cast<void>(waitOp->bind_executor(host_.ioCtx()->get_executor()));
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
    // 恢复后还没人重新询问 (channel 为空): 先记下结果, 等重新询问时直接取用
    if (!entry.channel) {
        storedAnswers_[answerKeyOf(entry.info.sessionId, entry.info.node, entry.info.handle)]
            = StoredAnswer{valuesObj, canceled};
    }
    finish(
        interruptId,
        status,
        canceled ? ViewMessage::TipInterruptStatus::Canceled
                 : ViewMessage::TipInterruptStatus::Handled,
        resultText
    );
    if (entry.channel) {
        entry.channel->try_send(ErrorCode{}, Answer{valuesObj, canceled, true});
    } else if (entry.session) {
        // 重启恢复出来的条目没有轮次在等: 请会话的驱动者从检查点跑一轮恢复
        if (auto sink = entry.session->inputSink.lock()) {
            if (!sink->submitInterruptResume()) {
                XX_LOGW(
                    "[interrupt] #{} answered, but the session could not start a resume turn "
                    "(session={})",
                    interruptId,
                    entry.info.sessionId
                );
            }
        } else {
            XX_LOGW(
                "[interrupt] #{} answered, but the session has no driver to resume (session={})",
                interruptId,
                entry.info.sessionId
            );
        }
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

void PendingInterruptCenter::armTimeoutTimer(int64_t interruptId, int64_t deadlineMs) {
    auto it = entries_.find(interruptId);
    if (it == entries_.end()) {
        return;
    }
    auto& entry = it->second;
    if (entry.timer) {
        entry.timer->cancel();
        entry.timer.reset();
    }
    if (deadlineMs <= 0) {
        return;
    }
    const int64_t remainingMs = deadlineMs > nowMs() ? deadlineMs - nowMs() : 0;
    auto          timer       = std::make_shared<asio::steady_timer>(
        host_.ioCtx()->get_executor(),
        std::chrono::milliseconds{remainingMs}
    );
    entry.timer = timer;
    timer->async_wait([this, interruptId](const ErrorCode& ec) {
        if (ec) {
            return; // 已收到答案或已结束
        }
        auto waiting = entries_.find(interruptId);
        if (waiting == entries_.end()) {
            return;
        }
        auto channel = waiting->second.channel;
        finish(
            interruptId,
            PendingInterruptStatus::Timeout,
            ViewMessage::TipInterruptStatus::Timeout,
            "timed out waiting for an answer"
        );
        if (channel) {
            channel->try_send(ErrorCode{}, Answer{});
        }
    });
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
    if (entry.timer) {
        entry.timer->cancel();
        entry.timer.reset();
    }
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
    // 待处理记录写回会话库 (去掉已结束的这一条)
    persistSession(entry.info.sessionId, entry.session);
}

void PendingInterruptCenter::persistSession(
    std::string_view                sessionId,
    const std::shared_ptr<Session>& session
) {
    if (!session || sessionId.empty()) {
        return;
    }
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto id : order_) {
        auto it = entries_.find(id);
        if (it == entries_.end()) {
            continue;
        }
        const auto& e = it->second;
        if (e.info.sessionId != sessionId) {
            continue;
        }
        arr.push_back(utilxx_base::Json{
            {"interruptId", e.info.interruptId},
            {"agentId", e.info.agentId        },
            {"sessionId", e.info.sessionId    },
            {"agentType", e.info.agentType    },
            {"node", e.info.node              },
            {"handle", e.info.handle          },
            {"argJson", e.info.argJson        },
            {"createdAtMs", e.info.createdAtMs},
            {"deadlineMs", e.info.deadlineMs  },
            {"tipMsgId", e.tipMsgId           },
        });
    }
    // 空数组时删掉该键 (setMetaText 空值删除)
    session->setMetaText(kMetaPendingInterrupts, arr.empty() ? std::string{} : arr.dump());
}

void PendingInterruptCenter::restoreSession(const std::shared_ptr<Session>& session) {
    if (!session) {
        return;
    }
    const std::string raw = session->metaText(kMetaPendingInterrupts);
    if (raw.empty()) {
        return;
    }
    utilxx_base::Json arr;
    utilxx_base::catchError<bool>(
        [&]() -> bool {
            arr = utilxx_base::Json::parse(raw);
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGW("[interrupt] pending records parse failed: {}", errmsg);
            return false;
        }
    );
    if (!arr.is_array()) {
        return;
    }
    bool                 added = false;
    std::vector<int64_t> expiredIds;
    for (const auto& item : arr) {
        if (!item.is_object()) {
            continue;
        }
        const int64_t id = item.value("interruptId", int64_t{0});
        if (id <= 0 || entries_.contains(id)) {
            continue;
        }
        Entry entry;
        entry.info.agentId      = item.value("agentId", std::string{});
        entry.info.sessionId    = item.value("sessionId", std::string{});
        entry.info.interruptId  = id;
        entry.info.agentType    = item.value("agentType", std::string{});
        entry.info.sessionTitle = session->title();
        entry.info.node         = item.value("node", std::string{});
        entry.info.handle       = item.value("handle", std::string{});
        entry.info.argJson      = item.value("argJson", std::string{});
        entry.info.createdAtMs  = item.value("createdAtMs", int64_t{0});
        entry.info.deadlineMs   = item.value("deadlineMs", int64_t{0});
        entry.tipMsgId          = item.value("tipMsgId", std::string{});
        entry.session           = session;
        // ui 描述从参数里取回 (结果文本要用); 解析失败时留空
        utilxx_base::catchError<bool>(
            [&]() -> bool {
                const auto arg = middleware::InterruptHandleArg::fromJson(
                    utilxx_base::Json::parse(entry.info.argJson)
                );
                if (arg.has_value() && !arg->ui.empty()) {
                    entry.ui = arg->ui.toJson();
                }
                return true;
            },
            [&](std::string) -> bool {
                return false;
            }
        );
        // channel 为空: 等对应轮次重新询问时接上 (或用户先答复时记入 storedAnswers_)
        nextId_ = std::max(nextId_, id + 1);
        const int64_t deadlineMs = entry.info.deadlineMs;
        entries_.emplace(id, std::move(entry));
        order_.push_back(id);
        added = true;
        if (deadlineMs > 0) {
            if (deadlineMs <= nowMs()) {
                expiredIds.push_back(id);
            } else {
                armTimeoutTimer(id, deadlineMs);
            }
        }
    }
    if (added) {
        XX_LOGI(
            "[interrupt] restored {} pending interrupt(s) for session `{}`",
            order_.size(),
            session->title()
        );
        publishList();
    }
    // 已经过了原截止时间的恢复条目: 直接按超时结束
    for (const auto id : expiredIds) {
        finish(
            id,
            PendingInterruptStatus::Timeout,
            ViewMessage::TipInterruptStatus::Timeout,
            "timed out waiting for an answer"
        );
    }
}

} // namespace agent
} // namespace agentxx
