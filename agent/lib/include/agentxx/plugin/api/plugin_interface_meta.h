/// agentxx 插件接口表的元信息特化 (最低兼容版本 + 基线字节数)
///
/// 每张表在这里提供一份 `pluginxx::InterfaceMeta` 特化与两条自检:
/// - `_BASELINE_SIZE >= 8` (表头本身就是 8 字节);
/// - `_BASELINE_SIZE <= sizeof(表)` (基线不能超过完整布局)。
///
/// 集中放一处是为了清点: 表数量、特化数量、`boundaries` 测试的逐表校验都对着这一份
/// 文件。**新增接口表时, 除了表头四件套, 还必须在这里补一条特化** —— 漏补不会编译
/// 失败 (未特化时按"整表必须齐全"处理), 因此由 `boundaries` 测试逐表核对数量。
///
/// 由 `plugin_api.h` / `client_plugin_api.h` 在表声明之后自动包含, 使用方无需显式包含。
#ifndef AGENTXX_PLUGIN_API_PLUGIN_INTERFACE_META_H
#define AGENTXX_PLUGIN_API_PLUGIN_INTERFACE_META_H

#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/api/plugin_api.h"
#include "pluginxx/api/interface_meta.h"

namespace pluginxx {

/* ==================== agent 侧 (agentxx.agent.*) ==================== */

template<>
struct InterfaceMeta<AgentxxPluginToolsInterface> {
    static constexpr int32_t  min_version   = AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_BASELINE_SIZE;
};

static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_BASELINE_SIZE <= sizeof(AgentxxPluginToolsInterface));

template<>
struct InterfaceMeta<AgentxxPluginControlInterface> {
    static constexpr int32_t  min_version   = AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL_BASELINE_SIZE;
};

static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL_BASELINE_SIZE >= 8u);
static_assert(
    AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL_BASELINE_SIZE <= sizeof(AgentxxPluginControlInterface)
);

template<>
struct InterfaceMeta<AgentxxPluginPermissionInterface> {
    static constexpr int32_t  min_version   = AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_BASELINE_SIZE;
};

static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_BASELINE_SIZE >= 8u);
static_assert(
    AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_BASELINE_SIZE <= sizeof(AgentxxPluginPermissionInterface)
);

template<>
struct InterfaceMeta<AgentxxPluginSessionInterface> {
    static constexpr int32_t  min_version   = AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION_BASELINE_SIZE;
};

static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION_BASELINE_SIZE >= 8u);
static_assert(
    AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION_BASELINE_SIZE <= sizeof(AgentxxPluginSessionInterface)
);

template<>
struct InterfaceMeta<AgentxxPluginModelInterface> {
    static constexpr int32_t  min_version   = AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL_BASELINE_SIZE;
};

static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL_BASELINE_SIZE <= sizeof(AgentxxPluginModelInterface));

template<>
struct InterfaceMeta<AgentxxPluginPromptInterface> {
    static constexpr int32_t  min_version   = AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT_BASELINE_SIZE;
};

static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT_BASELINE_SIZE <= sizeof(AgentxxPluginPromptInterface));

template<>
struct InterfaceMeta<AgentxxPluginResourcesInterface> {
    static constexpr int32_t  min_version   = AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES_BASELINE_SIZE;
};

static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES_BASELINE_SIZE >= 8u);
static_assert(
    AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES_BASELINE_SIZE <= sizeof(AgentxxPluginResourcesInterface)
);

template<>
struct InterfaceMeta<AgentxxPluginGraphInterface> {
    static constexpr int32_t  min_version   = AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH_BASELINE_SIZE;
};

static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH_BASELINE_SIZE <= sizeof(AgentxxPluginGraphInterface));

template<>
struct InterfaceMeta<AgentxxPluginMountInterface> {
    static constexpr int32_t  min_version   = AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT_BASELINE_SIZE;
};

static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT_BASELINE_SIZE <= sizeof(AgentxxPluginMountInterface));

template<>
struct InterfaceMeta<AgentxxPluginRuntimeInterface> {
    static constexpr int32_t  min_version   = AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME_BASELINE_SIZE;
};

static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME_BASELINE_SIZE <= sizeof(AgentxxPluginRuntimeInterface));

template<>
struct InterfaceMeta<AgentxxPluginAgentTypeInterface> {
    static constexpr int32_t  min_version   = AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE_BASELINE_SIZE;
};

static_assert(AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE_BASELINE_SIZE >= 8u);
static_assert(
    AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE_BASELINE_SIZE <= sizeof(AgentxxPluginAgentTypeInterface)
);

/* ==================== 共享表 (agentxx.client.ui_content) ==================== */

// 声明式界面表 (`agentxx.client.ui_content`) 用的是共享库的 `PluginxxUiInterface`: 它的 `InterfaceMeta` 特化
// 与两条自检在 `pluginxx/api/interface_meta.h` 里 (本头已经包含那个头), 这里不再重复。

/* ==================== client 侧 (agentxx.client.*) ==================== */

template<>
struct InterfaceMeta<AgentxxClientUiInterface> {
    static constexpr int32_t  min_version   = AGENTXX_INTERFACE_CLIENT_UI_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_INTERFACE_CLIENT_UI_BASELINE_SIZE;
};

static_assert(AGENTXX_INTERFACE_CLIENT_UI_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_INTERFACE_CLIENT_UI_BASELINE_SIZE <= sizeof(AgentxxClientUiInterface));

template<>
struct InterfaceMeta<AgentxxClientSessionInterface> {
    static constexpr int32_t  min_version   = AGENTXX_INTERFACE_CLIENT_SESSION_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_INTERFACE_CLIENT_SESSION_BASELINE_SIZE;
};

static_assert(AGENTXX_INTERFACE_CLIENT_SESSION_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_INTERFACE_CLIENT_SESSION_BASELINE_SIZE <= sizeof(AgentxxClientSessionInterface));

template<>
struct InterfaceMeta<AgentxxClientWireInterface> {
    static constexpr int32_t  min_version   = AGENTXX_INTERFACE_CLIENT_WIRE_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_INTERFACE_CLIENT_WIRE_BASELINE_SIZE;
};

static_assert(AGENTXX_INTERFACE_CLIENT_WIRE_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_INTERFACE_CLIENT_WIRE_BASELINE_SIZE <= sizeof(AgentxxClientWireInterface));

template<>
struct InterfaceMeta<AgentxxClientSelfInterface> {
    static constexpr int32_t  min_version   = AGENTXX_INTERFACE_CLIENT_SELF_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_INTERFACE_CLIENT_SELF_BASELINE_SIZE;
};

static_assert(AGENTXX_INTERFACE_CLIENT_SELF_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_INTERFACE_CLIENT_SELF_BASELINE_SIZE <= sizeof(AgentxxClientSelfInterface));

template<>
struct InterfaceMeta<AgentxxClientTimerInterface> {
    static constexpr int32_t  min_version   = AGENTXX_INTERFACE_CLIENT_TIMER_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_INTERFACE_CLIENT_TIMER_BASELINE_SIZE;
};

static_assert(AGENTXX_INTERFACE_CLIENT_TIMER_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_INTERFACE_CLIENT_TIMER_BASELINE_SIZE <= sizeof(AgentxxClientTimerInterface));

template<>
struct InterfaceMeta<AgentxxClientKeybindInterface> {
    static constexpr int32_t  min_version   = AGENTXX_INTERFACE_CLIENT_KEYBIND_MIN_VERSION;
    static constexpr uint32_t baseline_size = AGENTXX_INTERFACE_CLIENT_KEYBIND_BASELINE_SIZE;
};

static_assert(AGENTXX_INTERFACE_CLIENT_KEYBIND_BASELINE_SIZE >= 8u);
static_assert(AGENTXX_INTERFACE_CLIENT_KEYBIND_BASELINE_SIZE <= sizeof(AgentxxClientKeybindInterface));

} // namespace pluginxx

#endif /* AGENTXX_PLUGIN_API_PLUGIN_INTERFACE_META_H */
