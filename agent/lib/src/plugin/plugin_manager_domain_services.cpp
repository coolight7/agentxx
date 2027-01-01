/// 插件主程序业务数据入口实现 (pluginxx::DomainServices) + 广播接口
///
/// 背景: 通用表 (log/json/config/plugins/broadcasts/scheduler/
/// tasks/cancel/capabilities) 的实现位于 cxx_pluginxx (见 pluginxx/host/host_core.h);
/// 其中需要主程序数据的入口经 [pluginxx::DomainServices] 取数。本文件把它们接到
/// agentxx 的 AgentContext / 工作线程池上, 另含主程序自己的广播发布/结束入口。
///
/// 线程约定: 注册与派发都在主程序 IO 线程执行 (通用表入口先投递到 IO 线程); 只有
/// `postToWorkerThread` 例外, 它把一段阻塞工作投递到工作线程池。
#include "agentxx/plugin/plugin_manager.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/user_input_json.h"
#include "agentxx/agent/session_db.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/event/events.h"
#include "agentxx/event/hub.h"
#include "agentxx/event/naming.h"
#include "agentxx/plugin/api/agentxx_broadcast_ids.h"
#include "agentxx/plugin/extension_lease.h"
#include "agentxx/plugin/plugin_mount.h"
#include "agentxx/plugin/plugin_command_port.h"
#include "agentxx/plugin/plugin_paths.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace agentxx {
namespace plugin {

// =====================================================================
// 委员会 / 广播主题
// =====================================================================

std::shared_ptr<agentxx::agent::AgentContext>
    PluginManager::agentContextOf(const PluginxxScopeRef* agent) const {
    if (agent == nullptr) {
        // 空引用 = 主程序级调用: 取主 agent
        return primaryAgent_.lock();
    }
    auto* mount = mountOf(agent);
    if (mount == nullptr) {
        return nullptr;
    }
    return mount->agentContext();
}

std::string PluginManager::qualifyEventTopic(std::string_view topic) {
    // 不补前缀: 命名约定要求插件自己写全名 (`plugin.<插件名>.*` / `agentxx.*`),
    // 框架只在写侧校验 (见 [publishBroadcastValue] 与业务表入口), 读侧接受三族全名。
    return std::string{topic};
}

void PluginManager::ensureBroadcast(
    std::string_view           id,
    pluginxx::BroadcastCache_e cache,
    bool                       anyonePublish,
    bool                       pushOnSubscribe
) {
    if (id.empty() || !broadcasts_ || broadcasts_->declares(id)) {
        return;
    }
    pluginxx::BroadcastDecl decl;
    decl.id              = std::string{id};
    decl.cache           = cache;
    decl.publish         = anyonePublish ? pluginxx::BroadcastPublisher_e::Anyone
                                         : pluginxx::BroadcastPublisher_e::Owner;
    decl.pushOnSubscribe = pushOnSubscribe && cache == pluginxx::BroadcastCache_e::Latest;
    decl.scope           = pluginxx::BroadcastScope_e::App;
    std::string err;
    if (!broadcasts_->declare(decl, &err)) {
        XX_LOGW("broadcast `{}` could not be declared: {}", id, err);
    }
}

/// 从频道 id 里取出插件名 (`plugin.<插件名>.rest` → `<插件名>`; 其他形式返回空)
std::string PluginManager::pluginNameOfBroadcast(std::string_view id) {
    constexpr std::string_view prefix = "plugin.";
    if (id.rfind(prefix, 0) != 0) {
        return {};
    }
    const auto rest = id.substr(prefix.size());
    const auto dot  = rest.find('.');
    if (dot == std::string_view::npos || dot == 0) {
        return {};
    }
    return std::string{rest.substr(0, dot)};
}

void PluginManager::ensureTopicBroadcast(std::string_view id) {
    if (id.empty() || !broadcasts_ || broadcasts_->declares(id)) {
        return;
    }
    if (const auto owner = pluginNameOfBroadcast(id); !owner.empty()) {
        // 插件自建频道: 属主按名字推断 (用来按实例回收频道), 发布权取框架对插件
        // 声明同一类频道的默认值 "任何人可发" —— 频道权限由先声明的一方决定,
        // 这里收窄成"仅属主"会让"先订阅后声明"与反过来的行为不一致
        pluginxx::BroadcastDecl decl;
        decl.id      = std::string{id};
        decl.owner   = owner;
        decl.cache   = pluginxx::BroadcastCache_e::Latest;
        decl.publish = pluginxx::BroadcastPublisher_e::Anyone;
        decl.scope   = pluginxx::BroadcastScope_e::App;
        std::string err;
        if (!broadcasts_->declare(decl, &err)) {
            XX_LOGD("broadcast `{}` could not be declared: {}", id, err);
        }
        return;
    }
    ensureBroadcast(id, pluginxx::BroadcastCache_e::Latest, /*anyonePublish=*/true);
}

void PluginManager::declareBuiltinBroadcasts() {
    // 插件在加载阶段 (start) 就可能订阅这些频道, 而事件中心要晚到 `init()` 才建出来,
    // 事件中心的"按需声明"来不及 —— 未声明的频道订阅会被拒, 于是这里先声明好 (幂等)。
    // 缓存策略与事件中心按需声明保持一致 (`cache: latest`), 以免两边对同一频道给出不同属性。
    for (const auto id : {
             broadcasts::AgentRoundStart,
             broadcasts::AgentAsyncDone,
             broadcasts::AgentClientAttached,
         }) {
        ensureBroadcast(id, pluginxx::BroadcastCache_e::Latest);
    }
}

void PluginManager::publishBroadcastValue(std::string_view id, std::string_view payloadJson) {
    if (id.empty()) {
        return;
    }
    ensureBroadcast(id, pluginxx::BroadcastCache_e::Latest);
    // 应用频道 (`agentxx.agent.*` / `agentxx.client.*`) 以总线为源: 端点要经它转发给
    // 客户端, 广播侧由 [attachEventBus] 的镜像落一份 —— 自己再写一次广播会把同一个值
    // 投递两次
    const bool mirrored = id.starts_with("agentxx.agent.") || id.starts_with("agentxx.client.");
    if (mirrored) {
        if (auto primary = primaryAgent_.lock(); primary && primary->bus) {
            publishOnBus(primary->bus, id, payloadJson);
            return;
        }
    }
    // 其余 (插件自建的 `plugin.*` 频道 / 没有总线): 直接写广播, 同步派发给订阅方;
    // 同一主题另外发一份到总线, 端点据此把它转给客户端
    std::string err;
    if (broadcasts_ && !broadcasts_->publish(id, payloadJson, std::string{}, &err)
        && !err.empty()) {
        XX_LOGD("broadcast `{}` not published: {}", id, err);
    }
    forwardBroadcastToBuses(id, payloadJson);
}

void PluginManager::endBroadcastValue(std::string_view id, std::string_view reasonJson) {
    if (id.empty() || !broadcasts_ || !broadcasts_->declares(id)) {
        return;
    }
    std::string err;
    if (!broadcasts_->end(id, reasonJson, std::string{}, &err) && !err.empty()) {
        XX_LOGD("broadcast `{}` not ended: {}", id, err);
    }
}

int PluginManager::publishBroadcastFrom(
    PluginInstance*  inst,
    std::string_view broadcastId,
    std::string_view payloadJson,
    std::string*     error
) {
    // 写侧只要求落在插件族里 (`plugin.*`); 不限定后面的名字是不是本实例的 ——
    // 同一组织的多个插件可能共用一段, 建议仍用自己的插件名。
    std::string naming;
    if (!agentxx::events::naming::validatePluginWriteTopic(broadcastId, &naming)) {
        if (error) {
            *error = naming;
        }
        XX_LOGW("Plugin publish rejected: `{}` ({})", broadcastId, naming);
        return PLUGINXX_RESULT_ERROR_PERMISSION;
    }
    const int rc
        = pluginxx::PluginHostCore<PluginInstance>::publishBroadcastFrom(
            inst,
            broadcastId,
            payloadJson,
            error
        );
    if (rc == PLUGINXX_RESULT_OK) {
        // 客户端只能经 wire 拿到插件数据: 端点按总线 `plugin.` 前缀转发, 因此插件
        // 发布成功后把同一主题发一份到各 agent 总线 (重构前事件表就是这个路径)
        forwardBroadcastToBuses(broadcastId, payloadJson);
        // 事件中心仍保留"记录 + 等待 + 投递"的职责: 没人等也没声明过的名字它自己会滤掉
        for (const auto& mount : mounts()) {
            auto ctx = mount != nullptr ? mount->agentContext() : nullptr;
            if (ctx && ctx->eventHub) {
                ctx->eventHub->publishPluginValue(
                    broadcastId,
                    payloadJson,
                    inst != nullptr ? inst->name : std::string{}
                );
            }
        }
        if (auto ctx = primaryAgent_.lock(); ctx && ctx->eventHub) {
            ctx->eventHub->publishPluginValue(
                broadcastId,
                payloadJson,
                inst != nullptr ? inst->name : std::string{}
            );
        }
    }
    return rc;
}

namespace {

/// 广播回调的租约包装：每次回调在插件执行线程上取一个受检扩展模块的租约，
/// 回调返回时归还。取不到租约时不阻止回调执行，未挂载或已开始卸载时取不到
void PLUGINXX_CALL broadcastLeaseHandler(
    const PluginxxStringView* payloadJson,
    void*                     ud
) {
    auto* ctx = static_cast<BroadcastLeaseContext*>(ud);
    if (ctx == nullptr || ctx->handler == nullptr) {
        return;
    }
    ExtensionLease lease(ctx->manager, ctx->recordId, ctx->pluginName);
    ctx->handler(payloadJson, ctx->ud);
}

/// 广播结束回调的租约包装，同 [broadcastLeaseHandler]
void PLUGINXX_CALL broadcastLeaseOnEnd(const PluginxxStringView* reasonJson, void* ud) {
    auto* ctx = static_cast<BroadcastLeaseContext*>(ud);
    if (ctx == nullptr || ctx->onEnd == nullptr) {
        return;
    }
    ExtensionLease lease(ctx->manager, ctx->recordId, ctx->pluginName);
    ctx->onEnd(reasonJson, ctx->ud);
}

} // namespace

PluginxxSubscription* PluginManager::subscribeBroadcast(
    PluginInstance*          inst,
    const PluginxxScopeRef*  scope,
    std::string_view         broadcastId,
    void(PLUGINXX_CALL* handler)(const PluginxxStringView* payloadJson, void* ud),
    void*                    ud,
    std::string_view         optionsJson,
    void(PLUGINXX_CALL* onEnd)(const PluginxxStringView* reasonJson, void* ud)
) {
    // 订阅一条还没人声明过的频道时先补声明 (框架要求"先声明再订阅"):
    // `agentxx.*` 按"任何人可发"补一条 (跨端频道由另一端声明);
    // `plugin.<插件名>.*` 的属主按名字推断, 发布权仍属那个插件
    // (JS 脚本一类调用方无法替别的插件声明, 只能由主程序补);
    // 其他名字不代劳 (订阅会带原因失败)。
    ensureTopicBroadcast(broadcastId);

    // 受检扩展模块的租约：作用域落在某个挂载上时包装回调，每次回调期间持有一个租约
    uint64_t recordId = 0;
    if (inst != nullptr && scope != nullptr) {
        if (const auto* mount = mountOf(scope); mount != nullptr) {
            if (const auto* entry = mount->findEntry(inst); entry != nullptr) {
                recordId = entry->mount.extensionRecordId;
            }
        }
    }
    if (recordId == 0 || handler == nullptr) {
        return pluginxx::PluginHostCore<PluginInstance>::subscribeBroadcast(
            inst,
            scope,
            broadcastId,
            handler,
            ud,
            optionsJson,
            onEnd
        );
    }
    auto ctx      = std::make_shared<BroadcastLeaseContext>();
    ctx->handler  = handler;
    ctx->onEnd    = onEnd;
    ctx->ud       = ud;
    ctx->manager  = inst->manager;
    ctx->recordId = recordId;
    ctx->pluginName = inst->name;
    auto* sub = pluginxx::PluginHostCore<PluginInstance>::subscribeBroadcast(
        inst,
        scope,
        broadcastId,
        &broadcastLeaseHandler,
        ctx.get(),
        optionsJson,
        onEnd != nullptr ? &broadcastLeaseOnEnd : nullptr
    );
    if (sub == nullptr) {
        // 订阅失败：回调没有登记，上下文随共享指针释放
        return nullptr;
    }
    // 上下文与订阅句柄一样由实例保活到实例销毁，回调可能随时在插件线程上执行
    inst->broadcastLeaseContexts.push_back(std::move(ctx));
    return sub;
}


// =====================================================================
// 调度表
// =====================================================================

void PluginManager::setWorkerThreadPool(std::shared_ptr<asio::thread_pool> pool) {
    workerPool_ = std::move(pool);
}

// =====================================================================
// 插件命令端口 (控制面装入)
// =====================================================================

void PluginManager::setCommandPort(std::shared_ptr<PluginCommandPort> port) {
    std::lock_guard<std::mutex> lock(commandPortMutex_);
    commandPort_ = std::move(port);
}

std::shared_ptr<PluginCommandPort> PluginManager::commandPort() const {
    std::lock_guard<std::mutex> lock(commandPortMutex_);
    return commandPort_;
}

/// 备用线程池: 只在池被显式清空时创建 (正常路径由构造函数建好)
void PluginManager::ensureWorkerPool() {
    if (workerPool_) {
        return;
    }
    workerPool_ = std::make_shared<asio::thread_pool>(kDefaultWorkerThreads);
    XX_LOGW(
        "Plugin offload: worker pool was missing, recreated with {} thread(s)",
        kDefaultWorkerThreads
    );
}

bool PluginManager::postToWorkerThread(std::function<void()> fn) {
    if (!fn) {
        return false;
    }
    // 工作体包在 shared_ptr 里: 投递失败时不会被移走, 可以换下一个池重试
    auto task   = std::make_shared<std::function<void()>>(std::move(fn));
    auto submit = [&task](asio::thread_pool& pool) -> bool {
        try {
            asio::post(pool, [task]() { (*task)(); });
            return true;
        } catch (const std::exception& e) {
            XX_LOGW("Plugin offload could not be queued: {}", e.what());
            return false;
        } catch (...) {
            XX_LOGW("Plugin offload could not be queued: unknown exception");
            return false;
        }
    };

    // 1. 本管理器的池 (构造即建; 测试/嵌入方可换成外部池)
    if (workerPool_ && submit(*workerPool_)) {
        return true;
    }
    // 2. 主 agent 上下文的池 (外部注入的共享池优先时走这条)
    if (auto ctx = primaryAgent_.lock(); ctx && ctx->threadPool) {
        if (submit(*ctx->threadPool)) {
            return true;
        }
    }
    // 3. 兜底: 重建自己的池
    //    agent 上下文可能已释放、从未挂载, 或其池已停止; 插件阻塞工作仍应能执行
    //    (否则阻塞工具全部报 offload 失败)
    ensureWorkerPool();
    if (workerPool_ && submit(*workerPool_)) {
        return true;
    }
    XX_LOGW("Plugin offload is unavailable: no usable worker thread pool");
    return false;
}

// =====================================================================
// 加载线程: dlopen / create 不占主程序 IO 线程
// =====================================================================

asio::awaitable<std::string> PluginManager::runLoaderTask(std::function<std::string()> fn) {
    if (!fn) {
        co_return std::string{};
    }
    auto ex = co_await asio::this_coro::executor;
    // 结果与"叫醒 IO 线程"的定时器分开持有: 工作体只写结果, 不在工作线程上跑插件代码
    auto result = std::make_shared<std::string>();    auto timer  = std::make_shared<asio::steady_timer>(
        ex,
        std::chrono::steady_clock::time_point::max()
    );
    const bool posted = postToWorkerThread([result, fn, timer, ex]() {
        // 工作体的异常不能穿透线程池任务 (否则线程终止且等待方永不返回)
        try {
            *result = fn();
        } catch (const std::exception& e) {
            *result = e.what()[0] != '\0' ? e.what() : "plugin load task threw";
        } catch (...) {
            *result = "plugin load task threw an unknown exception";
        }
        // 完成后回到 IO 线程: 只做一次 cancel, 不在这里执行任何插件代码
        try {
            asio::post(ex, [timer] {
                timer->cancel();
            });
        } catch (...) {
        }
    });
    if (!posted) {
        // 没有可用线程池: 退回调用线程执行 (与框架默认行为一致)
        XX_LOGW("Plugin load runs on the caller thread: no worker pool available");
        co_return fn();
    }
    XX_LOGD(
        "Plugin load task offloaded to a worker thread (caller on io: {})",
        isIoThread()
    );
    // async_wait 被 cancel 时按 operation_aborted 结束, 结果已经写好
    co_await timer->async_wait(asio::as_tuple(asio::use_awaitable));
    co_return *result;
}

// =====================================================================
// config 表
// =====================================================================

std::string PluginManager::configJson() {
    auto c = primaryAgent_.lock();
    if (!c || !c->agentConfig) {
        return {};
    }
    utilxx_base::Json out;
    out["dataDir"]     = c->agentConfig->dataDir;
    out["projectRoot"] = c->agentConfig->workDir;
    out["language"]    = getLanguage();
    // 插件数据/安装目录根 (单个插件自己的数据目录在 `get_own_info` 的 `dataDir`)
    out["pluginDataRoot"]    = agentxx::plugin::pluginDataRoot(c->agentConfig->dataDir);
    out["pluginInstallRoot"] = agentxx::plugin::pluginInstallRoot(c->agentConfig->dataDir);
#if XX_IS_WIN_D
    out["platform"] = "windows";
#elif XX_IS_MACOS_D
    out["platform"] = "macos";
#elif XX_IS_LINUX_D
    out["platform"] = "linux";
#elif XX_IS_IOS_D
    out["platform"] = "ios";
#elif XX_IS_ANDROID_D
    out["platform"] = "android";
#endif
    return out.dump();
}

std::string PluginManager::dataDirOfPlugin(PluginInstance& inst) {
    if (inst.dataDirResolved) {
        return inst.dataDir;
    }
    inst.dataDirResolved = true;
    auto c               = primaryAgent_.lock();
    const std::string dataDir
        = (c && c->agentConfig) ? c->agentConfig->dataDir : std::string{};
    if (dataDir.empty()) {
        return inst.dataDir; // 没配持久化: 保持空 (插件不写入磁盘)
    }
    std::string error;
    inst.dataDir = agentxx::plugin::ensurePluginDataDir(dataDir, inst.name, &error);
    if (inst.dataDir.empty()) {
        XX_LOGW(
            "Plugin `{}` data dir unavailable ({}); the plugin will not persist anything",
            inst.name,
            error
        );
    } else {
        XX_LOGD("Plugin `{}` data dir: {}", inst.name, inst.dataDir);
    }
    return inst.dataDir;
}

std::string PluginManager::getLanguage() {
    auto c = primaryAgent_.lock();
    if (!c) {
        return "en";
    }
    return c->getLanguage();
}

std::string PluginManager::language() {
    return getLanguage();
}

void PluginManager::setLanguage(std::string_view lang) {
    auto c = primaryAgent_.lock();
    if (c) {
        c->setLanguage(lang);
    }
}

std::string PluginManager::getModelConfigJson() {
    auto c = primaryAgent_.lock();
    if (!c || !c->agentConfig) {
        return {};
    }
    const auto&       cfg = *c->agentConfig;
    utilxx_base::Json out;
    out["baseUrl"]      = cfg.model.baseUrl;
    out["apiKey"]       = cfg.model.apiKey;
    out["modelName"]    = cfg.model.modelName;
    out["ragDocsPaths"] = cfg.ragDocsPaths;
    return out.dump();
}

// =====================================================================
// agentxx 业务表的数据来源 (会话工作目录 / 取消查询 / 工具提示词)
// =====================================================================
// 这三项都是主程序业务概念 (会话、轮次取消、工具提示词), 不属于插件框架的
// 通用能力, 因此由 agentxx 自己的接口表对外提供:
// - 会话工作目录 / 取消查询 -> agentxx.agent.session (见 plugin_vtable_session.cpp)
// - 工具提示词 -> agentxx.agent.prompt

std::string PluginManager::sessionWorkDir(const PluginxxScopeRef* agent, std::string_view sessionId) {
    // 会话属于具体 agent: 带引用时取该挂载的 agent (主 agent 的会话可能根本没有该 sessionId)
    auto c = agentContextOf(agent);
    if (!c || !c->agentConfig) {
        return {};
    }
    if (!sessionId.empty()) {
        if (auto session = c->getSession(sessionId);
            session && !session->getWorktreeBinding().path.empty()) {
            return session->getWorktreeBinding().path;
        }
    }
    return c->agentConfig->resolvedWorkDir();
}

std::string PluginManager::sessionTempDir(const PluginxxScopeRef* agent, std::string_view sessionId) {
    // 路径只跟会话 id 有关; 带上 agent 是为了一致的"引用必须有效"约定
    auto c = agentContextOf(agent);
    if (!c) {
        return {};
    }
    return agentxx::agent::AgentContext::sessionTempDir(sessionId);
}

bool PluginManager::isSessionCanceled(const PluginxxScopeRef* agent, std::string_view sessionId) {
    if (sessionId.empty()) {
        return false;
    }
    // 插件线程/JS 线程直接问: 只读快照, 不同步等 IO
    auto snapshot = cancelSnapshotOf(agent);
    return snapshot != nullptr && snapshot->canceled(sessionId);
}

// =====================================================================
// 会话表追加成员 (agentxx.agent.session v8): 列表 / 关注 / 输入 / 取消 / 查询 / 运行
// =====================================================================
//
// 会话属于某个根: 作用域引用先落到它所在的根 (AgentHost::rootAgentIdOf), 会话运行时
// 与列表接口都挂在那个根的 AgentEndpoint 上。
// - 根会话没有登记记录: 运行时按需在端点上建 (没在跑时就是一个空运行时);
// - 派生会话 (agent 会话) 在容器的登记表里: 运行时必须在 (没在跑就是失败)。

namespace {

/// 一次会话表调用的作用域: 挂载所在根与根端点
struct SessionOpScope {
    std::shared_ptr<agent::AgentHost>     host;
    std::shared_ptr<agent::AgentEndpoint> endpoint;
    std::string                           rootAgentId;
};

/// 作用域上下文 -> 根与根端点; 失败写 `error` 并返回 false
bool resolveSessionOpScope(
    const std::shared_ptr<agent::AgentContext>& ctx,
    SessionOpScope&                             out,
    std::string&                                error
) {
    if (!ctx) {
        error = "agent reference is invalid";
        return false;
    }
    out.host = ctx->host.lock();
    if (!out.host) {
        error = "agent host is unavailable";
        return false;
    }
    auto hostEndpoint = out.host->endpoint();
    if (!hostEndpoint) {
        error = "host endpoint is unavailable";
        return false;
    }
    out.rootAgentId = out.host->rootAgentIdOf(ctx->agentId);
    out.endpoint    = out.rootAgentId.empty()
                          ? nullptr
                          : hostEndpoint->findAgentEndpoint(out.rootAgentId);
    if (!out.endpoint) {
        error = fmt::format("agent root `{}` is not mounted", out.rootAgentId);
        return false;
    }
    return true;
}

/// 会话存储根 (规则同 agent_host.cpp: 打开会话存储且算得出目录时才有)
std::string sessionStoreRootOfConfig(const agent::AgentConfig& config) {
    if (!config.enableSessionStore) {
        return {};
    }
    if (!config.sessionStoreDirectory.empty()) {
        return config.sessionStoreDirectory;
    }
    if (!config.dataDir.empty()) {
        return agent::AgentConfigStatic::getSessionsDir(config.dataDir);
    }
    return {};
}

/// 根端点所在根 agent 的会话存储根 (取不到返回空)
std::string rootSessionStoreRoot(const agent::AgentEndpoint& endpoint) {
    auto rootAgent = endpoint.agent();
    auto rootCtx   = rootAgent ? rootAgent->getContext() : nullptr;
    if (!rootCtx || !rootCtx->agentConfig) {
        return {};
    }
    return sessionStoreRootOfConfig(*rootCtx->agentConfig);
}

/// 轮次结果名字 (与 agent 会话查询的输出一致)
std::string_view turnOutcomeName(agent::SessionTurnOutcome outcome) noexcept {
    switch (outcome) {
        case agent::SessionTurnOutcome::None:
            return "none";
        case agent::SessionTurnOutcome::Completed:
            return "completed";
        case agent::SessionTurnOutcome::Canceled:
            return "canceled";
        case agent::SessionTurnOutcome::Failed:
            return "failed";
    }
    return "none";
}

/// 运行时状态文本: running / interrupted / idle
std::string sessionStateText(const agent::AgentHost& host, const agent::SessionRuntime& runtime) {
    if (runtime.stopped()) {
        return "idle";
    }
    const bool busy = runtime.turnInProgress()
                      || (runtime.queueSize() > 0 && !runtime.queueHalted());
    if (!busy) {
        return "idle";
    }
    return host.interrupts().hasPendingForSession(runtime.sessionId()) ? "interrupted"
                                                                      : "running";
}

/// 会话库里某会话的种类 (会话不在库里或取不到存储根返回空)
std::string sessionKindInStore(const agent::AgentEndpoint& endpoint, std::string_view sessionId) {
    const auto storeRoot = rootSessionStoreRoot(endpoint);
    if (storeRoot.empty()) {
        return {};
    }
    agent::SessionStore store(storeRoot, /*enableWriterLease=*/false);
    if (!store.sessionDataDirExists(sessionId)) {
        return {};
    }
    return store.metaText(sessionId, agent::session_store_detail::kMetaSessionKind);
}

/// 找会话运行时: 派生会话按登记记录 (必须在跑), 根会话取/建端点上的运行时
/// - `allowCreateRoot`: 为真时根会话没有运行时就在端点上建一个 (派生会话仍要求已在跑)
/// - 会话 id 在同一根下共用: 会话库里登记为派生会话的按派生会话处理, 不会当新的根会话打开
std::shared_ptr<agent::SessionRuntime> findSessionRuntimeForOp(
    SessionOpScope&    scope,
    const std::string& sessionId,
    bool               allowCreateRoot,
    std::string&       error
) {
    if (auto rec = scope.host->findAgentSession(sessionId)) {
        if (rec->rootAgentId != scope.rootAgentId) {
            error = fmt::format("session `{}` belongs to another agent root", sessionId);
            return nullptr;
        }
        auto runtime = scope.endpoint->findSession(sessionId);
        if (!runtime) {
            error = fmt::format("agent session `{}` is not running", sessionId);
            return nullptr;
        }
        return runtime;
    }
    if (auto runtime = scope.endpoint->findSession(sessionId)) {
        return runtime;
    }
    if (!allowCreateRoot) {
        error = fmt::format("session `{}` is not running", sessionId);
        return nullptr;
    }
    // 登记记录被回收掉的派生会话只剩会话库: 再提交输入按不在运行处理
    if (sessionKindInStore(*scope.endpoint, sessionId)
        == agent::sessionKindText(agent::SessionKind::Subagent)) {
        error = fmt::format("agent session `{}` is not running", sessionId);
        return nullptr;
    }
    auto runtime = scope.endpoint->getOrCreateSession(sessionId);
    if (!runtime) {
        error = fmt::format("session `{}` runtime is unavailable", sessionId);
    }
    return runtime;
}

/// 取对象的某个成员 (缺失或 null 返回 nullptr)
const utilxx_base::Json* jsonField(const utilxx_base::Json& obj, std::string_view key) {
    if (!obj.is_object()) {
        return nullptr;
    }
    auto it = obj.find(key);
    if (it == obj.end()) {
        return nullptr;
    }
    const auto* value = it.operator->();
    return (value == nullptr || value->is_null()) ? nullptr : value;
}

/// 读字符串字段 (缺省/null 不动 out); 类型不对写 error 并返回 false
bool readStringParam(
    const utilxx_base::Json& obj,
    std::string_view         key,
    std::string&             out,
    std::string&             error
) {
    const auto* v = jsonField(obj, key);
    if (v == nullptr) {
        return true;
    }
    if (!v->is_string()) {
        error = fmt::format("`{}` must be a string", key);
        return false;
    }
    out = v->get<std::string>();
    return true;
}

/// 读布尔字段到 optional (缺省/null 保持原值)
bool readOptionalBoolParam(
    const utilxx_base::Json& obj,
    std::string_view         key,
    std::optional<bool>&     out,
    std::string&             error
) {
    const auto* v = jsonField(obj, key);
    if (v == nullptr) {
        return true;
    }
    if (!v->is_bool()) {
        error = fmt::format("`{}` must be a boolean", key);
        return false;
    }
    out = v->get<bool>();
    return true;
}

/// 读布尔字段 (缺省保持原值)
bool readBoolParam(
    const utilxx_base::Json& obj,
    std::string_view         key,
    bool&                    out,
    std::string&             error
) {
    std::optional<bool> value;
    if (!readOptionalBoolParam(obj, key, value, error)) {
        return false;
    }
    if (value.has_value()) {
        out = *value;
    }
    return true;
}

/// 读字符串数组字段: 数组, 或内容为 JSON 数组的字符串; 缺省/null 保持原值
bool readStringArrayParam(
    const utilxx_base::Json&  obj,
    std::string_view          key,
    std::vector<std::string>& out,
    std::string&              error
) {
    const auto* raw = jsonField(obj, key);
    if (raw == nullptr) {
        return true;
    }
    utilxx_base::Json        parsed;
    const utilxx_base::Json* arr = raw;
    if (raw->is_string()) {
        try {
            parsed = utilxx_base::Json::parse(raw->get<std::string>());
        } catch (const std::exception& e) {
            error = fmt::format("`{}` is not valid JSON text: {}", key, e.what());
            return false;
        }
        arr = &parsed;
    }
    if (!arr->is_array()) {
        error = fmt::format("`{}` must be a JSON array (or its text)", key);
        return false;
    }
    for (const auto& item : *arr) {
        if (!item.is_string()) {
            error = fmt::format("`{}` must only contain strings", key);
            return false;
        }
        out.push_back(item.get<std::string>());
    }
    return true;
}

/// 读 JSON 字段 (*_json): JSON 文本按内容解析, 其它形态直接取原值; 缺省/null 保持原值
bool readJsonParam(
    const utilxx_base::Json&          obj,
    std::string_view                  key,
    std::optional<utilxx_base::Json>& out,
    std::string&                      error
) {
    const auto* raw = jsonField(obj, key);
    if (raw == nullptr) {
        return true;
    }
    if (raw->is_string()) {
        try {
            out = utilxx_base::Json::parse(raw->get<std::string>());
        } catch (const std::exception& e) {
            error = fmt::format("`{}` is not valid JSON text: {}", key, e.what());
            return false;
        }
        return true;
    }
    out = *raw;
    return true;
}

/// 解析 run_agent_session 的参数对象 -> events::RequestAgentRun
bool parseAgentRunParams(
    const std::string&   paramsJson,
    events::RequestAgentRun& req,
    std::string&         error
) {
    utilxx_base::Json params = utilxx_base::Json::object();
    if (!paramsJson.empty()) {
        try {
            params = utilxx_base::Json::parse(paramsJson);
        } catch (const std::exception& e) {
            error = fmt::format("params_json is not valid JSON: {}", e.what());
            return false;
        }
        if (!params.is_object()) {
            error = "params_json must be a JSON object";
            return false;
        }
    }
    // 未知字段直接报错: 拼错的键当场暴露, 不静默按默认值跑
    static constexpr std::string_view kKnown[] = {
        "agent_session_id",
        "agent_type",
        "message",
        "attachments",
        "session_kind",
        "enable_session_store",
        "accept_external_input",
        "messages",
        "same_context_session_id",
        "inherit",
        "model",
        "system_prompt",
        "tools_json",
        "enable_summarization",
        "keep_provided_system_message",
        "inherit_request_tools",
        "tool_execution_disabled",
        "plugin_mount_json",
        "mcp_servers_json",
        "skills_json",
        "memory_files_json",
        "rag_documents_json",
        "working_directory",
        "language",
        "permission_allow_json",
        "permission_deny_json",
        "caller_session_id",
    };
    for (const auto& [key, value] : params.items()) {
        (void)value;
        const bool known = std::any_of(
            std::begin(kKnown),
            std::end(kKnown),
            [&](std::string_view name) { return name == key; }
        );
        if (!known) {
            error = fmt::format("unknown param `{}`", key);
            return false;
        }
    }
    if (!readStringParam(params, "agent_session_id", req.agentSessionId, error)
        || !readStringParam(params, "agent_type", req.agentType, error)
        || !readStringParam(params, "message", req.message, error)
        || !readStringParam(params, "session_kind", req.sessionKind, error)
        || !readOptionalBoolParam(params, "enable_session_store", req.enableSessionStore, error)
        || !readOptionalBoolParam(params, "accept_external_input", req.acceptExternalInput, error)
        || !readJsonParam(params, "messages", req.messages, error)
        || !readStringParam(params, "same_context_session_id", req.sameContextSessionId, error)
        || !readStringParam(params, "model", req.model, error)
        || !readStringParam(params, "system_prompt", req.systemPrompt, error)
        || !readJsonParam(params, "tools_json", req.tools, error)
        || !readOptionalBoolParam(params, "enable_summarization", req.enableSummarization, error)
        || !readJsonParam(params, "plugin_mount_json", req.pluginMount, error)
        || !readStringParam(params, "working_directory", req.workingDirectory, error)
        || !readStringParam(params, "language", req.language, error)
        || !readStringParam(params, "caller_session_id", req.callerSessionId, error)) {
        return false;
    }
    if (!readBoolParam(
            params,
            "keep_provided_system_message",
            req.keepProvidedSystemMessage,
            error
        )
        || !readBoolParam(params, "inherit_request_tools", req.inheritRequestTools, error)
        || !readBoolParam(params, "tool_execution_disabled", req.toolExecutionDisabled, error)
        || !readStringArrayParam(params, "mcp_servers_json", req.mcpServers, error)
        || !readStringArrayParam(params, "skills_json", req.skills, error)
        || !readStringArrayParam(params, "memory_files_json", req.memoryFiles, error)
        || !readStringArrayParam(params, "rag_documents_json", req.ragDocuments, error)
        || !readStringArrayParam(
            params,
            "permission_allow_json",
            req.permissionAllowPaths,
            error
        )
        || !readStringArrayParam(
            params,
            "permission_deny_json",
            req.permissionDenyPaths,
            error
        )) {
        return false;
    }
    if (const auto* inherit = jsonField(params, "inherit")) {
        if (!inherit->is_object()) {
            error = "`inherit` must be a JSON object";
            return false;
        }
        agent::SubagentInherit inheritValue;
        if (!readBoolParam(*inherit, "plugins", inheritValue.plugins, error)
            || !readBoolParam(*inherit, "mcp", inheritValue.mcp, error)
            || !readBoolParam(*inherit, "skills", inheritValue.skills, error)
            || !readBoolParam(*inherit, "memory", inheritValue.memory, error)
            || !readBoolParam(*inherit, "rag", inheritValue.rag, error)) {
            return false;
        }
        req.inherit = inheritValue;
    }
    if (req.message.empty()) {
        error = "field `message` is required";
        return false;
    }
    if (req.acceptExternalInput.has_value() && !*req.acceptExternalInput) {
        error = "`accept_external_input` cannot be false: run_agent_session creates an "
                "addressable session";
        return false;
    }
    // 附件复用 user_input 的解析: 条数与单个大小限额同一份实现
    if (const auto* attachments = jsonField(params, "attachments")) {
        utilxx_base::Json inputObj = utilxx_base::Json::object();
        inputObj["text"]           = req.message;
        inputObj["attachments"]    = *attachments;
        auto parsed = agent::parseUserInputJsonValue(inputObj);
        if (!parsed.has_value()) {
            error = fmt::format("`attachments` is invalid: {}", parsed.error().message);
            return false;
        }
        req.attachments = std::move(parsed->attachments);
    }
    return true;
}

} // namespace

asio::awaitable<std::string> PluginManager::sessionList(
    const PluginxxScopeRef* agent,
    std::string             paramsJson
) {
    auto           ctx = agentContextOf(agent);
    SessionOpScope scope;
    std::string    error;
    if (!resolveSessionOpScope(ctx, scope, error)) {
        throw std::runtime_error(error);
    }
    utilxx_base::Json params = utilxx_base::Json::object();
    if (!paramsJson.empty()) {
        try {
            params = utilxx_base::Json::parse(paramsJson);
        } catch (const std::exception& e) {
            throw std::runtime_error(fmt::format("params_json is not valid JSON: {}", e.what()));
        }
        if (!params.is_object()) {
            throw std::runtime_error("params_json must be a JSON object");
        }
    }
    std::string              keyword;
    std::string              beforeId;
    std::vector<std::string> kinds;
    if (!readStringParam(params, "keyword", keyword, error)
        || !readStringParam(params, "beforeId", beforeId, error)
        || !readStringArrayParam(params, "kinds", kinds, error)) {
        throw std::runtime_error(error);
    }
    int64_t  beforeMs = 0;
    uint32_t limit    = 0;
    if (const auto* value = jsonField(params, "beforeMs")) {
        if (!value->is_number_integer()) {
            throw std::runtime_error("`beforeMs` must be an integer");
        }
        beforeMs = value->get<int64_t>();
    }
    if (const auto* value = jsonField(params, "limit")) {
        if (!value->is_number_integer()) {
            throw std::runtime_error("`limit` must be an integer");
        }
        const int64_t limitValue = value->get<int64_t>();
        if (limitValue < 0) {
            throw std::runtime_error("`limit` must not be negative");
        }
        limit = static_cast<uint32_t>(limitValue);
    }
    auto result = co_await scope.endpoint->listSessions(keyword, beforeMs, beforeId, limit, kinds);
    if (!result.ok) {
        throw std::runtime_error(
            result.error.empty() ? std::string{"session list failed"} : result.error
        );
    }
    utilxx_base::Json sessions = utilxx_base::Json::array();
    if (result.data.is_object() && result.data.contains("sessions")
        && result.data["sessions"].is_array()) {
        sessions = result.data["sessions"];
    }
    co_return sessions.dump();
}

void PluginManager::sessionFocus(
    PluginInstance*         inst,
    const PluginxxScopeRef* agent,
    std::string_view        sessionId,
    bool                    focus
) {
    if (sessionId.empty()) {
        throw std::runtime_error("session id is required");
    }
    if (inst == nullptr) {
        throw std::runtime_error("plugin instance is unavailable");
    }
    auto           ctx = agentContextOf(agent);
    SessionOpScope scope;
    std::string    error;
    if (!resolveSessionOpScope(ctx, scope, error)) {
        throw std::runtime_error(error);
    }
    auto hostEndpoint = scope.host->endpoint();
    if (!hostEndpoint) {
        throw std::runtime_error("host endpoint is unavailable");
    }
    if (focus) {
        hostEndpoint->addPluginSessionFocus(inst->name, scope.rootAgentId, std::string{sessionId});
    } else {
        hostEndpoint->removePluginSessionFocus(
            inst->name,
            scope.rootAgentId,
            std::string{sessionId}
        );
    }
}

asio::awaitable<std::string> PluginManager::sessionSubmitInput(
    const PluginxxScopeRef* agent,
    std::string             sessionId,
    std::string             inputJson
) {
    auto           ctx = agentContextOf(agent);
    SessionOpScope scope;
    std::string    error;
    if (!resolveSessionOpScope(ctx, scope, error)) {
        throw std::runtime_error(error);
    }
    if (sessionId.empty()) {
        throw std::runtime_error("session id is required");
    }
    auto parsed = agent::parseUserInputJson(inputJson);
    if (!parsed.has_value()) {
        throw std::runtime_error(parsed.error().message);
    }
    auto input = std::move(*parsed);
    if (!input.delivery.empty() && !agent::InputDelivery::known(input.delivery)) {
        throw std::runtime_error(fmt::format(
            "delivery 取值非法 '{}' (支持 next-turn/next-step/inject/collect)",
            input.delivery
        ));
    }
    auto runtime = findSessionRuntimeForOp(scope, sessionId, /*allowCreateRoot=*/true, error);
    if (!runtime) {
        throw std::runtime_error(error);
    }
    auto result = co_await runtime->submitUserInput(
        std::move(input.text),
        std::move(input.model),
        std::move(input.delivery),
        std::move(input.attachments)
    );
    if (!result.ok) {
        throw std::runtime_error(
            result.error.empty() ? std::string{"session rejected the input"} : result.error
        );
    }
    co_return result.data.is_null() ? std::string{} : result.data.dump();
}

void PluginManager::sessionCancel(const PluginxxScopeRef* agent, std::string_view sessionId) {
    auto           ctx = agentContextOf(agent);
    SessionOpScope scope;
    std::string    error;
    if (!resolveSessionOpScope(ctx, scope, error)) {
        throw std::runtime_error(error);
    }
    if (sessionId.empty()) {
        throw std::runtime_error("session id is required");
    }
    auto runtime = findSessionRuntimeForOp(
        scope,
        std::string{sessionId},
        /*allowCreateRoot=*/false,
        error
    );
    if (!runtime) {
        throw std::runtime_error(error);
    }
    if (runtime->stopped() || !runtime->turnInProgress()) {
        throw std::runtime_error(fmt::format("session `{}` is not running", sessionId));
    }
    runtime->cancelTurn();
}

std::string PluginManager::sessionQuery(const PluginxxScopeRef* agent, std::string_view sessionId) {
    auto           ctx = agentContextOf(agent);
    SessionOpScope scope;
    std::string    error;
    if (!resolveSessionOpScope(ctx, scope, error)) {
        throw std::runtime_error(error);
    }
    if (sessionId.empty()) {
        throw std::runtime_error("session id is required");
    }
    const std::string sid{sessionId};

    auto rec = scope.host->findAgentSession(sid);
    if (rec && rec->rootAgentId != scope.rootAgentId) {
        throw std::runtime_error(fmt::format("session `{}` belongs to another agent root", sid));
    }
    auto runtime = scope.endpoint->findSession(sid);

    // 冷会话 (只在会话库里): 只读查一下是否存在与标题, 不加载会话
    bool        coldExists    = false;
    std::string coldTitle;
    std::string coldAgentType;
    std::string coldKind;
    if (!runtime) {
        const auto storeRoot = rootSessionStoreRoot(*scope.endpoint);
        if (!storeRoot.empty()) {
            agent::SessionStore store(storeRoot, /*enableWriterLease=*/false);
            if (store.sessionDataDirExists(sid)) {
                const auto formatError = store.sessionFormatError(sid);
                if (!formatError.empty()) {
                    throw std::runtime_error(fmt::format(
                        "session `{}` cannot be loaded: {}",
                        sid,
                        formatError
                    ));
                }
                coldExists    = true;
                coldTitle     = store.sessionTitle(sid);
                coldAgentType = store.metaText(sid, agent::session_store_detail::kMetaAgentType);
                coldKind      = store.metaText(sid, agent::session_store_detail::kMetaSessionKind);
            }
        }
    }

    utilxx_base::Json out = utilxx_base::Json::object();
    out["sessionId"]      = sid;
    out["state"]          = "not_found";
    out["running"]        = false;
    out["queueSize"]      = int64_t{0};
    out["title"]          = std::string{};
    out["kind"]           = rec ? std::string{agent::sessionKindText(rec->sessionKind)} : std::string{};
    out["agentType"]      = rec ? rec->agentType : std::string{};
    out["lastOutcome"]    = "none";
    out["lastError"]      = std::string{};
    if (runtime) {
        out["state"]     = sessionStateText(*scope.host, *runtime);
        out["running"]   = runtime->turnInProgress();
        out["queueSize"] = static_cast<int64_t>(runtime->queueSize());
        out["title"]     = runtime->currentTitle();
        out["kind"]      = std::string{agent::sessionKindText(runtime->sessionKind())};
        out["agentType"] = runtime->agentType();
        if (auto sess = runtime->currentSession()) {
            out["lastOutcome"] = std::string{turnOutcomeName(sess->lastOutcome())};
            out["lastError"]   = sess->lastError();
        }
        return out.dump();
    }
    if (rec) {
        out["state"]     = "idle";
        out["title"]     = coldTitle;
        out["agentType"] = rec->agentType.empty() ? coldAgentType : rec->agentType;
        return out.dump();
    }
    if (coldExists) {
        out["state"]     = "idle";
        out["title"]     = coldTitle;
        out["kind"]      = coldKind;
        out["agentType"] = coldAgentType;
    }
    return out.dump();
}

asio::awaitable<std::string> PluginManager::sessionRunAgent(
    const PluginxxScopeRef* agent,
    std::string             paramsJson
) {
    auto ctx = agentContextOf(agent);
    if (!ctx) {
        throw std::runtime_error("agent reference is invalid");
    }
    events::RequestAgentRun req;
    std::string         error;
    if (!parseAgentRunParams(paramsJson, req, error)) {
        throw std::runtime_error(error);
    }
    auto host = ctx->host.lock();
    if (!host) {
        throw std::runtime_error("agent host is unavailable");
    }
    auto resp = co_await host->runAgentSession(req, ctx);
    if (resp.hasError) {
        throw std::runtime_error(
            resp.errorMessage.empty() ? std::string{"run_agent_session failed"}
                                      : resp.errorMessage
        );
    }
    utilxx_base::Json out = utilxx_base::Json::object();
    out["agentSessionId"] = resp.agentSessionId;
    out["content"]        = resp.content;
    out["canceled"]       = resp.canceled;
    out["interrupted"]    = resp.interrupted;
    co_return out.dump();
}

void PluginManager::retainCancelSnapshot(
    std::string_view agentId,
    uint64_t mountSeq,
    const std::shared_ptr<agentxx::plugin::SessionCancelSnapshot>& snapshot
) {
    if (agentId.empty()) {
        return;
    }
    std::lock_guard lock(cancelSnapshotsMutex_);
    cancelSnapshots_[std::string{agentId}] = CancelSnapshotEntry{mountSeq, snapshot};
}

void PluginManager::releaseCancelSnapshot(std::string_view agentId) {
    if (agentId.empty()) {
        return;
    }
    std::lock_guard lock(cancelSnapshotsMutex_);
    cancelSnapshots_.erase(std::string{agentId});
}

std::shared_ptr<agentxx::plugin::SessionCancelSnapshot>
    PluginManager::cancelSnapshotOf(const PluginxxScopeRef* agent) const {
    if (agent == nullptr) {
        // 空引用 = 主程序级调用: 取主 agent (弱引用 lock 本身是线程安全的)
        auto primary = primaryAgent_.lock();
        return primary ? primary->sessionCancelSnapshot : nullptr;
    }
    if (!pluginxx_scope_ref_ok(agent) || agent->id.data == nullptr || agent->id.size == 0) {
        return nullptr;
    }
    const std::string     agentId{agent->id.data, static_cast<size_t>(agent->id.size)};
    std::lock_guard       lock(cancelSnapshotsMutex_);
    auto                  it = cancelSnapshots_.find(agentId);
    if (it == cancelSnapshots_.end()) {
        return nullptr;
    }
    // seq = 0 表示不校验 (FFI / 测试自行构造引用时可用), 与 mountOf 同一规则
    if (agent->seq != 0 && it->second.mountSeq != agent->seq) {
        return nullptr;
    }
    return it->second.snapshot;
}

std::string PluginManager::getToolPromptJson(const std::string& toolName) {
    auto c = primaryAgent_.lock();
    if (!c || !c->agentConfig) {
        return {};
    }
    const auto& prompts = c->agentConfig->prompt.toolPrompt;
    auto        it      = prompts.find(toolName);
    if (it == prompts.end()) {
        return {};
    }
    utilxx_base::Json out;
    out["depict"]          = it->second.depict;
    utilxx_base::Json args = utilxx_base::Json::object();
    for (const auto& [k, v] : it->second.args) {
        args[k] = v;
    }
    out["args"] = std::move(args);
    return out.dump();
}

std::string PluginManager::toolPromptJson(std::string_view toolName) {
    return getToolPromptJson(std::string{toolName});
}

// =====================================================================
// plugins 表
// =====================================================================

std::string PluginManager::pluginsJson() {
    return listPluginsJson();
}

std::string PluginManager::pluginJson(std::string_view name) {
    return getPluginJson(std::string{name});
}

std::string PluginManager::getPluginArgsJson(PluginInstance* inst) {
    if (!inst) {
        return "{}";
    }
    return inst->args.is_object() ? inst->args.dump() : "{}";
}

std::string PluginManager::getPluginConfigPath(PluginInstance* inst) {
    if (!inst) {
        return {};
    }
    return inst->configPath;
}

} // namespace plugin
} // namespace agentxx
