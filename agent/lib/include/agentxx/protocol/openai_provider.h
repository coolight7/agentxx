#pragma once

#include "agentxx/agent/config.h"
#include "agentxx/protocol/provider_common.h"
#include "asio/awaitable.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx/http_client.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <charconv>
#include <chrono>
#include <map>
#include <memory>
#include <neograph/api.h>
#include <neograph/provider.h>
#include <string>
#include <vector>

namespace agentxx {
namespace protocol {

/// OpenAI 协议 Provider
/// API 文档
/// - Chat Completions 文档 https://vercel.com/docs/ai-gateway/sdks-and-apis/openai-chat-completions
/// - Responses 文档 https://vercel.com/docs/ai-gateway/sdks-and-apis/responses
///
/// 支持两种 API 形态 (由 type 控制):
///   - Chat Completions API  (`POST /chat/completions`, 默认)
///   - Responses API       (`POST /responses`, 即 Codex 使用的 API)
///
/// 兼容性增强:
///   - baseUrl 自动去除末尾 '/'，避免拼接出 `//chat/completions` 双斜杠
///   - apiPath 可自定义端点路径 (适配 DeepSeek/Moonshot/Ollama/Azure 等兼容服务)
///   - 发送 params.max_tokens (支持 max_completion_tokens 字段切换)
///   - finish_reason → stop_reason 转换
///   - tool_calls 缺失 id 时自动补齐 call_N (流式/非流式一致)
///   - 非 2xx 响应自动解析 error.message / error.code 提升报错可读性
///   - extraHeaders 支持自定义 HTTP 请求头
///   - 接受任意 2xx 状态码 (部分网关返回 201/202)
///   - 畸形响应容错: 非法 JSON / 缺失 choices / 非标准字段类型
///     (数字 tool_call id、字符串 usage、字符串 index 等) 不抛异常, 给出可读错误
///   - Responses API: status="failed" / response.incomplete / 顶层 error 对象处理
class OpenAIProvider : public neograph::Provider {
public:

    /// ChatMessage.extra 中保存 Responses API reasoning 原始项的键 (如 encrypted_content / id 等)
    ///
    /// - 只保存回传所需的最小字段: `{type, encrypted_content, id}` (加密内容或网关的
    ///   引用 id); 条目里的明文思考 (content 的 reasoning_text) 不在这里重复保存 ——
    ///   它同时是 message.reasoning_content, 回传时由后者补回 (见 [buildResponsesBody])
    static constexpr const char* kResponsesReasoningItemsKey = "responses_reasoning_items";
    /// ChatMessage.extra 中保存思考 token 数量的键
    static constexpr const char* kReasoningTokensKey = "reasoning_tokens";

    static std::unique_ptr<OpenAIProvider> create(const agentxx::agent::ModelConfig& config);

    static std::shared_ptr<neograph::Provider>
        create_shared(const agentxx::agent::ModelConfig& config);

    ~OpenAIProvider() override = default;

    std::string get_name() const override;

    asio::awaitable<neograph::ChatCompletion> invoke(
        const neograph::CompletionParams& params,
        neograph::StreamCallback          on_chunk = nullptr
    ) override;

    asio::awaitable<neograph::ChatCompletion> invoke_format_data(
        const neograph::CompletionParams&  params,
        neograph::FormatDataStreamCallback on_chunk = nullptr
    ) override;

    /// 从 content 文本中提取嵌入的 tool call（LLM 未正确使用 tool_calls API 时的回退）
    /// - 支持 ```json 代码块和行内 JSON 两种格式
    /// - 兼容 llama.cpp 等本地模型的 XML 风格输出:
    ///   <tool_call><function=name>args</function></tool_call> (含缺失参数/未闭合标签场景)
    /// - 匹配模式: {"name":"...","arguments":...} 或 {"function":{"name":"...","arguments":...}}
    /// - 成功提取后从 content 中移除匹配的文本
    static void extractToolCalls(std::string& content, std::vector<neograph::ToolCall>& toolCalls);

    /// 处理 Chat Completions API 的 SSE 缓冲区 (public 以便单测)
    /// - finalFlush: 连接关闭时对末尾未以 "\n" 结尾的最后一行也解析
    /// - progress: 非空时累加解析进度 (事件数 / 结束原因), 供超时诊断与收尾判定
    /// - 返回本次调用是否处理到了 "data: [DONE]" 结束标记 (用于检测流截断)
    static bool processSseBuffer(
        std::string&                       buf,
        neograph::ChatCompletion&          completion,
        std::string&                       fullContent,
        std::string&                       fullThinking,
        std::map<int, neograph::ToolCall>& tcMap,
        neograph::FormatDataStreamCallback on_chunk,
        bool                               finalFlush = false,
        StreamProgress*                    progress   = nullptr
    );

    /// 解析 Chat Completions API 单行 SSE, 返回该行是否为 "data: [DONE]" 结束标记
    static bool processSseLine(
        std::string_view                   line_in,
        neograph::ChatCompletion&          completion,
        std::string&                       fullContent,
        std::string&                       fullThinking,
        std::map<int, neograph::ToolCall>& tcMap,
        neograph::FormatDataStreamCallback on_chunk,
        StreamProgress*                    progress = nullptr
    );

    /// 处理 Responses API 的 SSE 缓冲区 (public 以便单测)
    /// - 与 processSseBuffer 相同语义; errOut 非空时记录 API 错误事件 (response.failed/error)
    /// - progress: 非空时累加解析进度 (事件数), 供超时诊断
    /// - 返回是否处理到了结束标记 (response.completed 或 [DONE])
    static bool processResponsesSseBuffer(
        std::string&                       buf,
        neograph::ChatCompletion&          completion,
        std::string&                       fullContent,
        std::string&                       fullThinking,
        std::map<int, neograph::ToolCall>& tcMap,
        neograph::FormatDataStreamCallback on_chunk,
        bool                               finalFlush = false,
        std::string*                       errOut     = nullptr,
        StreamProgress*                    progress   = nullptr
    );

    /// 解析 Responses API 单行 SSE
    /// - 返回该行是否为结束标记 (response.completed / [DONE])
    /// - errOut 非空时记录 API 错误事件 (response.failed/error)
    static bool processResponsesSseLine(
        std::string_view                   line_in,
        neograph::ChatCompletion&          completion,
        std::string&                       fullContent,
        std::string&                       fullThinking,
        std::map<int, neograph::ToolCall>& tcMap,
        neograph::FormatDataStreamCallback on_chunk,
        std::string*                       errOut   = nullptr,
        StreamProgress*                    progress = nullptr
    );

    /// tool_calls 缺失 id 时补齐 call_N (与流式路径行为一致)
    static void fillMissingToolCallIds(neograph::ChatCompletion& completion);

    /// 从 content 中提取 <think>...</think> 标签到 thinking (public 以便单测)
    static void extractThinkTags(std::string& content, std::string& thinking);

private:

    inline static constexpr std::string_view kDefaultBaseUrl{"https://api.openai.com"};
    inline static constexpr std::string_view kDefaultApiPath{"/chat/completions"};
    inline static constexpr std::string_view kDefaultResponsesPath{"/responses"};

    explicit OpenAIProvider(agentxx::agent::ModelConfig config);

    /// 拼接请求 URL: baseUrl (去尾 '/') + apiPath (默认按 API 形态选择)
    std::string apiUrl() const;

    /// 填充通用请求头: Authorization + extraHeaders
    void applyHeaders(utilxx::HeaderMap& headers) const;

    /// 填充完整请求头: Authorization + extraHeaders + 会话 Header (X-Session-Id,
    /// X-Opencode-Session)
    void applyHeaders(utilxx::HeaderMap& headers, const neograph::CompletionParams& params) const;

    /// 规范化 finish_reason → stop_reason
    static std::string mapStopReason(std::string_view finishReason);

    /// 从错误响应 body 中提取 error.message / error.code, 失败时返回原 body
    static std::string extractApiError(const std::string& body);

    utilxx_base::Json buildBody(const neograph::CompletionParams& params) const;

    /// 与 `buildBody(params)` (+ 可选的 stream / stream_options 键) `.dump()` 逐字节一致
    /// 的文本版本
    ///
    /// - 目的: 请求体里 `messages` / `tools` 两个数组占绝大多数字节, 先用 DOM 装下来
    ///   再 dump, 会在每轮请求时同时留下"整段 DOM + 整段文本"两份 O(上下文) 的临时内存;
    ///   长上下文下这部分临时内存抬高了堆的峰值, 表现为会话越长常驻内存越高。
    ///   这里逐条消息追加文本, 临时内存降到单条消息量级, 且容量按实际内容一次性预留
    ///   (旧路径 `dump()` 按元素个数 `size()*8+16` 预留, 长数组会反复扩容并搬移)
    /// - 逐字节一致的依据: 消息/工具元素复用 [chatMessagesToOpenAIJson] /
    ///   [chatToolsToOpenAIJson] 的同一份转换逻辑, JSON 数组/对象就是按下标与键序拼接
    /// - 无法用追加表达的情形返回 false, 由调用方回退到 DOM 路径:
    ///   `extra_fields` 与已写入的键重名时, DOM 版本是"原地覆盖", 追加会写出重复键
    ///
    /// - `args`:
    ///     - [params] 补全参数
    ///     - [stream] 是否在末尾追加 `"stream":true,"stream_options":{"include_usage":true}`
    ///     - [out] 输出文本 (调用方负责保证生命周期覆盖本次请求)
    ///
    /// - `return` true 表示 out 可用; false 表示调用方应改走 [buildBody]
    bool buildBodyText(const neograph::CompletionParams& params, bool stream, std::string& out)
        const;

    utilxx_base::Json buildResponsesBody(const neograph::CompletionParams& params) const;

    asio::awaitable<neograph::ChatCompletion> completeAsync(const neograph::CompletionParams& params
    );

    asio::awaitable<neograph::ChatCompletion>
        completeAsyncResponses(const neograph::CompletionParams& params);

    asio::awaitable<neograph::ChatCompletion> doStream(
        const neograph::CompletionParams&  params,
        std::string                        bodyStr,
        neograph::FormatDataStreamCallback on_chunk
    );

    asio::awaitable<neograph::ChatCompletion> doStreamResponses(
        const neograph::CompletionParams&  params,
        const utilxx_base::Json&           body,
        neograph::FormatDataStreamCallback on_chunk
    );

private:

    agentxx::agent::ModelConfig config_;
};

} // namespace protocol
} // namespace agentxx
