/// 会话、输入、中断、权限、界面命令
///
/// 这些命令都经控制面端点 ([ControlClientAgentIO]) 落到已有的会话控制器上, 不复制
/// 业务判断: 参数封装、等结果、整理结构, 仅此而已。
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

/// 等这一轮结束
/// - `afterStartMs`: 只认开始时间不早于该时刻的结果 (命令发出前那一轮的不算)
/// - 轮询间隔 100 毫秒, 实现简单且不影响其它会话 (每次让出 io 线程)
asio::awaitable<std::optional<agent::WireTurnResult>>
    waitTurnResult(ControlClientAgentIO& io, int64_t afterStartMs, int64_t timeoutMs) {
    const auto deadline = timeoutMs > 0
                              ? std::chrono::steady_clock::now()
                                    + std::chrono::milliseconds{timeoutMs}
                              : std::chrono::steady_clock::time_point::max();
    auto ex = co_await asio::this_coro::executor;
    for (;;) {
        if (auto last = io.lastTurnResult(); last.has_value()) {
            // startTimeMs 为 0 = 对端没填开始时间 (旧版本或别的发送方): 只能认这条结果,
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
asio::awaitable<std::string>
    lastAssistantText(ControlClientAgentIO& io, const std::string& sessionId, int64_t timeoutMs) {
    const uint64_t reqId = io.nextRequestId();
    agent::WireGetViewMessages request;
    request.sessionId = sessionId;
    request.beforeIndex = 0;
    request.count       = 20;
    request.reqId       = reqId;
    auto reply          = co_await io.request(agent::WireMessage{request}, reqId, timeoutMs);
    if (!reply.has_value()) {
        co_return std::string{};
    }
    auto* page = std::get_if<agent::WireViewMessagesPage>(&*reply);
    if (page == nullptr) {
        co_return std::string{};
    }
    for (auto it = page->messages.rbegin(); it != page->messages.rend(); ++it) {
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
    auto io = co_await controlIoFor(effectiveSessionId(call));
    if (!io) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t reqId = io->nextRequestId();
    agent::WireListSessions request;
    request.limit   = static_cast<uint32_t>(std::max<int64_t>(0, argInt(call.args, "limit", 50)));
    request.beforeMs = argInt(call.args, "beforeMs", 0);
    request.reqId   = reqId;
    auto reply      = co_await io->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "会话列表请求超时");
    }
    auto* list = std::get_if<agent::WireSessionList>(&*reply);
    if (list == nullptr) {
        co_return CommandOutcome::failure(CommandError::Internal, "会话列表应答类型不符");
    }
    if (!list->error.empty()) {
        co_return CommandOutcome::failure(CommandError::Internal, list->error);
    }
    utilxx_base::Json sessions = utilxx_base::Json::array();
    const auto       current  = effectiveSessionId(call);
    for (const auto& info : list->sessions) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["id"]           = info.sessionId;
        item["title"]        = info.title;
        item["lastActiveMs"] = info.lastActiveMs;
        item["current"]      = info.sessionId == current;
        sessions.push_back(std::move(item));
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["sessions"]       = std::move(sessions);
    data["totalCount"]     = list->totalCount;
    data["hasMore"]        = list->hasMore;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionCurrent(CommandCall& call) {
    utilxx_base::Json data = utilxx_base::Json::object();
    data["id"]             = effectiveSessionId(call);
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionNew(CommandCall& call) {
    // 只生成会话 id 并记为默认会话; 第一次 `input.send` 才会写入会话库
    const auto     id = "sess-" + generateHexToken(8);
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
    auto io = co_await controlIoFor(id);
    if (!io) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在", "id");
    }
    // 只改"控制面的默认会话", 不动界面 (要让界面也切过去用 ui.switch_session)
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
    const uint64_t    reqId     = target->io->nextRequestId();
    agent::WireRenameSession request;
    request.sessionId = sessionId;
    request.title     = title;
    request.reqId     = reqId;
    auto reply        = co_await target->io->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "重命名超时");
    }
    if (auto* result = std::get_if<agent::WireRenameSessionResult>(&*reply); result != nullptr) {
        if (!result->ok) {
            co_return CommandOutcome::failure(CommandError::Internal, result->error);
        }
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionCompact(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t reqId = target->io->nextRequestId();
    agent::WireCompactContext request;
    request.sessionId = target->sessionId;
    request.reqId     = reqId;
    // 压缩是异步长任务: 服务端在压缩完成后才回应答
    auto reply = co_await target->io->request(agent::WireMessage{request}, reqId, 0);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Canceled, "压缩未完成 (连接已关闭)");
    }
    if (auto* ack = std::get_if<agent::WireAck>(&*reply); ack != nullptr && !ack->ok) {
        co_return CommandOutcome::failure(CommandError::Internal, ack->error);
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionContext(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t reqId = target->io->nextRequestId();
    agent::WireGetContext request;
    request.sessionId = target->sessionId;
    request.tail      = static_cast<uint32_t>(std::max<int64_t>(0, argInt(call.args, "limit", 0)));
    request.reqId     = reqId;
    auto reply        = co_await target->io->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "读取上下文超时");
    }
    auto* messages = std::get_if<agent::WireContextMessages>(&*reply);
    if (messages == nullptr) {
        co_return CommandOutcome::failure(CommandError::Internal, "上下文应答类型不符");
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["session"]        = target->sessionId;
    data["messages"]       = messages->messages;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdSessionStats(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    auto stats = co_await target->io->waitContextStats(3000);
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
    data["title"]            = stats->sessionTitle;
    utilxx_base::Json asyncWorks = utilxx_base::Json::array();
    for (const auto& work : stats->asyncWorks) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["id"]             = work.id;
        item["kind"]           = work.kind;
        item["name"]           = work.name;
        item["state"]          = work.state;
        item["elapsedMs"]      = work.elapsedMs;
        asyncWorks.push_back(std::move(item));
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
    const uint64_t reqId       = target->io->nextRequestId();
    agent::WireUserInput input;
    input.sessionId   = target->sessionId;
    input.text        = text;
    input.model       = argString(call.args, "model");
    input.delivery    = argString(call.args, "delivery");
    input.attachments = std::move(attachments);
    input.requestId = reqId;

    auto reply = co_await target->io->request(agent::WireMessage{input}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "输入受理超时");
    }
    auto* ack = std::get_if<agent::WireInputAck>(&*reply);
    if (ack == nullptr) {
        co_return CommandOutcome::failure(CommandError::Internal, "输入受理应答类型不符");
    }
    if (ack->status == agent::InputStatus::Rejected) {
        co_return CommandOutcome::failure(
            ack->reason.empty() ? std::string{CommandError::TurnBusy} : ack->reason,
            ack->detail.empty() ? std::string{"输入被拒绝"} : ack->detail
        );
    }

    utilxx_base::Json data = utilxx_base::Json::object();
    data["session"]        = target->sessionId;
    data["ack"]            = ack->status;
    data["delivery"]       = ack->delivery;
    data["itemId"]         = ack->itemId;
    if (!wait) {
        co_return CommandOutcome::success(std::move(data));
    }

    auto turn = co_await waitTurnResult(*target->io, turnStartMs, kInputWaitTimeoutMs);
    if (!turn.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "等待本轮结束超时");
    }
    data["turn"] = utilxx_base::Json::object();
    data["turn"]["hasError"]    = turn->hasError;
    data["turn"]["interrupted"] = turn->interrupted;
    data["turn"]["durationMs"]  = turn->durationMs;
    data["turn"]["error"]       = turn->errorMessage;
    // 最后一条助手消息: 从展示历史尾部读, 不在控制面重新拼增量文本
    data["message"] = co_await lastAssistantText(*target->io, target->sessionId, 10000);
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
    agent::WireCancel cancel;
    cancel.sessionId = target->sessionId;
    cancel.reqId     = 0; // 取消没有应答
    target->io->sendToPeer(agent::WireMessage{cancel});
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlPlane::cmdInputQueueList(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    // 服务端在队列变化时主动推 `WireMessageQueueUpdate`, 端点里存了最近一份快照;
    // 还没收到过就回空队列 (刚接入控制面时常见, 结果与界面初始状态一致)
    const auto snapshot = target->io->lastQueueUpdate();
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
    const uint64_t reqId = target->io->nextRequestId();
    agent::WireClearMessageQueue request;
    request.sessionId = target->sessionId;
    request.reqId     = reqId;
    auto reply        = co_await target->io->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "清空队列超时");
    }
    if (auto* ack = std::get_if<agent::WireAck>(&*reply); ack != nullptr && !ack->ok) {
        co_return CommandOutcome::failure(CommandError::Internal, ack->error);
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
    const uint64_t reqId = target->io->nextRequestId();
    agent::WireRemoveQueueItem request;
    request.sessionId = target->sessionId;
    request.itemId    = itemId;
    request.reqId     = reqId;
    auto reply        = co_await target->io->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "删除排队项超时");
    }
    if (auto* ack = std::get_if<agent::WireAck>(&*reply); ack != nullptr && !ack->ok) {
        co_return CommandOutcome::failure(
            ack->reason.empty() ? std::string{CommandError::Internal} : ack->reason,
            ack->error
        );
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

asio::awaitable<CommandOutcome> ControlPlane::cmdInputQueueRunNext(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t reqId = target->io->nextRequestId();
    agent::WireInterruptAndRunNext request;
    request.sessionId = target->sessionId;
    request.reqId     = reqId;
    auto reply        = co_await target->io->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "打断当前轮次超时");
    }
    if (auto* ack = std::get_if<agent::WireAck>(&*reply); ack != nullptr && !ack->ok) {
        co_return CommandOutcome::failure(CommandError::Internal, ack->error);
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
    const uint64_t reqId = target->io->nextRequestId();
    agent::WireGetPermissionState request;
    request.reqId = reqId;
    auto reply    = co_await target->io->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "查询权限状态超时");
    }
    auto* state = std::get_if<agent::WirePermissionState>(&*reply);
    if (state == nullptr) {
        co_return CommandOutcome::failure(CommandError::Internal, "权限状态应答类型不符");
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["fullAuth"]       = state->fullAuth;
    co_return CommandOutcome::success(std::move(data));
}

asio::awaitable<CommandOutcome> ControlPlane::cmdPermissionSetFullAuth(CommandCall& call) {
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const bool     enable = argBool(call.args, "enable", true);
    const uint64_t reqId  = target->io->nextRequestId();
    agent::WireSetFullAuth request;
    request.fullAuth = enable;
    request.reqId    = reqId;
    auto reply       = co_await target->io->request(agent::WireMessage{request}, reqId, 15000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "切换权限状态超时");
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
    if (const int64_t id = target->io->currentPendingInterrupt(); id != 0) {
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
    if (!target->io->hasPendingInterrupt(id)) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "这条询问已经结束", "id");
    }
    auto result = call.args.is_object() ? call.args.find("result") : call.args.end();
    utilxx_base::Json values = utilxx_base::Json::object();
    if (call.args.is_object() && result != call.args.end()) {
        values = *result;
    }
    if (!target->io->respondInterrupt(id, std::move(values))) {
        co_return CommandOutcome::failure(CommandError::Internal, "提交中断应答失败");
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

// ---------------------------------------------------------------------------
// ui.*
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlPlane::cmdUiSwitchSession(CommandCall& call) {
    const auto id = argString(call.args, "id");
    if (id.empty()) {
        co_return CommandOutcome::failure(CommandError::InvalidArgs, "缺少会话 id", "id");
    }
    auto target = co_await resolveSession(call);
    if (!target) {
        co_return CommandOutcome::failure(CommandError::SessionNotFound, "会话不存在");
    }
    const uint64_t reqId = target->io->nextRequestId();
    agent::WireSwitchSession request;
    request.sessionId = id;
    request.reqId     = reqId;
    auto reply        = co_await target->io->request(agent::WireMessage{request}, reqId, 20000);
    if (!reply.has_value()) {
        co_return CommandOutcome::failure(CommandError::Timeout, "切换会话超时");
    }
    if (auto* ack = std::get_if<agent::WireAck>(&*reply); ack != nullptr && !ack->ok) {
        co_return CommandOutcome::failure(CommandError::Internal, ack->error);
    }
    co_return CommandOutcome::success(utilxx_base::Json::object());
}

} // namespace control
} // namespace agentxx
