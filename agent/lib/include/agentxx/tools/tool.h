#pragma once

#include "agentxx/agent/context.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/util/tool_result.h"
#include "asio/io_context.hpp"
#include "fmt/base.h"
#include "fmt/format.h"
#include "neograph/graph/cancel.h"
#include "utilxx_base/json.h"
#include <cstdint>
#include <functional>
#include <neograph/llm/rate_limited_provider.h>
#include <neograph/llm/schema_provider.h>
#include <neograph/neograph.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace asio = ::boost::asio;

namespace agentxx {
namespace tools {

/// 工具启动方式: 模型直接调用与经 `agentxx_async_run` 放后台两条路
/// - `Both`: 直接调用与后台启动都可以 (默认; 插件不改代码即保持这一档)
/// - `SynchronousOnly`: 只能直接调用; 经 `agentxx_async_run` 放后台时按参数错误拒绝
/// - `AsynchronousOnly`: 只能经 `agentxx_async_run` 启动; 模型直接调用由执行层返回失败
enum class LaunchMode : uint8_t {
    Both = 0,
    SynchronousOnly,
    AsynchronousOnly,
};

/// 启动方式的文本形式 (写进 `tool.extra["launchMode"]`)
std::string_view launchModeText(LaunchMode mode) noexcept;

/// 解析启动方式文本; 不认识的取值按 `Both`
LaunchMode parseLaunchMode(std::string_view text) noexcept;

/// 读取工具的启动方式: 读 `tool.extra["launchMode"]`, 缺失或未知按 `Both`
LaunchMode launchModeOf(const neograph::Tool& tool);

/// 后台任务执行工具时注入的任务 id 参数
///
/// - 由 `AsyncWorkManager` 的执行体 ([runToolWork]) 填入, 与执行层注入的 `sessionId` /
///   `tool_call_id` 同类: 模型侧 schema 不声明, 工具也不应该读它
/// - 作用只有一个: 让 [getSessionCancelToken] 改用这条后台任务自己的取消令牌
///   (后台任务不跟着创建者会话的轮次取消一起停)
inline constexpr std::string_view kAsyncWorkIdArg = "async_work_id";

/// 从 tool 参数中取 sessionId 并获取对应会话的取消令牌
/// - sessionId 由 ToolCallNode 在调用工具前注入 arguments
/// - 在后台任务里执行时 (参数里带 [kAsyncWorkIdArg]) 返回该任务自己的取消令牌:
///   取消轮次只停止前台等待, 后台任务只随任务本身被取消 (管理工具/关停/运行超时)
/// - 会话不存在 (如非 toolcall 路径调用) 或令牌为空时返回 nullptr (无取消支持)
std::shared_ptr<neograph::graph::CancelToken> getSessionCancelToken(
    const std::shared_ptr<agentxx::agent::AgentContext>& agentCtx,
    const utilxx_base::Json&                             args
);

/// - 封装原始的 [neograph::Tool] 类型，添加额外功能
/// - 部分函数 (如 MCP) 返回的 tool 类型是原始的 [neograph::Tool]，可以用
/// [XXToolWrap] 封装扩展功能
///
/// 图兼容说明:
/// - 本类同时继承 `neograph::Tool` (图引擎 `ToolDispatchNode` 仅识别该类型):
///   `execute_async(const neograph::json&)` 为桥接 override, 内部经
///   `neograph_json_bridge` 转为 `Json` 后调用主接口 `execute_async(const Json&)`,
///   并把结果取 `.text` 丢给图引擎 (图引擎没有状态通道)
/// - 业务层 (ToolcallWrapNode/测试/插件适配) 一律调用 `Json` 主接口,
///   不再触碰 `neograph::json`
class XXToolBase : public neograph::Tool {
protected:

    const std::string                           name;
    std::weak_ptr<agentxx::agent::AgentContext> agentContext;

public:

    /// - 自动压缩 tool 输出，当长度超过限制值
    /// [agentxx::agent::AgentConfig::toolcallSummaryLimitOutputLength] 时，且该
    /// tool 启用 [autoSummaryOutput] 则压缩
    const bool autoSummaryOutput;
    /// - 延迟加载
    /// - `true`: 该 tool 在初始时仅记录名称等简短信息在 system prompt，由
    /// `tool_skill_search` 检索查找合适的 tool 后才加载全部信息并支持LLM调用
    const bool canDelayLoad;
    /// - 最大重试次数
    /// - 如果 [maxRetry] > 0，当 tool 执行抛出异常时，重试
    /// - 最多执行 1 + maxRetry(retry) 次
    const size_t maxRetry;
    /// - 连续相同调用重复检查开关 (默认 false 关闭)
    /// - `true`: 当同一 llm <-> tool 交替链内连续多次 (阈值
    ///   [agentxx::agent::AgentConfig::toolcallRepeatCheckThreshold], 默认 5 次)
    ///   相同 tool + 相同参数调用时, ToolcallNode 会经 permission 总线发起询问
    ///   警告用户, 用户确认后才继续执行, 拒绝则中止本次调用
    /// - 功能实现见 [agentxx::nodes::ToolcallWrapNode::execTool]
    const bool repeatCallCheck;

    /// - 执行体是否可与其他同样声明并行安全的工具**并发执行** (默认 false = 独占)
    /// - 只应给只读、不写会话、不改共享状态的工具置为 true (文件读/搜索/网络查询);
    ///   写文件、命令执行、交互询问类工具必须保持 false
    /// - 并发只发生在同一条 assistant 消息声明的工具调用之间, 结果按声明顺序写回;
    ///   并发上限见 [agentxx::agent::AgentConfig::toolParallelMaxConcurrency]
    const bool supportsParallel;

    /// - 启动方式 (默认 `Both`): `SynchronousOnly` 不能经 `agentxx_async_run` 放后台,
    ///   `AsynchronousOnly` 不能由模型直接调用
    /// - 同步写进 `extra["launchMode"]`, 执行层按它判断
    const LaunchMode launchMode;

    XXToolBase(
        std::string_view                            in_name,
        std::weak_ptr<agentxx::agent::AgentContext> in_agentContext,
        bool                                        in_autoSummaryOutput = false,
        bool                                        in_canDelayLoad      = true,
        size_t                                      in_maxRetry          = 0,
        bool                                        in_repeatCallCheck   = false,
        bool                                        in_supportsParallel  = false,
        LaunchMode                                  in_launchMode        = LaunchMode::Both
    );

    std::string get_name() const override;

    neograph::ChatTool get_definition() const override {
        // 子类必须提供工具定义；基类无定义时返回空定义（不应被直接实例化调用）
        return neograph::ChatTool{};
    }

    /// 业务主接口 (Json): 子类覆写此函数实现工具逻辑
    /// - 注意: 这不是 `neograph::Tool` 的虚覆盖 (签名不同), 而是本类新增虚函数;
    ///   子类用 `override` 关键字覆盖本函数 (如 GitWorktreeTool 等)
    /// - 成败只由返回值里的 [agentxx::util::ToolResult::status] 表达: 抛异常算
    ///   `Failed` (由执行层格式化), 也可以直接返回 `ToolResult::fail(...)` 表达
    ///   "预期内的失败" (路径不存在 / 无匹配 / 语法错), 文本里不要写 `[Error]` 前缀
    virtual asio::awaitable<agentxx::util::ToolResult> execute_async(const utilxx_base::Json& arguments);

    /// 图兼容桥接: `neograph::Tool::execute_async` 的 override,
    /// 经 `fromNeographJson` 转发到 Json 主接口
    asio::awaitable<std::string> execute_async(const neograph::json& arguments) override;

    /// 同步桥接: `neograph::Tool::execute` 纯虚函数的实现,
    /// 经事件循环同步驱动 Json 主接口 (与原 AsyncTool 语义一致)
    std::string execute(const neograph::json& arguments) override;

    /// real_execute_async 默认走 Tool 基类实现 (桥接到 execute_async 图桥接);
    /// 保留虚分发以便 need 时定制
    using neograph::Tool::real_execute_async;

    virtual std::optional<agentxx::middleware::SummarizationToolHandle>
        createSummarizationToolHandle() const;
};

/// - 封装原始的 [neograph::Tool] 类型，添加额外功能
/// - 部分函数 (如 MCP) 返回的 tool 类型是原始的 [neograph::Tool]，可以用
/// [XXToolWrap] 封装扩展功能
class XXToolWrap : public XXToolBase {
protected:

    std::unique_ptr<neograph::Tool>                             inner;
    std::optional<agentxx::middleware::SummarizationToolHandle> summarizationHandle;

public:

    XXToolWrap(
        std::unique_ptr<neograph::Tool>&&                           in_inner,
        std::weak_ptr<agentxx::agent::AgentContext>                 in_agentContext,
        bool                                                        in_autoSummaryOutput = false,
        bool                                                        in_canDelayLoad      = false,
        size_t                                                      in_maxRetry          = 0,
        std::optional<agentxx::middleware::SummarizationToolHandle> in_summarizationHandle
        = std::nullopt,
        bool in_repeatCallCheck  = false,
        bool in_supportsParallel = false,
        LaunchMode in_launchMode = LaunchMode::Both
    );

    std::string get_name() const override;

    neograph::ChatTool get_definition() const override;

    /// 业务主接口: 转发到被包装的 inner tool (Json 经桥接转换)
    /// - 原生 `neograph::Tool` 没有状态通道: 返回的文本一律按 `Ok`
    /// (需要状态请用 [XXToolWrap] 以外的自建 `XXToolBase` 子类)
    asio::awaitable<agentxx::util::ToolResult>
        execute_async(const utilxx_base::Json& arguments) override;
};

} // namespace tools
} // namespace agentxx
