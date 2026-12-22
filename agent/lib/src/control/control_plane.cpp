#include "agentxx/control/control_plane.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/diagnostics.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/control/control_routes.h"
#include "agentxx/control/discovery.h"
#include "agentxx/control/mcp_bridge.h"
#include "agentxx/control/mdns.h"
#include "agentxx/control/net_peer.h"
#include "agentxx/control/peer_store.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/settings_db.h"
#include "agentxx/version.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx/http_server.h"
#include "utilxx_base/log.h"
#include "command_handlers.h"
#include "plugin_control_port.h"
#include <algorithm>
#include <chrono>
#include <set>
#include <thread>

namespace agentxx {
namespace control {

namespace {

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
    return kReadOnly.contains(std::string{name});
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

ControlPlane::~ControlPlane() {
    // 未显式 stop 就销毁时也要把插件命令端口摘掉 (stop 里已经摘过则是空操作)
    if (host_) {
        if (auto pluginHost = host_->pluginHost()) {
            pluginHost->setCommandPort(nullptr);
        }
    }
}

std::shared_ptr<ControlPlane>
    ControlPlane::create(std::shared_ptr<agent::AgentHost> host, Config config) {
    auto plane = std::shared_ptr<ControlPlane>(new ControlPlane(std::move(host), std::move(config)));
    // 命令实现持本对象的引用, 注册处理函数前先建好
    plane->commandHandlers_ = std::make_unique<ControlCommands>(*plane);
    // 内置命令的处理器持本对象的弱引用: 必须在 shared_ptr 建好之后再注册,
    // 在构造函数里注册会拿到空的 weak_ptr, 每条命令都会回"控制面已关闭"
    plane->registerBuiltinCommands();
    // 控制面挂在 host 上 (启动方与插件接口都从 host 取)
    if (plane->host_) {
        plane->host_->setControlPlane(plane);
    }
    if (auto ctx = plane->agentContext(); ctx) {
        ctx->controlPlane = plane;
    }
    // 插件命令接口表经这个端口接到命令表 (插件模块不直接 include 控制面头)
    if (plane->host_) {
        if (auto pluginHost = plane->host_->pluginHost()) {
            pluginHost->setCommandPort(createPluginControlPort());
        }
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
    installControlRoutes(*this, server);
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
            installControlRoutes(*this, *http_);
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

    // 事件流: 直接观察 host 端点的会话推送 (不经连接)
    if (host_) {
        if (auto endpoint = host_->endpoint()) {
            auto weak = std::weak_ptr<ControlPlane>(shared_from_this());
            sessionObserverId_ = endpoint->addSessionEventObserver(
                [weak](
                    const std::string& /*agentId*/,
                    const std::string& /*sessionId*/,
                    const agent::WireMessage& msg
                ) {
                    if (auto plane = weak.lock()) {
                        plane->forwardSessionEvent(msg);
                    }
                }
            );
        }
    }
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
    if (sessionObserverId_ != 0) {
        if (host_) {
            if (auto endpoint = host_->endpoint()) {
                endpoint->removeSessionEventObserver(sessionObserverId_);
            }
        }
        sessionObserverId_ = 0;
    }
    if (auto ctx = agentContext(); ctx && ctx->controlPlane.get() == this) {
        ctx->controlPlane.reset();
    }
    if (host_) {
        host_->setControlPlane(nullptr);
        if (auto pluginHost = host_->pluginHost()) {
            pluginHost->setCommandPort(nullptr);
        }
    }
    if (discovery_) {
        discovery_->stop();
    }
    if (http_) {
        http_->stop();
    }
    XX_LOGI("[control] control plane stopped");
}

// ---------------------------------------------------------------------------
// 会话事件 (事件流用)
// ---------------------------------------------------------------------------

void ControlPlane::forwardSessionEvent(const agent::WireMessage& msg) {
    if (!eventStream_.hasSubscriber()) {
        return;
    }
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
                event                 = "context_stats";
                session               = m.sessionId;
                utilxx_base::Json j   = utilxx_base::Json::object();
                j["agentId"]          = m.agentId;
                j["session"]          = m.sessionId;
                j["contextTokens"]    = m.contextTokens;
                j["maxContextTokens"] = m.maxContextTokens;
                data                  = j.dump();
            } else {
                return;
            }
        },
        msg
    );
    if (!event.empty()) {
        eventStream_.publish(event, std::move(data), session);
    }
}

// ---------------------------------------------------------------------------
// 命令执行
// ---------------------------------------------------------------------------

bool ControlPlane::allowsBySource(const CommandSpec& spec, const CommandCall& call) const {
    if (spec.safety == CommandSafety::Local) {
        // 插件来源不是本机用户: 只有命令显式允许插件调用时才放行
        if (!call.pluginName.empty()) {
            if (!spec.allowPluginLocal) {
                return false;
            }
        } else if (!call.fromLocal) {
            return false;
        }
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
    eventStream_.publish("event", value.dump(), call.sessionId);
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

    const auto     startMs = std::chrono::steady_clock::now();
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

// ---------------------------------------------------------------------------
// 插件命令注册
// ---------------------------------------------------------------------------

std::string ControlPlane::registerPluginCommand(CommandSpec spec) {
    std::string error;
    if (!commands_.add(std::move(spec), &error)) {
        return error;
    }
    return {};
}

bool ControlPlane::unregisterPluginCommand(std::string_view name) {
    const auto* spec = commands_.find(name);
    if (spec == nullptr || spec->source == "builtin") {
        return false;
    }
    return commands_.remove(name);
}

} // namespace control
} // namespace agentxx
