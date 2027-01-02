#pragma once

#include "agentxx/base/access_policy.h"
#include "agentxx/base/media_attachment.h"
#include "agentxx/base/subagent_task.h"
#include "agentxx/util/tool_result.h"
#include "agentxx/verify/tool_module.h"
#include "neograph/graph/cancel.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace events {

/// 事件总线 topic 命名空间常量
/// - 命名约定 (唯一一份实现: `agentxx/event/naming.h`):
///   - 内置 agent 端: `agentxx.agent.<域>[.<细节>]`
///   - 内置 client 端: `agentxx.client.<域>[.<细节>]`
///   - 插件: `plugin.<插件名>.<自由部分>` (插件写全名, 框架只校验不补前缀)
///   - 主体模块只通过这些 topic 字符串与 EventBus 交互
struct Topic {
    /// ===== 单向事件 (EventStream<T>) =====
    /// agent 生命周期: EventAgentTurnStart / EventAgentTurnEnd
    inline static constexpr std::string_view AgentTurnStart{"agentxx.agent.turn.start"};
    inline static constexpr std::string_view AgentTurnEnd{"agentxx.agent.turn.end"};

    /// 模型调用: EventModelCallStart / EventModelToken / EventModelCallEnd
    inline static constexpr std::string_view ModelCallStart{"agentxx.agent.model.start"};
    inline static constexpr std::string_view ModelToken{"agentxx.agent.model.token"};
    inline static constexpr std::string_view ModelCallEnd{"agentxx.agent.model.end"};

    /// 工具调用: EventToolCallStart / EventToolCallEnd
    inline static constexpr std::string_view ToolCallStart{"agentxx.agent.tool.start"};
    inline static constexpr std::string_view ToolCallEnd{"agentxx.agent.tool.end"};

    /// 通用显示输出: EventDisplay
    inline static constexpr std::string_view Display{"agentxx.agent.io.display"};

    /// 用户输入 (前端发布): EventUserInput
    inline static constexpr std::string_view UserInput{"agentxx.agent.io.user_input"};

    /// 取消控制信号: EventCancel
    inline static constexpr std::string_view Cancel{"agentxx.agent.io.cancel"};

    /// 错误: EventError
    inline static constexpr std::string_view Error{"agentxx.agent.error"};

    /// 轮次开始 (载荷 std::string 的 JSON; 插件 SDK 基类据此清除会话取消标记)
    inline static constexpr std::string_view AgentRoundStart{"agentxx.agent.round.start"};

    /// ===== 请求-响应事件 (RequestResponseStream<TReq, TResp>) =====
    /// 中断 HIL: RequestInterrupt / RespInterrupt
    inline static constexpr std::string_view Interrupt{"agentxx.agent.service.interrupt"};

    /// 权限询问: RequestPermission / RespPermission
    inline static constexpr std::string_view Permission{"agentxx.agent.service.permission"};

    /// subagent 委派 (统一批量语义): RequestSubagentBatch / RespSubagentBatch
    /// - 单任务与多任务统一为 tasks 数组 (单任务 = 1 个 task)
    inline static constexpr std::string_view Subagent{"agentxx.agent.service.subagent"};

    /// subagent 进度 (单向, 供 UI 观测): EventSubagentProgress
    inline static constexpr std::string_view SubagentProgress{"agentxx.agent.subagent.progress"};

    /// 跨 agent 查询: RequestCrossAgent / RespCrossAgent
    /// - 任一 agent (含 subagent) 可向指定 agentName 发起查询
    /// - 目标 agent 的持有者 (AgentHost) 应答
    inline static constexpr std::string_view CrossAgent{"agentxx.agent.service.crossagent"};

    /// 工具执行权限检查: RequestToolPermissionCheck / RespToolPermissionCheck
    inline static constexpr std::string_view ToolPermissionCheck{
        "agentxx.agent.service.permission.check"
    };

    /// 每会话文件系统隔离边界设置/清除 (单向事件): EventSetSessionIsolation /
    /// EventClearSessionIsolation
    inline static constexpr std::string_view PermissionSetIsolation{
        "agentxx.agent.service.permission.set_isolation"
    };
    inline static constexpr std::string_view PermissionClearIsolation{
        "agentxx.agent.service.permission.clear_isolation"
    };

    /// 授权策略变更 (单向事件): EventAccessPolicyChanged
    inline static constexpr std::string_view PermissionAccessPolicy{
        "agentxx.agent.service.permission.access_policy"
    };

    /// subagent 工具执行 (请求-响应): RequestSubagentExecute / RespSubagentExecute
    inline static constexpr std::string_view SubagentExecute{
        "agentxx.agent.service.subagent.execute"
    };

    /// agent 会话服务: 三个工具各自一对请求-响应
    /// - run / cancel / query 共用同一域, 但同一条总线上的主题只能对应一种类型
    inline static constexpr std::string_view AgentRun{"agentxx.agent.service.agent.run"};
    inline static constexpr std::string_view AgentCancel{"agentxx.agent.service.agent.cancel"};
    inline static constexpr std::string_view AgentQuery{"agentxx.agent.service.agent.query"};

    /// 文本 Token 估算服务 (同步服务)
    inline static constexpr std::string_view TokenCount{"agentxx.agent.service.token.count"};

    /// 上下文手动压缩 (单向事件): EventCompactContext
    inline static constexpr std::string_view SummarizationCompact{
        "agentxx.agent.service.summarization.compact"
    };

    /// 上下文压缩完成 (单向事件): EventCompactContextDone
    /// - 压缩是异步长任务 (发起事件只表示"已受理"), 需要知道完成时刻的调用方
    ///   (如会话服务端点的 `session.compact` 命令应答) 订阅本主题
    /// - 每条提前退出路径也会发布 `ok=false`, 订阅方不会一直等下去
    inline static constexpr std::string_view SummarizationCompactDone{
        "agentxx.agent.service.summarization.compact.done"
    };

    /// ===== 单向事件: 事件中心生命周期 =====
    /// 值到达 / 流结束: EventHubValue / EventHubEnded
    /// - 在 `agentxx.agent.hub.` 段, 不在事件中心收值的 `agentxx.agent.event.` / `agentxx.protect.event.` 段里,
    ///   因此不会被事件中心自己的前缀订阅再吃回去
    inline static constexpr std::string_view HubValue{"agentxx.agent.hub.value"};
    inline static constexpr std::string_view HubEnded{"agentxx.agent.hub.ended"};

    /// ===== 主程序约定事件 (双端插件协作) =====
    /// agent 端有客户端接入/重连 (载荷 std::string 的 JSON)
    inline static constexpr std::string_view HostClientAttached{
        "agentxx.agent.host.client_attached"
    };
    /// agent 端已加载插件清单 (载荷 std::string 的 JSON)
    inline static constexpr std::string_view HostServerPlugins{"agentxx.agent.host.server_plugins"};
    /// client 端主程序接口集上报 (client → agent; 载荷 std::string 的 JSON)
    inline static constexpr std::string_view ClientInterfaces{
        "agentxx.client.host.client_interfaces"
    };
};

/// ===== agent 生命周期 =====

struct EventAgentTurnStart {
    std::string agentName;
    std::string sessionId;
    std::string userInput; // 本轮用户输入
};

struct EventAgentTurnEnd {
    std::string agentName;
    std::string sessionId;
    bool        hasError = false;
    std::string errorMessage;
};

/// ===== 模型调用 =====

struct EventModelCallStart {
    std::string agentName;
    std::string sessionId;
};

struct EventModelToken {
    std::string agentName;
    std::string sessionId;
    std::string token;            // 增量 token
    std::string kind = "content"; // "content" | "thinking"
};

struct EventModelCallEnd {
    std::string agentName;
    std::string sessionId;
    /// 本轮 LLM 调用产生的 assistant 消息 content (完整, 非 token 流)
    std::string content;
    /// token 使用量 (若 provider 提供)
    std::optional<int> totalTokens;
};

/// ===== 工具调用 =====

struct EventToolCallStart {
    std::string agentName;
    std::string sessionId;
    std::string toolName;
    std::string toolCallId;
    /// 原始 arguments json 字符串 (便于 UI 展示)
    std::string arguments;
};

struct EventToolCallEnd {
    std::string agentName;
    std::string sessionId;
    std::string toolName;
    std::string toolCallId;
    /// tool 执行结果 (已截断/摘要后的可见内容)
    std::string result;
    /// 终态; 订阅方**不得**靠结果文本判断成败
    agentxx::util::ToolStatus status = agentxx::util::ToolStatus::Ok;
};

/// ===== subagent =====

struct EventSubagentProgress {
    /// subagent 会话标识 (父端 correlationId 或 subagent sessionId)
    std::string subagentId;
    std::string agentName;
    /// 进度类型: "token" | "tool_start" | "tool_end" | "turn_end"
    std::string kind;
    std::string data;
    /// agent 节点容器里的 agent 唯一 id (AgentHost 发布时填充; 旧发布方为空)
    std::string agentId;
    /// 父 agent id (AgentHost 发布时填充; 空 = 根/旧发布方)
    std::string parentAgentId;
};

/// ===== IO =====

struct EventDisplay {
    std::string agentName;
    /// 显示级别: "info" | "token" | "tool" | "error" | "interrupt"
    std::string level;
    std::string content;
};

struct EventUserInput {
    std::string agentName;
    std::string sessionId;
    std::string content;
};

struct EventCancel {
    std::string sessionId;
    std::string agentName;
};

struct EventError {
    std::string agentName;
    std::string sessionId;
    std::string message;
    std::string where; // 节点/模块名
};

/// ===== 请求-响应: 中断 HIL =====
/// - 中断请求由 Session 在捕获 NodeInterrupt 后发出
/// - 处理者 (InterruptHandler / UI 模块) 写回用户输入

struct RequestInterrupt {
    std::string agentName;
    std::string sessionId;
    /// 中断源节点名
    std::string interruptNode;
    /// 中断源节点值 (原始值, 供 UI 展示)
    std::string interruptValue;
    /// 中断处理句柄名 (对应 InterruptHandleArg.name), 如 "default"/"subagent"
    std::string handleName;
    /// 中断参数原始 json (单个 InterruptHandleArg 的序列化)
    std::string interruptArgsJson;
    /// 中断结果写回的 resultId (对应 InterruptHandleArg.resultId)
    std::string resultId;
    /// 这次询问的请求编号 (同一会话里每开一个中断位置加一)
    uint64_t requestId = 0;
    /// 发起询问时的写入代次 (取消之后代次变了, 旧应答作废)
    uint64_t epoch = 0;
};

struct RespInterrupt {
    /// 是否已处理 (false=放弃/取消, true=有结果)
    bool handled = false;
    /// 写回到 interruptResult channel 的值 (json 字符串)
    std::string resultJson;
    /// 回显请求的编号与代次 (与请求不一致的应答由 AgentRunner 判为失效)
    uint64_t requestId = 0;
    uint64_t epoch = 0;
};

/// ===== 请求-响应: 权限询问 =====
/// - 权限策略判定留在 PermissionMiddlewareHandle 栈内
/// - 当策略为 INTERRUPT 时, 走总线询问用户/外部授权者

struct RequestPermission {
    std::string agentName;
    std::string sessionId;
    std::string toolName;
    /// 权限分类: "filesystem_read" | "filesystem_write" | "command" | ...
    std::string category;
    /// 受权限约束的目标 (如路径/命令)
    std::string target;
    /// tool 调用参数 json
    std::string argumentsJson;
};

struct RespPermission {
    enum class Decision {
        Allow,
        Deny
    };
    // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节
    /// 拒绝原因 (供 LLM/日志参考)
    std::string reason;
    Decision    decision = Decision::Deny;
    /// 用户是否选择"记住本次选择" (权限询问卡片的 remember 勾选项):
    /// - true 时由请求方 ([PermissionMiddlewareHandle]) 按本次 target 为其子树
    ///   注册允许/拒绝规则, 后续同目标访问直接按规则处理, 不再询问
    /// - 应答者只回传用户意图, 不参与规则注册 (规则表归权限中间件所有);
    ///   取消/未提交 (结果无 values) 时应答者需保持为 false
    bool remember = false;
    /// 用户是否选择"完全授权所有权限" (权限询问卡片的 allowAll 勾选项):
    /// - true 时由请求方 ([PermissionMiddlewareHandle]) 把根默认授权策略切成
    ///   allow, 后续不再询问权限, 允许任意权限访问; 但配置文件中显式拒绝的
    ///   路径与工作区隔离保持拒绝
    bool allowAll = false;
};

/// ===== 请求-响应: subagent 委派 (统一批量) =====
/// - 父 agent 经 NodeInterrupt 触发 subagent 委派中断 (中断名统一为 "subagent")
/// - Session 发出 RequestSubagentBatch, AgentHost 应答
/// - 响应到达后 Session resume 父 graph, 注入结果

/// 单个子代理任务: 与后台任务提交共用 [agentxx::base::SubagentTask] 这一份字段定义
/// (带 `async` 标记是否后台提交)
using SubagentBatchItem = agentxx::base::SubagentTask;

struct RequestSubagentBatch {
    std::string parentAgentName;
    std::string parentSessionId;
    /// 父会话取消令牌 (可空): 取消时级联中止全部在跑子代理
    std::shared_ptr<neograph::graph::CancelToken> cancelToken;
    std::vector<SubagentBatchItem>                tasks;
};

/// ===== 请求-响应: 跨 agent 查询 =====
/// - 任一 agent (含 subagent) 向另一指定 agent 发起查询
/// - 目标 agent 持有者 (AgentHost) 注册 server 响应
/// - 实现 agent 间 actor 式通信

struct RequestCrossAgent {
    /// 发起查询的 agent 名
    std::string fromAgent;
    /// 发起方的会话 id
    std::string fromSessionId;
    /// 目标 agent 名
    std::string toAgent;
    /// 查询消息 (user role 内容)
    std::string message;
};

struct RespCrossAgent {
    /// 目标 agent 的回复内容
    std::string content;
    bool        hasError = false;
    std::string errorMessage;
};

/// ===== subagent 批量结果 =====
/// - 单个 interrupt 携带 N 个子任务, AgentHost 并发运行
/// - 用于一轮内派发多个独立 subagent (如并行研究 + 编码)

struct RespSubagentBatchItem {
    std::string resultId;
    std::string content;
    bool        hasError  = false;
    bool        Canceled = false;
    std::string errorMessage;
    /// agent 节点容器派生时的 agent 唯一 id (AgentHost 填充; 节点已回收, 仅用于日志/关联)
    std::string agentId;
    /// 会话 id (会话有存储时填充; 没有存储时不填)
    std::string sessionId;
};

struct RespSubagentBatch {
    std::vector<RespSubagentBatchItem> results;
};

/// ===== agent 会话服务 (Topic::AgentService) =====
/// - 三个模型工具经同一主题请求 AgentHost: `opt` 区分 run / cancel / query
/// - 请求与响应都按 opt 取各自的字段 (未用字段留空)

/// 会话创建与运行请求 (所有入口共用这一份字段)
///
/// - 模型工具 `agentxx_agent_run` 只填前六个字段, 服务端按预设补其余项
/// - 代码与插件填完整字段 (可指定会话种类 / 是否写会话库 / 接受外部输入 / 模型 /
///   系统提示词 / 工具 / 挂载 / 工作目录 / 语言 / 权限)
/// - 一次性子代理 (`acceptExternalInput = false`) 用同一份实现, 跑一轮后释放
struct RequestAgentRun {
    /// 目标 agent 会话 id; 空 = 新建一个 agent 会话
    std::string agentSessionId;
    /// agent 模板名 (空 = 默认 `agentxx.agent_task`)
    std::string agentType;
    /// 作为 user 消息加入 agent 会话的正文
    std::string message;
    /// 随这条消息发送的媒体附件 (图片 / 音频 / 视频; 最多 5 个)
    std::vector<agent::MediaAttachment> attachments;
    /// 调用方 agent 的会话 id (执行层注入的 `sessionId`, 不是模型参数)
    std::string callerSessionId;
    /// 调用方 agent 的 agentId (由总线服务端登记处填写, 不是模型参数)
    std::string callerAgentId;

    // ---- 会话创建参数 ----

    /// 会话种类 (空 = `subagent`; 取值 `agent` / `subagent`)
    std::string sessionKind;
    /// 是否写会话库 (空 = 跟随创建者; false = 只在内存)
    std::optional<bool> enableSessionStore;
    /// 是否接受外部输入 (空 = true; false = 一次性子代理: 不建运行时、不登记、不对外可寻址)
    std::optional<bool> acceptExternalInput;
    /// 结构化初始上下文 (可选): 提供时原样转发 (可含 system), 与 message 二选一 (优先)
    std::optional<utilxx_base::Json> messages;
    /// 同上下文模式运行的会话 id (空 = 独立会话): 与父会话共用模型与消息前缀
    std::string sameContextSessionId;
    /// 从父配置继承哪些重量级资源 (空 = 全继承 full())
    std::optional<agent::SubagentInherit> inherit;
    /// 模型名 (空 = 用派生配置的模型 / 默认)
    std::string model;
    /// 系统提示词 (空 = 用 agent 模板或创建者会话的提示词)
    std::string systemPrompt;
    /// 工具策略 (json 数组; 空 = 派生配置默认; `[]` 无工具; `["*"]` 继承父工具; [name...] 白名单)
    std::optional<utilxx_base::Json> tools;
    /// 上下文压缩中间件开关 (空 = 跟随派生配置)
    std::optional<bool> enableSummarization;
    /// 同上下文或带 systemPrompt 时保留调用方给出的 system 消息
    bool keepProvidedSystemMessage = false;
    /// 同上下文运行: 继承父会话上一次请求的工具定义
    bool inheritRequestTools = false;
    /// 本次运行不执行任何工具
    bool toolExecutionDisabled = false;
    /// 插件挂载清单 (与 yaml `plugin.mount` 同构; 空 = 跟随继承)
    std::optional<utilxx_base::Json> pluginMount;
    /// MCP server 清单 (字符串写法 `namespace=url` 或纯 url; 非空时替换继承来的清单)
    std::vector<std::string> mcpServers;
    /// 追加的 skill 目录
    std::vector<std::string> skills;
    /// 追加的 memory 文件
    std::vector<std::string> memoryFiles;
    /// 追加的 RAG 文档目录
    std::vector<std::string> ragDocuments;
    /// 工作目录 (空 = 跟随创建者会话)
    std::string workingDirectory;
    /// 语言 (空 = 跟随创建者)
    std::string language;
    /// 派生会话的授权策略覆盖 (空 = 继承创建者会话; 取值 `ask` / `allow` / `deny`)
    std::string accessPolicy;
};

struct RespAgentRun {
    /// agent 会话 id (新建时是生成的 id)
    std::string agentSessionId;
    /// 跑完后的回复正文 (最近一条 assistant 回复)
    std::string content;
    std::string errorMessage;
    bool        hasError    = false;
    bool        canceled    = false;
    /// 会话停在待处理中断上 (还没跑完)
    bool        interrupted = false;
};

struct RequestAgentCancel {
    std::string agentSessionId;
    /// 可选: 写进日志的取消原因
    std::string reason;
};

struct RespAgentCancel {
    bool        ok = false;
    std::string message;
};

struct RequestAgentQuery {
    std::string agentSessionId;
    /// 查询项: `info` (默认) / `interrupt` / `result`
    std::string opt;
    /// 调用方 agent 的会话 id (查会话库时需要)
    std::string callerSessionId;
    /// 调用方 agent 的 agentId (由总线服务端登记处填写)
    std::string callerAgentId;
};

struct RespAgentQuery {
    bool              ok = false;
    std::string       errorMessage;
    utilxx_base::Json data = utilxx_base::Json::object();
};

/// ===== 权限检查与规则设置 =====

/// 工具执行权限检查 (service.permission.check)
struct RequestToolPermissionCheck {
    std::string       agentName;
    std::string       sessionId;
    std::string       toolName;
    utilxx_base::Json arguments;
};

struct RespToolPermissionCheck {
    bool        allow = true;
    std::string reason;
    /// 判定过程是否向用户发过询问（需要询问时才会问）
    bool        asked = false;
    /// 询问的结果（`asked` 为真时有效；受检工具模块的询问结果就用它）
    verify::AskOutcome askOutcome = verify::AskOutcome::Unavailable;
};

/// 会话文件系统隔离设置 (service.permission.set_isolation)
struct EventSetSessionIsolation {
    std::string sessionId;
    std::string allowPath;
    std::string denyWritePath;
};

/// 会话文件系统隔离清除 (service.permission.clear_isolation)
struct EventClearSessionIsolation {
    std::string sessionId;
};

/// 授权策略变更 (service.permission.access_policy; 单向事件)
///
/// 发布方: [PermissionGroupState] (根默认授权策略变化时; 来源可能是权限询问卡片
/// 的"完全授权"勾选, 也可能是客户端 (TUI Info 侧边栏) 经 WireSetAccessPolicy
/// 的切换请求)。
/// 订阅方: 会话运行时 (SessionRuntime) —— 由 AgentEndpoint 转发为 WirePermissionState
/// 广播给所有已连接客户端, 使多端界面同时更新。
struct EventAccessPolicyChanged {
    /// 根默认授权策略 (`ask` / `allow` / `deny`)
    agentxx::base::AccessPolicy accessPolicy = agentxx::base::AccessPolicy::Ask;
};

/// ===== subagent 工具执行 =====

/// subagent 工具执行请求/响应 (service.subagent.execute)
struct RequestSubagentExecute {
    utilxx_base::Json arguments;
};

struct RespSubagentExecute {
    std::string result;
    bool        hasError = false;
    std::string errorMessage;
};

/// 上下文手动压缩 (service.summarization.compact)
struct EventCompactContext {
    std::string sessionId;
};

/// 上下文压缩完成 (service.summarization.compact.done)
///
/// 发布方: [SummarizationMiddlewareHandle::compactSessionContext] —— **每条**退出路径都发
/// (正常的 ok=true, 没有 agent 上下文/会话/上下文为空等提前退出发 ok=false)。
/// 订阅方: 会话运行时 (SessionRuntime) —— 把排队中的 `compact_context`
/// 命令请求按会话 FIFO 逐个回 `WireAck`, 使调用方知道压缩真的结束了。
struct EventCompactContextDone {
    std::string sessionId;
    bool        ok = false;
};

/// ===== 事件中心 (EventHub) 生命周期 =====
/// - 主题 `agentxx.agent.hub.value` / `agentxx.agent.hub.ended`, 不在事件中心收值的
///   `agentxx.agent.event.` / `agentxx.protect.event.` 段里, 因此不会被事件中心自己的前缀订阅再吃回去 (不自激)
/// - 想观测"谁发布了什么值"的插件/UI 订阅这两个主题即可
struct EventHubValue {
    /// 事件名 (= 总线主题)
    std::string name;
    /// 值 (紧凑 JSON 文本)
    std::string valueJson;
    /// 该事件已发布的值总数
    uint64_t valueCount = 0;
};

struct EventHubEnded {
    std::string name;
    /// `end` 时附带的摘要 (紧凑 JSON 文本, 无摘要时为空)
    std::string summaryJson;
    /// 该事件共发布的值数
    uint64_t valueCount = 0;
};

} // namespace events
} // namespace agentxx
