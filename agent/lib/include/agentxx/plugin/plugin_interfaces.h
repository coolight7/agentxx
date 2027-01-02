/// agentxx 插件接口协商 (三层协商的声明/校验基础设施)
///
/// 背景: client 主程序形态多样 (cli/tui/gui/第三方 app), 各自支持的插件接口
/// 不同; server (server-io) 仅有 libagentxx 一个实现, agent 侧接口集 ≡ 核心
/// 约定 + 全部标准接口表 (版本匹配即全集)。协商机制因此是不对称的:
/// 机制通用, 实际起作用的限制集中在 client 侧。
///
/// 三层设计 (详见 [plugins.md](/docs/zh-cn/design/plugins.md) 4.7):
/// 1. 声明层: 插件 plugin.yaml `interfaces.require/optional` 列出依赖的接口
///    名 (稳定字符串: 本项目内置为 "agentxx.agent.*" / "agentxx.client.*",
///    第三方私有接口用 "<vendor>.*"; agent 侧可用接口表 IID 精确声明,
///    如 "agentxx.agent.tools"/"agentxx.agent.prompt");
/// 2. 校验层: 主程序加载前按前缀过滤出本侧声明, 与主程序支持集比对 ——
///    require 未满足 → 跳过加载 (INFO + 原因记录, 非错误: 同一插件目录
///    服务多种主程序是预期情况); 声明了本侧接口却缺对应入口符号 → 明确报错;
/// 3. 决策层: 插件 entry 内经 query_interface 判空 / EVENT_READY 与
///    get_client_state 的 "interfaces" 字符串数组自行决定启用哪些功能;
///    声明式界面经 "agentxx.client.ui_content" 接口表访问；命令 / toast / 装饰 / overlay 经 "agentxx.client.ui" (表内不支持项为 NULL
///    函数指针)
///
/// 命名规范: "agentxx." 为本项目内置接口的保留命名空间, 第三方插件不得使用
/// (第三方私有接口用 "<vendor>.<name>", 主程序不认识的名称一律视为不支持);
/// 前缀过滤规则见 [sideCaresAboutInterface]。
///
/// api_version 限制 (要求 >= 当前基准版本) 保留且不被本机制替代: 核心结构体
/// 是 C 结构, 老主程序+新插件按新偏移读字段是 UB —— 接口协商只解决"功能子集"方面。
/// COM 风格接口表机制使未来新增能力不再动全局版本号: 每个接口表自带 version
/// 字段独立演进。
///
/// 归属: 接口**清单解析** (plugin.yaml interfaces 段) 属插件框架, 见
/// `pluginxx/host/manifest.h` 的 [pluginxx::PluginManifestInterfaces];
/// **清单目录与协商规则**属主程序业务 (需要知道本主程序实现了哪些表), 因此留在 agentxx。
#ifndef AGENTXX_PLUGIN_INTERFACES_H
#define AGENTXX_PLUGIN_INTERFACES_H

#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/api/plugin_api.h"
#include "pluginxx/api/net.h"
#include "pluginxx/host/manifest.h"

#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace plugin {
/// ==================== 接口协商 (三层协商的声明/校验基础设施) ====================
///
/// 背景: client 主程序形态多样 (cli/tui/gui/第三方 app), 各自支持的插件接口
/// 不同; server (server-io) 仅有 libagentxx 一个实现, agent 侧接口集 ≡ 核心
/// 约定 + 全部标准接口表 (版本匹配即全集)。协商机制因此是不对称的:
/// 机制通用, 实际起作用的限制集中在 client 侧。
///
/// 三层设计 (详见 [plugins.md](/docs/zh-cn/design/plugins.md) 4.7):
/// 1. 声明层: 插件 plugin.yaml `interfaces.require/optional` 列出依赖的接口
///    名 (稳定字符串: 本项目内置为 "agentxx.agent.*" / "agentxx.client.*",
///    第三方私有接口用 "<vendor>.*"; agent 侧可用接口表 IID 精确声明,
///    如 "agentxx.agent.tools"/"agentxx.agent.prompt");
/// 2. 校验层: 主程序加载前按前缀过滤出本侧声明, 与主程序支持集比对 ——
///    require 未满足 → 跳过加载 (INFO + 原因记录, 非错误: 同一插件目录
///    服务多种主程序是预期情况); 声明了本侧接口却缺对应入口符号 → 明确报错;
/// 3. 决策层: 插件 entry 内经 query_interface 判空 / EVENT_READY 与
///    get_client_state 的 "interfaces" 字符串数组自行决定启用哪些功能;
///    声明式界面经 "agentxx.client.ui_content" 接口表访问；命令 / toast / 装饰 / overlay 经 "agentxx.client.ui" (表内不支持项为 NULL
///    函数指针)
///
/// 命名规范: "agentxx." 为本项目内置接口的保留命名空间, 第三方插件不得使用
/// (第三方私有接口用 "<vendor>.<name>", 主程序不认识的名称一律视为不支持);
/// 前缀过滤规则见 sideCaresAboutInterface。
///
/// api_version 限制 (要求 >= 当前基准版本) 保留且不被本机制替代: 核心结构体是 C 结构,
/// 老主程序+新插件按新偏移读字段是 UB —— 接口协商只解决"功能子集"方面。
/// COM 风格接口表机制使未来新增能力不再动全局版本号: 每个接口表自带
/// version 字段独立演进。

/// 已知接口名常量 (稳定约定; 第三方私有接口用 "<vendor>.<name>" 自定义,
/// 主程序不认识的名称一律视为不支持 —— 安全失败)
namespace plugin_interfaces {
/// 元接口: 主程序实现完整核心约定
/// ([plugin_api.h](/agent/lib/include/agentxx/plugin/api/plugin_api.h) v1
/// 核心 vtable) + 标准接口表全集 (libagentxx 即此类主程序); 精简第三方主程序
/// 可仅声明实际实现的下述子集
inline constexpr std::string_view AgentCore = "agentxx.agent.core";
/// COM 风格接口表 IID (与 plugin_api.h 的 AGENTXX_PLUGIN_INTERFACE_AGENT_* 宏以及
/// agentxx_table_ids.h 的通用表 IID 一一对应; 清单 interfaces.require 可按插件实际查询的表精确声明)
inline constexpr std::string_view AgentTools = AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS;
/// 广播 (频道声明 / 发布 / 订阅 / 读 / 结束) —— 取代已删的 `agentxx.agent.event`
inline constexpr std::string_view AgentBroadcasts   = AGENTXX_INTERFACE_BROADCASTS;
/// 能力 (声明 + 实现行 + 调用)
inline constexpr std::string_view AgentCapabilities = AGENTXX_INTERFACE_CAPABILITIES;
/// 网络 (HTTP / TCP / WS / UDP; 插件不直接建连接)
inline constexpr std::string_view AgentNet          = AGENTXX_INTERFACE_NET;
inline constexpr std::string_view AgentScheduler    = AGENTXX_INTERFACE_SCHEDULER;
inline constexpr std::string_view AgentSession      = AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION;
inline constexpr std::string_view AgentPlugins      = AGENTXX_INTERFACE_PLUGINS;
inline constexpr std::string_view AgentConfig       = AGENTXX_INTERFACE_CONFIG;
inline constexpr std::string_view AgentPrompt       = AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT;
inline constexpr std::string_view AgentJson         = AGENTXX_INTERFACE_JSON;
inline constexpr std::string_view AgentLog          = AGENTXX_INTERFACE_LOG;
inline constexpr std::string_view AgentResources    = AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES;
inline constexpr std::string_view AgentModel        = AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL;
inline constexpr std::string_view AgentCancel  = AGENTXX_INTERFACE_CANCEL;
inline constexpr std::string_view AgentTasks   = AGENTXX_INTERFACE_TASKS;

/// ---- client 侧: 接口表名 + 细粒度能力名 (映射到 `agentxx.client.ui` 表的非空成员) ----
/// 客户端自有界面能力表整体 (`agentxx.client.ui`: 命令 / toast / 工具装饰 / 动作回调 /
/// overlay): 声明它等价于"需要这些子能力全部"; 只有覆盖全部子能力的主程序才会声明本项
/// (tui; cli 只有 toast/command 故不声明)。插件应优先按下方的细粒度能力名精确声明自己
/// 实际使用的子能力 —— 声明表整体会让"主程序缺某子能力"变成"整个插件不可加载/告警"
inline constexpr std::string_view ClientUi         = AGENTXX_INTERFACE_CLIENT_UI;
/// 声明式界面表 (`agentxx.client.ui_content`, 共享库的 `PluginxxUiInterface` 原样):
/// 声明项 / 内容 / 插件自建插槽 / 通知。能渲染插件声明的界面的主程序才声明本项;
/// 具体某个插槽能不能画, 看 `get_client_state()` 的 `ui.slots`
inline constexpr std::string_view ClientDeclarativeUi = AGENTXX_INTERFACE_UI;
/// 客户端广播: 插件端的客户端事件与跨端插件数据都走 `<应用名>.broadcasts`
inline constexpr std::string_view ClientBroadcasts = AGENTXX_INTERFACE_BROADCASTS;
/// 客户端网络: 与 agent 侧同一个 `PluginNetService`
inline constexpr std::string_view ClientNet        = AGENTXX_INTERFACE_NET;
inline constexpr std::string_view ClientToast      = "agentxx.client.toast";
/// 全局快捷键: 主程序提供 `agentxx.client.keybind` 表 (注册/注销/列表),
/// 快捷键在表单控件有焦点时同样生效 (见该表说明)
inline constexpr std::string_view ClientKeybind     = AGENTXX_INTERFACE_CLIENT_KEYBIND;
/// 定时器: 主程序提供 `agentxx.client.timer` 表 (一次性/周期定时器 + 区域可见性查询);
/// 主程序动画等级为 Disabled 时拒绝注册 (插件据此降级为静态展示)
inline constexpr std::string_view ClientTimer = AGENTXX_INTERFACE_CLIENT_TIMER;
/// 工具消息装饰与工具行内容 (ui 表 update_tool_decor 与 `agentxx.client.tool` 上的
/// 声明项 + 内容; TUI 声明, CLI 无消息渲染面不声明)
inline constexpr std::string_view ClientMsgDecor    = "agentxx.client.msg_decor";
inline constexpr std::string_view ClientCommand     = "agentxx.client.command";
/// 通用交互 (ui 表 v3 bind/unbind + button 拾取派发; TUI 声明, CLI 不声明)
inline constexpr std::string_view ClientAction = "agentxx.client.action";
/// 通用 overlay (ui 表 v3 open/close; TUI 声明, CLI 不声明)
inline constexpr std::string_view ClientOverlay = "agentxx.client.overlay";
/// 组件描述能力: 主程序能渲染 `agentxx.ui.item` 全部组件 (横排/分组/折叠/表格/树/键值/
/// 趋势图/计量条/控件/提交行); 未声明时插件应只推旧 kind (text/button/progress 等)
/// 或改用 `fallback`。与 ui 表成员无关, 只作能力协商用。
inline constexpr std::string_view ClientComponents = "agentxx.client.components";
/// 插件表单: 主程序支持控件交互与结果回传 (`__submit`/`__cancel`/`commitOnPick`
/// 经动作通道回传 `{"values":{控件 id: 值}}`); 未声明时控件只作展示
inline constexpr std::string_view ClientForm = "agentxx.client.form";
/// 区域尺寸通知: 主程序在布局后把可用宽高告知插件 (`agentxx.client.ui_layout`
/// 频道 + `get_client_state().regions` 快照); 未声明时插件按固定宽度排版
inline constexpr std::string_view ClientLayout = "agentxx.client.layout";

/// 客户端界面完整支持集: 声明式界面表 + `agentxx.client.ui` 表整体 + 全部细粒度能力
/// - 能渲染插件声明的界面并支持命令 / 快捷键 / 定时器等交互的主程序 (TUI、FFI 门面)
///   直接用这一份, 不再各自抄一遍名字
/// - 只有部分能力的主程序 (cli 只有 toast / command) 自己挑要声明的项
inline constexpr std::string_view kClientUiFullInterfaces[] = {
    ClientUi,
    ClientDeclarativeUi,
    ClientToast,
    ClientCommand,
    ClientMsgDecor,
    ClientAction,
    ClientOverlay,
    ClientComponents,
    ClientForm,
    ClientLayout,
    ClientTimer,
    ClientKeybind,
};
} // namespace plugin_interfaces

/// 主程序支持的接口集合 (稳定名字符串; io 线程构建后只读)
using InterfaceSet = std::set<std::string, std::less<>>;

/// 上面 [plugin_interfaces::kClientUiFullInterfaces] 组成的接口集合 (完整客户端界面)
inline InterfaceSet clientUiFullInterfaceSet() {
    InterfaceSet out;
    for (const auto name : plugin_interfaces::kClientUiFullInterfaces) {
        out.emplace(name);
    }
    return out;
}
bool sideCaresAboutInterface(std::string_view name, bool agentSide);

/// 单侧接口要求检查结果
struct InterfaceCheckResult {
    bool                     satisfied = true; ///< require 是否全部满足
    std::vector<std::string> missingRequired;  ///< 本侧缺失的必选接口
    std::vector<std::string> missingOptional;  ///< 本侧缺失的可选接口 (仅警告)
};

/// 检查插件声明的接口是否被主程序支持集满足 (按前缀过滤出本侧相关项;
/// agentSide=true 表示以 agent 主程序角度检查, false 为 client 主程序角度)
InterfaceCheckResult checkInterfacesForSide(
    const pluginxx::PluginManifestInterfaces& decl,
    const InterfaceSet&                       hostSupported,
    bool                                      agentSide
);

/// require 列表隐含的入口符号需求:
/// - 含任何 agentxx.agent.* (或无前缀/vendor 前缀) → 需要 agent 入口符号
/// - 含任何 agentxx.client.* (或无前缀/vendor 前缀) → 需要 client 入口符号
/// 用于加载路径的 dlsym 意图预检: 声明了某侧接口却未导出该侧入口 → 明确报错
struct RequiredEntrySides {
    bool agentEntry  = false;
    bool clientEntry = false;
};

RequiredEntrySides requiredEntrySides(const std::vector<std::string>& interfaces);

} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_INTERFACES_H */
