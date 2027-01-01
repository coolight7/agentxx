#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/agent_type.h"
#include "agentxx/agent/io/host_endpoint.h"

#include "agentxx/agent/async_work_service.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/config_fragments.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/agent/host_messaging.h"
#include "agentxx/agent/session_claims.h"
#include "agentxx/agent/session_db.h"
#include "agentxx/agent/session_input_sink.h"
#include "agentxx/agent/session_list_db.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/base/input_types.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/hub.h"
#include "agentxx/event/naming.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/protocol/provider_common.h"
#include "agentxx/tools/subagent.h"
#include "agentxx/ui_desc/interrupt_presets.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/task_scope.h"
#include "asio/as_tuple.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/experimental/channel.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx_base/container_util.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <optional>
#include <set>
#include <sstream>

namespace agentxx {
namespace agent {

namespace {

/// 在 agent 上下文里找权限中间件 (未挂载或还没初始化完时返回空)
agentxx::middleware::PermissionMiddlewareHandle*
    findPermissionMiddleware(const std::shared_ptr<agentxx::agent::AgentContext>& ctx) {
    if (!ctx || !ctx->middlewareHandleContext) {
        return nullptr;
    }
    for (auto& handle : ctx->middlewareHandleContext->handles) {
        if (auto* permission
            = dynamic_cast<agentxx::middleware::PermissionMiddlewareHandle*>(handle.get())) {
            return permission;
        }
    }
    return nullptr;
}

/// 会话存储根候选 (不看创建者的存储开关: 请求显式要求会话存储时用)
std::string sessionStoreRootCandidateOf(const agentxx::agent::AgentConfig& config) {
    if (!config.sessionStoreDirectory.empty()) {
        return config.sessionStoreDirectory;
    }
    if (!config.dataDir.empty()) {
        return agentxx::agent::AgentConfigStatic::getSessionsDir(config.dataDir);
    }
    return {};
}

/// 会话存储根 (所有会话的 session.db 都放在这一层的各自子目录里)
/// - 创建者没开 `enableSessionStore` 或算不出存储根时返回空串 (会话只在内存)
/// - 主会话、agent 会话与一次性子代理共用同一个根, 互不嵌套:
///   `{会话存储根}/{会话 id}/session.db`; agent 会话的 agent 再建立会话也落同一层
std::string sessionStoreRootOf(const agentxx::agent::AgentConfig& config) {
    if (!config.enableSessionStore) {
        return {};
    }
    return sessionStoreRootCandidateOf(config);
}

/// 把子代理的模型固定到它的会话上
///
/// llm 节点按会话的模型选择取 provider, 会话没选过模型就回落到进程共享表的默认模型;
/// 于是配置里的 `model.use.subagent` 不生效, 子代理会跑到默认模型上。子代理是一次性
/// 运行, 模型在创建时就定下来, 不再交给节点按默认值解析。
///
/// - `args`:
///     - [ctx]          子代理上下文 (用它的模型表判断名字是否已注册)
///     - [session]      子代理会话
///     - [subagentName] 子代理名 (日志用)
///     - [modelName]    要固定的模型名 (空 = 没有配置, 保持默认模型)
void pinSubagentModelName(
    const std::shared_ptr<agentxx::agent::AgentContext>& ctx,
    const std::shared_ptr<agentxx::agent::Session>&      session,
    std::string_view                                     subagentName,
    std::string_view                                     modelName
) {
    if (modelName.empty() || !session) {
        return;
    }
    const bool  registered
        = (ctx && ctx->modelRegistry && ctx->modelRegistry->hasModel(modelName))
          || (ctx && ctx->agentConfig
              && ctx->agentConfig->availableModels.find(std::string{modelName})
                     != ctx->agentConfig->availableModels.end());
    if (!registered) {
        // 表里没有这个名字: 交给默认模型 (与固定之前一致), 只提示不中断
        XX_LOGW(
            "spawnOneTask `{}`: subagent model `{}` is not registered, using the default model",
            subagentName,
            modelName
        );
        return;
    }
    session->setModelName(modelName);
    XX_LOGD("spawnOneTask `{}`: model pinned to `{}`", subagentName, modelName);
}

} // namespace

// ===========================================================================
// AgentRegistry
// ===========================================================================

std::shared_ptr<AgentNode> AgentRegistry::get(std::string_view agentId) const {
    auto it = nodes_.find(agentId);
    return it == nodes_.end() ? nullptr : it->second;
}

bool AgentRegistry::contains(std::string_view agentId) const {
    return nodes_.contains(agentId);
}

void AgentRegistry::insert(std::shared_ptr<AgentNode> node) {
    assert(node && !node->agentId.empty());
    if (!node || node->agentId.empty()) {
        return;
    }
    // 重复 id 一律拒绝 (不覆盖): 覆盖会让旧节点成为孤儿 ——
    // 它的总线服务、子代理、会话仍在, 但谁也找不到它了
    if (nodes_.contains(node->agentId)) {
        XX_LOGE(
            "AgentRegistry::insert: agentId '{}' already registered, insert rejected",
            node->agentId
        );
        return;
    }
    nodes_.emplace(node->agentId, std::move(node));
}

void AgentRegistry::remove(std::string_view agentId) {
    // 异构查找删除, 免除 string_view→string 拷贝 (libc++ 无 C++23 异构 erase)
    utilxx_base::eraseHeterogeneous(nodes_, agentId);
}

size_t AgentRegistry::size() const {
    return nodes_.size();
}

std::vector<std::shared_ptr<AgentNode>> AgentRegistry::childrenOf(std::string_view parentAgentId
) const {
    std::vector<std::shared_ptr<AgentNode>> out;
    for (const auto& [id, node] : nodes_) {
        if (node->parentAgentId == parentAgentId) {
            out.push_back(node);
        }
    }
    return out;
}

void AgentRegistry::clear() {
    nodes_.clear();
}

// ===========================================================================
// AgentHost
// ===========================================================================

std::shared_ptr<AgentHost> AgentHost::create(Config cfg) {
    std::shared_ptr<AgentHost> host(new AgentHost(std::move(cfg)));
    // 异步任务管理器 (进程一份): 队列/额度/任务表都挂在它上面
    host->asyncWork_ = AsyncWorkService::create(host);
    // agent 节点容器总线: 派生与跨 agent 消息服务
    std::weak_ptr<AgentHost> self = host;

    // 主 agent 上下文先挂上容器共享设施 (不等到 attachRoot):
    // 插件在 `start` 里就会建自己的根 (`agentxx.agent.runtime` 的 mount_root),
    // 而 start 发生在 attachRoot 之前 —— 等挂载时才注入的话, 那时插件已经因为
    // "本进程没有 agent 容器"被拒。与挂载时走同一个 injectShared, 重复调用无变化。
    if (auto primary = host->cfg_.primaryAgent.lock(); primary != nullptr) {
        host->injectShared(primary);
    }

    // agent.spawn (RR): 任意调用方经 agent 节点容器总线派生独立子代理
    // (包装为单任务批量请求, 统一走 spawnBatch 路径)
    host->hostBus_
        ->getRR<events::RequestHostSpawn, events::RespHostSpawn>(events::HostTopic::AgentSpawn)
        .registerServer(
            [self](const events::RequestHostSpawn& req, size_t)
                -> asio::awaitable<events::RespHostSpawn> {
                auto ptr = self.lock();
                if (!ptr) {
                    co_return events::RespHostSpawn{
                        .hasError     = true,
                        .errorMessage = "AgentHost no longer available",
                    };
                }
                auto batchResp = co_await ptr->spawnBatch(events::RequestSubagentBatch{
                    .parentAgentName = "",
                    .parentSessionId  = req.parentAgentId,
                    .cancelToken     = req.cancelToken,
                    .tasks           = {
                        events::SubagentBatchItem{
                            .agentType   = req.name,
                            .systemPrompt = req.systemPrompt,
                            .message      = req.message,
                            .resultId     = "",
                        },
                    },
                });
                if (batchResp.results.empty()) {
                    co_return events::RespHostSpawn{
                        .hasError     = true,
                        .errorMessage = "AgentHost: spawn returned no result",
                    };
                }
                const auto& item = batchResp.results[0];
                co_return events::RespHostSpawn{
                    .agentId      = item.agentId,
                    .content      = item.content,
                    .hasError     = item.hasError,
                    .errorMessage = item.errorMessage,
                };
            }
        );

    // agent.message (RR): 任意→任意 agent 消息 (mailbox 路由)
    host->hostBus_
        ->getRR<events::RequestHostMessage, events::RespHostMessage>(events::HostTopic::AgentMessage)
        .registerServer(
            [self](const events::RequestHostMessage& req, size_t)
                -> asio::awaitable<events::RespHostMessage> {
                auto ptr = self.lock();
                if (!ptr) {
                    co_return events::RespHostMessage{
                        .hasError     = true,
                        .errorMessage = "AgentHost no longer available",
                    };
                }
                co_return co_await ptr->messaging().sendMessage(req);
            }
        );

    return host;
}

AgentHost::AgentHost(Config cfg) :
    cfg_(std::move(cfg)) {
    if (cfg_.ioCtx) {
        ioCtx_ = cfg_.ioCtx;
    } else {
        ioCtx_ = std::make_shared<asio::io_context>();
    }
    hostBus_ = std::make_shared<agentxx::events::EventBus>(ioCtx_->get_executor());
    // 待处理中断表: 所有会话的中断询都登记在这里 (构造即可用, 不需要等到有端点)
    interrupts_ = std::make_unique<PendingInterruptCenter>(*this);
    // 插件管理器: 构造即建 (插件执行线程 + 工作池随之起来), 没配插件也不空着 ——
    // 插件在 `start` 里就会建自己的根, 那时就要有管理器与总线的镜像。
    pluginHost_ = std::make_shared<agentxx::plugin::PluginManager>(
        cfg_.primaryAgent,
        cfg_.pluginWorkerThreads
    );
    pluginHost_->setIoExecutor(ioCtx_->get_executor());
}

AgentHost::~AgentHost() = default;

std::shared_ptr<asio::io_context> AgentHost::ioCtx() {
    return ioCtx_;
}

std::shared_ptr<agentxx::events::EventBus> AgentHost::hostBus() {
    return hostBus_;
}

std::shared_ptr<asio::thread_pool> AgentHost::threadPool() {
    return pluginHost_ ? pluginHost_->workerPool() : nullptr;
}

AgentRegistry& AgentHost::registry() {
    return registry_;
}

std::shared_ptr<agentxx::plugin::PluginManager> AgentHost::pluginHost() const {
    return pluginHost_;
}

AsyncWorkService& AgentHost::asyncWork() {
    return *asyncWork_;
}

const AsyncWorkService& AgentHost::asyncWork() const {
    return *asyncWork_;
}

SessionClaims& AgentHost::sessionClaims() {
    return sessionClaims_;
}

const SessionClaims& AgentHost::sessionClaims() const {
    return sessionClaims_;
}

HostMessaging& AgentHost::messaging() {
    return messaging_;
}

const HostMessaging& AgentHost::messaging() const {
    return messaging_;
}

PendingInterruptCenter& AgentHost::interrupts() {
    return *interrupts_;
}

const PendingInterruptCenter& AgentHost::interrupts() const {
    return *interrupts_;
}

void AgentHost::broadcastToClients(WireMessage msg) {
    // 没有端点时没有客户端可推 (直接调用与服务未启动)
    if (endpoint_) {
        endpoint_->publishHost(std::move(msg));
    }
}

asio::awaitable<void> AgentHost::loadPluginsAsync() {
    if (pluginsLoaded_) {
        co_return; // 幂等: 插件只加载一次
    }
    pluginsLoaded_ = true;
    if (cfg_.pluginList.empty()) {
        co_return;
    }
    // 管理器已在构造函数建好 (含插件执行线程与工作池), 这里只加载配置里的插件
    if (!pluginHost_) {
        co_return;
    }
    XX_LOGI("Loading {} plugin(s) into the agent host", cfg_.pluginList.size());
    co_await pluginHost_->loadConfiguredPlugins(cfg_.pluginList);
    XX_LOGI("Plugin host ready: {} instance(s)", pluginHost_->list().size());
    co_return;
}

std::shared_ptr<agentxx::agent::ModelProviderRegistry> AgentHost::modelRegistry() const {
    return modelRegistry_;
}

std::shared_ptr<BaseAgent> AgentHost::rootAgent() const {
    return rootAgent_;
}

void AgentHost::attachRoot(std::shared_ptr<BaseAgent> rootAgent) {
    assert(rootAgent && "attachRoot: root agent is null");
    if (rootAgent_) {
        XX_LOGW("AgentHost::attachRoot: root already attached, ignored");
        return;
    }
    MountSpec spec;
    spec.agentId  = "root";
    spec.primary  = true;
    spec.owner    = {};
    if (mountRoot(std::move(rootAgent), std::move(spec)).empty()) {
        XX_LOGE("AgentHost::attachRoot: refusing to mount this agent (see the reason above)");
    }
}

void AgentHost::injectShared(std::shared_ptr<agentxx::agent::AgentContext> ctx) {
    if (!ctx) {
        return;
    }
    // 共享基础设施: threadPool 上提共享 (避免每 agent 一份线程池),
    // host 引用 (供节点/工具经 AgentContext 知道 agent 节点容器)
    ctx->threadPool = threadPool();
    ctx->host       = weak_from_this();
    // 模型注册表: 进程一份 (provider 实例与模型清单共用, 所有 AgentNode 共享)。
    // 表还是空的, 由各个 agent 的 `initModelRegistry` 依次填 (只补表里没有的)。
    if (!modelRegistry_) {
        modelRegistry_ = std::make_shared<agentxx::agent::ModelProviderRegistry>();
    }
    // 调用方自己建了 agent 并先 `init()` 再挂进来时, 那份是它自建的:
    // 把里面的模型并进共享表再换指针 (否则先 init 时认识的模型会白丢)
    // - 已注入/已创建的 provider 实例也一并搬过去 (测试注入的假 provider 不该因换表失效)
    if (ctx->modelRegistry && ctx->modelRegistry != modelRegistry_) {
        for (const auto& name : ctx->modelRegistry->listModelNames()) {
            if (!modelRegistry_->hasModel(name)) {
                modelRegistry_->registerModel(name, ctx->modelRegistry->getModelConfig(name));
            }
        }
        modelRegistry_->takeProviderCacheFrom(*ctx->modelRegistry);
    }
    ctx->modelRegistry = modelRegistry_;
    // 插件管理器: 一律用容器这一份 (进程唯一)。
    // 不注入的话 BaseAgent::init 会自建一份管理器 (ownsPluginHost_=true),
    // 那就又跑了一份插件实例 —— 插件的根也因此会跟着建第二份管理器。
    // policy 为 None 的 agent 不挂任何插件, 也不注管理器。
    if (pluginHost_ && !ctx->pluginManager
        && ctx->agentConfig->pluginMountPolicy != PluginMountPolicy::None) {
        ctx->pluginManager      = pluginHost_;
        ctx->pluginManagerOwned = false; // 进程共享管理器: 不随本 agent 析构卸载
    }
}

size_t AgentHost::registerSubagentService(std::shared_ptr<BaseAgent> rootAgent) {
    if (!rootAgent) {
        return 0;
    }
    auto ctx = rootAgent->getContext();
    if (!ctx || !ctx->bus) {
        XX_LOGW("AgentHost: root agent bus is null, subagent delegation unavailable for it");
        return 0;
    }
    // 根的全局总线上 registerServer 子代理委派 (中断路径, 统一批量语义):
    // - SubAgentManagerTool 抛 NodeInterrupt → BaseAgent 中断循环 →
    //   agentContext->bus->request(service.subagent, RequestSubagentBatch) → 到达本容器
    // - 容器派生独立 agent 运行 (单任务 = 1 个 task), 结果经 interruptResult 写回
    // - 闭包把该根的上下文带进 spawnBatch: 派生配置/工具继承/用量记账
    //   都落到那一个根 (多根场景下不能串到内置根)
    std::weak_ptr<AgentHost>    self = weak_from_this();
    std::weak_ptr<AgentContext> rootCtx = ctx;
    auto&                       rr = ctx->bus->getRR<events::RequestSubagentBatch, events::RespSubagentBatch>(
        events::Topic::Subagent
    );
    return rr.registerServer(
        [self, rootCtx](const events::RequestSubagentBatch& req, size_t)
            -> asio::awaitable<events::RespSubagentBatch> {
            auto ptr = self.lock();
            if (!ptr) {
                co_return events::RespSubagentBatch{};
            }
            co_return co_await ptr->spawnBatch(req, rootCtx.lock());
        }
    );
}

std::string AgentHost::mountRoot(std::shared_ptr<BaseAgent> agent, MountSpec spec) {
    assert(agent && "mountRoot: agent is null");
    if (!agent) {
        return {};
    }
    auto ctx = agent->getContext();
    assert(ctx && "mountRoot: agent context is null");
    if (!ctx) {
        return {};
    }

    // ---- 预算: 根数上限 ----
    if (roots_.size() >= cfg_.maxRoots) {
        XX_LOGE(
            "AgentHost::mountRoot: refusing to mount, root count limit {} reached (AgentHost::Config::maxRoots)",
            cfg_.maxRoots
        );
        return {};
    }

    // ---- agentId: 空则生成 `ext:<owner>:<n>` ----
    std::string agentId = spec.agentId;
    if (agentId.empty()) {
        const std::string owner = spec.owner.empty() ? std::string{"host"} : spec.owner;
        agentId                 = fmt::format("ext:{}:{}", owner, ++rootSeq_);
    }
    // 重复 id 一律拒绝: 覆盖会让旧节点成为孤儿 (它的总线服务还在, 但谁也找不到)
    if (registry_.contains(agentId) || findMountedRoot(agentId) != nullptr) {
        XX_LOGE(
            "AgentHost::mountRoot: refusing to mount, agentId '{}' is already taken (existing roots are not replaced)",
            agentId
        );
        return {};
    }
    if (!ctx->agentId.empty() && ctx->agentId != "root" && ctx->agentId != agentId) {
        // 上下文里的 agentId 是插件引用的身份, 与容器的登记 id 必须一致
        XX_LOGW(
            "AgentHost::mountRoot: context agentId '{}' differs from mount id '{}', using the mount id",
            ctx->agentId,
            agentId
        );
    }
    ctx->agentId = agentId;

    // ---- 会话存储根: 同一份磁盘会话只能由一个 agent 写 ----
    if (!sessionClaims_.claimStoreRoot(*ctx, agentId)) {
        XX_LOGE("AgentHost::mountRoot: refusing to mount '{}' (session store root already taken by another agent)", agentId);
        return {};
    }

    // ---- 共享基础设施 + 插件管理器 ----
    injectShared(ctx);

    // ---- 节点登记: 根一律 depth=0 / 无父节点 ----
    auto node               = std::make_shared<AgentNode>();
    node->agentId           = agentId;
    node->name              = ctx->agentConfig ? ctx->agentConfig->agentName : agentId;
    node->parentAgentId     = "";
    node->depth             = 0;
    node->agent             = agent;
    registry_.insert(std::move(node));

    // ---- 子代理委派服务 (每根一个) ----
    MountedRoot mounted;
    mounted.agentId = agentId;
    mounted.owner   = spec.owner;
    mounted.primary = spec.primary;
    mounted.agent   = agent;
    if (spec.registerSubagentService) {
        mounted.subagentServerId = registerSubagentService(agent);
        // agent 会话工具 (run / cancel / query) 的请求也落在每个根的全局总线上
        registerAgentService(
            ctx,
            &mounted.agentServiceRunId,
            &mounted.agentServiceCancelId,
            &mounted.agentServiceQueryId
        );
    }
    if (spec.primary) {
        rootAgent_ = agent;
    }
    roots_.push_back(std::move(mounted));
    if (endpoint_) {
        const std::string rootName
            = (ctx->agentConfig && !ctx->agentConfig->agentName.empty()) ? ctx->agentConfig->agentName
                                                                          : agentId;
        endpoint_->onRootMounted(agent, agentId, rootName, spec.owner, spec.primary);
    }

    XX_LOGI(
        "AgentHost: mounted root '{}' (owner='{}', primary={}, subagentService={}, roots={}/{})",
        agentId,
        spec.owner,
        spec.primary,
        roots_.back().subagentServerId != 0,
        roots_.size(),
        cfg_.maxRoots
    );
    return agentId;
}

std::shared_ptr<BaseAgent> AgentHost::createAgent(std::shared_ptr<AgentConfig> config) {
    // 根与容器共用同一条 IO 线程: ioCtx 与建在它上面的事件总线在构造时就交给 BaseAgent,
    // 不事后替换 (替换总线会把构造期已经挂上的订阅丢掉)。
    // 子代理也走同一条构造路径 (见 spawnOneTask), 区别只在引擎的运行方式。
    auto agent = createAgentInstance(
        std::move(config),
        ioCtx_,
        std::make_shared<agentxx::events::EventBus>(ioCtx_->get_executor())
    );
    if (!agent) {
        return nullptr;
    }
    // 共享基础设施在这里就注好: 调用方通常先 `init()` 再 `mountRoot()`, 等挂载时才注入
    // 的话 `init` 会先自建一份 (模型注册表就是这样——晚注入等于白建一份 provider 缓存)。
    // 挂载时的 `injectShared` 因此只是一次幂等的补调。
    if (agent->agentContext) {
        injectShared(agent->agentContext);
    }
    return agent;
}

MountedRoot* AgentHost::findMountedRoot(std::string_view agentId) {
    for (auto& item : roots_) {
        if (item.agentId == agentId) {
            return &item;
        }
    }
    return nullptr;
}

bool AgentHost::unmountRoot(std::string_view agentId) {
    auto it = std::find_if(roots_.begin(), roots_.end(), [agentId](const MountedRoot& item) {
        return item.agentId == agentId;
    });
    if (it == roots_.end()) {
        return false;
    }
    if (it->primary) {
        // 内置根不随外部请求卸载: 它是进程自己的会话入口
        XX_LOGW("AgentHost::unmountRoot: built-in root '{}' cannot be unmounted", agentId);
        return false;
    }
    // 调用方看到的结果立即生效: 子代理服务注销、根表与节点表摘掉、会话目录占用释放。
    // 之后 rootCount() / findRoot() / registry().contains() / 挂根预算都不再算这个根。
    std::string id{agentId};
    unregisterSubagentService(id);
    roots_.erase(it);
    if (rootAgent_ && rootAgent_->getContext() && rootAgent_->getContext()->agentId == id) {
        rootAgent_.reset();
    }
    auto pending = detachNodeForClose(id);
    // 父销毁级联: 被摘节点创建的 agent 会话立即一并销毁 (不等空闲计时)
    detachAgentSessionsOf(pending);
    sessionClaims_.releaseStoreRoot(id);
    // 真正的销毁要等该 agent 的插件 stop 与 session 写入磁盘 (agent->shutdownAsync), 只能是
    // 协程: 投递到容器 io 线程保活执行, 不在当前调用栈同步做 —— 插件在自己的 stop 里
    // 卸根时, 实例还挂在该根的挂载上 (实例未进入 Closed, 插件 unmount 回调还能跑),
    // 同步打掉 agent 会留下"实例已关但挂载记录还在"的残局。
    if (!pending.empty()) {
        scheduleShutdownAsync(std::move(pending));
    }
    if (endpoint_) {
        endpoint_->onRootUnmounted(id);
    }
    XX_LOGI("AgentHost: unmounted root '{}'", agentId);
    return true;
}

std::vector<AgentHost::PendingClose> AgentHost::detachNodeForClose(std::string_view agentId) {
    std::vector<PendingClose> out;
    // 先子后父: 父上下文不能在子节点关闭完成前释放 (与 destroyAgentAsync 同一顺序)
    for (auto& child : registry_.childrenOf(agentId)) {
        if (!child) {
            continue;
        }
        auto sub = detachNodeForClose(child->agentId);
        out.insert(
            out.end(),
            std::make_move_iterator(sub.begin()),
            std::make_move_iterator(sub.end())
        );
    }
    if (auto node = registry_.get(agentId)) {
        auto agent = node->agent;
        registry_.remove(agentId);
        if (agent && agent->agentContext && agent->agentContext->sessions) {
            // 节点销毁: 它名下会话的待处理中断标为失效, 权限组里的会话条目一并清掉
            for (const auto& item : agent->agentContext->sessions->all()) {
                interrupts_->invalidateSession(item.first);
                if (auto& group = agent->agentContext->permissionGroup; group) {
                    group->forgetSession(item.first);
                }
            }
        }
        if (agent) {
            out.push_back(PendingClose{std::move(agent), std::string{agentId}});
        }
    }
    return out;
}

void AgentHost::scheduleShutdownAsync(std::vector<PendingClose> pending) {
    auto self = weak_from_this().lock();
    if (!self) {
        // 容器已在销毁: 节点留给 pending 按引用计数释放
        XX_LOGW("AgentHost: cannot schedule shutdown ({} agent(s)); host is going away", pending.size());
        return;
    }
    auto ex = ioCtx_->get_executor();
    asio::post(
        ex,
        [self, pending = std::move(pending)]() mutable {
            asio::co_spawn(
                self->ioCtx_->get_executor(),
                [self, pending = std::move(pending)]() mutable -> asio::awaitable<void> {
                    for (auto& item : pending) {
                        if (!item.agent) {
                            continue;
                        }
                        // 会话节点: 先等它的会话驱动循环退出, 再关闭 agent
                        if (item.runtime) {
                            co_await item.runtime->waitDriverExit();
                        }
                        if (!co_await item.agent->shutdownAsync(std::chrono::seconds{30})) {
                            XX_LOGE(
                                "AgentHost: deferred shutdown failed for agent `{}`",
                                item.agentId
                            );
                        }
                    }
                },
                asio::detached
            );
        }
    );
}

size_t AgentHost::unmountRootsByOwner(std::string_view owner) {
    // 先取 id 快照: unmountRoot 会改 roots_
    std::vector<std::string> ids;
    for (const auto& item : roots_) {
        if (!item.primary && item.owner == owner) {
            ids.push_back(item.agentId);
        }
    }
    size_t removed = 0;
    for (const auto& id : ids) {
        if (unmountRoot(id)) {
            ++removed;
        }
    }
    return removed;
}

void AgentHost::unregisterSubagentService(std::string_view agentId) {
    auto* mounted = findMountedRoot(agentId);
    if (!mounted) {
        return;
    }
    auto ctx = mounted->agent ? mounted->agent->getContext() : nullptr;
    if (mounted->subagentServerId != 0 && ctx && ctx->bus) {
        ctx->bus->getRR<events::RequestSubagentBatch, events::RespSubagentBatch>(
                      events::Topic::Subagent
        )
            .unregisterServer(mounted->subagentServerId);
        mounted->subagentServerId = 0;
    }
    // 根卸载 / 销毁时一并注销 agent 会话服务
    unregisterAgentService(
        ctx,
        mounted->agentServiceRunId,
        mounted->agentServiceCancelId,
        mounted->agentServiceQueryId
    );
}

std::shared_ptr<BaseAgent> AgentHost::findRoot(std::string_view agentId) const {    for (const auto& item : roots_) {
        if (item.agentId == agentId) {
            return item.agent;
        }
    }
    return nullptr;
}

std::vector<MountedRoot> AgentHost::roots() const {
    return roots_;
}
// ===========================================================================
// 连接端点与控制面 (host 级)
// ===========================================================================

void AgentHost::setEndpointConfig(EndpointConfig cfg) {
    endpointConfig_ = std::make_shared<EndpointConfig>(cfg);
    if (endpoint_) {
        endpoint_->setConfig(*endpointConfig_);
    }
}

std::shared_ptr<HostEndpoint> AgentHost::endpoint() {
    if (endpoint_) {
        return endpoint_;
    }
    EndpointConfig cfg = endpointConfig_ ? *endpointConfig_ : EndpointConfig{};
    endpoint_          = HostEndpoint::create(shared_from_this(), cfg);
    // 已挂载的根补登记 (端点晚于根挂载时创建)
    for (const auto& root : roots_) {
        if (!root.agent) {
            continue;
        }
        std::string rootName = root.agentId;
        if (auto ctx = root.agent->getContext(); ctx && ctx->agentConfig
            && !ctx->agentConfig->agentName.empty()) {
            rootName = ctx->agentConfig->agentName;
        }
        endpoint_->onRootMounted(root.agent, root.agentId, rootName, root.owner, root.primary);
    }
    return endpoint_;
}

void AgentHost::setControlPlane(std::shared_ptr<agentxx::control::ControlPlane> plane) {
    controlPlane_ = std::move(plane);
}

std::shared_ptr<agentxx::control::ControlPlane> AgentHost::controlPlane() const {
    return controlPlane_;
}

std::shared_ptr<BaseAgent> AgentHost::createAgentInstance(
    std::shared_ptr<AgentConfig>               config,
    std::shared_ptr<asio::io_context>          ioCtx,
    std::shared_ptr<agentxx::events::EventBus> bus
) {
    if (cfg_.agentFactory) {
        return cfg_.agentFactory(std::move(config), std::move(ioCtx), std::move(bus));
    }
    // 默认: CodeAgent (轻量子代理配置下仅创建廉价内置工具, 不重复建连)
    return std::make_shared<CodeAgent>(std::move(config), std::move(ioCtx), std::move(bus));
}

std::shared_ptr<AgentConfig> AgentHost::makeSubagentConfig(
    std::shared_ptr<AgentConfig> parentConfig,
    const SubagentInherit&       inherit
) const {
    assert(parentConfig && "makeSubagentConfig: parent config is null");
    auto cfg = std::make_shared<AgentConfig>(*parentConfig);
    // 子代理默认轻量: 不重复建立 MCP 连接 / 不加载插件 / RAG / CodeGraph,
    // 不注入父级 Skill/Memory
    // - 逐项开关由 `inherit` 决定: 缺省全关 = 旧行为; 委派方要求"与主会话
    //   完全一致"时打开对应项 (见 SubagentInherit)
    if (!inherit.mcp) {
        cfg->mcpServerUrls.clear();
    }
    // 加载表始终清空: 子代理只使用进程共享的插件管理器 (插件只加载一次)
    cfg->plugins.clear();
    if (!inherit.plugins) {
        // 子代理默认不挂载任何插件 (最小权限); 继承时保留父的挂载策略/名单/
        // 排除/挂载参数 —— 插件工具是 mount 时写进 per-agent ToolRegistry 的,
        // 不挂载就不存在
        cfg->pluginMountPolicy = PluginMountPolicy::None;
        cfg->pluginMountList.clear();
    }
    if (!inherit.rag) {
        cfg->ragDocsPaths.clear();
    }
    if (!inherit.skills) {
        cfg->skillDirPaths.clear();
    }
    if (!inherit.memory) {
        cfg->memoryFilePaths.clear();
    }
    // 先清掉从父配置拷来的会话存储: spawnOneTask 按创建者主会话的开关
    // 重新决定 (开启时写到创建者会话目录下的 `agent/`)
    cfg->enableSessionStore = false;
    cfg->sessionStoreDirectory.clear();
    // 模型: 与旧 subgraph 语义一致, 默认使用配置的 subagent 模型
    // - `currentModelName` 一起改: 它就是本 agent 的"配置选定模型", 嵌入式/FFI
    //   这种没有进程共享表的场景建表时按它定默认, 与固定的会话选择保持一致
    if (cfg->subagentModel.has_value()) {
        cfg->model = *cfg->subagentModel;
        if (!cfg->model.name.empty()) {
            cfg->currentModelName = cfg->model.name;
        }
    }
    return cfg;
}

std::string AgentHost::nextAgentId() {
    return fmt::format("agent_{}", ++agentIdSeq_);
}

std::string AgentHost::primaryRootAgentId() const {
    for (const auto& item : roots_) {
        if (item.primary) {
            return item.agentId;
        }
    }
    return {};
}

asio::awaitable<std::shared_ptr<AgentHost::CreatedAgentSession>>
    AgentHost::createAgentSessionFromRequest(
        events::RequestAgentRun           req,
        std::string                   agentType,
        std::string                   requestedSessionId,
        std::shared_ptr<AgentContext> callerCtx,
        std::string                   callerSessionId,
        std::shared_ptr<AgentConfig>  baseConfig,
        std::string                   creatorAgentIdHint,
        std::string&                  error
    ) {
    // 父配置取**发起请求那一个根 / 那个创建者**的: 多根时子代理的工具继承/记账/提示词
    // 都该跟随它所在的根, 不能一律用内置根
    // - 后台任务带提交快照 (baseConfig): 创建者已销毁也能派生
    auto requestCtx = callerCtx ? callerCtx : (rootAgent_ ? rootAgent_->getContext() : nullptr);
    std::shared_ptr<AgentConfig> parentConfig
        = baseConfig ? baseConfig : (requestCtx ? requestCtx->agentConfig : nullptr);
    if (!parentConfig) {
        error = "AgentHost: root agent not attached, cannot derive agent session config";
        co_return nullptr;
    }

    // 可寻址会话: 接受外部输入 (建运行时并登记); 一次性子代理为 false
    const bool addressable = req.acceptExternalInput.value_or(true);
    // 同上下文模式: 会话 id 是父会话 id (子代理与父会话共享上下文前缀与模型)
    const bool sameContext = !req.sameContextSessionId.empty();
    // 会话种类: 空 = 派生会话 (subagent); 指定时必须能认出
    SessionKind sessionKind = SessionKind::Subagent;
    if (!req.sessionKind.empty() && !parseSessionKind(req.sessionKind, &sessionKind)) {
        error = fmt::format(
            "Arg `session_kind` must be one of [agent, subagent] (got `{}`)",
            req.sessionKind
        );
        co_return nullptr;
    }

    // 授权策略覆盖: 请求给了值就写会话覆盖, 空 = 继承创建者会话 (不写覆盖)
    std::optional<agentxx::base::AccessPolicy> accessPolicyOverride;
    if (!req.accessPolicy.empty()) {
        agentxx::base::AccessPolicy parsed = agentxx::base::AccessPolicy::Ask;
        if (!agentxx::base::parseAccessPolicy(req.accessPolicy, &parsed)) {
            error = fmt::format(
                "Arg `access_policy` must be one of [ask, allow, deny] (got `{}`)",
                req.accessPolicy
            );
            co_return nullptr;
        }
        accessPolicyOverride = parsed;
    }

    // ---- 环境继承 (插件 / MCP / Skill / Memory / RAG) ----
    // - 缺省全继承 (与 agentxx_agent_run 同一套工具)
    // - 委派请求显式给 none() 时是轻量子代理 (只有内置 / 中间件工具)
    // - 「无工具运行」(tools=[] / toolExecutionDisabled, 如上下文压缩) 不挂插件:
    //   挂了也用不上, 只是白白多一次 N 个插件的 mount
    SubagentInherit inherit = req.inherit.value_or(SubagentInherit::full());
    if (inherit.plugins) {
        const bool noTools = req.toolExecutionDisabled
                             || (req.tools.has_value() && req.tools->is_array()
                                 && req.tools->empty());
        if (noTools) {
            inherit.plugins = false;
        }
    }
    auto subCfg = makeSubagentConfig(parentConfig, inherit);
    if (inherit.any()) {
        XX_LOGI(
            "createAgentSession `{}`: inherit plugins={} mcp={} skills={} memory={} rag={}",
            agentType,
            inherit.plugins,
            inherit.mcp,
            inherit.skills,
            inherit.memory,
            inherit.rag
        );
    }

    // ---- 工作目录继承: 跟随父会话当前生效的工作目录 ----
    // - 生效值 = worktree 绑定 > 会话工作目录覆写 > agent 配置的 work_dir
    //   (见 AgentContext::getSessionWorkDir); 文件工具的相对路径解析、权限路径
    //   规范化与子进程 cwd 都落在这里
    // - 请求里的 workingDirectory 非空时在后面覆盖: 创建者先销毁也能沿用提交时的工作目录
    if (requestCtx) {
        const auto effectiveWorkDir = requestCtx->getSessionWorkDir(callerSessionId);
        if (!effectiveWorkDir.empty()) {
            subCfg->workDir = effectiveWorkDir;
        }
        // worktree 绑定: 除工作目录外还记下继承标记, 提示词中间件据此注入
        // "继承隔离" 提醒 (避免子代理再创建嵌套 worktree 或改写主检出)
        auto parentSession
            = requestCtx->sessions ? requestCtx->sessions->get(callerSessionId) : nullptr;
        if (parentSession && !parentSession->getWorktreeBinding().path.empty()) {
            subCfg->overrides.inheritedWorktreePath = parentSession->getWorktreeBinding().path;
        }
    }

    // ---- 请求里的配置覆盖 (模型 / 工作目录 / 语言 / 挂载 / 权限路径) ----
    if (!req.model.empty()) {
        subCfg->currentModelName = req.model;
        const auto it = subCfg->availableModels.find(req.model);
        if (it != subCfg->availableModels.end()) {
            subCfg->model = it->second;
        }
    }
    if (!req.workingDirectory.empty()) {
        subCfg->workDir = req.workingDirectory;
    }
    if (!req.language.empty()) {
        subCfg->language         = normalizeLanguage(req.language);
        subCfg->languageExplicit = true;
    }
    // 插件挂载 (与 yaml `plugin.mount` 同构; 解析规则与运行期插件配置共用一份)
    if (req.pluginMount.has_value()) {
        std::string err;
        if (!applyPluginMountJson(*subCfg, *req.pluginMount, /*strict=*/false, &err)) {
            XX_LOGW("agent session: invalid plugin mount ({}), ignored", err);
        }
    }
    // MCP: 字符串写法 `namespace=url` 或纯 url (命名空间由 url 推导)
    if (!req.mcpServers.empty()) {
        subCfg->mcpServerUrls.clear();
        for (const auto& raw : req.mcpServers) {
            if (raw.empty()) {
                continue;
            }
            std::string     ns;
            McpServerConfig server;
            if (!parseMcpServerEntry(raw, ns, server)) {
                XX_LOGW("agent session: invalid mcp server entry `{}`, skipped", raw);
                continue;
            }
            subCfg->mcpServerUrls[ns] = std::move(server);
        }
    }
    // Skill / Memory / RAG 与权限边界 (只追加, 不覆盖创建者已有规则)
    for (const auto& path : req.skills) {
        if (!path.empty()) {
            subCfg->skillDirPaths.push_back(path);
        }
    }
    for (const auto& path : req.memoryFiles) {
        if (!path.empty()) {
            subCfg->memoryFilePaths.push_back(path);
        }
    }
    for (const auto& path : req.ragDocuments) {
        if (!path.empty()) {
            subCfg->ragDocsPaths.push_back(path);
        }
    }

    // ---- 工具策略 (无工具 / 继承父 / 自定义白名单) ----
    // - 白名单非空即过滤 (AgentConfig::toolWhitelist)
    // - `[]` = 无工具: 请求里不放任何工具定义, 同时不执行工具
    const bool noToolsRequested
        = req.tools.has_value() && req.tools->is_array() && req.tools->empty();
    if (req.tools.has_value()) {
        if (req.tools->is_array()) {
            subCfg->toolWhitelist.clear();
            if (req.tools->empty()) {
                // []: 无工具 (纯文本回答)
                subCfg->overrides.requestToolsOverride
                    = std::make_shared<const std::vector<neograph::ChatTool>>();
                subCfg->overrides.toolExecutionDisabled = true;
                XX_LOGD("createAgentSession `{}`: tool policy = none", agentType);
            } else if (req.tools->size() == 1 && (*req.tools)[0].is_string()
                       && (*req.tools)[0].get<std::string>() == "*") {
                // ["*"]: 全部继承父 agent 工具 (解析为父工具名白名单;
                // 未创建的父工具名自然跳过, 不报错)
                if (requestCtx) {
                    subCfg->toolWhitelist = requestCtx->toolNames;
                }
                XX_LOGD(
                    "createAgentSession `{}`: tool policy = inherit parent ({} tools)",
                    agentType,
                    subCfg->toolWhitelist.size()
                );
            } else {
                // [name, ...]: 自定义白名单
                for (const auto& item : *req.tools) {
                    if (item.is_string()) {
                        subCfg->toolWhitelist.push_back(item.get<std::string>());
                    }
                }
                XX_LOGD(
                    "createAgentSession `{}`: tool policy = custom ({} tools)",
                    agentType,
                    subCfg->toolWhitelist.size()
                );
            }
        } else {
            XX_LOGW("createAgentSession `{}`: invalid `tools` (not array), ignored", agentType);
        }
    } else if (addressable && !sameContext && requestCtx) {
        // 会话入口未指定工具策略: 与创建者同一套工具名表
        subCfg->toolWhitelist = requestCtx->toolNames;
    }

    // ---- 上下文压缩开关 (缺省跟随派生配置) ----
    if (req.enableSummarization.has_value()) {
        subCfg->enableSummarization = *req.enableSummarization;
        XX_LOGD(
            "createAgentSession `{}`: enableSummarization = {}",
            agentType,
            *req.enableSummarization
        );
    }

    // ---- 同上下文运行: 前缀复用与工具执行策略 ----
    // - inheritRequestTools: 继承父会话上一次请求的工具定义 (请求前缀一致)
    // - toolExecutionDisabled: 本次运行不执行任何工具 (工具定义只用于保持前缀一致)
    if (sameContext) {
        subCfg->overrides.toolExecutionDisabled = req.toolExecutionDisabled;
        if (req.inheritRequestTools && requestCtx) {
            auto parentTools = requestCtx->lastRequestTools;
            if (parentTools && !parentTools->empty()) {
                // 继承时父工具定义必须原样出现在请求里 (数量/顺序/内容逐字节一致),
                // 因此不再按白名单过滤: 子代理本来也不执行工具
                subCfg->toolWhitelist.clear();
                subCfg->overrides.requestToolsOverride = std::move(parentTools);
                XX_LOGD(
                    "createAgentSession `{}`: inherit request tools ({} definitions)",
                    agentType,
                    subCfg->overrides.requestToolsOverride->size()
                );
            } else {
                // 捕获不到 (进程刚启动 / 没有历史请求): 退回旧行为, 不承诺命中
                XX_LOGD(
                    "createAgentSession `{}`: no captured request tools, inherit skipped",
                    agentType
                );
            }
        }
    }
    // `tools: []` 的"不执行工具"不能被同上下文开关覆盖
    if (noToolsRequested) {
        subCfg->overrides.toolExecutionDisabled = true;
    }

    // ---- 系统提示词 ----
    // - 可寻址会话: agent 模板自带提示词优先, 其次请求指定, 再次沿用创建者会话的提示词
    // - 一次性子代理: 沿用请求的 systemPrompt (同上下文或给了 systemPrompt 才保留)
    std::string sessionPrompt;
    if (addressable) {
        const AgentTypeSpec* typeSpec = (requestCtx && requestCtx->agentTypes)
                                            ? requestCtx->agentTypes->find(agentType)
                                            : nullptr;
        const std::string callerPrompt
            = requestCtx ? tools::callerSystemPrompt(requestCtx, callerSessionId) : std::string{};
        const std::string templatePrompt = typeSpec ? typeSpec->systemPrompt : std::string{};
        if (!templatePrompt.empty()) {
            sessionPrompt = templatePrompt;
        } else if (!req.systemPrompt.empty()) {
            sessionPrompt = req.systemPrompt;
        } else {
            sessionPrompt = callerPrompt;
        }
        subCfg->overrides.keepProvidedSystemMessage = !sessionPrompt.empty();
    } else {
        subCfg->overrides.keepProvidedSystemMessage
            = req.keepProvidedSystemMessage && (sameContext || !req.systemPrompt.empty());
    }

    // ---- 会话存储 ----
    // - 一次性子代理: 不写会话库
    // - 同上下文: 与父会话共用会话 id, 不建自己的库
    // - 其余: enableSessionStore 为空跟随创建者; 显式 true 时用创建者数据目录的会话根
    std::string storeRoot;
    bool        enableStore = false;
    if (addressable && !sameContext) {
        if (!req.enableSessionStore.has_value()) {
            storeRoot   = sessionStoreRootOf(*parentConfig);
            enableStore = !storeRoot.empty();
        } else if (*req.enableSessionStore) {
            storeRoot = sessionStoreRootCandidateOf(*parentConfig);
            if (storeRoot.empty()) {
                error = "AgentHost: session store root is unavailable (creator config has no "
                        "data directory)";
                co_return nullptr;
            }
            enableStore = true;
        }
    }
    subCfg->enableSessionStore = enableStore;
    if (enableStore) {
        subCfg->sessionStoreDirectory = storeRoot;
    } else {
        subCfg->sessionStoreDirectory.clear();
    }
    // 指定了会话 id: 必须是会话库里已有的会话 (续跑), 找不到直接报错
    if (addressable && !sameContext && !requestedSessionId.empty()) {
        bool exists = false;
        if (enableStore && !storeRoot.empty()) {
            std::error_code ec;
            const auto      dbFile
                = std::filesystem::path{storeRoot}
                  / SessionStore::sanitizeSessionId(requestedSessionId) / "session.db";
            exists = std::filesystem::exists(dbFile, ec);
        }
        if (!exists) {
            error = fmt::format("Agent session `{}` not found", requestedSessionId);
            co_return nullptr;
        }
        // 旧程序写的会话数据不再支持: 加载前先报不兼容
        SessionStore probe(storeRoot, /*enableWriterLease=*/false);
        const std::string formatError = probe.sessionFormatError(requestedSessionId);
        if (!formatError.empty()) {
            error = fmt::format(
                "Agent session `{}` cannot be loaded: {}",
                requestedSessionId,
                formatError
            );
            co_return nullptr;
        }
    }

    // 配置在构造实例时移动给 agent: 之后要读的字段先抄下来
    const std::string configModelName = subCfg->model.name;

    // 与根 agent 同一条构造路径: 共用容器的 io_context, 事件总线也建在它上面
    // (自建的 io_context 从不 run, 投到总线 executor 上的任务永远不会执行)
    auto agent = createAgentInstance(
        std::move(subCfg),
        ioCtx_,
        std::make_shared<agentxx::events::EventBus>(ioCtx_->get_executor())
    );
    if (!agent) {
        error = "AgentHost: failed to create agent session instance";
        co_return nullptr;
    }
    auto subCtx = agent->getContext();
    if (!subCtx) {
        error = "AgentHost: agent session context is null";
        co_return nullptr;
    }
    // 共享基础设施 (线程池 / 容器引用 / 模型注册表 / 插件管理器): 与根走同一个入口
    injectShared(subCtx);

    // 事件中心: 与父 agent 看同一张事件表 (主↔子协作靠事件名约定)
    if (!subCtx->eventHub && requestCtx && requestCtx->eventHub) {
        subCtx->eventHub = requestCtx->eventHub;
    }

    // 用量记账目标: 子代理的模型调用计入父会话 (用户看的会话与用量记录都是父会话)
    // - 创建者上下文不在时 (后台任务在创建者销毁后) 记不下来
    if (requestCtx) {
        if (requestCtx->usageAccountSessions) {
            subCtx->usageAccountSessions  = requestCtx->usageAccountSessions;
            subCtx->usageAccountSessionId = requestCtx->usageAccountSessionId;
        } else if (requestCtx->sessions) {
            subCtx->usageAccountSessions  = requestCtx->sessions;
            subCtx->usageAccountSessionId = callerSessionId;
        }
    }

    // 会话树共用一份共享存储: 子代理写入的长内容落到父会话的库, 两边按同一个句柄
    // 都能读到 (文本从子代理回到父会话时句柄仍然有效)
    if (requestCtx && requestCtx->store) {
        subCtx->store = requestCtx->store->forSessionTree(callerSessionId);
    }

    // 唯一运行 id 与 session id
    const auto agentId = nextAgentId();
    subCtx->agentId    = agentId;
    std::string agentSessionId;
    if (sameContext) {
        // 同上下文模式: 子代理直接运行在指定 session (与父会话同 session), 共享上下文前缀
        agentSessionId = req.sameContextSessionId;
    } else if (addressable) {
        agentSessionId = requestedSessionId.empty()
                             ? fmt::format("agent_{}_{}_{}", agentType, agentId, agentIdSeq_)
                             : requestedSessionId;
    } else {
        agentSessionId
            = fmt::format("subagent_{}_{}_{}", agentType, agentId, agentIdSeq_);
    }

    // 会话存储独占: 创建者没开存储时直接通过; 开了存储时
    // 同一个 (存储根, 会话) 已被别的 agent 占用就拒绝派生 (否则写库时会静默串数据)
    if (!sessionClaims_.claimStoreRoot(*subCtx, agentId, agentSessionId)) {
        error = requestedSessionId.empty()
                    ? fmt::format(
                          "AgentHost: session store root already opened by another agent, "
                          "refusing to spawn `{}`",
                          agentId
                      )
                    : fmt::format("Agent session `{}` is busy (already running)", agentSessionId);
        co_return nullptr;
    }

    // 注册节点 (平等成员; 父为创建者节点)
    // - 拿不到创建者节点时退回主根; 都没有就留空 (不写死 "root":
    //   自动 id 的根是 `ext:<owner>:<n>`, 写死会挂到不存在的父上)
    std::string parentAgentId;
    if (!creatorAgentIdHint.empty() && registry_.contains(creatorAgentIdHint)) {
        parentAgentId = creatorAgentIdHint;
    } else if (requestCtx && !requestCtx->agentId.empty()
               && registry_.contains(requestCtx->agentId)) {
        parentAgentId = requestCtx->agentId;
    } else {
        parentAgentId = primaryRootAgentId();
    }
    auto node           = std::make_shared<AgentNode>();
    node->agentId       = agentId;
    node->name          = agentType;
    node->parentAgentId = std::move(parentAgentId);
    node->sessionId     = agentSessionId;
    node->depth         = 0;
    node->agent         = agent;
    registry_.insert(node);

    // 子 agent 的总线上也注册 agent 会话服务 (它在工具里也能建 / 查 agent 会话)
    registerAgentService(subCtx);

    // ---- 子代理委派总线 registerServer (扁平化核心) ----
    // 子代理作用域内的 "subagent" 中断 (嵌套委派) 经本总线请求,
    // 与根委派完全同路径; agent 节点容器是唯一 spawn 服务者, 取消级联
    // 在此统一执行
    // - handler 捕获弱引用 (parentCtx weak): 避免 ctx->bus -> registerServer
    //   handler -> ctx 的 shared_ptr 循环引用 (子代理回收时总线随 ctx
    //   析构, 无悬空)
    if (subCtx->bus) {
        std::weak_ptr<AgentContext> parentCtxWeak = subCtx;
        std::string                 nestedParentSession = agentSessionId;
        std::weak_ptr<AgentHost>    selfWeak            = weak_from_this();
        subCtx->bus
            ->getRR<events::RequestSubagentBatch, events::RespSubagentBatch>(
                events::Topic::Subagent
            )
            .registerServer(
                [selfWeak, parentCtxWeak, nestedParentSession](
                    const events::RequestSubagentBatch& batchReq,
                    size_t
                ) -> asio::awaitable<events::RespSubagentBatch> {
                    auto ptr = selfWeak.lock();
                    if (!ptr) {
                        co_return events::RespSubagentBatch{};
                    }
                    // 防御: 父会话 id 由本层固定 (不被外部构造的请求改写)
                    auto r            = batchReq;
                    r.parentSessionId = nestedParentSession;
                    // 嵌套委派时父上下文是上一级子代理 (HIL 继承查找用)
                    co_return co_await ptr->spawnBatch(r, parentCtxWeak.lock());
                }
            );
    }

    // 权限组: 派生 agent 沿用创建者的那一份 (init 之前接入, 权限中间件初始化时
    // 看到已有的组就不再按配置重新注册)
    // - 同一个指针: 规则表、权限模式与根默认授权策略对整棵树只有一份, 主会话的
    //   改动立即对派生会话生效
    // - 授权策略按会话记: 子会话没有自己的覆盖时沿着创建者会话往上找
    // - 创建者上下文已不在时拿不到共享组, init 时会给派生 agent 新建一份
    const bool sharedPermissionGroup = requestCtx && requestCtx->permissionGroup;
    if (sharedPermissionGroup) {
        subCtx->permissionGroup = requestCtx->permissionGroup;
        subCtx->permissionGroup->noteSessionCreator(agentSessionId, callerSessionId);
    }

    // 创建者会话: 一次性子代理的询问投递目标; 创建者已销毁时为空
    // - 与总线共享无关, 授权策略与界面投递都要看它还在不在
    std::shared_ptr<Session> parentSession;
    if (!callerSessionId.empty() && requestCtx && requestCtx->sessions) {
        parentSession = requestCtx->sessions->get(callerSessionId);
    }

    bool initOk = co_await agentxx::util::catchErrorAsync<bool>(
        [&]() -> asio::awaitable<bool> {
            co_await agent->init();
            co_return true;
        },
        [&](std::string errmsg) -> asio::awaitable<bool> {
            error = fmt::format("AgentHost: agent session init failed: {}", errmsg);
            co_return false;
        }
    );
    if (!initOk) {
        registry_.remove(agentId);
        sessionClaims_.releaseStoreRoot(agentId);
        // 会话没有建成: 权限组里登记过的创建者关系一并清掉
        if (subCtx->permissionGroup) {
            subCtx->permissionGroup->forgetSession(agentSessionId);
        }
        co_return nullptr;
    }

    // 会话隔离边界按会话 id 记在权限组里: 把创建者会话那条抄给子会话
    // - 规则表与授权策略是共享的, 不需要再拷一遍
    if (requestCtx) {
        if (auto* childPermission = findPermissionMiddleware(subCtx); childPermission != nullptr) {
            childPermission->copySessionIsolationFrom(callerSessionId, agentSessionId);
        }
    }

    // 授权策略: 会话覆盖取自请求字段 `access_policy`, 没有覆盖时沿创建者会话继承
    // - 创建者不在 (没共享到权限组, 或一次性子代理找不到创建者会话) 时没人可问,
    //   把该会话的覆盖写成 deny 并记警告, 与旧中断策略的兜底相同
    if (subCtx->permissionGroup) {
        if (accessPolicyOverride.has_value()) {
            subCtx->permissionGroup->setSessionAccessPolicy(agentSessionId, accessPolicyOverride);
        } else if (!sharedPermissionGroup || (!addressable && !parentSession)) {
            XX_LOGW(
                "[subagent] `{}` ({}): creator session `{}` is unavailable, access policy "
                "falls back to deny",
                agentType,
                agentSessionId,
                callerSessionId
            );
            subCtx->permissionGroup->setSessionAccessPolicy(
                agentSessionId,
                agentxx::base::AccessPolicy::Deny
            );
        }
    }

    auto session = subCtx->getSession(agentSessionId);
    if (!session) {
        error = fmt::format("AgentHost: agent session `{}` is unavailable", agentSessionId);
        registry_.remove(agentId);
        sessionClaims_.releaseStoreRoot(agentId);
        if (subCtx->permissionGroup) {
            subCtx->permissionGroup->forgetSession(agentSessionId);
        }
        co_return nullptr;
    }
    session->bindIoThread();

    // 模型在创建时固定: 不交给 llm 节点按"会话没选模型 → 共享表默认值"解析
    // - 同上下文模式例外: 按父会话模型覆盖 (前缀缓存要求)
    const std::string modelName = !req.model.empty() ? req.model : configModelName;
    if (!sameContext) {
        pinSubagentModelName(subCtx, session, agentType, modelName);
    }

    bool hilBubbled = false;
    if (addressable) {
        // 会话总线 (中断 / 权限应答和事件投递都走它)
        // - 中断与权限应答由会话运行时在跑轮次时注册 (SessionIO::registerSessionBus)
        if (!session->bus) {
            session->bus = std::make_shared<agentxx::events::EventBus>(ioCtx_->get_executor());
        }
    } else {
        // ---- 一次性子代理的询问投递 ----
        // - 子会话不注册应答者: 有创建者会话时共享它的总线, 询问冒泡到创建者会话
        //   (父 IO 已在该总线上注册 interrupt/permission 处理器); HIL 超时取
        //   父会话 IO 端点的配置, 由派生方传给 AgentRunner
        // - 要不要自动作答由会话的有效授权策略决定, 与总线无关; 创建者会话已
        //   销毁时不共享总线, 该会话的覆盖上面已写成 deny
        if (parentSession) {
            session->bus = parentSession->bus;
            hilBubbled   = true;
            if (sameContext) {
                // 同上下文模式: 强制使用父会话当前模型 (忽略 subagentModel),
                // 与父会话相同模型 + 相同 session + 相同上下文前缀,
                // 三条件共同保证命中 provider KV/prefix cache
                session->setModelName(parentSession->getModelName());
            }
        }
    }

    // 会话库 meta: 列表索引按它们记种类、模板名与创建者
    if (addressable && !sameContext && enableStore) {
        session->setMetaText(session_store_detail::kMetaSessionKind, sessionKindText(sessionKind));
        session->setMetaText(session_store_detail::kMetaAgentType, agentType);
        if (!callerSessionId.empty()) {
            session->setMetaText(session_store_detail::kMetaCreatorSessionId, callerSessionId);
        }
    }

    // 新会话: 写入手头的系统提示词 (模板提供的优先, 其次请求指定, 否则用调用会话的),
    // 要求原样保留
    if (addressable && requestedSessionId.empty() && !sameContext && !sessionPrompt.empty()
        && session->messages().empty()) {
        neograph::ChatMessage sys;
        sys.role    = "system";
        sys.content = sessionPrompt;
        session->setSystemMessage(std::move(sys), false);
    }

    // 从会话库加载时: 待处理中断由会话运行时启动时恢复 (见 SessionRuntime::run)

    auto created                 = std::make_shared<CreatedAgentSession>();
    created->agent               = agent;
    created->session             = session;
    created->agentId             = agentId;
    created->agentSessionId      = agentSessionId;
    created->agentType           = agentType;
    created->sessionKind         = sessionKind;
    created->storeRoot           = storeRoot;
    created->sameContext         = sameContext;
    created->addressable         = addressable;
    created->hilBubbled          = hilBubbled;
    XX_LOGI(
        "AgentHost: agent session `{}` created (agentId={} type={} kind={} store={})",
        agentSessionId,
        agentId,
        agentType,
        addressable ? "session" : "one-off",
        storeRoot.empty() ? "memory" : storeRoot
    );
    co_return created;
}

asio::awaitable<events::RespSubagentBatchItem> AgentHost::spawnOneTask(
    const SubagentTask&                           task,
    std::string_view                              parentSessionId,
    std::shared_ptr<neograph::graph::CancelToken> cancelToken,
    std::shared_ptr<AgentContext>                 parentAgentCtx
) {
    if (cancelToken && cancelToken->is_cancelled()) {
        co_return events::RespSubagentBatchItem{
            .resultId     = task.resultId,
            .hasError     = true,
            .Canceled    = true,
            .errorMessage = "Subagent Canceled before execution",
        };
    }

    // 子代理任务转成统一会话创建请求; 一次性预设: 不写会话库、不接受外部输入
    events::RequestAgentRun  req;
    req.agentType                 = task.agentType;
    req.systemPrompt              = task.systemPrompt;
    req.message                   = task.message;
    req.messages                  = task.messages;
    req.sameContextSessionId      = task.sameContextSessionId;
    req.tools                     = task.tools;
    req.enableSummarization       = task.enableSummarization;
    req.keepProvidedSystemMessage = task.keepProvidedSystemMessage;
    req.inheritRequestTools       = task.inheritRequestTools;
    req.toolExecutionDisabled     = task.toolExecutionDisabled;
    req.inherit                   = task.inherit;
    req.enableSessionStore        = false;
    req.acceptExternalInput       = false;

    std::string error;
    auto        creation = co_await createAgentSessionFromRequest(
        req,
        task.agentType,
        {},
        parentAgentCtx,
        std::string{parentSessionId},
        nullptr,
        {},
        error
    );
    if (!creation) {
        co_return events::RespSubagentBatchItem{
            .resultId     = task.resultId,
            .hasError     = true,
            .errorMessage = error.empty() ? std::string{"failed to create subagent"} : error,
        };
    }
    const auto  agent             = creation->agent;
    const auto  subCtx            = agent->getContext();
    const auto& agentId           = creation->agentId;
    const auto& subagentSessionId = creation->agentSessionId;
    const bool  sameContext       = creation->sameContext;
    const auto  subagentName      = task.agentType;

    // HIL 时间预算: 父会话 IO 端点的中断等待超时 (子代理会话自己不再持有 IO)
    std::optional<std::chrono::milliseconds> hilTimeout;
    if (creation->hilBubbled && parentAgentCtx && parentAgentCtx->sessions) {
        if (auto parentSession = parentAgentCtx->sessions->get(parentSessionId); parentSession) {
            if (auto* parentIo = parentSession->io.get()) {
                hilTimeout = parentIo->interruptTimeout();
            }
        }
    }

    // 运行边界清理 (成功/错误/取消统一回收节点)
    struct SpawnCleanup {
        std::shared_ptr<AgentHost> host;
        std::string                agentId;

        ~SpawnCleanup() {
            // 节点释放由 spawnOneTask 在所属 IO executor 上显式 await；
            // 析构不做同步 reset (那会释放仍在运行的 AgentContext)。
            (void)host;
            (void)agentId;
        }
    } cleanup{shared_from_this(), agentId};

    XX_LOGD("    ## AgentHost spawned subagent `{}` (agentId={})", subagentName, agentId);

    // ---- 运行 (engine 直跑: 保留调用方 executor, 无锁交错) ----
    auto response = co_await agentxx::util::catchErrorAsync<events::RespSubagentBatchItem>(
        [&]() -> asio::awaitable<events::RespSubagentBatchItem> {
            // 初始消息: messages 结构化原样转发优先 (可含 system, 原样转发);
            // 否则回退 systemPrompt + message 文本 (默认独立行为)
            // - 上下文以会话为唯一权威: 直接写入子会话的上下文, 不再经
            //   RunConfig.input 播种 (图状态不再持有 messages 通道)
            std::string sysPrompt{task.systemPrompt};
            if (sysPrompt.empty() && !sameContext) {
                sysPrompt = "你是一个专门处理用户请求的辅助助手.";
            }
            std::vector<neograph::ChatMessage> inputMessages;
            if (task.messages.has_value()) {
                // task.messages 为 utilxx_base::Json (事件层类型): 逐条转 typed
                if (task.messages->is_array()) {
                    inputMessages.reserve(task.messages->size());
                    for (const auto& item : *task.messages) {
                        neograph::ChatMessage msg;
                        auto                  neoItem = agentxx::util::toNeographJson(item);
                        neograph::from_json(neoItem, msg);
                        inputMessages.push_back(std::move(msg));
                    }
                }
            } else {
                inputMessages.push_back(
                    neograph::ChatMessage{.role = "system", .content = sysPrompt}
                );
                inputMessages.push_back(
                    neograph::ChatMessage{.role = "user", .content = std::string{task.message}}
                );
            }
            std::ostringstream oss;
            // 事件回调: 只收集正文 token
            auto progressCb = [&](const neograph::graph::GraphEvent& event) {
                switch (event.type) {
                    case neograph::graph::GraphEvent::Type::LLM_TOKEN: {
                        std::string token;
                        bool        thinking = false;
                        if (event.data.is_string()) {
                            token = event.data.get<std::string>();
                        } else if (event.data.is_object()) {
                            neograph::ChatStreamChunk chunk;
                            neograph::from_json(event.data, chunk);
                            // 生成阶段标记 (见 protocol/provider_common.h): 不是模型
                            // 输出文本, 跳过 (否则工具名等标记会被当正文拼进子代理结果)
                            if (agentxx::protocol::chunk_type::isStatusChunk(chunk.type)) {
                                break;
                            }
                            token = std::move(chunk.data);
                            if (chunk.type == neograph::ChatStreamChunk::TYPE_THINKING) {
                                thinking = true;
                            }
                        }
                        if (!thinking) {
                            oss << token;
                        }
                    } break;
                    default:
                        break;
                }
            };

            // 子代理同样走统一轮次核心 (与会话主轮次同一条流程):
            // - 取消令牌登记、会话总线复用 (HIL 冒泡或固定应答)、AgentRunner 中断与恢复、
            //   指标、轮次事件、EventBridge 展示历史都由核心处理
            // - 子代理没有 IO 端点: 展示历史只写入子代理会话, 不向父会话推实时增量
            BaseAgent::TurnRequest turnRequest;
            turnRequest.sessionId = subagentSessionId;
            turnRequest.inputMode = BaseAgent::TurnRequest::InputMode::Messages;
            turnRequest.messages  = std::move(inputMessages);
            // 同上下文模式与父会话共用 sessionId 与整段前缀: 不重复追加父会话的用户消息,
            // 也不在共享事件中心重复发布同一会话的轮次事件
            turnRequest.appendUserViewMessages = !sameContext;
            turnRequest.publishTurnEvents      = !sameContext;
            // 模型已在上面固定 (非同一上下文 pinSubagentModelName; 同一上下文取父会话模型)
            turnRequest.modelName   = "";
            turnRequest.io          = nullptr;
            turnRequest.cancelToken = cancelToken;
            turnRequest.callback    = progressCb;
            turnRequest.hilTimeout  = hilTimeout;
            auto turnOutcome        = co_await agent->runSessionTurnAsync(std::move(turnRequest));

            events::RespSubagentBatchItem respItem;
            if ((cancelToken && cancelToken->is_cancelled()) || turnOutcome.result.canceled) {
                respItem = events::RespSubagentBatchItem{
                    .resultId     = task.resultId,
                    .hasError     = true,
                    .Canceled    = true,
                    .errorMessage = "Sub-agent Canceled",
                    .agentId      = agentId,
                };
            } else if (turnOutcome.unresolvedInterrupt) {
                // 中断仍未完成 (无处理者/未响应): 显式报错
                respItem = events::RespSubagentBatchItem{
                    .resultId     = task.resultId,
                    .hasError     = true,
                    .Canceled    = false,
                    .errorMessage = fmt::format(
                        "Sub-agent interrupted at node `{}` (interrupt not handled in subagent scope)",
                        turnOutcome.interruptNode
                    ),
                    .agentId   = agentId,
                };
            } else if (turnOutcome.result.hasError) {
                respItem = events::RespSubagentBatchItem{
                    .resultId     = task.resultId,
                    .hasError     = true,
                    .Canceled    = false,
                    .errorMessage = fmt::format(
                        "Sub-agent failed: {}",
                        turnOutcome.result.errorMessage
                    ),
                    .agentId   = agentId,
                };
            } else {
                respItem = events::RespSubagentBatchItem{
                    .resultId  = task.resultId,
                    .content   = oss.str(),
                    .hasError  = false,
                    .Canceled  = false,
                    .agentId   = agentId,
                };
            }
            // 节点回收 (cleanup guard)
            co_return respItem;
        },
        [&](std::string errmsg) -> asio::awaitable<events::RespSubagentBatchItem> {
            // 节点回收由 SpawnCleanup guard 统一处理
            co_return events::RespSubagentBatchItem{
                .resultId     = task.resultId,
                .hasError     = true,
                .Canceled    = false,
                .errorMessage = fmt::format("Sub-agent failed: {}", errmsg),
                .agentId      = agentId,
            };
        },
        [&](std::string& errmsg) -> std::optional<events::RespSubagentBatchItem> {
            // 取消类异常: 转为错误结果快速返回 (父轮次随后按取消语义中止)
            return events::RespSubagentBatchItem{
                .resultId     = task.resultId,
                .hasError     = true,
                .Canceled    = true,
                .errorMessage = fmt::format("Sub-agent Canceled: {}", errmsg),
                .agentId      = agentId,
            };
        },
        // 传入取消令牌: operation_aborted 按取消语义处理
        cancelToken
    );
    if (cleanup.host) {
        // 一次性子代理不写会话库: 它的会话特属性记在权限组里, 收尾时清掉
        cleanup.host->forgetPermissionSession(agentId, subagentSessionId);
        if (!co_await cleanup.host->destroyAgentAsync(agentId)) {
            XX_LOGE("AgentHost: deferred shutdown failed for agent `{}`", agentId);
        }
    }
    co_return response;
}

asio::awaitable<events::RespSubagentBatch> AgentHost::spawnBatch(
    const events::RequestSubagentBatch& req,
    std::shared_ptr<AgentContext>   parentAgentCtx
) {
    events::RespSubagentBatch batchResp;
    if (req.tasks.empty()) {
        co_return batchResp;
    }
    auto ex          = co_await asio::this_coro::executor;
    using ItemResult = events::RespSubagentBatchItem;
    size_t n         = req.tasks.size();
    // results 由 shared_ptr 持有, 避免 spawnBatch 协程取消析构后子协程 UAF
    auto results = std::make_shared<std::vector<ItemResult>>(n);

    // 每个任务都走一次性子代理路径 (同步等待它跑完): 一次性子代理不写会话库,
    // 也没有后台委派分支 (后台任务只把一次工具调用放到后台)
    std::vector<size_t> waitIndexes;
    waitIndexes.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        waitIndexes.push_back(i);
    }

    /// 一个同步任务的完成消息: 由任务协程发给 spawnBatch 所在的协程
    struct BatchItem {
        size_t                        index = 0;
        events::RespSubagentBatchItem result;
    };
    using BatchChannel
        = asio::experimental::channel<void(utilxx_base::AsioErrorCode, BatchItem)>;

    // 每个子代理 co_spawn 为独立协程, 完成后把结果发给 channel (wait_for_all)
    // - 结果向量只在 spawnBatch 所在协程里写: 子协程不并发写同一容器的元素
    auto doneChannel
        = std::make_shared<BatchChannel>(ex, static_cast<unsigned>(waitIndexes.size()));

    // 子协程不捕裸 this: 容器在整批任务结束前保持存活
    auto self = shared_from_this();
    for (const size_t i : waitIndexes) {
        const auto& task = req.tasks[i];
        asio::co_spawn(
            ex,
            [self,
             task,
             parentAgentCtx,
             i,
             doneChannel,
             parentSessionId = req.parentSessionId,
             cancelToken     = req.cancelToken]() -> asio::awaitable<void> {
                // RAII 守卫: 无论 spawnOneTask 如何退出都保证把这一项的结果发出去
                // (结果未算出来时发默认项, 不让等待方少收一次)
                struct BatchDoneGuard {
                    std::shared_ptr<BatchChannel>  ch;
                    size_t                         idx = 0;
                    events::RespSubagentBatchItem result;
                    bool                           sent = false;

                    void complete(events::RespSubagentBatchItem item) {
                        result = std::move(item);
                        send();
                    }

                    void send() {
                        if (!ch || sent) {
                            return;
                        }
                        sent = true;
                        ch->async_send(
                            utilxx_base::AsioErrorCode{},
                            BatchItem{idx, std::move(result)},
                            [](utilxx_base::AsioErrorCode) {}
                        );
                    }

                    ~BatchDoneGuard() {
                        if (!sent) {
                            try {
                                send();
                            } catch (...) {
                            }
                        }
                    }
                } guard{doneChannel, i};

                auto r = co_await agentxx::util::catchErrorAsync<events::RespSubagentBatchItem>(
                    [&]() -> asio::awaitable<events::RespSubagentBatchItem> {
                        co_return co_await self->spawnOneTask(
                            task,
                            parentSessionId,
                            cancelToken,
                            parentAgentCtx
                        );
                    },
                    [&task](std::string errmsg) -> asio::awaitable<events::RespSubagentBatchItem> {
                        co_return events::RespSubagentBatchItem{
                            .resultId     = task.resultId,
                            .hasError     = true,
                            .Canceled    = false,
                            .errorMessage = fmt::format("Sub-agent failed: {}", std::move(errmsg)),
                        };
                    },
                    [&task](std::string& errmsg) -> std::optional<events::RespSubagentBatchItem> {
                        return events::RespSubagentBatchItem{
                            .resultId  = task.resultId,
                            .hasError  = true,
                            .Canceled = true,
                            .errorMessage
                            = fmt::format("Sub-agent Canceled: {}", std::move(errmsg)),
                        };
                    },
                    cancelToken
                );
                guard.complete(std::move(r));
            },
            asio::detached
        );
    }

    // 等全部同步任务完成 (接收 waitIndexes.size() 次), 再由本协程统一写结果表
    for (size_t i = 0; i < waitIndexes.size(); ++i) {
        auto [ec, item]
            = co_await doneChannel->async_receive(asio::as_tuple(asio::use_awaitable));
        if (!ec) {
            (*results)[item.index] = std::move(item.result);
        }
    }

    batchResp.results = std::move(*results);
    co_return batchResp;
}

asio::awaitable<bool>
    AgentHost::destroyAgentAsync(std::string_view agentId, std::chrono::milliseconds timeout) {
    // 父销毁级联: 本 agent 创建的 agent 会话立即销毁 (不等空闲计时)
    {
        std::vector<std::string> childSessions;
        for (const auto& [sid, rec] : agentSessions_) {
            if (rec && rec->creatorAgentId == agentId) {
                childSessions.push_back(sid);
            }
        }
        for (const auto& sid : childSessions) {
            co_await destroyAgentSession(sid);
        }
    }
    // 子节点必须先于父节点关闭, 这样依赖/会话回调不会看到已经销毁的父上下文
    for (auto& child : registry_.childrenOf(agentId)) {
        if (!co_await destroyAgentAsync(child->agentId, timeout)) {
            co_return false;
        }
    }

    auto node = registry_.get(agentId);
    if (!node || !node->agent) {
        co_return true;
    }
    if (!co_await node->agent->shutdownAsync(timeout)) {
        XX_LOGE("AgentHost: plugin shutdown failed for agent `{}`", agentId);
        co_return false;
    }
    unregisterSubagentService(agentId);
    registry_.remove(agentId);
    // 节点销毁: 它名下会话的待处理中断标为失效, 权限组里的会话条目一并清掉
    if (node->agent && node->agent->agentContext && node->agent->agentContext->sessions) {
        for (const auto& item : node->agent->agentContext->sessions->all()) {
            interrupts_->invalidateSession(item.first);
            if (auto& group = node->agent->agentContext->permissionGroup; group) {
                group->forgetSession(item.first);
            }
        }
    }
    node->agent.reset();
    sessionClaims_.releaseStoreRoot(agentId);
    // 若是根, 把它从根表里摘掉 (调用方显式销毁就尊重它)
    if (rootAgent_ && rootAgent_->getContext() && rootAgent_->getContext()->agentId == agentId) {
        rootAgent_.reset();
    }
    std::erase_if(roots_, [agentId](const MountedRoot& item) {
        return item.agentId == agentId;
    });
    co_return true;
}

// ===========================================================================
// agent 会话服务 (agentxx_agent_run / agentxx_agent_cancel / agentxx_agent_query)
// ===========================================================================

namespace {

/// 会话库 meta 键: agent 类型名 (与存储写路径共用同一套键名)
using session_store_detail::kMetaAgentType;

/// 轮次结果的名字 (query 输出用)
std::string_view turnOutcomeText(SessionTurnOutcome outcome) noexcept {
    switch (outcome) {
        case SessionTurnOutcome::None:
            return "none";
        case SessionTurnOutcome::Completed:
            return "completed";
        case SessionTurnOutcome::Canceled:
            return "canceled";
        case SessionTurnOutcome::Failed:
            return "failed";
    }
    return "none";
}

/// 一个冷会话 (只在会话库里) 的只读查询结果
struct ColdSessionInfo {
    bool              exists = false;
    std::string       title;
    std::string       agentType;
    std::string       resultText;
    utilxx_base::Json interrupts = utilxx_base::Json::array();
};

} // namespace

size_t AgentHost::registerAgentService(
    const std::shared_ptr<AgentContext>& agentCtx,
    size_t*                              runId,
    size_t*                              cancelId,
    size_t*                              queryId
) {
    if (!agentCtx || !agentCtx->bus) {
        return 0;
    }
    std::weak_ptr<AgentHost>    self      = weak_from_this();
    std::weak_ptr<AgentContext> callerCtx = agentCtx;
    size_t                      count     = 0;

    auto& runRR = agentCtx->bus->getRR<events::RequestAgentRun, events::RespAgentRun>(
        events::Topic::AgentRun
    );
    const size_t runServerId = runRR.registerServer(
        [self, callerCtx](const events::RequestAgentRun& req, size_t)
            -> asio::awaitable<events::RespAgentRun> {
            auto ptr = self.lock();
            if (!ptr) {
                events::RespAgentRun resp;
                resp.hasError     = true;
                resp.errorMessage = "AgentHost no longer available";
                co_return resp;
            }
            events::RequestAgentRun forwarded = req;
            auto                ctx       = callerCtx.lock();
            if (ctx) {
                forwarded.callerAgentId = ctx->agentId;
            }
            co_return co_await ptr->runAgentSession(std::move(forwarded), ctx);
        }
    );
    if (runId) {
        *runId = runServerId;
    }
    ++count;

    auto& cancelRR = agentCtx->bus->getRR<events::RequestAgentCancel, events::RespAgentCancel>(
        events::Topic::AgentCancel
    );
    const size_t cancelServerId = cancelRR.registerServer(
        [self](const events::RequestAgentCancel& req, size_t) -> asio::awaitable<events::RespAgentCancel> {
            auto ptr = self.lock();
            if (!ptr) {
                events::RespAgentCancel resp;
                resp.ok      = false;
                resp.message = "AgentHost no longer available";
                co_return resp;
            }
            co_return ptr->cancelAgentSession(req);
        }
    );
    if (cancelId) {
        *cancelId = cancelServerId;
    }
    ++count;

    auto& queryRR = agentCtx->bus->getRR<events::RequestAgentQuery, events::RespAgentQuery>(
        events::Topic::AgentQuery
    );
    const size_t queryServerId = queryRR.registerServer(
        [self, callerCtx](const events::RequestAgentQuery& req, size_t)
            -> asio::awaitable<events::RespAgentQuery> {
            auto ptr = self.lock();
            if (!ptr) {
                events::RespAgentQuery resp;
                resp.ok           = false;
                resp.errorMessage = "AgentHost no longer available";
                co_return resp;
            }
            events::RequestAgentQuery forwarded = req;
            auto                  ctx       = callerCtx.lock();
            if (ctx) {
                forwarded.callerAgentId = ctx->agentId;
            }
            co_return ptr->queryAgentSession(forwarded, ctx);
        }
    );
    if (queryId) {
        *queryId = queryServerId;
    }
    ++count;
    return count;
}

void AgentHost::unregisterAgentService(
    const std::shared_ptr<AgentContext>& agentCtx,
    size_t&                              runId,
    size_t&                              cancelId,
    size_t&                              queryId
) {
    if (agentCtx && agentCtx->bus) {
        if (runId != 0) {
            agentCtx->bus->getRR<events::RequestAgentRun, events::RespAgentRun>(
                              events::Topic::AgentRun
            )
                .unregisterServer(runId);
        }
        if (cancelId != 0) {
            agentCtx->bus->getRR<events::RequestAgentCancel, events::RespAgentCancel>(
                              events::Topic::AgentCancel
            )
                .unregisterServer(cancelId);
        }
        if (queryId != 0) {
            agentCtx->bus->getRR<events::RequestAgentQuery, events::RespAgentQuery>(
                              events::Topic::AgentQuery
            )
                .unregisterServer(queryId);
        }
    }
    runId    = 0;
    cancelId = 0;
    queryId  = 0;
}

std::shared_ptr<AgentSessionRecord>
    AgentHost::findAgentSession(std::string_view agentSessionId) const {
    auto it = agentSessions_.find(agentSessionId);
    return it == agentSessions_.end() ? nullptr : it->second;
}

std::string AgentHost::rootAgentIdOf(std::string_view agentId) const {
    if (agentId.empty()) {
        return primaryRootAgentId();
    }
    std::string current{agentId};
    // 沿节点父链上溯到没有父节点的那个节点 (根); 节点不在注册表时按自身算
    for (size_t guard = 0; guard <= registry_.size(); ++guard) {
        auto node = registry_.get(current);
        if (!node || node->parentAgentId.empty()) {
            return current;
        }
        current = node->parentAgentId;
    }
    return current;
}

std::shared_ptr<SessionRuntime> AgentHost::sessionRuntimeOf(const AgentSessionRecord& rec) const {
    if (!endpoint_) {
        return nullptr;
    }
    auto ep = endpoint_->findAgentEndpoint(rec.rootAgentId);
    return ep ? ep->findSession(rec.agentSessionId) : nullptr;
}

asio::awaitable<void> AgentHost::destroyAgentSession(std::string_view agentSessionId) {
    auto detached = detachAgentSessionRecord(agentSessionId);
    if (!detached.record) {
        co_return;
    }
    // 等驱动循环退出: 销毁 agent 节点后它不能再跑轮次
    if (detached.runtime) {
        co_await detached.runtime->waitDriverExit();
    }
    const std::string agentId = detached.record->agentId;
    if (!agentId.empty() && registry_.contains(agentId)) {
        if (!co_await destroyAgentAsync(agentId)) {
            XX_LOGE("AgentHost: deferred shutdown failed for agent `{}`", agentId);
        }
    }
    co_return;
}

asio::awaitable<events::RespAgentRun> AgentHost::runAgentSession(
    events::RequestAgentRun           req,
    std::shared_ptr<AgentContext> callerCtx
) {
    events::RespAgentRun resp;
    auto caller = callerCtx ? callerCtx : (rootAgent_ ? rootAgent_->getContext() : nullptr);
    if (!caller) {
        resp.hasError     = true;
        resp.errorMessage = "AgentHost: no caller agent context";
        co_return resp;
    }
    const std::string agentType
        = req.agentType.empty() ? std::string{kDefaultAgentType} : req.agentType;
    // 模板必须在调用者的注册表里: 名字与说明由注册表提供, 未知类型直接报错
    if (!caller->agentTypes || caller->agentTypes->find(agentType) == nullptr) {
        std::string names;
        if (caller->agentTypes) {
            for (const auto& name : caller->agentTypes->names()) {
                if (!names.empty()) {
                    names += ",";
                }
                names += name;
            }
        }
        resp.hasError     = true;
        resp.errorMessage = fmt::format("Arg `agent_type` is not one of [{}]", names);
        co_return resp;
    }
    if (req.message.empty()) {
        resp.hasError     = true;
        resp.errorMessage = "Arg `message` is empty";
        co_return resp;
    }
    if (!req.sameContextSessionId.empty()) {
        resp.hasError     = true;
        resp.errorMessage = "Arg `sameContextSessionId` is not supported for agent session runs";
        co_return resp;
    }

    // 目标根: 创建者所属的根; 会话运行时挂在那个根的端点分组下
    const std::string rootAgentId   = rootAgentIdOf(caller->agentId);
    auto              hostEndpoint  = endpoint();
    auto              agentEndpoint
        = rootAgentId.empty() ? nullptr : hostEndpoint->findAgentEndpoint(rootAgentId);
    if (!agentEndpoint) {
        resp.hasError     = true;
        resp.errorMessage = fmt::format("AgentHost: agent root `{}` is unavailable", rootAgentId);
        co_return resp;
    }

    // 找已有会话: 先看登记与运行时; 没有时走统一创建实现 (新建或从会话库加载)
    std::shared_ptr<AgentSessionRecord> rec;
    std::shared_ptr<SessionRuntime>     runtime;
    if (!req.agentSessionId.empty()) {
        rec = findAgentSession(req.agentSessionId);
        if (rec) {
            if (rec->rootAgentId != rootAgentId) {
                resp.hasError     = true;
                resp.errorMessage = fmt::format(
                    "Agent session `{}` belongs to another agent root",
                    req.agentSessionId
                );
                co_return resp;
            }
            runtime = agentEndpoint->findSession(rec->agentSessionId);
            if (!runtime) {
                // 运行时被端点停掉但登记还在: 按登记的节点重新挂一个运行时
                auto node = registry_.get(rec->agentId);
                if (!node || !node->agent) {
                    resp.hasError     = true;
                    resp.errorMessage
                        = fmt::format("Agent session `{}` is unavailable", rec->agentSessionId);
                    co_return resp;
                }
                SessionRuntimeOptions options;
                options.agent            = node->agent;
                options.sessionKind      = rec->sessionKind;
                options.agentType        = rec->agentType;
                options.creatorAgentId   = rec->creatorAgentId;
                options.creatorSessionId = rec->creatorSessionId;
                runtime = agentEndpoint->getOrCreateSession(rec->agentSessionId, options);
            }
        } else if (auto existing = agentEndpoint->findSession(req.agentSessionId); existing) {
            // 同 id 的运行时已存在但不是 agent 会话 (例如根会话): 不允许混用
            resp.hasError     = true;
            resp.errorMessage = fmt::format("Agent session `{}` is already in use", req.agentSessionId);
            co_return resp;
        }
    }

    if (!runtime) {
        // 新建或从会话库加载: 与所有入口共用统一创建实现 (请求字段原样带入)
        events::RequestAgentRun createReq = req;
        // 本入口必须可寻址: 会话要建运行时并登记 (一次性预设不走这里)
        createReq.acceptExternalInput = true;
        if (createReq.sessionKind.empty()) {
            createReq.sessionKind = std::string{sessionKindText(SessionKind::Subagent)};
        }
        std::string error;
        auto        creation = co_await createAgentSessionFromRequest(
            std::move(createReq),
            agentType,
            req.agentSessionId,
            caller,
            req.callerSessionId,
            nullptr,
            {},
            error
        );
        if (!creation) {
            resp.hasError     = true;
            resp.errorMessage
                = error.empty() ? std::string{"failed to create agent session"} : error;
            co_return resp;
        }
        auto createdRecord             = std::make_shared<AgentSessionRecord>();
        createdRecord->agentSessionId  = creation->agentSessionId;
        createdRecord->agentId         = creation->agentId;
        createdRecord->agentType       = agentType;
        createdRecord->rootAgentId     = rootAgentId;
        createdRecord->sessionKind     = creation->sessionKind;
        createdRecord->creatorAgentId  = caller->agentId;
        createdRecord->creatorSessionId = req.callerSessionId;
        createdRecord->lastActive      = std::chrono::steady_clock::now();
        createdRecord->useSeq          = ++agentSessionUseSeq_;

        SessionRuntimeOptions options;
        options.agent            = creation->agent;
        options.sessionKind      = creation->sessionKind;
        options.agentType        = agentType;
        options.creatorAgentId   = createdRecord->creatorAgentId;
        options.creatorSessionId = createdRecord->creatorSessionId;
        runtime = agentEndpoint->getOrCreateSession(createdRecord->agentSessionId, options);
        if (!runtime) {
            // 端点已不可用: 撤掉刚建的节点, 不留登记
            if (!createdRecord->agentId.empty() && registry_.contains(createdRecord->agentId)) {
                (void)co_await destroyAgentAsync(createdRecord->agentId);
            }
            resp.hasError     = true;
            resp.errorMessage = "AgentHost: session runtime is unavailable";
            co_return resp;
        }
        agentSessions_.emplace(createdRecord->agentSessionId, createdRecord);
        rec = createdRecord;
        ensureAgentSessionSweepTimer();
    }

    rec->lastActive = std::chrono::steady_clock::now();
    rec->useSeq     = ++agentSessionUseSeq_;

    // 投递输入: 有轮次在跑且不带附件时按 next-step 注入本轮; 其余按 next-turn 排队
    const bool        steer     = runtime->turnInProgress() && req.attachments.empty();
    const std::string delivery  = steer ? std::string{InputDelivery::NextStep}
                                        : std::string{InputDelivery::NextTurn};
    const uint64_t    resultSeq = runtime->turnResultSeq();
    const std::string sessionId = rec->agentSessionId;
    auto              submitted = co_await runtime->submitUserInput(
        std::move(req.message),
        {},
        delivery,
        std::move(req.attachments)
    );
    if (!submitted.ok) {
        resp.agentSessionId = sessionId;
        resp.hasError       = true;
        resp.errorMessage
            = submitted.error.empty() ? std::string{"agent session rejected the input"}
                                      : submitted.error;
        co_return resp;
    }
    // 新增会话后立刻按上限汰换最久未用的空闲会话
    (void)sweepAgentSessions();

    // 等这一轮 (含后续排队的轮次) 跑完: 每收到一条轮次结果检查运行时是否又忙起来
    std::optional<WireTurnResult> lastResult;
    uint64_t                      seq = resultSeq;
    for (;;) {
        auto result = co_await runtime->waitNextTurnResult(seq, 0);
        if (!result) {
            resp.agentSessionId = sessionId;
            resp.hasError       = true;
            resp.errorMessage   = fmt::format(
                "Agent session `{}` was released before the turn finished",
                sessionId
            );
            co_return resp;
        }
        lastResult = std::move(result);
        seq        = runtime->turnResultSeq();
        if (runtime->turnInProgress()) {
            continue;
        }
        if (runtime->queueSize() > 0 && !runtime->queueHalted()) {
            continue;
        }
        break;
    }

    resp.agentSessionId = sessionId;
    auto sess           = runtime->currentSession();
    if (!sess) {
        resp.hasError     = true;
        resp.errorMessage = fmt::format("Agent session `{}` is unavailable", sessionId);
        co_return resp;
    }
    const SessionTurnOutcome outcome   = sess->lastOutcome();
    const std::string        lastError = sess->lastError();
    if (outcome == SessionTurnOutcome::Failed) {
        resp.hasError     = true;
        resp.errorMessage = lastError.empty() ? std::string{"agent session failed"} : lastError;
    } else if (outcome == SessionTurnOutcome::Canceled) {
        resp.canceled     = true;
        resp.errorMessage = lastError;
    } else if (lastResult && lastResult->interrupted) {
        resp.interrupted = true;
        resp.content     = runtime->lastTurnText();
        if (resp.content.empty()) {
            resp.content = runtime->lastAssistantText();
        }
    } else {
        // 最近一轮的流式正文 (中断恢复前的正文也在); 没有流式片段时取最后一条回复
        resp.content = runtime->lastTurnText();
        if (resp.content.empty()) {
            resp.content = runtime->lastAssistantText();
        }
    }

    // 本轮结束后按 LRU / 空闲规则回收 (自己刚用过, 接着汰换别的空闲会话)
    (void)sweepAgentSessions();
    ensureAgentSessionSweepTimer();
    co_return resp;
}

events::RespAgentCancel AgentHost::cancelAgentSession(const events::RequestAgentCancel& req) {
    events::RespAgentCancel resp;
    auto                    rec = findAgentSession(req.agentSessionId);
    if (!rec) {
        resp.ok      = false;
        resp.message = fmt::format(
            "Agent session `{}` is not running (not in memory)",
            req.agentSessionId
        );
        return resp;
    }
    rec->lastActive = std::chrono::steady_clock::now();
    rec->useSeq     = ++agentSessionUseSeq_;
    auto runtime    = sessionRuntimeOf(*rec);
    if (!runtime || !runtime->turnInProgress()) {
        resp.ok      = false;
        resp.message = fmt::format("Agent session `{}` is not running", req.agentSessionId);
        return resp;
    }
    // 只取消当前轮: 队列置暂停 (不会自动开下一轮); 等待应答的中断跟着本轮结束
    runtime->cancelTurn();
    resp.ok      = true;
    resp.message = fmt::format("Cancel requested for agent session `{}`", req.agentSessionId);
    XX_LOGI(
        "AgentHost: cancel agent session `{}` (reason={})",
        req.agentSessionId,
        req.reason.empty() ? "unspecified" : req.reason
    );
    return resp;
}

events::RespAgentQuery AgentHost::queryAgentSession(
    const events::RequestAgentQuery&  req,
    std::shared_ptr<AgentContext> callerCtx
) {
    events::RespAgentQuery resp;
    const std::string      opt = req.opt.empty() ? std::string{"info"} : req.opt;
    if (opt != "info" && opt != "interrupt" && opt != "result") {
        resp.ok           = false;
        resp.errorMessage = "Arg `opt` must be one of [info, interrupt, result]";
        return resp;
    }
    auto rec = findAgentSession(req.agentSessionId);
    std::shared_ptr<SessionRuntime> runtime;
    if (rec) {
        rec->lastActive = std::chrono::steady_clock::now();
        rec->useSeq     = ++agentSessionUseSeq_;
        runtime         = sessionRuntimeOf(*rec);
    }

    // 冷会话 (只在会话库里): 只读会话库, 不为查询加载会话
    ColdSessionInfo cold;
    if (!rec) {
        auto requestCtx = callerCtx ? callerCtx : (rootAgent_ ? rootAgent_->getContext() : nullptr);
        if (requestCtx && requestCtx->agentConfig) {
            const std::string storeRoot = sessionStoreRootOf(*requestCtx->agentConfig);
            if (!storeRoot.empty()) {
                SessionStore store(storeRoot, /*enableWriterLease=*/false);
                if (store.sessionDataDirExists(req.agentSessionId)) {
                    // 旧格式的会话数据: 查询按不兼容报错
                    const std::string formatError = store.sessionFormatError(req.agentSessionId);
                    if (!formatError.empty()) {
                        resp.ok           = false;
                        resp.errorMessage = fmt::format(
                            "Agent session `{}` cannot be loaded: {}",
                            req.agentSessionId,
                            formatError
                        );
                        return resp;
                    }
                    cold.exists    = true;
                    cold.title     = store.sessionTitle(req.agentSessionId);
                    cold.agentType = store.metaText(req.agentSessionId, kMetaAgentType);
                    if (opt == "result") {
                        auto loaded = store.loadSession(req.agentSessionId, 20);
                        for (auto it = loaded.viewMessages.rbegin();
                             it != loaded.viewMessages.rend();
                             ++it) {
                            if (it->role == ViewMessage::Role::Assistant && !it->text.empty()) {
                                cold.resultText = it->text;
                                break;
                            }
                        }
                    } else if (opt == "interrupt") {
                        // 冷会话的待处理中断记录: 只读会话库, 不加载会话
                        const std::string raw
                            = store.metaText(req.agentSessionId, "pending_interrupts");
                        if (!raw.empty()) {
                            utilxx_base::catchError<bool>(
                                [&]() -> bool {
                                    auto arr = utilxx_base::Json::parse(raw);
                                    if (arr.is_array()) {
                                        for (const auto& item : arr) {
                                            if (!item.is_object()) {
                                                continue;
                                            }
                                            cold.interrupts.push_back(utilxx_base::Json{
                                                {"interruptId", item.value("interruptId", int64_t{0})},
                                                {"node", item.value("node", std::string{})},
                                                {"handle", item.value("handle", std::string{})},
                                                {"createdAtMs", item.value("createdAtMs", int64_t{0})},
                                                {"deadlineMs", item.value("deadlineMs", int64_t{0})},
                                            });
                                        }
                                    }
                                    return true;
                                },
                                [&](std::string) -> bool {
                                    return false;
                                }
                            );
                        }
                    }
                }
            }
        }
    }

    auto stateText = [&]() -> std::string {
        if (rec) {
            if (!runtime || runtime->stopped()) {
                return "idle";
            }
            const bool busy = runtime->turnInProgress()
                              || (runtime->queueSize() > 0 && !runtime->queueHalted());
            if (!busy) {
                return "idle";
            }
            return interrupts_->hasPendingForSession(rec->agentSessionId) ? "interrupted"
                                                                          : "running";
        }
        return cold.exists ? std::string{"idle"} : std::string{"not_found"};
    };

    resp.ok = true;
    if (opt == "info") {
        utilxx_base::Json data = utilxx_base::Json::object();
        data["agentSessionId"] = req.agentSessionId;
        data["state"]          = stateText();
        if (rec) {
            auto sess          = runtime ? runtime->currentSession() : nullptr;
            data["agent_type"] = rec->agentType;
            data["title"]      = runtime ? runtime->currentTitle() : std::string{};
            data["queueSize"]  = runtime ? runtime->queueSize() : size_t{0};
            data["lastOutcome"] = std::string{
                turnOutcomeText(sess ? sess->lastOutcome() : SessionTurnOutcome::None)
            };
            data["lastError"] = sess ? sess->lastError() : std::string{};
        } else if (cold.exists) {
            data["agent_type"]  = cold.agentType;
            data["title"]       = cold.title;
            data["queueSize"]   = 0;
            data["lastOutcome"] = "none";
            data["lastError"]   = "";
        } else {
            data["agent_type"]  = "";
            data["title"]       = "";
            data["queueSize"]   = 0;
            data["lastOutcome"] = "none";
            data["lastError"]   = "";
        }
        resp.data = std::move(data);
        return resp;
    }
    if (opt == "interrupt") {
        utilxx_base::Json data = utilxx_base::Json::object();
        data["agentSessionId"] = req.agentSessionId;
        data["state"]          = stateText();
        auto list              = utilxx_base::Json::array();
        if (rec) {
            for (const auto& item : interrupts_->pendingList()) {
                if (item.sessionId != req.agentSessionId) {
                    continue;
                }
                list.push_back(utilxx_base::Json{
                    {"interruptId", item.interruptId},
                    {"node", item.node               },
                    {"handle", item.handle           },
                    {"createdAtMs", item.createdAtMs },
                    {"deadlineMs", item.deadlineMs   },
                });
            }
        } else if (cold.exists) {
            list = cold.interrupts;
        }
        data["interrupts"] = std::move(list);
        resp.data          = std::move(data);
        return resp;
    }
    // result
    utilxx_base::Json data = utilxx_base::Json::object();
    data["agentSessionId"] = req.agentSessionId;
    data["state"]          = stateText();
    if (rec) {
        auto                     sess    = runtime ? runtime->currentSession() : nullptr;
        const SessionTurnOutcome outcome = sess ? sess->lastOutcome() : SessionTurnOutcome::None;
        const std::string        lastError = sess ? sess->lastError() : std::string{};
        data["lastOutcome"] = std::string{turnOutcomeText(outcome)};
        data["lastError"]   = lastError;
        // resultText 取最近一条 assistant 回复正文; 没有正文时退回到最近一轮的错误
        std::string text = runtime ? runtime->lastAssistantText() : std::string{};
        if (text.empty() && !lastError.empty()) {
            text = lastError;
        }
        data["resultText"] = std::move(text);
    } else if (cold.exists) {
        data["lastOutcome"] = "none";
        data["lastError"]   = "";
        data["resultText"]  = cold.resultText;
    } else {
        data["lastOutcome"] = "none";
        data["lastError"]   = "";
        data["resultText"]  = "";
    }
    resp.data = std::move(data);
    return resp;
}

AgentHost::DetachedAgentSession
    AgentHost::detachAgentSessionRecord(std::string_view agentSessionId) {
    DetachedAgentSession detached;
    auto                 it = agentSessions_.find(agentSessionId);
    if (it == agentSessions_.end()) {
        return detached;
    }
    detached.record = it->second;
    agentSessions_.erase(it);
    if (detached.record) {
        // 权限组里该会话的策略覆盖与创建者关系一并清掉
        forgetPermissionSession(detached.record->agentId, detached.record->agentSessionId);
        // 停掉会话运行时: 驱动循环退出前, 运行时留在端点的退役列表里
        if (endpoint_) {
            if (auto ep = endpoint_->findAgentEndpoint(detached.record->rootAgentId); ep) {
                detached.runtime = ep->findSession(detached.record->agentSessionId);
                ep->stopSession(detached.record->agentSessionId);
            }
        }
        interrupts_->invalidateSession(detached.record->agentSessionId);
    }
    return detached;
}

void AgentHost::forgetPermissionSession(std::string_view agentId, std::string_view agentSessionId) {
    if (agentId.empty() || agentSessionId.empty()) {
        return;
    }
    auto node = registry_.get(std::string{agentId});
    if (!node || !node->agent || !node->agent->agentContext) {
        return;
    }
    if (auto& group = node->agent->agentContext->permissionGroup; group) {
        group->forgetSession(agentSessionId);
    }
}

void AgentHost::scheduleAgentSessionCollapse(DetachedAgentSession detached) {
    if (!detached.record) {
        return;
    }
    auto self = weak_from_this().lock();
    if (!self) {
        return;
    }
    asio::co_spawn(
        ioCtx_->get_executor(),
        [self, detached = std::move(detached)]() -> asio::awaitable<void> {
            // 先等驱动循环退出: 销毁 agent 节点后它不能再跑轮次
            if (detached.runtime) {
                co_await detached.runtime->waitDriverExit();
            }
            const std::string agentId        = detached.record->agentId;
            const std::string agentSessionId = detached.record->agentSessionId;
            if (!agentId.empty() && self->registry_.contains(agentId)) {
                if (!co_await self->destroyAgentAsync(agentId)) {
                    XX_LOGE("AgentHost: deferred shutdown failed for agent `{}`", agentId);
                }
            }
            XX_LOGI(
                "AgentHost: agent session `{}` released (agentId={})",
                agentSessionId,
                agentId
            );
        },
        asio::detached
    );
}

void AgentHost::detachAgentSessionsOf(std::vector<PendingClose>& pending) {
    for (;;) {
        std::vector<std::shared_ptr<AgentSessionRecord>> hits;
        for (const auto& item : pending) {
            for (const auto& [sid, rec] : agentSessions_) {
                (void)sid;
                if (rec && rec->creatorAgentId == item.agentId) {
                    hits.push_back(rec);
                }
            }
        }
        if (hits.empty()) {
            break;
        }
        std::vector<std::string> erased;
        for (const auto& rec : hits) {
            if (!rec) {
                continue;
            }
            if (std::find(erased.begin(), erased.end(), rec->agentSessionId) != erased.end()) {
                continue;
            }
            erased.push_back(rec->agentSessionId);
            auto detached = detachAgentSessionRecord(rec->agentSessionId);
            if (!detached.record) {
                continue;
            }
            // 会话节点在待关闭列表里: 让关闭流程先等它的驱动循环退出
            bool listed = false;
            for (auto& item : pending) {
                if (item.agentId == detached.record->agentId) {
                    item.runtime = detached.runtime;
                    listed       = true;
                    break;
                }
            }
            if (!listed) {
                auto node = registry_.get(detached.record->agentId);
                if (node && node->agent) {
                    pending.push_back(PendingClose{
                        node->agent,
                        detached.record->agentId,
                        detached.runtime,
                    });
                }
            }
        }
    }
}

size_t AgentHost::sweepAgentSessions() {
    size_t     removed = 0;
    const auto now     = std::chrono::steady_clock::now();
    auto       hostEndpoint = endpoint_.get();
    auto       focused      = [&](const AgentSessionRecord& rec) {
        return hostEndpoint && hostEndpoint->hasSessionFocus(rec.rootAgentId, rec.agentSessionId);
    };
    // 在跑、有排队输入或有关注的会话不回收; runtimeOut 返回查到的运行时
    auto busyOrFocused = [&](const AgentSessionRecord&       rec,
                             std::shared_ptr<SessionRuntime>& runtimeOut) -> bool {
        runtimeOut = sessionRuntimeOf(rec);
        if (runtimeOut && !runtimeOut->stopped() && !runtimeOut->idle()) {
            return true;
        }
        return focused(rec);
    };
    // 1) 空闲超时的回收
    if (cfg_.agentSessionIdleTimeout.count() > 0) {
        std::vector<std::string> expired;
        for (const auto& [sid, rec] : agentSessions_) {
            if (!rec) {
                continue;
            }
            std::shared_ptr<SessionRuntime> runtime;
            if (busyOrFocused(*rec, runtime)) {
                continue;
            }
            auto lastActive = rec->lastActive;
            if (runtime) {
                lastActive = std::max(lastActive, runtime->lastActiveAt());
            }
            if (now - lastActive >= cfg_.agentSessionIdleTimeout) {
                expired.push_back(sid);
            }
        }
        for (const auto& sid : expired) {
            auto detached = detachAgentSessionRecord(sid);
            if (!detached.record) {
                continue;
            }
            scheduleAgentSessionCollapse(std::move(detached));
            ++removed;
        }
    }
    // 2) LRU 上限: 超出时汰换最久未用的空闲会话 (全都在跑时暂时超出)
    if (cfg_.maxAgentSessions > 0) {
        while (agentSessions_.size() > cfg_.maxAgentSessions) {
            std::shared_ptr<AgentSessionRecord> victim;
            for (const auto& [sid, rec] : agentSessions_) {
                (void)sid;
                if (!rec) {
                    continue;
                }
                std::shared_ptr<SessionRuntime> runtime;
                if (busyOrFocused(*rec, runtime)) {
                    continue;
                }
                if (!victim || rec->useSeq < victim->useSeq) {
                    victim = rec;
                }
            }
            if (!victim) {
                break;
            }
            auto detached = detachAgentSessionRecord(victim->agentSessionId);
            if (!detached.record) {
                break;
            }
            scheduleAgentSessionCollapse(std::move(detached));
            ++removed;
        }
    }
    return removed;
}

void AgentHost::ensureAgentSessionSweepTimer() {
    if (agentSessionSweepTimer_ || agentSessions_.empty()) {
        return;
    }
    if (cfg_.agentSessionIdleTimeout.count() <= 0) {
        return;
    }
    agentSessionSweepTimer_ = std::make_shared<asio::steady_timer>(ioCtx_->get_executor());
    auto timer              = agentSessionSweepTimer_;
    auto interval           = cfg_.agentSessionIdleTimeout / 2;
    if (interval < std::chrono::milliseconds{20}) {
        interval = std::chrono::milliseconds{20};
    }
    if (interval > std::chrono::seconds{30}) {
        interval = std::chrono::seconds{30};
    }
    timer->expires_after(interval);
    std::weak_ptr<AgentHost> weakSelf = weak_from_this();
    timer->async_wait([weakSelf](const utilxx_base::AsioErrorCode& ec) {
        if (ec) {
            return;
        }
        auto self = weakSelf.lock();
        if (!self) {
            return;
        }
        self->agentSessionSweepTimer_.reset();
        (void)self->sweepAgentSessions();
        self->ensureAgentSessionSweepTimer();
    });
}

} // namespace agent
} // namespace agentxx
