#pragma once

#include "agentxx/event/hub.h"

#include <memory>
#include <string>

namespace agentxx {

namespace agent {
class AgentContext;
} // namespace agent

namespace events {

/// 生成"把一次事件投递交给指定会话"的目标回调
/// - `ctx`: 登记方 (agent) 的上下文; 回调只捕获弱引用, 上下文销毁后返回 `no-context`
/// - `sessionId`: 目标会话 id (同上下文模式的父子会话可能同名, 用各自上下文区分)
/// - 返回的 [EventTarget::groupKey] 已填为 `session:<sessionId>`（见 [sessionGroupKey]）：
///   watch 未显式给 [EventWaitSpec::groupKey] 时自动采用，agent 关停共用 hub 时据此取消
/// - 插件可另用 `plugin:<插件名>:<子分组>` 作为自己的分组标签
///
/// 回调里是原 `EventHub::deliver` 的会话侧规则: 关停判断、找会话、跨线程重投、
/// `next-step` / `inject` / `next-turn` 投递方式、`dropIfBusy`、待注入队列与积压上限、
/// 无驱动端时按 `AgentConfig::eventAllowHeadlessTurn` 起轮; 同时记会话指标。
/// 返回的结局交事件中心写统计。
EventTarget makeSessionEventTarget(
    std::weak_ptr<agentxx::agent::AgentContext> ctx,
    std::string                                 sessionId
);

} // namespace events

} // namespace agentxx
