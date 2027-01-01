/// agentxx 插件主程序侧插件框架的命名空间入口
///
/// 背景: 插件框架 (主程序运行时 / 加载 / 清单解析 / Operation 驱动器 / SDK 核心)
/// 已拆为独立库 `cxx_pluginxx` (命名空间 `pluginxx`), 供 agentxx / musicxx 等主程序
/// 复用。主程序侧的插件管理器与 vtable 实现仍写在 `agentxx::plugin` 内, 若每处都
/// 书写 `pluginxx::` 双命名空间会显著增加噪声且容易漏改。
///
/// 本头把主程序侧实际用到的插件框架类型/函数以**逐条 using 声明**的方式引入
/// `agentxx::plugin`, 因此:
/// - 类型本体只有 `pluginxx` 一份 (不存在两份实现或 ODR 风险);
/// - `agentxx::plugin::PluginInstanceBase` 与 `pluginxx::PluginInstanceBase`
///   是**同一个类型**, 两侧代码可自由混用;
/// - 新增插件框架类型时按需在此追加一行, 导出面始终显式可读。
///
/// 注意: 这里不是"转发头"——没有 `agentxx/plugin/plugin_runtime.h` 之类的文件路径
/// 兼容层; 插件框架头文件只能经 `pluginxx/...` 路径包含。
#ifndef AGENTXX_PLUGIN_FRAMEWORK_H
#define AGENTXX_PLUGIN_FRAMEWORK_H

#include "pluginxx/api/net.h"
#include "pluginxx/host/abi_util.h"
#include "pluginxx/host/broadcast_registry.h"
#include "pluginxx/host/capability_chain.h"
#include "pluginxx/host/capability_registry.h"
#include "pluginxx/host/domain_services.h"
#include "pluginxx/host/host_core.h"
#include "pluginxx/host/lifecycle.h"
#include "pluginxx/host/loader.h"
#include "pluginxx/host/manifest.h"
#include "pluginxx/host/table_op.h"
#include "pluginxx/host/tables_impl.h"
#include "pluginxx/runtime/driver.h"
#include "pluginxx/runtime/instance_base.h"
#include "pluginxx/runtime/manager_base.h"
#include "pluginxx/runtime/op_driver.h"
#include "pluginxx/runtime/runtime.h"

#include <memory>

namespace agentxx {
namespace plugin {

// ==================== 实例与生命周期 (pluginxx/runtime/instance_base.h) ====================
using pluginxx::getExecutableDirPath;
using pluginxx::hostMemoryAlloc;
using pluginxx::hostMemoryCreateString;
using pluginxx::hostMemoryFree;
using pluginxx::hostMemorySetString;
using pluginxx::PluginHostControl;
using pluginxx::PluginInstanceBase;
using pluginxx::resolvePluginHostControl;

// ==================== 运行时状态机与执行 lease (pluginxx/runtime/runtime.h) ====================
using pluginxx::enqueueRuntimeAction;
using pluginxx::InstanceLease;
using pluginxx::InstanceLifetime;
using pluginxx::isRuntimeIoThread;
using pluginxx::PluginInstanceState;
using pluginxx::PluginRuntime;
using pluginxx::replayRuntimeActions;
using pluginxx::runtimeExecutorStopped;

// ==================== 管理器公共基类与 vtable 入口上下文 ====================
// (pluginxx/runtime/manager_base.h)
using pluginxx::collectReverseRequiredDeps;
using pluginxx::enterPluginHost;
using pluginxx::PluginHostCall;
using pluginxx::PluginManagerBase;

// ==================== Operation 驱动器 (pluginxx/runtime/op_driver.h) ====================
using pluginxx::awaitPluginLifecycle;
using pluginxx::awaitPluginLifecycleVoid;
using pluginxx::awaitPluginOpResult;
using pluginxx::cancelPluginOperation;
using pluginxx::OpCore;
using pluginxx::OpDrive;
using pluginxx::OpErrorCode;
using pluginxx::OpGuardPtr;
using pluginxx::PluginOpAwaitArgs;
using pluginxx::PluginOperationState;

// ==================== 动态库加载 (pluginxx/host/loader.h) ====================
using pluginxx::NativeLoader;

// ==================== 清单解析与名称推导 (pluginxx/host/manifest.h) ====================
using pluginxx::findBuiltinManifest;
using pluginxx::findBuiltinPlugin;
using pluginxx::isBuiltinScheme;
using pluginxx::parseBuiltinManifest;
using pluginxx::parseBuiltinName;
using pluginxx::parsePluginManifest;
using pluginxx::parsePluginManifestFromString;
using pluginxx::PluginManifestInterfaces;
using pluginxx::PluginManifestResources;
using pluginxx::PluginManifestSides;
using pluginxx::pluginNameFromPath;
using pluginxx::PluginSortItem;
using pluginxx::resolvePluginEntryPath;
using pluginxx::topoSortPlugins;

// ==================== 能力 / 广播注册表 ====================
// (pluginxx/host/capability_registry.h, broadcast_registry.h, capability_chain.h)
using pluginxx::BroadcastCache_e;
using pluginxx::BroadcastDecl;
using pluginxx::BroadcastLimitMode_e;
using pluginxx::BroadcastPublisher_e;
using pluginxx::BroadcastRegistry;
using pluginxx::BroadcastScope_e;
using pluginxx::BroadcastSub;
using pluginxx::BroadcastSubscribeOptions;
using pluginxx::unsubscribePluginBroadcast;
using pluginxx::CapabilityDecl;
using pluginxx::CapabilityImpls_e;
using pluginxx::CapabilityMerge_e;
using pluginxx::CapabilityPhase_e;
using pluginxx::CapabilityProvider;
using pluginxx::CapabilityRegistry;
using pluginxx::PluginCapabilityRegistration;

// ==================== 插件框架的通用部分与业务数据入口 (pluginxx/host/host_core.h)
// ====================
using pluginxx::DomainServices;
using pluginxx::PluginHostCore;
using pluginxx::PluginPointDecl;

// ==================== 网络能力表 (pluginxx/api/net.h) ====================
// `PluginxxNetInterface` 是 C ABI 结构体 (全局命名空间), 不在 pluginxx 命名空间内 ——
// 本头包含 net.h 后即可直接用名字, 不需要 using

// ==================== 插件框架的生命周期公共实现 (pluginxx/host/lifecycle.h) ====================
using pluginxx::PluginHostLifecycle;
using pluginxx::PluginLoadOptions;

// ==================== 通用表入口加载 (pluginxx/host/tables_impl.h) ====================
using pluginxx::GenericTableEntries;
using pluginxx::queryGenericPluginInterface;

// ==================== 表调用执行框架 (pluginxx/host/table_op.h) ====================
using pluginxx::setTableOpError;
using pluginxx::startTableOp;
using pluginxx::startTableOpVoid;
using pluginxx::TableOpError;

// ==================== C ABI 辅助 (pluginxx/host/abi_util.h) ====================
using pluginxx::guardVtableCall;
using pluginxx::guardVtableCallVoid;
using pluginxx::ioCallSync;
using pluginxx::ioCallSyncKeep;
using pluginxx::ioCallSyncVoid;
using pluginxx::ioCallSyncVoidKeep;
using pluginxx::pluginStringView2std;
using pluginxx::strToSv;
using pluginxx::svToStr;
using pluginxx::svToSv;

} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_FRAMEWORK_H */
