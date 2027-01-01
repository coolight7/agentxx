#pragma once

#include "agentxx/event/event_host.h"
#include "asio/awaitable.hpp"
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace agentxx {
namespace protocol {
class A2aClient;
} // namespace protocol

namespace agent {

/// 跨 agent 消息路由 (挂在 [AgentHost] 上, 应答 `agent.message` 请求)
///
/// 两个去向:
/// - 本地 mailbox (扩展点: 持久会话 agent 挂接);
/// - 远程 agent (A2A 桥接): 经 A2A 协议 SendMessage + GetTask 轮询转发并等待终态。
/// 本地与远程 agent 在消息面完全同构 (统一从一条 `agent.message` 请求进来)。
class HostMessaging {
public:
    /// 一个本地 agent 的消息信箱
    using Mailbox
        = std::function<asio::awaitable<events::RespHostMessage>(const events::RequestHostMessage&)>;

    /// 按 `req.toAgentId` 路由一条跨 agent 消息
    /// - 目标 agent 需注册 mailbox 或注册为远程 agent (A2A 桥接);
    ///   否则返回明确的 not-implemented 错误
    asio::awaitable<events::RespHostMessage> sendMessage(events::RequestHostMessage req) const;

    /// 注册 agent 消息信箱 (扩展点: 持久会话 agent / 远程 A2A 桥接挂接)
    void setMailbox(std::string_view agentId, Mailbox mailbox);

    /// 注册远程 agent (A2A 桥接): sendMessage 目标不在本地 mailbox 时,
    /// 经 A2A 协议 (SendMessage + GetTask 轮询) 转发并等待终态
    /// - 本地 agent 与远程 agent 在消息面完全同构 (agent.message 统一路由)
    void registerRemoteAgent(
        std::string_view                              agentId,
        std::shared_ptr<agentxx::protocol::A2aClient> client
    );

    /// 注销远程 agent
    void unregisterRemoteAgent(std::string_view agentId);

private:
    /// 经 A2A 协议向远程 agent 发送消息并等待终态 (轮询 GetTask)
    asio::awaitable<events::RespHostMessage> sendViaA2a(
        std::shared_ptr<agentxx::protocol::A2aClient> client,
        const events::RequestHostMessage&                 req
    ) const;

    std::map<std::string, Mailbox, std::less<>> mailboxes_;
    /// 远程 agent (A2A 桥接): agentId -> A2A 客户端
    std::map<std::string, std::shared_ptr<agentxx::protocol::A2aClient>, std::less<>> remoteAgents_;
};

} // namespace agent
} // namespace agentxx
