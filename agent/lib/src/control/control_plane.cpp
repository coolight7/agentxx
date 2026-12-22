#include "agentxx/control/control_plane.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/diagnostics.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/control/discovery.h"
#include "agentxx/control/mcp_bridge.h"
#include "agentxx/control/net_peer.h"
#include "agentxx/control/peer_store.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/util/settings_db.h"
#include "utilxx_base/log.h"
#include "command_handlers.h"
#include "plugin_control_port.h"

namespace agentxx {
namespace control {

// ---------------------------------------------------------------------------
// 构造 / 生命周期
// ---------------------------------------------------------------------------

ControlPlane::ControlPlane(std::shared_ptr<agent::AgentHost> host, Config config) :
    host_(std::move(host)),
    config_(std::move(config)),
    http_(*this),
    router_(
        http_.eventStream(),
        CommandRouter::Hooks{
            [this]() { return defaultSessionId_; },
            [this]() { return runtimeId(); },
        }
    ) {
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
    // 未显式 stop 就销毁时也要断开登记 (stop 里已经断开则是空操作)
    detach();
}

std::shared_ptr<ControlPlane>
    ControlPlane::create(std::shared_ptr<agent::AgentHost> host, Config config) {
    auto plane = std::shared_ptr<ControlPlane>(new ControlPlane(std::move(host), std::move(config)));
    // 命令实现持本对象的引用, 注册处理函数前先建好
    plane->commandHandlers_ = std::make_unique<ControlCommands>(*plane);
    // 内置命令的处理器持本对象的弱引用: 必须在 shared_ptr 建好之后再注册,
    // 在构造函数里注册会拿到空的 weak_ptr, 每条命令都会回"控制面已关闭"
    plane->registerBuiltinCommands();
    // 控制面登记到 host、上下文与插件命令端口
    plane->attach();
    return plane;
}

void ControlPlane::attach() {
    // 控制面挂在 host 上 (启动方与插件接口都从 host 取)
    auto self = shared_from_this();
    if (host_) {
        host_->setControlPlane(self);
    }
    if (auto ctx = agentContext(); ctx) {
        ctx->controlPlane = self;
    }
    // 插件命令接口表经这个端口接到命令表 (插件模块不直接 include 控制面头)
    if (host_) {
        if (auto pluginHost = host_->pluginHost()) {
            pluginHost->setCommandPort(createPluginControlPort());
        }
    }
}

void ControlPlane::detach() {
    if (auto ctx = agentContext(); ctx && ctx->controlPlane.get() == this) {
        ctx->controlPlane.reset();
    }
    if (host_) {
        if (host_->controlPlane().get() == this) {
            host_->setControlPlane(nullptr);
        }
        if (auto pluginHost = host_->pluginHost()) {
            pluginHost->setCommandPort(nullptr);
        }
    }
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
    return router_.commands();
}

const CommandRegistry& ControlPlane::commands() const {
    return router_.commands();
}

uint16_t ControlPlane::port() const {
    if (const auto actual = http_.port(); actual != 0) {
        return actual;
    }
    // 没开 HTTP 或还没启动时用配置里的端口
    return config_.port;
}

void ControlPlane::attachHttpServer(utilxx::HttpServer& server, std::string address, uint16_t port) {
    if (!config_.enableHttp) {
        return;
    }
    config_.host = std::move(address);
    config_.port = port;
    http_.attach(server);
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
        http_.start(config_.host, config_.port, executor());
    }

    const uint16_t actualPort = port();
    if (auto ctx = agentContext(); ctx && ctx->runtimeRegistry) {
        ctx->runtimeRegistry->setHttpEndpoint(config_.host, actualPort);
    }
    XX_LOGI(
        "[control] control plane ready on {}:{} (mode={}, {} command(s))",
        config_.host,
        actualPort,
        config_.mode,
        commands().size()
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
                        plane->http_.publishSessionEvent(msg);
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
    detach();
    if (discovery_) {
        discovery_->stop();
    }
    http_.stop();
    XX_LOGI("[control] control plane stopped");
}

// ---------------------------------------------------------------------------
// 命令执行 (转发给 CommandRouter)
// ---------------------------------------------------------------------------

asio::awaitable<CommandOutcome> ControlPlane::runCommand(std::string name, CommandCall call) {
    return router_.runCommand(std::move(name), std::move(call));
}

asio::awaitable<utilxx_base::Json> ControlPlane::runCommandEnvelope(
    std::string name,
    CommandCall call,
    uint64_t*   outHttpStatus
) {
    return router_.runCommandEnvelope(std::move(name), std::move(call), outHttpStatus);
}

std::string ControlPlane::registerPluginCommand(CommandSpec spec) {
    return router_.registerPluginCommand(std::move(spec));
}

bool ControlPlane::unregisterPluginCommand(std::string_view name) {
    return router_.unregisterPluginCommand(name);
}

} // namespace control
} // namespace agentxx
