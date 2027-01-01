#include "agentxx/agent/io/agent_host_tool_bridge.h"

#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/context.h"
#include "agentxx/plugin/tool_registry.h"
#include "agentxx/tools/host_tool.h"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <stdexcept>
#include <tuple>

namespace agentxx {
namespace agent {

void AgentHostToolBridge::addTools(
    const std::shared_ptr<AgentIOTransportBase>& /*transport*/,
    const std::vector<std::string>&              /*names*/
) {
    // 工具名表由 HostEndpoint 的每连接状态维护
}

void AgentHostToolBridge::removeTools(const std::shared_ptr<AgentIOTransportBase>& /*transport*/) {
    // 连接断开: HostEndpoint 负责把该连接注册的工具从工具表注销
}

void AgentHostToolBridge::handleRegister(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireHostToolRegister&                  req,
    uint64_t                                     requestId
) {
    auto ep = owner_.endpoint();
    if (!ep) {
        return;
    }
    WireDataHostToolRegister data;
    auto                     a = owner_.agent();
    if (!a || !a->agentContext || !a->agentContext->toolRegistry) {
        XX_LOGW("[host_tool] agent toolRegistry not ready for host tool register");
        ep->replyFail(
            sender,
            requestId,
            WireReplyReason::InvalidState,
            "agent tool registry is not ready"
        );
        return;
    }
    auto  toolRegistry   = a->agentContext->toolRegistry;
    auto& registeredNames = ep->hostToolsOf(sender, owner_.agentId());
    for (const auto& toolInfo : req.tools) {
        if (toolInfo.name.empty()) {
            continue;
        }
        if (std::find(registeredNames.begin(), registeredNames.end(), toolInfo.name)
            != registeredNames.end()) {
            // 同名重复注册: 覆盖即可 (工具表按名替换)
        }
        std::weak_ptr<AgentEndpoint> weakSelf = owner_.weak_from_this();
        auto                         tool     = std::make_shared<agentxx::tools::HostTool>(
            toolInfo,
            a->agentContext,
            [weakSelf](
                std::string_view         name,
                const utilxx_base::Json& args,
                uint32_t                 timeoutSec
            ) -> asio::awaitable<std::string> {
                auto sp = weakSelf.lock();
                if (!sp) {
                    throw std::runtime_error("agent endpoint is gone");
                }
                co_return co_await sp->callHostToolAsync(name, args, timeoutSec);
            }
        );
        if (!toolRegistry->registerTool(toolInfo.name, std::move(tool))) {
            data.failed.push_back({toolInfo.name, "tool registration failed"});
            continue;
        }
        if (std::find(registeredNames.begin(), registeredNames.end(), toolInfo.name)
            == registeredNames.end()) {
            registeredNames.push_back(toolInfo.name);
        }
        data.registered.push_back(toolInfo.name);
    }
    ep->replyOk(sender, requestId, io::replyDataHostToolRegisterToJson(data));
}

void AgentHostToolBridge::handleUnregister(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireHostToolUnregister&                req,
    uint64_t                                     requestId
) {
    auto ep = owner_.endpoint();
    if (!ep) {
        return;
    }
    WireDataHostToolUnregister data;
    auto                       a = owner_.agent();
    if (!a || !a->agentContext || !a->agentContext->toolRegistry) {
        ep->replyFail(
            sender,
            requestId,
            WireReplyReason::InvalidState,
            "agent tool registry is not ready"
        );
        return;
    }
    auto toolRegistry = a->agentContext->toolRegistry;
    if (auto* names = ep->findHostTools(sender, owner_.agentId())) {
        for (const auto& name : req.names) {
            auto pos = std::find(names->begin(), names->end(), name);
            if (pos == names->end()) {
                continue;
            }
            names->erase(pos);
            toolRegistry->unregisterTool(name);
            data.removed.push_back(name);
        }
    }
    ep->replyOk(sender, requestId, io::replyDataHostToolUnregisterToJson(data));
}

void AgentHostToolBridge::handleReply(
    const std::shared_ptr<AgentIOTransportBase>& /*sender*/,
    const WireReply&                             reply
) {
    auto it = pendingCalls_.find(static_cast<int64_t>(reply.requestId));
    if (it == pendingCalls_.end()) {
        return;
    }
    if (it->second.ch) {
        it->second.ch->try_send(utilxx_base::AsioErrorCode{}, reply);
    }
}

void AgentHostToolBridge::failAll(std::string_view error) {
    // 还没应答的 host tool 调用一并失败掉
    for (auto& [id, pending] : pendingCalls_) {
        if (pending.ch) {
            WireReply failed;
            failed.requestId  = static_cast<uint64_t>(id);
            failed.ok     = false;
            failed.reason = std::string{WireReplyReason::InvalidState};
            failed.error  = std::string{error};
            pending.ch->try_send(utilxx_base::AsioErrorCode{}, std::move(failed));
        }
    }
    pendingCalls_.clear();
}

asio::awaitable<std::string> AgentHostToolBridge::callAsync(
    std::string_view         name,
    const utilxx_base::Json& args,
    uint32_t                 timeoutSec
) {
    // 调用期间保住本端点: 对端连接可能先断开, 协程收尾还要清挂起项
    auto self = owner_.shared_from_this();
    auto ep   = owner_.endpoint();
    if (!ep) {
        throw std::runtime_error("host endpoint is not available");
    }
    auto target = ep->findHostToolTransport(owner_.agentId(), name);
    if (!target) {
        throw std::runtime_error(
            fmt::format("no client registered host tool: {}", std::string{name})
        );
    }

    const int64_t callId          = ep->allocateHostToolCallId();
    auto          ch              = std::make_shared<HostToolRespChannel>(ep->executor(), 1);
    pendingCalls_[callId]         = PendingCall{ch, std::string{name}};
    // 调用号在端点范围内唯一: 回话按它定位到发起根, 不会再转给所有根
    ep->registerHostToolPending(callId, owner_.agentId());

    WireHostToolCall call;
    call.requestId      = static_cast<uint64_t>(callId);
    call.agentId    = owner_.agentId();
    call.name       = std::string{name};
    call.argsJson   = args.is_string() ? args.get<std::string>() : args.dump();
    call.timeoutSec = timeoutSec;
    ep->sendOnConnection(target, WireMessage{std::move(call)});

    std::shared_ptr<asio::steady_timer> timer;
    if (timeoutSec > 0) {
        timer = std::make_shared<asio::steady_timer>(
            ep->executor(),
            std::chrono::seconds(timeoutSec)
        );
        timer->async_wait([ch, callId](const utilxx_base::AsioErrorCode& ec) {
            if (!ec) {
                WireReply timeoutRes;
                timeoutRes.requestId  = static_cast<uint64_t>(callId);
                timeoutRes.ok     = false;
                timeoutRes.reason = std::string{WireReplyReason::ToolFailed};
                timeoutRes.error  = "host tool execution timed out";
                ch->try_send(utilxx_base::AsioErrorCode{}, std::move(timeoutRes));
            }
        });
    }

    // 收尾时清掉本根挂起项与端点侧的路由登记 (正常返回、超时、取消都会执行)
    struct ScopeGuard {
        std::function<void()> fn;
        ~ScopeGuard() {
            if (fn) {
                fn();
            }
        }
    };
    AgentHostToolBridge* bridge = this;
    ScopeGuard           guard{[bridge, self, callId, ep, timer]() {
        bridge->pendingCalls_.erase(callId);
        ep->unregisterHostToolPending(callId);
        if (timer) {
            timer->cancel();
        }
    }};

    utilxx_base::AsioErrorCode ec;
    WireReply                  res;
    std::tie(ec, res) = co_await ch->async_receive(asio::as_tuple(asio::use_awaitable));
    if (ec) {
        throw std::runtime_error("host tool response channel closed");
    }
    if (!res.ok) {
        throw std::runtime_error(
            res.error.empty() ? "host tool returned error" : res.error
        );
    }
    // 结果原样回给工具调用方 (任意 JSON 文本)
    co_return res.data.is_null() ? std::string{} : res.data.dump();
}

} // namespace agent
} // namespace agentxx
