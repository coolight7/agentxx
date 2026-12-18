#pragma once

#include "agentxx/agent/context.h"
#include "agentxx/agent/io/agent_io_transport.h"
#include <algorithm>
#include <memory>
#include <string_view>

namespace agentxx {
namespace agent {
namespace io {

/// 会话上下文统计 → 线消息 `context_stats` (唯一生成点)
///
/// 服务端把会话的上下文占用与累计用量下发给客户端时都经这里生成, 避免多处各写
/// 一份字段拷贝 (新增统计字段时只改这一处)。
///
/// 会话标题与后台任务清单不在这里: 它们是各自独立的消息 (`session_title` /
/// `async_works`), 由会话运行时按变化推送。
///
/// 生成速度**不能**只由流式期间的定时推送携带: 界面按"收到什么显示什么"覆盖,
/// 夹在中间的其它推送 (工具结果、压缩完成、改名) 若报 0, 状态栏的速度就会闪一下。
/// 因此速度以会话统计里的值为准, 每次推送都带上。
///
/// - `args`:
///     - [stats] 会话持有的统计 (Session::contextStats; 必须非空)
///
/// - `return` 可直接发往对端的线消息 (地址字段留空, 由发送方填)
inline WireContextStats toWireContextStats(const ContextStats& stats) {
    WireContextStats out;
    out.contextTokens    = static_cast<uint64_t>(stats.contextTokens);
    out.maxContextTokens = static_cast<uint64_t>(stats.maxContextTokens);
    out.tps              = stats.tps;
    // 累计用量按非负值下发 (统计本身只增, 负数只可能来自脏数据)
    out.promptTokens = static_cast<uint64_t>(std::max<int64_t>(0, stats.usage.promptTokens));
    out.completionTokens
        = static_cast<uint64_t>(std::max<int64_t>(0, stats.usage.completionTokens));
    out.totalTokens = static_cast<uint64_t>(std::max<int64_t>(0, stats.usage.totalTokens));
    out.cachedPromptTokens
        = static_cast<uint64_t>(std::max<int64_t>(0, stats.usage.cachedPromptTokens));
    return out;
}

/// 会话上下文统计 → 线消息 (服务端所有推送点的统一入口)
///
/// - `args`:
///     - [stats] 会话持有的统计 (Session::contextStats; 必须非空)
///
/// - `return` 可直接发往对端的线消息 (地址由发送方补)
inline WireContextStats makeWireContextStats(
    const std::shared_ptr<AgentContext>& /*ctx*/,
    std::string_view /*sessionId*/,
    const ContextStats& stats
) {
    return toWireContextStats(stats);
}

/// 会话后台任务清单 (`async_works` 推送的条目)
///
/// 条目挑选顺序: 运行 → 排队 → 完成 (完成按结束时间倒序), 上限 10 条
/// (界面只关心正在发生什么, 完成态只是附带信息)。无容器或无会话 id 时返回空。
///
/// - `args`:
///     - [ctx]       会话所属的 agent 上下文 (可为空)
///     - [sessionId] 会话 id (空 = 不查任务表)
std::vector<WireAsyncWorkItem>
    makeWireAsyncWorks(const std::shared_ptr<AgentContext>& ctx, std::string_view sessionId);

} // namespace io
} // namespace agent
} // namespace agentxx
