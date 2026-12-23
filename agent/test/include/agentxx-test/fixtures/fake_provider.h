#pragma once
/// 假 provider: 不经网络直接产出固定流、错误、延迟与工具调用。
///
/// 用途: 重试、压缩、中断、取消与工具循环用例共用同一注入扩展点, 不依赖真实网络、
/// 额度或本地 HTTP 模拟服务器。注入点是 `ModelProviderRegistry::setProvider`
/// (与真实 provider 完全相同的调用路径)。
///
/// 用法:
/// ```cpp
/// auto provider = std::make_shared<agentxx::test::FakeProvider>();
/// provider->pushToolCalls({agentxx::test::FakeProvider::toolCall("c1", "echo", "{}")});
/// provider->pushText("done");
/// agentxx::test::FakeProvider::inject(agent, "test-fake", provider);
/// ```
/// 注意: 必须在 `agent.init()` 之后注入 —— 注册模型会清除已注入的实例。
#include "agentxx/agent/context.h"
#include "agentxx/agent/model_registry.h"
#include "agentxx/protocol/provider_common.h"
#include "neograph/graph/cancel.h"
#include "neograph/provider.h"
#include <algorithm>
#include <asio/awaitable.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <atomic>
#include <chrono>
#include <deque>
#include <fmt/format.h>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx {
namespace test {

/// 假 provider 的一次响应脚本 (按入队顺序依次生效)
struct FakeStep {
    enum class Kind {
        Text,      ///< 纯文本回复 (按 chunkChars 切片流式返回)
        ToolCalls, ///< 工具调用回复 (无正文)
        Error,     ///< 抛出异常 (文本带 `HTTP <状态码>` 供 LLM 错误分类识别)
    };

    Kind kind = Kind::Text;
    /// Text: 完整回复正文
    std::string text;
    /// Text: 先于正文返回的思考片段 (TYPE_THINKING)
    std::string thinking;
    /// ToolCalls: 本次要调用的工具
    std::vector<neograph::ToolCall> toolCalls;
    /// Error: 模拟 HTTP 状态码 (进异常文本, 分类器按状态码/关键词判定)
    int errorStatus = 500;
    /// Error: 模拟响应体 (关键词分类用, 如 context_length_exceeded)
    std::string errorBody;
    /// 产出响应前的等待时长; 等待期间被取消则抛取消异常
    int delayMs = 0;
    /// >0: 正文按该字符数切片流式返回 (0 = 整段一次返回)
    size_t chunkChars = 0;
    /// 思考片段的切片长度 (0 = 整段)
    size_t thinkingChunkChars = 0;
    /// 用量统计 (记账与聚合断言用)
    int promptTokens     = 100;
    int completionTokens = 50;
    int cachedTokens     = 0;
    /// 写入 prompt 缓存的 token 数 (仅 Anthropic 类 provider 会回报)
    int cacheWriteTokens = 0;
    int reasoningTokens  = 0;
};

/// 假 provider: 按脚本产出响应, 并记录收到的请求
/// - 脚本用尽后按 `defaultText_` 返回 (默认 `"fake response"`), 因此"无限轮"用例
///   不必把脚本写满
/// - 所有方法仅由 agent io 线程调用 (与真实 provider 一致), 内部互斥量只为
///   测试线程读取记录时的安全
class FakeProvider final : public neograph::Provider,
                           public std::enable_shared_from_this<FakeProvider> {
public:

    using FormatDataStreamCallback = neograph::FormatDataStreamCallback;

    /// 生成一个工具调用声明
    static neograph::ToolCall toolCall(std::string id, std::string name, std::string arguments) {
        return neograph::ToolCall{std::move(id), std::move(name), std::move(arguments)};
    }

    /// 把假 provider 注入 agent 上下文的模型注册表
    /// - 需在 `agent.init()` 之后调用
    template<typename AgentT>
    static void
        inject(AgentT& agent, std::string_view modelName, std::shared_ptr<FakeProvider> provider) {
        agent.agentContext->modelRegistry->setProvider(modelName, std::move(provider));
    }

    // ---- 脚本 ----

    /// 追加一次纯文本回复
    void pushText(std::string text, int delayMs = 0, size_t chunkChars = 0);

    /// 追加一次"思考 + 正文"回复
    void pushThinking(
        std::string thinking,
        std::string answer,
        int         delayMs    = 0,
        size_t      chunkChars = 0
    );

    /// 追加一次工具调用回复
    void pushToolCalls(std::vector<neograph::ToolCall> calls, int delayMs = 0);

    /// 追加一次失败响应
    /// - `status`: 进异常文本的 HTTP 状态码 (401 鉴权 / 400+关键词 超限 / 429 限流 …)
    /// - `body`:   附加到异常文本的响应体 (关键词分类用)
    void pushError(int status, std::string body = {}, int delayMs = 0);

    /// 直接追加完整脚本条目 (需要设置用量等字段时使用)
    void pushStep(FakeStep step);

    /// 脚本用尽后的回复文本
    void setDefaultText(std::string text);

    /// 清空脚本、默认文本与全部记录
    void reset();

    // ---- 记录 ----

    size_t requestCount() const;

    /// 第 index 次请求的副本 (越界抛 std::out_of_range)
    neograph::CompletionParams requestAt(size_t index) const;

    std::vector<neograph::CompletionParams> requests() const;

    /// 最后一次请求的消息角色序列 (断言请求体结构用; 无请求时为空)
    std::vector<std::string> lastRequestRoles() const;

    /// 在等待期间观察到取消的次数
    int cancelObserved() const;

    // ---- neograph::Provider ----

    std::string get_name() const override;

    asio::awaitable<neograph::ChatCompletion>
        complete_async(const neograph::CompletionParams& params) override;

    asio::awaitable<neograph::ChatCompletion> invoke_format_data(
        const neograph::CompletionParams& params,
        FormatDataStreamCallback          on_chunk
    ) override;

private:

    FakeStep takeStep();

    void recordRequest(const neograph::CompletionParams& params);

    /// 等待 `ms` 毫秒; 期间轮询取消令牌, 被取消返回 false
    /// - 轮询间隔 10 ms: 假 provider 没有真实套接字, 用它模拟"取消立即中断未完成的请求"
    asio::awaitable<bool> waitInterruptible(int ms, const neograph::CompletionParams& params);

    /// 按 UTF-8 边界切片发送流式片段 (不切断多字节字符)
    static void emitChunks(
        const std::string&              text,
        size_t                          chunkChars,
        int                             type,
        const FormatDataStreamCallback& on_chunk
    );

    /// 失败响应的异常文本: 带 HTTP 状态码与响应体, 便于错误分类识别
    static std::string errorTextOf(const FakeStep& step);

    mutable std::mutex                      mutex_;
    std::deque<FakeStep>                    script_;
    std::string                             defaultText_ = "fake response";
    std::vector<neograph::CompletionParams> requests_;
    int                                     cancelObserved_ = 0;
};

} // namespace test
} // namespace agentxx
