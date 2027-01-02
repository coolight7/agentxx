/// agentxx 广播频道 id 清单 (主程序声明的应用频道)
///
/// 本文件由 `agent/tool/gen_ids.dart` 从 `agent/schema/ids.def.json` 生成, 请勿手改。
///
/// 频道的职责划分 (见 docs/zh-cn/design/events.md 与 plugins.md):
/// - **功能埋点里的通知频道** (`agentxx.agent.notify.*`): 见 `agentxx_point_ids.h`;
/// - **生命周期通知** (本头): "某一刻发生了什么", 没有等待者、没有值语义;
/// - **事件中心的值事件** (`agentxx.agent.event.*` / `agentxx.protect.event.*`):
///   由事件中心自己发布, 名字规则在 `agentxx/event/naming.h`, 不在本头。
///
/// 插件自建频道用短名 (`declare_broadcast` 的 `id` 不给前缀), 主程序会补成
/// `plugin.<插件 id>.<短名>`; 本头的名字是主程序声明并发布的, 插件只能订阅。
#ifndef AGENTXX_PLUGIN_API_AGENTXX_BROADCAST_IDS_H
#define AGENTXX_PLUGIN_API_AGENTXX_BROADCAST_IDS_H

#include <string_view>

namespace agentxx {
namespace plugin {
namespace broadcasts {

/// 一轮会话开始 (主程序发布, 无缓存): SDK 的基础类订阅它清理会话级的取消标记
inline constexpr std::string_view AgentRoundStart = "agentxx.agent.round.start";

/// 后台任务结束 (主程序发布, `cache: latest`): 载荷里用 `asyncId` 区分是哪一条
inline constexpr std::string_view AgentAsyncDone = "agentxx.protect.event.async.done";

/// 客户端接入 (服务端端点发布, 无缓存): chatbot / planning 一类插件用它判断"有人在看"
inline constexpr std::string_view AgentClientAttached = "agentxx.agent.host.client_attached";

/// 客户端就绪 (client 侧发布, `cache: latest`)
inline constexpr std::string_view ClientReady = "agentxx.client.ready";

/// 当前会话 id (client 侧发布, `cache: latest`): 值就是会话 id 字符串
/// 界面绑定写 `{"var": "session.id"}`（字段表里把短名映射到本 id）
inline constexpr std::string_view SessionId = "agentxx.client.session.id";

/// 当前模型名 (client 侧发布, `cache: latest`): 值就是模型标识字符串
/// 空串 = 还没从服务端拿到模型信息; 界面绑定写 `{"var": "model.name"}`
inline constexpr std::string_view ModelName = "agentxx.client.model.name";

/// 当前界面主题 (client 侧发布, `cache: latest`): `dark` / `light`
/// 界面绑定写 `{"var": "ui.theme"}`; 主题切换后立即重发一次
inline constexpr std::string_view UiTheme = "agentxx.client.ui.theme";

/// 客户端会话状态 (client 侧发布, `cache: latest`): `{sessionId, connState, startupProgress}`
/// 界面绑定用 `state.sessionId` / `state.connState` 写字
inline constexpr std::string_view ClientState = "agentxx.client.state";

/// 客户端切换会话 (`cache: latest`)
inline constexpr std::string_view ClientSessionSwitch = "agentxx.client.session_switch";

/// 客户端展示区域尺寸 (`cache: latest`): `{regions:[{id,w,h,visible}]}`
/// 主程序布局后发布; 首次布局完成发一次初值, 绑定不必等到第一次变化
inline constexpr std::string_view ClientRegions = "agentxx.client.regions";

/// 用户输入 (client 侧发布, 无缓存)
inline constexpr std::string_view ClientUserInput = "agentxx.client.user_input";

/// 流式增量 (client 侧发布, 无缓存)
inline constexpr std::string_view ClientDelta = "agentxx.client.delta";

/// 一轮结束 (client 侧发布, 无缓存)
inline constexpr std::string_view ClientTurnEnd = "agentxx.client.turn_end";

/// 跨端插件数据的频道前缀: 完整名字是 `agentxx.client.plugin.<插件名>.<事件>`
///
/// 两端都可发布 (`publish: anyone`), 首次发布前由主程序按需声明 (幂等)。
inline constexpr std::string_view ClientPluginPrefix = "agentxx.client.plugin.";

} // namespace broadcasts
} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_API_AGENTXX_BROADCAST_IDS_H */
