#pragma once
/// LLM Provider 共用的 HTTP 请求与 SSE 流读取。
///
/// - `LlmHttpCall`: 发送非流式 JSON POST，统一处理传输失败、429 与状态码。
/// - `SseStreamRunner`: 读取 SSE 流，持有行缓冲、块间超时设置、无有效输出看门狗
///   与连接错误的处理；provider 只提供请求参数和“解析当前缓冲”的回调。

#include "agentxx/protocol/provider_common.h"
#include "agentxx/util/exception.h"
#include "neograph/graph/cancel.h"
#include "utilxx/http_client.h"
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace agentxx {
namespace protocol {

struct LlmHttpCall {
    using Response = utilxx::HttpResponse;

    /// 发送 JSON POST 并检查响应。
    ///
    /// - 传输失败抛 `std::runtime_error`
    /// - HTTP 429 解析 `retry-after` 后抛 `neograph::RateLimitError`
    /// - 非成功状态抛 `std::runtime_error`, 响应体先经 `formatApiError` 转成可读文本
    /// - `acceptAny2xx = false` 时只接受 200 (Anthropic), true 时接受任意 2xx (OpenAI)
    static asio::awaitable<Response> postJsonAsync(
        std::string                                    url,
        std::string                                    body,
        utilxx::HeaderMap                              headers,
        utilxx::HttpClient::RequestConfig              config,
        bool                                           acceptAny2xx,
        std::function<std::string(const std::string&)> formatApiError = {}
    ) {
        auto result = co_await utilxx::HttpClient::postAsync(
            url,
            body,
            "application/json",
            headers,
            config
        );
        if (!result.has_value()) {
            throw std::runtime_error(fmt::format("HTTP request failed: {}", result.error()));
        }

        auto response = std::move(*result);
        if (response.status == 429) {
            auto raw        = response.findHeader("retry-after");
            int  retryAfter = -1;
            if (!raw.empty()) {
                int seconds    = 0;
                auto [ptr, ec] = utilxx_base::parseNumberFromString(raw, seconds);
                if (ec == std::errc{} && seconds >= 0) {
                    retryAfter = seconds;
                }
            }
            throw neograph::RateLimitError(
                fmt::format("API error (HTTP 429): {}", response.body),
                retryAfter
            );
        }

        const bool accepted = acceptAny2xx ? (response.status / 100 == 2)
                                           : (response.status == 200);
        if (!accepted) {
            const std::string detail
                = formatApiError ? formatApiError(response.body) : response.body;
            throw std::runtime_error(
                fmt::format("API error (HTTP {}): {}", response.status, detail)
            );
        }
        co_return response;
    }

    /// 解析成功响应的 JSON；失败时带上状态码、解析错误与响应片段。
    static utilxx_base::Json parseJsonResponse(const Response& response) {
        return agentxx::util::catchError<utilxx_base::Json>(
            [&response]() -> utilxx_base::Json {
                return utilxx_base::Json::parse(response.body);
            },
            [&response](std::string errInfo) -> utilxx_base::Json {
                throw std::runtime_error(fmt::format(
                    "API error (HTTP {}): invalid JSON response ({}): {}",
                    response.status,
                    errInfo,
                    std::string_view{response.body}.substr(0, 512)
                ));
            }
        );
    }
};

/// 一次流式请求所需的参数。
struct LlmSseStreamRequest {
    std::string                                   url;
    std::string                                   body;
    utilxx::HeaderMap                             headers;
    std::chrono::milliseconds                     connectTimeout{std::chrono::seconds{30}};
    std::chrono::milliseconds                     readChunkTimeout{std::chrono::seconds{30}};
    /// 无有效输出的上限; 0 表示不限制 (只看块间超时)
    std::chrono::milliseconds                     outputIdleTimeout{0};
    /// 已见结束原因后等待结束标记的块间上限; 不设置时始终按 readChunkTimeout 等
    std::optional<std::chrono::milliseconds>      finishGraceTimeout;
    std::optional<bool>                           sslVerify;
    size_t                                        maxConcurrentConnections = 5;
    std::shared_ptr<neograph::graph::CancelToken> cancelToken;
    std::string                                   model;
    std::string                                   logTag;
};

/// 流式读取的结果与进度。
struct LlmSseStreamOutcome {
    StreamProgress progress;
    /// 是否解析到业务结束标记 (由解析回调返回 true)
    bool doneReceived = false;
    /// 是否因已见结束原因而在连接出错时按完成处理
    bool salvagedOnError = false;
};

struct SseStreamRunner {
    /// 读取 SSE 流并处理连接层错误。
    ///
    /// - `parseBuffer(buffer, finalFlush, progress)`: 解析当前完整行缓冲，返回是否
    ///   收到业务结束标记；流结束后会再以 `finalFlush = true` 调用一次
    /// - `failureSuffix(progress)`: 生成错误文本末尾的诊断后缀
    template<typename ParseFn, typename SuffixFn>
    static asio::awaitable<LlmSseStreamOutcome> run(
        LlmSseStreamRequest req,
        ParseFn             parseBuffer,
        SuffixFn            failureSuffix
    ) {
        LlmSseStreamOutcome outcome;
        std::string         lineBuffer;
        const std::string   model = req.model;
        const auto          readChunkTimeout = req.readChunkTimeout;
        const auto          finishGraceTimeout = req.finishGraceTimeout;
        StreamOutputWatchdog outputWatchdog{
            .limit = req.outputIdleTimeout,
            .model = model,
        };
        const auto sendTimeout = llmSendTimeout(req.body.size());

        auto parse = [&](bool finalFlush) -> bool {
            return parseBuffer(lineBuffer, finalFlush, outcome.progress);
        };

        co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                co_await utilxx::HttpClient::requestSseAsync(
                    "POST",
                    req.url,
                    std::move(req.body),
                    "application/json",
                    req.headers,
                    utilxx::HttpClient::RequestConfig{
                        .connectTimeout   = req.connectTimeout,
                        .sendTimeout      = sendTimeout,
                        .readChunkTimeout = readChunkTimeout,
                        .sslVerify        = req.sslVerify,
                        .keepAlive        = true,
                        .maxConcurrentConnections = req.maxConcurrentConnections,
                        .readChunkTimeoutPerRead
                        = [&outcome, &outputWatchdog, readChunkTimeout, finishGraceTimeout]()
                            -> std::optional<std::chrono::milliseconds> {
                            const auto base
                                = (finishGraceTimeout && outcome.progress.finishSeen)
                                      ? *finishGraceTimeout
                                      : readChunkTimeout;
                            return outputWatchdog.nextReadTimeout(outcome.progress, base);
                        },
                    },
                    [&](std::string_view chunk) -> bool {
                        outcome.progress.noteChunk(chunk.size());
                        lineBuffer += chunk;
                        if (parse(false)) {
                            outcome.doneReceived = true;
                            return true;
                        }
                        return false;
                    }
                );
                XX_LOGT("{} [HttpClient::requestSseAsync] DONE", req.logTag);
                co_return true;
            },
            [&](std::string errinfo) -> asio::awaitable<bool> {
                XX_LOGT("{} [HttpClient::requestSseAsync] Exception: {}", req.logTag, errinfo);
                // 用户取消优先于收尾: 取消后不得把本次生成当作完整结果继续执行
                if (req.cancelToken) {
                    req.cancelToken->throw_if_cancelled("llm stream");
                }
                if (outcome.doneReceived) {
                    XX_LOGW(
                        "LLM stream transport error after end marker, ignored | model={} err={}",
                        model,
                        errinfo
                    );
                    co_return false;
                }
                if (finishGraceTimeout && outcome.progress.finishSeen) {
                    outcome.salvagedOnError = true;
                    if (outputWatchdog.tripped(outcome.progress)) {
                        XX_LOGW(
                            "LLM stream produced no output for {} ms after finish_reason={}; "
                            "accepted | model={} recv={}B events={}",
                            outcome.progress.idleSinceOutput().count(),
                            outcome.progress.finishReason,
                            outputWatchdog.model,
                            outcome.progress.bytes,
                            outcome.progress.events
                        );
                        co_return false;
                    }
                    XX_LOGW(
                        "LLM stream ended without end marker after finish_reason={}; accepted | "
                        "model={} err={}{}",
                        outcome.progress.finishReason,
                        model,
                        errinfo,
                        failureSuffix(outcome.progress)
                    );
                    co_return false;
                }
                // 上游业务错误 (HTTP 状态码 + error body) 不加诊断后缀, 保留原文
                const bool apiError = errinfo.find("API error (HTTP ") != std::string::npos;
                if (!apiError && outputWatchdog.tripped(outcome.progress)) {
                    const auto idle  = outcome.progress.idleSinceOutput();
                    const auto limit = outputWatchdog.limit;
                    XX_LOGW(
                        "LLM stream idle timeout: no output for {} ms (limit {} ms) | model={} "
                        "recv={}B events={}",
                        idle.count(),
                        limit.count(),
                        outputWatchdog.model,
                        outcome.progress.bytes,
                        outcome.progress.events
                    );
                    throw std::runtime_error(fmt::format(
                        "LLM stream idle timeout: no output for {} ms (limit {} ms) | model={}{}",
                        idle.count(),
                        limit.count(),
                        outputWatchdog.model,
                        failureSuffix(outcome.progress)
                    ));
                }
                throw std::runtime_error(
                    apiError ? errinfo : errinfo + failureSuffix(outcome.progress)
                );
            },
            /*onRethrow=*/nullptr,
            /*cancelToken=*/req.cancelToken
        );

        if (!lineBuffer.empty() && parse(true)) {
            outcome.doneReceived = true;
        }
        co_return outcome;
    }
};

} // namespace protocol
} // namespace agentxx
