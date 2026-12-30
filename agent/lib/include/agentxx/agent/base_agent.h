#pragma once

#include <neograph/json.h>

#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/agent_io.h"
#include "agentxx/agent/model_registry.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/nodes/agentcall.h"
#include "agentxx/nodes/modelcall.h"
#include "agentxx/nodes/toolcall.h"
#include "agentxx/tools/share_store.h"
#include "agentxx/tools/tool.h"
#include "asio/io_context.hpp"
#include "neograph/graph/cancel.h"
#include "neograph/graph/engine.h"
#include "neograph/graph/registry.h"
#include "neograph/graph/types.h"
#include "utilxx_base/log.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {

/// Agent 基类: 提供核心基础设施与 ReAct 执行循环
/// - 管理 ioCtx / GraphEngine / AgentContext
/// - 提供会话执行 (runTurnAsync) 与中断恢复
/// - 子类通过 override 虚函数自定义 middleware / tool / 图结构
/// - 支持多实例: 每个 BaseAgent 使用独立的 GraphRegistry, 不依赖全局 NodeFactory
class BaseAgent : public std::enable_shared_from_this<BaseAgent> {
public:

    /// 主协程调度器
    /// - 不要在同线程中传递到 [runCliAsync] 内使用, 因为
    ///   [engine->run_stream_async] 会启动其他 io_context, 交替 ioCtx 的话
    ///   会导致互相等待, 进而卡住
    /// - 某个异步函数需要 io_context 时, 可以通过 `co_await
    ///   asio::this_coro::executor` 获取当前异步函数运行时绑定的 io_context
    std::shared_ptr<asio::io_context>             ioCtx        = nullptr;
    std::shared_ptr<neograph::graph::GraphEngine> engine       = nullptr;
    std::shared_ptr<AgentContext>                 agentContext = nullptr;
    /// per-agent 节点注册表 (支持多 Agent 实例, 不依赖全局 NodeFactory)
    /// - 非 const 引用 (插件可注册节点类型; 与 AgentContext::graphRegistry 同对象)
    std::shared_ptr<neograph::graph::GraphRegistry> graphRegistry = nullptr;

    /// - `in_ioCtx` / `in_bus`: 外部统一给的调度器与事件总线 (容器挂根时用);
    ///   为空时自建。总线就在传入的这条 io_context 上, 之后不再替换
    BaseAgent(
        std::shared_ptr<agentxx::agent::AgentConfig> in_config,
        std::shared_ptr<asio::io_context>            in_ioCtx = nullptr,
        std::shared_ptr<agentxx::events::EventBus>   in_bus   = nullptr
    );

    asio::awaitable<void> init();

    struct TurnResult {
        // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节
        std::string errorMessage;
        bool        hasError    = false;
        bool        interrupted = false;
        /// 本轮因取消而结束 (errorMessage 只是给界面看的文案, 判定不看它)
        bool        canceled    = false;
    };

    /// 统一轮次核心的请求
    /// - 主轮次、内部路径与子代理都经它描述一轮输入与运行选项
    struct TurnRequest {
        /// 输入方式: 用户输入文本 (主轮次)、现成消息列表 (内部路径与子代理),
        /// 或只从图检查点恢复被中断的轮次 (不追加输入)
        enum class InputMode : uint8_t {
            UserText,
            Messages,
            Resume,
        };

        std::string sessionId;
        InputMode   inputMode = InputMode::UserText;

        // ---- UserText 模式 ----
        std::string                  userInput;
        std::vector<MediaAttachment> attachments;
        std::string                  inputSource;

        // ---- Messages 模式 ----
        std::vector<neograph::ChatMessage> messages;
        /// 是否把 user 消息追加为展示历史行 (system / assistant / tool 不追加)
        bool appendUserViewMessages = false;

        // ---- 共用 ----
        std::string                                   modelName;
        std::shared_ptr<AgentIOBase>                  io;
        std::shared_ptr<neograph::graph::CancelToken> cancelToken;
        /// 额外的图事件回调 (EventBridge 处理后转发; 内部路径收集正文, 子代理发进度)
        neograph::graph::GraphStreamCallback callback;
        /// HIL 等待超时; 空时取会话 IO 端点配置, <= 0 不限制
        std::optional<std::chrono::milliseconds> hilTimeout;
        /// 是否把最终运行结果拷进 TurnOutcome::fullResult
        bool captureFullResult = false;
        /// 是否把提示行 (错误 / 取消 / 中断 / 轮次统计) 写入展示历史
        bool writeDisplayTips = true;
        /// 是否发布轮次起止事件 (事件中心与类型化总线)
        bool publishTurnEvents = true;
    };

    /// 统一轮次核心的执行结果
    struct TurnOutcome {
        TurnResult result;
        /// 循环退出时中断仍未完成 (无处理者 / 未响应 / 无结果可注入)
        bool        unresolvedInterrupt = false;
        std::string interruptNode;
        /// 请求 captureFullResult 时的最终运行结果
        std::optional<neograph::graph::RunResult> fullResult;
        /// 本轮实际使用的取消令牌 (请求未给时由核心新建)
        std::shared_ptr<neograph::graph::CancelToken> cancelToken;
    };

    /// 统一轮次核心: 所有驱动一轮会话执行的入口都走这里
    /// - 负责会话获取与线程绑定、插件轮次边界、会话总线与取消令牌登记、指标与轮次事件、
    ///   EventBridge (展示历史 / tps / 总线发布)、AgentRunner (运行 + 中断处理 + 恢复)
    ///   以及轮末收尾 (统计提示 / turn.end / 持久化 / 指标)
    /// - 出错与取消写进 TurnResult; 未处理的中断写进 unresolvedInterrupt
    asio::awaitable<TurnOutcome> runSessionTurnAsync(TurnRequest request);

    /// 选择指定会话 modelcall 使用的模型 (运行时切换, 按 sessionId 隔离)
    /// - modelName 为空或不存在时不改变该会话的选择
    void selectModel(std::string_view sessionId, std::string_view modelName);

    /// 指定会话当前实际使用的模型显示名称 (解析会话选择/默认模型)
    std::string getCurrentModelName(std::string_view sessionId) const;

    /// 获取当前使用的语言 (若指定 sessionId 且该会话有独立设置则优先返回, 否则返回
    /// agentConfig->language, 回退 "en")
    std::string getLanguage(std::string_view sessionId = "") const;

    /// 指定使用的语言 (不支持 auto, 为空或 auto 设为 "en")
    void setLanguage(std::string_view language, std::string_view sessionId = "");

    /// 会话语言是否由配置显式指定 (yaml `language` / FFI 配置 JSON)
    /// - 为 true 时连接端点不再用客户端界面语言覆盖 (见 AgentContext::isLanguageExplicit)
    bool isLanguageExplicit() const;

    /// 执行一轮对话
    /// - 消息由 Session 内部管理 (viewMessages 展示历史 + 会话 LLM 上下文两个数据集;
    ///   上下文是唯一权威, 图状态不持有消息)
    /// - 增量事件经 io->sendToPeer(WireDelta) 推送 (io 端点须已设置 transport);
    ///   io 传 nullptr 时为 headless 模式, 不产出事件
    /// - `inputSource`: 输入来源标记 (空 = 用户自己输入; `event:<事件名>` = 事件中心投递),
    ///   写进展示消息与 TurnStart 增量, 客户端只用于展示样式
    asio::awaitable<TurnResult> runTurnAsync(
        std::string_view             sessionId,
        std::string_view             userInput,
        std::shared_ptr<AgentIOBase> io,
        std::string_view             modelName   = "",
        std::vector<MediaAttachment> attachments = {},
        std::string_view             inputSource = ""
    );

    /// 从图检查点恢复被中断的轮次 (不追加新输入)
    /// - 用于重启后用户处理了待处理中断: 答案已记在待处理中断表里, 中断处理循环会
    ///   直接取用并恢复图执行
    /// - 会话没有可恢复的中断状态时返回错误结果 (errorMessage 说明原因)
    asio::awaitable<TurnOutcome> resumeInterruptedTurnAsync(
        std::string_view             sessionId,
        std::shared_ptr<AgentIOBase> io
    );

    /// 会话是否有可恢复的中断状态: 内存里没有该会话的 graphData, 且图检查点里
    /// 存着上次中断时的 graphData (与 [runSessionTurnAsync] 的恢复判定一致)
    bool hasInterruptedTurn(std::string_view sessionId) const;

    /// 收集会话启动时通知的信息 (MCP/Skill/Memory)
    /// - CodeAgent 覆写以收集实际加载的组件列表
    virtual void collectAppendComponentInfo(std::vector<AppendComponentNotification>& notifications
    );

    virtual ~BaseAgent();

    /// 安全停止 Agent 插件。协程会切换到 agent IO executor 执行关闭。
    asio::awaitable<bool>
        shutdownAsync(std::chrono::milliseconds timeout = std::chrono::seconds{30});

    /// 获取底层图引擎 (注意生命周期: 与 BaseAgent 共享所有权)
    neograph::graph::GraphEngine* getEngine();

    /// 获取 agent 上下文 (ioCtx / middleware / 会话存储等)
    std::shared_ptr<AgentContext> getContext();

    /// 拼接指定会话的完整系统提示词 (systemPrompt + appendSystemPrompts + 动态 appendSystemMessage)
    /// - 供 modelcall 节点及上下文查看 (WireGetContext / TUI LLMContext) 使用
    std::string buildSystemPrompt(std::string_view sessionId = "") const;

    /// 以指定消息列表运行一轮 agent (可自定义 system prompt 等效消息),
    /// 收集完整输出为字符串
    /// - [messages] 直接作为本轮输入消息 (含 system 角色即自定义系统提示)
    /// - [callback] 可选: 每次图事件回调 (用于流式展示)
    /// - [cancelToken] 可选: 外部可触发的取消令牌。传入后会登记到会话并交给图引擎,
    ///   取消时中断进行中的模型请求与工具调用; 调用方须在 agent 的 io 线程上调用
    asio::awaitable<std::string> runOverMsgsTurnAsync(
        std::string_view                                        sessionId,
        const std::vector<neograph::ChatMessage>&               messages,
        std::function<void(const neograph::graph::GraphEvent&)> callback    = nullptr,
        std::string_view                                        modelName   = "",
        std::shared_ptr<neograph::graph::CancelToken>           cancelToken = nullptr
    );

    /// 以单条用户输入运行一轮 agent, 可附加自定义 system prompt
    asio::awaitable<std::string> runSingleInputAsync(
        std::string_view sessionId,
        std::string_view userInput,
        std::string_view systemPrompt = "",
        std::string_view modelName    = ""
    );

    struct SimpleRunResult {
        std::string                content;
        neograph::graph::RunResult fullResult;
    };

    /// 流式运行一轮 (输入固定为 [messages], 收集最终输出与完整 RunResult)
    asio::awaitable<SimpleRunResult> runStreamTurnAsync(
        const std::vector<neograph::ChatMessage>& messages,
        std::string_view                          modelName = ""
    );

    /// 合并的 run helper: 构造 RunConfig + 执行并收集 content
    asio::awaitable<SimpleRunResult> runInternalAsync(
        std::string_view                              sessionId,
        std::vector<neograph::ChatMessage>            messages,
        neograph::graph::GraphStreamCallback          callback     = nullptr,
        std::string_view                              modelName    = "",
        bool                                          cleanupAfter = false,
        std::shared_ptr<neograph::graph::CancelToken> cancelToken  = nullptr
    );

protected:

    // =================================================================
    // 扩展点: 子类 override 以自定义 agent 行为
    // =================================================================

    /// 添加中间件到 agentContext->middlewareHandleContext->handles
    /// - 在 init() 中于 initTools() 之前调用
    /// - 中间件自带的 toolcalls 会在 initTools() 之后被自动收集
    virtual asio::awaitable<void> initMiddleware();

    /// 创建工具列表
    /// - 在 init() 中于 initMiddleware() 之后调用
    /// - 返回的工具会被注册到 GraphEngine
    virtual asio::awaitable<std::vector<std::unique_ptr<agentxx::tools::XXToolBase>>> initTools();

    /// 构建图定义 JSON
    /// - 默认实现返回标准 ReAct 循环:
    ///   __start__ → agent_start → llm → [条件边: xx_has_tool_calls?] → tools/agent_end → __end__
    /// - 图名称固定为 "agentxx.default" (插件可经 graph 接口表查看/修改)
    virtual neograph::json initGraphDefinition();

    /// 获取当前执行图 JSON 定义 (构建 engine 前生效的最终值, 含插件修改)
    /// - 图定义是图引擎方言 (neograph::json), 与业务 Json 分离
    const neograph::json& getGraphDefinitionJson() const {
        return agentContext ? agentContext->graphDefinitionJson : graphDefinitionJson_;
    }

    /// 获取当前执行图名称 (默认 "agentxx.default")
    std::string getGraphName() const {
        const auto& def = getGraphDefinitionJson();
        if (def.is_object() && def.contains("name") && def["name"].is_string()) {
            return def["name"].get<std::string>();
        }
        return std::string{kDefaultGraphName};
    }

    /// 默认执行图名称 (插件可经 graph 接口表查询/修改)
    inline static constexpr std::string_view kDefaultGraphName{"agentxx.default"};

    /// 向 per-agent GraphRegistry 注册节点类型
    /// - 默认注册 4 个核心节点: AgentStart / AgentEnd / ModelCall / Toolcall
    /// - 子类可 override 添加自定义节点类型
    virtual void initRegisterNodes(neograph::graph::GraphRegistry& registry);

    // =================================================================
    // 内部辅助方法
    // =================================================================

    /// 创建模型 Provider 注册表并注入 AgentContext
    void initModelRegistry();

    /// 创建事件总线并注入 AgentContext
    /// - 构造函数里已调用一次 (插件加载阶段就需要总线, 见调用点的说明)
    /// - 幂等: 总线已存在时保留原对象, 插件早先挂上的订阅不失效
    void initEventBus();

    /// 创建事件中心 (值 / 状态 / 等待 / 投递) 并挂到 agent 总线上
    /// - 按 AgentConfig 的 `event.*` 填预算与默认值
    /// - 注入"跑一轮"回调: 没有任何驱动端 (headless 嵌入方) 且 `event.allow_headless_turn`
    ///   时由事件中心自己开一轮 (否则只做延迟投递, 不烧额度); 该开关在端点打开
    ///   `EndpointConfig::stopWhenAllClientsDisconnected` 时也阻止断线取消轮次
    /// - 注入后重启时经 shutdownAsync 的 closeAll 清空等待与定时器
    void initEventHub(asio::any_io_executor executor);

    /// 收集中间件自带的 toolcalls 到工具列表
    void initMiddlewareTools(std::vector<std::unique_ptr<agentxx::tools::XXToolBase>>& tools);

    /// 为所有工具创建 summarization 压缩句柄
    void initSummarizationHandles(
        const std::vector<std::unique_ptr<agentxx::tools::XXToolBase>>& tools
    );

    /// 通知 agent 启动进度 (供 init/initTools 各启动阶段调用):
    /// - 经 agentContext->initNotifier 转发给客户端 (TUI banner 展示);
    ///   未注册回调时 no-op
    /// - 必须由 agent 线程 (init 协程上下文) 调用
    void notifyInitProgress(std::string_view step);

    /// 加载后启动断言: 模型 / 必要图节点 / 工具定义 / 插件目录 / 持久化
    /// - 配置或依赖有问题时立即失败 (抛出带原因的 std::runtime_error), 而不是等
    ///   第一轮对话才暴露
    /// - 持久化只在配置要求时校验目录可写; 未配置 dataDir 的内存模式保留可用,
    ///   但明确记录为"不持久化", 不做部分持久化
    void verifyStartupAssembly() const;

private:

    /// 插件管理器是否由本 agent 自建 (无外部管理器时的单 agent / 测试场景)
    /// - true: init 时自己加载配置里的插件, 关闭时自己关管理器
    /// - false: 由主程序注入 (进程一份), 本 agent 只挂载/拆挂载
    bool ownsPluginHost_ = false;

    /// 执行图定义备用存储 (agentContext 为空时使用; 正常情况下
    /// graphDefinitionJson 存于 AgentContext 供插件读写)
    neograph::json graphDefinitionJson_ = neograph::json::object();

    /// 流式单轮会话的序号 (只在 agent io 线程上递增, 用成员不用函数内静态)
    uint64_t runStreamSeq_ = 0;
};

} // namespace agent
} // namespace agentxx
