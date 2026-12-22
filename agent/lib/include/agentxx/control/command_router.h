/// 命令表与命令执行
///
/// HTTP `/cli`、MCP `/mcp`、FFI、插件接口与深链接五个出口共用一份命令表, 都经
/// `runCommand` 进来: 嵌套深度、来源限制、参数检查与审计在这里统一判断, 再把命令
/// 交给 `ControlCommands` 的处理函数。
///
/// 线程: 与调用方同在 agent 的 io 线程上 (插件注册命令也投递到这条线程)。
#pragma once

#include "agentxx/control/command.h"
#include "agentxx/control/command_registry.h"
#include "utilxx_base/json.h"
#include "asio/awaitable.hpp"
#include <functional>
#include <string>
#include <string_view>

namespace agentxx {
namespace control {

class ControlEventStream;

class CommandRouter {
public:

    /// 控制面提供的取值回调 (调用没给会话时用默认会话; 信封里写运行时 id)
    struct Hooks {
        std::function<std::string()> defaultSessionId;
        std::function<std::string()> runtimeId;
    };

    /// 审计日志发到 `events` 这条事件流上
    CommandRouter(ControlEventStream& events, Hooks hooks);

    CommandRouter(const CommandRouter&)            = delete;
    CommandRouter& operator=(const CommandRouter&) = delete;

    CommandRegistry&       commands();
    const CommandRegistry& commands() const;

    /// 执行一条命令 (五个出口的共用入口)
    /// - 参数检查、安全级别、令牌范围、嵌套深度都在这里统一判断
    asio::awaitable<CommandOutcome> runCommand(std::string name, CommandCall call);

    /// 命令调用信封 (同一份耗时统计与 `{ok,cmd,runtimeId,elapsedMs,data|error}` 形状)
    /// - HTTP `/cli`、FFI `cli.exec`、插件 `call_command` 都用它
    asio::awaitable<utilxx_base::Json> runCommandEnvelope(
        std::string name,
        CommandCall call,
        uint64_t*   outHttpStatus = nullptr
    );

    /// 注册一条插件命令; 返回空串表示成功, 否则是失败原因
    std::string registerPluginCommand(CommandSpec spec);

    /// 注销插件命令 (按全名)
    bool unregisterPluginCommand(std::string_view name);

private:

    /// 命令的安全级别与来源是否匹配 (令牌范围单独判断)
    bool allowsBySource(const CommandSpec& spec, const CommandCall& call) const;

    /// 记录一条审计日志 (非本机来源与深链接)
    void auditCommand(
        const CommandSpec&    spec,
        const CommandCall&    call,
        const CommandOutcome& outcome,
        int64_t               elapsedMs
    );

    ControlEventStream& events_;
    Hooks               hooks_;
    CommandRegistry     commands_;
};

} // namespace control
} // namespace agentxx
