#include "agentxx/tools/subagent.h"
#include "agentxx/base/media_attachment.h"
#include "agentxx/util/neograph_json_bridge.h"

#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/util/exception.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace agentxx {
namespace tools {

namespace {

/// 解析中断参数里的环境继承标记 (`"inherit"`)
///
/// - `true` = 全部继承 (插件/工具/MCP/Skill/Memory 与父 agent 一致)
/// - 对象 = 逐项开关, 缺省项为 false
/// - 未提供 / 非法值 = 全关 (轻量子代理, 与旧行为一致)
///
/// - `args`:
///     - [arg] 中断参数或单个任务对象
/// - `return` 解析出的继承选项
agentxx::agent::SubagentInherit parseInheritArg(const utilxx_base::Json& arg) {
    using agentxx::agent::SubagentInherit;
    if (!arg.is_object() || !arg.contains("inherit")) {
        return SubagentInherit::none();
    }
    const auto& node = arg["inherit"];
    if (node.is_boolean()) {
        return node.get<bool>() ? SubagentInherit::full() : SubagentInherit::none();
    }
    if (!node.is_object()) {
        return SubagentInherit::none();
    }
    SubagentInherit out;
    out.plugins = node.value("plugins", false);
    out.mcp     = node.value("mcp", false);
    out.skills  = node.value("skills", false);
    out.memory  = node.value("memory", false);
    out.rag     = node.value("rag", false);
    return out;
}

} // namespace

std::string callerSystemPrompt(
    const std::shared_ptr<agentxx::agent::AgentContext>& ctx,
    std::string_view                                     sessionId
) {
    if (!ctx) {
        return {};
    }
    if (ctx->sessions) {
        auto session = ctx->sessions->get(sessionId);
        if (session) {
            const auto& messages = session->messages();
            if (!messages.empty() && messages.front().role == "system") {
                return messages.front().content;
            }
        }
    }
    // 会话里还没有 system 消息 (本会话还没跑过模型调用): 按 agent 配置重建一份
    return ctx->buildSystemPromptStable(sessionId);
}

events::ReqSubagentBatch parseSubagentBatchFromInterrupt(
    const middleware::InterruptHandleArg&         interruptArg,
    std::string_view                              agentName,
    std::string_view                              sessionId,
    std::shared_ptr<neograph::graph::CancelToken> cancelToken
) {
    events::ReqSubagentBatch batchReq{
        .parentAgentName = std::string{agentName},
        .parentSessionId = std::string{sessionId},
        .cancelToken     = std::move(cancelToken),
    };
    const auto& arg = interruptArg.arg;
    if (arg.contains("tasks") && arg["tasks"].is_array()) {
        // 统一批量语义: {tasks: [...]} 数组, 每项一个子代理任务 (并行运行)
        for (const auto& t : arg["tasks"]) {
            batchReq.tasks.push_back(events::SubagentBatchItem{
                .name = t.value("subagent", std::string{}),
                .systemPrompt = t.value("system_prompt", std::string{}),
                .message      = t.value("message", std::string{}),
                // 结构化消息原样转发 (同上下文模式): 中断参数携带完整消息前缀
                .messages = (t.contains("messages") && t["messages"].is_array())
                                ? std::optional<utilxx_base::Json>{t["messages"]}
                                : std::nullopt,
                // 指定运行 session (同上下文模式): 空时保持默认独立 subagent 线程
                .sessionId = t.value("sessionId", std::string{}),
                // 续跑已有子代理会话: 来自上一次结果里的 `[agent session: ...]`
                .resumeSessionId = t.value("session_id", std::string{}),
                // 工具策略 (无工具/继承父/自定义): 缺省不设置 (子代理默认全部)
                .tools = (t.contains("tools") && t["tools"].is_array())
                             ? std::optional<utilxx_base::Json>{t["tools"]}
                             : std::nullopt,
                // 压缩中间件开关: 缺省不设置 (继承 config 默认)
                .enableSummarization
                = (t.contains("enable_summarization") && t["enable_summarization"].is_boolean())
                      ? std::optional<bool>{t["enable_summarization"].get<bool>()}
                      : std::nullopt,
                // 前缀复用与工具执行策略 (上下文压缩用): 缺省 false (旧行为)
                .keepProvidedSystemMessage = t.value("keep_provided_system", false),
                .inheritRequestTools       = t.value("inherit_request_tools", false),
                .toolExecutionDisabled     = t.value("disable_tool_execution", false),
                // 环境继承 (插件/MCP/Skill/Memory): 缺省全关 = 轻量子代理
                .inherit        = parseInheritArg(t),
                // 任务结果标识: 缺省按任务序号生成默认值
                .resultId = t.value("result_id", std::string{}),
                // 异步派发: 派出去就继续, 结果经事件回到父会话
                .async     = t.value("async", false),
                .eventName = t.value("event_name", std::string{}),
            });
        }
    } else {
        // 单发参数格式兼容: 直接含 subagent 字段时包装为 1 个 task
        batchReq.tasks.push_back(events::SubagentBatchItem{
            .name = arg.value("subagent", std::string{}),
            .systemPrompt = arg.value("system_prompt", std::string{}),
            .message      = arg.value("message", std::string{}),
            .messages     = (arg.contains("messages") && arg["messages"].is_array())
                                ? std::optional<utilxx_base::Json>{arg["messages"]}
                                : std::nullopt,
            .sessionId    = arg.value("sessionId", std::string{}),
            // 续跑已有子代理会话: 来自上一次结果里的 `[agent session: ...]`
            .resumeSessionId = arg.value("session_id", std::string{}),
            .tools        = (arg.contains("tools") && arg["tools"].is_array())
                                ? std::optional<utilxx_base::Json>{arg["tools"]}
                                : std::nullopt,
            .enableSummarization
            = (arg.contains("enable_summarization") && arg["enable_summarization"].is_boolean())
                  ? std::optional<bool>{arg["enable_summarization"].get<bool>()}
                  : std::nullopt,
            // 前缀复用与工具执行策略 (上下文压缩用): 缺省 false (旧行为)
            .keepProvidedSystemMessage = arg.value("keep_provided_system", false),
            .inheritRequestTools       = arg.value("inherit_request_tools", false),
            .toolExecutionDisabled     = arg.value("disable_tool_execution", false),
            // 环境继承 (插件/MCP/Skill/Memory): 缺省全关 = 轻量子代理
            .inherit = parseInheritArg(arg),
            .resultId                  = interruptArg.resultId,
            .async                     = arg.value("async", false),
            .eventName                 = arg.value("event_name", std::string{}),
        });
    }
    return batchReq;
}

SubAgentTaskBase::SubAgentTaskBase(
    std::string_view in_subAgentName,
    std::string_view in_subAgentDepict,
    std::string_view in_systemPrompt
) :
    name(in_subAgentName),
    depict(in_subAgentDepict),
    systemPrompt(in_systemPrompt) {}

SubAgentTaskBase::~SubAgentTaskBase() {}

SubAgentNormalTask::SubAgentNormalTask(
    std::string_view in_subAgentName,
    std::string_view in_subAgentDepict
) :
    SubAgentTaskBase(in_subAgentName, in_subAgentDepict, "") {}

SubAgentManagerTool::SubAgentManagerTool(
    std::string_view                            in_nodeName,
    std::weak_ptr<agentxx::agent::AgentContext> in_agentContext
) :
    XXToolBase(in_nodeName, in_agentContext, true, false) {}

std::string SubAgentManagerTool::get_name() const {
    return "agentxx_subagent";
}

neograph::ChatTool SubAgentManagerTool::get_definition() const {
    auto        agentPtr = agentContext.lock();
    const auto& prompt   = agentPtr->agentConfig->prompt.toolPrompt[get_name()];

    auto               subagentNameList = std::vector<std::string>{};
    std::ostringstream subagentNameDepict;
    for (const auto& item : subAgentList) {
        subagentNameList.push_back(item.first);
        subagentNameDepict << fmt::format("`{}`: {}\n", item.first, item.second->depict);
    }

    // 任务项结构 (tasks 数组元素, 与顶层单任务字段一致)
    const auto taskItemSchema = utilxx_base::Json{
        {"type", "object"},
        {
         "properties", {
                {
                    "subagent",
                    {
                        {"type", "string"},
                        // 注意: 必须用圆括号直接初始化 (而非 {} 列表初始化),
                        // 否则重载决议会优先选择 initializer_list 构造函数,
                        // 把 vector 包成单个元素产生 [[...]] 嵌套数组,
                        // 生成非法 enum schema 导致严格校验的上游 (如 gpt-5.6-luna) HTTP 400
                        {"enum", subagentNameList},
                        {
                            "description",
                            fmt::format(
                                "{}\n{}",
                                prompt.getArg("subagent"),
                                subagentNameDepict.str()
                            ),
                        },
                    },
                },
                {
                    "message",
                    {
                        {"type", "string"},
                        {"description", prompt.getArg("message")},
                    },
                },
                {
                    "messages",
                    {
                        {"type", "array"},
                        // Gemini 网关要求 array 类型必须带 items 字段 (缺失报
                        // INVALID_ARGUMENT 400 "missing field"), 元素为消息对象
                        {"items", {{"type", "object"}}},
                        {"description", prompt.getArg("messages")},
                    },
                },
                {
                    "session_id",
                    {
                        {"type", "string"},
                        {"description", prompt.getArg("session_id")},
                    },
                },
                {
                    "result_id",
                    {
                        {"type", "string"},
                        {
                            "description",
                            "Optional task result id (used to identify this task's result "
                            "when multiple tasks are submitted in one call; empty = numbered "
                            "by task order)",
                        },
                    },
                },
            }, },
        {"required", utilxx_base::Json::array({"subagent", "message"})},
    };

    utilxx_base::Json params = utilxx_base::Json{
        {"type", "object"},
        {
         "properties", {
                {
                    "tasks",
                    {
                        {"type", "array"},
                        {
                            "description",
                            "Optional batch of subagent tasks, each an object of "
                            "{subagent, message, messages, session_id, result_id}. "
                            "When provided "
                            "(non-empty), the top-level single-task fields are ignored "
                            "and all tasks run in parallel.",
                        },
                        {"items", taskItemSchema},
                    },
                },
                {
                    "subagent",
                    {
                        {"type", "string"},
                        // 注意: 必须用圆括号直接初始化 (而非 {} 列表初始化),
                        // 否则重载决议会优先选择 initializer_list 构造函数,
                        // 把 vector 包成单个元素产生 [[...]] 嵌套数组,
                        // 生成非法 enum schema 导致严格校验的上游 (如 gpt-5.6-luna) HTTP 400
                        {"enum", utilxx_base::Json(subagentNameList)},
                        {
                            "description",
                            fmt::format(
                                "{}\n{}",
                                prompt.getArg("subagent"),
                                subagentNameDepict.str()
                            ),
                        },
                    },
                },
                {
                    "message",
                    {
                        {"type", "string"},
                        {"description", prompt.getArg("message")},
                    },
                },
                {
                    "messages",
                    {
                        {"type", "array"},
                        // 同 taskItemSchema: Gemini 要求 array 必须带 items
                        {"items", {{"type", "object"}}},
                        {"description", prompt.getArg("messages")},
                    },
                },
                {
                    "session_id",
                    {
                        {"type", "string"},
                        {"description", prompt.getArg("session_id")},
                    },
                },
            }, },
        {
         "required", utilxx_base::Json::array({"subagent", "message"}),
         },
    };
    return {"agentxx_subagent", prompt.depict, agentxx::util::toNeographJson(params)};
}

asio::awaitable<agentxx::util::ToolResult>
    SubAgentManagerTool::execute_async(const utilxx_base::Json& arguments
) {
    co_return co_await executeImpl(arguments, true);
}

asio::awaitable<agentxx::util::ToolResult>
    SubAgentManagerTool::executeInternalAsync(const utilxx_base::Json& arguments
) {
    co_return co_await executeImpl(arguments, false);
}

asio::awaitable<agentxx::util::ToolResult>
    SubAgentManagerTool::executeImpl(const utilxx_base::Json& arguments, bool modelCall) {
    // 统一批量委派 (单发与批量合并):
    // - `tasks` 数组非空: 批量模式 (每项一个子代理任务, 并行运行)
    // - 无 `tasks`: 单任务模式 (顶层 subagent/message 字段), 包装为 1 个 task
    // 执行经 NodeInterrupt 暂停父 agent, 由 AgentHost 派生独立 agent 并发运行,
    // 结果按 (tool_call_id + "_") + (result_id | 任务序号) 注入 interruptResult,
    // 此处按相同规则提取并聚合返回

    struct TaskArg {
        std::string                      subagent;
        std::string                      systemPrompt;
        std::string                      message;
        std::optional<utilxx_base::Json> messages;
        std::string                      sessionId;
        /// 续跑已有子代理会话: 空 = 新建独立子代理会话
        std::string                      resumeSessionId;
        std::optional<utilxx_base::Json> tools;
        std::optional<bool>              enableSummarization;
        // 前缀复用与工具执行策略 (上下文压缩用); 缺省 false = 旧行为
        bool        keepProvidedSystemMessage = false;
        bool        inheritRequestTools       = false;
        bool        toolExecutionDisabled     = false;
        std::string resultId;
    };

    auto parseTask = [](const utilxx_base::Json& t) -> TaskArg {
        TaskArg task;
        task.subagent        = t.value("subagent", std::string{});
        task.systemPrompt    = t.value("system_prompt", std::string{});
        task.message         = t.value("message", std::string{});
        task.sessionId       = t.value("sessionId", std::string{});
        task.resumeSessionId = t.value("session_id", std::string{});
        task.resultId        = t.value("result_id", std::string{});
        if (t.contains("messages") && t["messages"].is_array()) {
            task.messages = t["messages"];
        }
        if (t.contains("tools") && t["tools"].is_array()) {
            task.tools = t["tools"];
        }
        if (t.contains("enable_summarization") && t["enable_summarization"].is_boolean()) {
            task.enableSummarization = t["enable_summarization"].get<bool>();
        }
        // 压缩等内部调用方靠这三个开关让请求前缀与父会话一致 (缓存命中),
        // 必须经中断参数原样带给 AgentHost, 否则前缀在 system/工具段就不一致
        task.keepProvidedSystemMessage = t.value("keep_provided_system", false);
        task.inheritRequestTools       = t.value("inherit_request_tools", false);
        task.toolExecutionDisabled     = t.value("disable_tool_execution", false);
        return task;
    };

    std::vector<TaskArg> tasks;
    if (arguments.contains("tasks") && arguments["tasks"].is_array()
        && !arguments["tasks"].empty()) {
        for (const auto& t : arguments["tasks"]) {
            tasks.push_back(parseTask(t));
        }
    } else {
        tasks.push_back(parseTask(arguments));
    }

    // 校验: 每个任务须有合法 subagent 名, 且 message / messages 至少其一
    {
        std::ostringstream subagentNames;
        bool               isFirst = true;
        for (const auto& item : subAgentList) {
            if (false == isFirst) {
                subagentNames << ",";
            }
            subagentNames << item.first;
            isFirst = false;
        }
        for (const auto& task : tasks) {
            // 参数检查失败一律抛异常 (由 ToolcallWrapNode 统一转成工具错误结果),
            // 不再返回编码后的错误 JSON
            if (task.subagent.empty()) {
                throw std::invalid_argument{"Arg `subagent` is empty"};
            }
            if (!task.resumeSessionId.empty()) {
                // 续跑: 历史已在子代理会话里, 只能追加 message
                if (task.messages.has_value()) {
                    throw std::invalid_argument{
                        "Arg `messages` cannot be combined with `session_id`"
                    };
                }
                if (task.message.empty()) {
                    throw std::invalid_argument{
                        "Arg `message` is empty (required when `session_id` is given)"
                    };
                }
            }
            if (task.message.empty() && !task.messages.has_value()) {
                throw std::invalid_argument{"Arg `message` is empty (need `message` or `messages`)"
                };
            }
            auto subIt = subAgentList.find(task.subagent);
            if (subIt == subAgentList.end() || nullptr == subIt->second) {
                throw std::invalid_argument{
                    fmt::format("Arg `subagent` is not one of [{}]", subagentNames.str())
                };
            }
        }
    }

    auto agentCtxPtr = agentContext.lock();
    if (!agentCtxPtr) {
        throw std::runtime_error{"AgentContext not available"};
    }
    // sessionId 由 toolcall 节点在执行前注入 arguments (见
    // [toolcall.cpp](/agent/lib/src/nodes/toolcall.cpp))
    auto sessionId = arguments.value("sessionId", std::string{});
    auto resultId  = arguments.value("tool_call_id", std::string{});

    if (modelCall) {
        // 模型看到的工具定义里没有 system_prompt / tools / enable_summarization 三个参数,
        // 这里按固定值填:
        // - 系统提示词 = 调用会话当前的系统提示词, 并要求子代理原样保留
        //   (不按子代理自己的配置重建)
        // - 工具 = 继承调用会话的工具 ("*" 在派生时解成调用方 agent 的工具名白名单)
        // - 上下文压缩 = 开
        // 三个内部开关 (keep_provided_system / inherit_request_tools /
        // disable_tool_execution) 同样不认模型传的值, 按上面的固定策略取值
        const auto callerPrompt = callerSystemPrompt(agentCtxPtr, sessionId);
        for (auto& task : tasks) {
            task.systemPrompt              = callerPrompt;
            task.tools                     = utilxx_base::Json::array({"*"});
            task.enableSummarization       = true;
            task.keepProvidedSystemMessage = !callerPrompt.empty();
            task.inheritRequestTools       = false;
            task.toolExecutionDisabled     = false;
            // `sessionId` 是执行层注入的调用会话 id, 不是模型参数: 同上下文模式
            // 只给内部调用方; 模型续跑子代理会话只走 `session_id`
            task.sessionId.clear();
        }
    }

    // 内部路径 (上下文压缩、事件等待等) 始终同步返回结果: 要后台跑由 `agentxx_async_run` 提交工具调用

    // 中断参数: tasks 数组 (首次调用写入 graphData, 恢复时从中断结果提取)
    auto buildInterruptArg = [&]() {
        auto tasksJson = utilxx_base::Json::array();
        for (const auto& task : tasks) {
            auto t = utilxx_base::Json{
                {"subagent",      task.subagent    },
                {"system_prompt", task.systemPrompt},
                {"message",       task.message     },
            };
            // 结构化消息原样转发 (同上下文模式): 中断参数携带完整消息前缀
            if (task.messages.has_value()) {
                t["messages"] = *task.messages;
            }
            // 指定运行 session (同上下文模式): 空时保持默认独立 subagent 线程
            if (!task.sessionId.empty()) {
                t["sessionId"] = task.sessionId;
            }
            // 续跑已有子代理会话: 上次结果里附带的会话 id
            if (!task.resumeSessionId.empty()) {
                t["session_id"] = task.resumeSessionId;
            }
            // 工具策略 (无工具/继承父/自定义): 缺省不设置 (子代理默认全部)
            if (task.tools.has_value()) {
                t["tools"] = *task.tools;
            }
            // 压缩中间件开关: 缺省不设置 (继承 config 默认)
            if (task.enableSummarization.has_value()) {
                t["enable_summarization"] = *task.enableSummarization;
            }
            // 前缀复用与工具执行策略: 缺省不设置 (= false, 旧行为)
            if (task.keepProvidedSystemMessage) {
                t["keep_provided_system"] = true;
            }
            if (task.inheritRequestTools) {
                t["inherit_request_tools"] = true;
            }
            if (task.toolExecutionDisabled) {
                t["disable_tool_execution"] = true;
            }
            // 环境继承: 模型派发的子代理与主会话用同一套插件/工具/MCP/Skill/Memory
            // - 内部路径 (压缩、事件等待) 不经过本工具, 它们的参数里没有这一项,
            //   继续走轻量子代理
            t["inherit"] = utilxx_base::Json{
                {"plugins", true},
                {"mcp",     true},
                {"skills",  true},
                {"memory",  true},
                {"rag",     true},
            };
            // 任务结果标识: 缺省按任务序号生成默认值
            if (!task.resultId.empty()) {
                t["result_id"] = task.resultId;
            }
            tasksJson.push_back(std::move(t));
        }
        return agentxx::middleware::InterruptHandleArg{
            .name     = "subagent",
            .arg      = utilxx_base::Json{{"tasks", std::move(tasksJson)}},
            .resultId = resultId,
            // ui 留空: 该中断由 AgentRunner 按 name 拦截并经总线请求
            // service.subagent 交主程序执行子代理, **不进入客户端渲染路径**
            // (客户端 HIL 中断才需要描述, 见 InterruptHandleArg::ui)
        };
    };

    utilxx_base::Json result = utilxx_base::Json::object();
    if (!arguments.value(std::string{kAsyncWorkIdArg}, std::string{}).empty()) {
        // 后台任务里执行 (参数带 [kAsyncWorkIdArg]): 没有父轮次可以中断,
        // 直接经创建者的总线请求子代理委派 (与 AgentRunner 处理 `subagent` 中断同一条路),
        // 响应按同一套 key 写入 result, 下面的提取逻辑不用变
        std::string delegationError;
        if (agentCtxPtr->bus) {
            auto batchReq = parseSubagentBatchFromInterrupt(
                buildInterruptArg(),
                agentCtxPtr->agentConfig ? agentCtxPtr->agentConfig->agentName : std::string{},
                sessionId,
                getSessionCancelToken(agentCtxPtr, arguments)
            );
            // 委派请求不限制超时: 子代理可能长时间运行, 总线默认 30s 会截断长任务
            auto batchResp = co_await agentCtxPtr->bus
                                 ->request<events::ReqSubagentBatch, events::RespSubagentBatch>(
                                     events::Topic::Subagent,
                                     std::move(batchReq),
                                     std::chrono::milliseconds{0}
                                 );
            if (batchResp.has_value()) {
                buildSubagentResumeValues(result, *batchResp, resultId);
            } else {
                delegationError = batchResp.error();
            }
        } else {
            delegationError = "agent bus not available";
        }
        if (!delegationError.empty()) {
            // 每个任务都写一条错误结果 (后面的提取逻辑按 key 找到它)
            size_t idx = 0;
            for (const auto& task : tasks) {
                ++idx;
                result[makeSubagentResumeKey(resultId, task.resultId, idx)] =
                    utilxx_base::Json{
                        {"error",
                         fmt::format("Subagent delegation failed: {}", delegationError)},
                    };
            }
        }
    } else {
        if (!agentCtxPtr->middlewareHandleContext) {
            throw std::runtime_error{"AgentContext not available"};
        }
        // 通过 requestInterrupt 触发/恢复中断
        // - 首次: 存储中断参数 (tasks 数组) 到 graphData, 抛出 NodeInterrupt
        // - 恢复: 从 graphData 读取中断结果, 按 resultId 提取
        result = co_await agentCtxPtr->middlewareHandleContext->requestInterrupt(
            sessionId,
            buildInterruptArg
        );
    }

    // 提取结果: key = (tool_call_id + "_") + (task.result_id | 任务序号)
    // (与中断处理循环 buildSubagentResumeValues 共用 makeSubagentResumeKey 规则;
    //  前缀避免同一轮多个中断的序号 key 互相覆盖)
    auto   outputs = utilxx_base::Json::array();
    size_t idx     = 0;
    for (const auto& task : tasks) {
        ++idx;
        auto key = makeSubagentResumeKey(resultId, task.resultId, idx);
        if (result.is_object() && result.contains(key)) {
            const auto& val = result[key];
            if (val.is_string()) {
                outputs.push_back(val.get<std::string>());
            } else {
                outputs.push_back(val.dump());
            }
        }
    }
    if (false == outputs.empty()) {
        // 单任务: 返回纯文本 (与旧行为一致, LLM/压缩路径均期望文本)
        if (outputs.size() == 1) {
            co_return agentxx::util::ToolResult::ok(outputs[0].get<std::string>());
        }
        // 多任务: 返回 json 数组 (按任务顺序)
        co_return agentxx::util::ToolResult::ok(outputs.dump());
    }
    // 回退: 非 toolcall 路径直接调用 (如上下文压缩中间件): resultId 为空,
    // 单中断场景下取 map 中的第一个字符串值 (中断处理以 argIndex 默认编号)
    if (result.is_object() && resultId.empty()) {
        for (const auto& [key, val] : result.items()) {
            if (val.is_string()) {
                co_return agentxx::util::ToolResult::ok(val.get<std::string>());
            }
        }
        co_return agentxx::util::ToolResult::ok(result.dump());
    }
    if (result.is_string()) {
        co_return agentxx::util::ToolResult::ok(result.get<std::string>());
    }
    co_return agentxx::util::ToolResult::ok(result.dump());
}

SubAgentManagerTool::~SubAgentManagerTool() {
    unregisterFromBus();
}

void SubAgentManagerTool::registerOnBus(const std::shared_ptr<agentxx::events::EventBus>& bus) {
    if (!bus) {
        return;
    }
    unregisterFromBus();
    registeredBus_ = bus;

    executeServerId_
        = bus->getRR<events::ReqSubagentExecute, events::RespSubagentExecute>(
                 events::Topic::SubagentExecute
        )
              .registerServer(
                  [this](const events::ReqSubagentExecute& req, size_t)
                      -> asio::awaitable<events::RespSubagentExecute> {
                      co_return co_await agentxx::util::catchErrorAsync<
                          events::RespSubagentExecute>(
                          [&]() -> asio::awaitable<events::RespSubagentExecute> {
                              auto res = co_await this->executeInternalAsync(req.arguments);
                              if (res.status != agentxx::util::ToolStatus::Ok) {
                                  // 非 Ok 终态对调用方是"这次子代理没成": 走错误分支
                                  co_return events::RespSubagentExecute{
                                      .result       = std::move(res.text),
                                      .hasError     = true,
                                      .errorMessage = std::string{},
                                  };
                              }
                              co_return events::RespSubagentExecute{.result = std::move(res.text)};
                          },
                          [](std::string errmsg) -> asio::awaitable<events::RespSubagentExecute> {
                              co_return events::RespSubagentExecute{
                                  .hasError     = true,
                                  .errorMessage = std::move(errmsg),
                              };
                          }
                      );
                  }
              );
}

void SubAgentManagerTool::unregisterFromBus() {
    if (auto bus = registeredBus_.lock()) {
        if (executeServerId_ != 0) {
            bus->getRR<events::ReqSubagentExecute, events::RespSubagentExecute>(
                   events::Topic::SubagentExecute
            )
                .unregisterServer(executeServerId_);
            executeServerId_ = 0;
        }
    }
    registeredBus_.reset();
}

// ===========================================================================
// agent 会话工具 (agentxx_agent_run / agentxx_agent_cancel / agentxx_agent_query)
// ===========================================================================

AgentSessionToolBase::AgentSessionToolBase(
    std::string_view                            in_nodeName,
    std::weak_ptr<agentxx::agent::AgentContext> in_agentContext,
    std::shared_ptr<SubAgentManagerTool>        in_manager
) :
    XXToolBase(in_nodeName, in_agentContext, false, false),
    manager_(std::move(in_manager)) {}

std::vector<std::string> AgentSessionToolBase::agentTypeNames() const {
    std::vector<std::string> names;
    if (!manager_) {
        return names;
    }
    for (const auto& item : manager_->subAgentList) {
        names.push_back(item.first);
    }
    return names;
}

std::string AgentSessionToolBase::agentTypeDepicts() const {
    std::ostringstream oss;
    if (!manager_) {
        return {};
    }
    for (const auto& item : manager_->subAgentList) {
        oss << fmt::format(
            "`{}`: {}\n",
            item.first,
            item.second ? item.second->depict : std::string{}
        );
    }
    return oss.str();
}

namespace {

/// 工具参数里的调用方会话 id (执行层注入的 `sessionId`, 模型侧不声明)
std::string callerSessionIdOf(const utilxx_base::Json& arguments) {
    return arguments.value("sessionId", std::string{});
}

/// 解析工具参数里的附件列表 (`attachments`: 路径/URL 字符串或附件对象)
/// - 字符串按文件路径或 http(s) 地址处理, 类型与 MIME 按文件后缀推断
/// - 对象走 MediaAttachment::fromJson (字段同控制面 input.send 的附件)
/// - 超过单条消息附件上限时报参数错误
std::vector<agentxx::agent::MediaAttachment> parseAttachmentsArg(const utilxx_base::Json& arguments) {
    using agentxx::agent::MediaAttachment;
    std::vector<MediaAttachment> out;
    const auto                   it = arguments.is_object()
                                          ? arguments.find(std::string{"attachments"})
                                          : arguments.end();
    if (it == arguments.end()) {
        return out;
    }
    if (!it->is_array()) {
        throw std::invalid_argument{"Arg `attachments` must be an array"};
    }
    for (const auto& item : *it) {
        if (item.is_string()) {
            MediaAttachment att;
            att.pathOrUrl  = item.get<std::string>();
            const auto slash = att.pathOrUrl.find_last_of("/\\");
            att.displayName  = slash == std::string::npos ? att.pathOrUrl
                                                          : att.pathOrUrl.substr(slash + 1);
            const auto dot   = att.displayName.rfind('.');
            std::string ext  = dot == std::string::npos ? std::string{} : att.displayName.substr(dot);
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            att.type = agentxx::agent::mediaTypeFromExtension(ext)
                           .value_or(agentxx::agent::MediaType::Image);
            att.mimeType = std::string{agentxx::agent::mimeTypeFromExtension(ext)};
            out.push_back(std::move(att));
            continue;
        }
        if (item.is_object()) {
            out.push_back(MediaAttachment::fromJson(item));
            continue;
        }
        throw std::invalid_argument{"Arg `attachments` items must be strings or objects"};
    }
    if (out.size() > agentxx::agent::kMaxAttachmentsPerMessage) {
        throw std::invalid_argument{
            fmt::format(
                "Arg `attachments` has too many items: {} > {}",
                out.size(),
                agentxx::agent::kMaxAttachmentsPerMessage
            )
        };
    }
    return out;
}

} // namespace

std::string AgentRunTool::get_name() const {
    return "agentxx_agent_run";
}

neograph::ChatTool AgentRunTool::get_definition() const {
    auto        agentPtr = agentContext.lock();
    const auto& prompt   = agentPtr->agentConfig->prompt.toolPrompt[get_name()];

    utilxx_base::Json params = utilxx_base::Json{
        {"type", "object"},
        {
         "properties",
         {
                {
                    "agentSessionId",
                    {
                        {"type", "string"},
                        {"description", prompt.getArg("agentSessionId")},
                    },
                },
                {
                    "agent_type",
                    {
                        {"type", "string"},
                        // 注意: 必须用圆括号直接初始化 (而非 {} 列表初始化),
                        // 否则重载决议会优先选择 initializer_list 构造函数,
                        // 把 vector 包成单个元素产生 [[...]] 嵌套数组,
                        // 生成非法 enum schema 导致严格校验的上游 (如 gpt-5.6-luna) HTTP 400
                        {"enum", utilxx_base::Json(agentTypeNames())},
                        {
                            "description",
                            fmt::format(
                                "{}\n{}",
                                prompt.getArg("agent_type"),
                                agentTypeDepicts()
                            ),
                        },
                    },
                },
                {
                    "message",
                    {
                        {"type", "string"},
                        {"description", prompt.getArg("message")},
                    },
                },
                {
                    "attachments",
                    {
                        {"type", "array"},
                        {"items", {{"type", "string"}}},
                        {"description", prompt.getArg("attachments")},
                    },
                },
            },
         },
        {"required", utilxx_base::Json::array({"message"})},
    };
    return {"agentxx_agent_run", prompt.depict, agentxx::util::toNeographJson(params)};
}

asio::awaitable<agentxx::util::ToolResult>
    AgentRunTool::execute_async(const utilxx_base::Json& arguments) {
    auto agentCtxPtr = agentContext.lock();
    if (!agentCtxPtr) {
        throw std::runtime_error{"AgentContext not available"};
    }
    const auto message = arguments.value("message", std::string{});
    if (message.empty()) {
        throw std::invalid_argument{"Arg `message` is empty"};
    }
    auto agentType = arguments.value("agent_type", std::string{});
    if (agentType.empty()) {
        agentType = "agent_task";
    }
    if (!manager_ || manager_->subAgentList.find(agentType) == manager_->subAgentList.end()) {
        std::string names;
        for (const auto& name : agentTypeNames()) {
            if (!names.empty()) {
                names += ",";
            }
            names += name;
        }
        throw std::invalid_argument{
            fmt::format("Arg `agent_type` is not one of [{}]", names)
        };
    }
    if (!agentCtxPtr->bus) {
        co_return agentxx::util::ToolResult::fail("agent bus not available");
    }
    events::ReqAgentRun req;
    req.agentSessionId = arguments.value("agentSessionId", std::string{});
    req.agentType      = agentType;
    req.message        = message;
    req.attachments    = parseAttachmentsArg(arguments);
    req.callerSessionId = callerSessionIdOf(arguments);
    // 请求不限制超时: agent 会话可能要跑很久 (还可能停下来等用户处理中断)
    auto resp = co_await agentCtxPtr->bus->request<events::ReqAgentRun, events::RespAgentRun>(
        events::Topic::AgentRun,
        std::move(req),
        std::chrono::milliseconds{0}
    );
    if (!resp.has_value()) {
        co_return agentxx::util::ToolResult::fail(
            fmt::format("agent service request failed: {}", resp.error())
        );
    }
    const auto& r = *resp;
    if (r.hasError) {
        co_return agentxx::util::ToolResult::fail(
            r.errorMessage.empty() ? std::string{"agent session failed"} : r.errorMessage
        );
    }
    if (r.canceled) {
        co_return agentxx::util::ToolResult::canceled(
            r.errorMessage.empty() ? std::string{"agent session canceled"} : r.errorMessage
        );
    }
    std::string text = r.content;
    if (!r.agentSessionId.empty()) {
        if (!text.empty()) {
            text += "\n\n";
        }
        text += renderAgentSessionFooter(r.agentSessionId);
    }
    co_return agentxx::util::ToolResult::ok(std::move(text));
}

std::string AgentCancelTool::get_name() const {
    return "agentxx_agent_cancel";
}

neograph::ChatTool AgentCancelTool::get_definition() const {
    auto        agentPtr = agentContext.lock();
    const auto& prompt   = agentPtr->agentConfig->prompt.toolPrompt[get_name()];

    utilxx_base::Json params = utilxx_base::Json{
        {"type", "object"},
        {
         "properties",
         {
                {
                    "agentSessionId",
                    {
                        {"type", "string"},
                        {"description", prompt.getArg("agentSessionId")},
                    },
                },
                {
                    "reason",
                    {
                        {"type", "string"},
                        {"description", prompt.getArg("reason")},
                    },
                },
            },
         },
        {"required", utilxx_base::Json::array({"agentSessionId"})},
    };
    return {"agentxx_agent_cancel", prompt.depict, agentxx::util::toNeographJson(params)};
}

asio::awaitable<agentxx::util::ToolResult>
    AgentCancelTool::execute_async(const utilxx_base::Json& arguments) {
    auto agentCtxPtr = agentContext.lock();
    if (!agentCtxPtr) {
        throw std::runtime_error{"AgentContext not available"};
    }
    const auto agentSessionId = arguments.value("agentSessionId", std::string{});
    if (agentSessionId.empty()) {
        throw std::invalid_argument{"Arg `agentSessionId` is empty"};
    }
    if (!agentCtxPtr->bus) {
        co_return agentxx::util::ToolResult::fail("agent bus not available");
    }
    events::ReqAgentCancel req;
    req.agentSessionId = agentSessionId;
    req.reason         = arguments.value("reason", std::string{});
    auto resp = co_await agentCtxPtr->bus->request<events::ReqAgentCancel, events::RespAgentCancel>(
        events::Topic::AgentCancel,
        std::move(req),
        std::chrono::milliseconds{0}
    );
    if (!resp.has_value()) {
        co_return agentxx::util::ToolResult::fail(
            fmt::format("agent service request failed: {}", resp.error())
        );
    }
    if (!resp->ok) {
        co_return agentxx::util::ToolResult::fail(
            resp->message.empty() ? std::string{"cancel failed"} : resp->message
        );
    }
    co_return agentxx::util::ToolResult::ok(
        resp->message.empty() ? std::string{"canceled"} : resp->message
    );
}

std::string AgentQueryTool::get_name() const {
    return "agentxx_agent_query";
}

neograph::ChatTool AgentQueryTool::get_definition() const {
    auto        agentPtr = agentContext.lock();
    const auto& prompt   = agentPtr->agentConfig->prompt.toolPrompt[get_name()];

    utilxx_base::Json params = utilxx_base::Json{
        {"type", "object"},
        {
         "properties",
         {
                {
                    "agentSessionId",
                    {
                        {"type", "string"},
                        {"description", prompt.getArg("agentSessionId")},
                    },
                },
                {
                    "opt",
                    {
                        {"type", "string"},
                        {"enum", utilxx_base::Json::array({"info", "interrupt", "result"})},
                        {"description", prompt.getArg("opt")},
                    },
                },
            },
         },
        {"required", utilxx_base::Json::array({"agentSessionId"})},
    };
    return {"agentxx_agent_query", prompt.depict, agentxx::util::toNeographJson(params)};
}

asio::awaitable<agentxx::util::ToolResult>
    AgentQueryTool::execute_async(const utilxx_base::Json& arguments) {
    auto agentCtxPtr = agentContext.lock();
    if (!agentCtxPtr) {
        throw std::runtime_error{"AgentContext not available"};
    }
    const auto agentSessionId = arguments.value("agentSessionId", std::string{});
    if (agentSessionId.empty()) {
        throw std::invalid_argument{"Arg `agentSessionId` is empty"};
    }
    auto opt = arguments.value("opt", std::string{});
    if (opt.empty()) {
        opt = "info";
    }
    if (opt != "info" && opt != "interrupt" && opt != "result") {
        throw std::invalid_argument{"Arg `opt` must be one of [info, interrupt, result]"};
    }
    if (!agentCtxPtr->bus) {
        co_return agentxx::util::ToolResult::fail("agent bus not available");
    }
    events::ReqAgentQuery req;
    req.agentSessionId  = agentSessionId;
    req.opt             = opt;
    req.callerSessionId = callerSessionIdOf(arguments);
    auto resp = co_await agentCtxPtr->bus->request<events::ReqAgentQuery, events::RespAgentQuery>(
        events::Topic::AgentQuery,
        std::move(req),
        std::chrono::milliseconds{0}
    );
    if (!resp.has_value()) {
        co_return agentxx::util::ToolResult::fail(
            fmt::format("agent service request failed: {}", resp.error())
        );
    }
    if (!resp->ok) {
        co_return agentxx::util::ToolResult::fail(
            resp->errorMessage.empty() ? std::string{"query failed"} : resp->errorMessage
        );
    }
    co_return agentxx::util::ToolResult::ok(resp->data.dump());
}

}; // namespace tools
}; // namespace agentxx