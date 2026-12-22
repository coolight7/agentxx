/// 命令: 控制面唯一动作来源
///
/// HTTP `/cli`、MCP 工具、深链接、FFI、插件接口表五个出口都映射到这里, 命令的定义与
/// 处理只有一份。名字沿用 FFI 的 op 命名 (`域名.动作`), 让各处对外词汇一致。
#pragma once

#include "utilxx_base/asio_error.h"
#include "asio/awaitable.hpp"
#include "utilxx_base/json.h"
#include <cstdint>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace control {

/// 命令的安全级别
///
/// 它只约束**来源**, 与出口无关:
/// - `Local`: 只接受本机来源, 远程一律拒绝
/// - `RemoteSafe`: 本机令牌或范围够的远程令牌即可
/// - `RemoteConfirm`: 非本机来源每次都要本机确认
enum class CommandSafety : int {
    Local         = 0,
    RemoteSafe    = 1,
    RemoteConfirm = 2,
};

std::string_view commandSafetyName(CommandSafety safety);

/// 出口位 (`faces` 字段)
namespace CommandFace {
inline constexpr uint32_t Http   = 1u << 0;
inline constexpr uint32_t Mcp    = 1u << 1;
inline constexpr uint32_t Ffi    = 1u << 2;
inline constexpr uint32_t Plugin = 1u << 3;
/// 内置命令默认带的出口
inline constexpr uint32_t BuiltinDefault = Http | Mcp;
} // namespace CommandFace

/// 错误码 (对外固定枚举; 调用方按它判断, 不解析说明文字)
namespace CommandError {
inline constexpr std::string_view UnknownCmd       = "unknown_cmd";
inline constexpr std::string_view InvalidArgs      = "invalid_args";
inline constexpr std::string_view NotReady         = "not_ready";
inline constexpr std::string_view SessionNotFound  = "session_not_found";
inline constexpr std::string_view TurnBusy         = "turn_busy";
inline constexpr std::string_view PermissionDenied = "permission_denied";
inline constexpr std::string_view Timeout          = "timeout";
inline constexpr std::string_view Canceled         = "canceled";
inline constexpr std::string_view RateLimited      = "rate_limited";
inline constexpr std::string_view Internal         = "internal";
inline constexpr std::string_view Unsupported      = "unsupported";
} // namespace CommandError

/// 全部对外错误码 (自描述与帮助文本共用同一份顺序)
inline constexpr std::string_view kCommandErrorCodes[] = {
    CommandError::UnknownCmd,
    CommandError::InvalidArgs,
    CommandError::NotReady,
    CommandError::SessionNotFound,
    CommandError::TurnBusy,
    CommandError::PermissionDenied,
    CommandError::Timeout,
    CommandError::Canceled,
    CommandError::RateLimited,
    CommandError::Internal,
    CommandError::Unsupported,
};

/// 一条命令的参数声明
///
/// 参数检查在命令表入口统一做, 不通过时回 `invalid_args` 并指出字段名; 处理函数里
/// 只处理业务条件。`/cli/list` 与 MCP 的 `inputSchema` 用同一份声明。
struct CommandParam {
    std::string name;
    /// JSON Schema 的类型文本: `string` / `integer` / `boolean` / `object` / `array`
    std::string type = "string";
    bool        required = false;
    std::string summary;
    /// 默认值 (`null` = 没有默认值; 只用于自描述, 参数表不自动补值)
    utilxx_base::Json defaultValue;
    /// 允许的取值 (`array` 非空时只接受其中一项)
    utilxx_base::Json enumValues = utilxx_base::Json::array();
    /// 数值下限 / 上限 (`integer` 类型; 没给时不检查)
    std::optional<double> minimum;
    std::optional<double> maximum;

    /// JSON Schema 片段 (只含本参数这一项)
    utilxx_base::Json toSchema() const;
};

/// 一次命令调用的来源与参数
struct CommandCall {
    /// 出口位 (取值见 [CommandFace])
    uint32_t face = CommandFace::Http;
    /// 来源是否本机 (回环或本机网卡地址)
    bool fromLocal = true;
    /// 是否由深链接转发而来 (只影响日志与安全级别判断)
    bool deeplink = false;
    /// 对端地址文本 (`1.2.3.4:5678`; 本机来源时可能为空)
    std::string peer;
    /// 来源标记: `local` / `remote` / `deeplink` / `ffi` / `mcp` / `plugin.<插件 id>`
    std::string source = "local";
    /// 发起调用的插件实例名 (空 = 不是插件调用)
    /// - 插件来源与“本机用户”分开判断: 插件调用的 `fromLocal` 为 false
    std::string pluginName;
    /// 本次命令使用的根 id (空 = 控制面的默认根, 即内置根)
    std::string agentId;
    /// 本次命令使用的会话 id (空 = 控制面的默认会话)
    std::string sessionId;
    /// 远程令牌 id (审计用; 空 = 没用令牌)
    std::string tokenId;
    /// 远程令牌的范围 (`read` / `chat` / `full`; 空 = 不是令牌来源)
    std::string tokenScope;
    /// 插件嵌套调用深度 (0 = 不是嵌套调用)
    int nested = 0;
    /// 参数 (JSON 对象)
    utilxx_base::Json args = utilxx_base::Json::object();
};

/// 一次命令的结果
struct CommandOutcome {
    bool              ok = true;
    utilxx_base::Json data;
    std::string       code;
    std::string       message;
    /// 出错的参数名 (参数检查失败时填)
    std::string field;

    static CommandOutcome success(utilxx_base::Json data = {});

    static CommandOutcome failure(
        std::string_view  code,
        std::string       message,
        std::string       field = {}
    );

    /// 结果是否对应"参数不合法" (HTTP 侧同样回 200, 只是 `ok:false`)
    bool invalidArgs() const noexcept {
        return code == CommandError::InvalidArgs;
    }
};

/// CLI 信封 (`/cli` 的响应体, FFI 与插件看到的也是它)
/// ```json
/// {"ok":true,"cmd":"session.list","runtimeId":"ax-7f3c9a12","elapsedMs":9,"data":{}}
/// {"ok":false,"cmd":"input.send","runtimeId":"...","elapsedMs":3,
///  "error":{"code":"session_not_found","message":"会话不存在","field":"sessionId"}}
/// ```
utilxx_base::Json makeCliEnvelope(
    std::string_view          cmd,
    std::string_view          runtimeId,
    int64_t                   elapsedMs,
    const CommandOutcome&     outcome
);

/// 命令的处理函数
using CommandHandler = std::function<asio::awaitable<CommandOutcome>(CommandCall&)>;

/// 一条命令的定义
struct CommandSpec {
    std::string       name;
    std::string       summary;
    CommandSafety     safety = CommandSafety::RemoteSafe;
    uint32_t          faces  = CommandFace::BuiltinDefault;
    std::vector<CommandParam> params;
    /// 默认超时 (毫秒; 0 = 不限, 由服务端行为决定)
    int64_t defaultTimeoutMs = 0;
    /// 来源标记: `builtin` 或 `plugin.<插件 id>`
    std::string source = "builtin";
    /// 安全级别为 `Local` 时是否也接受插件调用 (默认否: 插件不是本机用户)
    bool allowPluginLocal = false;
    /// 在 MCP 里单独成一个工具
    /// - 内置命令默认是 (再用安全级别筛: 只有 `remote_safe` 才真的出工具)
    /// - 插件命令默认不是, 由插件注册时用 `mcp_tool` 打开, 否则只能经通用入口调用
    bool mcpTool = true;
    CommandHandler handler;

    /// 出口是否包含指定位
    bool hasFace(uint32_t face) const noexcept {
        return (faces & face) != 0;
    }

    /// 自描述条目 (`/cli/list` 与 `app.commands`)
    utilxx_base::Json describe() const;

    /// 参数结构 (JSON Schema 片段)
    utilxx_base::Json paramsSchema() const;
};

/// 参数检查: 缺必填字段、类型不符都返回 `invalid_args`
/// - `out` 在失败时填错误码与字段名
bool validateCommandArgs(
    const CommandSpec&         spec,
    const utilxx_base::Json&   args,
    std::string&               code,
    std::string&               message,
    std::string&               field
);

} // namespace control
} // namespace agentxx
