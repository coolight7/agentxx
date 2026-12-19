#pragma once

#include "utilxx_base/json.h"
#include <map>
#include <mutex>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {

class AgentContext;

/// 会话存储占用登记 (进程一份, 挂在 [AgentHost] 上)
///
/// 会话以 (存储根, sessionId) 定位, 这里有两张独占表:
/// - **存储根独占** (按 agentId): 同一份磁盘会话只能由一个 agent 写;
/// - **会话独占** (按 (存储根, sessionId)): 同一份磁盘会话只能有一个驱动者。
///
/// 进程内的会话写租约是可重入的, 重复登记不会报错, 只会静默串数据。因此开始
/// 使用之前先在这里登记: 有冲突就拒绝, 早失败而不是等写库时才发现。
///
/// 占用表挂在进程唯一的 AgentHost 上 (不能按插件实例建): 不同插件实例之间同样要
/// 互斥; 会话表会被任意线程读写, 需要锁。
class SessionClaims {
public:
    // =====================================================================
    // 会话存储根占用 (同一份磁盘会话只能由一个 agent 写)
    // =====================================================================

    /// 登记一个 agent 对规范化会话存储根独占
    /// - 路径先规范化 (绝对路径 + 消解符号链接; Windows 统一小写) 再比较;
    /// - agent 没有会话存储 (子代理默认) 或路径为空: 直接通过 (不占用);
    /// - 同一存储根已属于别的 agent: 记 ERROR 并返回 false (调用方应拒绝该 agent)
    bool claimStoreRoot(AgentContext& ctx, std::string_view agentId);

    /// 释放某个 agent 的会话存储根占用 (agent 关闭时)
    void releaseStoreRoot(std::string_view agentId);

    /// 已被占用的会话存储根 (规范化路径 -> agentId; 诊断用)
    utilxx_base::Json storeOwnersJson() const;

    // =====================================================================
    // 会话占用 (同一份磁盘会话只能有一个驱动者)
    // =====================================================================

    /// 占用一个会话, 成功返回 true
    /// - `owner` 只用于日志/诊断 (写清是哪个调用方占的)
    /// - 同一个 owner 重复占同一会话视为成功 (幂等)
    /// - 任意线程可调用 (内部加锁)
    bool claim(std::string_view storeRoot, std::string_view sessionId, std::string_view owner);

    /// 释放一个会话
    /// - 只有占用者本人能释放 (不一致时拒绝并记警告)
    void release(std::string_view storeRoot, std::string_view sessionId, std::string_view owner);

    /// 当前被占用的会话 (规范化 `存储根|sessionId` -> owner; 诊断用)
    utilxx_base::Json occupancyJson() const;

private:
    /// 已占用的会话存储根 (规范化路径 -> agentId)
    std::map<std::string, std::string, std::less<>> storeRoots_;
    /// 已占用的会话 (规范化 `存储根|sessionId` -> owner; 跨插件实例, 需锁)
    mutable std::mutex                                  sessionMutex_;
    std::map<std::string, std::string, std::less<>>      sessionOccupancy_;
};

} // namespace agent
} // namespace agentxx
