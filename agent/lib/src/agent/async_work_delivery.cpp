#include "agentxx/agent/async_work_delivery.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/session_event_target.h"
#include "agentxx/event/hub.h"
#include "agentxx/event/naming.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <utility>

namespace agentxx {
namespace agent {

namespace {

/// 结果事件名 (单一事件名, 靠值里的 `asyncId` 区分是哪一条任务)
constexpr std::string_view kAsyncDoneEvent = agentxx::events::naming::kAgentAsyncDoneEvent;

/// 结果事件与任务表的归属标记 (`plugin.` 之外的自有标记, 只用于日志/诊断)
constexpr std::string_view kAsyncOwner = agentxx::events::naming::kAgentAsyncNotifyOwner;

} // namespace

AsyncWorkDeliveryResult deliverAsyncWorkResult(AsyncWorkDeliveryInput input) {
    AsyncWorkDeliveryResult out;

    // ---- 叫醒等终态的调用 ----
    // 它们醒来后自己读任务表 (正文只有一份来源); 有人接了正文时本次不再自动投递。
    // 排队中取消/超时的任务同样叫醒: 否则等待方只能挂到自己的超时
    for (auto& weak : input.waiters) {
        if (auto ticket = weak.lock()) {
            ticket->ready.store(true, std::memory_order_release);
            ticket->wake->signal();
            ++out.woken;
        }
    }

    // ---- 结果事件: 纯广播 (插件 / 外部订阅者) ----
    // 正文就放在事件值里 (工具结果已按工具自己的声明裁剪过)
    // - 监视该事件的会话/插件拿到的是同一份文本; 事件层不裁剪也不转存, 投递进会话后
    //   由输入队列按 `userInputSummaryLength` 处理; 事件记录本身受
    //   `EventHub::Config::maxRetainedBytes` 限制
    const std::string evName
        = input.eventName.empty() ? std::string{kAsyncDoneEvent} : input.eventName;
    auto value = utilxx_base::Json{
        {"asyncId",          input.entryId     },
        {"kind",             toString(input.kind)},
        {"name",             input.name        },
        {"resultBytes",      input.resultBytes },
        {"hasError",         input.hasError    },
        {"canceled",         input.canceled    },
        {"errorMessage",     input.error       },
        {"creatorSessionId", input.sessionId   },
        {"startedAtMs",      input.startedAtMs },
        {"finishedAtMs",     input.finishedAtMs},
    };
    value["content"] = input.content;

    // ---- 结果回到创建者会话 (`notify_delivery`) ----
    // 没有等待方时直接交给会话端点: 文本与旧的事件输入同一形态
    // (`[Event] ... / [Info] ... / [Content] ...`), 界面与协议零改动
    if (out.woken == 0 && !input.resultClaimed && !input.notifyDelivery.empty()
        && input.creator && input.creator->eventHub) {
        agentxx::events::EventWait synthetic;
        synthetic.spec.event = evName;
        synthetic.spec.mode  = "first";
        synthetic.spec.ref   = std::string{input.entryId};
        // 这里不是事件等待 (直接投递): `[Info]` 的 wait 行给 `-`, 不再编一个不存在的 id
        synthetic.waitId = "-";
        // 投递用全文: 事件层不裁剪, 进场后由会话输入队列按阈值转存
        const std::vector<utilxx_base::Json> values{value};
        const auto contentText = input.creator->eventHub->contentText(evName, values);
        agentxx::events::EventDelivery delivery;
        delivery.groupKey      = agentxx::events::sessionGroupKey(input.sessionId);
        delivery.text          = agentxx::events::renderEventText(synthetic, "value", contentText);
        delivery.source        = std::string{agentxx::agent::kInputSourceEventPrefix} + evName;
        delivery.delivery      = input.notifyDelivery;
        delivery.eventName     = evName;
        delivery.ref           = std::string{input.entryId};
        // 已跑完的事必须进上下文: 会话停在暂停态也要解除
        delivery.unpausePaused = true;
        auto target = agentxx::events::makeSessionEventTarget(input.creator, input.sessionId);
        const auto outcome
            = target.deliver ? target.deliver(delivery) : agentxx::events::EventDeliveryOutcome{};
        out.deliveryReason     = outcome.reason;
        out.deliveredToSession = outcome.result == agentxx::events::DeliverResult::Queued
                                 || outcome.result == agentxx::events::DeliverResult::Deferred;
        if (outcome.result == agentxx::events::DeliverResult::Dropped) {
            XX_LOGW("[event_hub] event input dropped: {}", outcome.reason);
        }
    }

    if (input.creator && input.creator->eventHub) {
        input.creator->eventHub->postValue(evName, std::move(value), kAsyncOwner);
        input.creator->eventHub->postEnd(
            evName,
            utilxx_base::Json{
                {"asyncId",  input.entryId       },
                {"ok",       !input.hasError && !input.canceled},
                {"hasError", input.hasError      },
                {"canceled", input.canceled      },
            },
            kAsyncOwner
        );
        out.delivered = true;
    }

    return out;
}

} // namespace agent
} // namespace agentxx
