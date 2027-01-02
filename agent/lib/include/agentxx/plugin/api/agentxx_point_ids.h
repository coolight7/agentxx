/// agentxx 功能埋点 id 清单 (唯一真源)
///
/// 本文件由 `agent/tool/gen_ids.dart` 从 `agent/schema/ids.def.json` 生成, 请勿手改。
///
/// 功能埋点分两类, 各占一半:
/// - **取值型** (能力面): 在 `<应用名>.capabilities` 里声明成一条能力
///   (`impls: many` + `merge: first`, 只开 `impl` 阶段), 插件登记实现行给它值;
/// - **通知型** (频道面): 只声明同名广播频道, 插件订阅它收通知。
///
/// 两类只开各自那一侧: 取值点没有频道, 通知点没有实现行
/// (见 `PluginManager::declareAppPoints`)。
///
/// 插件两种参与方式:
/// - **登记实现行**: 取值型点用 (kit `providePoint`), 返回 JSON 文本;
/// - **订阅频道**: 通知型点用 (kit `subscribePluginBroadcast`), 只收通知。
///
/// 载荷字段里一律带 `agentId`。**通知型**点的载荷固定为
/// `{"agentId": <挂载的 agent id>, "sessionId": <会话 id>, "point": <点名称>}`
/// (agentId / sessionId 之外的细节在各调用点自己带了才加, 不给整份会话内容);
/// 订阅侧用它过滤掉其它 agent 的通知 (同一个插件可能同时挂在多个 agent 上)。
///
/// 与主程序声明表的一致性由测试模块 `boundaries` 校验: 本头的 id 清单必须与
/// `PluginManager` 的功能埋点声明表逐条相同。
#ifndef AGENTXX_PLUGIN_API_AGENTXX_POINT_IDS_H
#define AGENTXX_PLUGIN_API_AGENTXX_POINT_IDS_H

#include <string_view>

namespace agentxx {
namespace plugin {
namespace points {

/// 通知频道: 一轮会话开始 (订阅即可, 没有实现面)
inline constexpr std::string_view TurnStart = "agentxx.agent.notify.turn.start";

/// 通知频道: 一轮会话结束 (订阅即可, 没有实现面)
inline constexpr std::string_view TurnEnd = "agentxx.agent.notify.turn.end";

/// 通知频道: 一次模型调用开始 (订阅即可, 没有实现面)
inline constexpr std::string_view ModelStart = "agentxx.agent.notify.model.start";

/// 通知频道: 一次模型尝试 (重试会多次触发; 订阅即可, 没有实现面)
inline constexpr std::string_view ModelRun = "agentxx.agent.notify.model.run";

/// 通知频道: 一次模型调用结束 (订阅即可, 没有实现面)
inline constexpr std::string_view ModelEnd = "agentxx.agent.notify.model.end";

/// 通知频道: 一次工具调用开始 (订阅即可, 没有实现面)
inline constexpr std::string_view ToolStart = "agentxx.agent.notify.tool.start";

/// 通知频道: 一次工具调用结束 (订阅即可, 没有实现面)
inline constexpr std::string_view ToolEnd = "agentxx.agent.notify.tool.end";

/// 取值型: token 估算 (入参 `{agentId, model, kind, text?}`, 实现行回答 `{tokens}`)
inline constexpr std::string_view ContextCountTokens = "agentxx.agent.context.count_tokens";

/// 取值型: 上下文压缩 (入参 `{agentId, sessionId, model, targetTokens}`,
/// 实现行回答 `{summary, truncated?}`)
inline constexpr std::string_view ContextSummarize = "agentxx.agent.context.summarize";

/// 取值型: 工具输出摘要 (入参 `{agentId, tool, bytes, text}`, 实现行回答 `{summary}`)
inline constexpr std::string_view ToolSummarizeOutput = "agentxx.agent.tool.summarize_output";

/// 取值型: 附件投递前的格式准备 (入参 `{agentId, sessionId, model, purpose, provider, accept, limits, attachment}`),
/// 实现行回答 `{action:"use"}` / `{action:"replace", path|url, mime_type, size_bytes}` /
/// `{action:"drop", reason}`; 入参只给路径, 不给附件字节
inline constexpr std::string_view MediaPrepare = "agentxx.agent.media.prepare";

/// 取值型: 按内容识别附件的类型与 MIME (入参 `{agentId, path_or_url, declared}`),
/// 实现行回答 `{type, mime_type, format?, width?, height?, duration_ms?}`
inline constexpr std::string_view MediaDetect = "agentxx.agent.media.detect";

/// 取值型: 权限与中断询问的处理链 (入参 `{sessionId, agentName, toolName?, category?, target?, argumentsJson?, interruptNode?, interruptValue?, handleName?, interruptArgsJson?, resultId?}`),
/// 实现行回答 `{decision:"allow"|"deny", reason?}`; 空串或 `null` = 没意见
inline constexpr std::string_view Interrupt = "agentxx.agent.interrupt";

/// 全部通知型功能埋点 (声明表与测试按它清点)
inline constexpr std::string_view kNotifyPoints[] = {
    TurnStart,
    TurnEnd,
    ModelStart,
    ModelRun,
    ModelEnd,
    ToolStart,
    ToolEnd,
};

/// 全部取值型功能埋点
inline constexpr std::string_view kValuePoints[] = {
    ContextCountTokens,
    ContextSummarize,
    ToolSummarizeOutput,
    MediaPrepare,
    MediaDetect,
    Interrupt,
};

} // namespace points
} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_API_AGENTXX_POINT_IDS_H */
