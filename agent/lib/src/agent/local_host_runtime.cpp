#include "agentxx/agent/local_host_runtime.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/channel_io_transport.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <utility>

namespace agentxx {
namespace agent {

namespace {

/// 统一按"投递到目标执行器"的方式启动一段协程
template<typename Fn>
void spawnOn(asio::any_io_executor ex, Fn&& fn) {
    asio::post(ex, [ex, fn = std::forward<Fn>(fn)]() mutable {
        asio::co_spawn(ex, std::move(fn), asio::detached);
    });
}

} // namespace

std::shared_ptr<LocalHostRuntime> LocalHostRuntime::create(
    std::shared_ptr<BaseAgent>   agent,
    std::shared_ptr<ClientAgentIOBase> clientIO,
    Config                       cfg
) {
    if (!agent || !agent->ioCtx || cfg.sessionId.empty() || (clientIO && !cfg.clientExecutor)) {
        XX_LOGE(
            "[runtime] create: invalid arguments (agent={} clientIO={} ioCtx={} clientExecutor={} "
            "sessionId='{}')",
            agent != nullptr,
            clientIO != nullptr,
            agent && agent->ioCtx != nullptr,
            static_cast<bool>(cfg.clientExecutor),
            cfg.sessionId
        );
        return nullptr;
    }
    return std::shared_ptr<LocalHostRuntime>(
        new LocalHostRuntime(std::move(agent), std::move(clientIO), std::move(cfg))
    );
}

LocalHostRuntime::LocalHostRuntime(
    std::shared_ptr<BaseAgent>   agent,
    std::shared_ptr<ClientAgentIOBase> clientIO,
    Config                       cfg
) :
    cfg_(std::move(cfg)),
    agent_(std::move(agent)),
    clientIO_(std::move(clientIO)) {
    if (!cfg_.agentId.empty()) {
        agentId_ = cfg_.agentId;
        // 请求类方法 (requestSessionFocus 等) 用 clientIO 自己的 agentId 填消息地址;
        // 插件根的 id 不是默认的 "root", 客户端端点的地址要跟本运行壳一致
        if (clientIO_) {
            clientIO_->setAgentId(agentId_);
        }
    }
    const auto agentEx = agent_->ioCtx->get_executor();
    stopChannel_       = std::make_shared<StopChannel>(agentEx, 4);

    // 进程内传输对在构造时就建好: 客户端端点随后就会发 hello / session_focus,
    // 那时容器与端点还没建 (要等 init 之后), 服务端一侧先存在这里
    if (clientIO_) {
        auto [clientTrans, serverTrans]
            = ChannelAgentIOTransport::makePair(cfg_.clientExecutor, agentEx);
        clientIO_->setTransport(std::shared_ptr<AgentIOTransportBase>(std::move(clientTrans)));
        serverTransport_ = std::shared_ptr<AgentIOTransportBase>(std::move(serverTrans));
    }

    host_     = cfg_.host;
    ownsHost_ = (host_ == nullptr);
}

LocalHostRuntime::~LocalHostRuntime() = default;

std::shared_ptr<HostEndpoint> LocalHostRuntime::endpoint() const {
    return endpoint_;
}

void LocalHostRuntime::start() {
    if (started_.exchange(true)) {
        return;
    }
    const auto agentEx = agent_->ioCtx->get_executor();

    // init 进度转发必须在 init 协程启动前注册, 否则前期步骤会丢
    if (cfg_.forwardInitProgress && !cfg_.skipInit && clientIO_) {
        if (auto ctx = agent_->getContext()) {
            // 弱引用客户端端点: initNotifier 挂在 agent 上下文上, 可能比客户端
            // io_context 活得久 (注释见 AgentContext::initNotifier 与
            // docs/zh-cn/design/implementation-notes.md §5)
            std::weak_ptr<ClientAgentIOBase> weakClientIO = clientIO_;
            ctx->initNotifier = [weakClientIO](std::string_view step) {
                if (auto clientIO = weakClientIO.lock()) {
                    clientIO->onServerProgress(step);
                }
            };
        }
    }

    // 客户端: 接收循环 + hello + session_focus (先于 init 启动)
    if (clientIO_) {
        auto clientEx = cfg_.clientExecutor;
        spawnOn(clientEx, [self = shared_from_this()]() -> asio::awaitable<void> {
            co_await self->clientIO_->runTransportLoop();
        });
        asio::post(clientEx, [self = shared_from_this()]() {
            self->clientIO_->sendToPeer(WireHello{
                .token           = {},
                .protocolVersion = WireProtocol::kVersion,
                .capabilities    = {},
            });
            (void)self->clientIO_->requestSessionFocus(
                self->cfg_.sessionId,
                self->cfg_.historyTail,
                self->cfg_.language,
                self->cfg_.lastSeq,
                0
            );
            if (self->cfg_.onTransportStarted) {
                self->cfg_.onTransportStarted();
            }
        });
    }

    spawnOn(agentEx, [self = shared_from_this()]() -> asio::awaitable<void> {
        co_await self->runMain();
    });
}

asio::awaitable<void> LocalHostRuntime::runMain() {
    auto agent = agent_;

    // ---- agent 节点容器 (进程级: 共享 ioCtx / 线程池 / 事件总线) ----
    // 调用方没给容器就自建一个: 端点挂在容器上, 跳过 init 的路径也需要它
    const bool selfCreatedHost = (host_ == nullptr);
    if (!host_) {
        AgentHost::Config hostCfg;
        hostCfg.ioCtx = agent->ioCtx;
        if (!cfg_.skipInit && cfg_.loadPluginsInHost) {
            if (auto ctx = agent->getContext(); ctx && ctx->agentConfig) {
                hostCfg.pluginList   = ctx->agentConfig->plugins;
                hostCfg.primaryAgent = ctx;
            }
        }
        host_     = AgentHost::create(std::move(hostCfg));
        ownsHost_ = true;
    }

    if (!cfg_.skipInit) {
        // ---- 插件加载 (进程一份; 各 agent 只在 init 里挂载) ----
        if (cfg_.loadPluginsInHost && host_) {
            co_await host_->loadPluginsAsync();
            if (auto pluginHost = host_->pluginHost()) {
                if (auto ctx = agent->getContext()) {
                    ctx->pluginManager      = pluginHost;
                    ctx->pluginManagerOwned = false;
                }
            }
        }

        // ---- agent 初始化 ----
        const bool initOk = co_await agentxx::util::catchErrorAsync<bool>(
            [agent]() -> asio::awaitable<bool> {
                co_await agent->init();
                co_return true;
            },
            [self = shared_from_this()](std::string errmsg) -> asio::awaitable<bool> {
                XX_LOGE("[runtime] agent init failed: {}", errmsg);
                self->failed_.store(true, std::memory_order_release);
                if (self->cfg_.onInitError) {
                    self->cfg_.onInitError(errmsg);
                }
                co_return false;
            }
        );
        if (!initOk) {
            finishMain();
            co_return;
        }

        // ---- 登记根 (子代理委派服务 + 节点注册) ----
        if (host_) {
            host_->attachRoot(agent);
        }
    } else if (selfCreatedHost && host_) {
        // 跳过 init 时 agent 已经就绪, 自建的容器还没挂根
        host_->attachRoot(agent);
    }

    if (host_) {
        // 端点配置: 本运行壳给的连接与会话默认值; 附加运行壳不改主程序的配置
        if (cfg_.primaryRuntime) {
            EndpointConfig ep;
            ep.interruptTimeout               = cfg_.interruptTimeout;
            ep.stopWhenAllClientsDisconnected = cfg_.stopWhenAllClientsDisconnected;
            ep.deltaBufferCap                 = (cfg_.deltaBufferCap > 0)
                                                    ? cfg_.deltaBufferCap
                                                    : EndpointConfig{}.deltaBufferCap;
            ep.initialSyncTailCount           = cfg_.initialSyncTailCount;
            ep.collectWindow                  = cfg_.collectWindow;
            host_->setEndpointConfig(ep);
        }
        endpoint_ = host_->endpoint();
    }

    // 进程内连接: 把服务端一侧交给 host 端点 (连接在构造时已建好)
    if (endpoint_ && serverTransport_) {
        HostEndpoint::ServeOptions options;
        options.role             = ClientRole::Ui;
        options.interruptTimeout = cfg_.interruptTimeout;
        options.deltaBufferCap   = cfg_.deltaBufferCap;
        auto transport = std::move(serverTransport_);
        serverTransport_.reset();
        spawnOn(
            agent->ioCtx->get_executor(),
            [endpoint = endpoint_, transport, options]() -> asio::awaitable<void> {
                co_await endpoint->serveTransport(transport, options);
            }
        );
    }

    // ---- 就绪 ----
    if (cfg_.onServerReady) {
        cfg_.onServerReady();
    }
    // 控制面: host 级 (命令直接调用 host 端点, 不建连接); 只有主运行壳才设默认会话并启动
    if (host_ && cfg_.primaryRuntime) {
        if (auto plane = host_->controlPlane()) {
            plane->setDefaultSessionId(cfg_.sessionId);
            plane->start();
        }
    }
    // 拉取启动信息须在 init 之后
    if (clientIO_) {
        if (cfg_.autoRequestComponents) {
            clientIO_->sendToPeer(WireGetAppendComponentInfo{
                .agentId = agentId_,
                .requestId   = clientIO_->nextReqId(),
            });
        }
        clientIO_->onServerReady();
    }

    // ---- 等关闭 ----
    co_await stopChannel_->async_receive(asio::use_awaitable);

    // 关闭附加运行壳 (插件通道) 不能停掉主程序的控制面
    if (host_ && cfg_.primaryRuntime) {
        if (auto plane = host_->controlPlane()) {
            plane->stop();
        }
    }
    if (endpoint_) {
        endpoint_->shutdownSession(agentId_, cfg_.sessionId);
    }
    // 插件实例的 stop 事务派发在插件执行线程上: 自建的容器要等完再让它释放
    if (ownsHost_ && host_) {
        if (auto pluginHost = host_->pluginHost()) {
            co_await pluginHost->shutdownAsync();
        }
    }
    finishMain();
}

void LocalHostRuntime::finishMain() {
    // 启动进度回调已无用: 清掉 (它只持弱引用, 但留着只是多余的注册)
    if (agent_) {
        if (auto ctx = agent_->getContext()) {
            ctx->initNotifier = std::function<void(std::string_view)>{};
        }
    }
    if (clientIO_) {
        clientIO_->onRuntimeStopping();
        if (auto t = clientIO_->transport()) {
            t->close();
        }
    }
    finished_.store(true, std::memory_order_release);
    if (cfg_.onStopped) {
        cfg_.onStopped();
    }
}

void LocalHostRuntime::stop() {
    if (stopping_.exchange(true)) {
        return;
    }
    if (clientIO_) {
        clientIO_->onRuntimeStopping();
        if (auto t = clientIO_->transport()) {
            t->close();
        }
    }
    if (stopChannel_) {
        auto ex = agent_ ? agent_->ioCtx->get_executor() : asio::any_io_executor{};
        if (ex) {
            auto ch = stopChannel_;
            asio::post(ex, [ch]() {
                ch->try_send(utilxx_base::AsioErrorCode{}, 1);
            });
        }
    }
}

bool LocalHostRuntime::running() const {
    return started_.load(std::memory_order_acquire) && !finished_.load(std::memory_order_acquire);
}

void LocalHostRuntime::sendInput(WireUserInput input) {
    if (input.agentId.empty()) {
        input.agentId = agentId_;
    }
    if (input.sessionId.empty()) {
        input.sessionId = cfg_.sessionId;
    }
    if (input.requestId == 0) {
        input.requestId = inputRequestId_.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    if (clientIO_) {
        auto clientIO = clientIO_;
        asio::post(cfg_.clientExecutor, [clientIO, input = std::move(input)]() mutable {
            clientIO->sendToPeer(std::move(input));
        });
        return;
    }
    if (endpoint_) {
        auto ep = endpoint_;
        asio::post(agent_->ioCtx->get_executor(), [ep, input = std::move(input)]() mutable {
            ep->submitLocalMessage(WireMessage{std::move(input)}, input.requestId);
        });
    }
}

void LocalHostRuntime::cancel() {
    if (clientIO_) {
        auto clientIO = clientIO_;
        auto aid      = agentId_;
        auto sid      = cfg_.sessionId;
        asio::post(cfg_.clientExecutor, [clientIO, aid, sid]() mutable {
            clientIO->sendToPeer(WireCancel{.agentId = aid, .sessionId = sid});
        });
        return;
    }
    if (endpoint_) {
        auto ep  = endpoint_;
        auto aid = agentId_;
        auto sid = cfg_.sessionId;
        asio::post(agent_->ioCtx->get_executor(), [ep, aid, sid]() mutable {
            ep->submitLocalMessage(WireMessage{WireCancel{.agentId = aid, .sessionId = sid}}, 0);
        });
    }
}

void LocalHostRuntime::selectModel(std::string modelName) {
    if (clientIO_) {
        auto clientIO = clientIO_;
        auto aid      = agentId_;
        auto sid      = cfg_.sessionId;
        asio::post(
            cfg_.clientExecutor,
            [clientIO, aid, sid, modelName = std::move(modelName)]() mutable {
                clientIO->sendToPeer(
                    WireSelectModel{.agentId = aid, .sessionId = sid, .model = std::move(modelName)}
                );
            }
        );
        return;
    }
    if (endpoint_) {
        auto ep  = endpoint_;
        auto aid = agentId_;
        auto sid = cfg_.sessionId;
        asio::post(
            agent_->ioCtx->get_executor(),
            [ep, aid, sid, modelName = std::move(modelName)]() mutable {
                ep->submitLocalMessage(
                    WireMessage{
                        WireSelectModel{.agentId = aid, .sessionId = sid, .model = std::move(modelName)}
                    },
                    0
                );
            }
        );
    }
}

void LocalHostRuntime::requestContextMessages() {
    if (clientIO_) {
        auto clientIO = clientIO_;
        auto aid      = agentId_;
        auto sid      = cfg_.sessionId;
        asio::post(cfg_.clientExecutor, [clientIO, aid, sid]() mutable {
            clientIO->sendToPeer(WireGetContext{.agentId = aid, .sessionId = sid});
        });
        return;
    }
    if (endpoint_) {
        auto ep  = endpoint_;
        auto aid = agentId_;
        auto sid = cfg_.sessionId;
        asio::post(agent_->ioCtx->get_executor(), [ep, aid, sid]() mutable {
            ep->submitLocalMessage(
                WireMessage{WireGetContext{.agentId = aid, .sessionId = sid}},
                0
            );
        });
    }
}

} // namespace agent
} // namespace agentxx
