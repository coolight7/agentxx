/// 会话、输入、中断、权限、界面命令
///
/// 这些命令都经控制面连接 ([ControlClientAgentIO]) 落到 host 端点上的会话运行时,
/// 不复制业务判断: 参数封装、等结果、整理结构, 仅此而已。
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/media_attachment.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/control/identity.h"
#include "agentxx/util/exception.h"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include <chrono>

namespace agentxx {
namespace control {

namespace {

/// 命令里的可选字符串参数
std::string argString(const utilxx_base::Json& args, std::string_view key) {
    auto it = args.is_object() ? args.find(std::string{key}) : args.end();
    if (it == args.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

int64_t argInt(const utilxx_base::Json& args, std::string_view key, int64_t fallback = 0) {
    auto it = args.is_object() ? args.find(std::string{key}) : args.end();
    if (it == args.end() || !it->is_number()) {
        return fallback;
    }
    return it->get<int64_t>();
}

bool argBool(const utilxx_base::Json& args, std::string_view key, bool fallback = false) {
    auto it = args.is_object() ? args.find(std::string{key}) : args.end();
    if (it == args.end() || !it->is_boolean()) {
        return fallback;
    }
    return it->get<bool>();
}

constexpr int64_t kInputWaitTimeoutMs = 0; // 0 = 不限 (由服务端行为决定)

/// 应答里的失败原因 -> 命令错误码 (机器可读的那一列)
std::string commandErrorOf(const agent::WireReply& reply) {
    if (reply.reason == agent::WireReplyReason::InvalidArgs) {
        return std::string{CommandError::InvalidArgs};
    }
    if (reply.reason == agent::WireReplyReason::AgentNotFound) {
        return std::string{CommandError::SessionNotFound};
    }
    if (reply.reason == agent::WireReplyReason::Unsupported) {
        return std::string{CommandError::Unsupported};
    }
    if (reply.reason == agent::WireReplyReason::InvalidState) {
        return std::string{CommandError::NotReady};
    }
    return std::string{CommandError::Internal};
}

/// 应答里给人看的说明 (没有 error 时退回 reason)
std::string replyErrorText(const agent::WireReply& reply, std::string_view fallback) {
    if (!reply.error.empty()) {
        return reply.error;
    }
    if (!reply.reason.empty()) {
        return reply.reason;
    }
    return std::string{fallback};
}

/// 把失败应答变成命令失败
CommandOutcome replyFailure(const agent::WireReply& reply, std::string_view fallback) {
    return CommandOutcome::failure(commandErrorOf(reply), replyErrorText(reply, fallback));
}

/// 等这一轮结束
/// - `afterStartMs`: 只认开始时间不早于该时刻的结果 (命令发出前那一轮的不算)
/// - 轮询间隔 100 毫秒, 实现简单且不影响其它会话 (每次让出 io 线程)
asio::awaitable<std::optional<agent::WireTurnResult>> waitTurnResult(
    ControlClientAgentIO& io,
    const std::string&    agentId,
    const std::string&    sessionId,
    int64_t               afterStartMs,
    int64_t               timeoutMs
) {
    const auto deadline = timeoutMs > 0
                              ? std::chrono::steady_clock::now()
                                    + std::chrono::milliseconds{timeoutMs}
                              : std::chrono::steady_clock::time_point::max();
    auto ex = co_await asio::this_coro::executor;
    for (;;) {
        if (auto last = io.lastTurnResult(agentId, sessionId); last.has_value()) {
            // startTimeMs 为 0 = 对端没填开始时间: 只能认这条结果,
            // 否则会一直等下去
            if (last->startTimeMs == 0 || last->startTimeMs >= afterStartMs) {
                co_return last;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            co_return std::nullopt;
        }
        asio::steady_timer timer(ex);
        timer.expires_after(std::chrono::milliseconds{100});
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        if (ec) {
            co_return std::nullopt;
        }
    }
}

/// 取会话最近一条助手消息的正文 (从展示历史尾部读, 不在控制面自己拼增量文本)
asio::awaitable<std::string> lastAssistantText(
    ControlClientAgentIO& io,
    const std::string&    agentId,
    const std::string&    sessionId,
    int64_t               timeoutMs
) {
    const uint64_t reqId = io.nextRequestId();
    agent::WireGetViewMessages request;
    request.agentId     = agentId;
    request.sessionId   = sessionId;
    request.beforeIndex = 0;
    request.count       = 20;
    request.reqId       = reqId;
    auto reply          = co_await io.request(agent::WireMessage{request}, reqId, timeoutMs);
    if (!reply.has_value() || !reply->ok) {
        co_return std::string{};
    }
    const auto page = agent::io::replyDataViewMessagesFromJson(reply->data);
    for (auto it = page.messages.rbegin(); it != page.messages.rend(); ++it) {
        if (it->role == agent::ViewMessage::Role::Assistant && !it->text.empty()) {
            co_return it->text;
        }
    }
    co_return std::string{};
}

} // namespace

// ---------------------------------------------------------------------------
// session.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionList(CommandCall& call) {
    if (!co_await ensureControlReady()) {
        co_return CommandOutcome::failure(CommandError::NotReady, "控制面连接未就绪");
    }
    const uint64_t          reqId = control_->nextRequestId();
    agent::WireListSessions request;
    request.agentId  = effectiveAgentId(call);
    request.limit    = static_cast<uint32_t>(std::max<int64_t>(0, argInt(call.args, "limit", 50)));
    request.beforeMs = argInt(call.args, "beforeMs", 0);
    request.reqId    = reqId;
    auto reply       = co_await control_->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "会话列表请求超时");
    }
    if (!reply->ok) {
        co_return replyFailure(*reply, "会话列表请求失败");
    }
    const auto       list     = agent::io::replyDataSessionListFromJson(reply->data);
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

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionCurrent(CommandCall& call) {
    utilxx_base::Json data = utilxx_base::Json::object();
    data["id"]             = effectiveSessionId(call);
    data["agentId"]        = effectiveAgentId(call);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionNew(CommandCall& call) {
    // 只生成会话 id 并记为默认会话; 第一次 `input.send` 才会写入会话库
    const auto        id   = "sess-" + generateHexToken(8);
    setDefaultSessionId(id);
    utilxx_base::Json data = utilxx_base::Json::object();
    data["id"]             = id;
    if (auto title = argString(call.args, "title"); !title.empty()) {
        data["title"] = title;
    }
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionSelect(CommandCall& call) {
    const auto id = argString(call.args, "id");
    if (id.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少会话 id", "id");
    }
    // 只改"控制面的默认会话": 会话运行时在第一次用到它时由 host 端点创建
    setDefaultSessionId(id);
    utilxx_base::Json data = utilxx_base::Json::object();
    data["id"]             = id;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionRename(CommandCall& call) {
    const auto id    = argString(call.args, "id");
    const auto title = argString(call.args, "title");
    if (title.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少标题", "title");
    }
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const std::string sessionId = id.empty() ? target->sessionId : id;
    const uint64_t    reqId     = control_->nextRequestId();
    agent::WireRenameSession request;
    request.agentId   = target->agentId;
    request.sessionId = sessionId;
    request.title     = title;
    request.reqId     = reqId;
    auto reply        = co_await control_->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "重命名超时");
    }
    if (!reply->ok) {
        co_return replyFailure(*reply, "重命名失败");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionCompact(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t            reqId = control_->nextRequestId();
    agent::WireCompactContext request;
    request.agentId   = target->agentId;
    request.sessionId = target->sessionId;
    request.reqId     = reqId;
    // 压缩是异步长任务: 服务端在压缩完成后才回应答
    auto reply = co_await control_->request(agent::WireMessage{request}, reqId, 0);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Canceled, "压缩未完成 (连接已关闭)");
    }
    if (!reply->ok) {
        co_return replyFailure(*reply, "压缩失败");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionContext(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t       reqId = control_->nextRequestId();
    agent::WireGetContext request;
    request.agentId   = target->agentId;
    request.sessionId = target->sessionId;
    request.tail      = static_cast<uint32_t>(std::max<int64_t>(0, argInt(call.args, "limit", 0)));
    request.reqId     = reqId;
    auto reply        = co_await control_->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "读取上下文超时");
    }
    if (!reply->ok) {
        co_return replyFailure(*reply, "读取上下文失败");
    }
    const auto        messages = agent::io::replyDataContextMessagesFromJson(reply->data);
    utilxx_base::Json data     = utilxx_base::Json::object();
    data["session"]            = target->sessionId;
    data["messages"]           = messages.messages;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionStats(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    auto stats = co_await control_->waitContextStats(target->agentId, target->sessionId, 3000);
    utilxx_base::Json data = utilxx_base::Json::object();
    data["session"]        = target->sessionId;
    if (!stats.has_value()) {
        data["available"] = false;
        co_return CommandOutcome::success(std::move(data));
    }
    data["available"]        = true;
    data["contextTokens"]    = stats->contextTokens;
    data["maxContextTokens"] = stats->maxContextTokens;
    data["tps"]              = stats->tps;
    data["promptTokens"]     = stats->promptTokens;
    data["completionTokens"] = stats->completionTokens;
    data["totalTokens"]      = stats->totalTokens;
    data["cachedPromptTokens"] = stats->cachedPromptTokens;
    utilxx_base::Json asyncWorks = utilxx_base::Json::array();
    if (auto works = control_->lastAsyncWorks(target->agentId, target->sessionId);
        works.has_value()) {
        for (const auto& work : works->items) {
            utilxx_base::Json item = utilxx_base::Json::object();
            item["id"]             = work.id;
            item["kind"]           = work.kind;
            item["name"]           = work.name;
            item["state"]          = work.state;
            item["elapsedMs"]      = work.elapsedMs;
            asyncWorks.push_back(std::move(item));
        }
    }
    data["asyncWorks"] = std::move(asyncWorks);
    co_return CommandOutcome::success(std::move(data));
}

// ---------------------------------------------------------------------------
// input.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlPlane::cmdInputSend(CommandCall& call) {
    const auto text = argString(call.args, "text");

    // 附件: 深链接 `agentxx://open/?path=…` 只带附件不带正文, 所以这里先收附件再判空
    std::vector<agent::MediaAttachment> attachments;
    if (auto it = call.args.is_object() ? call.args.find(std::string{"attachments"}) : call.args.end();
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
    auto target = co_await resolveSession(call, true);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const bool wait = argBool(call.args, "wait", true);

    const auto     turnStartMs = nowUnixMs();
    const uint64_t reqId       = control_->nextRequestId();
    agent::WireUserInput input;
    input.agentId     = target->agentId;
    input.sessionId   = target->sessionId;
    input.text        = text;
    input.model       = argString(call.args, "model");
    input.delivery    = argString(call.args, "delivery");
    input.attachments = std::move(attachments);
    input.reqId       = reqId;

    auto reply = co_await control_->request(agent::WireMessage{input}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "输入受理超时");
    }
    const auto ack = agent::io::replyDataUserInputFromJson(reply->data);
    if (!reply->ok || ack.status == agent::InputStatus::Rejected) {
        // 被拒绝时: 结构化原因在 data.reason, 说明文字在 detail (没有时退回应答的 error)
        const std::string detail = !ack.detail.empty() ? ack.detail
                                   : (!reply->error.empty() ? reply->error : std::string{"输入被拒绝"});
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

    auto turn = co_await waitTurnResult(
        *control_,
        target->agentId,
        target->sessionId,
        turnStartMs,
        kInputWaitTimeoutMs
    );
    if (!turn.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "等待本轮结束超时");
    }
    data["turn"] = utilxx_base::Json::object();
    data["turn"]["hasError"]    = turn->hasError;
    data["turn"]["interrupted"] = turn->interrupted;
    data["turn"]["durationMs"]  = turn->durationMs;
    data["turn"]["error"]       = turn->errorMessage;
    // 最后一条助手消息: 从展示历史尾部读, 不在控制面重新拼增量文本
    data["message"]
        = co_await lastAssistantText(*control_, target->agentId, target->sessionId, 10000);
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

asio::awaitable<CommandOutcome> ControlPlane::cmdInputCancel(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t      reqId = control_->nextRequestId();
    agent::WireCancel cancel;
    cancel.agentId   = target->agentId;
    cancel.sessionId = target->sessionId;
    cancel.reqId     = reqId;
    auto reply       = co_await control_->request(agent::WireMessage{cancel}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "取消请求超时");
    }
    if (!reply->ok) {
        co_return replyFailure(*reply, "取消请求失败");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlPlane::cmdInputQueueList(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    // 服务端在队列变化时主动推 `WireMessageQueueUpdate`, 端点里存了最近一份快照;
    // 还没收到过就回空队列 (刚接入控制面时常见, 结果与界面初始状态一致)
    const auto snapshot = control_->lastQueueUpdate(target->agentId, target->sessionId);
    utilxx_base::Json items = utilxx_base::Json::array();
    if (snapshot.has_value()) {
        for (const auto& item : snapshot->items) {
            utilxx_base::Json row = utilxx_base::Json::object();
            row["id"]          = item.id;
            row["text"]        = item.text;
            row["model"]       = item.model;
            row["delivery"]    = item.delivery;
            row["createdAtMs"] = item.createdAtMs;
            row["attachments"] = item.attachments.size();
            items.push_back(std::move(row));
        }
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["session"]        = target->sessionId;
    data["state"]          = snapshot.has_value() ? snapshot->state : std::string{};
    data["items"]          = std::move(items);
    data["available"]      = snapshot.has_value();
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdInputQueueClear(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t              reqId = control_->nextRequestId();
    agent::WireClearMessageQueue request;
    request.agentId   = target->agentId;
    request.sessionId = target->sessionId;
    request.reqId     = reqId;
    auto reply        = co_await control_->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "清空队列超时");
    }
    if (!reply->ok) {
        co_return replyFailure(*reply, "清空队列失败");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlPlane::cmdInputQueueRemove(CommandCall& call) {
    const auto itemId = argString(call.args, "itemId");
    if (itemId.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少条目 id", "itemId");
    }
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t             reqId = control_->nextRequestId();
    agent::WireRemoveQueueItem request;
    request.agentId   = target->agentId;
    request.sessionId = target->sessionId;
    request.itemId    = itemId;
    request.reqId     = reqId;
    auto reply        = co_await control_->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "删除排队项超时");
    }
    if (!reply->ok) {
        co_return replyFailure(*reply, "删除排队项失败");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlPlane::cmdInputQueueRunNext(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t                 reqId = control_->nextRequestId();
    agent::WireInterruptAndRunNext request;
    request.agentId   = target->agentId;
    request.sessionId = target->sessionId;
    request.reqId     = reqId;
    auto reply        = co_await control_->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "打断当前轮次超时");
    }
    if (!reply->ok) {
        co_return replyFailure(*reply, "打断当前轮次失败");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

// ---------------------------------------------------------------------------
// permission.* / interrupt.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlPlane::cmdPermissionGetState(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    // 权限状态是服务端推送 (关注该根第一个会话时补一次, 变更时广播): 没收到过
    // 表示这个根没有权限中间件, 按未开启完全授权回
    auto state = control_->fullAuthOf(target->agentId);
    if (!state.has_value()) {
        state = co_await control_->waitFullAuth(target->agentId, 1000);
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["fullAuth"]       = state.value_or(false);
    data["available"]      = state.has_value();
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdPermissionSetFullAuth(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const bool              enable = argBool(call.args, "enable", true);
    const uint64_t          reqId  = control_->nextRequestId();
    agent::WirePermissionSet request;
    request.agentId  = target->agentId;
    request.fullAuth = enable;
    request.reqId    = reqId;
    auto reply       = co_await control_->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "切换权限状态超时");
    }
    if (!reply->ok) {
        co_return replyFailure(*reply, "切换权限状态失败");
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["fullAuth"]       = enable;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdInterruptList(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    utilxx_base::Json items = utilxx_base::Json::array();
    if (const int64_t id = control_->pendingInterrupt(target->agentId, target->sessionId); id != 0) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["id"]             = id;
        item["session"]        = target->sessionId;
        items.push_back(std::move(item));
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["interrupts"]     = std::move(items);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdInterruptRespond(CommandCall& call) {
    const int64_t id = argInt(call.args, "id", 0);
    if (id == 0) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少中断 id", "id");
    }
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    if (!control_->hasPendingInterrupt(target->agentId, target->sessionId, id)) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "这条询问已经结束", "id");
    }
    auto result = call.args.is_object() ? call.args.find("result") : call.args.end();
    utilxx_base::Json values = utilxx_base::Json::object();
    if (call.args.is_object() && result != call.args.end()) {
        values = *result;
    }
    if (!control_->respondInterrupt(target->agentId, target->sessionId, id, std::move(values))) {
        co_return CommandOutcome::failure(CommandError::Internal, "提交中断应答失败");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

// ---------------------------------------------------------------------------
// agent.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlPlane::cmdAgentList(CommandCall& call) {
    (void)call;
    if (!co_await ensureControlReady()) {
        co_return CommandOutcome::failure(CommandError::NotReady, "控制面连接未就绪");
    }
    utilxx_base::Json agents = utilxx_base::Json::array();
    for (const auto& info : control_->agents()) {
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
