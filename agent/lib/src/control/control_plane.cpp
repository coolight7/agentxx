#include "agentxx/control/control_plane.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/agent/io/channel_io_transport.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/control/discovery.h"
#include "agentxx/control/mcp_bridge.h"
#include "agentxx/control/mdns.h"
#include "agentxx/control/net_peer.h"
#include "agentxx/control/peer_store.h"
#include "agentxx/agent/diagnostics.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/settings_db.h"
#include "agentxx/version.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx/http_client.h"
#include "utilxx/http_server.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <chrono>
#include <thread>

namespace agentxx {
namespace control {

namespace {

namespace http = boost::beast::http;

/// 只读命令 (范围 `read` 的令牌可以调用这些)
bool isReadOnlyCommandName(std::string_view name) {
    static const std::set<std::string, std::less<>> kReadOnly = {
        "app.ping",
        "app.info",
        "app.commands",
        "session.list",
        "session.current",
        "session.context",
        "session.stats",
        "model.list",
        "tool.list",
        "async.list",
        "lan.devices",
        "lan.status",
        "permission.get_state",
        "interrupt.list",
    };
    return kReadOnly.contains(name);
}

/// 从查询串里取一个参数 (百分号解码; `+` **不**当空格)
std::string queryParam(std::string_view target, std::string_view name) {
    const auto q = target.find('?');
    if (q == std::string_view::npos) {
        return {};
    }
    auto query = target.substr(q + 1);
    size_t pos = 0;
    while (pos <= query.size()) {
        auto amp = query.find('&', pos);
        auto kv  = query.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
        auto eq  = kv.find('=');
        if (eq != std::string_view::npos && kv.substr(0, eq) == name) {
            return utilxx::HttpClient::urlDecode(kv.substr(eq + 1));
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return {};
}

std::string_view headerOf(const http::request<http::string_body>& req, std::string_view name) {
    auto it = req.find(name);
    if (it == req.end()) {
        return {};
    }
    return {it->value().data(), it->value().size()};
}

/// 相对时间描述 (给 `/cli/ping` 与命令行显示用)
std::string ageText(int64_t ageMs) {
    if (ageMs < 0) {
        return "刚刚";
    }
    if (ageMs < 60 * 1000) {
        return fmt::format("{} 秒前", ageMs / 1000);
    }
    if (ageMs < 60 * 60 * 1000) {
        return fmt::format("{} 分钟前", ageMs / (60 * 1000));
    }
    return fmt::format("{} 小时前", ageMs / (60LL * 60 * 1000));
}

} // namespace

// ---------------------------------------------------------------------------
// 构造 / 生命周期
// ---------------------------------------------------------------------------

ControlPlane::ControlPlane(std::shared_ptr<agent::AgentHost> host, Config config) :
    host_(std::move(host)),
    config_(std::move(config)) {
    auth_.setPassword(config_.password);
    peerStore_    = std::make_shared<PeerStore>(config_.dataDir);
    tokenStore_   = std::make_shared<RemoteTokenStore>();
    auto root     = host_ ? host_->rootAgent() : nullptr;
    if (!config_.dataDir.empty() && root && root->agentContext
        && root->agentContext->agentConfig) {
        const auto dbPath = agent::AgentConfigStatic::getGlobalSettingsDbPath(config_.dataDir);
        tokenStore_->attach(std::make_shared<agentxx::util::SettingsDb>(dbPath));
    }
    auth_.setTokenStore(tokenStore_);
    // MCP 桥无状态, 构造时建好即可
    mcp_ = std::make_shared<McpBridge>();
    fallbackRuntimeId_ = generateRuntimeId();
}

ControlPlane::~ControlPlane() = default;

std::shared_ptr<ControlPlane>
    ControlPlane::create(std::shared_ptr<agent::AgentHost> host, Config config) {
    auto plane = std::shared_ptr<ControlPlane>(new ControlPlane(std::move(host), std::move(config)));
    // 内置命令的处理器持本对象的弱引用, 必须在 shared_ptr 建好之后再注册:
    // 在构造函数里注册会拿到空的 weak_ptr, 每条命令都会回"控制面已关闭"
    plane->registerBuiltinCommands();
    // 控制面挂在 host 上 (启动方与插件接口都从 host 取)
    if (plane->host_) {
        plane->host_->setControlPlane(plane);
    }
    if (auto ctx = plane->agentContext(); ctx) {
        ctx->controlPlane = plane;
    }
    return plane;
}

asio::any_io_executor ControlPlane::executor() const {
    if (host_) {
        if (auto io = host_->ioCtx()) {
            return io->get_executor();
        }
    }
    return asio::system_executor{};
}

std::shared_ptr<agent::AgentContext> ControlPlane::agentContext() const {
    auto root = host_ ? host_->rootAgent() : nullptr;
    return root ? root->agentContext : nullptr;
}

RuntimeIdentity ControlPlane::identity() const {
    if (auto ctx = agentContext(); ctx && ctx->runtimeRegistry) {
        return ctx->runtimeRegistry->snapshot();
    }
    return {};
}

std::string ControlPlane::runtimeId() const {
    if (auto ctx = agentContext(); ctx && ctx->runtimeRegistry) {
        if (auto id = ctx->runtimeRegistry->runtimeId(); !id.empty()) {
            return id;
        }
    }
    // 没有注册文件的形态 (FFI) 用构造时生成的 ID: 应答里能区分不同的运行时
    return fallbackRuntimeId_;
}

std::string ControlPlane::defaultSessionId() const {
    return defaultSessionId_;
}

void ControlPlane::setDefaultSessionId(std::string id) {
    defaultSessionId_ = std::move(id);
}

CommandRegistry& ControlPlane::commands() {
    return commands_;
}

const CommandRegistry& ControlPlane::commands() const {
    return commands_;
}

uint16_t ControlPlane::port() const {
    if (http_) {
        return http_->port();
    }
    // 挂在外部服务上 (`server` 形态) 时没有自己的 HttpServer, 端口要向它要;
    // 配置里的 port 只是“请听这个端口”, 不一定是真正生效的那个 (传 0 时随机)
    if (externalHttp_ != nullptr) {
        return externalHttp_->port();
    }
    return config_.port;
}

void ControlPlane::attachHttpServer(utilxx::HttpServer& server, std::string address, uint16_t port) {
    if (!config_.enableHttp) {
        return;
    }
    config_.host = std::move(address);
    config_.port = port;
    // 由外部服务提供: 只注册路由, 不接管生命周期
    http_ = nullptr;
    externalHttp_ = &server;
    installRoutes(server);
}

void ControlPlane::start() {
    if (started_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // 命令 `app.log` 的数据源
    agentxx::util::enableLogCapture();
    // 本机令牌取自本进程注册文件
    if (auto identity = this->identity(); !identity.token.empty()) {
        auth_.setLocalToken(identity.token);
    }
    if (config_.enableHttp) {
        if (externalHttp_ != nullptr) {
            // 路由已经挂在外部服务上 (server 形态)
        } else {
            utilxx::HttpServer::Config httpConfig;
            httpConfig.address          = config_.host;
            httpConfig.port             = config_.port;
            httpConfig.ioThreads        = 1;
            httpConfig.accessLogEnabled = false;
            http_                       = std::make_unique<utilxx::HttpServer>(httpConfig);
            installRoutes(*http_);
            http_->startAsync(executor());
        }
    }

    const uint16_t actualPort = externalHttp_ != nullptr ? externalHttp_->port() : port();
    if (auto ctx = agentContext(); ctx && ctx->runtimeRegistry) {
        ctx->runtimeRegistry->setHttpEndpoint(config_.host, actualPort);
    }
    XX_LOGI(
        "[control] control plane ready on {}:{} (mode={}, {} command(s))",
        config_.host,
        actualPort,
        config_.mode,
        commands_.size()
    );

    // 局域网发现: 绑定回环地址时不广播 (广播出去也没人连得上)
    const bool loopbackOnly = isLoopbackAddress(config_.host);
    if (config_.enableDiscovery && !loopbackOnly && actualPort != 0) {
        Discovery::Config discoveryConfig;
        auto               identity = this->identity();
        discoveryConfig.runtimeId   = identity.runtimeId;
        discoveryConfig.displayName = identity.displayName;
        discoveryConfig.deviceId    = identity.deviceId;
        discoveryConfig.mode        = config_.mode;
        discoveryConfig.platform    = identity.platform;
        discoveryConfig.appVersion  = identity.appVersion;
        discoveryConfig.httpPort    = actualPort;
        discoveryConfig.advertise   = true;
        discovery_                  = Discovery::create(executor(), std::move(discoveryConfig));
        discovery_->setManualPeers(peerStore_ ? peerStore_->manualPeers() : std::vector<ManualPeer>{});
        discovery_->start();
    }

    auth_.pruneRateLimit();

    // 控制面连接: 进程内 channel 接到 host 端点 (握手在第一条命令前按需完成)
    startControlConnection();
}

void ControlPlane::stop() {
    if (!started_.load(std::memory_order_acquire)
        || stopping_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // 断开"上下文 持有 控制面、控制面 持有 host"的环:
    // 两边都是 shared_ptr 时 host 与控制面互相保活, 先释放控制面才能让 host 正常销毁
    // (FFI 反复创建/销毁句柄时最明显)
    // - 本函数执行期间自己至少被 keepAlive 持有, 不会提前析构
    auto keepAlive = weak_from_this().lock();
    (void)keepAlive;
    if (auto ctx = agentContext(); ctx && ctx->controlPlane.get() == this) {
        ctx->controlPlane.reset();
    }
    if (host_) {
        host_->setControlPlane(nullptr);
    }
    if (discovery_) {
        discovery_->stop();
    }
    if (http_) {
        http_->stop();
    }
    if (control_) {
        control_->shutdown();
    }
    if (clientTransport_) {
        clientTransport_->close();
    }
    if (serverTransport_) {
        serverTransport_->close();
    }
    control_.reset();
    clientTransport_.reset();
    serverTransport_.reset();
    XX_LOGI("[control] control plane stopped");
}

// ---------------------------------------------------------------------------
// 事件流订阅
// ---------------------------------------------------------------------------

size_t ControlPlane::subscribeStream(
    std::string           sessionId,
    std::set<std::string> types,
    std::shared_ptr<asio::experimental::concurrent_channel<
        void(utilxx_base::AsioErrorCode, std::pair<std::string, std::string>)>> queue
) {
    if (!queue) {
        return 0;
    }
    StreamSubscriber subscriber;
    subscriber.session = std::move(sessionId);
    subscriber.types   = std::move(types);
    subscriber.queue   = std::move(queue);
    size_t id          = 0;
    {
        std::lock_guard<std::mutex> lock(streamsMutex_);
        id = nextStreamId_++;
        streams_.emplace(id, std::move(subscriber));
    }
    return id;
}

void ControlPlane::unsubscribeStream(size_t id) {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    streams_.erase(id);
}

bool ControlPlane::hasStreamSubscriber() const {
    std::lock_guard<std::mutex> lock(streamsMutex_);
    return !streams_.empty();
}

void ControlPlane::publishStreamEvent(
    std::string_view event,
    std::string      data,
    std::string_view session
) {
    // 先在锁内筛出要收的队列, 发送放到锁外: try_send 线程安全, 也不会卡住订阅/退订
    std::vector<std::shared_ptr<asio::experimental::concurrent_channel<
        void(utilxx_base::AsioErrorCode, std::pair<std::string, std::string>)>>>
        targets;
    {
        std::lock_guard<std::mutex> lock(streamsMutex_);
        for (const auto& [id, subscriber] : streams_) {
            (void)id;
            if (!subscriber.session.empty() && !session.empty()
                && subscriber.session != session) {
                continue;
            }
            if (!subscriber.types.empty() && !subscriber.types.contains(std::string{event})) {
                continue;
            }
            if (subscriber.queue) {
                targets.push_back(subscriber.queue);
            }
        }
    }
    for (auto& queue : targets) {
        queue->try_send(
            utilxx_base::AsioErrorCode{},
            std::pair<std::string, std::string>{std::string{event}, data}
        );
    }
}

// ---------------------------------------------------------------------------
// 控制面连接
// ---------------------------------------------------------------------------

void ControlPlane::startControlConnection() {
    if (!host_ || control_) {
        return;
    }
    auto ex   = executor();
    auto pair = agent::ChannelAgentIOTransport::makePair(ex, ex);
    clientTransport_ = std::shared_ptr<agent::AgentIOTransportBase>(std::move(pair.first));
    serverTransport_ = std::shared_ptr<agent::AgentIOTransportBase>(std::move(pair.second));

    auto io = std::make_shared<ControlClientAgentIO>(ex);
    io->setAgentThreadId(std::this_thread::get_id());
    io->setClientThreadId(std::this_thread::get_id());
    io->initSelf(io);
    io->setTransport(clientTransport_);
    control_ = io;

    // 事件回调: 把增量 / 轮次结果 / 中断 / 上下文统计转给事件流订阅者
    io->setEventHandler([weak = std::weak_ptr<ControlPlane>(shared_from_this())](
                            const agent::WireMessage& msg) {
        if (auto plane = weak.lock()) {
            plane->forwardControlEvent(msg);
        }
    });

    // 服务端: 把这条连接交给 host 端点 (角色 Control: 不参与界面连接的存活判断)
    auto endpoint = host_->endpoint();
    if (!endpoint) {
        XX_LOGW("[control] host endpoint is not available; control connection disabled");
        return;
    }
    agent::HostEndpoint::ServeOptions options;
    options.role = agent::ClientRole::Control;
    asio::co_spawn(
        ex,
        [endpoint, transport = serverTransport_, options]() -> asio::awaitable<void> {
            co_await endpoint->serveTransport(transport, options);
        },
        asio::detached
    );
    // 客户端: 收包循环
    asio::co_spawn(
        ex,
        [io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        },
        asio::detached
    );
}

asio::awaitable<bool> ControlPlane::ensureControlReady() {
    if (!control_) {
        startControlConnection();
    }
    if (!control_) {
        co_return false;
    }
    if (control_->helloAck().has_value()) {
        co_return control_->helloAck()->ok;
    }
    agent::WireHello hello;
    hello.protocolVersion = agent::WireProtocol::kVersion;
    // 额外要一份队列快照: 没有它 `input.queue.list` 要等到第一次排队变化才有数据
    hello.capabilities = {std::string{agent::WireProtocol::kCapQueueSnapshot}};
    auto ack           = co_await control_->handshake(hello, 10000);
    if (!ack.has_value()) {
        co_return false;
    }
    if (!ack->ok) {
        XX_LOGW("[control] handshake rejected: {}", ack->error);
        co_return false;
    }
    // 默认根: hello_ack 里 primary 的那一个
    for (const auto& info : ack->agents) {
        if (info.primary && !info.agentId.empty()) {
            defaultAgentId_ = info.agentId;
            break;
        }
    }
    co_return true;
}

const std::vector<agent::WireAgentInfo>& ControlPlane::agents() const {
    static const std::vector<agent::WireAgentInfo> kEmpty;
    return control_ ? control_->agents() : kEmpty;
}

void ControlPlane::forwardControlEvent(const agent::WireMessage& msg) {
    std::string session;
    std::string event;
    std::string data;
    std::visit(
        [&](const auto& m) {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, agent::WireDelta>) {
                event = "delta";
                data  = agent::io::toJson(m).dump();
            } else if constexpr (std::is_same_v<T, agent::WireTurnResult>) {
                event               = "turn_result";
                session             = m.sessionId;
                utilxx_base::Json j = utilxx_base::Json::object();
                j["agentId"]        = m.agentId;
                j["session"]        = m.sessionId;
                j["hasError"]       = m.hasError;
                j["interrupted"]    = m.interrupted;
                j["startTimeMs"]    = m.startTimeMs;
                j["durationMs"]     = m.durationMs;
                j["errorMessage"]   = m.errorMessage;
                data                = j.dump();
            } else if constexpr (std::is_same_v<T, agent::WireInterruptRequest>) {
                event               = "interrupt";
                session             = m.sessionId;
                utilxx_base::Json j = utilxx_base::Json::object();
                j["agentId"]        = m.agentId;
                j["session"]        = m.sessionId;
                j["id"]             = m.id;
                j["node"]           = m.node;
                j["value"]          = m.value;
                j["argJson"]        = m.argJson;
                data                = j.dump();
            } else if constexpr (std::is_same_v<T, agent::WireInterruptExpired>) {
                event               = "interrupt_expired";
                session             = m.sessionId;
                utilxx_base::Json j = utilxx_base::Json::object();
                j["agentId"]        = m.agentId;
                j["session"]        = m.sessionId;
                j["id"]             = m.id;
                data                = j.dump();
            } else if constexpr (std::is_same_v<T, agent::WireContextStats>) {
                event               = "context_stats";
                session             = m.sessionId;
                utilxx_base::Json j = utilxx_base::Json::object();
                j["agentId"]        = m.agentId;
                j["session"]        = m.sessionId;
                j["contextTokens"]  = m.contextTokens;
                j["maxContextTokens"] = m.maxContextTokens;
                data                  = j.dump();
            } else {
                return;
            }
        },
        msg
    );
    if (!event.empty()) {
        publishStreamEvent(event, std::move(data), session);
    }
}

// ---------------------------------------------------------------------------
// 会话上下文
// ---------------------------------------------------------------------------

std::string ControlPlane::effectiveAgentId(const CommandCall& call) const {
    if (!call.agentId.empty()) {
        return call.agentId;
    }
    return defaultAgentId_;
}

asio::awaitable<std::optional<ControlPlane::SessionTarget>>
    ControlPlane::resolveSession(const CommandCall& call, bool createIfEmpty) {
    auto sid = effectiveSessionId(call);
    if (sid.empty()) {
        if (!createIfEmpty) {
            co_return std::nullopt;
        }
        // 没有任何选中的会话 (刚启动的 `server` 就是这种): 第一次发输入时建一个,
        // 与 `session.new` 同一套规则 —— 只生成 id, 第一次输入才写会话库
        sid = "sess-" + generateHexToken(8);
        setDefaultSessionId(sid);
        XX_LOGI("[control] no session selected yet; using new session {}", sid);
    }
    if (!co_await ensureControlReady()) {
        co_return std::nullopt;
    }
    const auto agentId = effectiveAgentId(call);
    if (!control_->isFocused(agentId, sid)) {
        auto focus = co_await control_->focusSession(agentId, sid, 15000);
        if (!focus.has_value()) {
            co_return std::nullopt;
        }
    }
    co_return SessionTarget{agentId, std::move(sid)};
}

std::string ControlPlane::effectiveSessionId(const CommandCall& call) const {
    if (!call.sessionId.empty()) {
        return call.sessionId;
    }
    return defaultSessionId_;
}

// ---------------------------------------------------------------------------
// 命令执行
// ---------------------------------------------------------------------------

bool ControlPlane::allowsBySource(const CommandSpec& spec, const CommandCall& call) const {
    if (spec.safety == CommandSafety::Local && !call.fromLocal) {
        return false;
    }
    if (!call.tokenScope.empty()) {
        if (call.tokenScope == "read" && !isReadOnlyCommandName(spec.name)) {
            return false;
        }
        if (call.tokenScope == "chat" && spec.safety == CommandSafety::RemoteConfirm) {
            return false;
        }
    }
    return true;
}

asio::awaitable<bool> ControlPlane::askLocalUser(std::string_view what) {
    // 本机同意这一步要有界面才能问。这一轮只做到"没有界面就拒绝", 界面上的询问
    // 卡片另列任务 (见 resource/history/agent-control-plane/work.md)。
    XX_LOGW("[control] remote_confirm command needs local confirmation: {}", what);
    co_return false;
}

void ControlPlane::auditCommand(
    const CommandSpec&    spec,
    const CommandCall&    call,
    const CommandOutcome& outcome,
    int64_t               elapsedMs
) {
    if (call.fromLocal && !call.deeplink) {
        return;
    }
    XX_LOGI(
        "[control] audit peer={} source={} token={} cmd={} result={} elapsed={}ms",
        call.peer.empty() ? std::string{"local"} : call.peer,
        call.source,
        call.tokenId.empty() ? std::string{"-"} : call.tokenId,
        spec.name,
        outcome.ok ? "ok" : outcome.code,
        elapsedMs
    );
    utilxx_base::Json value = utilxx_base::Json::object();
    value["peer"]            = call.peer;
    value["source"]          = call.source;
    value["tokenId"]         = call.tokenId;
    value["cmd"]             = spec.name;
    value["ok"]              = outcome.ok;
    value["code"]            = outcome.code;
    value["elapsedMs"]       = elapsedMs;
    publishStreamEvent("event", value.dump(), call.sessionId);
}

asio::awaitable<CommandOutcome>
    ControlPlane::runCommand(std::string name, CommandCall call) {
    // 嵌套深度在这里统一判: 任何出口进来的调用都经过这一处
    if (call.nested > kCommandNestingLimit) {
        co_return CommandOutcome::failure(
            CommandError::PermissionDenied,
            "命令嵌套调用超过上限"
        );
    }
    if (call.sessionId.empty()) {
        call.sessionId = defaultSessionId_;
    }
    const auto* spec = commands_.find(name);
    if (spec == nullptr) {
        co_return CommandOutcome::failure(
            CommandError::UnknownCmd,
            "命令不存在: " + name
        );
    }
    if (!spec->hasFace(call.face)) {
        co_return CommandOutcome::failure(
            CommandError::Unsupported,
            "该出口不支持这条命令: " + name
        );
    }
    // 深链接只允许 remote_safe 命令 (网页也能触发自定义链接)
    if (call.deeplink && spec->safety != CommandSafety::RemoteSafe) {
        co_return CommandOutcome::failure(
            CommandError::PermissionDenied,
            "深链接只能执行 remote_safe 命令"
        );
    }
    if (!allowsBySource(*spec, call)) {
        co_return CommandOutcome::failure(
            CommandError::PermissionDenied,
            "来源或令牌范围不允许执行这条命令"
        );
    }
    {
        std::string code;
        std::string message;
        std::string field;
        if (!validateCommandArgs(*spec, call.args, code, message, field)) {
            co_return CommandOutcome::failure(code, std::move(message), std::move(field));
        }
    }
    if (spec->safety == CommandSafety::RemoteConfirm && !call.fromLocal) {
        if (!co_await askLocalUser(spec->name)) {
            co_return CommandOutcome::failure(
                CommandError::PermissionDenied,
                "这条命令需要本机确认, 当前没人确认"
            );
        }
    }

    const auto startMs = std::chrono::steady_clock::now();
    CommandOutcome outcome = co_await agentxx::util::catchErrorAsync<CommandOutcome>(
        [&]() -> asio::awaitable<CommandOutcome> {
            co_return co_await spec->handler(call);
        },
        [&](std::string errmsg) -> asio::awaitable<CommandOutcome> {
            co_return CommandOutcome::failure(CommandError::Internal, std::move(errmsg));
        }
    );
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - startMs
    )
                               .count();
    auditCommand(*spec, call, outcome, elapsedMs);
    co_return outcome;
}

asio::awaitable<utilxx_base::Json> ControlPlane::runCommandEnvelope(
    std::string name,
    CommandCall call,
    uint64_t*   outHttpStatus
) {
    const std::string cmdName  = name;
    const auto        startMs  = std::chrono::steady_clock::now();
    auto              outcome  = co_await runCommand(std::move(name), std::move(call));
    const auto        elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - startMs
    )
                               .count();
    if (outHttpStatus != nullptr) {
        // 命令本身的失败一律 200 (调用方只看 ok); 只有"未就绪"这类才有别的状态码
        *outHttpStatus = 200;
        if (!outcome.ok && outcome.code == CommandError::NotReady) {
            *outHttpStatus = 503;
        }
    }
    co_return makeCliEnvelope(cmdName, runtimeId(), elapsedMs, outcome);
}

} // namespace control
} // namespace agentxx
