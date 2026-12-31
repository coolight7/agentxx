#include "agentxx/tools/tool.h"
#include "agentxx/agent/agent_host.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "utilxx_base/json.h"

#include <string>
#include <utility>

namespace agentxx {
namespace tools {

std::string_view launchModeText(LaunchMode mode) noexcept {
    switch (mode) {
        case LaunchMode::SynchronousOnly:
            return "synchronous_only";
        case LaunchMode::AsynchronousOnly:
            return "asynchronous_only";
        case LaunchMode::Both:
        default:
            return "both";
    }
}

LaunchMode parseLaunchMode(std::string_view text) noexcept {
    if (text == "synchronous_only") {
        return LaunchMode::SynchronousOnly;
    }
    if (text == "asynchronous_only") {
        return LaunchMode::AsynchronousOnly;
    }
    return LaunchMode::Both;
}

LaunchMode launchModeOf(const neograph::Tool& tool) {
    const auto it = tool.extra.find("launchMode");
    if (it == tool.extra.end()) {
        return LaunchMode::Both;
    }
    return parseLaunchMode(it->second);
}

std::shared_ptr<neograph::graph::CancelToken> getSessionCancelToken(
    const std::shared_ptr<agentxx::agent::AgentContext>& agentCtx,
    const utilxx_base::Json&                             args
) {
    if (nullptr == agentCtx || nullptr == agentCtx->sessions) {
        return nullptr;
    }
    auto sessionId = args.value("sessionId", std::string{});
    if (sessionId.empty()) {
        return nullptr;
    }
    // 后台任务里执行工具: 用任务自己的取消令牌。会话令牌是"本轮次"的, 前台打断轮次
    // (例如取消正在等的 `agentxx_async_await`) 不该把后台任务一起停掉
    if (auto host = agentCtx->host.lock(); host) {
        const auto asyncId = args.value(std::string{kAsyncWorkIdArg}, std::string{});
        if (!asyncId.empty()) {
            if (auto token = host->asyncWork().cancelTokenFor(asyncId, sessionId)) {
                return token;
            }
        }
    }
    auto sess = agentCtx->sessions->get(sessionId);
    if (nullptr == sess) {
        return nullptr;
    }
    return sess->getCancelToken();
}

XXToolBase::XXToolBase(
    std::string_view                            in_name,
    std::weak_ptr<agentxx::agent::AgentContext> in_agentContext,
    bool                                        in_autoSummaryOutput,
    bool                                        in_canDelayLoad,
    size_t                                      in_maxRetry,
    bool                                        in_repeatCallCheck,
    bool                                        in_supportsParallel,
    LaunchMode                                  in_launchMode
) :
    name(in_name),
    agentContext(in_agentContext),
    autoSummaryOutput(in_autoSummaryOutput),
    canDelayLoad(in_canDelayLoad),
    maxRetry(in_maxRetry),
    repeatCallCheck(in_repeatCallCheck),
    supportsParallel(in_supportsParallel),
    launchMode(in_launchMode) {
    extra["autoSummaryOutput"] = autoSummaryOutput ? "true" : "false";
    extra["canDelayLoad"]      = canDelayLoad ? "true" : "false";
    extra["maxRetry"]          = std::to_string(maxRetry);
    extra["repeatCallCheck"]   = repeatCallCheck ? "true" : "false";
    extra["supportsParallel"]  = supportsParallel ? "true" : "false";
    extra["launchMode"]        = std::string{launchModeText(launchMode)};
}

std::string XXToolBase::get_name() const {
    return name;
}

// 子类未覆写 Json 主接口时默认抛错 (基类无逻辑, 不应被直接调用)
asio::awaitable<agentxx::util::ToolResult> XXToolBase::execute_async(const utilxx_base::Json&) {
    throw std::runtime_error("XXToolBase::execute_async(Json) not implemented");
}

asio::awaitable<std::string> XXToolBase::execute_async(const neograph::json& arguments) {
    // 图引擎没有状态通道: 只把正文交出去 (状态由本层丢弃)
    auto args = agentxx::util::fromNeographJson(arguments);
    auto result = co_await execute_async(args);
    co_return std::move(result.text);
}

std::string XXToolBase::execute(const neograph::json& arguments) {
    // 同步桥接: 独立 io_context 驱动 Json 主接口 (与原 AsyncTool::execute 语义一致)
    auto               args = agentxx::util::fromNeographJson(arguments);
    std::string        out;
    std::exception_ptr eptr;
    asio::io_context   io;
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            try {
                out = (co_await execute_async(args)).text;
            } catch (...) {
                eptr = std::current_exception();
            }
        },
        asio::detached
    );
    io.run();
    if (eptr) {
        std::rethrow_exception(eptr);
    }
    return out;
}

std::optional<agentxx::middleware::SummarizationToolHandle>
    XXToolBase::createSummarizationToolHandle() const {
    return std::nullopt;
    // return agentxx::middleware::SummarizationToolHandle{
    //     .generateDeduplicationKey =
    //         [](const utilxx_base::Json &args) -> std::optional<std::string> {
    //           return "tool_name:unique_key";
    //         },
    //     .truncateRequest =
    //         [](neograph::ToolCall &toolcall) {
    //           toolcall.arguments =
    //               R"_({"tip":"[Outdated Message Truncated]"})_";
    //         },
    //     .truncateResponse =
    //         [](neograph::ChatMessage &msg) {
    //           msg.content = "[Outdated Content truncated]";
    //         },
    // };
}

XXToolWrap::XXToolWrap(
    std::unique_ptr<neograph::Tool>&&                           in_inner,
    std::weak_ptr<agentxx::agent::AgentContext>                 in_agentContext,
    bool                                                        in_autoSummaryOutput,
    bool                                                        in_canDelayLoad,
    size_t                                                      in_maxRetry,
    std::optional<agentxx::middleware::SummarizationToolHandle> in_summarizationHandle,
    bool                                                        in_repeatCallCheck,
    bool                                                        in_supportsParallel,
    LaunchMode                                                  in_launchMode
) :
    XXToolBase(
        in_inner->get_name(),
        in_agentContext,
        in_autoSummaryOutput,
        in_canDelayLoad,
        in_maxRetry,
        in_repeatCallCheck,
        in_supportsParallel,
        in_launchMode
    ),
    inner(std::move(in_inner)),
    summarizationHandle(in_summarizationHandle) {}

std::string XXToolWrap::get_name() const {
    return inner->get_name();
}

neograph::ChatTool XXToolWrap::get_definition() const {
    return inner->get_definition();
}

asio::awaitable<agentxx::util::ToolResult>
    XXToolWrap::execute_async(const utilxx_base::Json& arguments) {
    // 被包装的是原始 neograph::Tool: 经桥接把 Json 转回 neograph::json 后调用
    // (原生工具没有状态通道, 文本一律按成功)
    auto neoArgs = agentxx::util::toNeographJson(arguments);
    co_return agentxx::util::ToolResult::ok(co_await inner->execute_async(neoArgs));
}

} // namespace tools
} // namespace agentxx
