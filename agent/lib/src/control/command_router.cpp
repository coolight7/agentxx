#include "agentxx/control/command_router.h"

#include "agentxx/control/constants.h"
#include "agentxx/control/control_stream.h"
#include "agentxx/util/exception.h"
#include "utilxx_base/log.h"
#include <chrono>
#include <set>

namespace agentxx {
namespace control {

namespace {

/// 只读命令 (范围 `read` 的令牌可以调用这些)
bool isReadOnlyCommandName(std::string_view name) {
    static const std::set<std::string, std::less<>> kReadOnly = {
        "app.ping",
        "app.info",
        "app.commands",
        "session.list",
        "session.current",
        "session.context",
        "session.stats",
        "model.list",
        "tool.list",
        "async.list",
        "lan.devices",
        "lan.status",
        "permission.get_state",
        "interrupt.list",
    };
    return kReadOnly.contains(std::string{name});
}

} // namespace

CommandRouter::CommandRouter(ControlEventStream& events, Hooks hooks) :
    events_(events),
    hooks_(std::move(hooks)) {}

CommandRegistry& CommandRouter::commands() {
    return commands_;
}

const CommandRegistry& CommandRouter::commands() const {
    return commands_;
}

bool CommandRouter::allowsBySource(const CommandSpec& spec, const CommandCall& call) const {
    if (spec.safety == CommandSafety::Local) {
        // 插件来源不是本机用户: 只有命令显式允许插件调用时才放行
        if (!call.pluginName.empty()) {
            if (!spec.allowPluginLocal) {
                return false;
            }
        } else if (!call.fromLocal) {
            return false;
        }
    }
    if (!call.tokenScope.empty()) {
        if (call.tokenScope == "read" && !isReadOnlyCommandName(spec.name)) {
            return false;
        }
    }
    return true;
}

void CommandRouter::auditCommand(
    const CommandSpec&    spec,
    const CommandCall&    call,
    const CommandOutcome& outcome,
    int64_t               elapsedMs
) {
    if (call.fromLocal && !call.deeplink) {
        return;
    }
    XX_LOGI(
        "[control] audit peer={} source={} token={} cmd={} result={} elapsed={}ms",
        call.peer.empty() ? std::string{"local"} : call.peer,
        call.source,
        call.tokenId.empty() ? std::string{"-"} : call.tokenId,
        spec.name,
        outcome.ok ? "ok" : outcome.code,
        elapsedMs
    );
    utilxx_base::Json value = utilxx_base::Json::object();
    value["peer"]            = call.peer;
    value["source"]          = call.source;
    value["tokenId"]         = call.tokenId;
    value["cmd"]             = spec.name;
    value["ok"]              = outcome.ok;
    value["code"]            = outcome.code;
    value["elapsedMs"]       = elapsedMs;
    events_.publish("event", value.dump(), call.sessionId);
}

asio::awaitable<CommandOutcome> CommandRouter::runCommand(std::string name, CommandCall call) {
    // 嵌套深度在这里统一判: 任何出口进来的调用都经过这一处
    if (call.nested > kCommandNestingLimit) {
        co_return CommandOutcome::failure(
            CommandError::PermissionDenied,
            "命令嵌套调用超过上限"
        );
    }
    if (call.sessionId.empty() && hooks_.defaultSessionId) {
        call.sessionId = hooks_.defaultSessionId();
    }
    const auto spec = commands_.find(name);
    if (!spec) {
        co_return CommandOutcome::failure(
            CommandError::UnknownCmd,
            "命令不存在: " + name
        );
    }
    if (!spec->hasFace(call.face)) {
        co_return CommandOutcome::failure(
            CommandError::Unsupported,
            "该出口不支持这条命令: " + name
        );
    }
    // 深链接只允许 remote_safe 命令 (网页也能触发自定义链接)
    if (call.deeplink && spec->safety != CommandSafety::RemoteSafe) {
        co_return CommandOutcome::failure(
            CommandError::PermissionDenied,
            "深链接只能执行 remote_safe 命令"
        );
    }
    if (!allowsBySource(*spec, call)) {
        co_return CommandOutcome::failure(
            CommandError::PermissionDenied,
            "来源或令牌范围不允许执行这条命令"
        );
    }
    {
        std::string code;
        std::string message;
        std::string field;
        if (!validateCommandArgs(*spec, call.args, code, message, field)) {
            co_return CommandOutcome::failure(code, std::move(message), std::move(field));
        }
    }
    const auto     startMs = std::chrono::steady_clock::now();
    CommandOutcome outcome = co_await agentxx::util::catchErrorAsync<CommandOutcome>(
        [&]() -> asio::awaitable<CommandOutcome> {
            co_return co_await spec->handler(call);
        },
        [&](std::string errmsg) -> asio::awaitable<CommandOutcome> {
            co_return CommandOutcome::failure(CommandError::Internal, std::move(errmsg));
        }
    );
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - startMs
    )
                               .count();
    auditCommand(*spec, call, outcome, elapsedMs);
    co_return outcome;
}

asio::awaitable<utilxx_base::Json> CommandRouter::runCommandEnvelope(
    std::string name,
    CommandCall call,
    uint64_t*   outHttpStatus
) {
    const std::string cmdName = name;
    const auto        startMs = std::chrono::steady_clock::now();
    auto              outcome = co_await runCommand(std::move(name), std::move(call));
    const auto        elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - startMs
    )
                               .count();
    if (outHttpStatus != nullptr) {
        // 命令本身的失败一律 200 (调用方只看 ok); 只有"未就绪"这类才有别的状态码
        *outHttpStatus = 200;
        if (!outcome.ok && outcome.code == CommandError::NotReady) {
            *outHttpStatus = 503;
        }
    }
    const auto runtimeId = hooks_.runtimeId ? hooks_.runtimeId() : std::string{};
    co_return makeCliEnvelope(cmdName, runtimeId, elapsedMs, outcome);
}

std::string CommandRouter::registerPluginCommand(CommandSpec spec) {
    std::string error;
    if (!commands_.add(std::move(spec), &error)) {
        return error;
    }
    return {};
}

bool CommandRouter::unregisterPluginCommand(std::string_view name) {
    const auto spec = commands_.find(name);
    if (!spec || spec->source == "builtin") {
        return false;
    }
    return commands_.remove(name);
}

} // namespace control
} // namespace agentxx
