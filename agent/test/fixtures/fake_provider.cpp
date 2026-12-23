#include "agentxx-test/fixtures/fake_provider.h"

namespace agentxx {
namespace test {

void FakeProvider::pushText(std::string text, int delayMs, size_t chunkChars) {
    FakeStep step;
    step.kind       = FakeStep::Kind::Text;
    step.text       = std::move(text);
    step.delayMs    = delayMs;
    step.chunkChars = chunkChars;
    pushStep(std::move(step));
}

void FakeProvider::pushThinking(
    std::string thinking,
    std::string answer,
    int         delayMs,
    size_t      chunkChars
) {
    FakeStep step;
    step.kind               = FakeStep::Kind::Text;
    step.thinking           = std::move(thinking);
    step.text               = std::move(answer);
    step.delayMs            = delayMs;
    step.chunkChars         = chunkChars;
    step.thinkingChunkChars = chunkChars;
    pushStep(std::move(step));
}

void FakeProvider::pushToolCalls(std::vector<neograph::ToolCall> calls, int delayMs) {
    FakeStep step;
    step.kind      = FakeStep::Kind::ToolCalls;
    step.toolCalls = std::move(calls);
    step.delayMs   = delayMs;
    pushStep(std::move(step));
}

void FakeProvider::pushError(int status, std::string body, int delayMs) {
    FakeStep step;
    step.kind        = FakeStep::Kind::Error;
    step.errorStatus = status;
    step.errorBody   = std::move(body);
    step.delayMs     = delayMs;
    pushStep(std::move(step));
}

void FakeProvider::pushStep(FakeStep step) {
    std::lock_guard<std::mutex> lock(mutex_);
    script_.push_back(std::move(step));
}

void FakeProvider::setDefaultText(std::string text) {
    std::lock_guard<std::mutex> lock(mutex_);
    defaultText_ = std::move(text);
}

void FakeProvider::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    script_.clear();
    defaultText_ = "fake response";
    requests_.clear();
    cancelObserved_ = 0;
}

size_t FakeProvider::requestCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_.size();
}

neograph::CompletionParams FakeProvider::requestAt(size_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= requests_.size()) {
        throw std::out_of_range{"FakeProvider::requestAt: index out of range"};
    }
    return requests_[index];
}

std::vector<neograph::CompletionParams> FakeProvider::requests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_;
}

std::vector<std::string> FakeProvider::lastRequestRoles() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string>    roles;
    if (requests_.empty()) {
        return roles;
    }
    for (const auto& m : requests_.back().messages) {
        roles.push_back(m.role);
    }
    return roles;
}

int FakeProvider::cancelObserved() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelObserved_;
}

std::string FakeProvider::get_name() const {
    return "fake";
}

asio::awaitable<neograph::ChatCompletion>
    FakeProvider::complete_async(const neograph::CompletionParams& params) {
    co_return co_await invoke_format_data(params, nullptr);
}

asio::awaitable<neograph::ChatCompletion> FakeProvider::invoke_format_data(
    const neograph::CompletionParams& params,
    FormatDataStreamCallback          on_chunk
) {
    // 协程挂起期间保活 (调用方可能已释放注册表里的引用)
    auto self = shared_from_this();

    const FakeStep step = takeStep();
    recordRequest(params);

    if (step.delayMs > 0 && !co_await waitInterruptible(step.delayMs, params)) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cancelObserved_++;
        }
        // 与真实 provider 的网络中断同语义: 交给上层按取消处理
        throw neograph::graph::CancelledException{
            "fake provider: request Canceled while waiting"
        };
    }
    if (step.kind == FakeStep::Kind::Error) {
        throw std::runtime_error{errorTextOf(step)};
    }

    emitChunks(
        step.thinking,
        step.thinkingChunkChars,
        neograph::ChatStreamChunk::TYPE_THINKING,
        on_chunk
    );
    emitChunks(step.text, step.chunkChars, neograph::ChatStreamChunk::TYPE_CONTENT, on_chunk);

    neograph::ChatCompletion completion;
    completion.message.role               = "assistant";
    completion.message.content            = step.text;
    completion.message.tool_calls         = step.toolCalls;
    completion.stop_reason                = step.toolCalls.empty() ? "end_turn" : "tool_use";
    completion.usage.prompt_tokens        = step.promptTokens;
    completion.usage.completion_tokens    = step.completionTokens;
    completion.usage.total_tokens         = step.promptTokens + step.completionTokens;
    completion.usage.cached_prompt_tokens = step.cachedTokens;
    completion.usage.reasoning_tokens     = step.reasoningTokens;
    // 缓存写入量: 真实 Anthropic provider 也走这条额外通道,
    // 由模型调用节点取出写用量记录 (取用后该键置空, 不进入会话消息)
    if (step.cacheWriteTokens > 0) {
        agentxx::protocol::setUsageDetail(
            completion,
            agentxx::protocol::UsageDetail{step.cachedTokens, step.cacheWriteTokens}
        );
    }
    co_return completion;
}

FakeStep FakeProvider::takeStep() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (script_.empty()) {
        FakeStep step;
        step.kind = FakeStep::Kind::Text;
        step.text = defaultText_;
        return step;
    }
    FakeStep step = std::move(script_.front());
    script_.pop_front();
    return step;
}

void FakeProvider::recordRequest(const neograph::CompletionParams& params) {
    std::lock_guard<std::mutex> lock(mutex_);
    requests_.push_back(params);
}

asio::awaitable<bool>
    FakeProvider::waitInterruptible(int ms, const neograph::CompletionParams& params) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{ms};
    asio::steady_timer timer{co_await asio::this_coro::executor};
    while (std::chrono::steady_clock::now() < deadline) {
        if (params.cancel_token && params.cancel_token->is_cancelled()) {
            co_return false;
        }
        auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()
        );
        timer.expires_after(std::min(remain, std::chrono::milliseconds{10}));
        // boost.asio 的 error_code 是 boost::system::error_code (不是 std::error_code)
        boost::system::error_code ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        if (ec) {
            // 协程被取消 (运行取消 / 处理方放弃): 与网络中断同语义
            co_return false;
        }
    }
    co_return true;
}

void FakeProvider::emitChunks(
    const std::string&              text,
    size_t                          chunkChars,
    int                             type,
    const FormatDataStreamCallback& on_chunk
) {
    if (!on_chunk || text.empty()) {
        return;
    }
    const size_t want = (chunkChars == 0) ? text.size() : chunkChars;
    size_t       pos  = 0;
    while (pos < text.size()) {
        size_t end = std::min(pos + want, text.size());
        // 切成多字节字符中间时向后让位到下一个字符起点
        while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
            ++end;
        }
        neograph::ChatStreamChunk chunk;
        chunk.type = type;
        chunk.data = text.substr(pos, end - pos);
        on_chunk(chunk);
        pos = end;
    }
}

std::string FakeProvider::errorTextOf(const FakeStep& step) {
    if (step.errorBody.empty()) {
        return fmt::format("fake provider error: HTTP {}", step.errorStatus);
    }
    return fmt::format("fake provider error: HTTP {} {}", step.errorStatus, step.errorBody);
}

} // namespace test
} // namespace agentxx
