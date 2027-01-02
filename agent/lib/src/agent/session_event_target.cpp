#include "agentxx/agent/session_event_target.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/session_input_sink.h"
#include "agentxx/event/naming.h"
#include "agentxx/util/observability.h"
#include "asio/post.hpp"
#include <atomic>
#include <chrono>
#include <memory>
#include <string_view>
#include <utility>

namespace agentxx {
namespace events {

namespace {

/// 系统时间毫秒 (待注入输入的创建时间展示用)
int64_t systemNowMs() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch()
    )
                                    .count());
}

/// 是否是后台任务结果事件 (`agentxx.protect.event.async.*`)
/// - 这类值由框架自己产出 (工具输出 / 子代理回答), 投递时按"已完成的事"处理:
///   会话空闲时即使停在暂停态 (上一轮失败/取消留下的) 也要把它放进上下文
bool isAsyncResultEvent(std::string_view eventName) {
    return eventName.starts_with(naming::kProtectAsyncPrefix);
}

} // namespace

namespace {

EventTarget makeSessionEventTargetImpl(
    std::weak_ptr<agentxx::agent::AgentContext> ctx,
    std::string                                 sessionId,
    std::shared_ptr<std::atomic<int>>           retryCount
) {
    EventTarget target;
    // 主程序 agent 的等待分组约定: 关停借用共享事件中心时按它取消自己会话的等待
    target.groupKey = sessionGroupKey(sessionId);
    target.deliver = [ctx, sessionId = std::move(sessionId), retryCount](
                         const EventDelivery& d
                     ) -> EventDeliveryOutcome {
        auto context = ctx.lock();
        if (!context) {
            return EventDeliveryOutcome{DeliverResult::Dropped, "no-context"};
        }
        auto dropOut = [&context](std::string_view reason) -> EventDeliveryOutcome {
            if (context->metrics) {
                context->metrics->noteEventDropped();
            }
            return EventDeliveryOutcome{DeliverResult::Dropped, std::string{reason}};
        };
        auto okOut = [&context](DeliverResult result) -> EventDeliveryOutcome {
            if (result == DeliverResult::Queued && context->metrics) {
                context->metrics->noteEventDelivered();
            }
            return EventDeliveryOutcome{result, {}};
        };
        if (context->eventHub && context->eventHub->closed()) {
            return dropOut("closed");
        }
        if (context->isShuttingDown()) {
            return dropOut("shutting-down");
        }
        auto session = context->sessions ? context->sessions->get(sessionId) : nullptr;
        if (!session) {
            // 不自动新建会话: 乱发事件不应凭空造出会话
            XX_LOGW(
                "[event_hub] event `{}` input dropped: session `{}` not found",
                d.eventName,
                sessionId
            );
            return dropOut("no-session");
        }
        if (!session->isIoThread()) {
            // 防御: 正常路径都在 io 线程投递; 不在时 post 回所属 agent 的线程再投
            asio::any_io_executor ex;
            if (auto host = context->host.lock(); host && host->ioCtx()) {
                ex = host->ioCtx()->get_executor();
            } else if (context->bus) {
                ex = context->bus->executor();
            }
            if (ex) {
                // 最多重试两次: 投递到的执行器可能不是会话绑定的那条线程,
                // 一直自投递会形成无限循环 (每次都会重新排队)
                if (retryCount->fetch_add(1, std::memory_order_acq_rel) < 2) {
                    std::weak_ptr<agentxx::agent::AgentContext> weakCtx = ctx;
                    asio::post(
                        ex,
                        [weakCtx, sessionIdCopy = sessionId, d, retryCount]() {
                            auto retry = makeSessionEventTargetImpl(
                                weakCtx,
                                sessionIdCopy,
                                retryCount
                            );
                            if (retry.deliver) {
                                (void)retry.deliver(d);
                            }
                        }
                    );
                    return okOut(DeliverResult::Queued);
                }
            }
            return dropOut("wrong-thread");
        }
        if (d.delivery == "none") {
            // 只留在事件中心, 供 status/list 查
            return EventDeliveryOutcome{DeliverResult::Deferred, "delivery-none"};
        }

        auto sink      = session->inputSink.lock();
        const bool busy = sink && sink->turnActive();

        // 每会话积压上限: 读本 agent 的事件中心配置 (没有事件中心时用默认 64)
        const size_t backlogLimit = context->eventHub
                                        ? context->eventHub->config().deliveryBacklogPerSession
                                        : size_t{64};

        auto enqueuePending = [&](std::string_view mode) {
            if (session->pendingInputCount("event:") >= backlogLimit) {
                return false;
            }
            agentxx::agent::MessageQueueItem input;
            input.text        = d.text;
            input.source      = d.source.empty()
                                    ? (std::string{agentxx::agent::kInputSourceEventPrefix}
                                       + d.eventName)
                                    : d.source;
            input.delivery    = std::string{mode};
            input.createdAtMs = systemNowMs();
            session->enqueuePendingInput(std::move(input));
            return true;
        };

        const bool nextTurn = (d.delivery == agentxx::agent::InputDelivery::NextTurn);

        if (d.dropIfBusy && busy) {
            return dropOut("busy");
        }

        if (!busy) {
            // 空闲: 有驱动端就开新一轮 (没有"下一次 modelcall"可言), 否则写待注入输入等
            if (sink) {
                // 后台任务结果 (`agentxx.protect.event.async.*`) 是"已经跑完的事"的产物, 必须进
                // 上下文: 会话若因上一轮失败/取消停在暂停态, 也要解除暂停把它跑起来,
                // 否则它只能躺在队列里等到用户下次发消息 (那时才被顺带取走)
                const bool unpause = d.unpausePaused || isAsyncResultEvent(d.eventName);
                if (sink->submitTurnInput(d.text, d.source, unpause)) {
                    return okOut(DeliverResult::Queued);
                }
                return dropOut("sink-rejected");
            }
            const bool allowHeadless
                = context->agentConfig && context->agentConfig->eventAllowHeadlessTurn;
            if (allowHeadless && context->eventHeadlessTurn) {
                // 无驱动端自起一轮: 来源标记一并下去, 展示历史与有驱动端时一致
                context->eventHeadlessTurn(
                    sessionId,
                    d.text,
                    d.source.empty()
                        ? (std::string{agentxx::agent::kInputSourceEventPrefix} + d.eventName)
                        : d.source
                );
                return okOut(DeliverResult::Queued);
            }
            if (enqueuePending(agentxx::agent::InputDelivery::NextStep)) {
                return EventDeliveryOutcome{DeliverResult::Deferred, "no-driver"};
            }
            return dropOut("backlog");
        }

        // 轮次在跑
        if (nextTurn) {
            // 排队等这一轮跑完
            if (sink && sink->submitTurnInput(d.text, d.source, d.unpausePaused)) {
                return okOut(DeliverResult::Queued);
            }
            if (enqueuePending(agentxx::agent::InputDelivery::NextStep)) {
                return okOut(DeliverResult::Queued);
            }
            return dropOut("backlog");
        }
        // next-step 在下一次 modelcall 前插入上下文; inject 只进下一次请求
        const auto mode = d.delivery == agentxx::agent::InputDelivery::Inject
                              ? agentxx::agent::InputDelivery::Inject
                              : agentxx::agent::InputDelivery::NextStep;
        if (enqueuePending(mode)) {
            return okOut(DeliverResult::Queued);
        }
        return dropOut("backlog");
    };
    target.onWaitTimeout = [ctx]() {
        if (auto context = ctx.lock(); context && context->metrics) {
            context->metrics->noteEventWaitTimeout();
        }
    };
    return target;
}

} // namespace

EventTarget makeSessionEventTarget(std::weak_ptr<agentxx::agent::AgentContext> ctx, std::string sessionId) {
    return makeSessionEventTargetImpl(
        std::move(ctx),
        std::move(sessionId),
        std::make_shared<std::atomic<int>>(0)
    );
}

} // namespace events
} // namespace agentxx
