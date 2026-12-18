#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/io/host_endpoint.h"

#include "agentxx/agent/agent_runner.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/io/session_server_agent_io.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/event/event_stream.h"
#include "agentxx/event/hub.h"
#include "agentxx/event/naming.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/protocol/a2a_client.h"
#include "agentxx/protocol/provider_common.h"
#include "agentxx/tools/subagent.h"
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
#include <cctype>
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

    // 插件挂载 (与 yaml `plugin.mount` 同构)
    if (spec.plugins.has_value() && spec.plugins->is_object()) {
        const auto& mount = *spec.plugins;
        const auto  mode  = mount.value("mode", std::string{"none"});
        if (mode == "all") {
            subCfg.pluginMountPolicy = PluginMountPolicy::All;
        } else if (mode == "listed" || mode == "list") {
            subCfg.pluginMountPolicy = PluginMountPolicy::Listed;
        } else {
            subCfg.pluginMountPolicy = PluginMountPolicy::None;
        }
        subCfg.pluginMountList.clear();
        if (mount.contains("list") && mount["list"].is_array()) {
            for (const auto& item : mount["list"]) {
                if (item.is_string() && !item.get<std::string>().empty()) {
                    subCfg.pluginMountList.push_back(item.get<std::string>());
                }
            }
        }
        // 剔除名单: `All` / `Listed` 都生效; 提交方用它保证自己不会再被挂到任务 agent 上
        subCfg.pluginMountExclude.clear();
        if (mount.contains("exclude") && mount["exclude"].is_array()) {
            for (const auto& item : mount["exclude"]) {
                if (item.is_string() && !item.get<std::string>().empty()) {
                    subCfg.pluginMountExclude.push_back(item.get<std::string>());
                }
            }
        }
        if (mount.contains("args") && mount["args"].is_object()) {
            subCfg.pluginMountArgs = mount["args"];
        }
    }

    // MCP: 字符串写法 `namespace=url` 或纯 url (命名空间由 url 推导)
    if (!spec.mcpServers.empty()) {
        subCfg.mcpServerUrls.clear();
        for (const auto& raw : spec.mcpServers) {
            if (raw.empty()) {
                continue;
            }
            std::string ns;
            std::string url = raw;
            if (const auto eq = raw.find('='); eq != std::string::npos && eq > 0) {
                ns  = raw.substr(0, eq);
                url = raw.substr(eq + 1);
            } else {
                // 从 url 尾巴推一个可用命名空间 (工具名前缀要能过名字校验)
                auto tail = raw;
                if (const auto schemeEnd = tail.find("//"); schemeEnd != std::string::npos) {
                    tail = tail.substr(schemeEnd + 2);
                }
                while (!tail.empty() && tail.back() == '/') {
                    tail.pop_back();
                }
                for (const char ch : tail) {
                    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                                    || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
                    ns.push_back(ok ? ch : '_');
                }
            }
            if (ns.empty() || url.empty()) {
                XX_LOGW("async work: invalid mcp server entry `{}`, skipped", raw);
                continue;
            }
            McpServerConfig server;
            server.url           = url;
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

    // 会话写入磁盘 (§3.8): 目录 = {创建者会话目录}/agent, 会话 id = asyncId
    // - 只改本任务自己的会话; 存储根已在提交时独占登记
    if (spec.sessionStore.value_or(false) && !spec.sessionStoreRoot.empty()) {
        subCfg.enableSessionStore     = true;
        subCfg.sessionStoreDirectory  = spec.sessionStoreRoot;
    }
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
    host->asyncWork_ = std::make_unique<AsyncWorkManager>(host);
    // agent 节点容器总线: 派生与跨 agent 消息服务
    std::weak_ptr<AgentHost> self = host;

    // 主 agent 上下文先挂上容器与共享线程池 (不等到 attachRoot):
    // 插件在 `start` 里就会建自己的根 (`agentxx.agent.runtime` 的 mount_root),
    // 而 start 发生在 attachRoot 之前 —— 容器引用只在 attachRoot 的 injectShared
    // 里给的话, 那时插件已经因为"本进程没有 agent 容器"被拒。
    // 两处赋值同一个值, 后到的 injectShared 不产生变化。
    if (auto primary = host->cfg_.primaryAgent.lock(); primary != nullptr) {
        primary->host       = self;
        primary->threadPool = host->threadPool();
        // 模型注册表同样提前给: 插件 `start` 里挂的根也可能要查模型
        if (!host->modelRegistry_) {
            host->modelRegistry_ = std::make_shared<agentxx::agent::ModelProviderRegistry>();
        }
        primary->modelRegistry = host->modelRegistry_;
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
                            .subagentName = req.name,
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
                co_return co_await ptr->sendMessage(req);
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

size_t AgentHost::runningSubagents() const {
    return runningAsyncWork();
}

size_t AgentHost::runningAsyncWork() const {
    return asyncWork_ ? asyncWork_->runningCount() : 0;
}

std::shared_ptr<agentxx::agent::ModelProviderRegistry> AgentHost::modelRegistry() const {
    return modelRegistry_;
}

size_t AgentHost::queuedAsyncWork(std::string_view queueKey) const {
    return asyncWork_ ? asyncWork_->queuedCount(queueKey) : 0;
}

AsyncWorkSubmitResult
    AgentHost::submitAsyncWork(AsyncWorkSpec spec, std::shared_ptr<AgentContext> creator) {
    if (!asyncWork_) {
        AsyncWorkSubmitResult out;
        out.error = "async work is not available (host not created through create())";
        return out;
    }
    return asyncWork_->submit(std::move(spec), std::move(creator));
}

bool AgentHost::cancelAsyncWork(std::string_view asyncId, bool claimResult) {
    return asyncWork_ ? asyncWork_->cancel(asyncId, claimResult) : false;
}

bool AgentHost::startAsyncWorkNow(std::string_view asyncId) {
    return asyncWork_ ? asyncWork_->startNow(asyncId) : false;
}

bool AgentHost::setAsyncWorkDelay(std::string_view asyncId, int64_t delayMs) {
    return asyncWork_ ? asyncWork_->setDelay(asyncId, delayMs) : false;
}

asio::awaitable<AsyncWorkManager::WaitOutcome> AgentHost::waitAsyncWorkResult(
    std::string_view                              asyncId,
    int64_t                                       timeoutMs,
    std::shared_ptr<neograph::graph::CancelToken> token
) {
    if (!asyncWork_) {
        co_return AsyncWorkManager::WaitOutcome::AlreadyTerminal;
    }
    co_return co_await asyncWork_->waitTerminal(asyncId, timeoutMs, std::move(token));
}

std::shared_ptr<neograph::graph::CancelToken>
    AgentHost::asyncWorkCancelToken(std::string_view asyncId, std::string_view creatorSessionId) const {
    return asyncWork_ ? asyncWork_->cancelTokenFor(asyncId, creatorSessionId) : nullptr;
}

size_t AgentHost::cancelAsyncWorks(const std::shared_ptr<AgentContext>& creator) {
    return asyncWork_ ? asyncWork_->cancelByCreator(creator) : 0;
}

size_t AgentHost::cancelAsyncWorksOfSession(std::string_view creatorSessionId) {
    return asyncWork_ ? asyncWork_->cancelBySession(creatorSessionId) : 0;
}

size_t AgentHost::cancelAsyncWorksOfOwner(std::string_view owner) {
    return asyncWork_ ? asyncWork_->cancelByOwner(owner) : 0;
}

utilxx_base::Json AgentHost::asyncWorkJson(std::string_view asyncId) const {
    return asyncWork_ ? asyncWork_->entryJson(asyncId) : utilxx_base::Json::object();
}

utilxx_base::Json AgentHost::asyncWorksJson(
    std::string_view creatorAgentId,
    std::string_view creatorSessionId,
    bool             includeFinished,
    size_t           limit
) const {
    if (!asyncWork_) {
        return utilxx_base::Json::array();
    }
    return asyncWork_->listJson(creatorAgentId, creatorSessionId, includeFinished, limit);
}

size_t AgentHost::shutdownAsyncWorks(std::string_view reason) {
    return asyncWork_ ? asyncWork_->shutdown(reason) : 0;
}

std::shared_ptr<BaseAgent> AgentHost::rootAgent() const {
    return rootAgent_;
}

namespace {

/// 规范化会话存储根 (比较用): 绝对路径 + 消解符号链接; Windows 统一小写
std::string normalizeStoreRoot(std::string_view root) {
    namespace fs = std::filesystem;
    if (root.empty()) {
        return {};
    }
    std::error_code ec;
    fs::path        path = utilxx_base::utf8ToPath(std::string{root});
    fs::path        abs  = fs::absolute(path, ec);
    if (ec) {
        abs = path;
    }
    ec.clear();
    fs::path canon = fs::weakly_canonical(abs, ec);
    if (ec) {
        canon = abs.lexically_normal();
    }
    std::string out = utilxx_base::pathToUtf8Generic(canon);
    // 去掉末尾分隔符: `weakly_canonical` 会保留输入里的结尾分隔符,
    // 否则 `.../a` 与 `.../a/` 会变成两个不同的键
    while (out.size() > 1 && (out.back() == '/' || out.back() == '\\')) {
        out.pop_back();
    }
#if XX_IS_WIN_D
    // Windows 路径不区分大小写: 统一小写后再比较
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
#endif
    return out;
}

} // namespace

bool AgentHost::claimSessionStoreRoot(AgentContext& ctx, std::string_view agentId) {
    if (!ctx.sessions || !ctx.sessions->sessionStore) {
        // 没有会话存储 (子代理默认): 不占用存储根, 也就不用比较
        return true;
    }
    const std::string root = normalizeStoreRoot(ctx.sessions->sessionStore->rootDir());
    if (root.empty()) {
        return true;
    }
    const std::string id{agentId.empty() ? std::string_view{"root"} : agentId};
    auto              it = storeRoots_.find(root);
    if (it != storeRoots_.end() && it->second != id) {
        XX_LOGE(
            "session store root '{}' is already open by agent '{}', rejecting agent '{}' opening the same store root "
            "(one on-disk session store can only be written by one agent)",
            root,
            it->second,
            id
        );
        return false;
    }
    storeRoots_[root] = id;
    return true;
}

void AgentHost::releaseSessionStoreRoot(std::string_view agentId) {
    std::erase_if(storeRoots_, [agentId](const auto& item) {
        return item.second == agentId;
    });
}

utilxx_base::Json AgentHost::sessionStoreOwnersJson() const {
    utilxx_base::Json out = utilxx_base::Json::object();
    for (const auto& [root, agentId] : storeRoots_) {
        out[root] = agentId;
    }
    return out;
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
    if (ctx->modelRegistry && ctx->modelRegistry != modelRegistry_) {
        for (const auto& name : ctx->modelRegistry->listModelNames()) {
            if (!modelRegistry_->hasModel(name)) {
                modelRegistry_->registerModel(name, ctx->modelRegistry->getModelConfig(name));
            }
        }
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
    if (!claimSessionStoreRoot(*ctx, agentId)) {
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
    auto agent = createAgentInstance(std::move(config));
    if (!agent) {
        return nullptr;
    }
    // 根与容器共用同一条 IO 线程
    //
    // `BaseAgent` 构造时会自建一个 io_context, 那条线程只有人主动 run() 才会动。
    // 子代理无所谓 (它的引擎在调用方 executor 上直跑), 但根不是: 会话驱动循环、
    // 事件总线、通道的收发协程全在这条线程上, 没有线程 run 就永远卡住。
    // 因此这里把新建根的 ioCtx 换成容器这一条, 并把总线重建到同一执行器上
    // (构造期建的总线挂在旧执行器上; 此刻还没有任何订阅, 重建是安全的)。
    if (agent->ioCtx.get() != ioCtx_.get()) {
        agent->ioCtx = ioCtx_;
        if (agent->agentContext) {
            agent->agentContext->bus
                = std::make_shared<agentxx::events::EventBus>(ioCtx_->get_executor());
        }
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
    releaseSessionStoreRoot(id);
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
    if (!mounted || mounted->subagentServerId == 0) {
        return;
    }
    if (auto ctx = mounted->agent ? mounted->agent->getContext() : nullptr; ctx && ctx->bus) {
        ctx->bus->getRR<events::ReqSubagentBatch, events::RespSubagentBatch>(
                      events::Topic::Subagent
        )
            .unregisterServer(mounted->subagentServerId);
    }
    mounted->subagentServerId = 0;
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

bool AgentHost::claimSession(
    std::string_view storeRoot,
    std::string_view sessionId,
    std::string_view owner
) {
    if (sessionId.empty()) {
        return false;
    }
    const std::string key = normalizeStoreRoot(storeRoot) + "|" + std::string{sessionId};
    std::lock_guard<std::mutex> lock(sessionOccupancyMutex_);
    auto                        it = sessionOccupancy_.find(key);
    if (it != sessionOccupancy_.end()) {
        if (it->second == owner) {
            return true; // 同一归属者重复占用: 幂等
        }
        XX_LOGE(
            "AgentHost::claimSession: session '{}' (store root '{}') is already owned by '{}', refusing '{}' driving the same session",
            sessionId,
            storeRoot,
            it->second,
            owner
        );
        return false;
    }
    sessionOccupancy_.emplace(key, std::string{owner});
    return true;
}

void AgentHost::releaseSession(
    std::string_view storeRoot,
    std::string_view sessionId,
    std::string_view owner
) {
    if (sessionId.empty()) {
        return;
    }
    const std::string           key = normalizeStoreRoot(storeRoot) + "|" + std::string{sessionId};
    std::lock_guard<std::mutex> lock(sessionOccupancyMutex_);
    auto                        it = sessionOccupancy_.find(key);
    if (it == sessionOccupancy_.end()) {
        return;
    }
    if (it->second != owner) {
        XX_LOGW(
            "AgentHost::releaseSession: session '{}' belongs to '{}', refusing release by '{}' (guards against releasing someone else's session)",
            sessionId,
            it->second,
            owner
        );
        return;
    }
    sessionOccupancy_.erase(it);
}

utilxx_base::Json AgentHost::sessionOccupancyJson() const {
    utilxx_base::Json out = utilxx_base::Json::object();
    std::lock_guard<std::mutex> lock(sessionOccupancyMutex_);
    for (const auto& [key, owner] : sessionOccupancy_) {
        out[key] = owner;
    }
    return out;
}

std::shared_ptr<BaseAgent> AgentHost::createAgentInstance(std::shared_ptr<AgentConfig> config) {
    if (cfg_.agentFactory) {
        return cfg_.agentFactory(std::move(config));
    }
    // 默认: CodeAgent (轻量子代理配置下仅创建廉价内置工具, 不重复建连)
    return std::make_shared<CodeAgent>(std::move(config));
}

std::shared_ptr<AgentConfig> AgentHost::makeSubagentConfig(
    std::shared_ptr<AgentConfig> parentConfig,
    const SubagentInherit&       inherit
) const {
    assert(parentConfig && "makeSubagentConfig: parent config is null");
    auto cfg = std::make_shared<AgentConfig>(*parentConfig);
    // 子代理默认轻量: 不重复建立 MCP 连接 / 不加载插件 / RAG / CodeGraph,
    // 不注入父级 Skill/Memory (子代理上下文独立), 一次性运行不持久化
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

asio::awaitable<events::RespSubagentBatchItem> AgentHost::spawnOneTask(
    const events::SubagentBatchItem&              task,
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

    const auto& subagentName = task.subagentName;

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
    // - `agentxx_subagent` 派发的任务带 full(): 与主会话加载同一批插件与资源,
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
            subCfg->inheritedWorktreePath = parentSession->getWorktreeBinding().path;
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
                subCfg->requestToolsOverride
                    = std::make_shared<const std::vector<neograph::ChatTool>>();
                subCfg->toolExecutionDisabled = true;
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

    // 子代理固定使用的模型名: 异步任务显式指定的优先, 否则用配置的 subagent 模型
    // (makeSubagentConfig 已把它写进 `cfg->model`; 空 = 没配置, 用默认模型)
    const std::string subagentModelName
        = (spec != nullptr && !spec->model.empty()) ? spec->model : subCfg->model.name;

    // ---- 同上下文运行: 前缀复用与工具执行策略 ----
    // - keepProvidedSystemMessage: 保留调用方给的 system 消息 (子代理按自己的配置
    //   重建时会缺少运行时提示词段落, 前缀在 system 内部就不一致)
    // - inheritRequestTools: 继承父会话上一次请求的工具定义 (请求前缀一致)
    // - toolExecutionDisabled: 本次运行不执行任何工具 (工具定义只用于保持前缀一致)
    if (sameContext) {
        subCfg->keepProvidedSystemMessage = task.keepProvidedSystemMessage;
        subCfg->toolExecutionDisabled     = task.toolExecutionDisabled;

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
                subCfg->requestToolsOverride = std::move(parentTools);
                XX_LOGD(
                    "spawnOneTask `{}`: inherit request tools ({} definitions)",
                    subagentName,
                    subCfg->requestToolsOverride->size()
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
        subCfg->toolExecutionDisabled = true;
    }

    auto subagent = createAgentInstance(std::move(subCfg));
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
    /// 注入共享基础设施与 agent 节点容器引用
    subCtx->threadPool = threadPool();
    subCtx->host       = weak_from_this();
    // 模型注册表: 与所有 AgentNode 共一份 (provider 与连接池复用, 模型清单一致)
    // - 子代理原本每个都新建 registry: 同一模型会有 N 份 provider 实例
    if (!modelRegistry_) {
        modelRegistry_ = std::make_shared<agentxx::agent::ModelProviderRegistry>();
    }
    subCtx->modelRegistry = modelRegistry_;
    // 插件管理器: 子代理按自己的挂载策略走 (默认 None = 不挂载任何插件)
    if (pluginHost_ && !subCtx->pluginManager
        && subCtx->agentConfig->pluginMountPolicy != PluginMountPolicy::None) {
        subCtx->pluginManager      = pluginHost_;
        subCtx->pluginManagerOwned = false; // 进程共享管理器: 不随子代理析构卸载
    }

    // 事件中心: 子代理与父代理看同一张事件表 (主↔子协作靠事件名约定)
    // - 只在父上下文有事件中心且子代理还没有时注入: 嵌套委派沿用最外层那一份
    //   (逐层覆盖会把内层子代理的 emit 关在外层看不到的地方)
    if (parentAgentCtx && parentAgentCtx->eventHub && !subCtx->eventHub) {
        subCtx->eventHub = parentAgentCtx->eventHub;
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
    // 会话存储根独占: 子代理默认没有会话存储 (直接通过); 调用方自己开了存储时
    // 同一存储根已被别的 agent 占用就拒绝派生 (否则写库时才会静默串数据)
    if (!claimSessionStoreRoot(*subCtx, agentId)) {
        co_return events::RespSubagentBatchItem{
            .resultId     = task.resultId,
            .hasError     = true,
            .errorMessage = fmt::format(
                "AgentHost: session store root already opened by another agent, refusing "
                "to spawn `{}`",
                agentId
            ),
        };
    }
    // 同上下文模式: 子代理直接运行在指定 session (与父会话同 session),
    // 共享上下文前缀; 异步任务直接用 asyncId 作 session 名 (一个值, 不另造);
    // 其余默认模式使用独立 subagent 线程 id (上下文隔离)
    const auto subagentSessionId
        = sameContext ? std::string{task.sessionId}
                      : (spec != nullptr && !spec->asyncId.empty()
                             ? spec->asyncId
                             : fmt::format("subagent_{}_{}_{}", subagentName, agentId, agentIdSeq_));

    // 注册节点 (平等成员; 父为创建者节点)
    auto node           = std::make_shared<AgentNode>();
    node->agentId       = agentId;
    node->name          = std::string{subagentName};
    node->parentAgentId = (spec != nullptr && !spec->creatorAgentId.empty())
                              ? spec->creatorAgentId
                              : std::string{"root"};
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
            // 模型在创建时固定: 不交给 llm 节点按"会话没选模型 → 共享表默认值"解析
            // - 同上下文模式例外, 下面按父会话模型覆盖 (前缀缓存要求)
            if (!sameContext) {
                pinSubagentModelName(subCtx, subSession, subagentName, subagentModelName);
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
                        if (auto* serverIo
                            = dynamic_cast<agentxx::agent::SessionServerAgentIO*>(
                                parentSession->io.get()
                            )) {
                            hilTimeout = serverIo->interruptTimeout();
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
            // 与根委派完全同路径; agent 节点容器是唯一 spawn 服务者, 深度/并发预算
            // 与取消级联在此统一执行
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
            }

            XX_LOGD("    ## AgentHost spawned subagent `{}` (agentId={})", subagentName, agentId);

            // 初始消息: messages 结构化原样转发优先 (可含 system, 原样转发);
            // 否则回退 systemPrompt + message 文本 (默认独立行为)
            // - 上下文以会话为唯一权威: 直接写入子会话的上下文, 不再经
            //   RunConfig.input 播种 (图状态不再持有 messages 通道)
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
            subSession->replaceMessages(std::move(inputMessages), false);

            neograph::graph::RunConfig cfg{
                .thread_id        = subagentSessionId,
                .cancel_token     = cancelToken,
                .resume_if_exists = false,
            };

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

            // 统一的 "运行 + 中断处理 + 恢复" 循环 (与根 agent 共用 AgentRunner):
            // - 语义与旧内联循环完全一致 (无 checkpoint 持久化 / 无 MessageTip /
            //   HIL 超时取父会话 IO 端点配置 (冒泡时已取成 hilTimeout), 与根同策略)
            // - 嵌套委派: 经本子代理总线 (service.subagent 由 agent 节点容器 registerServer) 请求,
            //   与根委派完全同路径 (扁平化: 无 agent 节点容器函数直调)
            // - HIL (权限询问等): 子代理会话共享父会话总线, 请求冒泡到父 IO
            //   (弹窗/确认), 结果注入后 resume
            auto runnerOutcome = co_await AgentRunner{}.run(
                subCtx,
                subagent->getEngine(),
                subagentSessionId,
                std::move(cfg),
                cancelToken,
                AgentRunner::Hooks{
                    .eventCallback  = progressCb,
                    .onInterruptTip = nullptr,
                    .onBeforeResume = nullptr,
                    .onRunResult    = nullptr,
                    .hilTimeout     = hilTimeout,
                }
            );

            events::RespSubagentBatchItem respItem;
            if (cancelToken && cancelToken->is_cancelled()) {
                respItem = events::RespSubagentBatchItem{
                    .resultId     = task.resultId,
                    .hasError     = true,
                    .Canceled    = true,
                    .errorMessage = "Sub-agent Canceled",
                    .agentId      = agentId,
                };
            } else if (runnerOutcome.unresolvedInterrupt) {
                // 中断仍未完成 (无处理者/未响应): 显式报错
                respItem = events::RespSubagentBatchItem{
                    .resultId     = task.resultId,
                    .hasError     = true,
                    .Canceled    = false,
                    .errorMessage = fmt::format(
                        "Sub-agent interrupted at node `{}` (interrupt not handled in subagent scope)",
                        runnerOutcome.interruptNode
                    ),
                    .agentId = agentId,
                };
            } else {
                respItem = events::RespSubagentBatchItem{
                    .resultId  = task.resultId,
                    .content   = oss.str(),
                    .hasError  = false,
                    .Canceled = false,
                    .agentId   = agentId,
                };
            }
            publishProgress(agentId, node->parentAgentId, "turn_end", "");

            // 结束事件 + 节点回收 (cleanup guard)
            if (hostBus_) {
                asio::co_spawn(
                    hostBus_->executor(),
                    [bus = hostBus_,
                     agentId,
                     hasError = respItem.hasError,
                     err      = respItem.errorMessage]() -> asio::awaitable<void> {
                        co_await bus->publish<events::EventHostDone>(
                            events::HostTopic::AgentDone,
                            events::EventHostDone{
                                .agentId       = agentId,
                                .parentAgentId = "",
                                .hasError      = hasError,
                                .errorMessage  = err,
                            }
                        );
                    },
                    asio::detached
                );
            }
            co_return respItem;
        },
        [&agentId, &task](std::string errmsg) -> asio::awaitable<events::RespSubagentBatchItem> {
            // 节点回收由 SpawnCleanup guard 统一处理
            co_return events::RespSubagentBatchItem{
                .resultId     = task.resultId,
                .hasError     = true,
                .Canceled    = false,
                .errorMessage = fmt::format("Sub-agent failed: {}", errmsg),
                .agentId      = agentId,
            };
        },
        [&agentId, &task](std::string& errmsg) -> std::optional<events::RespSubagentBatchItem> {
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
        // 提交快照: 身份/任务/工具/前缀字段 + 派生基准配置 (创建者销毁后仍可跑)
        AsyncWorkSpec spec;
        spec.kind                     = AsyncWorkKind::Agent;
        spec.creatorAgentId           = parentAgentCtx ? parentAgentCtx->agentId : std::string{};
        spec.creatorSessionId         = req.parentSessionId;
        spec.name                     = task.subagentName;
        spec.systemPrompt             = task.systemPrompt;
        spec.message                  = task.message;
        spec.messages                 = task.messages.value_or(utilxx_base::Json{});
        spec.sameContextSessionId     = task.sessionId;
        spec.enableSummarization      = task.enableSummarization;
        spec.tools                    = task.tools;
        spec.keepProvidedSystemMessage = task.keepProvidedSystemMessage;
        spec.inheritRequestTools      = task.inheritRequestTools;
        spec.toolExecutionDisabled    = task.toolExecutionDisabled;
        spec.inherit                   = task.inherit;
        spec.resultId                  = task.resultId;
        spec.eventName                = eventName;
        spec.baseConfig = parentAgentCtx ? parentAgentCtx->agentConfig : nullptr;
        // 工作目录快照: 创建者销毁后仍沿用提交时父会话生效的工作目录
        if (parentAgentCtx) {
            spec.workDir = parentAgentCtx->getSessionWorkDir(req.parentSessionId);
        }

        auto submitted = submitAsyncWork(std::move(spec), parentAgentCtx);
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
            .eventName = eventName.empty() ? std::string{"agentxx.agent.async.done"} : eventName,
            .subagent  = task.subagentName,
        };
    }
    if (waitIndexes.empty()) {
        batchResp.results = std::move(*results);
        co_return batchResp;
    }

    // 每个子代理 co_spawn 为独立协程, 完成后向 channel 发送 index (wait_for_all)
    auto doneChannel
        = std::make_shared<asio::experimental::channel<void(utilxx_base::AsioErrorCode, size_t)>>(
            ex,
            static_cast<unsigned>(waitIndexes.size())
        );

    for (const size_t i : waitIndexes) {
        const auto& task = req.tasks[i];
        asio::co_spawn(
            ex,
            [this,
             task,
             parentAgentCtx,
             results,
             i,
             doneChannel,
             parentSessionId = req.parentSessionId,
             cancelToken     = req.cancelToken]() -> asio::awaitable<void> {
                // RAII 守卫: 无论 spawnOneTask 如何退出都保证发送完成信号
                struct BatchDoneGuard {
                    std::shared_ptr<
                        asio::experimental::channel<void(utilxx_base::AsioErrorCode, size_t)>>
                           ch;
                    size_t idx;

                    ~BatchDoneGuard() {
                        if (ch) {
                            ch->async_send(
                                utilxx_base::AsioErrorCode{},
                                idx,
                                [](utilxx_base::AsioErrorCode) {}
                            );
                        }
                    }
                } guard{doneChannel, i};

                auto r = co_await agentxx::util::catchErrorAsync<events::RespSubagentBatchItem>(
                    [&]() -> asio::awaitable<events::RespSubagentBatchItem> {
                        co_return co_await spawnOneTask(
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
                (*results)[i] = std::move(r);
            },
            asio::detached
        );
    }

    // 等全部同步任务完成 (接收 waitIndexes.size() 次)
    for (size_t i = 0; i < waitIndexes.size(); ++i) {
        co_await doneChannel->async_receive(asio::as_tuple(asio::use_awaitable));
    }

    batchResp.results = std::move(*results);
    co_return batchResp;
}

asio::awaitable<events::RespHostMessage> AgentHost::sendMessage(events::ReqHostMessage req) {
    // 本地 mailbox 路由 (扩展点: 持久会话 agent 挂接)
    auto it = mailboxes_.find(req.toAgentId);
    if (it != mailboxes_.end()) {
        co_return co_await it->second(req);
    }
    // 远程 agent 路由 (A2A 桥接): 本地与远程 agent 在消息面完全同构
    auto rit = remoteAgents_.find(req.toAgentId);
    if (rit != remoteAgents_.end()) {
        co_return co_await sendViaA2a(rit->second, req);
    }
    co_return events::RespHostMessage{
        .hasError     = true,
        .errorMessage = fmt::format(
            "Agent `{}` has no mailbox and is not registered as a remote agent: "
            "passive message injection requires a persistent agent session",
            req.toAgentId
        ),
    };
}

void AgentHost::registerRemoteAgent(
    std::string_view                              agentId,
    std::shared_ptr<agentxx::protocol::A2aClient> client
) {
    if (client) {
        utilxx_base::insertOrAssignHeterogeneous(remoteAgents_, agentId, std::move(client));
    } else {
        utilxx_base::eraseHeterogeneous(remoteAgents_, agentId); // 异构删除免拷贝
    }
}

void AgentHost::unregisterRemoteAgent(std::string_view agentId) {
    utilxx_base::eraseHeterogeneous(remoteAgents_, agentId);
}

asio::awaitable<events::RespHostMessage> AgentHost::sendViaA2a(
    std::shared_ptr<agentxx::protocol::A2aClient> client,
    const events::ReqHostMessage&                 req
) {
    // 1) SendMessage → 服务端创建 task
    auto sendResult = co_await client->sendMessage(req.message);
    if (!sendResult.has_value()) {
        co_return events::RespHostMessage{
            .hasError     = true,
            .errorMessage = fmt::format("A2A SendMessage failed: {}", sendResult.error()),
        };
    }
    auto taskId = agentxx::protocol::A2aClient::extractTaskId(sendResult.value());
    if (taskId.empty()) {
        co_return events::RespHostMessage{
            .hasError     = true,
            .errorMessage = "A2A SendMessage returned no task id",
        };
    }

    // 2) 轮询 GetTask 至终态 (500ms 间隔; 总超时 60s; 取消令牌同步生效)
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < deadline) {
        if (req.cancelToken && req.cancelToken->is_cancelled()) {
            co_return events::RespHostMessage{
                .hasError     = true,
                .errorMessage = fmt::format("A2A message to task `{}` Canceled", taskId),
            };
        }
        auto taskResult = co_await client->getTask(taskId);
        if (!taskResult.has_value()) {
            co_return events::RespHostMessage{
                .hasError     = true,
                .errorMessage = fmt::format("A2A GetTask failed: {}", taskResult.error()),
            };
        }
        const auto& task  = taskResult.value();
        auto        state = agentxx::protocol::A2aClient::extractTaskState(task);
        if (state == "TASK_STATE_COMPLETED") {
            co_return events::RespHostMessage{
                .content = agentxx::protocol::A2aClient::extractArtifactText(task),
            };
        }
        if (state == "TASK_STATE_FAILED" || state == "TASK_STATE_CANCELED"
            || state == "TASK_STATE_REJECTED") {
            co_return events::RespHostMessage{
                .hasError     = true,
                .errorMessage = fmt::format("A2A task `{}` ended with state {}", taskId, state),
            };
        }
        // 等待轮询间隔 (io 线程协作式挂起, 不阻塞事件循环)
        asio::steady_timer timer(co_await asio::this_coro::executor);
        timer.expires_after(std::chrono::milliseconds(500));
        co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
    }

    co_return events::RespHostMessage{
        .hasError     = true,
        .errorMessage = fmt::format("A2A task `{}` timed out after 60s", taskId),
    };
}

void AgentHost::setMailbox(std::string_view agentId, Mailbox mailbox) {
    if (mailbox) {
        utilxx_base::insertOrAssignHeterogeneous(mailboxes_, agentId, std::move(mailbox));
    } else {
        utilxx_base::eraseHeterogeneous(mailboxes_, agentId); // 异构删除免拷贝
    }
}

asio::awaitable<bool>
    AgentHost::destroyAgentAsync(std::string_view agentId, std::chrono::milliseconds timeout) {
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
    node->agent.reset();
    releaseSessionStoreRoot(agentId);
    // 若是根, 把它从根表里摘掉 (调用方显式销毁就尊重它)
    if (rootAgent_ && rootAgent_->getContext() && rootAgent_->getContext()->agentId == agentId) {
        rootAgent_.reset();
    }
    std::erase_if(roots_, [agentId](const MountedRoot& item) {
        return item.agentId == agentId;
    });
    co_return true;
}

} // namespace agent
} // namespace agentxx
