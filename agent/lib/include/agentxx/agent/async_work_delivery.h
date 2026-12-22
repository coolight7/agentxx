#pragma once

#include "agentxx/agent/async_work.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace agentxx {
namespace agent {

class AgentContext;

/// 后台任务收尾后的结果去向: 叫醒等待方 / 写进创建者会话 / 只发广播事件
/// - 不碰任务表, 不加管理器锁: 所需信息由收尾方在锁内取好
struct AsyncWorkDeliveryInput {
    std::string entryId;
    AsyncWorkKind kind = AsyncWorkKind::Agent;
    std::string name;
    std::string sessionId;
    std::string eventName;
    std::string notifyDelivery;
    bool        hasError = false;
    bool        canceled = false;
    std::string error;
    std::string content;
    int64_t     startedAtMs  = 0;
    int64_t     finishedAtMs = 0;
    size_t      resultBytes  = 0;
    /// 调用方已接管结果 (工具侧主动取消): 不投递给会话
    bool resultClaimed = false;
    std::shared_ptr<AgentContext>              creator;
    std::vector<std::weak_ptr<AsyncResultTicket>> waiters;
};

/// 一次投递的结果统计 (日志与任务表标记用)
struct AsyncWorkDeliveryResult {
    size_t      woken              = 0; ///< 被叫醒的等待方条数
    bool        delivered          = false; ///< 结果事件是否已发布到事件中心
    bool        deliveredToSession = false; ///< 结果是否已写进创建者会话
    std::string deliveryReason;             ///< 未写进会话的原因
};

/// 按"叫醒等待方 / 写创建者会话 / 发结果事件"的先后投递一次任务结果
/// - 有等待方醒来, 或结果已被调用方接管 (`resultClaimed`) 时不再写会话
/// - 结果事件 (值事件 + 结束事件) 发布到创建者上下文的事件中心;
///   创建者没有事件中心时只保留任务表里的正文
AsyncWorkDeliveryResult deliverAsyncWorkResult(AsyncWorkDeliveryInput input);

} // namespace agent
} // namespace agentxx
