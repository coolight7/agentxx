/// 会话、输入、中断、权限、根清单命令
///
/// 命令直接调用 host 端点与会话运行时的服务方法, 不编 Wire 请求消息; 输入受理、
/// 本轮结束与压缩结束都直接等会话运行时上的等待登记。
#include "command_handlers.h"
#include "command_util.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/base/access_policy.h"
#include "agentxx/base/media_attachment.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/control/identity.h"
#include "fmt/format.h"
#include <algorithm>

namespace agentxx {
namespace control {

using detail::argBool;
using detail::argInt;
using detail::argString;
using detail::failureOf;

namespace {

constexpr int64_t kInputWaitTimeoutMs = 0; // 0 = 不限 (由服务端行为决定)

} // namespace

// ---------------------------------------------------------------------------
// session.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlCommands::cmdSessionList(CommandCall& call) {
    auto endpoint = hostEndpoint();
    if (!endpoint) {
        co_return CommandOutcome::failure(CommandError::NotReady, "host 端点未就绪");
    }
    const auto agentId = effectiveAgentId(call);
    auto       ep      = endpoint->findAgentEndpoint(agentId);
    if (!ep) {
        co_return CommandOutcome::failure(
            CommandError::SessionNotFound,
            fmt::format("agent '{}' is not mounted", agentId)
        );
    }
    const auto limit
        = static_cast<uint32_t>(std::max<int64_t>(0, argInt(call.args, "limit", 50)));
    const auto beforeMs = argInt(call.args, "beforeMs", 0);
    auto       result
        = co_await ep->listSessions(std::string{}, beforeMs, std::string{}, limit);
    if (!result.ok) {
        co_return failureOf(result, "会话列表请求失败");
    }
    const auto       list     = agent::io::replyDataSessionListFromJson(result.data);
    utilxx_base::Json sessions = utilxx_base::Json::array();
    const auto       current  = effectiveSessionId(call);
    for (const auto& info : list.sessions) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["id"]           = info.sessionId;
        item["title"]        = info.title;
        item["lastActiveMs"] = info.lastActiveMs;
        item["current"]      = info.sessionId == current;
        sessions.push_back(std::move(item));
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["sessions"]       = std::move(sessions);
    data["totalCount"]     = list.totalCount;
    data["hasMore"]        = list.hasMore;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdSessionCurrent(CommandCall& call) {
    utilxx_base::Json data = utilxx_base::Json::object();
    data["id"]             = effectiveSessionId(call);
    data["agentId"]        = effectiveAgentId(call);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdSessionNew(CommandCall& call) {
    // 只生成会话 id 并记为默认会话; 第一次 `input.send` 才会写入会话库
    const auto        id   = "sess-" + generateHexToken(8);
    plane_.setDefaultSessionId(id);
    utilxx_base::Json data = utilxx_base::Json::object();
    data["id"]             = id;
    if (auto title = argString(call.args, "title"); !title.empty()) {
        data["title"] = title;
    }
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdSessionSelect(CommandCall& call) {
    const auto id = argString(call.args, "id");
    if (id.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少会话 id", "id");
    }
    // 只改"控制面的默认会话": 会话运行时在第一次用到它时由 host 端点创建
    plane_.setDefaultSessionId(id);
    utilxx_base::Json data = utilxx_base::Json::object();
    data["id"]             = id;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdSessionRename(CommandCall& call) {
    const auto title = argString(call.args, "title");
    if (title.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少标题", "title");
    }
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    auto result = target->agentEndpoint->renameSession(target->sessionId, title);
    if (!result.ok) {
        co_return failureOf(result, "重命名失败");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlCommands::cmdSessionCompact(CommandCall& call) {
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    // 压缩是异步长任务: 等它真的结束才回结果
    auto result = co_await target->session->compactContext();
    if (!result.ok) {
        co_return failureOf(result, "压缩失败");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlCommands::cmdSessionContext(CommandCall& call) {
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const auto tail = static_cast<uint32_t>(std::max<int64_t>(0, argInt(call.args, "limit", 0)));
    utilxx_base::Json data = utilxx_base::Json::object();
    data["session"]        = target->sessionId;
    data["messages"]       = target->session->contextMessages(tail);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdSessionStats(CommandCall& call) {
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const auto stats = target->session->contextStatsSnapshot();
    utilxx_base::Json data = utilxx_base::Json::object();
    data["session"]        = target->sessionId;
    if (!stats.has_value()) {
        data["available"] = false;
        co_return CommandOutcome::success(std::move(data));
    }
    data["available"]          = true;
    data["contextTokens"]      = stats->contextTokens;
    data["maxContextTokens"]   = stats->maxContextTokens;
    data["tps"]                = stats->tps;
    data["promptTokens"]       = stats->promptTokens;
    data["completionTokens"]   = stats->completionTokens;
    data["totalTokens"]        = stats->totalTokens;
    data["cachedPromptTokens"] = stats->cachedPromptTokens;
    utilxx_base::Json asyncWorks = utilxx_base::Json::array();
    for (const auto& work : target->session->asyncWorksSnapshot()) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["id"]        = work.id;
        item["name"]      = work.name;
        item["state"]     = work.state;
        item["elapsedMs"] = work.elapsedMs;
        asyncWorks.push_back(std::move(item));
    }
    data["asyncWorks"] = std::move(asyncWorks);
    co_return CommandOutcome::success(std::move(data));
}

// ---------------------------------------------------------------------------
// input.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlCommands::cmdInputSend(CommandCall& call) {
    const auto text = argString(call.args, "text");

    // 附件: 深链接 `agentxx://open/?path=…` 只带附件不带正文, 所以这里先收附件再判空
    std::vector<agent::MediaAttachment> attachments;
    if (auto it = call.args.is_object() ? call.args.find(std::string{"attachments"})
                                        : call.args.end();
        it != call.args.end() && it->is_array()) {
        for (const auto& item : *it) {
            if (item.is_string()) {
                // 简写: 字符串当文件路径
                agent::MediaAttachment attachment;
                attachment.pathOrUrl = item.get<std::string>();
                attachments.push_back(std::move(attachment));
                continue;
            }
            if (item.is_object()) {
                attachments.push_back(agent::MediaAttachment::fromJson(item));
            }
        }
    }
    if (text.empty() && attachments.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少要发送的内容", "text");
    }
    // 还没有选会话时 (刚启动的 `server`) 建一个: 命令行里 `cli send` 不该先要求 session.new
    auto target = resolveOrCreateSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const bool wait = argBool(call.args, "wait", true);

    const auto turnStartMs = nowUnixMs();
    const auto model       = argString(call.args, "model");
    const auto delivery    = argString(call.args, "delivery");
    auto result = co_await target->session->submitUserInput(
        text,
        model,
        delivery,
        std::move(attachments)
    );
    const auto ack = agent::io::replyDataUserInputFromJson(result.data);
    if (!result.ok || ack.status == agent::InputStatus::Rejected) {
        // 被拒绝时: 结构化原因在 data.reason, 说明文字在 detail (没有时退回应答的说明)
        const std::string detail = !ack.detail.empty()
                                       ? ack.detail
                                       : (!result.error.empty() ? result.error
                                                                : std::string{"输入被拒绝"});
        co_return CommandOutcome::failure(
            ack.reason.empty() ? std::string{CommandError::TurnBusy} : ack.reason,
            detail
        );
    }

    utilxx_base::Json data = utilxx_base::Json::object();
    data["session"]        = target->sessionId;
    data["ack"]            = ack.status;
    data["delivery"]       = ack.delivery;
    data["itemId"]         = ack.itemId;
    if (!wait) {
        co_return CommandOutcome::success(std::move(data));
    }

    auto turn = co_await target->session->waitTurnResult(turnStartMs, kInputWaitTimeoutMs);
    if (!turn.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "等待本轮结束超时");
    }
    data["turn"] = utilxx_base::Json::object();
    data["turn"]["hasError"]    = turn->hasError;
    data["turn"]["interrupted"] = turn->interrupted;
    data["turn"]["durationMs"]  = turn->durationMs;
    data["turn"]["error"]       = turn->errorMessage;
    // 最后一条助手消息: 从展示历史尾部读, 不在控制面重新拼增量文本
    data["message"] = target->session->lastAssistantText();
    if (turn->hasError) {
        auto outcome = CommandOutcome::failure(
            CommandError::Internal,
            turn->errorMessage.empty() ? std::string{"本轮出错"} : turn->errorMessage
        );
        outcome.data = std::move(data);
        co_return outcome;
    }
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdInputCancel(CommandCall& call) {
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    target->session->cancelTurn();
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlCommands::cmdInputQueueList(CommandCall& call) {
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const auto snapshot = target->session->queueUpdateSnapshot();
    utilxx_base::Json items = utilxx_base::Json::array();
    for (const auto& item : snapshot.items) {
        utilxx_base::Json row = utilxx_base::Json::object();
        row["id"]          = item.id;
        row["text"]        = item.text;
        row["model"]       = item.model;
        row["delivery"]    = item.delivery;
        row["createdAtMs"] = item.createdAtMs;
        row["attachments"] = item.attachments.size();
        items.push_back(std::move(row));
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["session"]        = target->sessionId;
    data["state"]          = snapshot.state;
    data["items"]          = std::move(items);
    data["available"]      = true;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdInputQueueClear(CommandCall& call) {
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    target->session->clearMessageQueue();
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlCommands::cmdInputQueueRemove(CommandCall& call) {
    const auto itemId = argString(call.args, "itemId");
    if (itemId.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少条目 id", "itemId");
    }
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    if (!target->session->removeQueueItem(itemId)) {
        co_return failureOf(
            agent::ServiceResult::failure(
                agent::WireReplyReason::ItemNotFound,
                fmt::format("queue item '{}' not found", itemId)
            ),
            "删除排队项失败"
        );
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlCommands::cmdInputQueueRunNext(CommandCall& call) {
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    target->session->interruptAndRunNext();
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

// ---------------------------------------------------------------------------
// permission.* / interrupt.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlCommands::cmdPermissionGetState(CommandCall& call) {
    auto endpoint = resolveAgentEndpoint(call);
    if (!endpoint) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    // 没有权限中间件的根按 `ask` 回
    const bool        available = endpoint->hasPermissionMiddleware();
    utilxx_base::Json data      = utilxx_base::Json::object();
    data["accessPolicy"] = available
                               ? endpoint->permissionStateSnapshot().accessPolicy
                               : std::string{"ask"};
    data["available"]    = available;
    // 带 sessionId 时一并给出该会话自己的覆盖与有效策略
    if (const auto sessionId = argString(call.args, "sessionId"); !sessionId.empty()) {
        data["sessionId"] = sessionId;
        auto own          = available ? endpoint->sessionAccessPolicy(sessionId) : std::nullopt;
        data["sessionAccessPolicy"]
            = own.has_value() ? std::string{agentxx::base::accessPolicyText(*own)}
                              : std::string{"inherit"};
        data["effectiveAccessPolicy"]
            = std::string{agentxx::base::accessPolicyText(endpoint->effectiveAccessPolicy(sessionId))};
    }
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdPermissionSetAccessPolicy(CommandCall& call) {
    auto target = resolveSessionIfAny(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const auto accessPolicy = argString(call.args, "accessPolicy");
    const auto sessionId    = argString(call.args, "sessionId");
    auto       result       = target->agentEndpoint->setAccessPolicy(accessPolicy, sessionId);
    if (!result.ok) {
        co_return failureOf(result, "设置授权策略失败");
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["accessPolicy"]   = result.data.value("accessPolicy", std::string{"ask"});
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdInterruptList(CommandCall& call) {
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    auto endpoint = target->agentEndpoint ? target->agentEndpoint->endpoint() : nullptr;
    auto host     = endpoint ? endpoint->host() : nullptr;
    if (!host) {
        co_return CommandOutcome::failure(CommandError::NotReady, "host 未就绪");
    }
    utilxx_base::Json items = utilxx_base::Json::array();
    for (const auto& pending : host->interrupts().pendingList()) {
        if (pending.sessionId != target->sessionId) {
            continue;
        }
        utilxx_base::Json item = utilxx_base::Json::object();
        item["id"]             = pending.interruptId;
        item["session"]        = target->sessionId;
        item["node"]           = pending.node;
        item["handle"]         = pending.handle;
        item["deadlineMs"]     = pending.deadlineMs;
        items.push_back(std::move(item));
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["interrupts"]     = std::move(items);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlCommands::cmdInterruptRespond(CommandCall& call) {
    const int64_t id = argInt(call.args, "id", 0);
    if (id == 0) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少中断 id", "id");
    }
    auto target = resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    auto endpoint = target->agentEndpoint ? target->agentEndpoint->endpoint() : nullptr;
    auto host     = endpoint ? endpoint->host() : nullptr;
    if (!host) {
        co_return CommandOutcome::failure(CommandError::NotReady, "host 未就绪");
    }
    auto result = call.args.is_object() ? call.args.find("result") : call.args.end();
    utilxx_base::Json values = utilxx_base::Json::object();
    if (call.args.is_object() && result != call.args.end()) {
        values = *result;
    }
    const bool canceled = call.args.is_object() && call.args.value("canceled", false);
    if (!host->interrupts().resolve(
            target->agentEndpoint->agentId(),
            target->sessionId,
            id,
            std::move(values),
            canceled
        )) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "这条询问已经结束", "id");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

// ---------------------------------------------------------------------------
// agent.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlCommands::cmdAgentList(CommandCall& call) {
    auto endpoint = hostEndpoint();
    if (!endpoint) {
        co_return CommandOutcome::failure(CommandError::NotReady, "host 端点未就绪");
    }
    utilxx_base::Json agents = utilxx_base::Json::array();
    for (const auto& info : endpoint->agentInfos()) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["agentId"]        = info.agentId;
        item["name"]           = info.name;
        item["owner"]          = info.owner;
        item["primary"]        = info.primary;
        agents.push_back(std::move(item));
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["agents"]         = std::move(agents);
    data["default"]        = effectiveAgentId(call);
    co_return CommandOutcome::success(std::move(data));
}

} // namespace control
} // namespace agentxx
