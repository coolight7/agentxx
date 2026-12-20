#pragma once

#include "agentxx/middlewares/middleware_handle.h"
#include <memory>
#include <vector>

namespace agentxx {
namespace agent {
class AgentContext;
} // namespace agent
namespace middleware {

/// 取本 agent 当前注册的中间件 handle 快照 (按注册顺序)
///
/// - 节点包装 (WrapHandleBaseNode) 只用这个入口: 不用知道 handle 列表挂在
///   AgentContext 的哪个成员上, 也不用 include 中间件与上下文的完整头文件
/// - 上下文为空 (agent 已释放) 或还没挂中间件时返回空表
/// - 返回一份 shared_ptr 快照: 调用期间插件被禁用 / 卸载把 handle 从列表里摘掉,
///   本轮已拿到的 handle 仍然有效 (与 start / baseRun / end 三段配对一致)
std::vector<std::shared_ptr<BaseMiddlewareHandleInterface>>
    snapshotMiddlewareHandles(const std::weak_ptr<agentxx::agent::AgentContext>& agentContext);

} // namespace middleware
} // namespace agentxx
