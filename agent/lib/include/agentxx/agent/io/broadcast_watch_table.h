#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {

class AgentIOTransportBase;
class HostEndpoint;
struct WireBroadcastWatch;

/// 一条连接的进程级广播订阅状态
struct BroadcastWatchState {
    std::map<std::string, uint64_t, std::less<>> tokens;
    std::set<std::string, std::less<>>           pending;
};

/// 进程级广播订阅: 处理 broadcast_watch、声明到达后补订阅、断线退订
///
/// 每条连接的订阅状态按连接分开保存; 订阅回调投递回端点 io 线程后发
/// [WireBroadcastValue]。端点只负责调用本对象的入口。
class BroadcastWatchTable {
public:

    explicit BroadcastWatchTable(HostEndpoint& host) : host_(host) {}

    /// 处理一条连接的 broadcast_watch 请求 (订阅/退订并应答)
    void handleWatch(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const WireBroadcastWatch&                    req
    );

    /// 某个广播频道刚被声明: 为等待它的连接补上订阅并推当前值
    void handleDeclared(std::string_view id);

    /// 连接断开: 退订并清掉该连接的订阅状态
    void dropConnection(const std::shared_ptr<AgentIOTransportBase>& transport);

private:

    BroadcastWatchState& stateOf(const std::shared_ptr<AgentIOTransportBase>& transport);
    void                 sendValue(
                        const std::shared_ptr<AgentIOTransportBase>& transport,
                        const std::string&                           id,
                        std::string_view                             payload
                    );

    HostEndpoint& host_;
    std::map<std::shared_ptr<AgentIOTransportBase>, BroadcastWatchState, std::owner_less<>>
        watches_;
};

} // namespace agent
} // namespace agentxx
