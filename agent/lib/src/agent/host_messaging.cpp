#include "agentxx/agent/host_messaging.h"

#include "agentxx/protocol/a2a_client.h"
#include "asio/as_tuple.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx_base/container_util.h"
#include <chrono>

namespace agentxx {
namespace agent {

asio::awaitable<events::RespHostMessage> HostMessaging::sendMessage(events::RequestHostMessage req
) const {
    // 本地 mailbox 路由 (扩展点: 持久会话 agent 挂接)
    auto it = mailboxes_.find(req.toAgentId);
    if (it != mailboxes_.end()) {
        co_return co_await it->second(req);
    }
    // 远程 agent 路由 (A2A 桥接): 本地与远程 agent 在消息面完全同构
    auto rit = remoteAgents_.find(req.toAgentId);
    if (rit != remoteAgents_.end()) {
        co_return co_await sendViaA2a(rit->second, req);
    }
    co_return events::RespHostMessage{
        .hasError     = true,
        .errorMessage = fmt::format(
            "Agent `{}` has no mailbox and is not registered as a remote agent: "
            "passive message injection requires a persistent agent session",
            req.toAgentId
        ),
    };
}

void HostMessaging::registerRemoteAgent(
    std::string_view                              agentId,
    std::shared_ptr<agentxx::protocol::A2aClient> client
) {
    if (client) {
        utilxx_base::insertOrAssignHeterogeneous(remoteAgents_, agentId, std::move(client));
    } else {
        utilxx_base::eraseHeterogeneous(remoteAgents_, agentId); // 异构删除免拷贝
    }
}

void HostMessaging::unregisterRemoteAgent(std::string_view agentId) {
    utilxx_base::eraseHeterogeneous(remoteAgents_, agentId);
}

asio::awaitable<events::RespHostMessage> HostMessaging::sendViaA2a(
    std::shared_ptr<agentxx::protocol::A2aClient> client,
    const events::RequestHostMessage&                 req
) const {
    // 1) SendMessage → 服务端创建 task
    auto sendResult = co_await client->sendMessage(req.message);
    if (!sendResult.has_value()) {
        co_return events::RespHostMessage{
            .hasError     = true,
            .errorMessage = fmt::format("A2A SendMessage failed: {}", sendResult.error()),
        };
    }
    auto taskId = agentxx::protocol::A2aClient::extractTaskId(sendResult.value());
    if (taskId.empty()) {
        co_return events::RespHostMessage{
            .hasError     = true,
            .errorMessage = "A2A SendMessage returned no task id",
        };
    }

    // 2) 轮询 GetTask 至终态 (500ms 间隔; 总超时 60s; 取消令牌同步生效)
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < deadline) {
        if (req.cancelToken && req.cancelToken->is_cancelled()) {
            co_return events::RespHostMessage{
                .hasError     = true,
                .errorMessage = fmt::format("A2A message to task `{}` Canceled", taskId),
            };
        }
        auto taskResult = co_await client->getTask(taskId);
        if (!taskResult.has_value()) {
            co_return events::RespHostMessage{
                .hasError     = true,
                .errorMessage = fmt::format("A2A GetTask failed: {}", taskResult.error()),
            };
        }
        const auto& task  = taskResult.value();
        auto        state = agentxx::protocol::A2aClient::extractTaskState(task);
        if (state == "TASK_STATE_COMPLETED") {
            co_return events::RespHostMessage{
                .content = agentxx::protocol::A2aClient::extractArtifactText(task),
            };
        }
        if (state == "TASK_STATE_FAILED" || state == "TASK_STATE_CANCELED"
            || state == "TASK_STATE_REJECTED") {
            co_return events::RespHostMessage{
                .hasError     = true,
                .errorMessage = fmt::format("A2A task `{}` ended with state {}", taskId, state),
            };
        }
        // 等待轮询间隔 (io 线程协作式挂起, 不阻塞事件循环)
        asio::steady_timer timer(co_await asio::this_coro::executor);
        timer.expires_after(std::chrono::milliseconds(500));
        co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
    }

    co_return events::RespHostMessage{
        .hasError     = true,
        .errorMessage = fmt::format("A2A task `{}` timed out after 60s", taskId),
    };
}

void HostMessaging::setMailbox(std::string_view agentId, Mailbox mailbox) {
    if (mailbox) {
        utilxx_base::insertOrAssignHeterogeneous(mailboxes_, agentId, std::move(mailbox));
    } else {
        utilxx_base::eraseHeterogeneous(mailboxes_, agentId); // 异构删除免拷贝
    }
}

} // namespace agent
} // namespace agentxx
