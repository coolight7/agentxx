/// agentxx 插件 ABI 的 C17 编译期检查，运行期对照见 test_plugin_runtime。
///
/// 目的，对应 plugin.md 第 11.1 节：
/// - 用 **C17 编译器** 的 `-std=c17 -pedantic-errors` 选项包含两个 ABI 头，证明它们
///   不依赖任何 C++ 语法，`extern "C"` 除外；
/// - 用 `_Static_assert` 固定跨边界结构体的对齐、首字段布局与关键 `offsetof`；
/// - 通过 `agentxx_test_abi_value()` 把 C 侧看到的 `sizeof`/`offsetof` 暴露给
///   C++ 测试，两边逐项比对，任何"只有 C++ 侧成立"的布局都会被检出。
///
/// 注意：本文件必须保持纯 C，不要引入 C++ 头或 STL。新增 ABI 字段时同步更新
/// 这里的 `_Static_assert` 与 `agentxx_test_abi_value` 的编号表。

#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/api/plugin_api.h"

#include <stddef.h>
#include <stdint.h>

/* ==================== 全局版本 ==================== */

/* v7: 表成员统一成异步操作约定 (结果经 PluginxxOperatorCallback 交回,
   返回 NULL 表示未受理); v8 = 入口协议与命名换代: `get_info` 改成填表,
   `create` 与 `start` 合并成一个异步 `create` (返回 void, 上下文走出参, 可重入),
   `destroy` 也改成异步; 入口符号与表 IID 改下划线 (`agentxx_agent_plugin_*` /
   `agentxx_agent_*`); v9 = 会话消息读写 (`agentxx.agent.session` 抬到 5, 旧
   `agentxx.agent.context` 表删除) —— 旧插件被拒, 必须重编 */
_Static_assert(PLUGINXX_API_VERSION == 9, "agent 侧 ABI 版本必须为 9");
_Static_assert(PLUGINXX_MIN_API_VERSION == 9, "agent 侧最低兼容 ABI 版本必须为 9");
_Static_assert(AGENTXX_CLIENT_PLUGIN_API_VERSION == 9, "client 侧 ABI 版本必须为 9");
_Static_assert(
    AGENTXX_CLIENT_PLUGIN_MIN_API_VERSION == 9,
    "client 侧最低兼容 ABI 版本必须为 9"
);

/* ==================== 8 字节对齐：全部跨边界结构体 ==================== */

_Static_assert(sizeof(PluginxxStringView) % 8 == 0, "StringView 必须 8 字节对齐");
_Static_assert(sizeof(PluginxxString) % 8 == 0, "String 必须 8 字节对齐");
_Static_assert(sizeof(PluginxxHost) % 8 == 0, "PluginHost 必须 8 字节对齐");
_Static_assert(sizeof(PluginxxHostVtable) % 8 == 0, "HostVtable 必须 8 字节对齐");
_Static_assert(sizeof(PluginxxOperatorNotify) % 8 == 0, "Notify 必须 8 字节对齐");
_Static_assert(sizeof(AgentxxPluginToolNotify) % 8 == 0, "ToolNotify 必须 8 字节对齐");
_Static_assert(
    sizeof(AgentxxPluginToolNotify) == 32,
    "ToolNotify = done(8) + done_text(8) + done_frame(8) + host_ud(8)"
);
_Static_assert(
    offsetof(AgentxxPluginToolNotify, done) == 0,
    "ToolNotify.done 必须是首字段"
);
_Static_assert(
    offsetof(AgentxxPluginToolNotify, done_text) == 8,
    "ToolNotify.done_text 紧随 done"
);
_Static_assert(
    offsetof(AgentxxPluginToolNotify, done_frame) == 16,
    "ToolNotify.done_frame 第三项"
);
_Static_assert(
    offsetof(AgentxxPluginToolNotify, host_ud) == 24,
    "ToolNotify.host_ud 最后一项"
);
_Static_assert(sizeof(AgentxxPluginToolSpec) % 8 == 0, "ToolSpec 必须 8 字节对齐");
_Static_assert(sizeof(PluginxxCapabilitySpec) % 8 == 0, "CapabilitySpec 必须 8 字节对齐");
_Static_assert(sizeof(AgentxxPluginToolsInterface) % 8 == 0, "ToolsInterface 必须 8 字节对齐");
_Static_assert(sizeof(PluginxxBroadcastsInterface) % 8 == 0, "BroadcastsInterface 必须 8 字节对齐");
_Static_assert(sizeof(PluginxxCapabilitiesInterface) % 8 == 0, "CapabilitiesInterface 必须 8 字节对齐");
_Static_assert(sizeof(PluginxxSchedulerInterface) % 8 == 0, "SchedulerInterface 必须 8 字节对齐");
_Static_assert(sizeof(PluginxxTasksInterface) % 8 == 0, "TasksInterface 必须 8 字节对齐");
_Static_assert(sizeof(AgentxxPluginGraphInterface) % 8 == 0, "GraphInterface 必须 8 字节对齐");
_Static_assert(sizeof(AgentxxClientUiInterface) % 8 == 0, "ClientUiInterface 必须 8 字节对齐");

/* ==================== 字符串视图 / 字符串 ==================== */

_Static_assert(sizeof(PluginxxStringView) == 16, "StringView = data(8) + size(8)");
_Static_assert(offsetof(PluginxxStringView, data) == 0, "StringView.data 必须是首字段");
_Static_assert(offsetof(PluginxxStringView, size) == 8, "StringView.size 必须紧随 data");
_Static_assert(offsetof(PluginxxString, data) == 0, "String.data 必须是首字段");
_Static_assert(offsetof(PluginxxString, size) == 8, "String.size 必须紧随 data");

/* ==================== 主程序 vtable / 视图 ==================== */

_Static_assert(offsetof(PluginxxHost, vtable) == 0, "PluginHost.vtable 必须是首字段");
/* 核心表与其他接口表同一套规矩: 表头 (struct_size / version) 在最前, 成员从 8 开始 */
_Static_assert(offsetof(PluginxxHostVtable, struct_size) == 0, "HostVtable.struct_size 首字段");
_Static_assert(
    offsetof(PluginxxHostVtable, version) == sizeof(uint32_t),
    "HostVtable.version 紧随 struct_size"
);
_Static_assert(offsetof(PluginxxHostVtable, alloc) == 8, "HostVtable.alloc 必须在表头之后");
_Static_assert(offsetof(PluginxxHostVtable, free) == 16, "HostVtable.free 紧随 alloc");
_Static_assert(
    offsetof(PluginxxHostVtable, query_interface) == 24,
    "HostVtable.query_interface 是第三项"
);

/* ==================== 接口表首两字段固定 ==================== */

_Static_assert(offsetof(AgentxxPluginToolsInterface, version) == 0, "ToolsInterface.version 首字段");
_Static_assert(
    offsetof(AgentxxPluginToolsInterface, struct_size) == sizeof(int32_t),
    "ToolsInterface.struct_size 紧随 version"
);
_Static_assert(offsetof(PluginxxSchedulerInterface, version) == 0, "SchedulerInterface.version 首字段");
_Static_assert(
    offsetof(PluginxxSchedulerInterface, struct_size) == sizeof(int32_t),
    "SchedulerInterface.struct_size 紧随 version"
);
_Static_assert(offsetof(PluginxxTasksInterface, version) == 0, "TasksInterface.version 首字段");
_Static_assert(offsetof(AgentxxClientUiInterface, version) == 0, "ClientUiInterface.version 首字段");
_Static_assert(
    offsetof(AgentxxClientUiInterface, struct_size) == sizeof(int32_t),
    "ClientUiInterface.struct_size 紧随 version"
);

/* ==================== 调用约定与入口函数类型可用 ==================== */

/* 这些声明只在 C 角度下检查"函数指针类型可声明、调用约定宏可用"，
   不引入任何实现；GCC/Clang 的 -Wunused 对文件级 static 变量不告警。 */
static PluginxxCreateFn abi_probe_create = NULL;
static PluginxxGetInfoFn  abi_probe_get_info = NULL;
/* 协程驱动: 不透明请求句柄与驱动回调类型必须在 C 角度下可声明 */
static PluginxxDriver*     abi_probe_driver  = NULL;
static PluginxxDriveOnceFn abi_probe_drive   = NULL;
static PluginxxStopFn      abi_probe_stop    = NULL;
static PluginxxDestroyFn   abi_probe_destroy = NULL;

/* ==================== 运行期对照：供 C++ 测试调用 ==================== */

/// 编号表：与 C++ 侧 `abiValueExpected` 一一对应，不得重排已发布编号。
enum {
    AGENTXX_ABI_VALUE_STRING_VIEW_SIZE                    = 1,
    AGENTXX_ABI_VALUE_STRING_VIEW_SIZE_OFFSET             = 2,
    AGENTXX_ABI_VALUE_PLUGIN_HOST_SIZE                    = 3,
    AGENTXX_ABI_VALUE_PLUGIN_HOST_OPAQUE_OFFSET           = 4,
    AGENTXX_ABI_VALUE_HOST_VTABLE_SIZE                    = 5,
    AGENTXX_ABI_VALUE_TOOL_SPEC_SIZE                      = 6,
    AGENTXX_ABI_VALUE_TOOL_SPEC_START_OFFSET              = 7,
    AGENTXX_ABI_VALUE_CAPABILITY_SPEC_SIZE                = 8,
    AGENTXX_ABI_VALUE_NOTIFY_SIZE                         = 9,
    AGENTXX_ABI_VALUE_TOOLS_INTERFACE_SIZE                    = 10,
    AGENTXX_ABI_VALUE_TOOLS_INTERFACE_SIZE_OFFSET             = 11,
    AGENTXX_ABI_VALUE_SCHEDULER_INTERFACE_SIZE                = 12,
    AGENTXX_ABI_VALUE_TASKS_INTERFACE_SIZE                    = 13,
    AGENTXX_ABI_VALUE_CLIENT_UI_INTERFACE_SIZE                = 14,
    AGENTXX_ABI_VALUE_AGENT_API_VERSION                   = 15,
    AGENTXX_ABI_VALUE_CLIENT_API_VERSION                  = 16,
    AGENTXX_ABI_VALUE_TOOLS_INTERFACE_VERSION                 = 17,
    AGENTXX_ABI_VALUE_SCHEDULER_DRIVER_OFFSET             = 18,
    AGENTXX_ABI_VALUE_SCHEDULER_DRIVER_CANCEL_OFFSET      = 19,
    AGENTXX_ABI_VALUE_CAPABILITIES_INTERFACE_VERSION          = 20,
    AGENTXX_ABI_VALUE_PERMISSION_SPEC_SIZE                = 21,
    AGENTXX_ABI_VALUE_PERMISSION_SPEC_ARGS_OFFSET         = 22,
    AGENTXX_ABI_VALUE_PERMISSION_INTERFACE_SIZE               = 23,
    AGENTXX_ABI_VALUE_PERMISSION_INTERFACE_VERSION            = 24,
    AGENTXX_ABI_VALUE_PERMISSION_PATH_QUERY_SIZE          = 25,
    AGENTXX_ABI_VALUE_PERMISSION_PATH_QUERY_PATHS_OFFSET  = 26,
    AGENTXX_ABI_VALUE_PERMISSION_DECISION_ASK             = 27,
    AGENTXX_ABI_VALUE_PERMISSION_SPEC_SIZE_OFFSET         = 28,
    AGENTXX_ABI_VALUE_VALUE_COUNT                         = 29
};

/// C 侧看到的 `sizeof`/`offsetof`/版本号取值。
/// - `id`: 见上方编号表；未知编号返回 `UINT64_MAX`
/// - 与 C++ 侧逐项比对，用于发现"C 与 C++ 对同一 ABI 布局理解不一致"
uint64_t agentxx_test_abi_value(int32_t id) {
    switch (id) {
        case AGENTXX_ABI_VALUE_STRING_VIEW_SIZE:
            return (uint64_t)sizeof(PluginxxStringView);
        case AGENTXX_ABI_VALUE_STRING_VIEW_SIZE_OFFSET:
            return (uint64_t)offsetof(PluginxxStringView, size);
        case AGENTXX_ABI_VALUE_PLUGIN_HOST_SIZE:
            return (uint64_t)sizeof(PluginxxHost);
        case AGENTXX_ABI_VALUE_PLUGIN_HOST_OPAQUE_OFFSET:
            return (uint64_t)offsetof(PluginxxHost, opaque);
        case AGENTXX_ABI_VALUE_HOST_VTABLE_SIZE:
            return (uint64_t)sizeof(PluginxxHostVtable);
        case AGENTXX_ABI_VALUE_TOOL_SPEC_SIZE:
            return (uint64_t)sizeof(AgentxxPluginToolSpec);
        case AGENTXX_ABI_VALUE_TOOL_SPEC_START_OFFSET:
            return (uint64_t)offsetof(AgentxxPluginToolSpec, execute_start);
        case AGENTXX_ABI_VALUE_CAPABILITY_SPEC_SIZE:
            return (uint64_t)sizeof(PluginxxCapabilitySpec);
        case AGENTXX_ABI_VALUE_NOTIFY_SIZE:
            return (uint64_t)sizeof(PluginxxOperatorNotify);
        case AGENTXX_ABI_VALUE_TOOLS_INTERFACE_SIZE:
            return (uint64_t)sizeof(AgentxxPluginToolsInterface);
        case AGENTXX_ABI_VALUE_TOOLS_INTERFACE_SIZE_OFFSET:
            return (uint64_t)offsetof(AgentxxPluginToolsInterface, struct_size);
        case AGENTXX_ABI_VALUE_SCHEDULER_INTERFACE_SIZE:
            return (uint64_t)sizeof(PluginxxSchedulerInterface);
        case AGENTXX_ABI_VALUE_TASKS_INTERFACE_SIZE:
            return (uint64_t)sizeof(PluginxxTasksInterface);
        case AGENTXX_ABI_VALUE_CLIENT_UI_INTERFACE_SIZE:
            return (uint64_t)sizeof(AgentxxClientUiInterface);
        case AGENTXX_ABI_VALUE_AGENT_API_VERSION:
            return (uint64_t)PLUGINXX_API_VERSION;
        case AGENTXX_ABI_VALUE_CLIENT_API_VERSION:
            return (uint64_t)AGENTXX_CLIENT_PLUGIN_API_VERSION;
        case AGENTXX_ABI_VALUE_TOOLS_INTERFACE_VERSION:
            return (uint64_t)AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_VERSION;
        case AGENTXX_ABI_VALUE_SCHEDULER_DRIVER_OFFSET:
            return (uint64_t)offsetof(PluginxxSchedulerInterface, request_driver);
        case AGENTXX_ABI_VALUE_SCHEDULER_DRIVER_CANCEL_OFFSET:
            return (uint64_t)offsetof(PluginxxSchedulerInterface, cancel_driver);
        case AGENTXX_ABI_VALUE_CAPABILITIES_INTERFACE_VERSION:
            return (uint64_t)PLUGINXX_INTERFACE_CAPABILITIES_VERSION;
        case AGENTXX_ABI_VALUE_PERMISSION_SPEC_SIZE:
            return (uint64_t)sizeof(AgentxxPluginToolPermissionSpec);
        case AGENTXX_ABI_VALUE_PERMISSION_SPEC_ARGS_OFFSET:
            return (uint64_t)offsetof(AgentxxPluginToolPermissionSpec, target_arg);
        case AGENTXX_ABI_VALUE_PERMISSION_INTERFACE_SIZE:
            return (uint64_t)sizeof(AgentxxPluginPermissionInterface);
        case AGENTXX_ABI_VALUE_PERMISSION_INTERFACE_VERSION:
            return (uint64_t)AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_VERSION;
        case AGENTXX_ABI_VALUE_PERMISSION_PATH_QUERY_SIZE:
            return (uint64_t)sizeof(AgentxxPluginPermissionPathQuery);
        case AGENTXX_ABI_VALUE_PERMISSION_PATH_QUERY_PATHS_OFFSET:
            return (uint64_t)offsetof(AgentxxPluginPermissionPathQuery, paths);
        case AGENTXX_ABI_VALUE_PERMISSION_DECISION_ASK:
            return (uint64_t)AGENTXX_PLUGIN_PERMISSION_DECISION_ASK;
        case AGENTXX_ABI_VALUE_PERMISSION_SPEC_SIZE_OFFSET:
            return (uint64_t)offsetof(AgentxxPluginToolPermissionSpec, struct_size);
        default:
            return UINT64_MAX;
    }
}

/// C 侧自检：ABI 头在 C17 下可编译、结构体对齐与首字段布局成立。
/// - `return` 0 表示全部通过，非 0 为失败编号（见上方断言）
int32_t agentxx_test_abi_c_probe(void) {
    if (abi_probe_create || abi_probe_get_info || abi_probe_stop || abi_probe_destroy
        || abi_probe_driver || abi_probe_drive) {
        return 1; /* 文件级函数指针必须保持未使用, 仅用于类型检查 */
    }
    if (sizeof(PluginxxStringView) != 16) {
        return 2;
    }
    if (sizeof(void*) == 8 && offsetof(PluginxxString, size) != 8) {
        return 3;
    }
    if (agentxx_test_abi_value(AGENTXX_ABI_VALUE_VALUE_COUNT - 1) == UINT64_MAX) {
        return 4; /* 编号表最后一个有效项必须能取值 */
    }
    if (agentxx_test_abi_value(0) != UINT64_MAX || agentxx_test_abi_value(9999) != UINT64_MAX) {
        return 5; /* 未知编号必须返回哨兵值 */
    }
    /* 协程驱动表: 版本/大小/函数指针齐备 */
    /* 工具权限声明: 结构体 8 字节对齐 + 版本 2 (v2 起全部成员带 agent 引用) */
    if (AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_VERSION != 3) {
        return 92;
    }
    if (sizeof(AgentxxPluginToolPermissionSpec) % 8 != 0
        || sizeof(AgentxxPluginPermissionInterface) % 8 != 0) {
        return 93;
    }
    if (AGENTXX_PLUGIN_PERMISSION_SCOPE_READ == AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE
        || AGENTXX_PLUGIN_PERMISSION_TARGET_NONE == AGENTXX_PLUGIN_PERMISSION_TARGET_PATH) {
        return 94; /* 枚举取值必须互不相同 */
    }
    /* 路径权限批量查询: 结构体 8 字节对齐 + 三态取值互不相同且与判定语义一致 */
    if (sizeof(AgentxxPluginPermissionPathQuery) % 8 != 0) {
        return 95;
    }
    if (AGENTXX_PLUGIN_PERMISSION_DECISION_DENY == AGENTXX_PLUGIN_PERMISSION_DECISION_ALLOW
        || AGENTXX_PLUGIN_PERMISSION_DECISION_ALLOW == AGENTXX_PLUGIN_PERMISSION_DECISION_ASK
        || AGENTXX_PLUGIN_PERMISSION_DECISION_DENY == AGENTXX_PLUGIN_PERMISSION_DECISION_ASK) {
        return 96;
    }
    return 0;
}
