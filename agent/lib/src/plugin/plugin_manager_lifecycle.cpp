/// agent 侧插件主程序 —— 业务部分 (工具/权限/图/提示词/资源) 与生命周期扩展点
///
/// 加载/启停/禁用启用/卸载/级联依赖的框架在 cxx_pluginxx
/// (见
/// [pluginxx/host/lifecycle.h](/agent/third_party/cxx_pluginxx/include/pluginxx/host/lifecycle.h)),
/// 本文件只保留:
/// 1. 实例的析构 (stop 欠账时拒绝 destroy/dlclose 的守卫);
/// 2. 管理器构造/析构与业务注册表初始化;
/// 3. 框架的主程序扩展点覆写 —— "把主程序配置类型转成插件框架加载参数"以及
///    "把业务注册(工具/权限/图/提示词/资源)移除或清空";
/// 4. agentxx 自己的查询与配置驱动加载 (list / JSON / loadConfiguredPlugins)。
#include "agentxx/plugin/plugin_graph_node.h"
#include "agentxx/plugin/plugin_manager.h"
#include "pluginxx/runtime/op_driver.h"

#include "agentxx/agent/config_static.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/resource_applier.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/feature/registry.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/plugin/plugin_framework.h"
#include "agentxx/plugin/plugin_interfaces.h"
#include "agentxx/plugin/plugin_sides.h"
#include "agentxx/util/exception.h"
#include "agentxx/verify/runtime.h"
#include "asio/as_tuple.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"

#include <algorithm>
#include <chrono>
#include <filesystem>

namespace agentxx {
namespace plugin {

const void* PLUGINXX_CALL xx_query_interface(const PluginxxHost*, const PluginxxStringView* iid);

// =====================================================================
// PluginInstance
// =====================================================================

PluginInstance::~PluginInstance() {
    if (lifecycleStopPending()) {
        // stop 从未执行：此时 destroy 会看到不完整的插件状态。析构无法“保留”
        // 对象本身，因此宁可泄漏上下文与 DSO，也不能调用插件 destroy/dlclose。
        XX_LOGE(
            "Plugin `{}` destroyed with lifecycle stop pending; keeping plugin context "
            "and DSO loaded (owner must call shutdownAsync before destruction)",
            name
        );
        return;
    }
    if (!pluginDestroyed) {
        // destroy 从未完成 (或从未执行): 插件上下文还在, dlclose 会让残留代码跳进
        // 已卸载的内存。宁可泄漏 DSO, 也不在这里强行关闭。
        XX_LOGE(
            "Plugin `{}` destroyed before its destroy entry finished; keeping plugin "
            "context and DSO loaded",
            name
        );
        return;
    }
    if (dlHandle) {
        NativeLoader::close(dlHandle);
        dlHandle = nullptr;
    }
}

// =====================================================================
// 实例的挂载记录视图
// =====================================================================

bool PluginInstance::anyMounted() const {
    for (const auto& weak : mounts) {
        auto mount = weak.lock();
        if (mount == nullptr) {
            continue;
        }
        if (const auto* entry = mount->findEntry(this); entry != nullptr && entry->mount.pluginMounted) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> PluginInstance::allToolNames() const {
    std::vector<std::string> out;
    for (const auto& weak : mounts) {
        auto mount = weak.lock();
        if (mount == nullptr) {
            continue;
        }
        if (const auto* entry = mount->findEntry(this); entry != nullptr) {
            out.insert(out.end(), entry->tools.names.begin(), entry->tools.names.end());
        }
    }
    return out;
}

std::vector<std::shared_ptr<PluginTool>> PluginInstance::allToolObjects() const {
    std::vector<std::shared_ptr<PluginTool>> out;
    for (const auto& weak : mounts) {
        auto mount = weak.lock();
        if (mount == nullptr) {
            continue;
        }
        if (const auto* entry = mount->findEntry(this); entry != nullptr) {
            out.insert(out.end(), entry->tools.objects.begin(), entry->tools.objects.end());
        }
    }
    return out;
}

std::vector<std::shared_ptr<GraphTypeSlot>> PluginInstance::allGraphSlots() const {
    std::vector<std::shared_ptr<GraphTypeSlot>> out;
    for (const auto& weak : mounts) {
        auto mount = weak.lock();
        if (mount == nullptr) {
            continue;
        }
        if (const auto* entry = mount->findEntry(this); entry != nullptr) {
            for (const auto& graph : entry->graph.nodes) {
                out.push_back(graph.slot);
            }
        }
    }
    return out;
}

// =====================================================================
// 管理器构造 / 析构
// =====================================================================

namespace {

/// 本主程序的预置形态
///
/// - `native`: 动态库插件, 由框架加载 DSO 与调生命周期入口, 接口代次对就是 C 接口那一对;
/// - `js`: 脚本形态的**预置位置**, 框架自己不实现 —— 引擎插件经 `agentxx.kind` 接管后才
///   能真正加载 (`requiresPluginAbi=false`, 代次对由登记它的运行器给)。
///   引擎没装 / 被禁用时, 加载 `kind: js` 的插件会得到"缺运行器"而不是崩。
std::vector<pluginxx::PluginxxKindSpec> buildAgentxxKindSpecs() {
    std::vector<pluginxx::PluginxxKindSpec> specs;
    pluginxx::PluginxxKindSpec              nativeSpec;
    nativeSpec.kind                = "native";
    nativeSpec.builtin             = true;
    nativeSpec.requiresPluginAbi   = true;
    nativeSpec.interfaceVersion    = PLUGINXX_API_VERSION;
    nativeSpec.minInterfaceVersion = PLUGINXX_MIN_API_VERSION;
    nativeSpec.describe            = "native library plugin (loaded by the framework)";
    specs.push_back(std::move(nativeSpec));

    pluginxx::PluginxxKindSpec scriptSpec;
    scriptSpec.kind              = "js";
    scriptSpec.builtin           = true;
    scriptSpec.requiresPluginAbi = false;
    scriptSpec.describe          = "script plugin (run by a runner plugin)";
    specs.push_back(std::move(scriptSpec));
    return specs;
}

} // namespace

PluginManager::PluginManager(
    std::weak_ptr<agentxx::agent::AgentContext> primaryAgent,
    size_t                                      workerThreads
) :
    primaryAgent_(std::move(primaryAgent)) {
    // 通用表 (capabilities / broadcasts / scheduler / tasks 等) 需要主程序数据的入口
    // 经本类取数 (见 pluginxx/host/domain_services.h): 在任何 vtable 入口被调用之前注入。
    setDomainServices(this);
    // 插件形态表: 预置 `native` 与 `js` (后者只是位置, 由引擎插件接管)
    setKindRegistry(pluginxx::PluginxxKindRegistry(buildAgentxxKindSpecs(), PLUGINXX_API_VERSION));
    // 内置广播频道: 插件加载 (start) 时就会订阅, 早于事件中心创建
    declareBuiltinBroadcasts();
    // 功能埋点: 能力声明 + 同名广播频道 (插件在 start 里就能登记实现行/订阅)
    declareAppPoints();
    // 官方能力 (不属于功能埋点的那几个): 插件只登记实现行, 声明由主程序给
    declareAppCapabilities();
    // 主 agent 的总线: 主程序发在总线上的应用话题镜像到广播频道 (插件只能订阅广播)
    if (auto primary = primaryAgent_.lock(); primary) {
        attachEventBus(primary->bus);
    }
    // 工作池与插件执行线程: 管理器构造即起 —— 插件代码与插件阻塞工作总是有地方跑,
    // 不再有“首次加载才建 / 没有就用 io 线程”的分支。
    const size_t workers = workerThreads == 0 ? kDefaultWorkerThreads : workerThreads;
    try {
        workerPool_ = std::make_shared<asio::thread_pool>(workers);
    } catch (const std::exception& e) {
        XX_LOGE("Plugin worker pool could not be created: {}", e.what());
    }
    if (pluginThread_.start("agentxx-plugin")) {
        setPluginExecutor(pluginThread_.executor());
    } else {
        XX_LOGE("Plugin executor thread could not start; plugin callbacks run on the IO thread");
    }
}

// =====================================================================
// 挂载表 (一个 agent 一个挂载)
// =====================================================================

std::vector<std::shared_ptr<PluginMount>> PluginManager::mounts() const {
    return mounts_;
}

std::shared_ptr<PluginMount> PluginManager::findMountById(std::string_view agentId) const {
    if (agentId.empty()) {
        return nullptr;
    }
    for (const auto& mount : mounts_) {
        if (mount && mount->agentId() == agentId) {
            return mount;
        }
    }
    return nullptr;
}

PluginMount* PluginManager::mountOf(const PluginxxScopeRef* ref) const {
    if (!pluginxx_scope_ref_ok(ref) || ref == nullptr) {
        return nullptr;
    }
    if (ref->id.data == nullptr || ref->id.size == 0) {
        return nullptr;
    }
    const std::string_view agentId{ref->id.data, static_cast<size_t>(ref->id.size)};
    auto                   mount = findMountById(agentId);
    if (!mount) {
        return nullptr;
    }
    // seq = 0 表示不校验 (FFI / 测试自行构造引用时可用)
    if (ref->seq != 0 && ref->seq != mount->mountSeq()) {
        return nullptr;
    }
    return mount.get();
}

std::shared_ptr<PluginMount>
    PluginManager::attachMountSync(std::shared_ptr<agentxx::agent::AgentContext> ctx) {
    if (!ctx) {
        return nullptr;
    }
    const std::string agentId = ctx->agentId.empty() ? std::string{"root"} : ctx->agentId;
    if (auto existing = findMountById(agentId); existing != nullptr) {
        return existing;
    }
    const std::string agentName = ctx->agentConfig ? ctx->agentConfig->agentName : std::string{};
    auto              mount     = std::make_shared<PluginMount>(
        shared_from_this(),
        ctx,
        agentId,
        agentName,
        nextMountSeq_++
    );
    mounts_.push_back(mount);
    // 插件线程查 `is_canceled` 用: 按 agent id 登记快照 (读侧不碰 mounts_)
    retainCancelSnapshot(agentId, mount->mountSeq(), ctx->sessionCancelSnapshot);
    // 挂载 agent 的总线: 与主 agent 同一套镜像 (多 agent 下各订阅一份, 注册表只有一份)
    attachEventBus(ctx->bus);
    // 通知型功能埋点的派发器: 建挂载就挂上并常驻 (插件靠订阅同名广播收到, 不需要登记)
    mount->ensureHookDispatch();
    return mount;
}

asio::awaitable<std::shared_ptr<PluginMount>>
    PluginManager::mountAgentAsync(std::shared_ptr<agentxx::agent::AgentContext> ctx) {
    if (!ctx) {
        co_return nullptr;
    }
    // agent 标识: 由 AgentHost / 启动方在上下文里指定; 未指定时按根 agent 处理
    const std::string agentId = ctx->agentId.empty() ? std::string{"root"} : ctx->agentId;
    auto              mount   = findMountById(agentId);
    if (mount) {
        // 同一 agent 已经在挂载表里: 只补挂新加载的实例 (幂等)
        if (mount->agentContext().get() != ctx.get()) {
            XX_LOGE(
                "agent '{}' already has plugin mounts, but the context passed in is not the same agent; refusing to mount again",
                agentId
            );
            co_return nullptr;
        }
    } else {
        const std::string agentName
            = ctx->agentConfig ? ctx->agentConfig->agentName : std::string{};
        mount = std::make_shared<PluginMount>(
            shared_from_this(),
            ctx,
            agentId,
            agentName,
            nextMountSeq_++
        );
        mounts_.push_back(mount);
        retainCancelSnapshot(agentId, mount->mountSeq(), ctx->sessionCancelSnapshot);
        mount->ensureHookDispatch();
    }

    // 逐实例驱动插件的 mount 回调 (顺序 = 实例表顺序; 单个实例失败只影响它自己)
    // 挂载范围由本 agent 的策略决定 (yaml `plugin.mount`)
    //
    // mountingDepth_ 在驱动期间 +1: 插件此时调 `runtime.mount_root` 会被拒
    // (否则每个 agent 建根一次 → 无限嵌套)
    struct MountDepthGuard {
        int& depth;

        explicit MountDepthGuard(int& d) :
            depth(d) {
            ++depth;
        }

        ~MountDepthGuard() {
            --depth;
        }
    } depthGuard{mountingDepth_};

    const auto  policy = ctx->agentConfig ? ctx->agentConfig->pluginMountPolicy
                                          : agentxx::agent::PluginMountPolicy::All;
    const auto& listed
        = ctx->agentConfig ? ctx->agentConfig->pluginMountList : std::vector<std::string>{};
    const auto& excluded
        = ctx->agentConfig ? ctx->agentConfig->overrides.pluginMountExclude : std::vector<std::string>{};
    for (const auto& [name, inst] : this->plugins_) {
        (void)name;
        if (!inst) {
            continue;
        }
        if (policy == agentxx::agent::PluginMountPolicy::None) {
            break;
        }
        if (policy == agentxx::agent::PluginMountPolicy::Listed
            && std::find(listed.begin(), listed.end(), inst->name) == listed.end()) {
            continue;
        }
        // 剔除名单两种策略都生效 (后台任务提交时用它把自己排除在外)
        if (std::find(excluded.begin(), excluded.end(), inst->name) != excluded.end()) {
            XX_LOGD(
                "agent '{}' skipped plugin '{}' (in the exclusion list)",
                mount->agentId(),
                inst->name
            );
            continue;
        }
        co_await mount->mountOneAsync(inst);
    }
    XX_LOGI(
        "agent '{}' finished mounting plugins (seq {}, {} instances)",
        mount->agentId(),
        mount->mountSeq(),
        mount->mountedCount()
    );
    co_return mount;
}

asio::awaitable<void> PluginManager::unmountAgentAsync(std::string_view agentId) {
    auto mount = findMountById(agentId);
    if (!mount) {
        co_return;
    }
    co_await mount->unmountAllAsync();
    // 派发器属于挂载: 拆挂载时一并从中间件链上摸掉
    mount->detachHookDispatch();
    std::erase(mounts_, mount);
    releaseCancelSnapshot(agentId);
    XX_LOGI("agent '{}' unmounted all plugins", mount->agentId());
    co_return;
}

asio::awaitable<void> PluginManager::unmountAllAgentsAsync() {
    auto snapshot = mounts_;
    for (const auto& mount : snapshot) {
        if (mount) {
            co_await mount->unmountAllAsync();
            mount->detachHookDispatch();
        }
    }
    mounts_.clear();
    {
        std::lock_guard lock(cancelSnapshotsMutex_);
        cancelSnapshots_.clear();
    }
    co_return;
}

asio::awaitable<bool> PluginManager::mountOneAsync(
    const std::shared_ptr<PluginMount>& mount,
    std::shared_ptr<PluginInstance>     inst
) {
    if (!mount) {
        co_return false;
    }
    co_return co_await mount->mountOneAsync(std::move(inst));
}

asio::awaitable<void> PluginManager::unmountOneAsync(
    const std::shared_ptr<PluginMount>& mount,
    std::shared_ptr<PluginInstance>     inst
) {
    if (!mount) {
        co_return;
    }
    co_await mount->unmountOneAsync(std::move(inst));
    co_return;
}

PluginMount* PluginManager::soleMount() const {
    if (mounts_.size() != 1 || !mounts_.front()) {
        return nullptr;
    }
    return mounts_.front().get();
}

std::string PluginManager::agentId() const {
    auto* mount = soleMount();
    return mount != nullptr ? mount->agentId() : std::string{};
}

uint64_t PluginManager::mountSequence() const {
    auto* mount = soleMount();
    return mount != nullptr ? mount->mountSeq() : 0;
}

std::shared_ptr<ToolRegistry> PluginManager::registry() const {
    if (auto ctx = primaryAgent_.lock(); ctx && ctx->toolRegistry) {
        return ctx->toolRegistry;
    }
    // 上下文已失效: 每次给一个新的空注册表 (不能用函数内静态对象,
    // 否则所有管理器共享同一份可变注册表)
    return std::make_shared<ToolRegistry>();
}

PluginMount::RegistrationInventory PluginManager::registrationInventory(const PluginInstance& inst
) const {
    PluginMount::RegistrationInventory out;
    for (const auto& mount : mounts_) {
        if (!mount || mount->findEntry(&inst) == nullptr) {
            continue;
        }
        const auto one           = mount->registrationInventory(inst);
        out.tools               += one.tools;
        out.permissionTools     += one.permissionTools;
        out.mcpNamespaces       += one.mcpNamespaces;
        out.eventSubscriptions  += one.eventSubscriptions;
        out.capabilities        += one.capabilities;
        out.promptKeys          += one.promptKeys;
        out.skillDirs           += one.skillDirs;
        out.memoryFiles         += one.memoryFiles;
        out.graphNodeTypes      += one.graphNodeTypes;
        out.ownsGraphDefinition  = out.ownsGraphDefinition || one.ownsGraphDefinition;
    }
    return out;
}

std::string PluginManager::graphDefinitionOwner() const {
    for (const auto& mount : mounts_) {
        if (mount && !mount->graphDefinitionOwner().empty()) {
            return mount->graphDefinitionOwner();
        }
    }
    return {};
}

std::string PluginManager::hooksJson() {
    if (auto* mount = soleMount(); mount != nullptr) {
        return mount->hooksJson();
    }
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& mount : mounts_) {
        if (mount) {
            arr.push_back(utilxx_base::Json::parse(mount->hooksJson()));
        }
    }
    return arr.dump();
}

void PluginManager::onTurnBegin() {
    for (const auto& mount : mounts_) {
        if (mount) {
            mount->onTurnBegin();
        }
    }
}

void PluginManager::onTurnEnd() {
    for (const auto& mount : mounts_) {
        if (mount) {
            mount->onTurnEnd();
        }
    }
}

void PluginManager::flushPendingCleanup() {
    for (const auto& mount : mounts_) {
        if (mount) {
            mount->flushPendingCleanup();
        }
    }
}

std::string PluginManager::listMountsJson() {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& mount : mounts_) {
        if (mount) {
            arr.push_back(mount->infoJson());
        }
    }
    return arr.dump();
}

std::string PluginManager::mountInfoJson(std::string_view agentId) {
    auto mount = findMountById(agentId);
    if (!mount) {
        return {};
    }
    return mount->infoJson().dump();
}

// =====================================================================
// 禁用/启用与挂载的关联 (框架完成 stop/start 后由本类补齐挂载动作)
// =====================================================================

asio::awaitable<void>
    PluginManager::detachInstanceFromMountsAsync(const std::shared_ptr<PluginInstance>& inst) {
    if (!inst) {
        co_return;
    }
    // 逐个挂载拆 (调插件 unmount 释放 per-agent 状态), 拆完挂载记录一并删除
    auto snapshot = mounts_;
    for (const auto& mount : snapshot) {
        if (mount) {
            co_await mount->unmountOneAsync(inst);
        }
    }
    co_return;
}

asio::awaitable<void>
    PluginManager::onInstanceDisabledAsync(const std::shared_ptr<PluginInstance>& inst) {
    // 禁用 = 所有 agent 都不再挂这个插件: 逐个挂载拆掉 (调插件 unmount 释放
    // per-agent 状态), 实例本身不销毁、不卸载; 注册已由框架的
    // detachInstanceRegistrations 移除。
    //
    // 等待期间用户又启用了它 (disable/enable 紧邻): 本次拆挂载作废 —— 启用事务
    // 会先把欠着的 unmount 补齐再重新挂载 (见 [PluginMount::mountOneAsync]),
    // 这里重复拆会把启用事务刚建的注册又摘一遍。
    if (!inst || inst->enabled) {
        co_return;
    }
    // 解释执行的形态: 先让运行器停掉脚本 (脚本自己的计时器 / 回调要一并回收),
    // 再走挂载拆除。
    co_await stopInterpretedInstance(inst);
    co_await detachInstanceFromMountsAsync(inst);
    co_return;
}

asio::awaitable<void>
    PluginManager::onInstanceUnloadingAsync(const std::shared_ptr<PluginInstance>& inst) {
    // 卸载: 实例马上要 destroy, 挂载记录必须先拆干净 —— 留在挂载上会变成
    // "实例已 Closed 但挂载记录还在", 之后谁再拆都只能报 `provider is closing`。
    // 解释执行的形态: 脚本先停 (此时实例还能被运行器代表), 再拆挂载。
    co_await stopInterpretedInstance(inst);
    co_await detachInstanceFromMountsAsync(inst);
    co_return;
}

asio::awaitable<void>
    PluginManager::onInstanceEnabledAsync(const std::shared_ptr<PluginInstance>& inst) {
    // 启用 = 重新挂到全部挂载 (agent 级注册都在插件的 mount 回调里)
    //
    // 只做"没挂就挂": 禁用时已经拆过挂载 (框架的 detachInstanceRegistrations →
    // [PluginMount::detachInstance]), 这里再拆一次会把 start 事务刚登记的注册又摘掉。
    if (!inst || !inst->enabled || mounts_.empty()) {
        co_return;
    }
    // 解释执行的形态: 脚本先重新加载, 才有内容可挂载
    if (!inst->kind.empty() && inst->kind != "native" && !inst->kindLoaded) {
        std::string reason;
        if (!co_await startInterpretedInstance(inst, reason)) {
            XX_LOGE("Plugin `{}` could not be re-enabled: {}", inst->name, reason);
            co_return;
        }
    }
    auto snapshot = mounts_;
    for (const auto& mount : snapshot) {
        if (!mount) {
            continue;
        }
        co_await mount->mountOneAsync(inst); // 幂等: 已挂载时直接返回
        if (!inst->enabled) {
            co_return; // 挂载期间又被禁用了
        }
    }
    co_return;
}

PluginManager::~PluginManager() {
    // 撤掉总线镜像订阅: 总线可能比管理器活得久 (上下文先清管理器时)
    detachEventBuses();
    // 同步卸载全部实例 (框架实现: 仍有 lease / 欠 stop 的实例保留上下文与 DSO)
    shutdownAll();
    // 网络服务自带线程: 先停掉 (它的回调不会再回到已开始拆的管理器)
    netShutdownAll();
    warnPendingCloseOnDestroy("agent");
}

// =====================================================================
// pluginxx::PluginHostLifecycle 的扩展点 (由本类覆写)
// =====================================================================

/// 生成 agent 侧实例对象
/// - 只做业务自引用 (self) 与所属管理器 (manager) 的设置;
/// - 基类自引用 (ownerSelf)、元信息/描述/路径、生命周期入口、生命周期控制块与
///   交给自己插件的 host 控制块由框架的 makeInstance 统一加载。
std::shared_ptr<PluginInstance> PluginManager::createInstance(std::string name) {
    auto inst     = std::make_shared<PluginInstance>(std::move(name));
    inst->self    = inst;
    inst->manager = shared_from_this();
    // 插件数据目录尽早解析并建好: 插件在 `start` / `mount` 里就会用到它 (经
    // get_own_info), 也便于加载失败时一眼看出路径。解析过就直接用缓存值
    (void)dataDirOfPlugin(*inst);
    return inst;
}

// =====================================================================
// 受检扩展模块（verify::ExtensionModule，对应 Lean 模型 M5Extension）
// =====================================================================

namespace {

/// 受检扩展模块 (verify::ExtensionModule) 的判定码上报: 等级 低
void reportExtensionModel(std::string_view what, std::string_view plugin, verify::Code code) {
    verify::checkf(verify::CheckLevel::Low, what, code, "plugin=`{}`", plugin);
}

} // namespace

uint64_t PluginManager::extensionBeginMount(std::string_view pluginName) {
    // 编译开关关闭: 不登记 (调用方按"没登记"处理)
    if constexpr (verify::kRuntimeChecks) {
        std::lock_guard lock(extensionMutex_);
        const uint64_t  recordId = nextExtensionRecord_++;
        // 新记录先进入运行状态（load_instance），再开第一代挂载（代次 1）
        if (const auto code = extensionModule_.load_instance(recordId); code != verify::Code::Ok) {
            reportExtensionModel("extension model load_instance", pluginName, code);
            return 0;
        }
        reportExtensionModel(
            "extension model begin_mount",
            pluginName,
            extensionModule_.begin_mount(recordId, 1)
        );
        return recordId;
    }
    return 0;
}

void PluginManager::extensionNoteRegistration(uint64_t recordId, std::string_view pluginName) {
    if constexpr (verify::kRuntimeChecks) {
        std::lock_guard lock(extensionMutex_);
        const auto*     rec = extensionModule_.find(recordId);
        if (rec == nullptr) {
            return;
        }
        if (rec->mnt != verify::MountState::Mounting) {
            // 挂载已经冻结或开始卸载之后的登记：模型会拒；产品允许（脚本运行器在挂载回调
            // 返回之后才登记工具），只记调试日志
            const auto code = extensionModule_.register_item(recordId, rec->gen);
            if (code != verify::Code::Ok) {
                XX_LOGD(
                    "Plugin `{}`: extension model refused register_item after mount: {}",
                    pluginName,
                    verify::codeName(code)
                );
            }
            return;
        }
        // 登记凭据就是这一代的代次
        reportExtensionModel(
            "extension model register_item",
            pluginName,
            extensionModule_.register_item(recordId, rec->gen)
        );
    }
}

void PluginManager::extensionSealMount(uint64_t recordId, std::string_view pluginName) {
    if constexpr (verify::kRuntimeChecks) {
        std::lock_guard lock(extensionMutex_);
        const auto*     rec = extensionModule_.find(recordId);
        if (rec == nullptr || rec->mnt != verify::MountState::Mounting) {
            return;
        }
        reportExtensionModel(
            "extension model seal",
            pluginName,
            extensionModule_.seal(recordId, rec->gen)
        );
    }
}

void PluginManager::extensionBeginUnmount(uint64_t recordId, std::string_view pluginName) {
    if constexpr (verify::kRuntimeChecks) {
        std::lock_guard lock(extensionMutex_);
        const auto*     rec = extensionModule_.find(recordId);
        if (rec == nullptr) {
            return;
        }
        if (rec->mnt != verify::MountState::Mounting && rec->mnt != verify::MountState::Active) {
            // 这一代已经吊销过（禁用路径先摘注册，插件 unmount 回调稍后再补）
            return;
        }
        reportExtensionModel(
            "extension model unmount_begin",
            pluginName,
            extensionModule_.unmount_begin(recordId, rec->gen)
        );
    }
}

void PluginManager::extensionCompleteUnmount(uint64_t recordId, std::string_view pluginName) {
    if constexpr (verify::kRuntimeChecks) {
        const auto finish = [&]() {
            std::lock_guard lock(extensionMutex_);
            const auto*     rec = extensionModule_.find(recordId);
            if (rec == nullptr || rec->mnt != verify::MountState::Unmounting) {
                return;
            }
            const auto code = extensionModule_.cleanup_complete(recordId);
            if (code == verify::Code::NotDrained) {
                // 还有插件调用在跑（租约没归零）: 按清理超时处理, 这一代隔离到最后一个租约归还
                reportExtensionModel(
                    "extension model cleanup_timeout",
                    pluginName,
                    extensionModule_.cleanup_timeout(recordId)
                );
                return;
            }
            if (code != verify::Code::Ok) {
                reportExtensionModel("extension model cleanup_complete", pluginName, code);
                return;
            }
            // 清理完成（Released）: 停止、销毁并回收记录名额
            reportExtensionModel(
                "extension model stop_instance",
                pluginName,
                extensionModule_.stop_instance(recordId)
            );
            reportExtensionModel(
                "extension model destroy_instance",
                pluginName,
                extensionModule_.destroy_instance(recordId)
            );
            const auto* after = extensionModule_.find(recordId);
            if (after != nullptr && after->inst == verify::InstState::Destroyed) {
                (void)extensionModule_.forget(recordId);
            }
        };
        finish();
        // 高等级核对: 卸载收尾之后把挂载表整表过一遍
        verifyExtensionMountsAll();
    }
}

bool PluginManager::extensionAcquireLease(uint64_t recordId, std::string_view pluginName) {
    // 编译开关关闭: 不取租约
    if constexpr (verify::kRuntimeChecks) {
        std::lock_guard lock(extensionMutex_);
        const auto*     rec = extensionModule_.find(recordId);
        if (rec == nullptr || rec->mnt != verify::MountState::Active) {
            // 没挂在冻结中的挂载上（未挂载 / 已开始卸载）: 不记租约
            return false;
        }
        const auto code = extensionModule_.acquire_lease(recordId, rec->gen);
        if (code != verify::Code::Ok) {
            reportExtensionModel("extension model acquire_lease", pluginName, code);
            return false;
        }
        return true;
    }
    return false;
}

void PluginManager::extensionReleaseLease(uint64_t recordId, std::string_view pluginName) {
    if constexpr (verify::kRuntimeChecks) {
        std::lock_guard lock(extensionMutex_);
        const auto*     rec = extensionModule_.find(recordId);
        if (rec == nullptr || rec->leases == 0) {
            return;
        }
        reportExtensionModel(
            "extension model release_lease",
            pluginName,
            extensionModule_.release_lease(recordId)
        );
        const auto* after = extensionModule_.find(recordId);
        if (after == nullptr || after->mnt != verify::MountState::Quarantined
            || after->leases != 0) {
            return;
        }
        // 隔离中的记录: 最后一个租约归还, 补记清理应答（释放）, 再停止、销毁并回收名额
        reportExtensionModel(
            "extension model receive_receipt",
            pluginName,
            extensionModule_.receive_receipt(recordId)
        );
        reportExtensionModel(
            "extension model stop_instance",
            pluginName,
            extensionModule_.stop_instance(recordId)
        );
        reportExtensionModel(
            "extension model destroy_instance",
            pluginName,
            extensionModule_.destroy_instance(recordId)
        );
        const auto* done = extensionModule_.find(recordId);
        if (done != nullptr && done->inst == verify::InstState::Destroyed) {
            (void)extensionModule_.forget(recordId);
        }
    }
}

/// 移除实例的业务注册: 让本实例从**全部挂载**上摘掉
///
/// 禁用 / 卸载路径进入这里: 只移除主程序侧生效的注册, 保留每个挂载上的记录
/// (启用时插件会在自己的 mount 回调里重新登记);
/// 事件订阅与能力声明的撤销属通用部分, 由框架的 detachAll 处理。
void PluginManager::detachDomainRegistrations(PluginInstance* inst) {
    if (!inst) {
        return;
    }
    // 运行时对象也属"本实例在主程序侧的注册": 触发器/定时器/通道/根一并回收
    // (禁用后插件不再驱动那个会话, 留着只会继续跑; 启用时插件在自己的 start 里
    // 重新挂根, 与其它注册项的建回方式一致)
    releaseRuntimeOfOwner(inst->name);
    // 网络资源同样跟着实例: 服务与连接关掉, 未完成请求按"已取消"结算
    netShutdownPlugin(inst->name);
    // 广播频道也按属主回收: 插件 disabled/卸载后没人再发布, 留着只会让
    // 订阅方一直等一个不会变的旧值 (启用时插件在自己的 mount 里重新声明)
    if (auto registry = broadcasts()) {
        registry->removeChannelsOwnedBy(inst->name);
    }
    const std::string owner = "plugin:" + inst->name;
    for (const auto& mount : mounts_) {
        if (!mount) {
            continue;
        }
        // 功能埋点: 按真实归属清掉本实例产出的值缓存与它留下的置空标记
        if (auto ctx = mount->agentContext(); ctx && ctx->features) {
            ctx->features->invalidateCachesOf(owner);
        }
        mount->detachInstance(inst);
    }
}

/// 移除实例专属资源的所有权: 各挂载资源应用器上的启用标记与广播订阅 (派发器属于具体
/// 挂载且与插件无关, 由 [PluginMount::detachHookDispatch] 在拆挂载时移除)
void PluginManager::detachDomainOwnedResources(PluginInstance* inst) {
    if (!inst) {
        return;
    }
    for (const auto& mount : mounts_) {
        if (!mount) {
            continue;
        }
        if (auto ctx = mount->agentContext(); ctx && ctx->resourceApplier) {
            ctx->resourceApplier->setOwnerEnabled(inst->name, false);
        }
    }
}

/// 清空"由插件 start 事务重新声明"的业务记录 (各挂载上的注册记录)
/// - 通用记录 (事件订阅/能力声明) 由框架的 clearPluginOwnedRegistrations 清空;
/// - stop 成功后调用, 避免下次 start 在旧记录上重复累积。
void PluginManager::clearDomainRegistrations(PluginInstance* inst) {
    if (!inst) {
        return;
    }
    for (const auto& mount : mounts_) {
        if (mount) {
            mount->clearInstanceRecords(inst);
        }
    }
}

/// 卸载时释放实例级资源: 各挂载上的工具对象 + 清单资源所有权 + 运行时对象
void PluginManager::releaseInstanceResources(PluginInstance& inst) {
    // 运行时对象 (根/通道/触发器/定时器) 按实例名整批回收: 不依赖插件在 stop 里主动清理
    releaseRuntimeOfOwner(inst.name);
    for (const auto& mount : mounts_) {
        if (!mount) {
            continue;
        }
        mount->releaseInstanceInstances(inst);
        if (auto ctx = mount->agentContext(); ctx && ctx->resourceApplier) {
            ctx->resourceApplier->removeAllOwned(inst.name);
        }
    }
}

/// 启用状态变化通知: 同步各挂载资源应用器上的启用标记
void PluginManager::onInstanceEnabledChanged(PluginInstance& inst, bool enabled) {
    for (const auto& mount : mounts_) {
        if (!mount) {
            continue;
        }
        if (auto ctx = mount->agentContext(); ctx && ctx->resourceApplier) {
            ctx->resourceApplier->setOwnerEnabled(inst.name, enabled);
        }
    }
}

/// 实例加载完成: 解析插件侧的挂载/卸载入口 (`agentxx_agent_plugin_{mount,unmount}`)
///
/// - 两个符号都是**可选能力**: 缺失说明本插件不提供 agent 侧能力,
///   它的 `start` 里也不应该注册任何 agent 级实体 (会被 `ERROR_NO_AGENT` 拒);
/// - 内置插件由框架下发的 `PluginxxBuiltinInfo` 直接给出函数指针
///   (合并编译时符号已改名, 不能按名查找)。
void PluginManager::onInstanceLoaded(PluginInstance& inst) {
    inst.mountFn   = nullptr;
    inst.unmountFn = nullptr;

    if (inst.dlHandle) {
        std::string symErr;
        void*       mountSym
            = pluginxx::NativeLoader::sym(inst.dlHandle, AGENTXX_AGENT_PLUGIN_SYMBOL_MOUNT, symErr);
        symErr.clear();
        void* unmountSym = pluginxx::NativeLoader::sym(
            inst.dlHandle,
            AGENTXX_AGENT_PLUGIN_SYMBOL_UNMOUNT,
            symErr
        );
        inst.mountFn   = reinterpret_cast<AgentxxPluginAgentMountFn>(mountSym);
        inst.unmountFn = reinterpret_cast<AgentxxPluginAgentUnmountFn>(unmountSym);
        return;
    }

    // 内置插件: 按名查内置描述
    uint64_t                   count = 0;
    const PluginxxBuiltinInfo* table = get_builtin_plugins(&count);
    for (uint64_t i = 0; i < count; ++i) {
        const auto& entry = table[i];
        if (entry.name.data == nullptr) {
            continue;
        }
        if (std::string_view{entry.name.data, static_cast<size_t>(entry.name.size)} != inst.name) {
            continue;
        }
        inst.mountFn   = reinterpret_cast<AgentxxPluginAgentMountFn>(entry.mount);
        inst.unmountFn = reinterpret_cast<AgentxxPluginAgentUnmountFn>(entry.unmount);
        break;
    }
}

// =====================================================================
// 加加载口 (旧签名 → 插件框架加载参数)
// =====================================================================

namespace {

/// 主程序插件配置 → 插件框架加载参数 (框架只认 args 与 configPath 两个字段)
void toLoadOptions(
    const agentxx::agent::PluginConfig* cfg,
    pluginxx::PluginLoadOptions&        options,
    bool&                               hasOptions
) {
    hasOptions = (cfg != nullptr);
    if (cfg) {
        options.args       = cfg->args;
        options.configPath = cfg->configPath;
    }
}

/// 记录加载耗时与进程级注册计数
///
/// 在加载入口收尾时调用: 写回 [PluginInstance::loadMs] 并把"加载完成后到底注册了
/// 什么"打到日志 —— 此时还没有任何挂载, 因此只可能有事件订阅/能力这类进程级登记;
/// agent 级注册 (工具/图/资源/事件订阅) 在插件 `mount` 回调里才发生。
void notePluginLoaded(
    const std::shared_ptr<PluginInstance>& inst,
    std::chrono::steady_clock::time_point  begin
) {
    if (!inst) {
        return;
    }
    inst->loadMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now() - begin
    )
                                             .count());
    XX_LOGI(
        "Plugin `{}` loaded in {} ms: events={} capabilities={} mount={} (enable={})",
        inst->name,
        inst->loadMs,
        inst->subscriptions.size(),
        inst->capabilityRegistrations.size(),
        inst->mountFn != nullptr,
        inst->enabled.load()
    );
}

/// 加载失败后记一句"怎么改"的建议
/// - 插件框架日志已经说明"哪一步失败了"; 这里补的是"照什么改" (路径/清单/导出符号),
///   只在失败路径调用, 正常加载不产生额外开销
/// - 加载失败本身不是错误用法 (例如插件只是没装), 因此按 WARN 记录
void logLoadAdvice(const PluginManager& mgr, std::string_view path) {
    const auto advice = mgr.diagnosePluginPath(path);
    if (!advice.empty()) {
        XX_LOGW("Plugin load failed: {}", advice);
    }
}

} // namespace

std::string PluginManager::diagnosePluginPath(std::string_view path) const {
    namespace fs = std::filesystem;
    const std::string pathStr{path};
    if (pathStr.empty()) {
        return "插件 path 为空: 在 agentxx-config.yaml 的 plugin.list[].path 里写插件目录、"
               "动态库路径或 builtin://<name>";
    }

    if (isBuiltinScheme(pathStr)) {
        const auto builtinName = parseBuiltinName(pathStr);
        if (builtinName.empty()) {
            return "builtin:// 后面没有插件名: 写法应为 builtin://<name> (如 builtin://agentxx_math)";
        }
        if (!findBuiltinPlugin(builtinName)) {
            return fmt::format(
                "内置注册表里没有插件 `{}`: 检查名字拼写, 或确认该插件参与了本次构建"
                "(内置插件以静态库形式合并进主程序, 见 plugins.md)",
                builtinName
            );
        }
        if (!findBuiltinManifest(builtinName)) {
            return fmt::format(
                "内置插件 `{}` 没有清单: 该插件未参与内置清单收集 (plugins/<name>/plugin.yaml)",
                builtinName
            );
        }
        return {};
    }

    std::error_code ec;
    fs::path        p{utilxx_base::utf8ToPath(pathStr)};
    if (!fs::exists(p, ec)) {
        return fmt::format(
            "插件路径不存在: `{}` (相对路径按进程当前工作目录解析; 安装布局一般在 "
            "<可执行文件目录>/plugins/<name>)",
            pathStr
        );
    }

    std::string libPath;
    if (fs::is_directory(p, ec)) {
        const auto manifestPath = p / "plugin.yaml";
        if (!fs::exists(manifestPath, ec)) {
            return fmt::format(
                "插件目录 `{}` 下没有 plugin.yaml: 清单至少要写 name 与 entry "
                "(entry 指向 agent 侧动态库文件名; 见 plugins.md 的清单字段)",
                pathStr
            );
        }
        std::string              manifestName, manifestEntry;
        std::vector<std::string> depends, optionalDepends;
        PluginManifestResources  resources;
        PluginManifestInterfaces interfaces;
        if (!parsePluginManifest(
                p,
                manifestName,
                manifestEntry,
                depends,
                optionalDepends,
                &resources,
                &interfaces
            )) {
            return fmt::format(
                "plugin.yaml 解析失败或不完整: `{}` (检查 YAML 语法缩进与 name/entry 字段; "
                "解析失败时加载会被拒绝且不产生任何注册)",
                manifestPath.string()
            );
        }
        libPath = resolvePluginEntryPath(p, manifestEntry);
        if (!fs::exists(utilxx_base::utf8ToPath(libPath), ec)) {
            const auto fallback = p / manifestName;
            return fmt::format(
                "清单 entry `{}` 指向的库文件不存在: `{}` (该目录下应放插件动态库, "
                "如 `{}` + 平台后缀)",
                manifestEntry,
                libPath,
                fallback.string()
            );
        }
    } else {
        libPath = pathStr;
    }

    // 导出符号检查: 缺少入口符号是"插件编译方式不对"的最常见原因,
    // 这里直接把缺哪个符号、应该怎么导出说清楚 (短暂打开库文件后立即关闭)
    std::string openErr;
    void*       handle = pluginxx::NativeLoader::open(libPath, openErr);
    if (!handle) {
        return fmt::format("无法打开插件动态库 `{}`: {}", libPath, openErr);
    }
    std::vector<std::string> missing;
    {
        std::string symErr;
        if (!pluginxx::NativeLoader::sym(
                handle,
                std::string{AGENTXX_AGENT_PLUGIN_SYMBOL_CREATE}.c_str(),
                symErr
            )) {
            missing.push_back(std::string{AGENTXX_AGENT_PLUGIN_SYMBOL_CREATE});
        }
        symErr.clear();
        if (!pluginxx::NativeLoader::sym(
                handle,
                std::string{AGENTXX_AGENT_PLUGIN_SYMBOL_STOP}.c_str(),
                symErr
            )) {
            missing.push_back(std::string{AGENTXX_AGENT_PLUGIN_SYMBOL_STOP});
        }
        symErr.clear();
        if (!pluginxx::NativeLoader::sym(
                handle,
                std::string{AGENTXX_AGENT_PLUGIN_SYMBOL_DESTROY}.c_str(),
                symErr
            )) {
            missing.push_back(std::string{AGENTXX_AGENT_PLUGIN_SYMBOL_DESTROY});
        }
    }
    pluginxx::NativeLoader::close(handle);

    if (!missing.empty()) {
        std::string list;
        for (size_t i = 0; i < missing.size(); ++i) {
            list += (i == 0 ? "" : ", ") + missing[i];
        }
        return fmt::format(
            "动态库 `{}` 缺少主程序入口符号: {} (插件必须导出 create/destroy/start/stop 五个入口; "
            "C++ 插件用 AGENTXX_AGENT_PLUGIN_EXPORT 宏一次生成, 手写 create/destroy 的用 "
            "AGENTXX_AGENT_PLUGIN_LIFECYCLE_EXPORT 补 start/stop; 另外检查导出白名单是否把入口"
            "符号也隐藏了)",
            libPath,
            list
        );
    }
    // 静态检查都通过 (路径/清单/入口库/导出符号), 但加载仍失败: 最常见的原因是
    // 插件编译时的 API 代次低于主程序要求 (代次不匹配的插件会在 get_info 阶段被拒)
    return fmt::format(
        "静态检查均通过 (路径/清单/入口库/导出符号): 若加载仍失败, 多为插件与主程序的 "
        "API 代次不匹配 —— 插件需要按 API v{} 重新编译 (当前主程序要求 >= v{})",
        PLUGINXX_API_VERSION,
        PLUGINXX_MIN_API_VERSION
    );
}

asio::awaitable<std::shared_ptr<PluginInstance>> PluginManager::loadNativeAsync(
    std::string                             path,
    const agentxx::agent::PluginConfig*     cfg,
    bool                                    skipMissingEntry,
    const plugin::PluginManifestResources&  resources,
    const plugin::PluginManifestInterfaces& interfaces
) {
    const auto                  begin = std::chrono::steady_clock::now();
    pluginxx::PluginLoadOptions options;
    bool                        hasOptions = false;
    toLoadOptions(cfg, options, hasOptions);
    auto inst = co_await pluginxx::PluginHostLifecycle<PluginInstance>::loadNativeAsync(
        std::move(path),
        hasOptions ? &options : nullptr,
        skipMissingEntry,
        resources,
        interfaces
    );
    notePluginLoaded(inst, begin);
    if (!inst && !skipMissingEntry) {
        logLoadAdvice(*this, path);
    }
    co_return inst;
}

asio::awaitable<std::shared_ptr<PluginInstance>> PluginManager::loadBuiltinAsync(
    std::string                             name,
    std::string                             path,
    std::vector<std::string>                depends,
    std::vector<std::string>                optionalDepends,
    const agentxx::agent::PluginConfig*     cfg,
    const plugin::PluginManifestResources&  resources,
    const plugin::PluginManifestInterfaces& interfaces
) {
    const auto                  begin = std::chrono::steady_clock::now();
    pluginxx::PluginLoadOptions options;
    bool                        hasOptions = false;
    toLoadOptions(cfg, options, hasOptions);
    const std::string pathForAdvice = path;
    auto inst = co_await pluginxx::PluginHostLifecycle<PluginInstance>::loadBuiltinAsync(
        std::move(name),
        std::move(path),
        std::move(depends),
        std::move(optionalDepends),
        hasOptions ? &options : nullptr,
        resources,
        interfaces
    );
    notePluginLoaded(inst, begin);
    if (!inst) {
        logLoadAdvice(*this, pathForAdvice);
    }
    co_return inst;
}

asio::awaitable<std::shared_ptr<PluginInstance>> PluginManager::loadPluginAsync(
    std::string                         path,
    const agentxx::agent::PluginConfig* cfg,
    bool                                skipMissingEntry
) {
    const auto                  begin = std::chrono::steady_clock::now();
    pluginxx::PluginLoadOptions options;
    bool                        hasOptions = false;
    toLoadOptions(cfg, options, hasOptions);
    const std::string pathForAdvice = path;
    // 端声明 (清单 `sides`): 只服务 client 的插件不在 agent 侧加载, 不必打开动态库
    bool declaredClientAlso   = false; // 清单同时声明了 client 端 (加载后核对入口)
    bool declaredAgentSide    = false; // 清单显式声明了 agent 端 (缺入口算错误)
    std::string manifestLabel = path;
    if (isBuiltinScheme(path)) {
        const std::string             btName = parseBuiltinName(path);
        std::string                   dummyName, dummyEntry;
        std::vector<std::string>      depends, optionalDepends;
        pluginxx::PluginManifestSides manifestSides;
        if (!btName.empty()
            && parseBuiltinManifest(
                btName,
                dummyName,
                dummyEntry,
                depends,
                optionalDepends,
                nullptr,
                nullptr,
                nullptr,
                nullptr,
                nullptr,
                nullptr,
                &manifestSides
            )) {
            manifestLabel            = btName;
            const auto declaredSides = parsePluginDeclaredSides(manifestSides, btName);
            if (declaredSides.declared && !declaredSides.agent) {
                XX_LOGI(
                    "Plugin `{}` skipped on agent side: manifest `sides` does not include agent",
                    btName
                );
                co_return nullptr;
            }
            declaredAgentSide = declaredSides.declared && declaredSides.agent;
        }
    }
    // 形态分流: 清单声明了非 `native` 的 kind 时不碰动态库, 交给运行器插件接手
    if (!isBuiltinScheme(path)) {
        std::error_code ec;
        if (std::filesystem::is_directory(utilxx_base::utf8ToPath(path), ec)) {
            std::string                   name, entry, manifestKind;
            std::vector<std::string>      depends, optionalDepends;
            pluginxx::PluginManifestSides manifestSides;
            if (parsePluginManifest(
                    utilxx_base::utf8ToPath(path),
                    name,
                    entry,
                    depends,
                    optionalDepends,
                    nullptr,
                    nullptr,
                    &manifestKind,
                    nullptr,
                    nullptr,
                    nullptr,
                    &manifestSides
                )) {
                manifestLabel            = name.empty() ? path : name;
                const auto declaredSides = parsePluginDeclaredSides(manifestSides, manifestLabel);
                if (declaredSides.declared && !declaredSides.agent) {
                    XX_LOGI(
                        "Plugin `{}` skipped on agent side: manifest `sides` does not include "
                        "agent",
                        manifestLabel
                    );
                    co_return nullptr;
                }
                declaredClientAlso = declaredSides.declared && declaredSides.client;
                declaredAgentSide  = declaredSides.declared && declaredSides.agent;
                if (!manifestKind.empty() && manifestKind != "native") {
                    auto inst = co_await loadInterpretedAsync(path, manifestKind, cfg);
                    if (!inst && !skipMissingEntry) {
                        logLoadAdvice(*this, pathForAdvice);
                    }
                    if (inst && !mounts_.empty()) {
                        auto snapshot = mounts_;
                        for (const auto& mount : snapshot) {
                            if (mount) {
                                co_await mount->mountOneAsync(inst);
                            }
                        }
                    }
                    co_return inst;
                }
            }
        }
    }
    // 清单显式声明了 agent 端时, 缺 agent 入口属于清单与库对不上: 按失败处理, 不当作
    // "另一端的插件"静默跳过
    const bool allowSkipMissingEntry = skipMissingEntry && !declaredAgentSide;
    auto       inst = co_await pluginxx::PluginHostLifecycle<PluginInstance>::loadPluginAsync(
        std::move(path),
        hasOptions ? &options : nullptr,
        allowSkipMissingEntry
    );
    notePluginLoaded(inst, begin);
    if (!inst && !allowSkipMissingEntry) {
        logLoadAdvice(*this, pathForAdvice);
    }
    // 清单写了 client 端入口, 库里却找不到: 清单与库对不上, 记一条警告 (以库为准)
    if (inst && declaredClientAlso && inst->dlHandle != nullptr) {
        std::string symErr;
        if (pluginxx::NativeLoader::sym(
                inst->dlHandle,
                std::string{AGENTXX_CLIENT_PLUGIN_SYMBOL_CREATE}.c_str(),
                symErr
            )
            == nullptr) {
            XX_LOGW(
                "Plugin `{}` manifest `sides` includes client, but the library exports no {} "
                "({})",
                manifestLabel,
                std::string{AGENTXX_CLIENT_PLUGIN_SYMBOL_CREATE},
                symErr
            );
        }
    }
    // 已经建立挂载时, 运行期新加载的插件直接挂到这些 agent 上
    // (先加载后挂载的正常路径由 init 的 `plugin_mount` 步骤统一驱动)
    if (inst && !mounts_.empty()) {
        auto snapshot = mounts_;
        for (const auto& mount : snapshot) {
            if (mount) {
                co_await mount->mountOneAsync(inst);
            }
        }
    }
    co_return inst;
}

// =====================================================================
// 查询
// =====================================================================

namespace {

/// 与 agent 无关的清单字段 (加载元信息 + 进程级登记)
void fillInstanceView(PluginManager::PluginListView& view, const PluginInstance& inst) {
    view.name                  = inst.name;
    view.version               = inst.version;
    view.description           = inst.description;
    view.path                  = inst.path;
    view.configPath            = inst.configPath;
    view.enabled               = inst.enabled;
    view.inflight              = inst.lifetime ? inst.lifetime->leaseCount() : 0;
    view.depends               = inst.depends;
    view.optionalDepends       = inst.optionalDepends;
    view.requiredInterfaces    = inst.interfaces.require;
    view.optionalInterfaces    = inst.interfaces.optional;
    view.userDisabled          = inst.userDisabled;
    view.blockedByDependencies = inst.blockedByDependencies;
    view.loadMs                = inst.loadMs;
    view.eventSubCount         = inst.subscriptions.size();
    view.manifestResourceCount = inst.manifestResources.entries.size();
    for (const auto& cap : inst.capabilityRegistrations) {
        view.capabilities.push_back(cap.name);
    }
}

/// 把一个挂载上的计数并入清单行 (没有该挂载的记录 = 跳过)
void mergeMountView(
    PluginManager::PluginListView& view,
    const PluginMount&             mount,
    const PluginInstance&          inst
) {
    const auto* entry = mount.findEntry(&inst);
    if (entry == nullptr) {
        return;
    }
    view.mountedAgents.push_back(mount.agentId());
    for (const auto& name : entry->tools.names) {
        if (std::find(view.tools.begin(), view.tools.end(), name) == view.tools.end()) {
            view.tools.push_back(name);
        }
    }
    view.graphNodeCount      += entry->graph.nodes.size();
    view.permissionToolCount += entry->permissions.tools.size();
    const auto inventory      = mount.registrationInventory(inst);
    view.registrationTotal   += inventory.total();
    view.promptKeyCount      += inventory.promptKeys;
    view.skillDirCount       += inventory.skillDirs;
    view.memoryFileCount     += inventory.memoryFiles;
    view.mcpNamespaceCount   += inventory.mcpNamespaces;
    view.ownsGraphDefinition  = view.ownsGraphDefinition || inventory.ownsGraphDefinition;
}

} // namespace

std::vector<PluginManager::PluginListView> PluginManager::list() const {
    std::vector<PluginListView> out;
    out.reserve(plugins_.size());
    for (const auto& [name, inst] : plugins_) {
        (void)name;
        if (!inst) {
            continue;
        }
        PluginListView view;
        fillInstanceView(view, *inst);
        for (const auto& mount : mounts_) {
            if (mount) {
                mergeMountView(view, *mount, *inst);
            }
        }
        view.mountCount = view.mountedAgents.size();
        out.push_back(std::move(view));
    }
    return out;
}

std::vector<PluginManager::PluginListView> PluginManager::listForMount(const PluginMount& mount
) const {
    std::vector<PluginListView> out;
    for (const auto& [name, inst] : plugins_) {
        (void)name;
        if (!inst || mount.findEntry(inst.get()) == nullptr) {
            continue;
        }
        PluginListView view;
        fillInstanceView(view, *inst);
        mergeMountView(view, mount, *inst);
        view.mountCount = view.mountedAgents.size();
        out.push_back(std::move(view));
    }
    return out;
}

std::string PluginManager::listPluginsJson() {
    auto              views = list();
    utilxx_base::Json arr   = utilxx_base::Json::array();
    for (const auto& v : views) {
        utilxx_base::Json item;
        item["name"]                = v.name;
        item["version"]             = v.version;
        item["description"]         = v.description;
        item["path"]                = v.path;
        item["config"]              = v.configPath;
        item["enabled"]             = v.enabled;
        item["tools"]               = v.tools;
        item["capabilities"]        = v.capabilities;
        item["depends"]             = v.depends;
        item["optional_depends"]    = v.optionalDepends;
        item["required_interfaces"] = v.requiredInterfaces;
        item["optional_interfaces"] = v.optionalInterfaces;
        // 挂载情况 (进程一份实例, 可以挂到多个 agent 上; 也为 0 表示尚未挂载)
        item["mount_count"]  = v.mountCount;
        item["mount_agents"] = v.mountedAgents;
        arr.push_back(std::move(item));
    }
    return arr.dump();
}

std::string PluginManager::getPluginJson(const std::string& name) {
    auto inst = find(name);
    if (!inst) {
        return {};
    }
    utilxx_base::Json item;
    item["name"]        = inst->name;
    item["version"]     = inst->version;
    item["description"] = inst->description;
    item["path"]        = inst->path;
    item["config"]      = inst->configPath;
    // 插件数据目录 (`{data_dir}/plugins/data/{插件 id}/`; 没配 data_dir 时为空)
    item["dataDir"] = dataDirOfPlugin(*inst);
    item["enabled"] = inst->enabled.load();
    // 工具按挂载汇总 (与 listPluginsJson 同一来源: 实例本身的只读视图不带工具)
    PluginListView view;
    fillInstanceView(view, *inst);
    for (const auto& mount : mounts_) {
        if (mount) {
            mergeMountView(view, *mount, *inst);
        }
    }
    item["tools"]               = view.tools;
    item["depends"]             = inst->depends;
    item["optional_depends"]    = inst->optionalDepends;
    item["required_interfaces"] = inst->interfaces.require;
    item["optional_interfaces"] = inst->interfaces.optional;
    utilxx_base::Json caps      = utilxx_base::Json::array();
    for (const auto& c : inst->capabilityRegistrations) {
        caps.push_back(c.name);
    }
    item["capabilities"] = std::move(caps);
    return item.dump();
}

// =====================================================================
// 配置驱动加载 (agentxx 自有: 输入是主程序配置条目, 与插件框架加载参数解耦)
// =====================================================================

asio::awaitable<void>
    PluginManager::loadConfiguredPlugins(const std::vector<agentxx::agent::PluginConfig>& plugins) {
    namespace fs = std::filesystem;

    struct SortItem {
        std::string                         name;
        std::vector<std::string>            depends;
        const agentxx::agent::PluginConfig* cfg = nullptr;
        std::string                         path;
    };

    std::vector<SortItem> items;
    items.reserve(plugins.size());

    for (const auto& pc : plugins) {
        if (!pc.enabled) {
            continue;
        }
        // 配置 `sides` 不含 agent 端: 本管理器只支持 agent 端, 交集为空 → 不加载
        // (生效端 = 当前主程序支持的端 ∩ 插件清单声明的端 ∩ 配置声明的端)
        if (!pc.sides.agent) {
            XX_LOGI(
                "Plugin `{}` skipped on agent side: config `sides` does not include agent",
                pc.path
            );
            continue;
        }
        SortItem it;
        it.path = pc.path;
        it.cfg  = &pc;
        // 内置简写: builtin://<name> 直接以 name 作为标识
        // 优先内嵌清单取 depends, 回退文件系统
        if (isBuiltinScheme(pc.path)) {
            it.name = parseBuiltinName(pc.path);
            std::string              dummyName, dummyEntry;
            std::vector<std::string> optionalDepends;
            PluginManifestResources  resources;
            PluginManifestInterfaces interfaces;
            if (parseBuiltinManifest(
                    it.name,
                    dummyName,
                    dummyEntry,
                    it.depends,
                    optionalDepends,
                    &resources,
                    &interfaces
                )) {
                // 内嵌清单命中, 依赖已填入 it.depends
            } else {
                // 跨平台探测: exe 目录优先, 回退 cwd
                std::vector<std::filesystem::path> bases;
                {
                    auto exeDir = getExecutableDirPath();
                    if (!exeDir.empty()) {
                        bases.push_back(exeDir);
                    }
                }
                bases.push_back(std::filesystem::current_path());
                for (auto& base : bases) {
                    auto probe = base / "plugins" / it.name / "plugin.yaml";
                    if (std::filesystem::exists(probe)) {
                        if (parsePluginManifest(
                                probe.parent_path(),
                                dummyName,
                                dummyEntry,
                                it.depends,
                                optionalDepends,
                                &resources,
                                &interfaces
                            )) {
                            break;
                        }
                    }
                }
            }
        } else {
            fs::path        p(pc.path);
            std::error_code ec;
            if (fs::is_directory(p, ec)) {
                std::string              manifestName, manifestEntry;
                std::vector<std::string> optionalDepends;
                PluginManifestResources  resources;
                PluginManifestInterfaces interfaces;
                if (parsePluginManifest(
                        p,
                        manifestName,
                        manifestEntry,
                        it.depends,
                        optionalDepends,
                        &resources,
                        &interfaces
                    )) {
                    it.name = manifestName;
                } else {
                    it.name = pluginNameFromPath(pc.path);
                }
            } else {
                it.name = pluginNameFromPath(pc.path);
            }
        }
        items.push_back(std::move(it));
    }

    auto ordered = topoSortPlugins(std::move(items));

    if constexpr (verify::kRuntimeChecks) {
        // 受检扩展模块（verify::ExtensionModule）：核对依赖顺序
        // - 每条边（依赖方 → 被依赖方）的被依赖方都要排在前面；有环或缺项返回 Cycle
        // - 节点号 = 排好后的位置 + 1
        std::vector<uint32_t> order;
        order.reserve(ordered.size());
        for (size_t i = 0; i < ordered.size(); ++i) {
            order.push_back(static_cast<uint32_t>(i + 1));
        }
        std::vector<std::pair<uint32_t, uint32_t>> edges;
        for (size_t i = 0; i < ordered.size(); ++i) {
            for (const auto& dep : ordered[i].depends) {
                for (size_t j = 0; j < ordered.size(); ++j) {
                    if (ordered[j].name != dep) {
                        continue;
                    }
                    edges.emplace_back(
                        static_cast<uint32_t>(i + 1),
                        static_cast<uint32_t>(j + 1)
                    );
                    break;
                }
            }
        }
        verify::check(
            verify::CheckLevel::Low,
            "extension model check_dependencies",
            "plugin load order",
            verify::check_dependencies(edges, order)
        );
    }

    for (const auto& it : ordered) {
        if (it.name.empty()) {
            continue;
        }
        if (plugins_.count(it.name) > 0) {
            continue;
        }
        co_await loadPluginAsync(it.path, it.cfg, /*skipMissingEntry=*/true);
    }
}

} // namespace plugin
} // namespace agentxx
