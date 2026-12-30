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

/// 把后台任务的提交快照写成派生配置
/// - 只在快照里写了的时候覆盖 (空 = 与现状子代理一致: 只有内置工具)
/// - 不读父上下文: 创建者先销毁也能跑
void applyAsyncWorkOverrides(
    const agentxx::agent::AsyncWorkSpec& spec,
    agentxx::agent::AgentConfig&         subCfg
) {
    using namespace agentxx::agent;

    // 模型: 空 = 创建者的 subagent 模型 (makeSubagentConfig 已处理)
    // - 指定了就用它, 并把 agent 的固定模型一并换成这一条 (上下文上限等按它算)
    if (!spec.model.empty()) {
        subCfg.currentModelName = spec.model;
        const auto it = subCfg.availableModels.find(spec.model);
        if (it != subCfg.availableModels.end()) {
            subCfg.model = it->second;
        }
    }
    if (!spec.workDir.empty()) {
        subCfg.workDir = spec.workDir;
    }
    if (!spec.language.empty()) {
        subCfg.language         = normalizeLanguage(spec.language);
        subCfg.languageExplicit = true;
    }

    // 插件挂载 (与 yaml `plugin.mount` 同构; 解析规则与运行期插件配置共用一份)
    if (spec.plugins.has_value()) {
        std::string err;
        if (!applyPluginMountJson(subCfg, *spec.plugins, /*strict=*/false, &err)) {
            XX_LOGW("async work: invalid plugin mount ({}), ignored", err);
        }
    }

    // MCP: 字符串写法 `namespace=url` 或纯 url (命名空间由 url 推导)
    if (!spec.mcpServers.empty()) {
        subCfg.mcpServerUrls.clear();
        for (const auto& raw : spec.mcpServers) {
            if (raw.empty()) {
                continue;
            }
            std::string     ns;
            McpServerConfig server;
            if (!parseMcpServerEntry(raw, ns, server)) {
                XX_LOGW("async work: invalid mcp server entry `{}`, skipped", raw);
                continue;
            }
            subCfg.mcpServerUrls[ns] = std::move(server);
        }
    }

    // Skill / Memory / RAG 与权限边界 (只追加, 不覆盖创建者已有规则)
    for (const auto& path : spec.skills) {
        if (!path.empty()) {
            subCfg.skillDirPaths.push_back(path);
        }
    }
    for (const auto& path : spec.memoryFiles) {
        if (!path.empty()) {
            subCfg.memoryFilePaths.push_back(path);
        }
    }
    for (const auto& path : spec.ragDocs) {
        if (!path.empty()) {
            subCfg.ragDocsPaths.push_back(path);
        }
    }
    for (const auto& path : spec.permissionAllowPaths) {
        if (!path.empty()) {
            subCfg.permissionAllowPaths.push_back(path);
        }
    }
    for (const auto& path : spec.permissionDenyPaths) {
        if (!path.empty()) {
            subCfg.permissionDenyPaths.push_back(path);
        }
    }
}

/// 会话存储根 (所有会话的 session.db 都放在这一层的各自子目录里)
/// - 创建者没开 `enableSessionStore` 或算不出存储根时返回空串 (会话只在内存)
/// - 主会话、agent 会话与一次性子代理共用同一个根, 互不嵌套:
///   `{会话存储根}/{会话 id}/session.db`; agent 会话的 agent 再建立会话也落同一层
std::string sessionStoreRootOf(const agentxx::agent::AgentConfig& config) {
    if (!config.enableSessionStore) {
        return {};
    }
    if (!config.sessionStoreDirectory.empty()) {
        return config.sessionStoreDirectory;
    }
    if (!config.dataDir.empty()) {
        return agentxx::agent::AgentConfigStatic::getSessionsDir(config.dataDir);
    }
    return {};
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

/// agent 会话的输入来源标记 (写进展示历史用户行的 `source`)
constexpr std::string_view kAgentSessionInputSource = "agent";

/// agent 会话的输入入口 (登记在 Session::inputSink 上)
///
/// 事件投递与轮末残留输入提升经它回到容器的驱动循环: 转成队列条目后由驱动
/// 循环开下一轮 (与主会话经 SessionRuntime 的同一条路径)。
class AgentSessionInputSink : public SessionInputSink {
public:

    AgentSessionInputSink(std::weak_ptr<AgentHost> host, std::string agentSessionId) :
        host_(std::move(host)),
        agentSessionId_(std::move(agentSessionId)) {}

    bool turnActive() const override {
        auto host = host_.lock();
        return host && host->agentSessionTurnActive(agentSessionId_);
    }

    bool submitTurnInput(std::string_view text, std::string_view source, bool unpausePaused)
        override {
        auto host = host_.lock();
        if (!host || text.empty()) {
            return false;
        }
        return host->submitAgentSessionInput(agentSessionId_, text, source, unpausePaused);
    }

    bool submitInterruptResume() override {
        auto host = host_.lock();
        if (!host) {
            return false;
        }
        return host->resumeAgentSessionInterrupt(agentSessionId_);
    }

private:

    std::weak_ptr<AgentHost> host_;
    std::string              agentSessionId_;
};

/// 会话库里最近一条助手回复正文 (只看展示历史尾窗)
std::string lastAssistantTextIn(const std::shared_ptr<Session>& session) {
    if (!session) {
        return {};
    }
    const uint64_t           total = session->viewMessageCount();
    const uint64_t           count = std::min<uint64_t>(20, total);
    std::vector<ViewMessage> messages;
    if (count == 0 || !session->collectViewRange(total - count, total, messages)) {
        return {};
    }
    for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
        if (it->role == ViewMessage::Role::Assistant && !it->text.empty()) {
            return it->text;
        }
    }
    return {};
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
        ->getRR<events::ReqHostSpawn, events::RespHostSpawn>(events::HostTopic::AgentSpawn)
        .registerServer(
            [self](const events::ReqHostSpawn& req, size_t)
                -> asio::awaitable<events::RespHostSpawn> {
                auto ptr = self.lock();
                if (!ptr) {
                    co_return events::RespHostSpawn{
                        .hasError     = true,
                        .errorMessage = "AgentHost no longer available",
                    };
                }
                auto batchResp = co_await ptr->spawnBatch(events::ReqSubagentBatch{
                    .parentAgentName = "",
                    .parentSessionId  = req.parentAgentId,
                    .cancelToken     = req.cancelToken,
                    .tasks           = {
                        events::SubagentBatchItem{
                            .name = req.name,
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
        ->getRR<events::ReqHostMessage, events::RespHostMessage>(events::HostTopic::AgentMessage)
        .registerServer(
            [self](const events::ReqHostMessage& req, size_t)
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
    //   agentContext->bus->request(service.subagent, ReqSubagentBatch) → 到达本容器
    // - 容器派生独立 agent 运行 (单任务 = 1 个 task), 结果经 interruptResult 写回
    // - 闭包把该根的上下文带进 spawnBatch: 派生配置/工具继承/用量记账
    //   都落到那一个根 (多根场景下不能串到内置根)
    std::weak_ptr<AgentHost>    self = weak_from_this();
    std::weak_ptr<AgentContext> rootCtx = ctx;
    auto&                       rr = ctx->bus->getRR<events::ReqSubagentBatch, events::RespSubagentBatch>(
        events::Topic::Subagent
    );
    return rr.registerServer(
        [self, rootCtx](const events::ReqSubagentBatch& req, size_t)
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
            // 节点销毁: 它名下会话的待处理中断标为失效
            for (const auto& item : agent->agentContext->sessions->all()) {
                interrupts_->invalidateSession(item.first);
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
        ctx->bus->getRR<events::ReqSubagentBatch, events::RespSubagentBatch>(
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

void AgentHost::publishProgress(
    std::string_view agentId,
    std::string_view parentAgentId,
    std::string_view kind,
    std::string_view data
) {
    if (!hostBus_) {
        return;
    }
    auto task = [bus           = hostBus_,
                 agentId       = std::string{agentId},
                 parentAgentId = std::string{parentAgentId},
                 kind          = std::string{kind},
                 data          = std::string{data}]() -> asio::awaitable<void> {
        co_await bus->publish<events::EventHostProgress>(
            events::HostTopic::AgentProgress,
            events::EventHostProgress{
                .agentId       = agentId,
                .parentAgentId = parentAgentId,
                .kind          = kind,
                .data          = data,
            }
        );
    };
    // 直接投到容器总线上 (不借某个根的 taskScope): 多根时进度不该挂在某一个根上,
    // 根的关闭也不能把别的根的进度任务一并取消
    asio::co_spawn(hostBus_->executor(), std::move(task), asio::detached);
}

void AgentHost::publishDone(
    std::string_view agentId,
    std::string_view parentAgentId,
    bool             hasError,
    std::string_view errorMessage
) {
    if (!hostBus_) {
        return;
    }
    auto task = [bus           = hostBus_,
                 agentId       = std::string{agentId},
                 parentAgentId = std::string{parentAgentId},
                 hasError,
                 errorMessage  = std::string{errorMessage}]() -> asio::awaitable<void> {
        co_await bus->publish<events::EventHostDone>(
            events::HostTopic::AgentDone,
            events::EventHostDone{
                .agentId       = agentId,
                .parentAgentId = parentAgentId,
                .hasError      = hasError,
                .errorMessage  = errorMessage,
            }
        );
    };
    asio::co_spawn(hostBus_->executor(), std::move(task), asio::detached);
}

asio::awaitable<events::RespSubagentBatchItem> AgentHost::spawnOneTask(
    const SubagentTask&                           task,
    std::string_view                              parentSessionId,
    std::shared_ptr<neograph::graph::CancelToken> cancelToken,
    std::shared_ptr<AgentContext>                 parentAgentCtx,
    const AsyncWorkSpec*                          spec
) {
    if (cancelToken && cancelToken->is_cancelled()) {
        co_return events::RespSubagentBatchItem{
            .resultId     = task.resultId,
            .hasError     = true,
            .Canceled    = true,
            .errorMessage = "Subagent Canceled before execution",
        };
    }

    const auto& subagentName = task.name;

    // ---- 独立 agent 构造 (与根 agent 平等) ----
    // 父配置取**发起请求那一个根**的: 多根时子代理的工具继承/记账/提示词
    // 都该跟随它所在的根, 不能一律用内置根
    // - 异步任务带提交快照 (spec->baseConfig): 创建者已销毁也能派生
    auto requestCtx = parentAgentCtx ? parentAgentCtx
                                     : (rootAgent_ ? rootAgent_->getContext() : nullptr);
    std::shared_ptr<AgentConfig> parentConfig
        = (spec && spec->baseConfig)
              ? spec->baseConfig
              : (requestCtx ? requestCtx->agentConfig : nullptr);
    if (!parentConfig) {
        co_return events::RespSubagentBatchItem{
            .resultId     = task.resultId,
            .hasError     = true,
            .errorMessage = "AgentHost: root agent not attached, cannot derive subagent config",
        };
    }
    // ---- 环境继承 (插件 / MCP / Skill / Memory / RAG) ----
    // - 缺省全关 = 轻量子代理 (只有内置/中间件工具)
    // - `agentxx_agent_run` 建的 agent 会话带 full(): 与主会话加同一批插件与资源,
    //   于是插件工具、MCP 工具、Skill/Memory 段落一并在子代理里出现
    // - 「无工具运行」(tools=[] / toolExecutionDisabled, 如上下文压缩) 不挂插件:
    //   挂了也用不上, 只是白白多一次 N 个插件的 mount
    SubagentInherit inherit = task.inherit;
    if (spec) {
        inherit = inherit | spec->inherit;
    }
    if (inherit.plugins) {
        const bool noTools
            = task.toolExecutionDisabled
              || (task.tools.has_value() && task.tools->is_array() && task.tools->empty());
        if (noTools) {
            inherit.plugins = false;
        }
    }
    auto subCfg = makeSubagentConfig(parentConfig, inherit);
    if (inherit.any()) {
        XX_LOGI(
            "spawnOneTask `{}`: inherit plugins={} mcp={} skills={} memory={} rag={}",
            subagentName,
            inherit.plugins,
            inherit.mcp,
            inherit.skills,
            inherit.memory,
            inherit.rag
        );
    }
    /// 同上下文模式: 任务指定了 sessionId (子代理与父会话共享上下文前缀与模型)
    const bool sameContext = !task.sessionId.empty();
    /// 续跑: 任务指定了要恢复并继续运行的既有子代理会话 id
    const bool resume = !task.resumeSessionId.empty();

    // ---- 工作目录继承: 跟随父会话当前生效的工作目录 ----
    // - 生效值 = worktree 绑定 > 会话工作目录覆写 > agent 配置的 work_dir
    //   (见 AgentContext::getSessionWorkDir); 文件工具的相对路径解析、权限路径
    //   规范化与子进程 cwd 都落在这里
    // - 后台任务提交快照 (spec->workDir) 非空时由 applyAsyncWorkOverrides 在后面
    //   覆盖: 创建者先销毁也能沿用提交时的工作目录
    // - 嵌套委派时父上下文是上一级子代理, 沿用它自己的生效工作目录
    if (auto workDirParent = parentAgentCtx ? parentAgentCtx : requestCtx; workDirParent) {
        const auto effectiveWorkDir = workDirParent->getSessionWorkDir(parentSessionId);
        if (!effectiveWorkDir.empty()) {
            subCfg->workDir = effectiveWorkDir;
        }
        // worktree 绑定: 除工作目录外还记下继承标记, 提示词中间件据此注入
        // "继承隔离" 提醒 (避免子代理再创建嵌套 worktree 或改写主检出)
        auto parentSession
            = workDirParent->sessions ? workDirParent->sessions->get(parentSessionId) : nullptr;
        if (parentSession && !parentSession->getWorktreeBinding().path.empty()) {
            subCfg->overrides.inheritedWorktreePath = parentSession->getWorktreeBinding().path;
        }
    }

    // ---- 子代理工具策略 (无工具 / 继承父 / 自定义白名单) ----
    // - 白名单非空即过滤 (AgentConfig::toolWhitelist)
    // - `[]` = 无工具: 请求里不放任何工具定义, 同时不执行工具
    const bool noToolsRequested
        = task.tools.has_value() && task.tools->is_array() && task.tools->empty();
    if (task.tools.has_value()) {
        if (task.tools->is_array()) {
            subCfg->toolWhitelist.clear();
            if (task.tools->empty()) {
                // []: 无工具 (纯文本回答)
                subCfg->overrides.requestToolsOverride
                    = std::make_shared<const std::vector<neograph::ChatTool>>();
                subCfg->overrides.toolExecutionDisabled = true;
                XX_LOGD("spawnOneTask `{}`: tool policy = none", subagentName);
            } else if (task.tools->size() == 1 && (*task.tools)[0].is_string()
                       && (*task.tools)[0].get<std::string>() == "*") {
                // ["*"]: 全部继承父 agent 工具 (解析为父工具名白名单;
                // 子代理未创建的父工具名自然跳过, 不报错)
                // 父 = 发起请求那个根 (多根时不能一律取内置根)
                if (requestCtx) {
                    subCfg->toolWhitelist = requestCtx->toolNames;
                }
                XX_LOGD(
                    "spawnOneTask `{}`: tool policy = inherit parent ({} tools)",
                    subagentName,
                    subCfg->toolWhitelist.size()
                );
            } else {
                // [name, ...]: 自定义白名单
                for (const auto& item : *task.tools) {
                    if (item.is_string()) {
                        subCfg->toolWhitelist.push_back(item.get<std::string>());
                    }
                }
                XX_LOGD(
                    "spawnOneTask `{}`: tool policy = custom ({} tools)",
                    subagentName,
                    subCfg->toolWhitelist.size()
                );
            }
        } else {
            XX_LOGW("spawnOneTask `{}`: invalid `tools` (not array), ignored", subagentName);
        }
    }

    // ---- 子代理上下文压缩开关 (缺省继承父 config 拷贝) ----
    if (task.enableSummarization.has_value()) {
        subCfg->enableSummarization = *task.enableSummarization;
        XX_LOGD(
            "spawnOneTask `{}`: enableSummarization = {}",
            subagentName,
            *task.enableSummarization
        );
    }

    // ---- 后台任务自带的挂载清单 (提交快照; 默认全空 = 只有内置工具) ----
    // - 这里是"创建者先销毁也能跑"的关键: 不靠父上下文, 只用快照
    if (spec != nullptr) {
        applyAsyncWorkOverrides(*spec, *subCfg);
    }

    // ---- 子代理会话存储: 跟随创建者主会话的会话存储开关 ----
    // - 同上下文模式与父会话共用会话 id (压缩), 不建子代理自己的库
    // - 其余: 创建者开启会话存储时与主会话同层 (`{会话存储根}/{会话 id}/session.db`),
    //   会话 id 不变 (新建用生成 id, 后台任务用 asyncId, 续跑用传入的会话 id)
    const std::string subStoreRoot
        = (sameContext || parentSessionId.empty()) ? std::string{}
                                                   : sessionStoreRootOf(*parentConfig);
    if (!subStoreRoot.empty()) {
        subCfg->enableSessionStore    = true;
        subCfg->sessionStoreDirectory = subStoreRoot;
    } else {
        subCfg->enableSessionStore    = false;
        subCfg->sessionStoreDirectory.clear();
    }
    const bool subHasStore = !subStoreRoot.empty();

    // ---- 续跑已有子代理会话: 会话必须存在 ----
    if (resume) {
        if (sameContext) {
            co_return events::RespSubagentBatchItem{
                .resultId     = task.resultId,
                .hasError     = true,
                .errorMessage = "`session_id` cannot be combined with the same-context session",
            };
        }
        if (subStoreRoot.empty()) {
            co_return events::RespSubagentBatchItem{
                .resultId     = task.resultId,
                .hasError     = true,
                .errorMessage = fmt::format(
                    "Sub-agent session `{}` cannot be continued: session storage is disabled",
                    task.resumeSessionId
                ),
            };
        }
        const auto sessionDb = std::filesystem::path{subStoreRoot}
                               / SessionStore::sanitizeSessionId(task.resumeSessionId)
                               / "session.db";
        std::error_code ec;
        if (!std::filesystem::exists(sessionDb, ec)) {
            co_return events::RespSubagentBatchItem{
                .resultId     = task.resultId,
                .hasError     = true,
                .errorMessage = fmt::format(
                    "Sub-agent session `{}` not found",
                    task.resumeSessionId
                ),
            };
        }
    }

    // 子代理固定使用的模型名: 异步任务显式指定的优先, 否则用配置的 subagent 模型
    // (makeSubagentConfig 已把它写进 `cfg->model`; 空 = 没配置, 用默认模型)
    const std::string subagentModelName
        = (spec != nullptr && !spec->model.empty()) ? spec->model : subCfg->model.name;

    // ---- 保留调用方给的 system 消息 ----
    // - 同上下文运行: 子代理按自己的配置重建会缺少运行时提示词段落, 前缀在 system
    //   内部就不一致 (上下文压缩靠它复用父会话的缓存)
    // - 独立运行: 模型派发的子代理把调用会话的系统提示词原样带过来, 同样要保留
    //   (没给 system 文本时不保留: 占位文本不能当成子代理的系统提示词)
    subCfg->overrides.keepProvidedSystemMessage
        = task.keepProvidedSystemMessage && (sameContext || !task.systemPrompt.empty());

    // ---- 同上下文运行: 前缀复用与工具执行策略 ----
    // - inheritRequestTools: 继承父会话上一次请求的工具定义 (请求前缀一致)
    // - toolExecutionDisabled: 本次运行不执行任何工具 (工具定义只用于保持前缀一致)
    if (sameContext) {
        subCfg->overrides.toolExecutionDisabled = task.toolExecutionDisabled;

        if (task.inheritRequestTools) {
            // 父会话上一次请求的工具定义 (父上下文优先, 嵌套委派时是上一级子代理)
            std::shared_ptr<const std::vector<neograph::ChatTool>> parentTools = nullptr;
            if (parentAgentCtx && parentAgentCtx->lastRequestTools) {
                parentTools = parentAgentCtx->lastRequestTools;
            } else if (requestCtx) {
                parentTools = requestCtx->lastRequestTools;
            }
            if (parentTools && !parentTools->empty()) {
                // 继承时父工具定义必须原样出现在请求里 (数量/顺序/内容逐字节一致),
                // 因此不再按白名单过滤: 子代理本来也不执行工具
                subCfg->toolWhitelist.clear();
                subCfg->overrides.requestToolsOverride = std::move(parentTools);
                XX_LOGD(
                    "spawnOneTask `{}`: inherit request tools ({} definitions)",
                    subagentName,
                    subCfg->overrides.requestToolsOverride->size()
                );
            } else {
                // 捕获不到 (进程刚启动 / 没有历史请求): 退回旧行为, 不承诺命中
                XX_LOGD(
                    "spawnOneTask `{}`: no captured request tools, inherit skipped",
                    subagentName
                );
            }
        }
    }
    // `tools: []` 的"不执行工具"不能被同上下文开关覆盖 (上面赋值来自任务参数)
    if (noToolsRequested) {
        subCfg->overrides.toolExecutionDisabled = true;
    }

    // 与根 agent 同一条构造路径: 共用容器的 io_context, 事件总线也建在它上面
    // (自建的 io_context 从不 run, 投到总线 executor 上的任务永远不会执行)
    auto subagent = createAgentInstance(
        std::move(subCfg),
        ioCtx_,
        std::make_shared<agentxx::events::EventBus>(ioCtx_->get_executor())
    );
    if (!subagent) {
        co_return events::RespSubagentBatchItem{
            .resultId     = task.resultId,
            .hasError     = true,
            .errorMessage = "AgentHost: failed to create subagent instance",
        };
    }
    auto subCtx = subagent->getContext();
    if (!subCtx) {
        co_return events::RespSubagentBatchItem{
            .resultId     = task.resultId,
            .hasError     = true,
            .errorMessage = "AgentHost: subagent context is null",
        };
    }
    // 共享基础设施 (线程池 / 容器引用 / 模型注册表 / 插件管理器): 与根走同一个入口
    injectShared(subCtx);

    // 事件中心: 子代理与父代理看同一张事件表 (主↔子协作靠事件名约定)
    // - 嵌套委派沿用最外层那一份 (逐层覆盖会把内层子代理的 emit 关在外层看不到的地方)
    // - 创建者已销毁的异步任务没有父上下文, 回退到发起方所在根的事件中心
    if (!subCtx->eventHub) {
        if (parentAgentCtx && parentAgentCtx->eventHub) {
            subCtx->eventHub = parentAgentCtx->eventHub;
        } else if (requestCtx && requestCtx->eventHub) {
            subCtx->eventHub = requestCtx->eventHub;
        }
    }

    // 用量记账目标: 子代理的模型调用计入父会话 (用户看的会话与用量记录都是父会话)
    // - 子代理自己有独立 AgentContext/SessionsManager, 没有 sessionStore, 记不下来
    // - 嵌套委派沿用最外层已确定的目标, 保证一次调用只记一笔 (不重复计数)
    // - 自动压缩这类内部委派经总线到达 (`spawnBatch(req)` 不带父上下文),
    //   此时回退到**发起方所在根**的会话存储 (多根时必须按根回退,
    //   否则挂载根的用量会被记到内置根上)
    if (parentAgentCtx) {
        if (parentAgentCtx->usageAccountSessions) {
            subCtx->usageAccountSessions  = parentAgentCtx->usageAccountSessions;
            subCtx->usageAccountSessionId = parentAgentCtx->usageAccountSessionId;
        } else if (parentAgentCtx->sessions) {
            subCtx->usageAccountSessions  = parentAgentCtx->sessions;
            subCtx->usageAccountSessionId = std::string{parentSessionId};
        }
    }
    if (!subCtx->usageAccountSessions && requestCtx && requestCtx->sessions) {
        subCtx->usageAccountSessions  = requestCtx->sessions;
        subCtx->usageAccountSessionId = std::string{parentSessionId};
    }

    // 会话树共用一份共享存储: 子代理写入的长内容落到父会话的库, 两边按同一个句柄
    // 都能读到 (文本从子代理回到父会话时句柄仍然有效)
    if (requestCtx && requestCtx->store) {
        subCtx->store = requestCtx->store->forSessionTree(parentSessionId);
    } else if (parentAgentCtx && parentAgentCtx->store) {
        subCtx->store = parentAgentCtx->store->forSessionTree(parentSessionId);
    }

    // 唯一运行 id 与 session id
    const auto agentId  = nextAgentId();
    subCtx->agentId     = agentId;
    const auto parentId = std::string{parentSessionId};
    // 同上下文模式: 子代理直接运行在指定 session (与父会话同 session),
    // 共享上下文前缀; 续跑: 沿用指定的子代理会话 id (从会话库恢复历史);
    // 异步任务直接用 asyncId 作 session 名 (一个值, 不另造);
    // 其余默认模式使用独立 subagent 线程 id (上下文隔离)
    const auto subagentSessionId
        = sameContext ? std::string{task.sessionId}
                      : (!task.resumeSessionId.empty()
                             ? std::string{task.resumeSessionId}
                             : (spec != nullptr && !spec->asyncId.empty()
                                    ? spec->asyncId
                                    : fmt::format(
                                          "subagent_{}_{}_{}",
                                          subagentName,
                                          agentId,
                                          agentIdSeq_
                                      )));
    // 会话存储独占: 创建者没开存储时直接通过; 开了存储时
    // 同一个 (存储根, 会话) 已被别的 agent 占用就拒绝派生 (否则写库时会静默串数据)
    // - 只占本子代理自己的会话: 同一存储根下并发的多个异步任务各有各的会话
    if (!sessionClaims_.claimStoreRoot(*subCtx, agentId, subagentSessionId)) {
        co_return events::RespSubagentBatchItem{
            .resultId     = task.resultId,
            .hasError     = true,
            .errorMessage = resume
                                ? fmt::format(
                                      "Sub-agent session `{}` is busy (already running)",
                                      subagentSessionId
                                  )
                                : fmt::format(
                                      "AgentHost: session store root already opened by another "
                                      "agent, refusing to spawn `{}`",
                                      agentId
                                  ),
        };
    }

    // 结果里回传的子代理会话 id: 会话库文件已生成才回传 (调用方据此续跑)
    auto resultSessionId = [&]() -> std::string {
        if (!subHasStore) {
            return {};
        }
        std::error_code ec;
        const auto      dbFile = std::filesystem::path{subStoreRoot}
                            / SessionStore::sanitizeSessionId(subagentSessionId) / "session.db";
        if (!std::filesystem::exists(dbFile, ec)) {
            return {};
        }
        return subagentSessionId;
    };

    // 注册节点 (平等成员; 父为创建者节点)
    // - 拿不到创建者节点时退回主根; 都没有就留空 (不写死 "root":
    //   自动 id 的根是 `ext:<owner>:<n>`, 写死会挂到不存在的父上)
    std::string parentAgentId;
    if (spec != nullptr && !spec->creatorAgentId.empty()
        && registry_.contains(spec->creatorAgentId)) {
        parentAgentId = spec->creatorAgentId;
    } else if (parentAgentCtx && !parentAgentCtx->agentId.empty()
               && registry_.contains(parentAgentCtx->agentId)) {
        parentAgentId = parentAgentCtx->agentId;
    } else {
        parentAgentId = primaryRootAgentId();
    }
    auto node           = std::make_shared<AgentNode>();
    node->agentId       = agentId;
    node->name          = std::string{subagentName};
    node->parentAgentId = std::move(parentAgentId);
    node->sessionId     = subagentSessionId;
    node->depth         = 0;
    node->agent         = subagent;
    registry_.insert(node);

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

    // ---- 运行 (engine 直跑: 保留调用方 executor, 无锁交错) ----
    auto response = co_await agentxx::util::catchErrorAsync<events::RespSubagentBatchItem>(
        [&]() -> asio::awaitable<events::RespSubagentBatchItem> {
            co_await subagent->init();

            // ---- 继承父会话所在 agent 的运行时权限状态 ----
            // 子代理的权限中间件已在 init 里按父配置建好 (白黑名单 / 模式默认),
            // 这里把运行期才有的状态补上: 完全授权、记住的选择、配置拒绝路径与
            // worktree 会话隔离。
            // - 父上下文存在才继承 (异步任务在创建者销毁后只剩配置快照)
            // - 子会话 id 用子代理自己的 (同上下文模式与父会话相同)
            if (auto permissionParent = parentAgentCtx ? parentAgentCtx : requestCtx;
                permissionParent) {
                auto* parentPermission = findPermissionMiddleware(permissionParent);
                auto* childPermission  = findPermissionMiddleware(subCtx);
                if (parentPermission != nullptr && childPermission != nullptr) {
                    childPermission->inheritRuntimeStateFrom(
                        *parentPermission,
                        parentId,
                        subagentSessionId
                    );
                }
            }

            // 同上下文模式 + messages 原样转发: 初始上下文由调用方原样给出
            // (须含 system, 或为空时由 llm 节点按父 system prompt 补齐),
            // 不再插入子代理默认提示, 保证消息前缀与父会话一致
            std::string sysPrompt{task.systemPrompt};
            if (sysPrompt.empty() && !sameContext) {
                sysPrompt = "你是一个专门处理用户请求的辅助助手.";
            }

            // HIL 冒泡: 子代理会话共享父会话的总线 (不共享父会话的 IO 端点)
            // - PermissionMiddleware 的 INTERRUPT 询问经 session->bus 派发,
            //   父 IO 已在该总线上注册 interrupt/permission 处理器
            // - 不共享 IO 端点: 展示历史增量不带会话 id, 共享后子代理的展示消息
            //   (待注入输入落展示历史等) 会被发到父会话的客户端
            // - 父会话从 parentAgentCtx (父 agent 的 SessionStore) 查找:
            //   嵌套委派时父上下文是上一级子代理 (而非根), 保证任意深度
            //   的 HIL 都能找到正确的父会话链
            auto subSession = subCtx->getSession(subagentSessionId);
            subSession->bindIoThread();
            // 取消令牌登记由统一轮次核心完成 (与主轮次同一处)
            // 模型在创建时固定: 不交给 llm 节点按"会话没选模型 → 共享表默认值"解析
            // - 同上下文模式例外, 下面按父会话模型覆盖 (前缀缓存要求)
            if (!sameContext) {
                pinSubagentModelName(subCtx, subSession, subagentName, subagentModelName);
                // 列表索引按这个标记把一次性子代理会话与普通会话分开 (不进会话列表)
                if (subHasStore) {
                    subSession->setMetaText(
                        session_store_detail::kMetaSessionKind,
                        SessionListDb::kKindSubagent
                    );
                }
            }
            // ---- HIL / 权限策略 (async work §3.7) ----
            // - `bubble` (默认): 子会话共享父会话的总线, 询问冒泡到创建者会话
            //   (父 IO 已在该总线上注册 interrupt/permission 处理器); HIL 超时取
            //   父会话 IO 端点的配置, 由派生方传给 AgentRunner
            // - `deny` / `allow`: 不冒泡, 在本会话自己的总线上注册固定应答器
            // - `bubble` 但创建者会话已销毁: 无人可问, 按 `deny` 处理
            const auto interruptPolicy
                = spec ? spec->interruptPolicy.value_or(AsyncInterruptPolicy::Bubble)
                       : AsyncInterruptPolicy::Bubble;
            bool                                     hilBubbled = false;
            std::optional<std::chrono::milliseconds> hilTimeout;
            if (!parentId.empty() && interruptPolicy == AsyncInterruptPolicy::Bubble) {
                // 父上下文优先 (嵌套委派时是上一级子代理), 否则用发起请求那个根
                auto parentCtx = parentAgentCtx ? parentAgentCtx : requestCtx;
                if (parentCtx) {
                    auto parentSession = parentCtx->sessions->get(parentId);
                    if (parentSession) {
                        subSession->bus = parentSession->bus;
                        // 父会话 IO 端点的中断等待超时 (子代理会话自己不再持有 IO)
                        if (auto* parentIo = parentSession->io.get()) {
                            hilTimeout = parentIo->interruptTimeout();
                        }
                        hilBubbled = true;
                        if (sameContext) {
                            // 同上下文模式: 强制使用父会话当前模型 (忽略 subagentModel),
                            // 与父会话相同模型 + 相同 session + 相同上下文前缀,
                            // 三条件共同保证命中 provider KV/prefix cache
                            subSession->setModelName(parentSession->getModelName());
                        }
                    }
                }
            }
            if (!hilBubbled) {
                // 策略指定不冒泡, 或创建者已销毁: 固定作答 (创建者已销毁也按 deny)
                const auto effective
                    = interruptPolicy == AsyncInterruptPolicy::Allow
                          ? AsyncInterruptPolicy::Allow
                          : AsyncInterruptPolicy::Deny;
                if (interruptPolicy == AsyncInterruptPolicy::Bubble) {
                    XX_LOGW(
                        "[async_work] `{}` ({}): creator session `{}` is gone, HIL falls back to "
                        "deny",
                        subagentName,
                        subagentSessionId,
                        parentId
                    );
                }
                // 会话总线可能还没建 (正常由跑轮次时创建): 这里先建一份,
                // 后续跑轮次看到非空就直接用
                if (!subSession->bus) {
                    subSession->bus
                        = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor
                        );
                }
                installAsyncInterruptResponders(subSession->bus, effective);
            }

            // ---- 子代理委派总线 registerServer (扁平化核心) ----
            // 子代理作用域内的 "subagent" 中断 (嵌套委派) 经本总线请求,
            // 与根委派完全同路径; agent 节点容器是唯一 spawn 服务者, 取消级联
            // 在此统一执行
            // - handler 捕获弱引用 (parentCtx weak): 避免 ctx->bus -> registerServer
            //   handler -> ctx 的 shared_ptr 循环引用 (子代理回收时总线随 ctx
            //   析构, 无悬空)
            if (subCtx->bus) {
                std::weak_ptr<AgentContext> parentCtxWeak = subCtx;
                std::string                 parentSession = subagentSessionId;
                std::weak_ptr<AgentHost>    selfWeak      = weak_from_this();
                subCtx->bus
                    ->getRR<events::ReqSubagentBatch, events::RespSubagentBatch>(
                        events::Topic::Subagent
                    )
                    .registerServer(
                        [selfWeak, parentCtxWeak, parentSession](
                            const events::ReqSubagentBatch& req,
                            size_t
                        ) -> asio::awaitable<events::RespSubagentBatch> {
                            auto ptr = selfWeak.lock();
                            if (!ptr) {
                                co_return events::RespSubagentBatch{};
                            }
                            // 防御: 深度预算按本子代理线程查表 (请求方
                            // AgentRunner 已填 parentSessionId, 此处保证不被
                            // 外部构造的请求改写)
                            auto r            = req;
                            r.parentSessionId = parentSession;
                            // 嵌套委派时父上下文是上一级子代理 (HIL 继承查找用)
                            co_return co_await ptr->spawnBatch(r, parentCtxWeak.lock());
                        }
                    );
                // 子代理的总线上也注册 agent 会话服务: 它在工具里也能建 / 查 agent 会话
                registerAgentService(subCtx);
            }

            XX_LOGD("    ## AgentHost spawned subagent `{}` (agentId={})", subagentName, agentId);

            // 初始消息: messages 结构化原样转发优先 (可含 system, 原样转发);
            // 否则回退 systemPrompt + message 文本 (默认独立行为)
            // - 上下文以会话为唯一权威: 直接写入子会话的上下文, 不再经
            //   RunConfig.input 播种 (图状态不再持有 messages 通道)
            // - 续跑: 会话已从会话库恢复历史, 由 UserText 输入只追加本次 message
            std::vector<neograph::ChatMessage> inputMessages;
            if (!resume) {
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
            }
            std::ostringstream oss;
            // 事件回调: token 收集 (content) + hostBus 进度发布
            // (run/resume 共用; 如果 resume 不传 callback, 中断恢复后的
            //  token 不进入输出/进度事件, 此处统一修复)
            auto progressCb = [&](const neograph::graph::GraphEvent& event) {
                switch (event.type) {
                    case neograph::graph::GraphEvent::Type::LLM_TOKEN: {
                        std::string token;
                        std::string kind = "content";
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
                                kind = "thinking";
                            }
                        }
                        if (kind == "content") {
                            oss << token;
                        }
                        // 进度事件 kind 规范: "token" | "thinking"
                        publishProgress(
                            agentId,
                            node->parentAgentId,
                            kind == "thinking" ? "thinking" : "token",
                            token
                        );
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
            if (resume) {
                // 续跑: 会话已恢复原有消息，只追加本次输入
                turnRequest.inputMode = BaseAgent::TurnRequest::InputMode::UserText;
                turnRequest.userInput = std::string{task.message};
            } else {
                turnRequest.inputMode = BaseAgent::TurnRequest::InputMode::Messages;
                turnRequest.messages  = std::move(inputMessages);
            }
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
            auto turnOutcome        = co_await subagent->runSessionTurnAsync(std::move(turnRequest));

            events::RespSubagentBatchItem respItem;
            if ((cancelToken && cancelToken->is_cancelled()) || turnOutcome.result.canceled) {
                respItem = events::RespSubagentBatchItem{
                    .resultId     = task.resultId,
                    .hasError     = true,
                    .Canceled    = true,
                    .errorMessage = "Sub-agent Canceled",
                    .agentId      = agentId,
                    .sessionId    = resultSessionId(),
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
                    .sessionId = resultSessionId(),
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
                    .sessionId = resultSessionId(),
                };
            } else {
                respItem = events::RespSubagentBatchItem{
                    .resultId  = task.resultId,
                    .content   = oss.str(),
                    .hasError  = false,
                    .Canceled  = false,
                    .agentId   = agentId,
                    .sessionId = resultSessionId(),
                };
            }
            publishProgress(agentId, node->parentAgentId, "turn_end", "");

            // 结束事件 + 节点回收 (cleanup guard)
            publishDone(agentId, {}, respItem.hasError, respItem.errorMessage);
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
                .sessionId    = resultSessionId(),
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
                .sessionId    = resultSessionId(),
            };
        },
        // 传入取消令牌: operation_aborted 按取消语义处理
        cancelToken
    );
    if (cleanup.host) {
        if (!co_await cleanup.host->destroyAgentAsync(agentId)) {
            XX_LOGE("AgentHost: deferred shutdown failed for agent `{}`", agentId);
        }
    }
    co_return response;
}

asio::awaitable<events::RespSubagentBatch> AgentHost::spawnBatch(
    const events::ReqSubagentBatch& req,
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

    // ---- 异步任务: 立即受理, 结果经事件回到父会话 ----
    // - 同一批里同步任务照旧等它跑完; 纯异步的一批立即返回 (父轮次不被占)
    // - 受理即入队: 额度 (每队列) 决定何时开跑, **不会因额度/排队被打回**
    // - 事件名: 默认固定 `agentxx.agent.async.done` (靠值里的 `asyncId` 区分);
    //   调用方显式给 `event_name` 时仍用它 (内部直调兼容)
    std::vector<size_t> waitIndexes;
    for (size_t i = 0; i < n; ++i) {
        const auto& task = req.tasks[i];
        if (!task.async) {
            waitIndexes.push_back(i);
            continue;
        }
        std::string eventName = task.eventName;
        if (!eventName.empty()) {
            std::string nameErr;
            if (!agentxx::events::naming::validateAgentEventName(eventName, &nameErr)) {
                (*results)[i] = ItemResult{
                    .resultId     = task.resultId,
                    .hasError     = true,
                    .errorMessage = fmt::format(
                        "async event name `{}` is invalid: {}",
                        eventName,
                        nameErr
                    ),
                };
                continue;
            }
        }
        // 提交快照: 任务参数整份带走 (与委派请求同一份 [SubagentTask]) + 身份/基准配置
        AsyncWorkSpec spec;
        static_cast<SubagentTask&>(spec) = task;
        spec.kind             = AsyncWorkKind::Agent;
        spec.creatorAgentId   = parentAgentCtx ? parentAgentCtx->agentId : std::string{};
        spec.creatorSessionId = req.parentSessionId;
        spec.baseConfig       = parentAgentCtx ? parentAgentCtx->agentConfig : nullptr;
        // 工作目录快照: 创建者销毁后仍沿用提交时父会话生效的工作目录
        if (parentAgentCtx) {
            spec.workDir = parentAgentCtx->getSessionWorkDir(req.parentSessionId);
        }

        auto submitted = asyncWork_->submit(std::move(spec), parentAgentCtx);
        if (!submitted.accepted) {
            (*results)[i] = ItemResult{
                .resultId     = task.resultId,
                .hasError     = true,
                .errorMessage = fmt::format(
                    "async work rejected: {}",
                    submitted.error.empty() ? "unknown" : submitted.error
                ),
            };
            continue;
        }
        (*results)[i] = ItemResult{
            .resultId  = task.resultId,
            .started   = true,
            .asyncId   = submitted.asyncId,
            .eventName = eventName.empty()
                             ? std::string{agentxx::events::naming::kAgentAsyncDoneEvent}
                             : eventName,
            .subagent  = task.name,
        };
    }
    if (waitIndexes.empty()) {
        batchResp.results = std::move(*results);
        co_return batchResp;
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
    // 节点销毁: 它名下会话的待处理中断标为失效
    if (node->agent && node->agent->agentContext && node->agent->agentContext->sessions) {
        for (const auto& item : node->agent->agentContext->sessions->all()) {
            interrupts_->invalidateSession(item.first);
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

/// 会话库 meta 键: agent 类型名 / 会话种类 (与存储写路径共用同一套键名)
using session_store_detail::kMetaAgentType;
using session_store_detail::kMetaSessionKind;

/// 当前系统时间 (毫秒时间戳)
int64_t systemNowMs() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch()
    )
                                    .count());
}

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

    auto& runRR = agentCtx->bus->getRR<events::ReqAgentRun, events::RespAgentRun>(
        events::Topic::AgentRun
    );
    const size_t runServerId = runRR.registerServer(
        [self, callerCtx](const events::ReqAgentRun& req, size_t)
            -> asio::awaitable<events::RespAgentRun> {
            auto ptr = self.lock();
            if (!ptr) {
                events::RespAgentRun resp;
                resp.hasError     = true;
                resp.errorMessage = "AgentHost no longer available";
                co_return resp;
            }
            events::ReqAgentRun forwarded = req;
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

    auto& cancelRR = agentCtx->bus->getRR<events::ReqAgentCancel, events::RespAgentCancel>(
        events::Topic::AgentCancel
    );
    const size_t cancelServerId = cancelRR.registerServer(
        [self](const events::ReqAgentCancel& req, size_t) -> asio::awaitable<events::RespAgentCancel> {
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

    auto& queryRR = agentCtx->bus->getRR<events::ReqAgentQuery, events::RespAgentQuery>(
        events::Topic::AgentQuery
    );
    const size_t queryServerId = queryRR.registerServer(
        [self, callerCtx](const events::ReqAgentQuery& req, size_t)
            -> asio::awaitable<events::RespAgentQuery> {
            auto ptr = self.lock();
            if (!ptr) {
                events::RespAgentQuery resp;
                resp.ok           = false;
                resp.errorMessage = "AgentHost no longer available";
                co_return resp;
            }
            events::ReqAgentQuery forwarded = req;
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
            agentCtx->bus->getRR<events::ReqAgentRun, events::RespAgentRun>(
                              events::Topic::AgentRun
            )
                .unregisterServer(runId);
        }
        if (cancelId != 0) {
            agentCtx->bus->getRR<events::ReqAgentCancel, events::RespAgentCancel>(
                              events::Topic::AgentCancel
            )
                .unregisterServer(cancelId);
        }
        if (queryId != 0) {
            agentCtx->bus->getRR<events::ReqAgentQuery, events::RespAgentQuery>(
                              events::Topic::AgentQuery
            )
                .unregisterServer(queryId);
        }
    }
    runId    = 0;
    cancelId = 0;
    queryId  = 0;
}

void AgentHost::registerAgentSessionInterruptResponders(
    const std::shared_ptr<Session>& session,
    const std::string&              agentId,
    const std::string&              sessionId,
    const std::string&              agentType
) {
    if (!session || !session->bus) {
        return;
    }
    std::weak_ptr<AgentHost> hostWeak = weak_from_this();

    // 中断应答: 与主会话经端点应答同一张待处理中断表
    session->bus->getRR<events::ReqInterrupt, events::RespInterrupt>(events::Topic::Interrupt)
        .registerServer(
            [hostWeak, session, agentId, sessionId, agentType](
                const events::ReqInterrupt& req,
                size_t
            ) -> asio::awaitable<events::RespInterrupt> {
                events::RespInterrupt resp;
                resp.reqId = req.reqId;
                resp.epoch = req.epoch;
                auto host  = hostWeak.lock();
                if (!host) {
                    co_return resp;
                }
                auto result = co_await host->interrupts().ask(
                    PendingInterruptAsk{
                        .agentId   = agentId,
                        .sessionId = sessionId,
                        .agentType = agentType,
                        .node      = req.interruptNode,
                        .handle    = req.handleName,
                        .argJson   = req.interruptArgsJson,
                        .timeout   = std::chrono::milliseconds{0},
                    },
                    session,
                    session ? session->getCancelToken() : nullptr
                );
                if (result.is_object() && result.value("__Canceled__", false)) {
                    resp.handled    = false;
                    resp.resultJson = result.dump();
                    co_return resp;
                }
                if (!result.is_object() || !result.contains("values")) {
                    resp.handled = false;
                    co_return resp;
                }
                resp.handled    = true;
                resp.resultJson = result["values"].dump();
                co_return resp;
            }
        );

    // 权限应答: 生成权限卡片, 同样经待处理中断表等用户回答
    session->bus->getRR<events::ReqPermission, events::RespPermission>(events::Topic::Permission)
        .registerServer(
            [hostWeak, session, agentId, sessionId, agentType](
                const events::ReqPermission& req,
                size_t
            ) -> asio::awaitable<events::RespPermission> {
                events::RespPermission resp;
                auto                   host = hostWeak.lock();
                if (!host) {
                    resp.reason = "agent host gone";
                    co_return resp;
                }
                auto arg     = middleware::InterruptHandleArg{};
                arg.name     = "permission";
                arg.resultId = "";
                arg.arg      = utilxx_base::Json{
                    {"category", req.category},
                    {"target", req.target},
                };
                arg.ui = middleware::preset::permissionCard(req.toolName, req.category, req.target);
                auto result = co_await host->interrupts().ask(
                    PendingInterruptAsk{
                        .agentId   = agentId,
                        .sessionId = sessionId,
                        .agentType = agentType,
                        .node      = "permission",
                        .handle    = "permission",
                        .argJson   = arg.toJson().dump(),
                        .timeout   = std::chrono::milliseconds{0},
                    },
                    session,
                    session ? session->getCancelToken() : nullptr
                );
                if (result.is_object() && result.value("__Canceled__", false)) {
                    throw neograph::graph::CancelledException("permission interrupted by cancel");
                }
                bool              allowed  = false;
                bool              remember = false;
                bool              fullAuth = false;
                utilxx_base::Json values   = utilxx_base::Json::object();
                if (result.is_object() && result.contains("values")
                    && result["values"].is_object()) {
                    values = result["values"];
                }
                allowed  = middleware::interruptValueBool(values, "decision", false);
                remember = middleware::interruptValueBool(values, "remember", false);
                fullAuth = middleware::interruptValueBool(values, "fullAuth", false);
                const bool hasValues    = values.is_object() && !values.empty();
                resp.reason             = allowed ? "" : "user denied";
                resp.decision           = allowed ? events::RespPermission::Decision::Allow
                                                  : events::RespPermission::Decision::Deny;
                resp.remember           = remember && hasValues;
                resp.fullAuth           = fullAuth && allowed && hasValues;
                co_return resp;
            }
        );
}

std::shared_ptr<AgentSessionRecord>
    AgentHost::findAgentSession(std::string_view agentSessionId) const {
    auto it = agentSessions_.find(agentSessionId);
    return it == agentSessions_.end() ? nullptr : it->second;
}

std::string AgentHost::lastAssistantTextOf(const std::shared_ptr<Session>& session) {
    return lastAssistantTextIn(session);
}

asio::awaitable<std::shared_ptr<AgentSessionRecord>> AgentHost::createAgentSession(
    const std::string&                   agentType,
    const std::string&                   requestedSessionId,
    const std::shared_ptr<AgentContext>& callerCtx,
    const std::string&                   callerSessionId,
    std::string&                         error
) {
    auto requestCtx = callerCtx ? callerCtx : (rootAgent_ ? rootAgent_->getContext() : nullptr);
    if (!requestCtx || !requestCtx->agentConfig) {
        error = "AgentHost: caller agent context is unavailable";
        co_return nullptr;
    }
    // ---- 派生配置: 与旧模型派发的子代理同一套 (继承全部资源 / 工具继承 / 开上下文压缩) ----
    auto subCfg                   = makeSubagentConfig(requestCtx->agentConfig, SubagentInherit::full());
    subCfg->toolWhitelist         = requestCtx->toolNames;
    subCfg->enableSummarization   = true;

    // 会话模板: 模板自带系统提示词时新会话用它, 否则沿用调用会话的系统提示词
    const AgentTypeSpec* typeSpec
        = requestCtx->agentTypes ? requestCtx->agentTypes->find(agentType) : nullptr;
    const std::string callerPrompt   = tools::callerSystemPrompt(requestCtx, callerSessionId);
    const std::string templatePrompt = typeSpec ? typeSpec->systemPrompt : std::string{};
    const std::string sessionPrompt  = !templatePrompt.empty() ? templatePrompt : callerPrompt;
    subCfg->overrides.keepProvidedSystemMessage = !sessionPrompt.empty();

    // 工作目录与 worktree 继承
    const auto effectiveWorkDir = requestCtx->getSessionWorkDir(callerSessionId);
    if (!effectiveWorkDir.empty()) {
        subCfg->workDir = effectiveWorkDir;
    }
    if (auto parentSession
        = requestCtx->sessions ? requestCtx->sessions->get(callerSessionId) : nullptr;
        parentSession && !parentSession->getWorktreeBinding().path.empty()) {
        subCfg->overrides.inheritedWorktreePath = parentSession->getWorktreeBinding().path;
    }

    // 会话存储: 跟随创建者主会话的存储开关; agent 会话与主会话同层 (共用一个存储根)
    const std::string subStoreRoot = sessionStoreRootOf(*requestCtx->agentConfig);
    subCfg->enableSessionStore     = !subStoreRoot.empty();
    if (!subStoreRoot.empty()) {
        subCfg->sessionStoreDirectory = subStoreRoot;
    } else {
        subCfg->sessionStoreDirectory.clear();
    }
    const std::string subagentModelName = subCfg->model.name;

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
    injectShared(subCtx);

    // 事件中心与父 agent 共用一张表
    if (!subCtx->eventHub && requestCtx->eventHub) {
        subCtx->eventHub = requestCtx->eventHub;
    }
    // 用量记账与共享存储: 跟随创建者会话
    if (requestCtx->usageAccountSessions) {
        subCtx->usageAccountSessions  = requestCtx->usageAccountSessions;
        subCtx->usageAccountSessionId = requestCtx->usageAccountSessionId;
    } else if (requestCtx->sessions) {
        subCtx->usageAccountSessions  = requestCtx->sessions;
        subCtx->usageAccountSessionId = callerSessionId;
    }
    if (requestCtx->store) {
        subCtx->store = requestCtx->store->forSessionTree(callerSessionId);
    }

    const auto agentId = nextAgentId();
    subCtx->agentId    = agentId;
    const std::string agentSessionId
        = requestedSessionId.empty()
              ? fmt::format("agent_{}_{}_{}", agentType, agentId, agentIdSeq_)
              : requestedSessionId;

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

    // 节点登记 (父为创建者节点)
    std::string parentAgentId = requestCtx->agentId;
    if (parentAgentId.empty() || !registry_.contains(parentAgentId)) {
        parentAgentId = primaryRootAgentId();
    }
    auto node           = std::make_shared<AgentNode>();
    node->agentId       = agentId;
    node->name          = agentType;
    node->parentAgentId = parentAgentId;
    node->sessionId     = agentSessionId;
    node->depth         = 0;
    node->agent         = agent;
    registry_.insert(node);

    // 子 agent 的总线上也注册 agent 会话服务 (它在工具里也能建 / 查 agent 会话)
    registerAgentService(subCtx);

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
        co_return nullptr;
    }

    // 继承创建者的运行时权限状态: 记住的规则、完全授权、会话工作区隔离
    {
        auto* parentPermission = findPermissionMiddleware(requestCtx);
        auto* childPermission  = findPermissionMiddleware(subCtx);
        if (parentPermission != nullptr && childPermission != nullptr) {
            childPermission->inheritRuntimeStateFrom(
                *parentPermission,
                callerSessionId,
                agentSessionId
            );
        }
    }

    auto session = subCtx->getSession(agentSessionId);
    if (!session) {
        error = fmt::format("AgentHost: agent session `{}` is unavailable", agentSessionId);
        registry_.remove(agentId);
        sessionClaims_.releaseStoreRoot(agentId);
        co_return nullptr;
    }
    session->bindIoThread();
    pinSubagentModelName(subCtx, session, agentType, subagentModelName);

    // 会话总线 (中断 / 权限应答和事件投递都走它)
    if (!session->bus) {
        session->bus
            = std::make_shared<agentxx::events::EventBus>(ioCtx_->get_executor());
    }
    registerAgentSessionInterruptResponders(session, agentId, agentSessionId, agentType);

    // 新会话: 写入手头的系统提示词 (模板提供的优先, 否则用调用会话的), 要求原样保留
    if (requestedSessionId.empty() && !sessionPrompt.empty() && session->messages().empty()) {
        neograph::ChatMessage sys;
        sys.role    = "system";
        sys.content = sessionPrompt;
        session->setSystemMessage(std::move(sys), false);
    }

    auto rec               = std::make_shared<AgentSessionRecord>();
    rec->agentSessionId    = agentSessionId;
    rec->agentId           = agentId;
    rec->agentType         = agentType;
    rec->creatorAgentId    = requestCtx->agentId;
    rec->creatorSessionId  = callerSessionId;
    rec->agent             = agent;
    rec->session           = session;
    rec->storeRoot         = subStoreRoot;
    rec->lastActive        = std::chrono::steady_clock::now();
    rec->useSeq            = ++agentSessionUseSeq_;
    rec->sink              = std::make_shared<AgentSessionInputSink>(weak_from_this(), agentSessionId);
    session->inputSink     = rec->sink;
    agentSessions_.emplace(agentSessionId, rec);

    // 记下 agent 类型 (冷会话查询用)
    if (!subStoreRoot.empty()) {
        session->setMetaText(kMetaAgentType, agentType);
    }

    // 从会话库加载时: 把之前留下的待处理中断恢复回来 (按原截止时间计时)
    if (!requestedSessionId.empty()) {
        interrupts_->restoreSession(session);
    }

    ensureAgentSessionSweepTimer();
    XX_LOGI(
        "AgentHost: agent session `{}` created (agentId={} type={} store={})",
        agentSessionId,
        agentId,
        agentType,
        subStoreRoot.empty() ? "memory" : subStoreRoot
    );
    co_return rec;
}

asio::awaitable<std::shared_ptr<AgentSessionRecord>> AgentHost::loadAgentSession(
    const std::string&                   agentSessionId,
    const std::string&                   agentType,
    const std::shared_ptr<AgentContext>& callerCtx,
    const std::string&                   callerSessionId,
    std::string&                         error
) {
    auto requestCtx = callerCtx ? callerCtx : (rootAgent_ ? rootAgent_->getContext() : nullptr);
    if (!requestCtx || !requestCtx->agentConfig) {
        error = "AgentHost: caller agent context is unavailable";
        co_return nullptr;
    }
    const std::string subStoreRoot = sessionStoreRootOf(*requestCtx->agentConfig);
    bool              exists       = false;
    if (!subStoreRoot.empty()) {
        std::error_code ec;
        const auto      dbFile = std::filesystem::path{subStoreRoot}
                            / SessionStore::sanitizeSessionId(agentSessionId) / "session.db";
        exists = std::filesystem::exists(dbFile, ec);
    }
    if (!exists) {
        error = fmt::format("Agent session `{}` not found", agentSessionId);
        co_return nullptr;
    }
    co_return co_await createAgentSession(agentType, agentSessionId, callerCtx, callerSessionId, error);
}

void AgentHost::wakeAgentSessionWaiters(const std::shared_ptr<AgentSessionRecord>& rec, int reason) {
    if (!rec) {
        return;
    }
    auto waiters = std::move(rec->waiters);
    rec->waiters.clear();
    for (auto& channel : waiters) {
        if (channel) {
            channel->try_send(utilxx_base::AsioErrorCode{}, reason);
        }
    }
}

void AgentHost::ensureAgentSessionDriver(const std::shared_ptr<AgentSessionRecord>& rec) {
    if (!rec || rec->running) {
        return;
    }
    auto self = weak_from_this().lock();
    if (!self) {
        return;
    }
    rec->running = true;
    asio::co_spawn(
        ioCtx_->get_executor(),
        [self, rec]() -> asio::awaitable<void> {
            co_await self->driveAgentSession(rec);
        },
        asio::detached
    );
}

asio::awaitable<void> AgentHost::driveAgentSession(std::shared_ptr<AgentSessionRecord> rec) {
    auto session = rec ? rec->session : nullptr;
    if (!rec || !session) {
        if (rec) {
            rec->running = false;
            wakeAgentSessionWaiters(rec, 0);
        }
        co_return;
    }
    auto& queue       = session->queue();
    bool  ranAnyTurn  = false;
    for (;;) {
        bool              resumeTurn = false;
        MessageQueueItem  item;
        if (!queue.isHalted() && !queue.empty()) {
            item = queue.popFront();
        } else if (rec->resumeRequested) {
            rec->resumeRequested = false;
            if (!rec->agent || !rec->agent->hasInterruptedTurn(rec->agentSessionId)) {
                // 答案已被上一轮的中断询问取用: 没有可恢复的状态, 不另开空轮
                continue;
            }
            // 重启恢复出来的待处理中断已被应答: 从检查点续跑一轮 (不取队列条目)
            resumeTurn = true;
        } else {
            break;
        }
        queue.setState(SessionQueueState::Running);
        session->setTurnActive(true);

        auto token             = std::make_shared<neograph::graph::CancelToken>();
        rec->cancelToken       = token;
        rec->cancelRequested   = false;

        // 收集本轮输出的正文 (与旧派生路径一样按流式片段累加: 中断恢复前后的正文都在)
        // 同时把流式片段作为进度事件发到主程序总线 (kind: "token" | "thinking")
        auto turnText       = std::make_shared<std::string>();
        auto progressHost   = weak_from_this();
        auto progressAgent  = rec->agentId;
        auto progressParent = rec->creatorAgentId;
        auto progressCb
            = [turnText, progressHost, progressAgent, progressParent](
                  const neograph::graph::GraphEvent& event) {
                  if (event.type != neograph::graph::GraphEvent::Type::LLM_TOKEN) {
                      return;
                  }
                  std::string token;
                  std::string kind = "token";
                  if (event.data.is_string()) {
                      token = event.data.get<std::string>();
                      turnText->append(token);
                  } else if (event.data.is_object()) {
                      neograph::ChatStreamChunk chunk;
                      neograph::from_json(event.data, chunk);
                      // 状态标记不是模型输出正文, 跳过
                      if (agentxx::protocol::chunk_type::isStatusChunk(chunk.type)) {
                          return;
                      }
                      token = chunk.data;
                      if (chunk.type == neograph::ChatStreamChunk::TYPE_THINKING) {
                          kind = "thinking";
                      } else {
                          turnText->append(token);
                      }
                  } else {
                      return;
                  }
                  if (auto host = progressHost.lock()) {
                      host->publishProgress(progressAgent, progressParent, kind, token);
                  }
              };

        BaseAgent::TurnRequest request;
        if (!resumeTurn) {
            request.sessionId    = rec->agentSessionId;
            request.inputMode    = BaseAgent::TurnRequest::InputMode::UserText;
            request.userInput    = item.text;
            request.attachments  = item.attachments;
            request.inputSource  = item.source;
            request.cancelToken  = token;
            request.io           = nullptr;
            request.callback     = progressCb;
        }

        auto outcome = co_await agentxx::util::catchErrorAsync<BaseAgent::TurnOutcome>(
            [&]() -> asio::awaitable<BaseAgent::TurnOutcome> {
                if (resumeTurn) {
                    co_return co_await rec->agent->resumeInterruptedTurnAsync(
                        rec->agentSessionId,
                        nullptr
                    );
                }
                co_return co_await rec->agent->runSessionTurnAsync(std::move(request));
            },
            [&](std::string errmsg) -> asio::awaitable<BaseAgent::TurnOutcome> {
                BaseAgent::TurnOutcome out;
                out.result.hasError     = true;
                out.result.errorMessage = std::move(errmsg);
                co_return out;
            }
        );
        rec->cancelToken.reset();
        session->setTurnActive(false);

        bool        hasError = outcome.result.hasError || outcome.unresolvedInterrupt;
        std::string error    = outcome.result.errorMessage;
        if (outcome.unresolvedInterrupt) {
            hasError = true;
            error    = fmt::format(
                "Agent session interrupted at node `{}` (interrupt not handled)",
                outcome.interruptNode
            );
        }
        session->noteTurnOutcome(hasError, outcome.result.canceled, error);
        rec->lastOutcome = session->lastOutcome();
        rec->lastError   = hasError ? error : std::string{};
        rec->lastReplyText = !turnText->empty() ? *turnText : lastAssistantTextIn(session);
        ranAnyTurn         = true;
        publishProgress(rec->agentId, rec->creatorAgentId, "turn_end", "");

        // 队列状态: 正常结束继续; 失败 / 取消 / 中断后暂停 (与主会话一致)
        const bool clean = !hasError && !outcome.result.canceled;
        if (clean) {
            queue.setState(queue.empty() ? SessionQueueState::Idle : SessionQueueState::Running);
        } else if (queue.hasResumeRequested()) {
            queue.setState(queue.empty() ? SessionQueueState::Idle : SessionQueueState::Running);
        } else {
            queue.setState(SessionQueueState::Paused);
        }
    }
    rec->running     = false;
    rec->lastActive  = std::chrono::steady_clock::now();
    wakeAgentSessionWaiters(rec, 0);
    if (ranAnyTurn) {
        publishDone(
            rec->agentId,
            rec->creatorAgentId,
            rec->lastOutcome == SessionTurnOutcome::Failed,
            rec->lastError
        );
    }

    // 本轮结束后按 LRU / 空闲规则回收 (自己不在被回收范围: 刚刷新了活动时间)
    (void)sweepAgentSessions();
    ensureAgentSessionSweepTimer();
    co_return;
}

asio::awaitable<events::RespAgentRun> AgentHost::runAgentSession(
    events::ReqAgentRun           req,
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
    std::string       error;
    std::shared_ptr<AgentSessionRecord> rec;
    if (req.agentSessionId.empty()) {
        rec = co_await createAgentSession(agentType, {}, caller, req.callerSessionId, error);
    } else {
        rec = findAgentSession(req.agentSessionId);
        if (!rec) {
            rec = co_await loadAgentSession(
                req.agentSessionId,
                agentType,
                caller,
                req.callerSessionId,
                error
            );
        }
    }
    if (!rec) {
        resp.hasError     = true;
        resp.errorMessage = error.empty() ? std::string{"failed to create agent session"} : error;
        co_return resp;
    }
    rec->lastActive = std::chrono::steady_clock::now();
    rec->useSeq     = ++agentSessionUseSeq_;

    if (req.message.empty()) {
        resp.hasError     = true;
        resp.errorMessage = "Arg `message` is empty";
        co_return resp;
    }
    auto session = rec->session;
    if (!session) {
        resp.hasError     = true;
        resp.errorMessage = fmt::format("Agent session `{}` is unavailable", rec->agentSessionId);
        co_return resp;
    }

    // 先登记等待者: 本轮结束 (驱动循环退出) 时被唤醒
    auto waiter = std::make_shared<AgentSessionRecord::Waiter>(ioCtx_->get_executor(), 1);
    rec->waiters.push_back(waiter);

    if (!rec->running) {
        // 空闲: 进队列并解除暂停, 驱动循环开一轮
        MessageQueueItem item;
        item.id          = session->queue().allocateItemId();
        item.text        = req.message;
        item.attachments = std::move(req.attachments);
        item.source      = std::string{kAgentSessionInputSource};
        item.delivery    = std::string{InputDelivery::NextTurn};
        item.createdAtMs = systemNowMs();
        session->queue().push(std::move(item));
        if (session->queue().state() == SessionQueueState::Paused) {
            session->queue().setState(SessionQueueState::Idle);
        }
        if (session->queue().state() == SessionQueueState::Idle) {
            session->queue().setState(SessionQueueState::Running);
        }
        ensureAgentSessionDriver(rec);
    } else if (!req.attachments.empty()) {
        // 带附件的输入按主会话规则进队列作为下一轮 (待注入输入不带附件)
        MessageQueueItem item;
        item.id          = session->queue().allocateItemId();
        item.text        = req.message;
        item.attachments = std::move(req.attachments);
        item.source      = std::string{kAgentSessionInputSource};
        item.delivery    = std::string{InputDelivery::NextTurn};
        item.createdAtMs = systemNowMs();
        session->queue().push(std::move(item));
    } else {
        // 正在运行或等待中断: 登记为 next-step 待注入输入, 不另开轮次
        MessageQueueItem item;
        item.id          = session->queue().allocatePendingInputId();
        item.text        = req.message;
        item.source      = std::string{kAgentSessionInputSource};
        item.delivery    = std::string{InputDelivery::NextStep};
        item.createdAtMs = systemNowMs();
        session->enqueuePendingInput(std::move(item));
    }
    // 新增会话后立刻按上限汰换最久未用的空闲会话
    (void)sweepAgentSessions();

    int  reason = 0;
    auto [ec, value]
        = co_await waiter->async_receive(asio::as_tuple(asio::use_awaitable));
    if (!ec) {
        reason = value;
    }
    auto& waiters = rec->waiters;
    waiters.erase(std::remove(waiters.begin(), waiters.end(), waiter), waiters.end());

    if (reason == 1) {
        resp.hasError     = true;
        resp.errorMessage
            = fmt::format("Agent session `{}` was released before the turn finished", rec->agentSessionId);
        co_return resp;
    }
    co_return agentRunResponseOf(rec);
}

events::RespAgentRun
    AgentHost::agentRunResponseOf(const std::shared_ptr<AgentSessionRecord>& rec) const {
    events::RespAgentRun resp;
    if (!rec) {
        return resp;
    }
    resp.agentSessionId = rec->agentSessionId;
    if (rec->lastOutcome == SessionTurnOutcome::Failed) {
        resp.hasError     = true;
        resp.errorMessage = rec->lastError;
    } else if (rec->lastOutcome == SessionTurnOutcome::Canceled) {
        resp.canceled     = true;
        resp.errorMessage = rec->lastError;
    } else {
        resp.content = rec->lastReplyText;
    }
    return resp;
}

events::RespAgentCancel AgentHost::cancelAgentSession(const events::ReqAgentCancel& req) {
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
    if (!rec->running || !rec->cancelToken || !rec->session) {
        resp.ok      = false;
        resp.message = fmt::format("Agent session `{}` is not running", req.agentSessionId);
        return resp;
    }
    // 只取消当前轮: 令牌置取消, 队列置暂停 (不会自动开下一轮)
    auto token = rec->cancelToken;
    if (token && !token->is_cancelled()) {
        token->cancel();
    }
    rec->cancelRequested          = true;
    auto& queue                   = rec->session->queue();
    queue.setState(SessionQueueState::Paused);
    // 会话名下等待应答的中断跟着本轮结束
    interrupts_->cancelSession(rec->agentSessionId);
    resp.ok      = true;
    resp.message = fmt::format("Cancel requested for agent session `{}`", req.agentSessionId);
    XX_LOGI(
        "AgentHost: cancel agent session `{}` (reason={})",
        req.agentSessionId,
        req.reason.empty() ? "unspecified" : req.reason
    );
    return resp;
}

bool AgentHost::agentSessionTurnActive(std::string_view agentSessionId) const {
    auto rec = findAgentSession(agentSessionId);
    if (!rec) {
        return false;
    }
    if (rec->running) {
        return true;
    }
    return rec->session && !rec->session->queue().empty();
}

bool AgentHost::submitAgentSessionInput(
    std::string_view agentSessionId,
    std::string_view text,
    std::string_view source,
    bool             unpausePaused
) {
    auto rec = findAgentSession(agentSessionId);
    if (!rec || !rec->session || text.empty()) {
        return false;
    }
    auto& queue = rec->session->queue();
    if (queue.isHalted()) {
        if (!unpausePaused) {
            return false;
        }
        queue.setState(SessionQueueState::Idle);
    }
    MessageQueueItem item;
    item.id          = queue.allocateItemId();
    item.text        = std::string{text};
    item.source      = std::string{source};
    item.delivery    = std::string{InputDelivery::NextTurn};
    item.createdAtMs = systemNowMs();
    queue.push(std::move(item));
    queue.setState(SessionQueueState::Running);
    rec->lastActive = std::chrono::steady_clock::now();
    ensureAgentSessionDriver(rec);
    return true;
}

bool AgentHost::resumeAgentSessionInterrupt(std::string_view agentSessionId) {
    auto rec = findAgentSession(agentSessionId);
    if (!rec || !rec->session || !rec->agent) {
        return false;
    }
    rec->resumeRequested = true;
    rec->lastActive      = std::chrono::steady_clock::now();
    rec->useSeq          = ++agentSessionUseSeq_;
    ensureAgentSessionDriver(rec);
    return true;
}

events::RespAgentQuery AgentHost::queryAgentSession(
    const events::ReqAgentQuery&  req,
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
    if (rec) {
        rec->lastActive = std::chrono::steady_clock::now();
        rec->useSeq     = ++agentSessionUseSeq_;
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
            if (!rec->running) {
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
            data["agent_type"]  = rec->agentType;
            data["title"]       = rec->session ? rec->session->title() : std::string{};
            data["queueSize"]   = rec->session ? rec->session->queueSize() : size_t{0};
            data["lastOutcome"] = std::string{turnOutcomeText(rec->lastOutcome)};
            data["lastError"]   = rec->lastError;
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
        data["lastOutcome"] = std::string{turnOutcomeText(rec->lastOutcome)};
        data["lastError"]   = rec->lastError;
        // resultText 取最近一条 assistant 回复正文; 没有正文时退回到最近一轮的输出
        std::string text = lastAssistantTextIn(rec->session);
        if (text.empty()) {
            text = rec->lastReplyText;
        }
        if (text.empty() && !rec->lastError.empty()) {
            text = rec->lastError;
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

std::shared_ptr<AgentSessionRecord>
    AgentHost::detachAgentSessionRecord(std::string_view agentSessionId) {
    auto it = agentSessions_.find(agentSessionId);
    if (it == agentSessions_.end()) {
        return nullptr;
    }
    auto rec = it->second;
    agentSessions_.erase(it);
    if (rec) {
        if (rec->session) {
            rec->session->inputSink.reset();
        }
        interrupts_->invalidateSession(rec->agentSessionId);
        wakeAgentSessionWaiters(rec, 1);
        rec->sink.reset();
    }
    return rec;
}

void AgentHost::scheduleAgentSessionCollapse(std::shared_ptr<AgentSessionRecord> rec) {
    if (!rec) {
        return;
    }
    auto self = weak_from_this().lock();
    if (!self) {
        return;
    }
    asio::co_spawn(
        ioCtx_->get_executor(),
        [self, rec]() -> asio::awaitable<void> {
            const std::string agentId        = rec->agentId;
            const std::string agentSessionId = rec->agentSessionId;
            rec->agent.reset();
            rec->session.reset();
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

asio::awaitable<void> AgentHost::destroyAgentSession(std::string_view agentSessionId) {
    auto rec = detachAgentSessionRecord(agentSessionId);
    if (!rec) {
        co_return;
    }
    const std::string agentId = rec->agentId;
    rec->agent.reset();
    rec->session.reset();
    if (!agentId.empty() && registry_.contains(agentId)) {
        if (!co_await destroyAgentAsync(agentId)) {
            XX_LOGE("AgentHost: deferred shutdown failed for agent `{}`", agentId);
        }
    }
    co_return;
}

void AgentHost::detachAgentSessionsOf(std::vector<PendingClose>& pending) {
    for (;;) {
        std::vector<std::shared_ptr<AgentSessionRecord>> hits;
        for (const auto& item : pending) {
            for (const auto& [sid, rec] : agentSessions_) {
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
            agentSessions_.erase(rec->agentSessionId);
            if (rec->session) {
                rec->session->inputSink.reset();
            }
            interrupts_->invalidateSession(rec->agentSessionId);
            wakeAgentSessionWaiters(rec, 1);
            rec->sink.reset();
            bool alreadyListed = false;
            for (const auto& item : pending) {
                if (item.agentId == rec->agentId) {
                    alreadyListed = true;
                    break;
                }
            }
            if (!alreadyListed && rec->agent) {
                pending.push_back(PendingClose{rec->agent, rec->agentId});
            }
            rec->agent.reset();
            rec->session.reset();
        }
    }
}

size_t AgentHost::sweepAgentSessions() {
    size_t removed = 0;
    const auto now = std::chrono::steady_clock::now();
    // 1) 空闲超时的回收 (在跑的跳过)
    if (cfg_.agentSessionIdleTimeout.count() > 0) {
        std::vector<std::string> expired;
        for (const auto& [sid, rec] : agentSessions_) {
            if (!rec || rec->running) {
                continue;
            }
            if (now - rec->lastActive >= cfg_.agentSessionIdleTimeout) {
                expired.push_back(sid);
            }
        }
        for (const auto& sid : expired) {
            auto rec = detachAgentSessionRecord(sid);
            if (!rec) {
                continue;
            }
            scheduleAgentSessionCollapse(rec);
            ++removed;
        }
    }
    // 2) LRU 上限: 超出时汰换最久未用的空闲会话 (全都在跑时暂时超出)
    if (cfg_.maxAgentSessions > 0) {
        while (agentSessions_.size() > cfg_.maxAgentSessions) {
            std::shared_ptr<AgentSessionRecord> victim;
            for (const auto& [sid, rec] : agentSessions_) {
                if (!rec || rec->running) {
                    continue;
                }
                if (!victim || rec->useSeq < victim->useSeq) {
                    victim = rec;
                }
            }
            if (!victim) {
                break;
            }
            const std::string sid = victim->agentSessionId;
            auto              rec = detachAgentSessionRecord(sid);
            if (!rec) {
                break;
            }
            scheduleAgentSessionCollapse(rec);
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
