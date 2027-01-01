#pragma once

#include "agentxx/agent/io/wire_protocol.h"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

class AgentEndpoint;
class AgentIOTransportBase;

/// 一个根的 host tool 调用
///
/// - 客户端注册的工具名表由连接表保存; 调用时选一条注册了该工具且存活的连接,
///   用端点统一分配的调用号发 `host_tool_call`, 等对端 `WireReply`
/// - 调用号在端点范围内唯一 (多个根共用), 回话按调用号只转给发起根
/// - 挂起项在正常返回、超时、取消与端点关闭时都会清理
class AgentHostToolBridge {
public:

    explicit AgentHostToolBridge(AgentEndpoint& owner) : owner_(owner) {}

    /// 向本根的一个客户端执行一次 host tool 调用
    asio::awaitable<std::string> callAsync(
        std::string_view         name,
        const utilxx_base::Json& args,
        uint32_t                 timeoutSec
    );

    /// 处理客户端对 `host_tool_call` 的应答
    void handleReply(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireReply&                             reply
    );

    /// 端点关闭: 失败全部还没应答的调用
    void failAll(std::string_view error);

    /// 一条连接注册/注销的 host tool 名字变化时同步本根工具表
    void addTools(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::vector<std::string>&              names
    );
    void removeTools(const std::shared_ptr<AgentIOTransportBase>& transport);

    /// agent 级请求: `host_tool_register` / `host_tool_unregister`
    void handleRegister(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireHostToolRegister&                  req,
        uint64_t                                     requestId
    );
    void handleUnregister(
        const std::shared_ptr<AgentIOTransportBase>& sender,
        const WireHostToolUnregister&                req,
        uint64_t                                     requestId
    );

private:

    using HostToolRespChannel
        = asio::experimental::concurrent_channel<void(utilxx_base::AsioErrorCode, WireReply)>;
    struct PendingCall {
        std::shared_ptr<HostToolRespChannel> ch;
        std::string                          name;
    };

    AgentEndpoint&                 owner_;
    std::map<int64_t, PendingCall> pendingCalls_;
};

} // namespace agent
} // namespace agentxx
