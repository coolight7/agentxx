#pragma once

#include "agentxx/event/events.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/tools/tool.h"
#include "fmt/format.h"
#include "neograph/graph/cancel.h"
#include "utilxx_base/json.h"
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace tools {

/// subagent 注册项基类：只保存名称/描述/系统提示等静态元数据
/// - 实际执行由 AgentHost 派生独立 agent 完成 (中断委派, 不再使用图内
///   嵌套 subgraph; 旧的 getSubgraph/onSubagentEnd 已移除)
/// - 注册项的名字就是 agent 类型名 (`agent_type` 参数取值; 默认项 `agent_task`)
class SubAgentTaskBase {
public:

    const std::string name;
    const std::string depict;
    std::string       systemPrompt;

    SubAgentTaskBase(
        std::string_view in_subAgentName,
        std::string_view in_subAgentDepict,
        std::string_view in_systemPrompt
    );

    virtual ~SubAgentTaskBase();
};

/// 默认 subagent 任务 (普通委派: 隔离上下文独立运行)
class SubAgentNormalTask : public SubAgentTaskBase {
public:

    SubAgentNormalTask(std::string_view in_subAgentName, std::string_view in_subAgentDepict);
};

class SubAgentManagerTool : public XXToolBase {
public:

    std::map<std::string, std::shared_ptr<SubAgentTaskBase>, std::less<>> subAgentList{};

    SubAgentManagerTool(
        std::string_view                            in_nodeName,
        std::weak_ptr<agentxx::agent::AgentContext> in_agentContext
    );

    std::string get_name() const override;

    neograph::ChatTool get_definition() const override;

    /// 模型调用入口 (工具参数)
    /// - 系统提示词 / 工具范围 / 上下文压缩三项不由模型给出: 固定为调用会话的系统提示词、
    ///   继承调用会话的工具、开启上下文压缩 (参数里带了也忽略)
    asio::awaitable<agentxx::util::ToolResult> execute_async(const utilxx_base::Json& arguments
    ) override;

    /// 代码调用入口 (总线服务 service.subagent.execute, 上下文压缩等内部路径)
    /// - 与 execute_async 的区别: system_prompt / tools / enable_summarization 仍按参数取值
    /// - 虚函数: 测试可以换成伪造的子代理管理器 (只替这条路径)
    virtual asio::awaitable<agentxx::util::ToolResult> executeInternalAsync(
        const utilxx_base::Json& arguments
    );

    ~SubAgentManagerTool() override;

    /// 在 EventBus 上注册 subagent 执行服务 (service.subagent.execute)
    void registerOnBus(const std::shared_ptr<agentxx::events::EventBus>& bus);

    /// 从 EventBus 注销
    void unregisterFromBus();

private:

    /// execute_async / executeInternalAsync 的共同实现
    /// - modelCall = true: 模型调用, 系统提示词 / 工具 / 上下文压缩三项按固定值填充
    /// - modelCall = false: 代码调用, 三项按参数取值
    asio::awaitable<agentxx::util::ToolResult> executeImpl(
        const utilxx_base::Json& arguments,
        bool                     modelCall
    );

    std::weak_ptr<agentxx::events::EventBus> registeredBus_;
    size_t                                   executeServerId_ = 0;
};

/// agent 会话工具的共同部分: 经 `Topic::AgentService` 请求 AgentHost 驱动 agent 会话
/// - agent 模板清单取自 [SubAgentManagerTool::subAgentList] (enum 与参数校验用)
class AgentSessionToolBase : public XXToolBase {
public:

    AgentSessionToolBase(
        std::string_view                            in_nodeName,
        std::weak_ptr<agentxx::agent::AgentContext> in_agentContext,
        std::shared_ptr<SubAgentManagerTool>        in_manager
    );

protected:

    /// 已注册的 agent 类型名列表 (按名字排序)
    std::vector<std::string> agentTypeNames() const;

    /// 注册表的显示文本: 每行 `` `名字`: 说明 ``
    std::string agentTypeDepicts() const;

    std::shared_ptr<SubAgentManagerTool> manager_;
};

/// `agentxx_agent_run`: 在 agent 会话上跑一条 user 消息
/// - `agentSessionId` 空 = 新建会话; 非空 = 在该会话上继续 (内存没有则从会话库加载)
/// - `agent_type` 选 agent 模板 (缺省 `agent_task`)
/// - 工具等这条消息所属的轮次跑完才返回; 结果末尾附 `[agent session: <id>]`
class AgentRunTool : public AgentSessionToolBase {
public:

    using AgentSessionToolBase::AgentSessionToolBase;

    std::string get_name() const override;
    neograph::ChatTool get_definition() const override;
    asio::awaitable<agentxx::util::ToolResult>
        execute_async(const utilxx_base::Json& arguments) override;
};

/// `agentxx_agent_cancel`: 取消 agent 会话当前正在跑的轮次
/// - 只取消当前轮, 不清空队列; 队列置为暂停, 下次 `agentxx_agent_run` 解除
class AgentCancelTool : public AgentSessionToolBase {
public:

    using AgentSessionToolBase::AgentSessionToolBase;

    std::string get_name() const override;
    neograph::ChatTool get_definition() const override;
    asio::awaitable<agentxx::util::ToolResult>
        execute_async(const utilxx_base::Json& arguments) override;
};

/// `agentxx_agent_query`: 查询 agent 会话状态、待处理中断或最近一轮结果
class AgentQueryTool : public AgentSessionToolBase {
public:

    using AgentSessionToolBase::AgentSessionToolBase;

    std::string get_name() const override;
    neograph::ChatTool get_definition() const override;
    asio::awaitable<agentxx::util::ToolResult>
        execute_async(const utilxx_base::Json& arguments) override;
};

/// 调用会话当前的 system 提示词
/// - 取会话首条 system 消息; 会话里还没有 (没跑过模型调用) 时按 agent 配置重建一份
/// - 模型派发子代理时用它作子代理的系统提示词
///
/// - `args`:
///     - [ctx]       agent 上下文 (为空时返回空串)
///     - [sessionId] 调用会话 id
std::string callerSystemPrompt(
    const std::shared_ptr<agentxx::agent::AgentContext>& ctx,
    std::string_view                                     sessionId
);

/// 子代理委派共享逻辑 (中断处理循环写入侧 与 SubAgentManagerTool 读取侧共用)
/// - 消除 BaseAgent / AgentHost / SubAgentManagerTool 三处重复的 key 规则
///   与参数拼接, 防止规则不一致
/// - 中断参数格式: {tasks: [...]} 数组 (SubAgentManagerTool 构造);
///   兼容单发格式 (直接含 subagent 字段时包装为 1 个 task)

/// 从中断参数构建批量委派请求 (统一批量语义)
/// - agentName: 发起方 agent 名 (ReqSubagentBatch.parentAgentName)
/// - sessionId:  发起方会话 thread (ReqSubagentBatch.parentSessionId,
///   主程序据此查 sessionDepth_ 嵌套深度预算)
/// - cancelToken: 级联取消令牌 (父取消 → 中止全部在跑子代理; 可空)
events::ReqSubagentBatch parseSubagentBatchFromInterrupt(
    const middleware::InterruptHandleArg&         interruptArg,
    std::string_view                              agentName,
    std::string_view                              sessionId,
    std::shared_ptr<neograph::graph::CancelToken> cancelToken
);

/// 子代理结果 key 规则: (tool_call_id + "_") + (result_id | 任务序号)
/// - 前缀避免同一轮多个中断的序号 key 互相覆盖
/// - 写入侧 (中断处理循环 buildSubagentResumeValues) 与读取侧
///   (SubAgentManagerTool::execute_async) 必须使用同一函数
inline std::string
    makeSubagentResumeKey(std::string_view toolCallId, std::string_view resultId, size_t idx) {
    auto key = resultId.empty() ? std::to_string(idx) : std::string{resultId};
    if (!toolCallId.empty()) {
        key = std::string{toolCallId} + "_" + key;
    }
    return key;
}

/// 后台任务的受理提示 (工具结果文本)
/// - 以 `Async work started` 开头 (不命中工具失败前缀)
/// - 说清"结果落成事件值，并以事件投递回会话"，以及查询/等待/取消各自用哪个工具
inline std::string renderSubagentStartedText(const events::RespSubagentBatchItem& item) {
    const auto name = item.subagent.empty() ? std::string{"-"} : item.subagent;
    const auto id   = item.asyncId.empty() ? item.resultId : item.asyncId;
    return fmt::format(
        "Async work started, id={} subagent={} event={}\n"
        "The result is published as the value of event `{}` (field `asyncId` = {}) and is "
        "delivered to this conversation when it finishes; `agentxx_async_query` reads the "
        "task table, `agentxx_async_await` blocks for it now, `agentxx_async_manager` cancels it.",
        id,
        name,
        item.eventName,
        item.eventName,
        id
    );
}

/// 子代理结果末尾的会话标识行
/// - agent 会话有自己的会话库时附在结果末尾; 调用方把 id 作为 `agentSessionId` 传回
///   `agentxx_agent_run` 即可续跑同一个会话
inline std::string renderAgentSessionFooter(std::string_view sessionId) {
    return fmt::format("[agent session: {}]", sessionId);
}

/// 将批量委派响应写入中断结果 map (key 规则见 makeSubagentResumeKey)
/// - 单任务返回纯文本, 多任务按任务顺序编号; 错误任务写入 {"error": ...}
/// - 子代理会话 id 非空时: 正常结果末尾附 [renderAgentSessionFooter] 一行,
///   错误对象多一个 `sessionId` 字段 (调用方据此续跑)
/// - 异步受理的任务写入 [renderSubagentStartedText] 的文本
inline void buildSubagentResumeValues(
    utilxx_base::Json&               resumeValues,
    const events::RespSubagentBatch& batchResp,
    std::string_view                 toolCallId
) {
    size_t idx = 0;
    for (const auto& r : batchResp.results) {
        ++idx;
        auto key = makeSubagentResumeKey(toolCallId, r.resultId, idx);
        // 注意: 正常结果必须用圆括号直接初始化为标量字符串 (而非 {} 列表初始化,
        // 否则会命中 initializer_list 构造产生 ["content"] 数组包裹,
        // 破坏读取端 "单任务返回纯文本" 语义); 错误任务保持 {"error": ...} 对象
        if (r.started) {
            resumeValues[key] = renderSubagentStartedText(r);
        } else if (r.hasError) {
            utilxx_base::Json err{{"error", std::string{r.errorMessage}}};
            if (!r.sessionId.empty()) {
                // 会话库已建好 (只是运行失败): 带上会话 id, 调用方仍可续跑
                err["sessionId"] = r.sessionId;
            }
            resumeValues[key] = std::move(err);
        } else if (!r.sessionId.empty()) {
            resumeValues[key] = utilxx_base::Json(
                fmt::format("{}\n\n{}", r.content, renderAgentSessionFooter(r.sessionId))
            );
        } else {
            resumeValues[key] = utilxx_base::Json(r.content);
        }
    }
}

}; // namespace tools
}; // namespace agentxx
