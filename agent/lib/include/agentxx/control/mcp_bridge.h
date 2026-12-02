/// MCP 命令桥: 把控制命令表当成 MCP 工具暴露
///
/// 为什么要一个桥而不是复用 `protocol::McpServer`: 那个类是"把 agent 的工具给外部
/// MCP 客户端", 自带监听与工具注册; 控制面要的是"把控制命令当工具", 并且必须挂在
/// 已有的 HTTP 服务上 (server 形态与 `/agent` 共用端口)。两者工具来源与生命周期都
/// 不同, 共用一份实现反而要改 `McpServer` 的内部结构, 所以这里只实现协议必需的四
/// 个方法 (`initialize` / `ping` / `tools/list` / `tools/call`)。
///
/// 传输: 只支持 POST `/mcp` 的一次一请求 (带上限内的批量数组)。GET 的 SSE 通道没有
/// 实现: 本桥不主动推送通知, 客户端也不需要长连接。
///
/// 工具来源有两层:
/// - 通用入口 `agentxx_command` 固定存在, 参数 `{command, args}`, 新命令不必新增工具;
/// - 每条命令另有一个自己的工具 (`agentxx_` + 命令名), 但只给 `remote_safe` 且
///   声明了 `mcp` 出口的命令; 插件命令还要插件打开 `mcp_tool` 才出工具。
#pragma once

#include "agentxx/control/command.h"
#include "agentxx/control/command_registry.h"
#include "asio/awaitable.hpp"
#include "utilxx_base/json.h"
#include <string>
#include <string_view>

namespace agentxx {
namespace control {

class ControlPlane;

/// MCP 协议版本 (应答 initialize 时回显客户端请求的版本, 缺省用这个)
inline constexpr std::string_view kMcpBridgeProtocolVersion = "2025-06-18";

/// 通用调用入口的工具名 (`{command, args}`)
/// - 新命令不必新增工具; 只有能经 MCP 调的命令接受
inline constexpr std::string_view kGenericToolName = "agentxx_command";

class McpBridge {
public:

    /// 命令名 → 工具名 (`session.list` → `agentxx_session_list`)
    /// - 前缀让同一台机器上的多个 MCP 服务从名字就能分辨来源
    static std::string toolNameOf(std::string_view command);

    /// 工具名 → 命令名 (按当前命令表反查; 找不到返回空串)
    /// - 不反向解析字符串: 命令名里本来就有下划线, 解析会撞名
    static std::string commandOf(const CommandRegistry& registry, std::string_view toolName);

    /// 这条命令能不能经 MCP 调用 (出工具与通用入口共用同一个判断)
    /// - 必须有 `mcp` 出口
    /// - 只接受 `remote_safe`: `local` 与 `remote_confirm` 在 MCP 里没有办法确认来源
    /// - 插件命令还要插件用 `mcp_tool` 打开单独出工具的开关 (通用入口不受这个限制)
    static bool mcpExposed(const CommandSpec& spec);

    /// 通用入口的目标检查
    /// - `return` 空串 = 可以调; 否则是可以直接回给客户端的拒绝说明
    static std::string checkGenericTarget(const CommandRegistry& registry, std::string_view command);

    /// `tools/list` 的结果 (`{tools:[...]}`)
    static utilxx_base::Json listTools(const CommandRegistry& registry);

    /// 处理一条 JSON-RPC 请求
    /// - 通知 (没有 `id`) 返回 null: 调用方不要写回任何内容
    /// - `call` 提供来源信息 (是否本机 / 凭据范围), 参数由请求里的 arguments 覆盖
    asio::awaitable<utilxx_base::Json> handle(
        ControlPlane&             plane,
        const utilxx_base::Json&  request,
        CommandCall               call
    );

    /// 构造 JSON-RPC 错误应答 (供调用方处理解析失败等自身错误)
    static utilxx_base::Json errorResponse(
        const utilxx_base::Json& id,
        int                      code,
        std::string_view         message
    );
};

} // namespace control
} // namespace agentxx
