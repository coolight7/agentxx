#include "agentxx/agent/async_work_view.h"

namespace agentxx {
namespace agent {

utilxx_base::Json asyncWorkEntryToJson(const AsyncWorkEntry& e, int64_t steadyNowMs) {
    utilxx_base::Json out = utilxx_base::Json{
        {"asyncId",          e.asyncId         },
        {"kind",             toString(e.kind)  },
        {"name",             e.name            },
        {"state",            toString(e.state) },
        {"queueKey",         e.queueKey        },
        {"creatorAgentId",   e.creatorAgentId  },
        {"creatorSessionId", e.creatorSessionId},
        {"owner",            e.owner           },
        {"agentId",          e.agentId         },
        {"model",            e.model           },
        {"createdAtMs",      e.createdAtMs     },
        {"startedAtMs",      e.startedAtMs     },
        {"finishedAtMs",     e.finishedAtMs    },
        {"hasError",         e.hasError        },
        {"canceled",         e.canceled        },
        {"delivered",        e.delivered       },
        {"resultPreview",    e.resultPreview   },
        {"resultBytes",      e.resultBytes     },
        // 中断策略属于提交快照, 诊断/测试用它确认"从配置解析到了什么"
        {"interruptPolicy",
         toString(e.internal.spec.interruptPolicy.value_or(AsyncInterruptPolicy::Bubble))},
    };
    if (!e.error.empty()) {
        out["error"] = e.error;
    }
    // 起跑延时与两个超时: `delayMs`/`xxTimeoutMs` 是提交时的原值,
    // `delayRemainingMs` 是此刻还剩多少延时
    if (e.delayMs > 0) {
        out["delayMs"] = e.delayMs;
    }
    if (e.queueTimeoutMs > 0) {
        out["queueTimeoutMs"] = e.queueTimeoutMs;
    }
    if (e.runTimeoutMs > 0) {
        out["runTimeoutMs"] = e.runTimeoutMs;
    }
    if (e.state == AsyncWorkState::Queued && e.internal.delayUntilSteadyMs > 0) {
        out["delayRemainingMs"]
            = e.internal.delayUntilSteadyMs > steadyNowMs
                  ? e.internal.delayUntilSteadyMs - steadyNowMs
                  : 0;
    }
    if (e.state == AsyncWorkState::Queued && e.internal.queueDeadlineSteadyMs != 0) {
        out["queueRemainingMs"]
            = e.internal.queueDeadlineSteadyMs > steadyNowMs
                  ? e.internal.queueDeadlineSteadyMs - steadyNowMs
                  : 0;
    }
    // 结果正文就在任务项里 (正文只有一份来源), 复制交给调用方
    // - 超长正文由工具层的压缩统一处理 (工具声明了 autoSummaryOutput 时
    //   写入接收会话的存储)
    if (!e.resultText.empty()) {
        out["result"] = e.resultText;
    }
    return out;
}

utilxx_base::Json asyncWorkListEntryToJson(
    const AsyncWorkEntry& e,
    int64_t               queueAhead,
    int64_t               steadyNowMs
) {
    utilxx_base::Json item = utilxx_base::Json{
        {"asyncId",      e.asyncId         },
        {"kind",         toString(e.kind)  },
        {"name",         e.name            },
        {"state",        toString(e.state) },
        {"owner",        e.owner           },
        {"startedAtMs",  e.startedAtMs     },
        {"finishedAtMs", e.finishedAtMs    },
        {"hasError",     e.hasError        },
        {"canceled",     e.canceled        },
    };
    if (e.state == AsyncWorkState::Queued) {
        // 排队位置: 同一队列里在它前面的条数 (给模型看"还要等几个")
        item["queueAhead"] = queueAhead;
        if (e.delayMs > 0) {
            item["delayMs"] = e.delayMs;
        }
        if (e.internal.delayUntilSteadyMs > 0) {
            item["delayRemainingMs"]
                = e.internal.delayUntilSteadyMs > steadyNowMs
                      ? e.internal.delayUntilSteadyMs - steadyNowMs
                      : 0;
        }
        if (e.internal.queueDeadlineSteadyMs != 0) {
            item["queueRemainingMs"]
                = e.internal.queueDeadlineSteadyMs > steadyNowMs
                      ? e.internal.queueDeadlineSteadyMs - steadyNowMs
                      : 0;
        }
    }
    return item;
}

} // namespace agent
} // namespace agentxx
