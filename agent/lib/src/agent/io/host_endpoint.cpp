#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/model_wire.h"
#include "agentxx/event/naming.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config_writer.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/agent/session_store_hooks.h"
#include "agentxx/control/identity.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/tool_registry.h"
#include "agentxx/tools/host_tool.h"
#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx/async_offload.h"
#include "utilxx/crypto.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <chrono>
#include <set>
#include <thread>

namespace agentxx {
namespace agent {

namespace {

/// 会话切换/关注期间发给构建会话运行时之前的会话级消息 (按到达顺序执行)
constexpr size_t kMaxWatchPerConnection = 256;

/// 上行 plugin_data_up 对端缺失警告冷却 (同一插件名两次警告最小间隔)
constexpr auto kUplinkWarnCooldown = std::chrono::seconds{30};

/// 主程序约定事件 (host convention events)
constexpr std::string_view kEventClientAttached = agentxx::events::Topic::HostClientAttached;
constexpr std::string_view kEventServerPlugins  = agentxx::events::Topic::HostServerPlugins;

/// 线消息在 HostEndpoint 收包入口的分流级别
/// - Host / Agent / Session 由 HostEndpoint 按表分发; Ignore 是客户端不该发的下行消息
/// - 新增 WireMessage 成员时必须补一条 WireRouteOf 特化, 否则下方 static_assert 失败
enum class WireRoute : uint8_t { Host, Agent, Session, Ignore };

template<typename T>
struct WireRouteOf;

#define AGENTXX_WIRE_ROUTE(T, R) \
    template<>                   \
    struct WireRouteOf<T> {      \
        static constexpr WireRoute value = WireRoute::R; \
    }

AGENTXX_WIRE_ROUTE(WireHello, Host);
AGENTXX_WIRE_ROUTE(WireReply, Host);
AGENTXX_WIRE_ROUTE(WireBroadcastWatch, Host);
AGENTXX_WIRE_ROUTE(WireSessionFocus, Host);
AGENTXX_WIRE_ROUTE(WireSessionUnfocus, Host);
AGENTXX_WIRE_ROUTE(WireInterruptResponse, Host);

AGENTXX_WIRE_ROUTE(WireListSessions, Agent);
AGENTXX_WIRE_ROUTE(WireRenameSession, Agent);
AGENTXX_WIRE_ROUTE(WireModelAdd, Agent);
AGENTXX_WIRE_ROUTE(WireModelRemove, Agent);
AGENTXX_WIRE_ROUTE(WireSetAccessPolicy, Agent);
AGENTXX_WIRE_ROUTE(WireHostToolRegister, Agent);
AGENTXX_WIRE_ROUTE(WireHostToolUnregister, Agent);
AGENTXX_WIRE_ROUTE(WirePluginDataUp, Agent);
AGENTXX_WIRE_ROUTE(WireGetAppendComponentInfo, Agent);

AGENTXX_WIRE_ROUTE(WireUserInput, Session);
AGENTXX_WIRE_ROUTE(WireCancel, Session);
AGENTXX_WIRE_ROUTE(WireSelectModel, Session);
AGENTXX_WIRE_ROUTE(WireInterruptAndRunNext, Session);
AGENTXX_WIRE_ROUTE(WireClearMessageQueue, Session);
AGENTXX_WIRE_ROUTE(WireRemoveQueueItem, Session);
AGENTXX_WIRE_ROUTE(WireGetContext, Session);
AGENTXX_WIRE_ROUTE(WireCompactContext, Session);
AGENTXX_WIRE_ROUTE(WireGetViewMessages, Session);
AGENTXX_WIRE_ROUTE(WireListDir, Session);

AGENTXX_WIRE_ROUTE(WireHelloAck, Ignore);
AGENTXX_WIRE_ROUTE(WireError, Ignore);
AGENTXX_WIRE_ROUTE(WireLog, Ignore);
AGENTXX_WIRE_ROUTE(WireBroadcastValue, Ignore);
AGENTXX_WIRE_ROUTE(WireAgentList, Ignore);
AGENTXX_WIRE_ROUTE(WireHostToolCall, Ignore);
AGENTXX_WIRE_ROUTE(WireModelList, Ignore);
AGENTXX_WIRE_ROUTE(WirePermissionState, Ignore);
AGENTXX_WIRE_ROUTE(WirePluginData, Ignore);
AGENTXX_WIRE_ROUTE(WirePendingInterrupts, Ignore);
AGENTXX_WIRE_ROUTE(WireDelta, Ignore);
AGENTXX_WIRE_ROUTE(WireSyncPayload, Ignore);
AGENTXX_WIRE_ROUTE(WireTurnResult, Ignore);
AGENTXX_WIRE_ROUTE(WireContextStats, Ignore);
AGENTXX_WIRE_ROUTE(WireModelInfo, Ignore);
AGENTXX_WIRE_ROUTE(WireMessageQueueUpdate, Ignore);
AGENTXX_WIRE_ROUTE(WireSessionTitle, Ignore);
AGENTXX_WIRE_ROUTE(WireAsyncWorks, Ignore);

#undef AGENTXX_WIRE_ROUTE

/// 每条路由下各有哪类消息由哪些处理分支接住 (增删业务消息时这几个列表一起改)
template<typename T>
constexpr bool isHostWireHandler() {
    return std::is_same_v<T, WireHello> || std::is_same_v<T, WireReply>
           || std::is_same_v<T, WireBroadcastWatch> || std::is_same_v<T, WireSessionFocus>
           || std::is_same_v<T, WireSessionUnfocus> || std::is_same_v<T, WireInterruptResponse>;
}

template<typename T>
constexpr bool isAgentWireHandler() {
    return std::is_same_v<T, WireListSessions> || std::is_same_v<T, WireRenameSession>
           || std::is_same_v<T, WireModelAdd> || std::is_same_v<T, WireModelRemove>
           || std::is_same_v<T, WireSetAccessPolicy> || std::is_same_v<T, WireHostToolRegister>
           || std::is_same_v<T, WireHostToolUnregister>
           || std::is_same_v<T, WireGetAppendComponentInfo>
           || std::is_same_v<T, WirePluginDataUp>;
}

template<typename T>
constexpr bool isSessionWireHandler() {
    return std::is_same_v<T, WireUserInput> || std::is_same_v<T, WireCancel>
           || std::is_same_v<T, WireSelectModel>
           || std::is_same_v<T, WireInterruptAndRunNext>
           || std::is_same_v<T, WireClearMessageQueue>
           || std::is_same_v<T, WireRemoveQueueItem> || std::is_same_v<T, WireGetContext>
           || std::is_same_v<T, WireCompactContext>
           || std::is_same_v<T, WireGetViewMessages> || std::is_same_v<T, WireListDir>;
}

template<typename T>
inline constexpr bool kHasWireRoute = requires { WireRouteOf<T>::value; };

template<size_t I>
constexpr bool wireRouteCovered() {
    using T = std::variant_alternative_t<I, WireMessage>;
    if constexpr (!kHasWireRoute<T>) {
        return false;
    } else if constexpr (WireRouteOf<T>::value == WireRoute::Host) {
        return isHostWireHandler<T>();
    } else if constexpr (WireRouteOf<T>::value == WireRoute::Agent) {
        return isAgentWireHandler<T>();
    } else if constexpr (WireRouteOf<T>::value == WireRoute::Session) {
        return isSessionWireHandler<T>();
    } else {
        return true;
    }
}

template<size_t... I>
constexpr bool allWireRoutesCovered(std::index_sequence<I...>) {
    return (wireRouteCovered<I>() && ...);
}

static_assert(
    allWireRoutesCovered(std::make_index_sequence<std::variant_size_v<WireMessage>>{}),
    "WireMessage route table/handler coverage: add a route and handler for new message types"
);

/// 会话标题规范化: 去首尾空白、换行/制表符折叠为空格、限长
std::string normalizeSessionTitle(std::string_view raw) {
    static constexpr size_t kMaxTitleChars = 120;
    std::string             out;
    out.reserve(std::min(raw.size(), kMaxTitleChars * 4));
    bool   lastWasSpace = true;
    size_t chars        = 0;
    for (size_t i = 0; i < raw.size();) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        const size_t        len
            = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        if (i + len > raw.size()) {
            break;
        }
        const bool isSpace = (c == ' ' || c == '\t' || c == '\r' || c == '\n');
        if (isSpace) {
            lastWasSpace = true;
        } else {
            if (lastWasSpace && !out.empty()) {
                out.push_back(' ');
                ++chars;
            }
            if (chars >= kMaxTitleChars) {
                break;
            }
            out.append(raw.substr(i, len));
            ++chars;
            lastWasSpace = false;
        }
        i += len;
    }
    return out;
}

/// 会话列表/检索请求的统一取数实现 (阻塞 I/O, 调用方卸载到线程池)
/// - 返回 false 时 [error] 写失败原因 (旧索引不兼容等)
bool listSessionsFor(
    const WireListSessions& req,
    SessionStore&           store,
    WireDataSessionList&    out,
    std::string&            error
) {
    auto sumBytes = [](const std::vector<SessionInfo>& sessions) -> uint64_t {
        uint64_t total = 0;
        for (const auto& item : sessions) {
            total += item.storeBytes;
        }
        return total;
    };
    out            = WireDataSessionList{};
    std::string    err;
    if (!req.keyword.empty()) {
        auto                     hits = store.searchSessions(req.keyword, req.limit, req.kinds, &err);
        std::vector<SessionInfo> sessions;
        sessions.reserve(hits.size());
        for (auto& hit : hits) {
            SessionInfo info = std::move(hit.info);
            info.snippet     = std::move(hit.snippet);
            sessions.push_back(std::move(info));
        }
        out.sessions   = std::move(sessions);
        out.totalCount = static_cast<uint64_t>(out.sessions.size());
        out.hasMore    = false;
        out.totalBytes = sumBytes(out.sessions);
    } else if (req.limit > 0) {
        auto p         = store.listSessionsPage(req.beforeMs, req.beforeId, req.limit, req.kinds, &err);
        out.sessions   = std::move(p.sessions);
        out.totalCount = p.totalCount;
        out.hasMore    = p.hasMore;
        out.totalBytes = sumBytes(out.sessions);
    } else {
        out.sessions   = store.listSessions(req.kinds, &err);
        out.totalBytes = sumBytes(out.sessions);
        out.totalCount = out.sessions.size();
        out.hasMore    = false;
    }
    if (!err.empty()) {
        error = std::move(err);
        out   = WireDataSessionList{};
        return false;
    }
    return true;
}

/// 向总线发布约定事件 (异步投递到总线 executor, 不阻塞调用方; 总线为空时跳过)
void publishHostEvent(
    const std::shared_ptr<agentxx::events::EventBus>& bus,
    std::string_view                                  topic,
    std::string                                       dataJson
) {
    if (!bus) {
        return;
    }
    asio::co_spawn(
        bus->executor(),
        [bus, topic = std::string{topic}, data = std::move(dataJson)]() -> asio::awaitable<void> {
            co_await bus->publish(topic, data);
            co_return;
        },
        asio::detached
    );
}

/// 取消息携带的请求序号 (没有该字段或未填写时返回 0)
uint64_t wireReqIdOf(const WireMessage& msg) {
    return std::visit(
        [](const auto& m) -> uint64_t {
            if constexpr (requires { m.requestId; }) {
                return static_cast<uint64_t>(m.requestId);
            } else {
                return 0;
            }
        },
        msg
    );
}

/// 按直接服务调用的结果回一条应答 (不要了消息体的请求经它转发)
void replyServiceResult(
    HostEndpoint&                                host,
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t                                     requestId,
    ServiceResult                                result
) {
    if (result.ok) {
        host.replyOk(sender, requestId, std::move(result.data));
    } else {
        host.replyFail(
            sender,
            requestId,
            result.reason,
            std::move(result.error),
            std::move(result.data)
        );
    }
}

} // namespace

// ---------------------------------------------------------------------------
// AgentEndpoint
// ---------------------------------------------------------------------------

AgentEndpoint::AgentEndpoint(std::shared_ptr<HostEndpoint> endpoint, std::string agentId) :
    endpoint_(std::move(endpoint)),
    agentId_(std::move(agentId)) {}

AgentEndpoint::~AgentEndpoint() = default;

void AgentEndpoint::setAgent(std::shared_ptr<BaseAgent> agent) {
    agent_ = agent;
    if (agent) {
        subscribeAgentEvents();
        return;
    }
    // 卸载: 退订总线订阅
    auto bus = [&]() -> std::shared_ptr<agentxx::events::EventBus> {
        auto a = agent_.lock();
        if (!a || !a->agentContext) {
            return nullptr;
        }
        return a->agentContext->bus;
    }();
    (void)bus;
    busSubscribed_ = false;
}

std::shared_ptr<BaseAgent> AgentEndpoint::agent() const {
    return agent_.lock();
}

std::shared_ptr<SessionRuntime> AgentEndpoint::getOrCreateSession(const std::string& sessionId) {
    return getOrCreateSession(sessionId, SessionRuntimeOptions{});
}

std::shared_ptr<SessionRuntime> AgentEndpoint::getOrCreateSession(
    const std::string&           sessionId,
    const SessionRuntimeOptions& options
) {
    return sessions_.getOrCreate(sessionId, [this, &sessionId, &options]() -> std::shared_ptr<SessionRuntime> {
        auto hostEndpoint = endpoint_.lock();
        if (!hostEndpoint) {
            return nullptr;
        }
        auto runtime = std::make_shared<SessionRuntime>(
            hostEndpoint->executor(),
            weak_from_this(),
            agentId_,
            sessionId,
            hostEndpoint->config(),
            options
        );
        // 会话运行时: 预热会话历史并开始驱动循环 (没有连接关注也照常运行)
        // - 驱动协程持有运行时的强引用: 端点先释放时协程仍在收尾, 运行时对象不会提前析构
        auto ex = hostEndpoint->executor();
        asio::co_spawn(
            ex,
            [runtime]() -> asio::awaitable<void> {
                co_await runtime->run();
            },
            [weak = std::weak_ptr<SessionRuntime>{runtime}, sessionId](std::exception_ptr ep) {
                if (ep) {
                    agentxx::util::catchError(
                        [&]() {
                            std::rethrow_exception(ep);
                        },
                        [&](std::string errmsg) {
                            XX_LOGE(
                                "[agent_endpoint] session '{}' runtime error: {}",
                                sessionId,
                                errmsg
                            );
                        }
                    );
                }
            }
        );
        return runtime;
    });
}
std::shared_ptr<SessionRuntime> AgentEndpoint::findSession(const std::string& sessionId) const {
    return sessions_.find(sessionId);
}
void AgentEndpoint::shutdown() {
    sessions_.stopAll();
    // 退订总线
    auto a   = agent_.lock();
    auto bus = (a && a->agentContext) ? a->agentContext->bus : nullptr;
    if (bus) {
        if (pluginSubId_ != 0) {
            bus->unlistenPrefix(pluginSubId_);
        }
        if (hostSubId_ != 0) {
            bus->unlistenPrefix(hostSubId_);
        }
    }
    modelPermissions_.unsubscribePermissionEvents(bus);
    pluginSubId_   = 0;
    hostSubId_     = 0;
    busSubscribed_ = false;
    // 还没应答的 host tool 调用一并失败掉
    hostTools_.failAll("agent endpoint is shutting down");
}
void AgentEndpoint::publishAgent(WireMessage msg) {
    if (auto ep = endpoint_.lock()) {
        ep->publishAgent(agentId_, std::move(msg));
    }
}

bool AgentEndpoint::hasPermissionMiddleware() const {
    return modelPermissions_.hasPermissionMiddleware();
}

WirePermissionState AgentEndpoint::permissionStateSnapshot() const {
    return modelPermissions_.permissionStateSnapshot();
}

std::optional<agentxx::base::AccessPolicy>
    AgentEndpoint::sessionAccessPolicy(const std::string& sessionId) const {
    return modelPermissions_.sessionAccessPolicy(sessionId);
}

agentxx::base::AccessPolicy
    AgentEndpoint::effectiveAccessPolicy(const std::string& sessionId) const {
    return modelPermissions_.effectiveAccessPolicy(sessionId);
}

void AgentEndpoint::subscribeAgentEvents() {
    if (busSubscribed_) {
        return;
    }
    auto a = agent();
    if (!a || !a->agentContext || !a->agentContext->bus) {
        return;
    }
    auto bus  = a->agentContext->bus;
    auto self = shared_from_this();
    auto hostEndpoint = endpoint_.lock();
    if (!hostEndpoint) {
        return;
    }
    // 订阅需要下发给客户端的主题, 原样转发为 plugin_data:
    // - `plugin.` 段: agent 侧插件发布的事件
    // - `agentxx.agent.host.` 段: 主程序约定事件
    // 订阅长时间留在总线上: 只捕获弱引用, 不让总线保活端点
    auto forward = [weakSelf = std::weak_ptr<AgentEndpoint>{self},
                    weakHost = std::weak_ptr<HostEndpoint>{hostEndpoint}](
                       std::string_view topic,
                       const std::any&  payload
                   ) {
        auto sp = weakSelf.lock();
        if (!sp) {
            return;
        }
        if (payload.type() != typeid(std::string)) {
            return;
        }
        auto host = weakHost.lock();
        if (!host) {
            return;
        }
        WirePluginData wpd;
        wpd.agentId = sp->agentId_;
        wpd.topic   = std::string{topic};
        wpd.data    = std::any_cast<const std::string&>(payload);
        asio::post(host->executor(), [sp, w = std::move(wpd)]() mutable {
            sp->publishAgent(std::move(w));
        });
    };
    pluginSubId_ = bus->listenPrefix("plugin.", forward);
    hostSubId_   = bus->listenPrefix("agentxx.agent.host.", std::move(forward));
    busSubscribed_ = true;

    modelPermissions_.subscribePermissionEvents(self, bus);

    // 发布主程序约定事件 client_attached: 双端插件据此重发当前状态快照
    publishHostEvent(
        bus,
        kEventClientAttached,
        fmt::format(R"_({{"agentId":"{}"}})_", agentId_)
    );
}

void AgentEndpoint::sendAgentState(const std::shared_ptr<AgentIOTransportBase>& transport) {
    modelPermissions_.sendAgentState(transport);
}
WireModelList AgentEndpoint::modelListSnapshot() const {
    return modelPermissions_.modelListSnapshot();
}
std::string AgentEndpoint::currentModelOf(const std::string& sessionId) const {
    return modelPermissions_.currentModelOf(sessionId);
}
void AgentEndpoint::sendModelList(const std::shared_ptr<AgentIOTransportBase>& transport) {
    modelPermissions_.sendModelList(transport);
}
// ---------------------------------------------------------------------------
// AgentEndpoint: agent 级请求
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// AgentEndpoint: 直接服务接口 (控制面命令用)
// ---------------------------------------------------------------------------

asio::awaitable<ServiceResult> AgentEndpoint::listSessions(
    const std::string&              keyword,
    int64_t                         beforeMs,
    const std::string&              beforeId,
    uint32_t                        limit,
    const std::vector<std::string>& kinds
) {
    auto a = agent();
    if (!a || !a->agentContext) {
        co_return ServiceResult::failure(WireReplyReason::InvalidState, "agent is not available");
    }
    if (!a->agentContext->sessions || !a->agentContext->sessions->sessionStore) {
        // 会话持久化没开: 确实没有可列出的会话, 不算取数失败
        co_return ServiceResult::success(io::replyDataSessionListToJson(WireDataSessionList{}));
    }
    auto             sessionStore = a->agentContext->sessions->sessionStore;
    WireListSessions req;
    req.agentId        = agentId_;
    req.beforeMs       = beforeMs;
    req.beforeId       = beforeId;
    req.limit          = limit;
    req.keyword        = keyword;
    req.kinds          = kinds;
    bool               ok = false;
    WireDataSessionList data;
    std::string        errmsg;
    co_await agentxx::util::catchErrorAsync(
        [&]() -> asio::awaitable<void> {
            if (a->agentContext->threadPool) {
                data = co_await utilxx::offloadAsync<WireDataSessionList>(
                    *a->agentContext->threadPool,
                    [sessionStore, req, &errmsg]() -> asio::awaitable<WireDataSessionList> {
                        WireDataSessionList out;
                        std::string         err;
                        if (!listSessionsFor(req, *sessionStore, out, err)) {
                            errmsg = std::move(err);
                            co_return WireDataSessionList{};
                        }
                        co_return out;
                    }
                );
                ok = errmsg.empty();
            } else {
                ok = listSessionsFor(req, *sessionStore, data, errmsg);
            }
            co_return;
        },
        [&](std::string err) -> asio::awaitable<void> {
            XX_LOGW(
                "[agent_endpoint] list sessions failed (limit={} keyword='{}'): {}",
                req.limit,
                req.keyword,
                err
            );
            errmsg = std::move(err);
            co_return;
        }
    );
    if (!ok) {
        co_return ServiceResult::failure(WireReplyReason::IoError, std::move(errmsg));
    }
    co_return ServiceResult::success(io::replyDataSessionListToJson(data));
}

void AgentEndpoint::handleListSessions(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireListSessions&                      req,
    uint64_t                                     requestId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    auto self = shared_from_this();
    asio::co_spawn(
        ep->executor(),
        [self, req, requestId, sender, ep]() -> asio::awaitable<void> {
            auto result
                = co_await self->listSessions(req.keyword, req.beforeMs, req.beforeId, req.limit, req.kinds);
            replyServiceResult(*ep, sender, requestId, std::move(result));
            co_return;
        },
        asio::detached
    );
}

ServiceResult AgentEndpoint::renameSession(
    const std::string& sessionId,
    const std::string& title
) {
    const std::string normalized = normalizeSessionTitle(title);
    if (normalized.empty()) {
        return ServiceResult::failure(
            WireReplyReason::InvalidArgs,
            "session title must not be empty"
        );
    }
    auto a     = agent();
    auto store = (a && a->agentContext && a->agentContext->sessions)
                     ? a->agentContext->sessions->sessionStore
                     : nullptr;
    if (!store) {
        return ServiceResult::failure(
            WireReplyReason::Unsupported,
            "session store is not available (persistence disabled)"
        );
    }
    if (!store->sessionDataDirExists(sessionId)) {
        return ServiceResult::failure(
            WireReplyReason::InvalidArgs,
            fmt::format("session '{}' does not exist", sessionId)
        );
    }
    // 受检会话模块: 标题写入也算一条日志事件 (会话没在内存里就不跟踪)
    auto       titleSession = (a && a->agentContext && a->agentContext->sessions)
                                  ? a->agentContext->sessions->get(sessionId)
                                  : nullptr;
    const bool titleSaved   = agentxx::agent::writeSessionJournalEvent(titleSession, [&]() {
        return store->setSessionTitle(sessionId, normalized);
    });
    if (!titleSaved) {
        return ServiceResult::failure(
            WireReplyReason::IoError,
            "failed to persist the session title"
        );
    }
    XX_LOGI("[agent_endpoint] session '{}' renamed to '{}'", sessionId, normalized);
    // 标题变化推送: 关注该会话的连接都更新
    if (auto rt = findSession(sessionId)) {
        rt->publishTitle(normalized);
    } else {
        publishAgent(WireSessionTitle{
            .agentId   = agentId_,
            .sessionId = sessionId,
            .title     = normalized,
        });
    }
    return ServiceResult::success(
        io::replyDataTitleToJson(WireDataTitle{.title = normalized})
    );
}

void AgentEndpoint::handleRenameSession(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireRenameSession&                     req,
    uint64_t                                     requestId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    replyServiceResult(*ep, sender, requestId, renameSession(req.sessionId, req.title));
}

ServiceResult AgentEndpoint::addModel(const ModelConfig& mc, const std::string& sessionId) {
    return modelPermissions_.addModel(mc, sessionId);
}
void AgentEndpoint::handleModelAdd(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireModelAdd&                          req,
    uint64_t                                     requestId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    replyServiceResult(
        *ep,
        sender,
        requestId,
        addModel(io::modelConfigOfModelAdd(req), req.sessionId)
    );
}

ServiceResult AgentEndpoint::removeModel(const std::string& name, const std::string& sessionId) {
    return modelPermissions_.removeModel(name, sessionId);
}
void AgentEndpoint::handleModelRemove(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireModelRemove&                       req,
    uint64_t                                     requestId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    replyServiceResult(*ep, sender, requestId, removeModel(req.name, req.sessionId));
}

ServiceResult
    AgentEndpoint::setAccessPolicy(const std::string& accessPolicy, const std::string& sessionId) {
    return modelPermissions_.setAccessPolicy(accessPolicy, sessionId);
}
void AgentEndpoint::handlePermissionSet(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireSetAccessPolicy&                   req,
    uint64_t                                     requestId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    replyServiceResult(*ep, sender, requestId, setAccessPolicy(req.accessPolicy, req.sessionId));
    // 状态变更事件也会广播 (含本根的其他连接), 这里只保证发起方先拿到应答
}

void AgentEndpoint::handleHostToolRegister(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireHostToolRegister&                  req,
    uint64_t                                     requestId
) {
    hostTools_.handleRegister(sender, req, requestId);
}
void AgentEndpoint::handleHostToolUnregister(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireHostToolUnregister&                req,
    uint64_t                                     requestId
) {
    hostTools_.handleUnregister(sender, req, requestId);
}
void AgentEndpoint::handleGetAppendComponentInfo(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireGetAppendComponentInfo&            /*req*/,
    uint64_t                                     requestId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    auto a = agent();
    if (!a) {
        ep->replyFail(sender, requestId, WireReplyReason::InvalidState, "agent is not available");
        return;
    }
    std::vector<AppendComponentNotification> notifications;
    a->collectAppendComponentInfo(notifications);
    ep->replyOk(
        sender,
        requestId,
        io::replyDataAppendComponentsToJson(
            WireDataAppendComponents{.notifications = std::move(notifications)}
        )
    );
}

void AgentEndpoint::handlePluginDataUp(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WirePluginDataUp&                      req,
    uint64_t                                     requestId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    std::string topicErr;
    if (!agentxx::events::naming::validateReadableTopic(req.topic, &topicErr)
        || !agentxx::events::naming::isClientTopic(req.topic)) {
        XX_LOGW(
            "[agent_endpoint] plugin_data_up rejected: topic `{}` must be `agentxx.client.*` ({})",
            req.topic,
            topicErr
        );
        ep->replyFail(
            sender,
            requestId,
            WireReplyReason::InvalidArgs,
            fmt::format("topic `{}` must be `agentxx.client.*` ({})", req.topic, topicErr)
        );
        return;
    }
    auto a = agent();
    if (!a || !a->agentContext || !a->agentContext->bus) {
        XX_LOGW("[agent_endpoint] plugin_data_up dropped (no agent bus): {}", req.topic);
        ep->replyFail(
            sender,
            requestId,
            WireReplyReason::InvalidState,
            "agent bus is not available"
        );
        return;
    }
    // 对端缺失检测: client 插件数据在 agent 侧无同名插件时, 发布后将无订阅者
    if (req.topic.starts_with(agentxx::events::naming::kClientPluginDataPrefix)) {
        const auto rest = std::string_view{req.topic}.substr(
            agentxx::events::naming::kClientPluginDataPrefix.size()
        );
        const auto pluginName = rest.substr(0, rest.find('.'));
        if (a->agentContext->pluginManager && !pluginName.empty()
            && !a->agentContext->pluginManager->find(std::string{pluginName})) {
            auto  now = std::chrono::steady_clock::now();
            auto& at  = uplinkWarnAt_[std::string{pluginName}];
            if (at < now - kUplinkWarnCooldown) {
                at = now;
                XX_LOGW(
                    "[agent_endpoint] plugin_data_up from client: agent-side plugin `{}` not "
                    "loaded (topic `{}`, data will be dropped)",
                    pluginName,
                    req.topic
                );
            }
        }
    }
    auto bus   = a->agentContext->bus;
    auto topic = req.topic;
    auto data  = req.data;
    asio::co_spawn(
        bus->executor(),
        [bus, topic, data, requestId, sender, ep]() -> asio::awaitable<void> {
            bool        ok = false;
            std::string errmsg;
            co_await agentxx::util::catchErrorAsync(
                [&]() -> asio::awaitable<void> {
                    co_await bus->publish(topic, data);
                    ok = true;
                    co_return;
                },
                [&](std::string err) -> asio::awaitable<void> {
                    XX_LOGW(
                        "[agent_endpoint] publish client data to `{}` failed: {}",
                        topic,
                        err
                    );
                    errmsg = std::move(err);
                    co_return;
                }
            );
            asio::post(ep->executor(), [ep, sender, requestId, ok, errmsg] {
                if (ok) {
                    ep->replyOk(sender, requestId, utilxx_base::Json::object());
                } else {
                    ep->replyFail(sender, requestId, WireReplyReason::Internal, errmsg);
                }
            });
        },
        asio::detached
    );
}

void AgentEndpoint::routeSessionMessage(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    WireMessage                                  msg,
    uint64_t                                     requestId
) {
    std::visit(
        [&](auto&& m) {
            using T = std::decay_t<decltype(m)>;
            // 路由表与上面的 static_assert 保证 Session 路由的类型都在下面有分支
            if constexpr (WireRouteOf<T>::value != WireRoute::Session) {
                return;
            } else {
                const std::string sessionId = m.sessionId;
                if (sessionId.empty()) {
                    if (auto ep = endpoint_.lock()) {
                        ep->replyFail(
                            sender,
                            requestId,
                            WireReplyReason::InvalidArgs,
                            "sessionId is required"
                        );
                    }
                    return;
                }
                auto runtime = getOrCreateSession(sessionId);
                if (!runtime) {
                    if (auto ep = endpoint_.lock()) {
                        ep->replyFail(
                            sender,
                            requestId,
                            WireReplyReason::InvalidState,
                            "session runtime is not available"
                        );
                    }
                    return;
                }
                if constexpr (std::is_same_v<T, WireUserInput>) {
                    runtime->handleUserInput(sender, std::move(m), requestId);
                } else if constexpr (std::is_same_v<T, WireCancel>) {
                    runtime->handleCancel(sender, requestId);
                } else if constexpr (std::is_same_v<T, WireSelectModel>) {
                    runtime->handleSelectModel(sender, m, requestId);
                } else if constexpr (std::is_same_v<T, WireInterruptAndRunNext>) {
                    runtime->handleInterruptAndRunNext(sender, requestId);
                } else if constexpr (std::is_same_v<T, WireClearMessageQueue>) {
                    runtime->handleClearMessageQueue(sender, requestId);
                } else if constexpr (std::is_same_v<T, WireRemoveQueueItem>) {
                    runtime->handleRemoveQueueItem(sender, m, requestId);
                } else if constexpr (std::is_same_v<T, WireGetContext>) {
                    runtime->handleGetContext(sender, m, requestId);
                } else if constexpr (std::is_same_v<T, WireCompactContext>) {
                    runtime->handleCompactContext(sender, m, requestId);
                } else if constexpr (std::is_same_v<T, WireGetViewMessages>) {
                    runtime->handleGetViewMessages(sender, m, requestId);
                } else if constexpr (std::is_same_v<T, WireListDir>) {
                    runtime->handleListDir(sender, m, requestId);
                } else {
                    if (auto ep = endpoint_.lock()) {
                        ep->replyFail(
                            sender,
                            requestId,
                            WireReplyReason::Unsupported,
                            "unsupported session message"
                        );
                    }
                }
            }
        },
        std::move(msg)
    );
}

// ---------------------------------------------------------------------------
// AgentEndpoint: host tool 调用
// ---------------------------------------------------------------------------

void AgentEndpoint::addHostTools(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::vector<std::string>&              names
) {
    hostTools_.addTools(transport, names);
}
void AgentEndpoint::removeHostTools(const std::shared_ptr<AgentIOTransportBase>& transport) {
    hostTools_.removeTools(transport);
}
void AgentEndpoint::handleHostToolReply(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireReply&                             reply
) {
    hostTools_.handleReply(sender, reply);
}
asio::awaitable<std::string> AgentEndpoint::callHostToolAsync(
    std::string_view         name,
    const utilxx_base::Json& args,
    uint32_t                 timeoutSec
) {
    co_return co_await hostTools_.callAsync(name, args, timeoutSec);
}
void AgentEndpoint::notifyNoUiConnections() {
    sessions_.forEachRuntime([](SessionRuntime& rt) { rt.onUiConnectionsLost(); });
}
// ---------------------------------------------------------------------------
// HostEndpoint
// ---------------------------------------------------------------------------

std::shared_ptr<HostEndpoint>
    HostEndpoint::create(std::shared_ptr<AgentHost> host, EndpointConfig config) {
    auto endpoint = std::shared_ptr<HostEndpoint>(new HostEndpoint(std::move(host), config));
    auto hostPtr  = endpoint->host_.lock();
    endpoint->ioCtx_ = hostPtr ? hostPtr->ioCtx() : nullptr;
    endpoint->ex_ = endpoint->ioCtx_ ? endpoint->ioCtx_->get_executor() : asio::any_io_executor{};
    // 广播声明回调: 客户端的 broadcast_watch 可能先于插件声明到达
    if (hostPtr) {
        if (auto pluginHost = hostPtr->pluginHost()) {
            if (auto registry = pluginHost->broadcasts()) {
                std::weak_ptr<HostEndpoint> weakEndpoint = endpoint;
                registry->setDeclareCallback([weakEndpoint](std::string_view id) {
                    auto sp = weakEndpoint.lock();
                    if (!sp) {
                        return;
                    }
                    std::string name{id};
                    asio::post(sp->ex_, [sp, name = std::move(name)]() {
                        sp->onBroadcastDeclared(name);
                    });
                });
            }
        }
    }
    return endpoint;
}

HostEndpoint::HostEndpoint(std::shared_ptr<AgentHost> host, EndpointConfig config) :
    host_(std::move(host)),
    config_(config) {}

HostEndpoint::~HostEndpoint() {
    // 会话运行时的 asio 对象 (channel / 定时器) 必须比 io_context 先析构:
    // 释放前把驱动循环与它们的取消处理器都跑完 (ioCtx_ 还在, 所以 io_context 仍存活)
    shutdownSessionsAndDrain();
}

bool HostEndpoint::hasAliveUiConnection() const noexcept {
    return connections_.hasAliveUiConnection();
}
std::chrono::milliseconds
    HostEndpoint::interruptTimeoutOf(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    return connections_.interruptTimeoutOf(transport, config_.interruptTimeout);
}
size_t HostEndpoint::deltaBufferCapOf(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    return connections_.deltaBufferCapOf(transport, config_.deltaBufferCap);
}
bool HostEndpoint::isControlConnection(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    return connections_.isControl(transport);
}
std::vector<std::string>
    HostEndpoint::capabilitiesOf(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    return connections_.capabilitiesOf(transport);
}
std::shared_ptr<AgentEndpoint> HostEndpoint::findAgentEndpoint(const std::string& agentId) const {
    auto it = agents_.find(agentId);
    return it == agents_.end() ? nullptr : it->second;
}

std::shared_ptr<AgentEndpoint> HostEndpoint::getOrCreateAgentEndpoint(const std::string& agentId) {
    if (auto it = agents_.find(agentId); it != agents_.end()) {
        return it->second;
    }
    auto ep = std::make_shared<AgentEndpoint>(shared_from_this(), agentId);
    agents_.emplace(agentId, ep);
    if (auto host = host_.lock()) {
        if (auto a = host->findRoot(agentId)) {
            ep->setAgent(a);
        }
    }
    return ep;
}

// ---------------------------------------------------------------------------
// 根挂载/卸载
// ---------------------------------------------------------------------------

void HostEndpoint::onRootMounted(
    const std::shared_ptr<BaseAgent>& agent,
    const std::string&                agentId,
    const std::string&                name,
    const std::string&                owner,
    bool                              primary
) {
    WireAgentInfo info;
    info.agentId = agentId;
    info.name    = name;
    info.owner   = owner;
    info.primary = primary;
    agentInfos_[agentId] = info;

    auto ep = getOrCreateAgentEndpoint(agentId);
    ep->setAgent(agent);
    broadcastAgentList();
}

void HostEndpoint::onRootUnmounted(const std::string& agentId) {
    agentInfos_.erase(agentId);
    if (auto it = agents_.find(agentId); it != agents_.end()) {
        auto ep = it->second;
        agents_.erase(it);
        if (ep) {
            ep->shutdown();
        }
    }
    // 清掉所有连接对该根的关注项与 host tool 注册
    connections_.eraseFocusAgent(agentId);
    connections_.eraseHostTools(agentId);
    broadcastAgentList();
}

std::vector<WireAgentInfo> HostEndpoint::agentInfos() const {
    std::vector<WireAgentInfo> out;
    out.reserve(agentInfos_.size());
    for (const auto& [id, info] : agentInfos_) {
        out.push_back(info);
    }
    return out;
}

size_t HostEndpoint::sessionCount() const {
    size_t total = 0;
    for (const auto& [agentId, ep] : agents_) {
        (void)agentId;
        if (ep) {
            total += ep->sessionCount();
        }
    }
    return total;
}

size_t HostEndpoint::addSessionEventObserver(SessionEventObserver observer) {
    return fanout_.addObserver(std::move(observer));
}
void HostEndpoint::removeSessionEventObserver(size_t id) {
    fanout_.removeObserver(id);
}
void HostEndpoint::broadcastAgentList() {
    WireAgentList list;
    list.agents = agentInfos();
    publishHost(WireMessage{std::move(list)});
}

void HostEndpoint::sendAgentListTo(const std::shared_ptr<AgentIOTransportBase>& transport) {
    WireAgentList list;
    list.agents = agentInfos();
    sendOnConnection(transport, WireMessage{std::move(list)});
}

// ---------------------------------------------------------------------------
// 连接服务
// ---------------------------------------------------------------------------

asio::awaitable<void>
    HostEndpoint::serveTransport(std::shared_ptr<AgentIOTransportBase> transport, ServeOptions options) {
    if (!transport) {
        co_return;
    }
    connections_.add(
        transport,
        options.role,
        options.interruptTimeout,
        options.deltaBufferCap
    );

    if (options.firstMessage.has_value()) {
        onConnectionMessage(transport, std::move(options.firstMessage.value()));
    }

    co_await serveConnection(transport);
    co_return;
}
void HostEndpoint::onConnectionClosed(const std::shared_ptr<AgentIOTransportBase>& transport) {
    onDisconnect(transport);
}
void HostEndpoint::onDisconnect(const std::shared_ptr<AgentIOTransportBase>& transport) {
    if (!transport) {
        return;
    }
    auto* state = connections_.find(transport);
    if (state == nullptr) {
        return;
    }
    // 该连接注册的 host tool 随连接一起消失
    auto host = host_.lock();
    for (const auto& [agentId, names] : state->hostTools) {
        if (auto a = host ? host->findRoot(agentId) : nullptr) {
            if (a && a->agentContext && a->agentContext->toolRegistry) {
                for (const auto& name : names) {
                    a->agentContext->toolRegistry->unregisterTool(name);
                }
            }
        }
    }
    unsubscribeBroadcasts(*state);
    // 受检订阅模块: 连接断开时在它关注过的每个会话里断开这条记录
    // - 先记下会话地址: 回调可能改连接表
    std::vector<std::pair<std::string, std::string>> focused;
    focused.reserve(state->focuses.size());
    for (const auto& [key, focus] : state->focuses) {
        (void)focus;
        focused.emplace_back(key.agentId, key.sessionId);
    }
    // 一条记录装下这条连接的全部状态: 删一次就清掉关注集与广播订阅
    connections_.remove(transport);
    for (const auto& [agentId, sessionId] : focused) {
        if (auto aep = findAgentEndpoint(agentId)) {
            if (auto rt = aep->findSession(sessionId)) {
                rt->onFocusDetached(transport);
            }
        }
    }

    // 全部界面连接都断了: 打开的会话运行时按配置进入宽限期
    if (!hasAliveUiConnection()) {
        for (auto& [agentId, ep] : agents_) {
            if (!ep) {
                continue;
            }
            ep->notifyNoUiConnections();
        }
    }
}
void HostEndpoint::replyOk(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    uint64_t                                     requestId,
    utilxx_base::Json                            data
) {
    fanout_.replyOk(transport, requestId, std::move(data));
}
void HostEndpoint::replyFail(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    uint64_t                                     requestId,
    std::string_view                             reason,
    std::string                                  error,
    utilxx_base::Json                            data
) {
    fanout_.replyFail(transport, requestId, reason, std::move(error), std::move(data));
}
bool HostEndpoint::publishSession(
    const std::string& agentId,
    const std::string& sessionId,
    WireMessage        msg
) {
    return fanout_.publishSession(agentId, sessionId, std::move(msg));
}
bool HostEndpoint::publishAgent(const std::string& agentId, WireMessage msg) {
    (void)agentId;
    return fanout_.publishAll(std::move(msg));
}
bool HostEndpoint::publishHost(WireMessage msg) {
    return fanout_.publishAll(std::move(msg));
}
void HostEndpoint::publishSessionSyncAll(
    const std::string& agentId,
    const std::string& sessionId
) {
    auto ep = findAgentEndpoint(agentId);
    if (!ep) {
        return;
    }
    auto runtime = ep->findSession(sessionId);
    if (!runtime) {
        return;
    }
    connections_.forEachFocused(
        agentId,
        sessionId,
        [&](const std::shared_ptr<AgentIOTransportBase>& transport, const FocusState& focus) {
            if (!transport || !transport->alive() || !connections_.isHandshaken(transport)) {
                return;
            }
            runtime->sendSyncTo(transport, focus.historyTail);
        }
    );
}
// ---------------------------------------------------------------------------
// 关注集合
// ---------------------------------------------------------------------------

void HostEndpoint::focusSession(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId,
    const std::string&                           sessionId,
    int32_t                                      historyTail
) {
    if (!transport || !connections_.contains(transport)) {
        return;
    }
    connections_.setFocus(transport, agentId, sessionId, historyTail);
}
void HostEndpoint::unfocusSession(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId,
    const std::string&                           sessionId
) {
    connections_.eraseFocus(transport, agentId, sessionId);
    // 受检订阅模块: 取消关注在这条连接的订阅记录里断开
    if (auto ep = findAgentEndpoint(agentId)) {
        if (auto rt = ep->findSession(sessionId)) {
            rt->onFocusDetached(transport);
        }
    }
}
bool HostEndpoint::isFocused(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId,
    const std::string&                           sessionId
) const {
    return connections_.isFocused(transport, agentId, sessionId);
}
bool HostEndpoint::focusesAnySessionOf(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId
) const {
    return connections_.focusesAnyOf(transport, agentId);
}
bool HostEndpoint::hasSessionFocus(const std::string& agentId, const std::string& sessionId) const {
    bool focused = false;
    connections_.forEachFocused(
        agentId,
        sessionId,
        [&](const std::shared_ptr<AgentIOTransportBase>& transport, const FocusState&) {
            if (!focused && transport && transport->alive()) {
                focused = true;
            }
        }
    );
    if (focused) {
        return true;
    }
    const auto key = std::make_pair(agentId, sessionId);
    for (const auto& [owner, sessions] : pluginSessionFocus_) {
        (void)owner;
        if (sessions.contains(key)) {
            return true;
        }
    }
    return false;
}

void HostEndpoint::addPluginSessionFocus(
    const std::string& owner,
    const std::string& agentId,
    const std::string& sessionId
) {
    if (owner.empty() || agentId.empty() || sessionId.empty()) {
        return;
    }
    pluginSessionFocus_[owner].emplace(agentId, sessionId);
}

void HostEndpoint::removePluginSessionFocus(
    const std::string& owner,
    const std::string& agentId,
    const std::string& sessionId
) {
    auto it = pluginSessionFocus_.find(owner);
    if (it == pluginSessionFocus_.end()) {
        return;
    }
    it->second.erase(std::make_pair(agentId, sessionId));
    if (it->second.empty()) {
        pluginSessionFocus_.erase(it);
    }
}

void HostEndpoint::clearPluginSessionFocus(std::string_view owner) {
    if (owner.empty()) {
        return;
    }
    pluginSessionFocus_.erase(owner);
}
// ---------------------------------------------------------------------------
// 消息路由
// ---------------------------------------------------------------------------

void HostEndpoint::sendConnectionError(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    std::string_view                             code,
    std::string                                  message
) {
    sendOnConnection(transport, WireMessage{WireError{std::string{code}, std::move(message)}});
}

void HostEndpoint::onConnectionMessage(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    WireMessage                                  msg
) {
    auto* state = connections_.find(transport);
    if (state == nullptr) {
        return;
    }
    const bool handshaken = state->handshaken;

    // 握手完成前只接受 hello
    if (!handshaken && !std::holds_alternative<WireHello>(msg)) {
        XX_LOGW("[host_endpoint] reject business message before handshake");
        const uint64_t requestId = wireReqIdOf(msg);
        if (requestId != 0) {
            replyFail(transport, requestId, WireReplyReason::InvalidState, "handshake not completed");
        }
        sendConnectionError(
            transport,
            WireErrorCode::NotHandshaken,
            "handshake not completed for this connection; send hello first"
        );
        return;
    }

    // 应答 (客户端对 host_tool_call 的回话)
    if (const auto* reply = std::get_if<WireReply>(&msg)) {
        handleHostToolReply(transport, *reply);
        return;
    }

    std::visit(
        [&](auto&& m) {
            using T = std::decay_t<decltype(m)>;
            if constexpr (WireRouteOf<T>::value == WireRoute::Host) {
                // WireReply 已在上方提前接走
                if constexpr (std::is_same_v<T, WireHello>) {
                    handleHello(transport, m);
                } else if constexpr (std::is_same_v<T, WireBroadcastWatch>) {
                    handleBroadcastWatch(transport, m);
                } else if constexpr (std::is_same_v<T, WireSessionFocus>) {
                    handleSessionFocus(transport, m);
                } else if constexpr (std::is_same_v<T, WireSessionUnfocus>) {
                    handleSessionUnfocus(transport, m);
                } else if constexpr (std::is_same_v<T, WireInterruptResponse>) {
                    handleInterruptResponse(transport, m);
                }
            } else if constexpr (
                WireRouteOf<T>::value == WireRoute::Agent
                || WireRouteOf<T>::value == WireRoute::Session
            ) {
                const std::string agentId = m.agentId;
                const uint64_t    requestId   = m.requestId;
                auto              ep      = agentId.empty() ? nullptr : findAgentEndpoint(agentId);
                if (!ep) {
                    replyFail(
                        transport,
                        requestId,
                        WireReplyReason::AgentNotFound,
                        fmt::format("agent '{}' is not mounted", agentId)
                    );
                    return;
                }
                if constexpr (WireRouteOf<T>::value == WireRoute::Session) {
                    ep->routeSessionMessage(transport, WireMessage{std::forward<T>(m)}, requestId);
                } else if constexpr (std::is_same_v<T, WireListSessions>) {
                    ep->handleListSessions(transport, m, requestId);
                } else if constexpr (std::is_same_v<T, WireRenameSession>) {
                    ep->handleRenameSession(transport, m, requestId);
                } else if constexpr (std::is_same_v<T, WireModelAdd>) {
                    ep->handleModelAdd(transport, m, requestId);
                } else if constexpr (std::is_same_v<T, WireModelRemove>) {
                    ep->handleModelRemove(transport, m, requestId);
                } else if constexpr (std::is_same_v<T, WireSetAccessPolicy>) {
                    ep->handlePermissionSet(transport, m, requestId);
                } else if constexpr (std::is_same_v<T, WireHostToolRegister>) {
                    ep->handleHostToolRegister(transport, m, requestId);
                } else if constexpr (std::is_same_v<T, WireHostToolUnregister>) {
                    ep->handleHostToolUnregister(transport, m, requestId);
                } else if constexpr (std::is_same_v<T, WireGetAppendComponentInfo>) {
                    ep->handleGetAppendComponentInfo(transport, m, requestId);
                } else if constexpr (std::is_same_v<T, WirePluginDataUp>) {
                    ep->handlePluginDataUp(transport, m, requestId);
                }
            } else {
                // 客户端不该发的下行消息: 记日志丢弃
                XX_LOGD("[host_endpoint] ignore unexpected message from client");
            }
        },
        std::move(msg)
    );
}

void HostEndpoint::handleHello(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const WireHello&                             hello
) {
    auto* state = connections_.find(transport);
    if (state == nullptr) {
        return;
    }

    // 协议版本协商: 两侧都可能过时, 都要明确拒绝, 不静默降级
    const auto versionCheck = WireProtocol::checkVersion(hello.protocolVersion);
    if (versionCheck != WireProtocol::VersionCheck::Ok) {
        const std::string reason
            = WireProtocol::versionRejectReason(versionCheck, hello.protocolVersion);
        WireHelloAck reject;
        reject.ok              = false;
        reject.error           = reason;
        reject.protocolVersion = WireProtocol::kVersion;
        reject.capabilities    = serverWireCapabilities();
        transport->setStage(
            WireConnectionStage::Unhandshaken,
            "hello rejected: protocol version out of range"
        );
        // 先回应答再记日志: 连接上挂有日志转发时, 警告会作为 WireLog 抢先发出
        // (日志经后台线程转发), 对端等的是 hello ack 却先收到日志
        sendOnConnection(transport, WireMessage{std::move(reject)});
        XX_LOGW(
            "[host_endpoint] hello rejected: client protocol version {} out of range [{}, {}] ({})",
            hello.protocolVersion,
            WireProtocol::kMinVersion,
            WireProtocol::kVersion,
            reason
        );
        return;
    }

    state->capabilities = hello.capabilities;
    state->handshaken   = true;
    transport->setStage(WireConnectionStage::Ready, "hello accepted");

    WireHelloAck ack;
    ack.ok              = true;
    ack.protocolVersion = WireProtocol::kVersion;
    ack.capabilities    = serverWireCapabilities();
    ack.deviceId        = utilxx::getDeviceId();
    ack.plugins         = loadedPluginInfos();
    ack.agents          = agentInfos();
    if (state->hasCapability(WireProtocol::kCapHostTools)) {
        ack.capabilities.push_back(std::string{WireProtocol::kCapHostTools});
    }
    sendOnConnection(transport, WireMessage{std::move(ack)});

    // 待处理中断全量列表: 新接入的连接拿到当前列表 (计数与列表弹窗据此显示)
    if (auto host = host_.lock()) {
        sendOnConnection(transport, WireMessage{host->interrupts().listMessage()});
    }

    // 主程序约定事件: server_plugins 与 client_attached
    if (auto host = host_.lock()) {
        if (auto bus = host->hostBus()) {
            utilxx_base::Json pluginInfos = utilxx_base::Json::array();
            for (const auto& p : ack.plugins) {
                pluginInfos.push_back(io::wirePluginInfoToJson(p));
            }
            publishHostEvent(
                bus,
                kEventServerPlugins,
                utilxx_base::Json{{"plugins", pluginInfos}}.dump()
            );
            publishHostEvent(bus, kEventClientAttached, utilxx_base::Json::object().dump());
        }
    }
}

std::vector<WirePluginInfo> HostEndpoint::loadedPluginInfos() const {
    std::vector<WirePluginInfo> out;
    auto                        host = host_.lock();
    if (!host) {
        return out;
    }
    auto pluginHost = host->pluginHost();
    if (!pluginHost) {
        return out;
    }
    for (const auto& p : pluginHost->list()) {
        WirePluginInfo info{.name = p.name, .version = p.version};
        info.interfaces = p.requiredInterfaces;
        for (const auto& n : p.optionalInterfaces) {
            info.interfaces.push_back(n);
        }
        out.push_back(std::move(info));
    }
    return out;
}

void HostEndpoint::handleSessionFocus(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const WireSessionFocus&                      req
) {
    if (req.agentId.empty() || req.sessionId.empty()) {
        replyFail(
            transport,
            req.requestId,
            WireReplyReason::InvalidArgs,
            "session_focus requires agentId and sessionId"
        );
        return;
    }
    auto ep = findAgentEndpoint(req.agentId);
    if (!ep) {
        replyFail(
            transport,
            req.requestId,
            WireReplyReason::AgentNotFound,
            fmt::format("agent '{}' is not mounted", req.agentId)
        );
        return;
    }
    const bool firstOfAgent = !focusesAnySessionOf(transport, req.agentId);
    focusSession(transport, req.agentId, req.sessionId, req.historyTail);

    auto runtime = ep->getOrCreateSession(req.sessionId);
    if (!runtime) {
        replyFail(transport, req.requestId, WireReplyReason::InvalidState, "session is not available");
        return;
    }
    // 先回应答 (带 workDir 与标题), 再推该会话的状态
    WireDataFocus data;
    data.title = runtime->currentTitle();
    if (auto a = ep->agent(); a && a->agentContext) {
        data.workDir = a->agentContext->getSessionWorkDir(req.sessionId);
    }
    replyOk(transport, req.requestId, io::replyDataFocusToJson(data));
    // 推状态前先等会话对象加载完: 展示历史还在从会话库读, 没读完就推会把空会话
    // 当成结果 (新建会话时本来就是空的, 照样回一份空同步让客户端清掉上一条会话)
    asio::co_spawn(
        ex_,
        [weakHost = weak_from_this(), runtime, transport, req, firstOfAgent]()
            -> asio::awaitable<void> {
            co_await runtime->awaitSessionLoaded();
            auto host = weakHost.lock();
            // 等待期间连接可能已断开或不再关注该会话; 运行时已停也不再推
            if (!host || runtime->stopped()
                || !host->isFocused(transport, req.agentId, req.sessionId)) {
                co_return;
            }
            runtime->sendFocusState(transport, req, firstOfAgent);
        },
        asio::detached
    );
}

void HostEndpoint::handleSessionUnfocus(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const WireSessionUnfocus&                    req
) {
    unfocusSession(transport, req.agentId, req.sessionId);
    replyOk(transport, req.requestId);
}

void HostEndpoint::handleHostToolReply(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const WireReply&                             reply
) {    auto it = pendingHostToolAgent_.find(static_cast<int64_t>(reply.requestId));
    if (it == pendingHostToolAgent_.end()) {
        return;
    }
    if (auto ep = findAgentEndpoint(it->second)) {
        ep->handleHostToolReply(transport, reply);
    }
}

// ---------------------------------------------------------------------------
// 待处理中断应答 (Host 级: 容器待处理中断表定位)
// ---------------------------------------------------------------------------

void HostEndpoint::handleInterruptResponse(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const WireInterruptResponse&                 req
) {
    auto host = host_.lock();
    if (!host) {
        replyFail(transport, req.requestId, WireReplyReason::Internal, "agent host is gone");
        return;
    }
    // 客户端发值对象 (控件 id → 值); 旧形态 {"values": {...}} 也展开成值对象
    utilxx_base::Json values = utilxx_base::Json::object();
    if (req.result.is_object()) {
        if (req.result.contains("values") && req.result["values"].is_object()) {
            values = req.result["values"];
        } else {
            values = req.result;
        }
    }
    PendingInterruptStatus status = PendingInterruptStatus::Pending;
    if (host->interrupts().resolve(
            req.agentId,
            req.sessionId,
            req.interruptId,
            std::move(values),
            req.canceled,
            &status
        )) {
        replyOk(transport, req.requestId);
        return;
    }
    // 已处理 / 已失效 / 不存在: 失败应答带上当前状态与最新全量列表
    utilxx_base::Json data = utilxx_base::Json::object();
    data["status"]         = std::string{pendingInterruptStatusText(status)};
    data["pending"]        = io::toJson(host->interrupts().listMessage());
    replyFail(
        transport,
        req.requestId,
        WireReplyReason::InterruptNotFound,
        fmt::format(
            "interrupt #{} is {} (already handled or no longer pending)",
            req.interruptId,
            pendingInterruptStatusText(status)
        ),
        std::move(data)
    );
}

// ---------------------------------------------------------------------------
// 进程级广播订阅
// ---------------------------------------------------------------------------


void HostEndpoint::submitLocalMessage(WireMessage msg, uint64_t requestId) {
    // 会话运行时只在容器 io 线程上访问: 调用方在其它线程时先投递过去，
    // 已在 io 线程上时当场执行
    if (ioCtx_ && !ioCtx_->get_executor().running_in_this_thread()) {
        auto self = shared_from_this();
        asio::post(
            ioCtx_->get_executor(),
            [self, msg = std::move(msg), requestId]() mutable {
                self->submitLocalMessage(std::move(msg), requestId);
            }
        );
        return;
    }
    std::string agentId = "root";
    std::string sessionId;
    std::visit(
        [&](const auto& m) {
            if constexpr (requires { m.agentId; }) {
                if (!m.agentId.empty()) {
                    agentId = m.agentId;
                }
            }
            if constexpr (requires { m.sessionId; }) {
                sessionId = m.sessionId;
            }
        },
        msg
    );
    if (sessionId.empty()) {
        return;
    }
    auto ep = findAgentEndpoint(agentId);
    if (!ep) {
        return;
    }
    ep->routeSessionMessage(nullptr, std::move(msg), requestId);
}

void HostEndpoint::shutdownSessions() {
    for (auto& [agentId, ep] : agents_) {
        if (ep) {
            ep->stopSessions();
        }
    }
}

void HostEndpoint::shutdownSessionsAndDrain(std::chrono::milliseconds timeout) {
    shutdownSessions();
    if (!ioCtx_) {
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (ioCtx_->stopped()) {
            ioCtx_->restart();
        }
        const bool ran = ioCtx_->poll_one() > 0;
        // 驱动循环已退出 (running_ == false) 且没有别的就绪处理器: 会话运行时的
        // channel 接收协程与定时器取消回调也都跑完了, 不会再持有引用到 io_context 析构
        if (!hasRunningSessions() && !ran) {
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            XX_LOGW(
                "[host_endpoint] session runtimes did not stop within {} ms",
                timeout.count()
            );
            break;
        }
        if (!ran) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }
}

void HostEndpoint::shutdownSession(const std::string& agentId, const std::string& sessionId) {
    if (auto ep = findAgentEndpoint(agentId)) {
        ep->stopSession(sessionId);
    }
}

void AgentEndpoint::stopSession(const std::string& sessionId) {
    sessions_.stopSession(sessionId);
}
bool AgentEndpoint::sessionBusy(const std::string& sessionId) const {
    auto rt = sessions_.find(sessionId);
    return rt ? !rt->idle() : false;
}
std::optional<std::chrono::steady_clock::time_point>
    AgentEndpoint::sessionLastActiveAt(const std::string& sessionId) const {
    auto rt = sessions_.find(sessionId);
    if (!rt) {
        return std::nullopt;
    }
    return rt->lastActiveAt();
}
void AgentEndpoint::stopSessions() {
    sessions_.stopAll();
}
bool AgentEndpoint::hasActiveWork() const {
    return sessions_.hasActiveWork();
}
bool AgentEndpoint::hasRunningSessions() const {
    return sessions_.hasRunningSessions();
}
bool HostEndpoint::hasActiveWork() const {
    for (const auto& [agentId, ep] : agents_) {
        (void)agentId;
        if (ep && ep->hasActiveWork()) {
            return true;
        }
    }
    return false;
}

bool HostEndpoint::hasRunningSessions() const {
    for (const auto& [agentId, ep] : agents_) {
        (void)agentId;
        if (ep && ep->hasRunningSessions()) {
            return true;
        }
    }
    return false;
}

int64_t HostEndpoint::allocateHostToolCallId() {
    return nextHostToolCallId_++;
}

void HostEndpoint::registerHostToolPending(int64_t callId, const std::string& agentId) {
    pendingHostToolAgent_[callId] = agentId;
}

void HostEndpoint::unregisterHostToolPending(int64_t callId) {
    pendingHostToolAgent_.erase(callId);
}

std::shared_ptr<AgentIOTransportBase>
    HostEndpoint::findHostToolTransport(const std::string& agentId, std::string_view name) const {
    return connections_.findHostToolTransport(agentId, name);
}

std::vector<std::string>& HostEndpoint::hostToolsOf(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId
) {
    return connections_.hostToolsOf(transport, agentId);
}

std::vector<std::string>* HostEndpoint::findHostTools(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId
) {
    return connections_.findHostTools(transport, agentId);
}

std::shared_ptr<SessionRuntime>
    HostEndpoint::findSessionRuntime(const std::string& agentId, const std::string& sessionId) const {
    auto ep = findAgentEndpoint(agentId);
    if (!ep) {
        return nullptr;
    }
    return ep->findSession(sessionId);
}
} // namespace agent
} // namespace agentxx
