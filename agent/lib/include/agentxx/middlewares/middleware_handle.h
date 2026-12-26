#pragma once

#include "asio/awaitable.hpp"
#include "asio/io_context.hpp"
#include "neograph/neograph.h"
#include "utilxx_base/container_util.h"
#include "utilxx_base/json.h"
#include <any>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace asio = ::boost::asio;

namespace agentxx {
namespace agent {
class AgentContext;
} // namespace agent
namespace tools {
class XXToolBase;
} // namespace tools

namespace middleware {
using onGraphNodeBeforeCallFunc
    = std::function<asio::awaitable<void>(neograph::graph::NodeInput& in)>;
using onGraphNodeAfterCallFunc = std::function<asio::awaitable<
    void>(const neograph::graph::NodeInput& in, neograph::graph::NodeOutput& result)>;

/// 批准之后、执行之前修改工具参数的中间件回调
/// - 时点: 权限判定与授权之后、派发执行之前; 修改不重新判定、不作废授权
/// - 参数正文由工具调用节点直接传给回调, 回调就地修改
using ToolcallArgsAfterApprovalHook = std::function<asio::awaitable<void>(
    const neograph::graph::NodeInput& in,
    std::string_view                  toolName,
    utilxx_base::Json&                args)>;

class MiddlewareContext;
class InterruptHandleArg;

class BaseMiddlewareState {
public:

    BaseMiddlewareState() {}

    virtual ~BaseMiddlewareState() {}
};

template<typename T>
concept BaseMiddlewareStateType
    = std::same_as<T, BaseMiddlewareState> || std::derived_from<T, BaseMiddlewareState>;

/// 接口类型
/// - 主要用于接收多种泛型参数, 见
/// [MiddlewareContext::handles]，handles
///   需要接收多种不同继承后的模版类型
///   BaseMiddlewareHandle<BaseMiddlewareStateType>，当 state
///   被继承时编译会失败，因此拉出 [BaseMiddlewareHandleInterface] 无 state
///   模版参数作为基本类型
class BaseMiddlewareHandleInterface {
protected:
public:

    /// 谨慎存储/修改 middleware 中的变量，
    /// 这里放 agent 中所有会话共享的状态, 单会话变量应该放 state 内

    /// 名称
    std::string                                 name;
    std::weak_ptr<agentxx::agent::AgentContext> agentContext;
    /// 是否已禁用 (禁用后 WrapHandleBaseNode 遍历跳过, 不执行任何回调)
    /// - 供插件热卸载/禁用使用: 运行中置位安全 (len 已缓存), 轮末由
    ///   PluginManager::flushPendingCleanup 从 handles 移除
    /// - 普通中间件不使用, 保持 false
    bool disabled = false;
    /// 会被添加移动到 agent 中，完成后此处留空数组
    std::vector<std::unique_ptr<agentxx::tools::XXToolBase>> toolcalls{};
    /// 每个 [Middleware] 全局共享，按会话ID 取值 <sessionId, state>
    std::map<std::string, std::shared_ptr<BaseMiddlewareState>, std::less<>> states{};

    BaseMiddlewareHandleInterface(
        std::string_view                            in_name,
        std::weak_ptr<agentxx::agent::AgentContext> in_agentContext
    );

    /// ================ warp call ================
    virtual asio::awaitable<void> onAgentcallStartFunc(neograph::graph::NodeInput& in) = 0;

    virtual asio::awaitable<void> onAgentcallEndFunc(
        const neograph::graph::NodeInput& in,
        neograph::graph::NodeOutput&      result
    ) = 0;

    virtual asio::awaitable<void> onModelcallStartFunc(neograph::graph::NodeInput& in) = 0;

    virtual asio::awaitable<void> onModelcallRunFunc(neograph::graph::NodeInput& in) = 0;

    virtual asio::awaitable<void> onModelcallEndFunc(
        const neograph::graph::NodeInput& in,
        neograph::graph::NodeOutput&      result
    ) = 0;

    virtual asio::awaitable<void> onToolcallStartFunc(neograph::graph::NodeInput& in) = 0;

    /// 批准之后、执行之前修改工具参数的入口（默认空实现）
    /// - 调用方把改动前后摘要（FNV-1a）记进审计日志，不记参数正文
    virtual asio::awaitable<void> onToolcallArgsAfterApprovalFunc(
        const neograph::graph::NodeInput& in,
        std::string_view                  toolName,
        utilxx_base::Json&                args
    ) = 0;

    virtual asio::awaitable<void>
        onToolcallEndFunc(const neograph::graph::NodeInput& in, neograph::graph::NodeOutput& result)
        = 0;

    virtual ~BaseMiddlewareHandleInterface();

    static utilxx_base::Json getLastMessageJson(const neograph::graph::NodeInput& in);

    static std::optional<neograph::ChatMessage> getLastMessage(const neograph::graph::NodeInput& in
    );

    /// 取消息列表中最后一条 (未使用图状态; 上下文以会话为权威后供节点使用)
    static std::optional<neograph::ChatMessage>
        getLastMessage(const std::vector<neograph::ChatMessage>& messages);

    static const neograph::ChatMessage*
        getLastAssistantToolcallMessage(std::vector<neograph::ChatMessage>& messages);

    static const neograph::ChatMessage*
        getLastToolcallResultMessage(std::vector<neograph::ChatMessage>& messages);

    static void printMessage(const neograph::ChatMessage& msg, size_t index = 1);

    static void printMessages(
        const std::vector<neograph::ChatMessage>& messages,
        bool                                      printSystemMsg = true
    );
};

template<BaseMiddlewareStateType T>
class BaseMiddlewareHandle : public BaseMiddlewareHandleInterface {
protected:
public:

    BaseMiddlewareHandle(
        std::string_view                            in_name,
        std::weak_ptr<agentxx::agent::AgentContext> in_agentContext
    ) :
        BaseMiddlewareHandleInterface(in_name, in_agentContext) {}

    // 如果想添加 system msg，应当在 [onAgentcallStartFunc] 等一轮只执行一次的节点中处理
    // 否则会被重复添加多次
    asio::awaitable<void> onAgentcallStartFunc(neograph::graph::NodeInput& in) override {
        co_return;
    }

    asio::awaitable<void> onAgentcallEndFunc(
        const neograph::graph::NodeInput& in,
        neograph::graph::NodeOutput&      result
    ) override {
        co_return;
    }

    asio::awaitable<void> onModelcallStartFunc(neograph::graph::NodeInput& in) override {
        co_return;
    }

    asio::awaitable<void> onModelcallRunFunc(neograph::graph::NodeInput& in) override {
        co_return;
    }

    asio::awaitable<void> onModelcallEndFunc(
        const neograph::graph::NodeInput& in,
        neograph::graph::NodeOutput&      result
    ) override {
        co_return;
    }

    asio::awaitable<void> onToolcallStartFunc(neograph::graph::NodeInput& in) override {
        co_return;
    }

    asio::awaitable<void> onToolcallArgsAfterApprovalFunc(
        const neograph::graph::NodeInput& /*in*/,
        std::string_view /*toolName*/,
        utilxx_base::Json& /*args*/
    ) override {
        co_return;
    }

    asio::awaitable<void> onToolcallEndFunc(
        const neograph::graph::NodeInput& in,
        neograph::graph::NodeOutput&      result
    ) override {
        co_return;
    }

    /// ================ state ================
    virtual asio::awaitable<void> stateReadBlock(const std::function<asio::awaitable<void>()>& func
    ) {
        if (nullptr != func) {
            co_await func();
        }
    }

    virtual asio::awaitable<void> stateWriteBlock(const std::function<asio::awaitable<void>()>& func
    ) {
        if (nullptr != func) {
            co_await func();
        }
    }

    /// 延迟加载 state
    /// - 中间件状态**只存内存**: 这里恒为新建空 state, 不做跳进程持久化
    ///   (`Session` 的上下文与展示历史才有写入磁盘, 见 index.md 的持久化小节)
    /// - 会话结束时由 `MiddlewareContext::cleanupSession` 统一清理各 handle 的 state
    virtual asio::awaitable<std::shared_ptr<T>> loadStateItem(std::string_view sessionId) {
        auto ptr = std::make_shared<T>();
        utilxx_base::insertOrAssignHeterogeneous(states, sessionId, ptr);
        co_return ptr;
    }

    virtual asio::awaitable<std::shared_ptr<T>> getStateItem(std::string_view sessionId) {
        {
            auto it = states.find(sessionId);
            if (it != states.end()) {
                co_return (std::static_pointer_cast<T>(it->second));
            }
        }
        co_return co_await loadStateItem(sessionId);
    }

    virtual bool containsItem(std::string_view sessionId) {
        return states.contains(sessionId);
    }
};

/// 中间件生命周期拦截回调集合
/// - 采用聚合体设计, 未指定的阶段天然默认为 nullptr
/// - 支持 C++20 指定初始化器 (Designated Initializers)
struct MiddlewareHooks {
    onGraphNodeBeforeCallFunc onAgentcallStart = nullptr;
    onGraphNodeAfterCallFunc  onAgentcallEnd   = nullptr;
    onGraphNodeBeforeCallFunc onModelcallStart = nullptr;
    onGraphNodeBeforeCallFunc onModelcallRun   = nullptr;
    onGraphNodeAfterCallFunc  onModelcallEnd   = nullptr;
    onGraphNodeBeforeCallFunc onToolcallStart  = nullptr;
    onGraphNodeAfterCallFunc  onToolcallEnd    = nullptr;
    /// 批准之后、执行之前的参数修改（见 [ToolcallArgsAfterApprovalHook]）
    ToolcallArgsAfterApprovalHook onToolcallArgsAfterApproval = nullptr;
};

template<BaseMiddlewareStateType T>
class MiddlewareWrapHandle : public BaseMiddlewareHandle<T> {
public:

    onGraphNodeBeforeCallFunc onAgentcallStart;
    onGraphNodeAfterCallFunc  onAgentcallEnd;
    onGraphNodeBeforeCallFunc onModelcallStart;
    onGraphNodeBeforeCallFunc onModelcallRun;
    onGraphNodeAfterCallFunc  onModelcallEnd;
    onGraphNodeBeforeCallFunc onToolcallStart;
    onGraphNodeAfterCallFunc  onToolcallEnd;
    ToolcallArgsAfterApprovalHook onToolcallArgsAfterApproval;

    MiddlewareWrapHandle(
        std::string_view                            in_name,
        std::weak_ptr<agentxx::agent::AgentContext> in_agentContext,
        MiddlewareHooks                             in_hooks = {}
    ) :
        BaseMiddlewareHandle<T>(in_name, in_agentContext),
        onAgentcallStart(std::move(in_hooks.onAgentcallStart)),
        onAgentcallEnd(std::move(in_hooks.onAgentcallEnd)),
        onModelcallStart(std::move(in_hooks.onModelcallStart)),
        onModelcallRun(std::move(in_hooks.onModelcallRun)),
        onModelcallEnd(std::move(in_hooks.onModelcallEnd)),
        onToolcallStart(std::move(in_hooks.onToolcallStart)),
        onToolcallEnd(std::move(in_hooks.onToolcallEnd)),
        onToolcallArgsAfterApproval(std::move(in_hooks.onToolcallArgsAfterApproval)) {}

    MiddlewareWrapHandle(
        std::string_view                            in_name,
        std::weak_ptr<agentxx::agent::AgentContext> in_agentContext,
        const onGraphNodeBeforeCallFunc&            in_onAgentcallStart,
        const onGraphNodeAfterCallFunc&             in_onAgentcallEnd,
        const onGraphNodeBeforeCallFunc&            in_onModelcallStart,
        const onGraphNodeBeforeCallFunc&            in_onModelcallRun,
        const onGraphNodeAfterCallFunc&             in_onModelcallEnd,
        const onGraphNodeBeforeCallFunc&            in_onToolcallStart,
        const onGraphNodeAfterCallFunc&             in_onToolcallEnd
    ) :
        MiddlewareWrapHandle(
            in_name,
            in_agentContext,
            MiddlewareHooks{
                .onAgentcallStart = in_onAgentcallStart,
                .onAgentcallEnd   = in_onAgentcallEnd,
                .onModelcallStart = in_onModelcallStart,
                .onModelcallRun   = in_onModelcallRun,
                .onModelcallEnd   = in_onModelcallEnd,
                .onToolcallStart  = in_onToolcallStart,
                .onToolcallEnd    = in_onToolcallEnd,
            }
        ) {}

    asio::awaitable<void> onAgentcallStartFunc(neograph::graph::NodeInput& in) override {
        if (nullptr != onAgentcallStart) {
            co_await onAgentcallStart(in);
        }
        co_return;
    }

    asio::awaitable<void> onAgentcallEndFunc(
        const neograph::graph::NodeInput& in,
        neograph::graph::NodeOutput&      result
    ) override {
        if (nullptr != onAgentcallEnd) {
            co_await onAgentcallEnd(in, result);
        }
        co_return;
    }

    asio::awaitable<void> onModelcallStartFunc(neograph::graph::NodeInput& in) override {
        if (nullptr != onModelcallStart) {
            co_await onModelcallStart(in);
        }
        co_return;
    }

    asio::awaitable<void> onModelcallRunFunc(neograph::graph::NodeInput& in) override {
        if (nullptr != onModelcallRun) {
            co_await onModelcallRun(in);
        }
        co_return;
    }

    asio::awaitable<void> onModelcallEndFunc(
        const neograph::graph::NodeInput& in,
        neograph::graph::NodeOutput&      result
    ) override {
        if (nullptr != onModelcallEnd) {
            co_await onModelcallEnd(in, result);
        }
        co_return;
    }

    asio::awaitable<void> onToolcallStartFunc(neograph::graph::NodeInput& in) override {
        if (nullptr != onToolcallStart) {
            co_await onToolcallStart(in);
        }
        co_return;
    }

    asio::awaitable<void> onToolcallArgsAfterApprovalFunc(
        const neograph::graph::NodeInput& in,
        std::string_view                  toolName,
        utilxx_base::Json&                args
    ) override {
        if (nullptr != onToolcallArgsAfterApproval) {
            co_await onToolcallArgsAfterApproval(in, toolName, args);
        }
        co_return;
    }

    asio::awaitable<void> onToolcallEndFunc(
        const neograph::graph::NodeInput& in,
        neograph::graph::NodeOutput&      result
    ) override {
        if (nullptr != onToolcallEnd) {
            co_await onToolcallEnd(in, result);
        }
        co_return;
    }
};

} // namespace middleware
} // namespace agentxx