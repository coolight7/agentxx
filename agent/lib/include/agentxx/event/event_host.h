#pragma once

#include "agentxx/event/events.h"
#include "neograph/graph/cancel.h"
#include <memory>
#include <string>

namespace agentxx {
namespace events {

/// 事件总线持有者总线 (HostBus) topic 命名空间常量
/// - 事件总线持有者 (AgentHost) 是所有 agent (主 agent 与子代理平等) 的注册表与消息路由:
///   主 agent 与子代理都是事件总线持有者中的 AgentNode, 通过事件总线持有者总线交互
/// - 会话级主题在 `agentxx.agent.*` 的其余段 (见 agentxx/event/events.h 的 Topic),
///   本组固定为 `agentxx.agent.host.*`
struct HostTopic {
    /// 派生子代理 (RR): ReqHostSpawn / RespHostSpawn
    /// - 任意 agent 可发起; 不限制嵌套深度与并发数, 父节点的取消令牌级联中止子代理
    inline static constexpr std::string_view AgentSpawn{"agentxx.agent.host.spawn"};
    /// 任意→任意 agent 消息 (RR): ReqHostMessage / RespHostMessage
    /// - 目标 agent 需注册 mailbox; 未注册时返回明确的 not-implemented 错误
    /// - 本地节点直投; 远程 agent (A2A) 由事件总线持有者转发
    inline static constexpr std::string_view AgentMessage{"agentxx.agent.host.message"};
    /// 任意 agent 的进度事件 (单向): EventHostProgress
    /// - 派生子代理与 agent 会话都在运行时发布 (流式片段与轮次结束)
    inline static constexpr std::string_view AgentProgress{"agentxx.agent.host.progress"};
    /// agent 运行结束事件 (单向): EventHostDone
    /// - 事件总线持有者据此回收 AgentNode (生命周期归事件总线持有者)
    /// - agent 会话的驱动循环在跑完轮次后也发布一条, parentAgentId 为创建者 agent
    inline static constexpr std::string_view AgentDone{"agentxx.agent.host.done"};
};

/// ===== 派生子代理 =====

struct ReqHostSpawn {
    /// 发起方 agent id (空 = 事件总线持有者外部/根)
    std::string parentAgentId;
    /// 子代理名称 (模板名/标签)
    std::string name;
    /// 子代理系统提示 (空则用默认)
    std::string systemPrompt;
    /// 派给子代理的任务消息 (user role)
    std::string message;
    /// 指定模型 (空 = 使用配置的 subagent 模型)
    std::string modelName;
    /// 取消令牌 (可空): 取消时级联中止子代理
    std::shared_ptr<neograph::graph::CancelToken> cancelToken;
};

struct RespHostSpawn {
    /// 子代理本次运行的 agent id (节点已回收, 仅用于日志/关联)
    std::string agentId;
    /// 子代理最终输出内容
    std::string content;
    bool        hasError = false;
    std::string errorMessage;
};

/// ===== 跨 agent 消息 =====

struct ReqHostMessage {
    /// 发起方 agent id
    std::string fromAgentId;
    /// 目标 agent id
    std::string toAgentId;
    /// 查询消息 (user role 内容)
    std::string message;
    /// 取消令牌 (可空)
    std::shared_ptr<neograph::graph::CancelToken> cancelToken;
};

struct RespHostMessage {
    /// 目标 agent 的回复内容
    std::string content;
    bool        hasError = false;
    std::string errorMessage;
};

/// ===== agent 进度 / 结束 (单向) =====

struct EventHostProgress {
    /// 产出事件的 agent id
    std::string agentId;
    /// 父 agent id (根为空; agent 会话为创建者 agent)
    std::string parentAgentId;
    /// 进度类型: 流式片段为 "token" | "thinking", 轮次结束为 "turn_end"
    std::string kind;
    std::string data;
};

struct EventHostDone {
    /// 运行结束的 agent id
    std::string agentId;
    /// 父 agent id (根为空; agent 会话为创建者 agent)
    std::string parentAgentId;
    bool        hasError = false;
    std::string errorMessage;
};

} // namespace events
} // namespace agentxx
