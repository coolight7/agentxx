///
/// 挂载的生命周期: 建立挂载 (逐实例驱动插件 `mount`)、拆挂载 (驱动 `unmount` 并按
/// 记录撤销本 agent 上的实体)、清单资源的应用与撤销、以及挂载级诊断。
///
/// - 一个 agent 一个挂载 ([PluginMount]), 同进程里可以有多个;
/// - 全部动作只在主程序 io 线程执行 (注册入口由 vtable 层投递, 插件回调由主程序驱动);
/// - 撤销顺序固定 (见 [PluginMount::revokeEntry]): 先断广播订阅与资源, 再恢复图定义、
///   摘注册, 最后摘工具 —— 单一栈式回滚会漏掉类别之间的先后依赖。
#include "agentxx/plugin/plugin_mount.h"

#include "agentxx/agent/config_static.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/resource_applier.h"
#include "agentxx/feature/registry.h"
#include "agentxx/event/hub.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/plugin/plugin_graph_node.h"
#include "agentxx/plugin/plugin_command_port.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/util/exception.h"
#include "agentxx/verify/runtime.h"
#include "asio/this_coro.hpp"
#include "fmt/format.h"
#include "pluginxx/runtime/op_driver.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <algorithm>

namespace agentxx {
namespace plugin {

// =====================================================================
// 构造 / 析构
// =====================================================================

PluginMount::PluginMount(
    std::shared_ptr<PluginManager>              host,
    std::weak_ptr<agentxx::agent::AgentContext> agent,
    std::string                                 agentId,
    std::string                                 agentName,
    uint64_t                                    mountSeq
) :
    host_(std::move(host)),
    agent_(std::move(agent)),
    agentId_(std::move(agentId)),
    agentName_(std::move(agentName)),
    mountSeq_(mountSeq) {}

PluginMount::~PluginMount() {
    if (!entries_.empty()) {
        // 正常路径下 agent 关闭会先走 unmountAllAsync; 走到这里说明挂载被直接释放,
        // 插件侧没有收到 unmount 通知 (记一条便于定位)
        XX_LOGW("plugin mount '{}' still has {} instances mounted at destruction", agentId_, entries_.size());
    }
    // 派发器属于本挂载: 挂载销毁时从中间件链上摘掉
    // (正常路径已由拆挂载摘过一次, 这里只是兜底)
    detachHookDispatch();
}

std::shared_ptr<ToolRegistry> PluginMount::toolRegistry() const {
    if (auto ctx = agent_.lock(); ctx && ctx->toolRegistry) {
        return ctx->toolRegistry;
    }
    // 上下文已失效: 每次给一个新的空注册表 (不能用函数内静态对象,
    // 否则所有挂载共享同一份可变注册表, 撤销时会写到别人的表)
    return std::make_shared<ToolRegistry>();
}

agentxx::middleware::PermissionMiddlewareHandle* PluginMount::permissionMiddleware() {
    auto ctx = agent_.lock();
    if (!ctx || !ctx->middlewareHandleContext) {
        return nullptr;
    }
    for (const auto& handle : ctx->middlewareHandleContext->handles) {
        if (auto* permission
            = dynamic_cast<agentxx::middleware::PermissionMiddlewareHandle*>(handle.get())) {
            return permission;
        }
    }
    return nullptr;
}

bool PluginMount::acceptsRegistration(const PluginInstance* inst) {
    if (inst == nullptr || !inst->enabled) {
        return false;
    }
    if (!inst->lifetime) {
        return true;
    }
    // 与插件框架同一判定: 只有 Loading / Ready 两个状态接受登记
    return inst->lifetime->acceptsRegistration();
}

bool PluginMount::resourcesFrozen(const PluginInstance* inst) const {
    const auto* entry = findEntry(inst);
    // 没挂在本 agent 上的实例: 视为冻结 (拒绝登记), 调用点返回失败
    return entry == nullptr ? true : entry->mount.resourcesFrozen;
}

// =====================================================================
// 实例记录
// =====================================================================

PluginMount::Entry* PluginMount::findEntry(const PluginInstance* inst) {
    if (inst == nullptr) {
        return nullptr;
    }
    for (auto& entry : entries_) {
        if (entry.inst.get() == inst) {
            return &entry;
        }
    }
    return nullptr;
}

const PluginMount::Entry* PluginMount::findEntry(const PluginInstance* inst) const {
    return const_cast<PluginMount*>(this)->findEntry(inst);
}

PluginMount::Entry& PluginMount::entryOf(PluginInstance* inst) {
    auto* entry = findEntry(inst);
    if (entry != nullptr) {
        return *entry;
    }
    entries_.push_back(Entry{});
    entry       = &entries_.back();
    entry->inst = std::static_pointer_cast<PluginInstance>(inst->self.lock());
    if (!entry->inst) {
        entry->inst = std::shared_ptr<PluginInstance>(inst, [](PluginInstance*) {});
    }
    // 反向登记: 实例的只读视图 (allToolNames/allGraphSlots 等) 按挂载汇总,
    // 漏了这一步的记录在实例侧看不到 (测试与 attachMountSync 后的登记走这里)
    if (std::find_if(
            inst->mounts.begin(),
            inst->mounts.end(),
            [this](const std::weak_ptr<PluginMount>& item) {
                return item.lock().get() == this;
            }
        )
        == inst->mounts.end()) {
        inst->mounts.push_back(weak_from_this());
    }
    return *entry;
}

size_t PluginMount::mountedCount() const {
    return static_cast<size_t>(
        std::count_if(entries_.begin(), entries_.end(), [](const Entry& entry) {
            return entry.mount.pluginMounted;
        })
    );
}

bool PluginMount::mountedElsewhere(const PluginInstance* inst) const {
    if (inst == nullptr) {
        return false;
    }
    for (const auto& weak : inst->mounts) {
        auto other = weak.lock();
        if (!other || other.get() == this) {
            continue;
        }
        const auto* entry = other->findEntry(inst);
        if (entry != nullptr && entry->mount.pluginMounted) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> PluginMount::mountedNames() const {
    std::vector<std::string> out;
    for (const auto& entry : entries_) {
        if (entry.inst && entry.mount.pluginMounted) {
            out.push_back(entry.inst->name);
        }
    }
    return out;
}

utilxx_base::Json PluginMount::infoJson() {
    utilxx_base::Json item;
    item["agentId"]   = agentId_;
    item["agentName"] = agentName_;
    utilxx_base::Json names = utilxx_base::Json::array();
    for (const auto& name : mountedNames()) {
        names.push_back(name);
    }
    item["plugins"] = std::move(names);
    item["mountSeq"] = mountSeq_;
    if (auto ctx = agent_.lock()) {
        item["workDir"]  = ctx->getSessionBaseWorkDir(std::string{});
        item["language"] = ctx->agentConfig ? ctx->agentConfig->language : std::string{};
    }
    return item;
}

// =====================================================================
// 受检扩展模块（verify::ExtensionModule）
// =====================================================================

namespace {

/// 模型里的挂载状态名（核对不一致时写进日志）
const char* mountStateName(verify::MountState st) {
    switch (st) {
        case verify::MountState::Idle:
            return "idle";
        case verify::MountState::Mounting:
            return "mounting";
        case verify::MountState::Active:
            return "active";
        case verify::MountState::Unmounting:
            return "unmounting";
        case verify::MountState::Released:
            return "released";
        case verify::MountState::Quarantined:
            return "quarantined";
    }
    return "?";
}

/// 受检扩展模块与挂载状态核对（中等）
/// - 挂载进行中（`mountInFlight`）↔ 模型 `mounting`
/// - 已冻结（`pluginMounted && resourcesFrozen`）↔ 模型 `active`
/// - 记录编号已回收（清理完成）时不比
void verifyExtensionMountState(
    PluginManager&            host,
    const PluginMount::Entry& entry,
    std::string_view          when
) {
    if constexpr (verify::kRuntimeChecks) {
        if (entry.mount.extensionRecordId == 0 || !entry.inst) {
            return;
        }
        const auto* rec = host.extensionModule().find(entry.mount.extensionRecordId);
        if (rec == nullptr) {
            return;
        }
        const bool productMounting = entry.mount.mountInFlight;
        const bool productActive   = entry.mount.pluginMounted && entry.mount.resourcesFrozen;
        const bool modelMounting   = rec->mnt == verify::MountState::Mounting;
        const bool modelActive     = rec->mnt == verify::MountState::Active;
        if (rec->inst != verify::InstState::Running) {
            // 记录还在的挂载: 实例应当是运行中的（停掉/销毁后清理完成就回收记录）
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "extension model record",
                fmt::format(
                    "plugin=`{}` id={} at {}",
                    entry.inst->name,
                    entry.mount.extensionRecordId,
                    when
                ),
                fmt::format("inst model={}", static_cast<int>(rec->inst))
            );
        }
        if (rec->cleanupReceipt && rec->mnt != verify::MountState::Released) {
            // 收到清理应答之后挂载一定处于已释放（可达状态不变量）
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "extension model record",
                fmt::format(
                    "plugin=`{}` id={} at {}",
                    entry.inst->name,
                    entry.mount.extensionRecordId,
                    when
                ),
                fmt::format("cleanupReceipt=true mnt={}", mountStateName(rec->mnt))
            );
        }
        if (modelMounting == productMounting && modelActive == productActive) {
            return;
        }
        verify::reportMismatch(
            verify::CheckLevel::Medium,
            "extension model record",
            fmt::format(
                "plugin=`{}` id={} at {}",
                entry.inst->name,
                entry.mount.extensionRecordId,
                when
            ),
            fmt::format(
                "model mnt={} product mounting={} active={}",
                mountStateName(rec->mnt),
                productMounting,
                productActive
            )
        );
    }
}

} // namespace

void PluginManager::verifyExtensionMountsAll() {
    if constexpr (verify::kRuntimeChecks) {
        if (!verify::levelEnabled(verify::CheckLevel::High)) {
            return;
        }
        std::lock_guard lock(extensionMutex_);
        size_t          tracked = 0;
        for (const auto& mount : mounts_) {
            if (!mount) {
                continue;
            }
            for (const auto& entry : mount->entries_) {
                if (entry.mount.extensionRecordId == 0 || !entry.inst) {
                    continue;
                }
                ++tracked;
                const auto* rec = extensionModule_.find(entry.mount.extensionRecordId);
                if (rec == nullptr) {
                    verify::reportMismatch(
                        verify::CheckLevel::High,
                        "extension model records",
                        fmt::format(
                            "plugin=`{}` id={}",
                            entry.inst->name,
                            entry.mount.extensionRecordId
                        ),
                        "missing in model"
                    );
                    continue;
                }
                verifyExtensionMountState(*this, entry, "all");
            }
        }
        // 模块里比挂载表里的条目多出来的记录不算不一致: 隔离中的记录在卸载完成
        // 之后还会留到收到清理应答
        (void)tracked;
    }
}

void PluginMount::extensionBeginMount(PluginInstance& inst) {
    auto host = host_.lock();
    if (!host) {
        return;
    }
    auto* entry = findEntry(&inst);
    if (entry == nullptr) {
        return;
    }
    // 一次挂载一条记录: 新建记录（进入运行状态）并开第一代挂载
    entry->mount.extensionRecordId = host->extensionBeginMount(inst.name);
}

void PluginMount::extensionNoteRegistration(PluginInstance* inst) {
    auto host = host_.lock();
    if (!host || inst == nullptr) {
        return;
    }
    const auto* entry = findEntry(inst);
    if (entry == nullptr || entry->mount.extensionRecordId == 0) {
        return;
    }
    host->extensionNoteRegistration(entry->mount.extensionRecordId, inst->name);
}

void PluginMount::extensionSealMount(PluginInstance& inst) {
    auto host = host_.lock();
    if (!host) {
        return;
    }
    const auto* entry = findEntry(&inst);
    if (entry == nullptr || entry->mount.extensionRecordId == 0) {
        return;
    }
    host->extensionSealMount(entry->mount.extensionRecordId, inst.name);
}

void PluginMount::extensionBeginUnmount(PluginInstance* inst) {
    auto host = host_.lock();
    if (!host || inst == nullptr) {
        return;
    }
    const auto* entry = findEntry(inst);
    if (entry == nullptr || entry->mount.extensionRecordId == 0) {
        return;
    }
    host->extensionBeginUnmount(entry->mount.extensionRecordId, inst->name);
}

void PluginMount::extensionCompleteUnmount(PluginInstance* inst) {
    auto host = host_.lock();
    if (!host || inst == nullptr) {
        return;
    }
    auto* entry = findEntry(inst);
    if (entry == nullptr || entry->mount.extensionRecordId == 0) {
        return;
    }
    // 清理完成后记录被回收, 本挂载不再引用它
    host->extensionCompleteUnmount(entry->mount.extensionRecordId, inst->name);
    entry->mount.extensionRecordId = 0;
}
// =====================================================================
// 建立挂载
// =====================================================================

asio::awaitable<bool> PluginMount::mountOneAsync(std::shared_ptr<PluginInstance> inst) {
    if (!inst) {
        co_return false;
    }
    if (auto* existing = findEntry(inst.get()); existing != nullptr) {
        if (existing->mount.pluginMounted) {
            co_return true; // 幂等: 已经挂好
        }
        if (existing->mount.mountInFlight) {
            // 同一个根被并发调用了两次 (根 init 的 plugin_mount 与运行时挂载驱动):
            // 后到者不重复回调插件 —— 前一次会把它做完
            co_return true;
        }
        if (existing->mount.unmountPending) {
            // 上次禁用只摘了注册, 插件的 unmount 回调还欠着 (禁用后立刻启用时, 禁用
            // 事务会主动作废): 先把欠的 unmount 补上再重新挂载, 否则旧挂载状态会丢,
            // 插件的 per-agent 状态再也拿不到释放的机会。
            co_await unmountOneAsync(inst);
            if (!inst->enabled) {
                co_return false; // 补 unmount 期间又被禁用了
            }
        }
    }
    // 实例已在关闭流程里 (卸载/主程序关闭): 不再挂载, 否则会把刚摘掉的注册又加回去
    if (inst->lifetime && inst->lifetime->closeRequested()) {
        co_return false;
    }
    auto host = host_.lock();
    auto ctx  = agent_.lock();
    if (!host || !ctx) {
        co_return false;
    }

    // 记录先建出来: 挂载期间的注册都要往它上面记账 (entryOf 同时登记反向引用)
    auto* entry            = &entryOf(inst.get());
    entry->mount.mountUserData   = nullptr;
    entry->mount.pluginMounted   = false;
    entry->mount.mountInFlight   = true;
    entry->mount.unmountPending  = false;
    entry->mount.resourcesFrozen = false;
    entry->mount.configJson      = inst->args.dump();
    // 挂载级参数覆盖 (yaml `plugin.mount[].args`, 键 = 插件名): 与加载表 args 合并
    if (ctx->agentConfig && ctx->agentConfig->pluginMountArgs.is_object()
        && ctx->agentConfig->pluginMountArgs.contains(inst->name)) {
        const auto& overrideArgs = ctx->agentConfig->pluginMountArgs[inst->name];
        if (overrideArgs.is_object()) {
            utilxx_base::Json merged = inst->args.is_object() ? inst->args
                                                             : utilxx_base::Json::object();
            for (const auto& [key, value] : overrideArgs.items()) {
                merged[key] = value;
            }
            entry->mount.configJson = merged.dump();
        }
    }

    // 受检扩展模块: 这一代挂载开始 (登记凭据是这一代的代次)
    extensionBeginMount(*inst);
    verifyExtensionMountState(*host, *entry, "beginMount");
    // 记录编号提到局部: 等待挂载回调期间条目可能被其它协程摘掉
    const uint64_t extensionRecordId
        = findEntry(inst.get()) != nullptr ? findEntry(inst.get())->mount.extensionRecordId : 0;

    // 清单声明的资源 (skill/memory/mcp) 属于本挂载: 先应用, 插件的 mount 回调里
    // 还能继续声明 (资源声明在挂载收尾才冻结)
    applyManifestResourcesNow(*inst);

    if (!inst->mountFn) {
        // 无挂载入口 = 本插件无 agent 侧能力; 清单资源仍然按挂载应用
        entry->mount.pluginMounted   = true;
        entry->mount.mountInFlight   = false;
        entry->mount.resourcesFrozen = true;
        extensionSealMount(*inst);
        verifyExtensionMountState(*host, *entry, "seal");
        co_return true;
    }

    const std::string workDir   = ctx->getSessionBaseWorkDir(std::string{});
    const std::string language  = ctx->agentConfig ? ctx->agentConfig->language : std::string{};
    const std::string modelJson = host->getModelConfigJson();
    // 配置文本拷贝到本协程帧: 等待挂载回调期间条目可能被其它协程移出表
    const std::string mountConfig = entry->mount.configJson;

    AgentxxPluginAgentMountSpec spec{};
    spec.struct_size = sizeof(AgentxxPluginAgentMountSpec);
    spec.flags       = 0;
    spec.agent_id    = PluginStringView::from(agentId_);
    spec.agent_name  = PluginStringView::from(agentName_);
    spec.work_dir    = PluginStringView::from(workDir);
    spec.language    = PluginStringView::from(language);
    spec.model_json  = PluginStringView::from(modelJson);
    spec.config_json = PluginStringView::from(mountConfig);
    spec.mount_seq   = mountSeq_;

    std::string mountError;
    auto        instPtr     = inst;
    void*       mountResult = nullptr;
    const bool  ok          = co_await pluginxx::awaitPluginLifecycle(
        host->runtime(),
        instPtr,
        instPtr->pluginCtx,
        [instPtr, &spec, &mountResult](
            void* /*ctx*/,
            const PluginxxOperatorNotify* notify,
            PluginxxString*               err
        ) {
            mountResult = instPtr->mountFn(instPtr->pluginCtx, &spec, notify, err);
            return mountResult;
        },
        "plugin mount",
        mountError
    );
    if (!ok) {
        XX_LOGE("agent '{}' failed to mount plugin `{}`: {}", agentId_, inst->name, mountError);
        if (auto* failed = findEntry(inst.get()); failed != nullptr) {
            revokeEntry(*failed);
            failed->mount.mountUserData   = nullptr;
            failed->mount.pluginMounted   = false;
            failed->mount.mountInFlight   = false;
            failed->mount.resourcesFrozen = false; // 允许重新挂载时再次声明
        }
        // 受检扩展模块: 挂载失败回滚, 这一代直接吊销并释放
        extensionBeginUnmount(inst.get());
        extensionCompleteUnmount(inst.get());
        std::erase_if(entries_, [&inst](const Entry& item) {
            return item.inst.get() == inst.get();
        });
        // 能力声明是进程级的 (不按挂载分开记): 首次挂载就失败时整体撤销。
        // 实例还挂在别的 agent 上时保留 —— 那份挂载仍在用这个能力。
        if (!mountedElsewhere(inst.get())) {
            // host 在本函数前面已取到并校验过 (非空), 直接复用
            const auto caps = inst->capabilityRegistrations; // 拷贝: 撤销会改表
            for (const auto& cap : caps) {
                host->unregisterCapability(inst.get(), cap.name, {});
            }
        }
        co_return false;
    }
    // 等待期间记录可能被其它协程摘掉: 重新查找, 不持有跨挂起点的旧指针
    auto* live = findEntry(inst.get());
    if (live == nullptr) {
        XX_LOGW("agent '{}' plugin `{}` mount record disappeared while mounting", agentId_, inst->name);
        // 受检扩展模块: 条目已被摘掉, 直接用记录编号收尾
        host->extensionBeginUnmount(extensionRecordId, inst->name);
        host->extensionCompleteUnmount(extensionRecordId, inst->name);
        if (inst->unmountFn && mountResult != nullptr) {
            std::string rollbackError;
            co_await pluginxx::awaitPluginLifecycleVoid(
                host->runtime(),
                inst,
                [inst, mountResult](
                    const PluginxxOperatorNotify* notify,
                    PluginxxString*               err
                ) { inst->unmountFn(inst->pluginCtx, mountResult, notify, err); },
                "plugin mount rollback",
                rollbackError
            );
        }
        co_return false;
    }
    live->mount.mountUserData   = mountResult;
    live->mount.pluginMounted   = true;
    live->mount.mountInFlight   = false;
    live->mount.resourcesFrozen = true; // 挂载收尾: 资源声明固定 (运行时注册会被拒)
    // 受检扩展模块: 登记冻结, 之后不再接受登记, 可以取租约
    extensionSealMount(*inst);
    verifyExtensionMountState(*host, *live, "seal");
    // 挂载期间实例被请求关闭: 立刻拆掉, 否则注册会在关闭流程之后残留
    if (inst->lifetime && inst->lifetime->closeRequested()) {
        co_await unmountOneAsync(inst);
        co_return false;
    }
    co_return true;
}

/// 该实例是否还挂在别的挂载上 (不含本挂载)
asio::awaitable<void> PluginMount::unmountOneAsync(std::shared_ptr<PluginInstance> inst) {
    if (!inst) {
        co_return;
    }
    auto* entry = findEntry(inst.get());
    // 禁用时已同步拆掉记录 (pluginMounted=false), 但插件 unmount 回调还欠着
    // (它需要 await, 只能在 IO 线程补): 两种状态都要走进来。
    if (entry == nullptr || (!entry->mount.pluginMounted && !entry->mount.unmountPending)) {
        co_return;
    }
    auto host = host_.lock();
    if (!host) {
        co_return;
    }
    // 拆挂载后该 agent 上的资源声明也一并撤销; 重新挂载时插件会再次声明
    const bool callUnmount = inst->unmountFn != nullptr;
    // 受检扩展模块: 开始卸载, 这一代的登记凭据与租约立刻作废
    extensionBeginUnmount(inst.get());
    entry->mount.resourcesFrozen = false;
    entry->mount.unmountPending  = false;
    entry->mount.pluginMounted   = false;
    verifyExtensionMountState(*host, *entry, "unmount");
    if (callUnmount) {
        std::string unmountError;
        auto        instPtr = inst;
        void*       mountUd = entry->mount.mountUserData;
        const bool  ok      = co_await pluginxx::awaitPluginLifecycleVoid(
            host->runtime(),
            instPtr,
            [instPtr, mountUd](
                const PluginxxOperatorNotify* notify,
                PluginxxString*               err
            ) { instPtr->unmountFn(instPtr->pluginCtx, mountUd, notify, err); },
            "plugin unmount",
            unmountError
        );
        if (!ok) {
            XX_LOGW("agent '{}' failed to unmount plugin `{}`: {}", agentId_, inst->name, unmountError);
        }
    }
    if (auto* live = findEntry(inst.get()); live != nullptr) {
        revokeEntry(*live);
    }
    // 受检扩展模块: 清理完成 (还有进行中的插件调用就转入隔离, 等租约归还)
    extensionCompleteUnmount(inst.get());
    std::erase_if(entries_, [&inst](const Entry& item) {
        return item.inst.get() == inst.get();
    });
    std::erase_if(inst->mounts, [this](const std::weak_ptr<PluginMount>& item) {
        return item.lock().get() == this;
    });
    co_return;
}

asio::awaitable<void> PluginMount::unmountAllAsync() {
    if (entries_.empty()) {
        co_return;
    }
    // 先取实例快照再逐个卸载: unmountOneAsync 会从 entries_ 里删除自己的记录
    // (std::erase_if), 直接拿 entries_ 的迭代器遍历会失效 —— Debug/ASan 下
    // 触发 "can't decrement invalidated vector iterator" 断言, Release 下是未定义行为
    std::vector<std::shared_ptr<PluginInstance>> snapshot;
    snapshot.reserve(entries_.size());
    for (const auto& entry : entries_) {
        if (entry.inst) {
            snapshot.push_back(entry.inst);
        }
    }
    // 逆序卸载 (后挂的先拆)
    for (auto it = snapshot.rbegin(); it != snapshot.rend(); ++it) {
        co_await unmountOneAsync(*it);
    }
    XX_LOGI("agent '{}' unmounted all plugins", agentId_);
    co_return;
}

// =====================================================================
// 撤销
// =====================================================================

void PluginMount::revokeEntry(Entry& entry) {
    auto inst = entry.inst;
    if (!inst) {
        return;
    }
    // 命令: 先从本挂载所在 agent 的命令表移除 (停用 / 卸载 / 拆挂载都不留下调用入口)
    if (auto host = host_.lock()) {
        if (auto port = host->commandPort()) {
            port->unregisterInstanceCommands(*this, *inst);
        }
    }
    auto ctx = agent_.lock();

    // ① 事件订阅: 只撤销订阅在本挂载总线上的那些 (空 scopeId = 主程序总线, 保留)
    std::vector<PluginxxSubscription*> mine;
    for (const auto& handle : inst->subscriptions) {
        if (handle && handle->scopeId == agentId_) {
            mine.push_back(handle.get());
        }
    }
    for (auto* sub : mine) {
        pluginxx::unsubscribePluginBroadcast(sub);
    }

    // ② 声明式资源 (MCP / memory / skill): 按所有权整体移除 (MCP 连接随挂载断开)
    if (ctx && ctx->resourceApplier) {
        ctx->resourceApplier->removeAllOwned(inst->name);
    }

    // ③ 执行图定义: 恢复占用前的定义 ("回到内置")
    if (entry.graph.ownsDefinition) {
        releaseGraphDefinitionSlot(inst.get());
        entry.graph.ownsDefinition = false;
    }

    // ④ 图节点类型: 登记项失活 (类型名保留在注册表里, 不会再创建实例)
    for (const auto& graph : entry.graph.nodes) {
        if (graph.slot) {
            graph.slot->invalidate(inst.get());
        }
    }
    entry.graph.nodes.clear();

    // ④' agent 类型模板: 从本 agent 的注册表移除本实例登记的项
    if (ctx && ctx->agentTypes) {
        for (const auto& name : entry.agentTypes.names) {
            ctx->agentTypes->unregisterType(name, inst->name);
        }
    }
    entry.agentTypes.names.clear();

    // ⑤ 提示词: 删除本实例的贡献并重新合成 (不写回旧值, 不顶掉别的实例)
    removePromptContributions(inst->name);
    entry.prompt.keys.clear();

    // ⑥ 工具权限声明: 工具不再可调用, 声明无需保留
    if (auto* permission = permissionMiddleware(); permission != nullptr) {
        for (const auto& name : entry.permissions.tools) {
            permission->unregisterToolPermission(name);
        }
    }
    entry.permissions.tools.clear();

    // ⑧ 工具: 从注册表移除; 工具对象移入回收站, 保活仍在执行中的调用
    for (const auto& name : entry.tools.names) {
        toolRegistry()->unregisterTool(name);
    }
    entry.tools.names.clear();
    for (auto& tool : entry.tools.objects) {
        retiredTools_.push_back(std::move(tool));
    }
    entry.tools.objects.clear();
}

void PluginMount::detachInstance(PluginInstance* inst) {
    if (inst == nullptr) {
        return;
    }
    auto* entry = findEntry(inst);
    if (entry == nullptr) {
        return;
    }
    revokeEntry(*entry);
    // 受检扩展模块: 禁用 = 先吊销这一代 (插件 unmount 回调在 IO 线程补)
    extensionBeginUnmount(inst);
    // 禁用 = 拆挂载 (设计: disable → 全部挂载 unmount; enable → 重新 mount):
    // 注册同步摘干净, 插件 unmount 回调记为欠着, 由 [unmountOneAsync] 在 IO 线程补。
    // entry 本身保留 —— 回调还要用它上面的 `mountUserData`。
    entry->mount.pluginMounted   = false;
    entry->mount.unmountPending  = inst->unmountFn != nullptr;
    entry->mount.resourcesFrozen = false;
}

void PluginMount::clearInstanceRecords(PluginInstance* inst) {
    if (inst == nullptr) {
        return;
    }
    if (auto* entry = findEntry(inst); entry != nullptr) {
        if (auto ctx = agent_.lock(); ctx && ctx->agentTypes) {
            for (const auto& name : entry->agentTypes.names) {
                ctx->agentTypes->unregisterType(name, inst->name);
            }
        }
        entry->tools.names.clear();
        entry->tools.objects.clear();
        entry->permissions.tools.clear();
        entry->graph.nodes.clear();
        entry->agentTypes.names.clear();
        entry->prompt.keys.clear();
    }
}

void PluginMount::releaseInstanceInstances(PluginInstance& inst) {
    if (auto* entry = findEntry(&inst); entry != nullptr) {
        for (auto& tool : entry->tools.objects) {
            retiredTools_.push_back(std::move(tool));
        }
        entry->tools.objects.clear();
        entry->tools.names.clear();
    }
}

// =====================================================================
// 清单资源
// =====================================================================

void PluginMount::applyManifestResourcesNow(PluginInstance& inst) {
    const auto& resources = inst.manifestResources;
    if (resources.entries.empty()) {
        return;
    }
    auto ctx = agent_.lock();
    if (!ctx || !ctx->resourceApplier) {
        XX_LOGW("Plugin `{}` declared resources skipped (no resource applier)", inst.name);
        return;
    }
    // 资源种类由主程序定义 (框架只解析 `type` / `path` / `args`):
    //   skill  → path 是 skill 扫描目录
    //   memory → path 是 memory 上下文文件
    //   mcp    → args 里带 {namespace, url, timeout(秒, 默认 120)}
    // 未知种类只记一条警告, 不影响其它条目。
    agentxx::agent::PluginResourceDecls decls;
    for (const auto& entry : resources.entries) {
        if (entry.type == "skill") {
            if (!entry.path.empty()) {
                decls.skillDirs.push_back(entry.path);
            }
            continue;
        }
        if (entry.type == "memory") {
            if (!entry.path.empty()) {
                decls.memoryFiles.push_back(entry.path);
            }
            continue;
        }
        if (entry.type == "mcp") {
            std::string ns;
            std::string url;
            long long   timeoutSec = 120; // 与主配置默认一致
            if (!entry.argsJson.empty()) {
                try {
                    auto args = utilxx_base::Json::parse(entry.argsJson);
                    if (args.contains("namespace") && args["namespace"].is_string()) {
                        ns = args["namespace"].get<std::string>();
                    }
                    if (args.contains("url") && args["url"].is_string()) {
                        url = args["url"].get<std::string>();
                    }
                    if (args.contains("timeout") && args["timeout"].is_number()) {
                        timeoutSec = args["timeout"].get<long long>();
                    }
                } catch (const std::exception& e) {
                    XX_LOGW(
                        "Plugin `{}` mcp resource args are not valid JSON ({}), skipped",
                        inst.name,
                        e.what()
                    );
                    continue;
                }
            }
            if (ns.empty() || url.empty()) {
                XX_LOGW("Plugin `{}` mcp resource missing `namespace`/`url`, skipped", inst.name);
                continue;
            }
            agentxx::agent::McpServerConfig cfg;
            cfg.url              = url;
            cfg.toolTimeout      = std::chrono::seconds{timeoutSec < 0 ? 0 : timeoutSec};
            decls.mcpServers[ns] = cfg;
            continue;
        }
        XX_LOGW(
            "Plugin `{}` declares unknown resource type `{}`, skipped",
            inst.name,
            entry.type
        );
    }
    ctx->resourceApplier->applyDecls(inst.name, decls);
}

// =====================================================================
// 轮次状态与中间件收尾
// =====================================================================

void PluginMount::flushPendingCleanup() {
    // 派发器现在建挂载时就挂上并常驻 (插件靠订阅广播收到通知, 撤不撤订阅不影响它),
    // 因此这里只清理排队记录 —— 保留入口是因为轮末调用点与中间件通用收尾共用它。
    pendingCleanups_.clear();
}

} // namespace plugin
} // namespace agentxx
