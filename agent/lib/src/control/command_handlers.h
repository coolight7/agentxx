/// 内置命令的实现
///
/// 每条命令只做业务: 解析参数 → 直接调用 host 端点的根 / 会话服务方法 → 整理 JSON。
/// 不建连接、不编 Wire 请求消息; 需要等结果的操作直接等会话运行时上的等待登记
/// (输入受理、本轮结束、压缩结束)。
#pragma once

#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/control/command.h"
#include "asio/awaitable.hpp"
#include "utilxx_base/json.h"
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace control {

class ControlPlane;

/// 内置命令的实现
class ControlCommands {
public:

    explicit ControlCommands(ControlPlane& plane);

    // ---------- app.* ----------
    asio::awaitable<CommandOutcome> cmdAppPing(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAppInfo(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAppCommands(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAppStop(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAppLog(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAppPlugins(CommandCall& call);

    // ---------- session.* / input.* / interrupt.* / permission.* ----------
    asio::awaitable<CommandOutcome> cmdSessionList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionCurrent(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionNew(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionSelect(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionRename(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionCompact(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionContext(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionStats(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputSend(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputCancel(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputQueueList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputQueueClear(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputQueueRemove(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputQueueRunNext(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdPermissionGetState(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdPermissionSetAccessPolicy(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInterruptList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInterruptRespond(CommandCall& call);

    // ---------- agent.* ----------
    asio::awaitable<CommandOutcome> cmdAgentList(CommandCall& call);

    // ---------- model.* ----------
    asio::awaitable<CommandOutcome> cmdModelList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdModelSelect(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdModelAdd(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdModelRemove(CommandCall& call);

    // ---------- tool.* / async.* / event.* ----------
    asio::awaitable<CommandOutcome> cmdToolList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdToolCall(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAsyncList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAsyncCancel(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdEventRead(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdEventPublish(CommandCall& call);

    // ---------- lan.* ----------
    asio::awaitable<CommandOutcome> cmdLanDevices(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanStatus(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanSend(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanInfo(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanHelp(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanTokenList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanTokenIssue(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanTokenRevoke(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanPeersAdd(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanPeersRemove(CommandCall& call);

private:

    /// 一条命令落到哪个根的哪个会话运行时
    struct SessionTarget {
        std::string                                 agentId;
        std::string                                 sessionId;
        std::shared_ptr<agent::AgentEndpoint>       agentEndpoint;
        std::shared_ptr<agent::SessionRuntime>      session;
    };

    /// host 端点 (容器或端点还没建好时为空)
    std::shared_ptr<agent::HostEndpoint> hostEndpoint() const;

    /// 生效的根 id: 命令里指定的, 否则 host 端点里 primary 的那个根 (默认 `root`)
    std::string effectiveAgentId(const CommandCall& call) const;

    /// 生效的会话 id: 命令里指定的, 否则控制面的默认会话
    std::string effectiveSessionId(const CommandCall& call) const;

    /// 命令指向的根端点 (容器未就绪或根没挂载时为空)
    std::shared_ptr<agent::AgentEndpoint> resolveAgentEndpoint(const CommandCall& call) const;

    /// 必须已有会话: 没有生效的会话 id, 或根端点 / 会话运行时建不出来时为空
    std::optional<SessionTarget> resolveSession(const CommandCall& call) const;

    /// 有就用: 根端点必须存在; 选中了会话就带出会话运行时, 没选会话时会话字段为空
    std::optional<SessionTarget> resolveSessionIfAny(const CommandCall& call) const;

    /// 取会话; 还没有选中会话时新建 id 并记为默认会话 (`input.send` 首次输入用)
    std::optional<SessionTarget> resolveOrCreateSession(const CommandCall& call) const;

    ControlPlane& plane_;
};

} // namespace control
} // namespace agentxx
