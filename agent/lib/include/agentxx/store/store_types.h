#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace agentxx {
namespace store {

/// 存储命名空间: 决定 id 空间与用途
/// - 各命名空间的 id 各自从 1 开始编号, 互不影响
/// - `Broadcast` 为以后广播值转存预留, 目前没有写入方
enum class StoreNamespace : uint8_t {
    Tool = 0,  ///< `agentxx_share_store` 工具手动存储
    Call,      ///< 工具输出 (函数调用结果)
    Input,     ///< 用户输入 / 注入输入
    Event,     ///< 事件值 + 后台任务结果
    Broadcast, ///< 预留: 广播频道的当前值
};

/// 存储作用域: 与命名空间独立, 每次读写时单独给出
/// - `Session` 带会话 id, 内容写该会话的会话库
/// - `Agent` 带 agent id, 内容写 agent 自己的库文件
/// - `Host` 表示整个进程, 内容写主程序库文件
struct StoreScope {
    enum class Kind : uint8_t { Session = 0, Agent, Host };

    Kind        kind = Kind::Session;
    /// Session: 会话 id; Agent: agent id; Host: 空
    std::string id;
};

/// 一个条目的完整地址
struct StoreRef {
    StoreScope     scope;
    StoreNamespace ns = StoreNamespace::Tool;
    size_t         id = 0;

    /// 给模型看的句柄: 作用域与命名空间的默认作用域一致时省略作用域前缀
    /// - tool / call / input 默认 `Session`: `call:7`、`tool:3`
    /// - event / broadcast 默认 `Host`: `event:12`
    /// - 其它作用域显式写出: `host/call:7`、`agent/event:3`
    std::string text() const;

    /// 解析 `[作用域/]命名空间:id`
    /// - 纯数字按 `Session` / `tool` 解析 (旧提示里只有数字 id)
    /// - 作用域省略时取该命名空间的默认作用域: `Session` 用 [currentSessionId],
    ///   `Agent` 用 [currentAgentId]
    /// - id 不是十进制数字、命名空间或作用域不认识时返回 nullopt
    static std::optional<StoreRef> parse(
        std::string_view text,
        std::string_view currentSessionId,
        std::string_view currentAgentId
    );
};

/// 命名空间文本 (`tool` / `call` / `input` / `event` / `broadcast`)
std::string_view toText(StoreNamespace ns);

/// 解析命名空间文本; 无法识别返回 nullopt
std::optional<StoreNamespace> parseNamespace(std::string_view text);

/// 作用域文本 (`session` / `agent` / `host`)
std::string_view toText(StoreScope::Kind kind);

/// 解析作用域文本; 无法识别返回 nullopt
std::optional<StoreScope::Kind> parseScopeKind(std::string_view text);

/// 命名空间的默认作用域 (只用于省略作用域前缀时的解析与展示)
/// - `Tool` / `Call` / `Input` -> `Session`
/// - `Event` / `Broadcast` -> `Host`
StoreScope::Kind defaultScopeKindOf(StoreNamespace ns);

/// 该命名空间默认作用域的 scope id (Session 用会话 id, Agent 用 agent id, Host 为空)
StoreScope defaultScopeOf(
    StoreNamespace   ns,
    std::string_view currentSessionId,
    std::string_view currentAgentId
);

/// 两个作用域是否指向同一份存储 (比较种类与 id)
bool sameScope(const StoreScope& a, const StoreScope& b) noexcept;

/// 构造主程序作用域 (`Host`, 无 id)
inline StoreScope hostScope() {
    return StoreScope{.kind = StoreScope::Kind::Host, .id = {}};
}

/// 构造会话作用域
inline StoreScope sessionScope(std::string_view sessionId) {
    return StoreScope{.kind = StoreScope::Kind::Session, .id = std::string{sessionId}};
}

/// 构造 agent 作用域
inline StoreScope agentScope(std::string_view agentId) {
    return StoreScope{.kind = StoreScope::Kind::Agent, .id = std::string{agentId}};
}

} // namespace store
} // namespace agentxx
