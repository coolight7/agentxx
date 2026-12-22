#pragma once

#include "agentxx/agent/io/connection_table.h"
#include "agentxx/agent/io/focus_table.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "utilxx_base/json.h"
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {

class AgentIOTransportBase;

/// 出站分发与会话事件观察者
///
/// - 定向发送 (应答 / host tool 调用 / 广播值) 与按关注集合、按全部连接推送
/// - 会话级推送会先通知已登记的观察者 (控制面事件流用), 再发给关注该会话的连接
/// - 只做分发, 不保存连接状态 (见 [ConnectionTable] / [FocusTable])
class SessionEventFanout {
public:

    /// 会话事件的观察者: 每条会话级推送都会调用一次 (控制面事件流用)
    /// - 在端点 io 线程上调用; 参数为会话地址与被推送的消息
    using SessionEventObserver = std::function<void(
        const std::string& agentId,
        const std::string& sessionId,
        const WireMessage& msg
    )>;

    SessionEventFanout(ConnectionTable& connections, FocusTable& focuses) :
        connections_(connections),
        focuses_(focuses) {}

    /// 注册会话事件观察者, 返回编号 (0 = 失败)
    size_t addObserver(SessionEventObserver observer);

    /// 注销会话事件观察者
    void removeObserver(size_t id);

    /// 定向发送 (应答只回发起连接)
    /// - 返回 false = 连接不可用或发送队列满 / 已关闭
    bool sendToConnection(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        WireMessage                                  msg
    );

    /// 统一应答 (ok=true)
    void replyOk(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        uint64_t                                     reqId,
        utilxx_base::Json                            data = {}
    );

    /// 统一应答 (ok=false)
    /// - `data` 非空时随失败应答一起回 (如输入被拒时的结构化原因)
    void replyFail(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        uint64_t                                     reqId,
        std::string_view                             reason,
        std::string                                  error = {},
        utilxx_base::Json                            data  = {}
    );

    /// 会话级推送: 先通知观察者, 再只发给关注该会话的连接
    /// - 返回 false = 至少一条连接未受理
    bool publishSession(const std::string& agentId, const std::string& sessionId, WireMessage msg);

    /// 发给全部已握手的存活连接
    /// - 返回 false = 至少一条连接未受理
    bool publishAll(WireMessage msg);

private:

    ConnectionTable& connections_;
    FocusTable&      focuses_;
    std::map<size_t, SessionEventObserver> observers_;
    size_t                                 nextObserverId_ = 1;
};

} // namespace agent
} // namespace agentxx
