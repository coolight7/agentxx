#pragma once

#include "agentxx/agent/async_work.h"
#include "utilxx_base/json.h"
#include <cstdint>

namespace agentxx {
namespace agent {

/// 单条任务的 JSON 视图 (工具层 / 界面查询用; 不读写任务表)
/// - [steadyNowMs] 当前单调时钟毫秒数, 用于算剩余延时与排队时间
utilxx_base::Json asyncWorkEntryToJson(const AsyncWorkEntry& e, int64_t steadyNowMs);

/// 任务清单里一项的 JSON 视图
/// - [queueAhead] 同一队列里排在该任务前面的条数 (不排队时为 0)
utilxx_base::Json asyncWorkListEntryToJson(
    const AsyncWorkEntry& e,
    int64_t               queueAhead,
    int64_t               steadyNowMs
);

} // namespace agent
} // namespace agentxx
