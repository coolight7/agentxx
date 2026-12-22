#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/model_wire.h"
#include "agentxx/event/naming.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config_writer.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/session_store.h"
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
constexpr std::string_view kEvtClientAttached = agentxx::events::Topic::HostClientAttached;
constexpr std::string_view kEvtServerPlugins  = agentxx::events::Topic::HostServerPlugins;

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

AGENTXX_WIRE_ROUTE(WireListSessions, Agent);
AGENTXX_WIRE_ROUTE(WireRenameSession, Agent);
AGENTXX_WIRE_ROUTE(WireModelAdd, Agent);
AGENTXX_WIRE_ROUTE(WireModelRemove, Agent);
AGENTXX_WIRE_ROUTE(WirePermissionSet, Agent);
AGENTXX_WIRE_ROUTE(WireHostToolRegister, Agent);
AGENTXX_WIRE_ROUTE(WireHostToolUnregister, Agent);
AGENTXX_WIRE_ROUTE(WirePluginDataUp, Agent);
AGENTXX_WIRE_ROUTE(WireGetAppendComponentInfo, Agent);

AGENTXX_WIRE_ROUTE(WireUserInput, Session);
AGENTXX_WIRE_ROUTE(WireCancel, Session);
AGENTXX_WIRE_ROUTE(WireSelectModel, Session);
AGENTXX_WIRE_ROUTE(WireInterruptResponse, Session);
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
AGENTXX_WIRE_ROUTE(WireInterruptRequest, Ignore);
AGENTXX_WIRE_ROUTE(WireInterruptExpired, Ignore);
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
           || std::is_same_v<T, WireSessionUnfocus>;
}

template<typename T>
constexpr bool isAgentWireHandler() {
    return std::is_same_v<T, WireListSessions> || std::is_same_v<T, WireRenameSession>
           || std::is_same_v<T, WireModelAdd> || std::is_same_v<T, WireModelRemove>
           || std::is_same_v<T, WirePermissionSet> || std::is_same_v<T, WireHostToolRegister>
           || std::is_same_v<T, WireHostToolUnregister>
           || std::is_same_v<T, WireGetAppendComponentInfo>
           || std::is_same_v<T, WirePluginDataUp>;
}

template<typename T>
constexpr bool isSessionWireHandler() {
    return std::is_same_v<T, WireUserInput> || std::is_same_v<T, WireCancel>
           || std::is_same_v<T, WireSelectModel> || std::is_same_v<T, WireInterruptResponse>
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
WireDataSessionList listSessionsFor(const WireListSessions& req, SessionStore& store) {
    auto sumBytes = [](const std::vector<SessionInfo>& sessions) -> uint64_t {
        uint64_t total = 0;
        for (const auto& item : sessions) {
            total += item.storeBytes;
        }
        return total;
    };
    WireDataSessionList out;
    if (!req.keyword.empty()) {
        auto                     hits = store.searchSessions(req.keyword, req.limit);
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
        return out;
    }
    if (req.limit > 0) {
        auto p         = store.listSessionsPage(req.beforeMs, req.beforeId, req.limit);
        out.sessions   = std::move(p.sessions);
        out.totalCount = p.totalCount;
        out.hasMore    = p.hasMore;
        out.totalBytes = sumBytes(out.sessions);
        return out;
    }
    out.sessions   = store.listSessions();
    out.totalBytes = sumBytes(out.sessions);
    out.totalCount = out.sessions.size();
    out.hasMore    = false;
    return out;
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
            if constexpr (requires { m.reqId; }) {
                return static_cast<uint64_t>(m.reqId);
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
    uint64_t                                     reqId,
    ServiceResult                                result
) {
    if (result.ok) {
        host.replyOk(sender, reqId, std::move(result.data));
    } else {
        host.replyFail(
            sender,
            reqId,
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

AgentEndpoint::~AgentEndpoint() {
    // 先请求停止本根的会话运行时: 驱动协程持有运行时的强引用, 端点先销毁也不会让它失效
    for (auto& [sid, rt] : sessions_) {
        (void)sid;
        if (rt) {
            rt->stop();
        }
    }
}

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
    if (auto it = sessions_.find(sessionId); it != sessions_.end()) {
        if (it->second && !it->second->stopped()) {
            return it->second;
        }
        // 已停止的运行时不能再用: 移出登记表 (驱动循环可能还没退出, 先留在退役列表)
        if (it->second) {
            retiredSessions_.push_back(std::move(it->second));
        }
        sessions_.erase(it);
    }
    auto hostEndpoint = endpoint_.lock();
    if (!hostEndpoint) {
        return nullptr;
    }
    const auto& cfg = hostEndpoint->config();
    SessionRuntime::Config sc = cfg;
    auto runtime = std::make_shared<SessionRuntime>(
        hostEndpoint->executor(),
        weak_from_this(),
        agentId_,
        sessionId,
        sc
    );
    sessions_.emplace(sessionId, runtime);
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
}

std::shared_ptr<SessionRuntime> AgentEndpoint::findSession(const std::string& sessionId) const {
    auto it = sessions_.find(sessionId);
    return it == sessions_.end() ? nullptr : it->second;
}

void AgentEndpoint::shutdown() {
    auto runtimes = std::move(sessions_);
    sessions_.clear();
    for (auto& [sid, rt] : runtimes) {
        (void)sid;
        if (rt) {
            rt->stop();
            retiredSessions_.push_back(std::move(rt));
        }
    }
    // 退订总线
    auto a = agent_.lock();
    auto bus = (a && a->agentContext) ? a->agentContext->bus : nullptr;
    if (bus) {
        if (pluginSubId_ != 0) {
            bus->unlistenPrefix(pluginSubId_);
        }
        if (hostSubId_ != 0) {
            bus->unlistenPrefix(hostSubId_);
        }
        if (fullAuthSubId_ != 0) {
            bus->get<events::EventPermissionFullAuthChanged>(events::Topic::PermissionFullAuth)
                .unsubscribe(fullAuthSubId_);
        }
    }
    pluginSubId_   = 0;
    hostSubId_     = 0;
    fullAuthSubId_ = 0;
    busSubscribed_ = false;
    // 还没应答的 host tool 调用一并失败掉
    for (auto& [id, pending] : pendingHostToolCalls_) {
        if (pending.ch) {
            WireReply failed;
            failed.reqId  = static_cast<uint64_t>(id);
            failed.ok     = false;
            failed.reason = std::string{WireReplyReason::InvalidState};
            failed.error  = "agent endpoint is shutting down";
            pending.ch->try_send(utilxx_base::AsioErrorCode{}, std::move(failed));
        }
    }
    pendingHostToolCalls_.clear();
}

void AgentEndpoint::publishAgent(WireMessage msg) {
    if (auto ep = endpoint_.lock()) {
        ep->publishAgent(agentId_, std::move(msg));
    }
}

agentxx::middleware::PermissionMiddlewareHandle* AgentEndpoint::permissionMiddleware() const {
    auto a = agent();
    if (!a || !a->agentContext || !a->agentContext->middlewareHandleContext) {
        return nullptr;
    }
    for (auto& handle : a->agentContext->middlewareHandleContext->handles) {
        if (auto* permission
            = dynamic_cast<agentxx::middleware::PermissionMiddlewareHandle*>(handle.get())) {
            return permission;
        }
    }
    return nullptr;
}

bool AgentEndpoint::hasPermissionMiddleware() const {
    return permissionMiddleware() != nullptr;
}

WirePermissionState AgentEndpoint::permissionStateSnapshot() const {
    WirePermissionState state;
    state.agentId  = agentId_;
    auto* permission = permissionMiddleware();
    state.fullAuth = permission != nullptr && permission->isFullAuthorized();
    return state;
}

void AgentEndpoint::subscribePermissionEvents(
    const std::shared_ptr<agentxx::events::EventBus>& bus
) {
    if (!bus) {
        return;
    }
    auto self = shared_from_this();
    fullAuthSubId_
        = bus->get<events::EventPermissionFullAuthChanged>(events::Topic::PermissionFullAuth)
              .subscribe(
                  [weakSelf = std::weak_ptr<AgentEndpoint>{self}](
                      const events::EventPermissionFullAuthChanged& evt
                  ) -> asio::awaitable<void> {
                      auto sp = weakSelf.lock();
                      if (!sp) {
                          co_return;
                      }
                      auto hostEndpoint = sp->endpoint_.lock();
                      if (!hostEndpoint) {
                          co_return;
                      }
                      asio::post(
                          hostEndpoint->executor(),
                          [sp, fullAuth = evt.fullAuth] {
                              sp->publishAgent(WirePermissionState{
                                  .agentId  = sp->agentId_,
                                  .fullAuth = fullAuth,
                              });
                          }
                      );
                      co_return;
                  }
              );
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

    subscribePermissionEvents(bus);

    // 发布主程序约定事件 client_attached: 双端插件据此重发当前状态快照
    publishHostEvent(
        bus,
        kEvtClientAttached,
        fmt::format(R"_({{"agentId":"{}"}})_", agentId_)
    );
}

void AgentEndpoint::sendAgentState(const std::shared_ptr<AgentIOTransportBase>& transport) {
    sendModelList(transport);
    if (hasPermissionMiddleware()) {
        auto state = permissionStateSnapshot();
        if (auto ep = endpoint_.lock(); ep && transport) {
            ep->sendToConnection(transport, WireMessage{state});
        }
    }
}

WireModelList AgentEndpoint::modelListSnapshot() const {
    WireModelList list;
    list.agentId = agentId_;
    auto a       = agent();
    if (a && a->agentContext && a->agentContext->agentConfig) {
        for (const auto& [name, mc] : a->agentContext->agentConfig->availableModels) {
            list.models.push_back(name);
            list.capabilities.push_back(ModelCapabilityInfo{
                .name       = name,
                .imageInput = mc.imageInput,
                .audioInput = mc.audioInput,
                .videoInput = mc.videoInput,
            });
        }
    }
    return list;
}

std::string AgentEndpoint::currentModelOf(const std::string& sessionId) const {
    auto a = agent();
    return a ? a->getCurrentModelName(sessionId) : std::string{};
}

void AgentEndpoint::sendModelList(const std::shared_ptr<AgentIOTransportBase>& transport) {
    auto list = modelListSnapshot();
    if (transport) {
        if (auto ep = endpoint_.lock()) {
            ep->sendToConnection(transport, WireMessage{std::move(list)});
        }
        return;
    }
    publishAgent(WireMessage{std::move(list)});
}

// ---------------------------------------------------------------------------
// AgentEndpoint: agent 级请求
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// AgentEndpoint: 直接服务接口 (控制面命令用)
// ---------------------------------------------------------------------------

asio::awaitable<ServiceResult> AgentEndpoint::listSessions(
    const std::string& keyword,
    int64_t            beforeMs,
    const std::string& beforeId,
    uint32_t           limit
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
    bool               ok = false;
    WireDataSessionList data;
    std::string        errmsg;
    co_await agentxx::util::catchErrorAsync(
        [&]() -> asio::awaitable<void> {
            if (a->agentContext->threadPool) {
                data = co_await utilxx::offloadAsync<WireDataSessionList>(
                    *a->agentContext->threadPool,
                    [sessionStore, req]() -> asio::awaitable<WireDataSessionList> {
                        co_return listSessionsFor(req, *sessionStore);
                    }
                );
            } else {
                data = listSessionsFor(req, *sessionStore);
            }
            ok = true;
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
    uint64_t                                     reqId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    auto self = shared_from_this();
    asio::co_spawn(
        ep->executor(),
        [self, req, reqId, sender, ep]() -> asio::awaitable<void> {
            auto result
                = co_await self->listSessions(req.keyword, req.beforeMs, req.beforeId, req.limit);
            replyServiceResult(*ep, sender, reqId, std::move(result));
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
    if (!store->setSessionTitle(sessionId, normalized)) {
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
    uint64_t                                     reqId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    replyServiceResult(*ep, sender, reqId, renameSession(req.sessionId, req.title));
}

ServiceResult AgentEndpoint::addModel(const ModelConfig& mc, const std::string& sessionId) {
    auto a = agent();
    if (!a || !a->agentContext || !a->agentContext->agentConfig) {
        return ServiceResult::failure(WireReplyReason::InvalidState, "agent is not ready");
    }
    auto                               cfg = a->agentContext->agentConfig;
    std::set<std::string, std::less<>> existing;
    for (const auto& entry : cfg->availableModels) {
        existing.insert(entry.first);
    }
    if (auto check = validateNewModelConfig(mc, existing); !check.has_value()) {
        return ServiceResult::failure(WireReplyReason::InvalidArgs, check.error());
    }
    // 先写入磁盘再注册: 写盘失败时不注册, 避免"本次可用、重启后消失"的半生效状态
    const std::string configPath = modelConfigYamlPath(cfg->dataDir);
    if (auto written = appendModelConfigToYamlFile(configPath, mc); !written.has_value()) {
        XX_LOGE("[model] add model '{}' failed: {}", mc.name, written.error());
        return ServiceResult::failure(WireReplyReason::IoError, written.error());
    }
    cfg->availableModels[mc.name] = mc;
    if (a->agentContext->modelRegistry) {
        a->agentContext->modelRegistry->registerModel(mc.name, mc);
    }
    if (!sessionId.empty()) {
        a->selectModel(sessionId, mc.name);
        if (auto rt = findSession(sessionId)) {
            rt->handleModelChanged();
        }
    }
    sendModelList();
    XX_LOGI("[model] added model '{}' (config: {})", mc.name, configPath);
    return ServiceResult::success(io::replyDataNameToJson(WireDataName{.name = mc.name}));
}

void AgentEndpoint::handleModelAdd(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireModelAdd&                          req,
    uint64_t                                     reqId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    replyServiceResult(
        *ep,
        sender,
        reqId,
        addModel(io::modelConfigOfModelAdd(req), req.sessionId)
    );
}

ServiceResult AgentEndpoint::removeModel(const std::string& name, const std::string& sessionId) {
    auto a = agent();
    if (!a || !a->agentContext || !a->agentContext->agentConfig) {
        return ServiceResult::failure(WireReplyReason::InvalidState, "agent is not ready");
    }
    auto cfg = a->agentContext->agentConfig;
    if (!cfg->availableModels.contains(name)) {
        return ServiceResult::failure(
            WireReplyReason::ModelNotFound,
            fmt::format("模型不存在: {}", name)
        );
    }
    // 不能删除当前正在使用的模型 (含会话级选择与配置默认模型两种情况)
    const std::string curModel
        = sessionId.empty() ? std::string{} : a->getCurrentModelName(sessionId);
    if (curModel == name || cfg->currentModelName == name
        || (!cfg->model.name.empty() && cfg->model.name == name)) {
        return ServiceResult::failure(
            WireReplyReason::ModelInUse,
            fmt::format("无法删除当前正在使用的模型: {}", name)
        );
    }
    const std::string configPath = modelConfigYamlPath(cfg->dataDir);
    auto              removed    = removeModelConfigFromYamlFile(configPath, name);
    if (!removed.has_value()) {
        XX_LOGE("[model] remove model '{}' failed: {}", name, removed.error());
        return ServiceResult::failure(WireReplyReason::IoError, removed.error());
    }
    if (!removed.value()) {
        XX_LOGD(
            "[model] model '{}' not in yaml config ({}), removing runtime registration only",
            name,
            configPath
        );
    }
    cfg->availableModels.erase(name);
    if (a->agentContext->modelRegistry) {
        a->agentContext->modelRegistry->removeModel(name);
    }
    sendModelList();
    XX_LOGI(
        "[model] removed model '{}' (yaml: {}, config: {})",
        name,
        removed.value() ? "updated" : "unchanged",
        configPath
    );
    return ServiceResult::success(io::replyDataNameToJson(WireDataName{.name = name}));
}

void AgentEndpoint::handleModelRemove(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireModelRemove&                       req,
    uint64_t                                     reqId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    replyServiceResult(*ep, sender, reqId, removeModel(req.name, req.sessionId));
}

ServiceResult AgentEndpoint::setFullAuthorized(bool fullAuth) {
    auto* permission = permissionMiddleware();
    if (permission == nullptr) {
        XX_LOGW("[agent_endpoint] permission_set ignored: permission middleware not assembled");
        return ServiceResult::failure(
            WireReplyReason::NoPermissionMiddleware,
            "permission middleware is not assembled"
        );
    }
    permission->setFullAuthorized(fullAuth);
    XX_LOGI("[agent_endpoint] full authorization set to {}", fullAuth ? "true" : "false");
    return ServiceResult::success(
        io::replyDataPermissionToJson(WireDataPermission{.fullAuth = fullAuth})
    );
}

void AgentEndpoint::handlePermissionSet(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WirePermissionSet&                     req,
    uint64_t                                     reqId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    replyServiceResult(*ep, sender, reqId, setFullAuthorized(req.fullAuth));
    // 状态变更事件也会广播 (含本根的其他连接), 这里只保证发起方先拿到应答
}

void AgentEndpoint::handleHostToolRegister(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireHostToolRegister&                  req,
    uint64_t                                     reqId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    WireDataHostToolRegister data;
    auto                     a = agent();
    if (!a || !a->agentContext || !a->agentContext->toolRegistry) {
        XX_LOGW("[host_tool] agent toolRegistry not ready for host tool register");
        ep->replyFail(
            sender,
            reqId,
            WireReplyReason::InvalidState,
            "agent tool registry is not ready"
        );
        return;
    }
    auto  toolRegistry = a->agentContext->toolRegistry;
    auto& registeredNames
        = ep->connections_[sender].hostTools[agentId_];
    for (const auto& toolInfo : req.tools) {
        if (toolInfo.name.empty()) {
            continue;
        }
        if (std::find(registeredNames.begin(), registeredNames.end(), toolInfo.name)
            != registeredNames.end()) {
            // 同名重复注册: 覆盖即可 (工具表按名替换)
        }
        auto tool = std::make_shared<agentxx::tools::HostTool>(
            toolInfo,
            a->agentContext,
            [weakSelf = weak_from_this()](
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
    ep->replyOk(sender, reqId, io::replyDataHostToolRegisterToJson(data));
}

void AgentEndpoint::handleHostToolUnregister(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireHostToolUnregister&                req,
    uint64_t                                     reqId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    WireDataHostToolUnregister data;
    auto                       a = agent();
    if (!a || !a->agentContext || !a->agentContext->toolRegistry) {
        ep->replyFail(
            sender,
            reqId,
            WireReplyReason::InvalidState,
            "agent tool registry is not ready"
        );
        return;
    }
    auto  toolRegistry = a->agentContext->toolRegistry;
    auto  connIt       = ep->connections_.find(sender);
    if (connIt != ep->connections_.end()) {
        auto& names = connIt->second.hostTools[agentId_];
        for (const auto& name : req.names) {
            auto pos = std::find(names.begin(), names.end(), name);
            if (pos == names.end()) {
                continue;
            }
            names.erase(pos);
            toolRegistry->unregisterTool(name);
            data.removed.push_back(name);
        }
    }
    ep->replyOk(sender, reqId, io::replyDataHostToolUnregisterToJson(data));
}

void AgentEndpoint::handleGetAppendComponentInfo(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireGetAppendComponentInfo&            /*req*/,
    uint64_t                                     reqId
) {
    auto ep = endpoint_.lock();
    if (!ep) {
        return;
    }
    auto a = agent();
    if (!a) {
        ep->replyFail(sender, reqId, WireReplyReason::InvalidState, "agent is not available");
        return;
    }
    std::vector<AppendComponentNotification> notifications;
    a->collectAppendComponentInfo(notifications);
    ep->replyOk(
        sender,
        reqId,
        io::replyDataAppendComponentsToJson(
            WireDataAppendComponents{.notifications = std::move(notifications)}
        )
    );
}

void AgentEndpoint::handlePluginDataUp(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WirePluginDataUp&                      req,
    uint64_t                                     reqId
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
            reqId,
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
            reqId,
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
        [bus, topic, data, reqId, sender, ep]() -> asio::awaitable<void> {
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
            asio::post(ep->executor(), [ep, sender, reqId, ok, errmsg] {
                if (ok) {
                    ep->replyOk(sender, reqId, utilxx_base::Json::object());
                } else {
                    ep->replyFail(sender, reqId, WireReplyReason::Internal, errmsg);
                }
            });
        },
        asio::detached
    );
}

void AgentEndpoint::routeSessionMessage(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    WireMessage                                  msg,
    uint64_t                                     reqId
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
                            reqId,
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
                            reqId,
                            WireReplyReason::InvalidState,
                            "session runtime is not available"
                        );
                    }
                    return;
                }
                if constexpr (std::is_same_v<T, WireUserInput>) {
                    runtime->handleUserInput(sender, std::move(m), reqId);
                } else if constexpr (std::is_same_v<T, WireCancel>) {
                    runtime->handleCancel(sender, reqId);
                } else if constexpr (std::is_same_v<T, WireSelectModel>) {
                    runtime->handleSelectModel(sender, m, reqId);
                } else if constexpr (std::is_same_v<T, WireInterruptResponse>) {
                    runtime->handleInterruptResponse(sender, m, reqId);
                } else if constexpr (std::is_same_v<T, WireInterruptAndRunNext>) {
                    runtime->handleInterruptAndRunNext(sender, reqId);
                } else if constexpr (std::is_same_v<T, WireClearMessageQueue>) {
                    runtime->handleClearMessageQueue(sender, reqId);
                } else if constexpr (std::is_same_v<T, WireRemoveQueueItem>) {
                    runtime->handleRemoveQueueItem(sender, m, reqId);
                } else if constexpr (std::is_same_v<T, WireGetContext>) {
                    runtime->handleGetContext(sender, m, reqId);
                } else if constexpr (std::is_same_v<T, WireCompactContext>) {
                    runtime->handleCompactContext(sender, m, reqId);
                } else if constexpr (std::is_same_v<T, WireGetViewMessages>) {
                    runtime->handleGetViewMessages(sender, m, reqId);
                } else if constexpr (std::is_same_v<T, WireListDir>) {
                    runtime->handleListDir(sender, m, reqId);
                } else {
                    if (auto ep = endpoint_.lock()) {
                        ep->replyFail(
                            sender,
                            reqId,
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
    const std::shared_ptr<AgentIOTransportBase>& /*transport*/,
    const std::vector<std::string>&              /*names*/
) {
    // 工具名表由 HostEndpoint 的每连接状态维护
}

void AgentEndpoint::removeHostTools(const std::shared_ptr<AgentIOTransportBase>& /*transport*/) {
    // 连接断开: HostEndpoint 负责把该连接注册的工具从工具表注销
}

void AgentEndpoint::handleHostToolReply(
    const std::shared_ptr<AgentIOTransportBase>& /*sender*/,
    const WireReply&                             reply
) {
    auto it = pendingHostToolCalls_.find(static_cast<int64_t>(reply.reqId));
    if (it == pendingHostToolCalls_.end()) {
        return;
    }
    if (it->second.ch) {
        it->second.ch->try_send(utilxx_base::AsioErrorCode{}, reply);
    }
}

asio::awaitable<std::string> AgentEndpoint::callHostToolAsync(
    std::string_view         name,
    const utilxx_base::Json& args,
    uint32_t                 timeoutSec
) {
    // 调用期间保住本端点: 对端连接可能先断开, 协程收尾还要清挂起项
    auto self = shared_from_this();
    auto ep   = endpoint_.lock();
    if (!ep) {
        throw std::runtime_error("host endpoint is not available");
    }
    // 选一个注册了该工具的连接
    std::shared_ptr<AgentIOTransportBase> target;
    for (const auto& [transport, state] : ep->connections_) {
        if (!transport || !transport->alive()) {
            continue;
        }
        auto it = state.hostTools.find(agentId_);
        if (it == state.hostTools.end()) {
            continue;
        }
        if (std::find(it->second.begin(), it->second.end(), name) != it->second.end()) {
            target = transport;
            break;
        }
    }
    if (!target) {
        throw std::runtime_error(
            fmt::format("no client registered host tool: {}", std::string{name})
        );
    }

    const int64_t callId          = ep->nextHostToolCallId_++;
    auto          ch              = std::make_shared<HostToolRespChannel>(ep->executor(), 1);
    pendingHostToolCalls_[callId] = PendingHostToolCall{ch, std::string{name}};
    // 调用号在端点范围内唯一: 回话按它定位到发起根, 不会再转给所有根
    ep->pendingHostToolAgent_[callId] = agentId_;

    WireHostToolCall call;
    call.reqId      = static_cast<uint64_t>(callId);
    call.agentId    = agentId_;
    call.name       = std::string{name};
    call.argsJson   = args.is_string() ? args.get<std::string>() : args.dump();
    call.timeoutSec = timeoutSec;
    ep->sendToConnection(target, WireMessage{std::move(call)});

    std::shared_ptr<asio::steady_timer> timer;
    if (timeoutSec > 0) {
        timer = std::make_shared<asio::steady_timer>(ep->executor(), std::chrono::seconds(timeoutSec));
        timer->async_wait([ch, callId](const utilxx_base::AsioErrorCode& ec) {
            if (!ec) {
                WireReply timeoutRes;
                timeoutRes.reqId  = static_cast<uint64_t>(callId);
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
    } guard{[self, callId, timer, weakHost = std::weak_ptr<HostEndpoint>{ep}]() {
        self->pendingHostToolCalls_.erase(callId);
        if (auto hostEndpoint = weakHost.lock()) {
            hostEndpoint->pendingHostToolAgent_.erase(callId);
        }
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

void AgentEndpoint::notifyNoUiConnections() {
    for (auto& [sid, rt] : sessions_) {
        if (rt) {
            rt->onUiConnectionsLost();
        }
    }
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
                        sp->handleBroadcastDeclared(name);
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
    for (const auto& [transport, state] : connections_) {
        if (state.role == ClientRole::Control) {
            continue;
        }
        if (transport && transport->alive()) {
            return true;
        }
    }
    return false;
}

std::chrono::milliseconds
    HostEndpoint::interruptTimeoutOf(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    if (transport) {
        if (auto it = connections_.find(transport); it != connections_.end()
            && it->second.interruptTimeout.count() >= 0) {
            return it->second.interruptTimeout;
        }
    }
    return config_.interruptTimeout;
}

size_t HostEndpoint::deltaBufferCapOf(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    if (transport) {
        if (auto it = connections_.find(transport); it != connections_.end()
            && it->second.deltaBufferCap > 0) {
            return it->second.deltaBufferCap;
        }
    }
    return config_.deltaBufferCap;
}

bool HostEndpoint::isControlConnection(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    if (!transport) {
        return false;
    }
    auto it = connections_.find(transport);
    return it != connections_.end() && it->second.role == ClientRole::Control;
}

std::vector<std::string>
    HostEndpoint::capabilitiesOf(const std::shared_ptr<AgentIOTransportBase>& transport) const {
    if (transport) {
        if (auto it = connections_.find(transport); it != connections_.end()) {
            return it->second.capabilities;
        }
    }
    return {};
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
    for (auto& [transport, state] : connections_) {
        for (auto it = state.focus.begin(); it != state.focus.end();) {
            if (it->first.agentId == agentId) {
                it = state.focus.erase(it);
            } else {
                ++it;
            }
        }
        state.hostTools.erase(agentId);
    }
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
    if (!observer) {
        return 0;
    }
    const size_t id = nextSessionObserverId_++;
    if (nextSessionObserverId_ == 0) {
        nextSessionObserverId_ = 1;
    }
    sessionObservers_.emplace(id, std::move(observer));
    return id;
}

void HostEndpoint::removeSessionEventObserver(size_t id) {
    if (id == 0) {
        return;
    }
    sessionObservers_.erase(id);
}

void HostEndpoint::broadcastAgentList() {
    WireAgentList list;
    list.agents = agentInfos();
    publishHost(WireMessage{std::move(list)});
}

void HostEndpoint::sendAgentListTo(const std::shared_ptr<AgentIOTransportBase>& transport) {
    WireAgentList list;
    list.agents = agentInfos();
    sendToConnection(transport, WireMessage{std::move(list)});
}

// ---------------------------------------------------------------------------
// 连接服务
// ---------------------------------------------------------------------------

asio::awaitable<void>
    HostEndpoint::serveTransport(std::shared_ptr<AgentIOTransportBase> transport, ServeOptions options) {
    if (!transport) {
        co_return;
    }
    ConnectionState state;
    state.transport        = transport;
    state.role             = options.role;
    state.interruptTimeout = options.interruptTimeout;
    state.deltaBufferCap   = options.deltaBufferCap;
    connections_.emplace(transport, std::move(state));

    if (options.firstMessage.has_value()) {
        dispatchMessage(transport, std::move(options.firstMessage.value()));
    }

    const auto ex = co_await asio::this_coro::executor;
    while (transport->alive()) {
        auto msg = co_await transport->recv();
        if (!msg.has_value()) {
            if (!transport->alive() || !transport->inputEnded()) {
                break;
            }
            // 输入结束但传输还能发送 (如 JSONL 的 stdin EOF): 连接继续留在连接表里,
            // 会话的推送照常写出去; 等传输真正关闭后再摘掉连接
            asio::steady_timer timer(ex);
            timer.expires_after(std::chrono::milliseconds{50});
            utilxx_base::AsioErrorCode ec;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
            continue;
        }
        dispatchMessage(transport, std::move(msg.value()));
    }

    onDisconnect(transport);
    co_return;
}

void HostEndpoint::onDisconnect(const std::shared_ptr<AgentIOTransportBase>& transport) {
    if (!transport) {
        return;
    }
    dropBroadcastWatch(transport);
    auto it = connections_.find(transport);
    if (it == connections_.end()) {
        return;
    }
    // 该连接注册的 host tool 随连接一起消失
    auto host = host_.lock();
    for (const auto& [agentId, names] : it->second.hostTools) {
        if (auto a = host ? host->findRoot(agentId) : nullptr) {
            if (a && a->agentContext && a->agentContext->toolRegistry) {
                for (const auto& name : names) {
                    a->agentContext->toolRegistry->unregisterTool(name);
                }
            }
        }
    }
    connections_.erase(it);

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

bool HostEndpoint::sendToConnection(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    WireMessage                                  msg
) {
    if (!transport) {
        return false;
    }
    if (!transport->alive()) {
        XX_LOGD("[host_endpoint] drop message to disconnected connection");
        return false;
    }
    return transport->send(std::move(msg)) == TransportSendStatus::Sent;
}

void HostEndpoint::replyOk(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    uint64_t                                     reqId,
    utilxx_base::Json                            data
) {
    WireReply reply;
    reply.reqId = reqId;
    reply.ok    = true;
    if (!data.is_null()) {
        reply.data = std::move(data);
    }
    sendToConnection(transport, WireMessage{std::move(reply)});
}

void HostEndpoint::replyFail(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    uint64_t                                     reqId,
    std::string_view                             reason,
    std::string                                  error,
    utilxx_base::Json                            data
) {
    WireReply reply;
    reply.reqId  = reqId;
    reply.ok     = false;
    reply.reason = std::string{reason};
    reply.error  = std::move(error);
    if (!data.is_null()) {
        reply.data = std::move(data);
    }
    sendToConnection(transport, WireMessage{std::move(reply)});
}

bool HostEndpoint::publishSession(
    const std::string& agentId,
    const std::string& sessionId,
    WireMessage        msg
) {
    // 会话事件观察者 (控制面事件流): 不经连接, 每条会话推送都能看到
    for (const auto& [id, observer] : sessionObservers_) {
        (void)id;
        if (observer) {
            observer(agentId, sessionId, msg);
        }
    }
    bool allAccepted = true;
    for (auto& [transport, state] : connections_) {
        // 未握手的连接不收会话推送: 握手前协议只收发 hello
        if (!transport || !transport->alive() || !state.handshaken) {
            continue;
        }
        const SessionKey key{agentId, sessionId};
        if (state.focus.find(key) == state.focus.end()) {
            continue;
        }
        if (transport->send(msg) != TransportSendStatus::Sent) {
            allAccepted = false;
        }
    }
    return allAccepted;
}

bool HostEndpoint::publishAgent(const std::string& agentId, WireMessage msg) {
    (void)agentId;
    return publishHost(std::move(msg));
}

bool HostEndpoint::publishHost(WireMessage msg) {
    bool allAccepted = true;
    for (auto& [transport, state] : connections_) {
        // 未握手的连接不收广播: 握手前协议只收发 hello
        if (!transport || !transport->alive() || !state.handshaken) {
            continue;
        }
        if (transport->send(msg) != TransportSendStatus::Sent) {
            allAccepted = false;
        }
    }
    return allAccepted;
}

void HostEndpoint::publishSessionSyncAll(const std::string& agentId, const std::string& sessionId) {
    auto ep = findAgentEndpoint(agentId);
    if (!ep) {
        return;
    }
    auto runtime = ep->findSession(sessionId);
    if (!runtime) {
        return;
    }
    for (auto& [transport, state] : connections_) {
        if (!transport || !transport->alive() || !state.handshaken) {
            continue;
        }
        const SessionKey key{agentId, sessionId};
        auto             it = state.focus.find(key);
        if (it == state.focus.end()) {
            continue;
        }
        runtime->sendSyncTo(transport, it->second.historyTail);
    }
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
    if (!transport) {
        return;
    }
    auto it = connections_.find(transport);
    if (it == connections_.end()) {
        return;
    }
    it->second.focus[SessionKey{agentId, sessionId}] = FocusState{historyTail};
}

void HostEndpoint::unfocusSession(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId,
    const std::string&                           sessionId
) {
    if (!transport) {
        return;
    }
    auto it = connections_.find(transport);
    if (it == connections_.end()) {
        return;
    }
    it->second.focus.erase(SessionKey{agentId, sessionId});
}

bool HostEndpoint::isFocused(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId,
    const std::string&                           sessionId
) const {
    if (!transport) {
        return false;
    }
    auto it = connections_.find(transport);
    if (it == connections_.end()) {
        return false;
    }
    return it->second.focus.find(SessionKey{agentId, sessionId}) != it->second.focus.end();
}

bool HostEndpoint::focusesAnySessionOf(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           agentId
) const {
    if (!transport) {
        return false;
    }
    auto it = connections_.find(transport);
    if (it == connections_.end()) {
        return false;
    }
    for (const auto& [key, focus] : it->second.focus) {
        if (key.agentId == agentId) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 消息路由
// ---------------------------------------------------------------------------

void HostEndpoint::sendConnectionError(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    std::string_view                             code,
    std::string                                  message
) {
    sendToConnection(transport, WireMessage{WireError{std::string{code}, std::move(message)}});
}

void HostEndpoint::dispatchMessage(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    WireMessage                                  msg
) {
    auto connIt = connections_.find(transport);
    if (connIt == connections_.end()) {
        return;
    }
    const bool handshaken = connIt->second.handshaken;

    // 握手完成前只接受 hello
    if (!handshaken && !std::holds_alternative<WireHello>(msg)) {
        XX_LOGW("[host_endpoint] reject business message before handshake");
        const uint64_t reqId = wireReqIdOf(msg);
        if (reqId != 0) {
            replyFail(transport, reqId, WireReplyReason::InvalidState, "handshake not completed");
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
                }
            } else if constexpr (
                WireRouteOf<T>::value == WireRoute::Agent
                || WireRouteOf<T>::value == WireRoute::Session
            ) {
                const std::string agentId = m.agentId;
                const uint64_t    reqId   = m.reqId;
                auto              ep      = agentId.empty() ? nullptr : findAgentEndpoint(agentId);
                if (!ep) {
                    replyFail(
                        transport,
                        reqId,
                        WireReplyReason::AgentNotFound,
                        fmt::format("agent '{}' is not mounted", agentId)
                    );
                    return;
                }
                if constexpr (WireRouteOf<T>::value == WireRoute::Session) {
                    ep->routeSessionMessage(transport, WireMessage{std::forward<T>(m)}, reqId);
                } else if constexpr (std::is_same_v<T, WireListSessions>) {
                    ep->handleListSessions(transport, m, reqId);
                } else if constexpr (std::is_same_v<T, WireRenameSession>) {
                    ep->handleRenameSession(transport, m, reqId);
                } else if constexpr (std::is_same_v<T, WireModelAdd>) {
                    ep->handleModelAdd(transport, m, reqId);
                } else if constexpr (std::is_same_v<T, WireModelRemove>) {
                    ep->handleModelRemove(transport, m, reqId);
                } else if constexpr (std::is_same_v<T, WirePermissionSet>) {
                    ep->handlePermissionSet(transport, m, reqId);
                } else if constexpr (std::is_same_v<T, WireHostToolRegister>) {
                    ep->handleHostToolRegister(transport, m, reqId);
                } else if constexpr (std::is_same_v<T, WireHostToolUnregister>) {
                    ep->handleHostToolUnregister(transport, m, reqId);
                } else if constexpr (std::is_same_v<T, WireGetAppendComponentInfo>) {
                    ep->handleGetAppendComponentInfo(transport, m, reqId);
                } else if constexpr (std::is_same_v<T, WirePluginDataUp>) {
                    ep->handlePluginDataUp(transport, m, reqId);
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
    auto it = connections_.find(transport);
    if (it == connections_.end()) {
        return;
    }
    auto& state = it->second;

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
        sendToConnection(transport, WireMessage{std::move(reject)});
        XX_LOGW(
            "[host_endpoint] hello rejected: client protocol version {} out of range [{}, {}] ({})",
            hello.protocolVersion,
            WireProtocol::kMinVersion,
            WireProtocol::kVersion,
            reason
        );
        return;
    }

    state.capabilities = hello.capabilities;
    state.handshaken   = true;
    transport->setStage(WireConnectionStage::Ready, "hello accepted");

    WireHelloAck ack;
    ack.ok              = true;
    ack.protocolVersion = WireProtocol::kVersion;
    ack.capabilities    = serverWireCapabilities();
    ack.deviceId        = utilxx::getDeviceId();
    ack.plugins         = loadedPluginInfos();
    ack.agents          = agentInfos();
    if (state.hasCapability(WireProtocol::kCapHostTools)) {
        ack.capabilities.push_back(std::string{WireProtocol::kCapHostTools});
    }
    sendToConnection(transport, WireMessage{std::move(ack)});

    // 主程序约定事件: server_plugins 与 client_attached
    if (auto host = host_.lock()) {
        if (auto bus = host->hostBus()) {
            utilxx_base::Json pluginInfos = utilxx_base::Json::array();
            for (const auto& p : ack.plugins) {
                pluginInfos.push_back(io::wirePluginInfoToJson(p));
            }
            publishHostEvent(
                bus,
                kEvtServerPlugins,
                utilxx_base::Json{{"plugins", pluginInfos}}.dump()
            );
            publishHostEvent(bus, kEvtClientAttached, utilxx_base::Json::object().dump());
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
            req.reqId,
            WireReplyReason::InvalidArgs,
            "session_focus requires agentId and sessionId"
        );
        return;
    }
    auto ep = findAgentEndpoint(req.agentId);
    if (!ep) {
        replyFail(
            transport,
            req.reqId,
            WireReplyReason::AgentNotFound,
            fmt::format("agent '{}' is not mounted", req.agentId)
        );
        return;
    }
    const bool firstOfAgent = !focusesAnySessionOf(transport, req.agentId);
    focusSession(transport, req.agentId, req.sessionId, req.historyTail);

    auto runtime = ep->getOrCreateSession(req.sessionId);
    if (!runtime) {
        replyFail(transport, req.reqId, WireReplyReason::InvalidState, "session is not available");
        return;
    }
    // 先回应答 (带 workDir 与标题), 再推该会话的状态
    WireDataFocus data;
    data.title = runtime->currentTitle();
    if (auto a = ep->agent(); a && a->agentContext) {
        data.workDir = a->agentContext->getSessionWorkDir(req.sessionId);
    }
    replyOk(transport, req.reqId, io::replyDataFocusToJson(data));
    runtime->sendFocusState(transport, req, firstOfAgent);
}

void HostEndpoint::handleSessionUnfocus(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const WireSessionUnfocus&                    req
) {
    unfocusSession(transport, req.agentId, req.sessionId);
    replyOk(transport, req.reqId);
}

void HostEndpoint::handleHostToolReply(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const WireReply&                             reply
) {
    auto it = pendingHostToolAgent_.find(static_cast<int64_t>(reply.reqId));
    if (it == pendingHostToolAgent_.end()) {
        return;
    }
    if (auto ep = findAgentEndpoint(it->second)) {
        ep->handleHostToolReply(transport, reply);
    }
}

// ---------------------------------------------------------------------------
// 进程级广播订阅
// ---------------------------------------------------------------------------

void HostEndpoint::sendBroadcastValue(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const std::string&                           id,
    std::string_view                             payload
) {
    if (!transport) {
        return;
    }
    WireBroadcastValue value;
    value.topic = id;
    value.data  = std::string{payload};
    sendToConnection(transport, WireMessage{std::move(value)});
}

void HostEndpoint::handleBroadcastWatch(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const WireBroadcastWatch&                    req
) {
    auto host       = host_.lock();
    auto pluginHost = host ? host->pluginHost() : nullptr;
    if (!pluginHost) {
        XX_LOGD("[host_endpoint] broadcast_watch ignored: no plugin manager");
        replyOk(transport, req.reqId);
        return;
    }
    auto registry = pluginHost->broadcasts();
    if (!registry) {
        replyOk(transport, req.reqId);
        return;
    }
    auto connIt = connections_.find(transport);
    if (connIt == connections_.end()) {
        return;
    }
    auto& state = connIt->second.broadcastWatch;

    for (const auto& id : req.unwatch) {
        state.pending.erase(id);
        const auto tok = state.tokens.find(id);
        if (tok != state.tokens.end()) {
            registry->unsubscribe(id, tok->second);
            state.tokens.erase(tok);
        }
    }

    std::weak_ptr<HostEndpoint> weakSelf = shared_from_this();
    for (const auto& id : req.watch) {
        if (id.empty() || state.tokens.contains(id) || state.pending.contains(id)) {
            continue;
        }
        if (state.tokens.size() + state.pending.size() >= kMaxWatchPerConnection) {
            XX_LOGW(
                "[host_endpoint] broadcast_watch limit reached ({}), ignoring `{}`",
                kMaxWatchPerConnection,
                id
            );
            break;
        }
        if (const auto* decl = registry->declOf(id)) {
            if (decl->scope == pluginxx::BroadcastScope_e::System) {
                XX_LOGD("[host_endpoint] broadcast_watch skipped system broadcast `{}`", id);
                continue;
            }
        } else {
            state.pending.insert(id);
            continue;
        }
        const uint64_t token = registry->subscribe(
            id,
            "client",
            [weakSelf, transport, id](std::string_view payload) {
                auto sp = weakSelf.lock();
                if (!sp) {
                    return;
                }
                const std::string value{payload};
                asio::post(sp->ex_, [sp, transport, id, value]() {
                    sp->sendBroadcastValue(transport, id, value);
                });
            }
        );
        if (token == 0) {
            XX_LOGD("[host_endpoint] broadcast_watch could not subscribe `{}`", id);
            continue;
        }
        state.tokens.emplace(id, token);
        std::string value;
        if (registry->read(id, &value)) {
            sendBroadcastValue(transport, id, value);
        }
    }
    replyOk(transport, req.reqId);
}

void HostEndpoint::handleBroadcastDeclared(std::string_view id) {
    auto host       = host_.lock();
    auto pluginHost = host ? host->pluginHost() : nullptr;
    if (!pluginHost) {
        return;
    }
    auto registry = pluginHost->broadcasts();
    if (!registry) {
        return;
    }
    std::weak_ptr<HostEndpoint> weakSelf = shared_from_this();
    for (auto& [transport, conn] : connections_) {
        auto& state = conn.broadcastWatch;
        const auto pending = state.pending.find(id);
        if (pending == state.pending.end()) {
            continue;
        }
        state.pending.erase(pending);
        if (state.tokens.contains(id)) {
            continue;
        }
        const std::string name{id};
        const uint64_t    token = registry->subscribe(
            name,
            "client",
            [weakSelf, transport, name](std::string_view payload) {
                auto sp = weakSelf.lock();
                if (!sp) {
                    return;
                }
                const std::string value{payload};
                asio::post(sp->ex_, [sp, transport, name, value]() {
                    sp->sendBroadcastValue(transport, name, value);
                });
            }
        );
        if (token == 0) {
            continue;
        }
        state.tokens.emplace(name, token);
        std::string value;
        if (registry->read(name, &value)) {
            sendBroadcastValue(transport, name, value);
        }
    }
}

void HostEndpoint::dropBroadcastWatch(const std::shared_ptr<AgentIOTransportBase>& transport) {
    auto connIt = connections_.find(transport);
    if (connIt == connections_.end()) {
        return;
    }
    auto& state = connIt->second.broadcastWatch;
    auto host = host_.lock();
    if (auto pluginHost = host ? host->pluginHost() : nullptr) {
        if (auto registry = pluginHost->broadcasts()) {
            for (const auto& [id, token] : state.tokens) {
                registry->unsubscribe(id, token);
            }
        }
    }
    state.tokens.clear();
    state.pending.clear();
}


void HostEndpoint::submitLocalMessage(WireMessage msg, uint64_t reqId) {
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
    ep->routeSessionMessage(nullptr, std::move(msg), reqId);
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
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end()) {
        return;
    }
    auto runtime = std::move(it->second);
    sessions_.erase(it);
    if (runtime) {
        runtime->stop();
        retiredSessions_.push_back(std::move(runtime));
    }
}

void AgentEndpoint::stopSessions() {
    auto runtimes = std::move(sessions_);
    sessions_.clear();
    for (auto& [sid, rt] : runtimes) {
        (void)sid;
        if (rt) {
            rt->stop();
            retiredSessions_.push_back(std::move(rt));
        }
    }
}

bool AgentEndpoint::hasActiveWork() const {
    for (const auto& [sid, rt] : sessions_) {
        (void)sid;
        if (rt && rt->turnActive()) {
            return true;
        }
    }
    return false;
}

bool AgentEndpoint::hasRunningSessions() const {
    // 退役列表在驱动循环退出后收缩
    std::erase_if(retiredSessions_, [](const std::shared_ptr<SessionRuntime>& rt) {
        return !rt || !rt->running();
    });
    for (const auto& [sid, rt] : sessions_) {
        (void)sid;
        if (rt && rt->running()) {
            return true;
        }
    }
    for (const auto& rt : retiredSessions_) {
        if (rt && rt->running()) {
            return true;
        }
    }
    return false;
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
