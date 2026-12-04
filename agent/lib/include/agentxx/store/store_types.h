#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace agentxx {
namespace store {

/// 存储命名空间: 决定 id 空间与用途
/// - 每个会话各有一份存储, 命名空间内的 id 在同一会话里从 1 开始编号
/// - `Broadcast` 为以后广播值转存预留, 目前没有写入方
enum class StoreNamespace : uint8_t {
    Tool = 0,  ///< `agentxx_share_store` 工具手动存储
    Call,      ///< 工具输出 (函数调用结果)
    Input,     ///< 用户输入 / 注入输入
    Event,     ///< 事件值 + 后台任务结果
    Broadcast, ///< 预留: 广播频道的当前值
};

/// 一个条目的地址: 命名空间 + id
///
/// 存储只属于会话: 同一个 id 在不同会话里指向不同的内容, 所以地址里不带会话 id,
/// 读取时由调用方给出当前会话。
struct StoreRef {
    StoreNamespace ns = StoreNamespace::Tool;
    size_t         id = 0;

    /// 给模型看的句柄: `tool:3` / `call:7` / `event:12`
    std::string text() const;

    /// 解析 `命名空间:id`
    /// - 纯数字按 `tool` 解析 (早期提示里只有数字 id)
    /// - 带 `session/` / `agent/` / `host/` 前缀时返回错误文本: 存储已只按会话区分,
    ///   不再接受作用域写法
    static std::expected<StoreRef, std::string> parse(std::string_view text);
};

/// 命名空间文本 (`tool` / `call` / `input` / `event` / `broadcast`)
std::string_view toText(StoreNamespace ns);

/// 解析命名空间文本; 无法识别返回 nullopt
std::optional<StoreNamespace> parseNamespace(std::string_view text);

} // namespace store
} // namespace agentxx
