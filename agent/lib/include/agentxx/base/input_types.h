#pragma once

#include <string_view>

namespace agentxx {
namespace base {

/// 会话输入来源标记: 事件中心投递的输入前缀 (`event:<事件名>`)
///
/// 投递方 (事件中心) 拼来源、展示端 (TUI 等) 判断来源都用这一个常量, 避免两边
/// 各记一套字符串。仅供**展示与诊断**使用: 消息角色仍是 User, 处理路径不变。
inline constexpr std::string_view kInputSourceEventPrefix = "event:";

/// 来源标记是否来自事件中心
/// - `args`:
///     - [source] 来源标记 (如 `event:chat.message`)
/// - `return` 是事件投递时返回事件名 (空串 = 不是事件输入)
inline std::string_view eventNameOfInputSource(std::string_view source) noexcept {
    if (source.size() <= kInputSourceEventPrefix.size()
        || !source.starts_with(kInputSourceEventPrefix)) {
        return {};
    }
    return source.substr(kInputSourceEventPrefix.size());
}

/// 输入投递模式 (`WireUserInput.delivery`)
///
/// - `next-turn` (默认): 排队等待当前轮次结束后作为新轮次执行
/// - `next-step`: 在当前轮次的下一个 modelcall 安全边界注入 (写入会话权威上下文),
///   不打断正在进行的 provider 流; 空闲时等同 `next-turn`
/// - `inject`: 只进入下一次请求的动态注入队列 (请求级可见, 不改写权威上下文,
///   也不唤醒会话); 空闲时保持待注入, 直到下一次请求加载时被取走
/// - `collect`: 在短暂静默窗口内合并同一客户端的连续输入,
///   窗口结束后按 `next-turn` 语义提交为一条
///
/// 放在公共类型头 (而非 wire 头): 会话内待注入输入与消息队列条目都使用同一套
/// 取值, 非 wire 代码 (节点/会话/事件中心) 也需要引用。
struct InputDelivery {
    inline static constexpr std::string_view NextTurn = "next-turn";
    inline static constexpr std::string_view NextStep = "next-step";
    inline static constexpr std::string_view Inject   = "inject";
    inline static constexpr std::string_view Collect  = "collect";

    /// 规范化投递模式: 空取 [NextTurn]; 其余原样返回 (未知取值由调用方拒绝)
    static std::string_view normalize(std::string_view v) noexcept {
        return v.empty() ? NextTurn : v;
    }

    /// 是否为已知投递模式
    static bool known(std::string_view v) noexcept {
        return v == NextTurn || v == NextStep || v == Inject || v == Collect;
    }
};

} // namespace base

namespace agent {

// 兼容旧引用位置 (历史代码写在 agentxx::agent 下)
using base::eventNameOfInputSource;
using base::InputDelivery;
using base::kInputSourceEventPrefix;

} // namespace agent

} // namespace agentxx
