#include "agentxx/protocol/openai_provider.h"
#include "agentxx/protocol/provider_common.h"
#include "agentxx/util/cancel_adapter.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "fmt/format.h"
#include "utilxx_base/json_view.h"
#include <chrono>
#include <set>

namespace agentxx {
namespace protocol {

std::unique_ptr<OpenAIProvider> OpenAIProvider::create(const agentxx::agent::ModelConfig& config) {
    return std::unique_ptr<OpenAIProvider>(new OpenAIProvider(config));
}

std::shared_ptr<neograph::Provider>
    OpenAIProvider::create_shared(const agentxx::agent::ModelConfig& config) {
    return std::shared_ptr<neograph::Provider>(new OpenAIProvider(config));
}

std::string OpenAIProvider::get_name() const {
    if (config_.type == "openai-responses") {
        return "openai-responses";
    }
    return "openai";
}

asio::awaitable<neograph::ChatCompletion> OpenAIProvider::invoke(
    const neograph::CompletionParams& params,
    neograph::StreamCallback          on_chunk
) {
    if (!on_chunk) {
        co_return co_await invoke_format_data(params, nullptr);
    }
    co_return co_await invoke_format_data(
        params,
        [on_chunk](const neograph::ChatStreamChunk& chunk) {
            switch (chunk.type) {
                case neograph::ChatStreamChunk::TYPE_CONTENT:
                    on_chunk(chunk.data);
                    break;
                case neograph::ChatStreamChunk::TYPE_THINKING:
                    break;
            }
        }
    );
}

asio::awaitable<neograph::ChatCompletion> OpenAIProvider::invoke_format_data(
    const neograph::CompletionParams&  params,
    neograph::FormatDataStreamCallback on_chunk
) {
    XX_LOGT("OpenAIProvider::invoke_format_data START");
    if (config_.isOpenaiResponseApi()) {
        if (on_chunk) {
            auto body      = buildResponsesBody(params);
            body["stream"] = true;
            co_return co_await doStreamResponses(params, body, on_chunk);
        }
        co_return co_await completeAsyncResponses(params);
    }

    if (on_chunk) {
        // 请求体直接构造为文本 (逐条追加消息, 不先装整段 DOM); 无法表达时回退 DOM 路径
        std::string bodyStr;
        if (!buildBodyText(params, /*stream=*/true, bodyStr)) {
            auto body              = buildBody(params);
            body["stream"]         = true;
            body["stream_options"] = {
                {"include_usage", true}
            };
            bodyStr = body.dump();
        }
        co_return co_await doStream(params, std::move(bodyStr), on_chunk);
    }
    co_return co_await completeAsync(params);
}

OpenAIProvider::OpenAIProvider(agentxx::agent::ModelConfig config) :
    config_(std::move(config)) {
    if (config_.baseUrl.empty()) {
        config_.baseUrl = kDefaultBaseUrl;
    }
    // 去除 baseUrl 末尾 '/', 避免拼接出 "//chat/completions" 双斜杠
    while (!config_.baseUrl.empty() && config_.baseUrl.back() == '/') {
        config_.baseUrl.pop_back();
    }
}

std::string OpenAIProvider::apiUrl() const {
    std::string path = config_.apiPath;
    if (path.empty()) {
        path = config_.isOpenaiResponseApi() ? kDefaultResponsesPath : kDefaultApiPath;
    }
    // 确保以 '/' 开头
    if (path.empty() || path.front() != '/') {
        path = fmt::format("/{}", path);
    }
    return fmt::format("{}{}", config_.baseUrl, path);
}

void OpenAIProvider::applyHeaders(utilxx::HeaderMap& headers) const {
    // apiKey 为空时不发送 Authorization (部分本地服务/网关对空 Bearer 报错)
    if (!config_.apiKey.empty()) {
        headers.set("Authorization", fmt::format("Bearer {}", config_.apiKey));
    }
    // 自定义请求头 (可覆盖 Authorization, 适配网关/自定义鉴权)
    for (const auto& [k, v] : config_.extraHeaders) {
        headers.set(k, v);
    }
}

void OpenAIProvider::applyHeaders(
    utilxx::HeaderMap&                headers,
    const neograph::CompletionParams& params
) const {
    applyHeaders(headers);
    applySessionHeaders(headers, params);
}

/// 安全提取 Responses API 事件的 output_index: 缺失/非数字时返回 0
/// (j.value("output_index", 0) 在字段为字符串等类型时会抛异常)
[[maybe_unused]] static int safeOutputIndex(const utilxx_base::Json& j) {
    if (j.contains("output_index") && j["output_index"].is_number_integer()) {
        return j["output_index"].get<int>();
    }
    return 0;
}

/// 从 JSON 对象中安全提取字符串字段: 字符串直接返回, 数字/对象等转为 dump,
/// 缺失/null 返回空 (json::value(key, "") 在类型不匹配时会抛异常)
static std::string jsonStrField(const utilxx_base::Json& obj, const char* key) {
    if (obj.is_object() && obj.contains(key)) {
        const auto& v = obj[key];
        if (v.is_string()) {
            return v.get<std::string>();
        }
        if (!v.is_null()) {
            return v.dump();
        }
    }
    return {};
}

/// 从 JSON 对象中安全提取整数字段: 兼容数字与字符串数字 (个别网关把 token 数
/// 序列化为字符串), 缺失/无法解析时返回 def
static int jsonIntField(const utilxx_base::Json& obj, const char* key, int def = 0) {
    if (obj.is_object() && obj.contains(key)) {
        const auto& v = obj[key];
        if (v.is_number_integer()) {
            return v.get<int>();
        }
        if (v.is_number()) {
            return static_cast<int>(v.get<double>());
        }
        if (v.is_string()) {
            std::string s   = v.get<std::string>();
            int         out = def;
            auto [ptr, ec]  = std::from_chars(s.data(), s.data() + s.size(), out);
            if (ec == std::errc{}) {
                return out;
            }
        }
    }
    return def;
}

/// 缓存用量 (命中缓存的读取量 / 写入量), 单位 token
///
/// 单独成一个结构而不是直接写进 `usage`: 上游回报缓存 token 的字段名不统一, 而写缓存的量
/// 在 `neograph::ChatCompletion::Usage` 里没有对应字段 (见 provider_common.h 的
/// [agentxx::protocol::UsageDetail])。
struct CachedUsage {
    int readTokens  = 0;
    int writeTokens = 0;
};

/// usage 里可能出现缓存用量的嵌套对象名
/// - `prompt_tokens_details`: OpenAI Chat Completions 与多数兼容网关
/// - `input_tokens_details`: OpenAI Responses API
static constexpr const char* const kUsageDetailsKeys[]
    = {"prompt_tokens_details", "input_tokens_details"};

/// 从 usage 对象中提取缓存用量 (兼容各家字段名)
///
/// 各上游用的字段名不一致, 同一个网关还可能同时给出多组 (其中一组恒为 0, 例如
/// commandcode 网关的 `prompt_tokens_details` 里 `cached_tokens` 与
/// `cache_read_input_tokens` 并存), 因此**全部候选取最大值**, 不取第一个出现的字段:
/// - 读取 (命中缓存): `prompt_tokens_details.cached_tokens` (OpenAI 与主流网关)、
///   `prompt_tokens_details.cache_read_input_tokens` (Anthropic 形态经网关转发)、
///   `input_tokens_details.cached_tokens` (Responses API)、
///   `prompt_cache_hit_tokens` (DeepSeek 官方), 以及顶层 `cached_tokens` /
///   `cache_read_input_tokens`
/// - 写入: `prompt_tokens_details.cache_creation_input_tokens` /
///   `.cache_write_tokens` (Anthropic 形态), 以及顶层同名两个字段
///
/// 只取"缓存用了多少", **不调整** `prompt_tokens`: OpenAI 形态的 `prompt_tokens` 已包含
/// 命中缓存的部分 (DeepSeek 的 `prompt_cache_hit_tokens` 是它的子集), 相加会重复计数。
static CachedUsage parseCachedUsage(const utilxx_base::Json& u) {
    CachedUsage out;
    if (!u.is_object()) {
        return out;
    }
    auto takeMax = [](int& dst, int v) {
        if (v > dst) {
            dst = v;
        }
    };
    for (const char* detailsKey : kUsageDetailsKeys) {
        if (!u.contains(detailsKey)) {
            continue;
        }
        const auto& details = u[detailsKey];
        if (!details.is_object()) {
            continue;
        }
        takeMax(out.readTokens, jsonIntField(details, "cached_tokens"));
        takeMax(out.readTokens, jsonIntField(details, "cache_read_input_tokens"));
        takeMax(out.writeTokens, jsonIntField(details, "cache_creation_input_tokens"));
        takeMax(out.writeTokens, jsonIntField(details, "cache_write_tokens"));
    }
    takeMax(out.readTokens, jsonIntField(u, "prompt_cache_hit_tokens"));
    takeMax(out.readTokens, jsonIntField(u, "cached_tokens"));
    takeMax(out.readTokens, jsonIntField(u, "cache_read_input_tokens"));
    takeMax(out.writeTokens, jsonIntField(u, "cache_creation_input_tokens"));
    takeMax(out.writeTokens, jsonIntField(u, "cache_write_tokens"));
    return out;
}

/// 把缓存用量写进补全结果
///
/// - 命中缓存的读取量写 `usage.cached_prompt_tokens`, 与 Anthropic 路径同一个字段
/// - 写入量只在补充用量通道里传 (Usage 里没有对应字段); 两者都为 0 时不写,
///   省去热路径上一次 JSON 对象分配
static void applyCachedUsage(neograph::ChatCompletion& completion, const CachedUsage& cached) {
    completion.usage.cached_prompt_tokens = cached.readTokens;
    if (cached.readTokens > 0 || cached.writeTokens > 0) {
        agentxx::protocol::setUsageDetail(
            completion,
            agentxx::protocol::UsageDetail{cached.readTokens, cached.writeTokens}
        );
    }
}

/// 从 usage 对象中提取 token 统计 (兼容 Chat Completions 与 Responses API 及各类网关字段)
/// - 官方字段: input_tokens / output_tokens / total_tokens (Responses API) 或 prompt_tokens /
/// completion_tokens (Chat Completions)
/// - 推理 token: output_tokens_details / completion_tokens_details / candidates_tokens_details
/// 等中的 reasoning_tokens
static void parseUsage(const utilxx_base::Json& u, neograph::ChatCompletion& completion) {
    if (!u.is_object()) {
        return;
    }
    completion.usage.prompt_tokens = jsonIntField(
        u,
        "input_tokens",
        jsonIntField(u, "prompt_tokens", jsonIntField(u, "prompt_token_count"))
    );
    completion.usage.completion_tokens = jsonIntField(
        u,
        "output_tokens",
        jsonIntField(u, "completion_tokens", jsonIntField(u, "candidates_token_count"))
    );
    completion.usage.total_tokens = jsonIntField(
        u,
        "total_tokens",
        jsonIntField(
            u,
            "total_token_count",
            completion.usage.prompt_tokens + completion.usage.completion_tokens
        )
    );

    auto extractReasoningTokens = [](const utilxx_base::Json& details) -> int {
        if (!details.is_object()) {
            return 0;
        }
        int tokens = jsonIntField(details, "reasoning_tokens");
        if (tokens == 0) {
            tokens = jsonIntField(details, "reasoningTokens");
        }
        if (tokens == 0) {
            tokens = jsonIntField(details, "reasoning_token_count");
        }
        return tokens;
    };

    if (u.contains("output_tokens_details")) {
        completion.usage.reasoning_tokens = extractReasoningTokens(u["output_tokens_details"]);
    } else if (u.contains("completion_tokens_details")) {
        completion.usage.reasoning_tokens = extractReasoningTokens(u["completion_tokens_details"]);
    } else if (u.contains("candidates_tokens_details")) {
        completion.usage.reasoning_tokens = extractReasoningTokens(u["candidates_tokens_details"]);
    } else if (u.contains("output_token_details")) {
        completion.usage.reasoning_tokens = extractReasoningTokens(u["output_token_details"]);
    }

    if (completion.usage.reasoning_tokens == 0) {
        completion.usage.reasoning_tokens = jsonIntField(
            u,
            "reasoning_tokens",
            jsonIntField(u, "reasoning_token_count", jsonIntField(u, "reasoningTokens"))
        );
    }

    if (completion.usage.reasoning_tokens > 0) {
        completion.message.extra[OpenAIProvider::kReasoningTokensKey]
            = completion.usage.reasoning_tokens;
    }

    // 缓存用量: 各网关字段名不同 (见 [parseCachedUsage]), 这里统一折算
    applyCachedUsage(completion, parseCachedUsage(u));
}

/// JsonView 零拷贝辅助 (SSE 高频路径: 先 View 命中再按需物化)
/// - View 仅做只读路由/标量提取; 需要 dump/复用时经 to_json() 物化
/// - 数字 id 等非字符串标量经 viewToString() 规范化 (与 jsonStrField dump 语义一致:
///   字符串原样, 数字按 JSON 字面量, bool true/false, null/缺失为空)
///
/// **宽容解析约定** (含下方 jsonStrField/viewStrField 等取字段辅助函数):
/// - 字段缺失/类型不符/take 失败一律按"未提供"降级 (返回默认值), 不抛异常也不
///   逐个记日志 —— 这些函数处于 SSE 每个 chunk / 每个字段的热路径上, 逐次输出
///   日志会产生大量噪声并显著增加开销;
/// - 因此"上游网关改了字段名/结构"不会在这里报错, 而是表现为该字段静默失效。
///   这类兼容性问题只能在响应级观察: 完全无输出 (无正文/无工具调用) 会由
///   provider 判为生成失败并向调用方报错/重试。需要逐字段定位时, 用
///   `g_da_sim_requests` 式的请求/响应抓取或代理抓包比对字段名, 不要靠日志。
static std::string viewToString(const utilxx_base::JsonView& v) {
    if (!v.valid() || v.is_null()) {
        return {};
    }
    if (v.is_string()) {
        try {
            return std::string(v.get_string_view());
        } catch (...) {
            return {};
        }
    }
    if (v.is_bool()) {
        try {
            return v.get_bool() ? "true" : "false";
        } catch (...) {
            return {};
        }
    }
    if (v.is_number()) {
        try {
            return v.to_json().dump();
        } catch (...) {
            return {};
        }
    }
    if (v.is_array() || v.is_object()) {
        try {
            return v.to_json().dump();
        } catch (...) {
            return {};
        }
    }
    return {};
}

/// View 版字符串字段提取 (与 jsonStrField 同语义, 零拷贝路由)
static std::string viewStrField(const utilxx_base::JsonView& obj, std::string_view key) {
    if (!obj.is_object()) {
        return {};
    }
    return viewToString(obj[key]);
}

/// View 版 output_index 提取 (与 safeOutputIndex 同语义: 仅整数有效)
/// - 注意: 原 safeOutputIndex 仅接受 is_number_integer (int/uint, 不含 double),
///   此处同样不接受 double, 保持严格一致 (浮点 output_index 视为缺失→0)
static int viewOutputIndex(const utilxx_base::JsonView& j) {
    if (!j.is_object()) {
        return 0;
    }
    auto v = j["output_index"];
    if (!v.valid()) {
        return 0;
    }
    try {
        if (v.is_int64()) {
            return static_cast<int>(v.get_int64());
        }
        if (v.is_uint64()) {
            return static_cast<int>(v.get_uint64());
        }
    } catch (...) {
    }
    return 0;
}

/// View 版整数字段提取 (与 jsonIntField 同语义: 数字 + 字符串数字宽容)
static int viewIntField(const utilxx_base::JsonView& obj, std::string_view key, int def = 0) {
    if (!obj.is_object()) {
        return def;
    }
    auto v = obj[key];
    if (!v.valid() || v.is_null()) {
        return def;
    }
    try {
        if (v.is_int64()) {
            return static_cast<int>(v.get_int64());
        }
        if (v.is_uint64()) {
            return static_cast<int>(v.get_uint64());
        }
        if (v.is_double()) {
            return static_cast<int>(v.get_double());
        }
        if (v.is_string()) {
            std::string_view sv  = v.get_string_view();
            int              out = def;
            auto [ptr, ec]       = std::from_chars(sv.data(), sv.data() + sv.size(), out);
            if (ec == std::errc{}) {
                return out;
            }
            return def;
        }
    } catch (...) {
    }
    return def;
}

/// View 版缓存用量提取 (与 [parseCachedUsage] 同语义, 高频 SSE 路径零拷贝路由)
static CachedUsage parseCachedUsageView(const utilxx_base::JsonView& u) {
    CachedUsage out;
    if (!u.is_object()) {
        return out;
    }
    auto takeMax = [](int& dst, int v) {
        if (v > dst) {
            dst = v;
        }
    };
    for (const char* detailsKey : kUsageDetailsKeys) {
        if (!u.contains(detailsKey)) {
            continue;
        }
        auto details = u[detailsKey];
        if (!details.valid() || !details.is_object()) {
            continue;
        }
        takeMax(out.readTokens, viewIntField(details, "cached_tokens", 0));
        takeMax(out.readTokens, viewIntField(details, "cache_read_input_tokens", 0));
        takeMax(out.writeTokens, viewIntField(details, "cache_creation_input_tokens", 0));
        takeMax(out.writeTokens, viewIntField(details, "cache_write_tokens", 0));
    }
    takeMax(out.readTokens, viewIntField(u, "prompt_cache_hit_tokens", 0));
    takeMax(out.readTokens, viewIntField(u, "cached_tokens", 0));
    takeMax(out.readTokens, viewIntField(u, "cache_read_input_tokens", 0));
    takeMax(out.writeTokens, viewIntField(u, "cache_creation_input_tokens", 0));
    takeMax(out.writeTokens, viewIntField(u, "cache_write_tokens", 0));
    return out;
}

/// View 版 usage 提取 (与 parseUsage 同语义, 高频 SSE 路径零拷贝路由)
/// - 细节分支与原实现一致: 仅 `contains(key)` 命中且为对象时取值,
///   非对象 (如字符串) 视为未命中而尝试下一分支 (与原 contains() 检查一致,
///   避免 operator[] 越界默认语义差异)
static void parseUsageView(const utilxx_base::JsonView& u, neograph::ChatCompletion& completion) {
    if (!u.is_object()) {
        return;
    }
    auto intField = [&](std::string_view key, int def) {
        return viewIntField(u, key, def);
    };
    completion.usage.prompt_tokens
        = intField("input_tokens", intField("prompt_tokens", intField("prompt_token_count", 0)));
    completion.usage.completion_tokens = intField(
        "output_tokens",
        intField("completion_tokens", intField("candidates_token_count", 0))
    );
    completion.usage.total_tokens = intField(
        "total_tokens",
        intField(
            "total_token_count",
            completion.usage.prompt_tokens + completion.usage.completion_tokens
        )
    );
    auto reasoningFrom = [&](const utilxx_base::JsonView& details) {
        if (!details.is_object()) {
            return 0;
        }
        int tokens = viewIntField(details, "reasoning_tokens", 0);
        if (tokens == 0) {
            tokens = viewIntField(details, "reasoningTokens", 0);
        }
        if (tokens == 0) {
            tokens = viewIntField(details, "reasoning_token_count", 0);
        }
        return tokens;
    };
    auto details = u["output_tokens_details"];
    if (u.contains("output_tokens_details") && details.valid() && details.is_object()) {
        completion.usage.reasoning_tokens = reasoningFrom(details);
    } else if ((u.contains("completion_tokens_details")
                && ((details = u["completion_tokens_details"]),
                    details.valid() && details.is_object()))) {
        completion.usage.reasoning_tokens = reasoningFrom(details);
    } else if ((u.contains("candidates_tokens_details")
                && ((details = u["candidates_tokens_details"]),
                    details.valid() && details.is_object()))) {
        completion.usage.reasoning_tokens = reasoningFrom(details);
    } else if ((u.contains("output_token_details")
                && ((details = u["output_token_details"]), details.valid() && details.is_object())
               )) {
        completion.usage.reasoning_tokens = reasoningFrom(details);
    }
    if (completion.usage.reasoning_tokens == 0) {
        completion.usage.reasoning_tokens = viewIntField(
            u,
            "reasoning_tokens",
            viewIntField(u, "reasoning_token_count", viewIntField(u, "reasoningTokens", 0))
        );
    }
    if (completion.usage.reasoning_tokens > 0) {
        completion.message.extra[OpenAIProvider::kReasoningTokensKey]
            = completion.usage.reasoning_tokens;
    }

    // 缓存用量: 各网关字段名不同 (见 [parseCachedUsage])
    applyCachedUsage(completion, parseCachedUsageView(u));
}

/// 新模型 (o1/o3/o4/gpt-5 等) 只接受 max_completion_tokens 字段, 旧模型使用 max_tokens
static bool modelUsesMaxCompletionTokens(std::string_view model) {
    if (model.find("gpt-5") != std::string_view::npos) {
        return true;
    }
    // o1-preview / o3-mini / o4-mini 等以 o1/o3/o4 开头的推理模型
    return model.starts_with("o1") || model.starts_with("o3") || model.starts_with("o4");
}

std::string OpenAIProvider::mapStopReason(std::string_view finishReason) {
    if (finishReason == "stop") {
        return "end_turn";
    }
    if (finishReason == "length") {
        return "max_tokens";
    }
    if (finishReason == "tool_calls" || finishReason == "function_call") {
        return "tool_use";
    }
    if (finishReason == "content_filter") {
        return "content_filter";
    }
    if (finishReason == "refusal") {
        return "refusal";
    }
    return "unknown";
}

std::string OpenAIProvider::extractApiError(const std::string& body) {
    // 解析/提取失败 (非法 JSON、字段类型异常) 时回退返回原 body
    return agentxx::util::catchError<std::string>(
        [&body]() -> std::string {
            auto j = utilxx_base::Json::parse(body);
            if (j.is_object() && j.contains("error")) {
                auto e = j["error"];
                if (e.is_object()) {
                    std::string msg = e.value("message", std::string{});
                    if (e.contains("code") && !e["code"].is_null()) {
                        std::string code = e["code"].is_string() ? e["code"].get<std::string>()
                                                                 : e["code"].dump();
                        if (!code.empty()) {
                            msg += fmt::format(" (code: {})", code);
                        }
                    }
                    if (!msg.empty()) {
                        return msg;
                    }
                } else if (e.is_string()) {
                    return e.get<std::string>();
                }
            }
            // 部分网关使用顶层 {"message": "..."} (无 error 包裹)
            if (j.is_object() && j.contains("message") && j["message"].is_string()) {
                auto msg = j["message"].get<std::string>();
                if (!msg.empty()) {
                    return msg;
                }
            }
            return body;
        },
        [&body](std::string) {
            return body;
        }
    );
}

namespace {

/// 本协议的空响应判定 (加密思考内容键固定)
/// - 加密思考内容 (Responses API reasoning items) 存于 message.extra
///   [kResponsesReasoningItemsKey], gemini 等网关可能返回 summary/content 均空、
///   仅 enc 的响应, 不视为空; 捕获侧保证 item 的 encrypted_content 非空,
///   数组非空即存在有效内容
/// - 判定实现与 Anthropic 等协议共用, 见 [isEmptyResponse]
bool isEmptyResponse(const neograph::ChatCompletion& completion) {
    return agentxx::protocol::isEmptyResponse(
        completion,
        OpenAIProvider::kResponsesReasoningItemsKey
    );
}

/// reasoning item 是否已带明文思考 (content 里至少一个非空 reasoning_text)
///
/// - 回传历史思考前用它判断要不要用 `message.reasoning_content` 补 content:
///   思考模式的上游 (deepseek 等) 要求回传 reasoning_text, 缺了返回
///   HTTP 400 "The `reasoning_text` in the thinking mode must be passed back to the API"
bool reasoningItemHasText(const utilxx_base::Json& item) {
    if (!item.contains("content") || !item["content"].is_array()) {
        return false;
    }
    for (const auto& part : item["content"]) {
        if (part.is_object() && part.value("type", std::string{}) == "reasoning_text"
            && !part.value("text", std::string{}).empty()) {
            return true;
        }
    }
    return false;
}

/// 拼接 reasoning item 的明文思考内容: `[{"type":"reasoning_text","text":...}]`
utilxx_base::Json reasoningTextContent(const std::string& text) {
    return utilxx_base::Json::array({
        {{"type", "reasoning_text"}, {"text", text}}
    });
}

} // namespace

void OpenAIProvider::fillMissingToolCallIds(neograph::ChatCompletion& completion) {
    // 缺失 id 用时间戳+随机数写回, 天然唯一, 无需与已有 id 比较
    size_t index = 0;
    for (auto& tc : completion.message.tool_calls) {
        if (tc.id.empty()) {
            tc.id = makeUniqueToolCallId(++index);
        }
    }
}

namespace {

/// 估算 Chat Completions 请求体文本长度, 用于一次性预留容量
/// - 只服务预留: 估算偏大只是多占一点地址空间, 偏小就会触发扩容搬移
///   (旧路径 `dump()` 按元素个数预留 `size()*8+16`, 长消息数组会反复扩容)
/// - 图片/音频/视频 URL 是 data URL 时也会整段出现在请求体里, 按原长计入
size_t estimateBodyTextBytes(const neograph::CompletionParams& params) {
    size_t total = 512; // 固定键与标量
    for (const auto& msg : params.messages) {
        total += msg.content.size() + msg.reasoning_content.size() + 160;
        for (const auto& tc : msg.tool_calls) {
            total += tc.id.size() + tc.name.size() + tc.arguments.size() + 96;
        }
        for (const auto& url : msg.image_urls) {
            total += url.size() + 96;
        }
        for (const auto& url : msg.audio_urls) {
            // data URL 会被拆成 data + format 两个字段, 总量略小于原长
            total += url.size() + 128;
        }
        for (const auto& url : msg.video_urls) {
            total += url.size() + 96;
        }
    }
    for (const auto& tool : params.tools) {
        total += tool.name.size() + tool.description.size() + 4096; // 含 parameters schema
    }
    return total;
}

} // namespace

bool OpenAIProvider::buildBodyText(
    const neograph::CompletionParams& params,
    bool                              stream,
    std::string&                      out
) const {
    // 已写入的键 (与 buildBody 里 body.contains(key) 判定同义)
    std::set<std::string, std::less<>> keys;

    out.clear();
    out.reserve(estimateBodyTextBytes(params));

    const std::string& model = params.model.empty() ? config_.modelName : params.model;

    out += "{\"model\":";
    out += utilxx_base::Json(model).dump();
    keys.emplace("model");

    out += ",\"messages\":";
    agentxx::protocol::appendOpenAIMessagesJson(out, params.messages, config_.sendThinking);
    keys.emplace("messages");

    if (!params.tools.empty()) {
        out += ",\"tools\":";
        agentxx::protocol::appendOpenAIToolsJson(out, params.tools);
        out += ",\"tool_choice\":\"auto\"";
        keys.emplace("tools");
        keys.emplace("tool_choice");
    }

    // 发送输出 token 上限
    // - 新模型 (o1/o3/o4/gpt-5 等) 只接受 max_completion_tokens 字段, 按模型名自动切换
    if (params.max_tokens > 0) {
        const bool useCompletionTokens = modelUsesMaxCompletionTokens(model);
        out += useCompletionTokens ? ",\"max_completion_tokens\":" : ",\"max_tokens\":";
        out += std::to_string(params.max_tokens);
        keys.emplace(useCompletionTokens ? "max_completion_tokens" : "max_tokens");
    }

    if (config_.extraConfig.is_object()) {
        for (const auto& [key, val] : config_.extraConfig.items()) {
            if (keys.contains(key)) {
                continue;
            }
            // 避免同时出现互斥的输出 token 上限字段
            if ((key == "max_tokens" || key == "max_output_tokens" || key == "max_completion_tokens"
                )
                && (keys.contains("max_output_tokens") || keys.contains("max_completion_tokens")
                    || keys.contains("max_tokens"))) {
                continue;
            }
            out += ",";
            out += utilxx_base::Json(key).dump();
            out += ":";
            out += val.dump();
            keys.emplace(key);
        }
    }

    if (!params.extra_fields.empty()) {
        for (const auto& [key, val] : params.extra_fields.items()) {
            if (isInternalExtraField(key)) {
                continue;
            }
            // 与已有键重名时 DOM 版本是原地覆盖 (键序不变), 追加写法无法表达 → 回退
            if (keys.contains(key)) {
                return false;
            }
            out += ",";
            out += utilxx_base::Json(key).dump();
            out += ":";
            out += agentxx::util::fromNeographJson(val).dump();
            keys.emplace(key);
        }
    }

    if (stream) {
        // 与旧实现一致: stream / stream_options 在 buildBody 之后追加到末尾
        if (keys.contains("stream") || keys.contains("stream_options")) {
            return false;
        }
        out += ",\"stream\":true,\"stream_options\":{\"include_usage\":true}";
    }

    out += "}";
    return true;
}

utilxx_base::Json OpenAIProvider::buildBody(const neograph::CompletionParams& params) const {
    utilxx_base::Json body;
    body["model"] = params.model.empty() ? config_.modelName : params.model;
    // 直接由 typed 上下文构造 messages / tools: 省掉
    // "typed -> neograph json -> utilxx Json" 的一次整段 DOM 拷贝
    // (加密思考内容与明文思考的取舍也在这里一次完成, 不再构造后逐条删键)
    body["messages"]
        = agentxx::protocol::chatMessagesToOpenAIJson(params.messages, config_.sendThinking);

    if (!params.tools.empty()) {
        body["tools"]       = agentxx::protocol::chatToolsToOpenAIJson(params.tools);
        body["tool_choice"] = "auto";
    }

    // 发送输出 token 上限
    // - 新模型 (o1/o3/o4/gpt-5 等) 只接受 max_completion_tokens 字段, 按模型名自动切换
    if (params.max_tokens > 0) {
        const std::string& model = params.model.empty() ? config_.modelName : params.model;
        if (modelUsesMaxCompletionTokens(model)) {
            body["max_completion_tokens"] = params.max_tokens;
        } else {
            body["max_tokens"] = params.max_tokens;
        }
    }

    if (config_.extraConfig.is_object()) {
        for (const auto& [key, val] : config_.extraConfig.items()) {
            if (body.contains(key)) {
                continue;
            }
            // 避免同时出现互斥的输出 token 上限字段
            if ((key == "max_tokens" || key == "max_output_tokens" || key == "max_completion_tokens"
                )
                && (body.contains("max_output_tokens") || body.contains("max_completion_tokens")
                    || body.contains("max_tokens"))) {
                continue;
            }
            body[key] = val;
        }
    }

    if (!params.extra_fields.empty()) {
        for (const auto& [key, val] : params.extra_fields.items()) {
            if (isInternalExtraField(key)) {
                continue;
            }
            body[key] = agentxx::util::fromNeographJson(val);
        }
    }

    return body;
}

utilxx_base::Json OpenAIProvider::buildResponsesBody(const neograph::CompletionParams& params
) const {
    utilxx_base::Json body;
    body["model"] = params.model.empty() ? config_.modelName : params.model;

    // Codex/Responses API 默认行为: 不写入磁盘
    // (reasoning 思考配置不再硬编码, 通过 extraConfig / params.extra_fields 的
    //  "reasoning" 字段控制: {"effort": "none|minimal|low|medium|high|xhigh",
    //   "summary": "detailed|auto|concise"})
    body["store"] = false;

    // 需要回传/展示思考内容时, 请求 reasoning 摘要:
    //   include 取官方值 "reasoning.summary_text" (流式事件
    //   response.reasoning_summary_text.delta / 非流式 output 的 reasoning_summary item);
    //   "reasoning.summary" 不是合法 include 值, 会导致 API 400
    // 部分提供商 (如 opencode-muse-spark / ConsoleGo 网关) 不支持该 include 变体
    // (unknown variant reasoning.summary_text, HTTP 400):
    //   - 可通过 config.requestReasoningSummary (yaml request_reasoning_summary) 关闭,
    //     此时既不请求摘要也不回传历史 reasoning summary 输入
    //   - 也可通过 extra_api_config 显式指定 include 数组覆盖 (优先于默认值)
    if (config_.sendThinking && config_.requestReasoningSummary
        && !config_.extraConfig.contains("include")) {
        body["include"] = utilxx_base::Json::array({"reasoning.summary_text"});
    }

    // system 消息 → instructions; 其余 → input 数组 (含 function_call / function_call_output)
    std::string instructions;
    auto        input = utilxx_base::Json::array();
    for (const auto& msg : params.messages) {
        if (msg.role == "system") {
            if (!instructions.empty()) {
                instructions += "\n";
            }
            instructions += msg.content;
            continue;
        }
        if (msg.role == "user") {
            utilxx_base::Json item;
            item["role"] = "user";
            if (!msg.image_urls.empty() || !msg.audio_urls.empty() || !msg.video_urls.empty()) {
                utilxx_base::Json parts = utilxx_base::Json::array();
                if (!msg.content.empty()) {
                    parts.push_back({
                        {"type", "input_text"},
                        {"text", msg.content }
                    });
                }
                for (const auto& url : msg.image_urls) {
                    // Responses API 的 input_image: image_url 为字符串 + 可选 detail
                    parts.push_back({
                        {"type",      "input_image"},
                        {"image_url", url          },
                        {"detail",    "auto"       }
                    });
                }
                // Responses API 的 input_audio 只接受 base64 data + format,
                // data URL 解析后转换; HTTP URL 以 url 扩展字段原样转发 (兼容网关)
                for (const auto& url : msg.audio_urls) {
                    if (auto parsed = neograph::parse_data_url(url)) {
                        parts.push_back({
                            {"type",        "input_audio"                                 },
                            {"input_audio",
                             {{"data", parsed->second},
                              {"format", neograph::media_format_from_mime(parsed->first)}}},
                        });
                    } else {
                        parts.push_back({
                            {"type",        "input_audio" },
                            {"input_audio", {{"url", url}}},
                        });
                    }
                }
                // Responses API 的 input_video: video_url 接受 HTTP URL 或 data URL,
                // format 由 data URL 的 media type 推导; HTTP URL 无 mime 信息时省略 format
                for (const auto& url : msg.video_urls) {
                    utilxx_base::Json video = utilxx_base::Json::object();
                    video["type"]           = "input_video";
                    video["video_url"]      = url;
                    if (auto parsed = neograph::parse_data_url(url)) {
                        video["format"] = neograph::media_format_from_mime(parsed->first);
                    }
                    parts.push_back(std::move(video));
                }
                item["content"] = std::move(parts);
            } else {
                item["content"] = msg.content;
            }
            input.push_back(std::move(item));
        } else if (msg.role == "assistant") {
            // 回传历史 thinking 内容 (仅 sendThinking 开启时):
            // - 优先回传保存的原始/加密 reasoning items (含 encrypted_content / id 等)
            // - 条目里没有明文思考时, 用 message.reasoning_content 补 reasoning_text:
            //   思考模式的上游 (deepseek 等) 要求回传 reasoning_text, 只回传
            //   encrypted_content / id 会返回
            //   HTTP 400 "The `reasoning_text` in the thinking mode must be passed back
            //   to the API"; 捕获条目时明文不重复保存, 就存在 reasoning_content 里
            //   (实测上游按"当前续写的最后一条条目"校验, 这里对每条都补齐, 不依赖该细节)
            // - 无捕获项时 (跨 provider 历史 / 旧会话数据), 用 reasoning_content
            //   重建一个 reasoning item; 重建同样发 reasoning_text 而不是 summary_text
            //   (只发摘要形式同样会被上述 400 拒绝)
            // 顺序: reasoning 在前, output_text 在中, function_call 在后
            if (config_.sendThinking) {
                if (msg.extra.contains(kResponsesReasoningItemsKey)
                    && msg.extra[kResponsesReasoningItemsKey].is_array()
                    && !msg.extra[kResponsesReasoningItemsKey].empty()) {
                    for (const auto& rItem :
                         agentxx::util::fromNeographJson(msg.extra)[kResponsesReasoningItemsKey]) {
                        utilxx_base::Json item = rItem;
                        // Responses API 官方 schema 中 reasoning item 的 summary 为必填字段;
                        // 部分网关 (如 opencode-muse-spark / ConsoleGo) 严格校验, 缺失时
                        // HTTP 400 "input[N] missing required field summary"。
                        // 捕获时仅保存 {type, encrypted_content, id}, 此处发送前规范化补
                        // 空数组 (对官方 API 无影响, 且兼容旧持久化会话数据)
                        if (!item.contains("summary")) {
                            item["summary"] = utilxx_base::Json::array();
                        }
                        // 补 reasoning_text (条目自带明文时保持条目原样:
                        // 部分网关只在条目里给明文, 消息里的 reasoning_content 可能是空的)
                        if (!reasoningItemHasText(item) && !msg.reasoning_content.empty()) {
                            item["content"] = reasoningTextContent(msg.reasoning_content);
                        }
                        input.push_back(std::move(item));
                    }
                } else if (config_.requestReasoningSummary && !msg.reasoning_content.empty()) {
                    input.push_back({
                        {"type",    "reasoning"                                },
                        {"content", reasoningTextContent(msg.reasoning_content)},
                        {"summary", utilxx_base::Json::array()                 },
                    });
                }
            }
            if (!msg.content.empty()) {
                utilxx_base::Json content = utilxx_base::Json::array();
                content.push_back({
                    {"type", "output_text"},
                    {"text", msg.content  }
                });
                utilxx_base::Json item;
                item["role"]    = "assistant";
                item["content"] = std::move(content);
                input.push_back(std::move(item));
            }
            for (const auto& tc : msg.tool_calls) {
                input.push_back({
                    {"type",      "function_call"},
                    {"call_id",   tc.id          },
                    {"name",      tc.name        },
                    {"arguments", tc.arguments   }
                });
            }
        } else if (msg.role == "tool") {
            input.push_back({
                {"type",    "function_call_output"},
                {"call_id", msg.tool_call_id      },
                {"output",  msg.content           }
            });
        }
    }
    body["input"] = std::move(input);
    if (!instructions.empty()) {
        body["instructions"] = instructions;
    }

    // Responses API 的 tool 定义: {type:"function", name, description, parameters}
    if (!params.tools.empty()) {
        utilxx_base::Json tools = utilxx_base::Json::array();
        for (const auto& tool : params.tools) {
            utilxx_base::Json t;
            t["type"]        = "function";
            t["name"]        = tool.name;
            t["description"] = tool.description;
            t["parameters"]  = agentxx::util::fromNeographJson(tool.parameters);
            tools.push_back(std::move(t));
        }
        body["tools"]       = std::move(tools);
        body["tool_choice"] = "auto";
    }

    if (params.max_tokens > 0) {
        body["max_output_tokens"] = params.max_tokens;
    }

    if (config_.extraConfig.is_object()) {
        for (const auto& [key, val] : config_.extraConfig.items()) {
            if (body.contains(key)) {
                continue;
            }
            body[key] = val;
        }
    }

    if (!params.extra_fields.empty()) {
        for (const auto& [key, val] : params.extra_fields.items()) {
            if (isInternalExtraField(key)) {
                continue;
            }
            body[key] = agentxx::util::fromNeographJson(val);
        }
    }

    return body;
}

asio::awaitable<neograph::ChatCompletion>
    OpenAIProvider::completeAsync(const neograph::CompletionParams& params) {
    // 原 agentxx::util 已拆分: 基础件在 utilxx_base, 重依赖工具在 utilxx
    using namespace utilxx_base;
    using namespace utilxx;

    std::string bodyStr;
    if (!buildBodyText(params, /*stream=*/false, bodyStr)) {
        auto bodyJson = buildBody(params);
        bodyStr       = bodyJson.dump();
    }

    HeaderMap headers;
    applyHeaders(headers, params);

    auto resp = co_await HttpClient::postAsync(
        apiUrl(),
        bodyStr,
        "application/json",
        headers,
        HttpClient::RequestConfig{
            .connectTimeout           = std::chrono::seconds{config_.connectTimeoutSeconds},
            .sendTimeout              = agentxx::protocol::llmSendTimeout(bodyStr.size()),
            .readChunkTimeout         = std::chrono::seconds{config_.readChunkTimeoutSeconds},
            .sslVerify                = config_.sslVerify,
            .keepAlive                = true,
            .maxConcurrentConnections = config_.maxConcurrentConnections,
            .cancelToken              = agentxx::util::adaptCancelToken(params.cancel_token),
        }
    );

    if (!resp.has_value()) {
        throw std::runtime_error(fmt::format("HTTP request failed: {}", resp.error()));
    }

    auto& r = resp.value();

    if (r.status == 429) {
        auto raw        = r.findHeader("retry-after");
        int  retryAfter = -1;
        if (!raw.empty()) {
            int seconds    = 0;
            auto [ptr, ec] = utilxx_base::parseNumberFromString(raw, seconds);
            if (ec == std::errc{} && seconds >= 0) {
                retryAfter = seconds;
            }
        }
        throw neograph::RateLimitError(fmt::format("API error (HTTP 429): {}", r.body), retryAfter);
    }

    // 部分网关返回 201/202 等其它 2xx 状态码也视为成功
    if (r.status / 100 != 2) {
        throw std::runtime_error(
            fmt::format("API error (HTTP {}): {}", r.status, extractApiError(r.body))
        );
    }

    // 网关可能在 200 响应中返回 HTML 错误页/截断的 JSON, 解析失败需给出可读错误
    auto respJson = agentxx::util::catchError<utilxx_base::Json>(
        [&r]() -> utilxx_base::Json {
            return utilxx_base::Json::parse(r.body);
        },
        [&r](std::string errInfo) -> utilxx_base::Json {
            throw std::runtime_error(fmt::format(
                "API error (HTTP {}): invalid JSON response ({}): {}",
                r.status,
                errInfo,
                std::string_view{r.body}.substr(0, 512)
            ));
        }
    );

    // 校验响应形状: 缺失 choices 时给出可读错误, 而不是让 .at() 抛出晦涩的 json 异常
    if (!respJson.is_object() || !respJson.contains("choices") || !respJson["choices"].is_array()
        || respJson["choices"].empty()) {
        throw std::runtime_error(fmt::format(
            "API error (HTTP {}): malformed response, missing choices: {}",
            r.status,
            extractApiError(r.body)
        ));
    }
    auto choice = respJson["choices"][0];
    if (!choice.is_object() || !choice.contains("message") || !choice["message"].is_object()) {
        throw std::runtime_error(fmt::format(
            "API error (HTTP {}): malformed response, missing message in choice[0]",
            r.status
        ));
    }

    neograph::ChatCompletion completion;
    completion.message = neograph::parse_response_message(agentxx::util::toNeographJson(choice));

    // finish_reason → stop_reason 转换 (部分网关返回非字符串类型, 仅接受字符串)
    if (choice.contains("finish_reason") && choice["finish_reason"].is_string()) {
        completion.stop_reason = mapStopReason(choice["finish_reason"].get<std::string>());
    }

    if (completion.message.reasoning_content.empty()) {
        extractThinkTags(completion.message.content, completion.message.reasoning_content);
    }

    if (completion.message.reasoning_content.empty()) {
        if (choice.contains("reasoning_content") && choice["reasoning_content"].is_string()) {
            completion.message.reasoning_content = choice["reasoning_content"].get<std::string>();
        } else if (choice.contains("thinking") && choice["thinking"].is_string()) {
            completion.message.reasoning_content = choice["thinking"].get<std::string>();
        }
    }

    if (respJson.contains("usage") && respJson["usage"].is_object()) {
        parseUsage(respJson["usage"], completion);
    }

    // 非流式 tool_calls 缺失 id 时同样补齐 call_N (与流式路径一致)
    fillMissingToolCallIds(completion);

    // 上游没给 finish_reason: 按有没有工具调用补上结束原因 (ChatCompletion 默认值是 "unknown")
    if (completion.stop_reason.empty() || completion.stop_reason == "unknown") {
        completion.stop_reason = completion.message.tool_calls.empty() ? "end_turn" : "tool_use";
    }

    // 空响应视为生成失败, 抛异常交由 modelcall 重试流程处理 (与流式路径行为一致)
    if (isEmptyResponse(completion)) {
        throw std::runtime_error(fmt::format(
            "LLM response is empty | model={} usage={}/{}/{}",
            params.model.empty() ? config_.modelName : params.model,
            completion.usage.prompt_tokens,
            completion.usage.completion_tokens,
            completion.usage.total_tokens
        ));
    }

    co_return completion;
}

asio::awaitable<neograph::ChatCompletion>
    OpenAIProvider::completeAsyncResponses(const neograph::CompletionParams& params) {
    // 原 agentxx::util 已拆分: 基础件在 utilxx_base, 重依赖工具在 utilxx
    using namespace utilxx_base;
    using namespace utilxx;

    auto bodyJson = buildResponsesBody(params);
    auto bodyStr  = bodyJson.dump();

    HeaderMap headers;
    applyHeaders(headers, params);

    auto resp = co_await HttpClient::postAsync(
        apiUrl(),
        bodyStr,
        "application/json",
        headers,
        HttpClient::RequestConfig{
            .connectTimeout           = std::chrono::seconds{config_.connectTimeoutSeconds},
            .sendTimeout              = agentxx::protocol::llmSendTimeout(bodyStr.size()),
            .readChunkTimeout         = std::chrono::seconds{config_.readChunkTimeoutSeconds},
            .sslVerify                = config_.sslVerify,
            .keepAlive                = true,
            .maxConcurrentConnections = config_.maxConcurrentConnections,
            .cancelToken              = agentxx::util::adaptCancelToken(params.cancel_token),
        }
    );

    if (!resp.has_value()) {
        throw std::runtime_error(fmt::format("HTTP request failed: {}", resp.error()));
    }

    auto& r = resp.value();

    if (r.status == 429) {
        auto raw        = r.findHeader("retry-after");
        int  retryAfter = -1;
        if (!raw.empty()) {
            int seconds    = 0;
            auto [ptr, ec] = utilxx_base::parseNumberFromString(raw, seconds);
            if (ec == std::errc{} && seconds >= 0) {
                retryAfter = seconds;
            }
        }
        throw neograph::RateLimitError(fmt::format("API error (HTTP 429): {}", r.body), retryAfter);
    }

    // 部分网关返回 201/202 等其它 2xx 状态码也视为成功
    if (r.status / 100 != 2) {
        throw std::runtime_error(
            fmt::format("API error (HTTP {}): {}", r.status, extractApiError(r.body))
        );
    }

    auto respJson = agentxx::util::catchError<utilxx_base::Json>(
        [&r]() -> utilxx_base::Json {
            return utilxx_base::Json::parse(r.body);
        },
        [&r](std::string errInfo) -> utilxx_base::Json {
            throw std::runtime_error(fmt::format(
                "API error (HTTP {}): invalid JSON response ({}): {}",
                r.status,
                errInfo,
                r.body.substr(0, 512)
            ));
        }
    );

    // Responses API 错误可能以 200 + status="failed"/顶层 error 对象的形式返回
    std::string respStatus;
    if (respJson.is_object()) {
        respStatus = jsonStrField(respJson, "status");
        if (respStatus == "failed"
            || (respJson.contains("error") && !respJson["error"].is_null())) {
            throw std::runtime_error(
                fmt::format("API error (HTTP {}): {}", r.status, extractApiError(r.body))
            );
        }
    }

    neograph::ChatCompletion completion;
    completion.message.role = "assistant";

    bool hasToolCall = false;
    if (respJson.contains("output") && respJson["output"].is_array()) {
        for (const auto& item : respJson["output"]) {
            if (!item.is_object()) {
                continue;
            }
            auto type = jsonStrField(item, "type");
            if (type == "message") {
                if (item.contains("content") && item["content"].is_array()) {
                    for (const auto& part : item["content"]) {
                        auto ptype = jsonStrField(part, "type");
                        if (ptype == "output_text") {
                            completion.message.content += jsonStrField(part, "text");
                        } else if (ptype == "refusal") {
                            // 模型拒绝回答: 将 refusal 文本上报, 避免静默丢失
                            completion.message.content += jsonStrField(part, "refusal");
                        }
                    }
                }
            } else if (type == "function_call") {
                hasToolCall = true;
                neograph::ToolCall tc;
                tc.id = jsonStrField(item, "call_id");
                if (tc.id.empty()) {
                    tc.id = jsonStrField(item, "id");
                }
                tc.name      = jsonStrField(item, "name");
                tc.arguments = jsonStrField(item, "arguments");
                completion.message.tool_calls.push_back(std::move(tc));
            } else if (type == "reasoning") {
                if (item.contains("encrypted_content") && item["encrypted_content"].is_string()) {
                    auto enc = item["encrypted_content"].get<std::string>();
                    if (!enc.empty()) {
                        utilxx_base::Json rItem = {
                            {"type",              "reasoning"},
                            {"encrypted_content", enc        }
                        };
                        if (item.contains("id") && item["id"].is_string()) {
                            rItem["id"] = item["id"].get<std::string>();
                        }
                        if (!completion.message.extra.contains(kResponsesReasoningItemsKey)) {
                            completion.message.extra[kResponsesReasoningItemsKey]
                                = neograph::json::array();
                        }
                        completion.message.extra[kResponsesReasoningItemsKey].push_back(
                            agentxx::util::toNeographJson(rItem)
                        );
                    }
                }
                if (item.contains("content") && item["content"].is_array()) {
                    for (const auto& part : item["content"]) {
                        if (jsonStrField(part, "type") == "reasoning_text") {
                            completion.message.reasoning_content += jsonStrField(part, "text");
                        }
                    }
                }
            } else if (type == "reasoning_summary") {
                // 摘要型推理: summary 数组元素 {type:"summary_text", text}
                if (item.contains("summary") && item["summary"].is_array()) {
                    for (const auto& part : item["summary"]) {
                        if (jsonStrField(part, "type") == "summary_text") {
                            completion.message.reasoning_content += jsonStrField(part, "text");
                        }
                    }
                }
            }
        }
    }

    // Responses API 的用量字段: input_tokens / output_tokens / total_tokens
    // (兼容部分网关沿用 Chat Completions 的 prompt_tokens/completion_tokens 命名)
    if (respJson.contains("usage") && respJson["usage"].is_object()) {
        parseUsage(respJson["usage"], completion);
    }

    fillMissingToolCallIds(completion);

    if (completion.message.reasoning_content.empty()) {
        extractThinkTags(completion.message.content, completion.message.reasoning_content);
    }

    if (respStatus == "incomplete") {
        // 输出达到 max_output_tokens 被截断: 与 finish_reason=length 一样按 max_tokens 上报
        completion.stop_reason = "max_tokens";
    } else {
        completion.stop_reason = hasToolCall ? "tool_use" : "end_turn";
    }

    // 空响应视为生成失败, 抛异常交由 modelcall 重试流程处理 (与流式路径行为一致)
    if (isEmptyResponse(completion)) {
        throw std::runtime_error(fmt::format(
            "LLM response is empty | model={} usage={}/{}/{}",
            params.model.empty() ? config_.modelName : params.model,
            completion.usage.prompt_tokens,
            completion.usage.completion_tokens,
            completion.usage.total_tokens
        ));
    }

    co_return completion;
}

asio::awaitable<neograph::ChatCompletion> OpenAIProvider::doStream(
    const neograph::CompletionParams&  params,
    std::string                        bodyStr,
    neograph::FormatDataStreamCallback on_chunk
) {
    XX_LOGT("OpenAIProvider::doStream START");
    // 原 agentxx::util 已拆分: 基础件在 utilxx_base, 重依赖工具在 utilxx
    using namespace utilxx_base;
    using namespace utilxx;

    HeaderMap headers;
    applyHeaders(headers, params);

    neograph::ChatCompletion completion;
    completion.message.role = "assistant";
    std::string                       fullContent;
    std::string                       fullThinking;
    std::map<int, neograph::ToolCall> tcMap;
    std::string                       lineBuffer;
    // 收包进度 (诊断用): 字节数 / 事件数 / 静默时长 / 是否已见结束原因
    agentxx::protocol::StreamProgress progress;
    // 是否收到 OpenAI SSE 结束标记 "data: [DONE]", 用于检测流截断
    bool doneReceived = false;
    // 连接层出错但已可按完整收尾 (避免与下面的收尾日志重复)
    bool salvagedOnError = false;
    // 读 body 的块间上限 (逐次取样): 已见结束原因后改用收尾宽限, 不再按完整间隔等
    const auto readChunkTimeout = std::chrono::seconds{config_.readChunkTimeoutSeconds};
    const auto finishGraceTimeout =
        agentxx::protocol::streamFinishGraceTimeout(readChunkTimeout);
    // "无有效输出"看门狗: 块间超时按"收到任意字节"重置, 上游只发保活心跳时永远不到期
    // (见 protocol/provider_common.h 的 StreamOutputWatchdog)
    agentxx::protocol::StreamOutputWatchdog outputWatchdog{
        .limit = std::chrono::seconds{config_.outputIdleTimeoutSeconds},
        .model = params.model.empty() ? config_.modelName : params.model,
    };
    // 发送期限按 body 大小推导 (移动进 HTTP 层之前取, 移动后 size 为 0)
    const auto sendTimeout = agentxx::protocol::llmSendTimeout(bodyStr.size());

    co_await agentxx::util::catchErrorAsync<bool>(
        [&]() -> asio::awaitable<bool> {
            co_await HttpClient::requestSseAsync(
                "POST",
                apiUrl(),
                std::move(bodyStr),
                "application/json",
                headers,
                HttpClient::RequestConfig{
                    .connectTimeout   = std::chrono::seconds{config_.connectTimeoutSeconds},
                    .sendTimeout      = sendTimeout,
                    .readChunkTimeout = readChunkTimeout,
                    .sslVerify        = config_.sslVerify,
                    .keepAlive        = true,
                    .maxConcurrentConnections = config_.maxConcurrentConnections,
                    .readChunkTimeoutPerRead
                    = [&progress, &outputWatchdog, readChunkTimeout, finishGraceTimeout]()
                        -> std::optional<std::chrono::milliseconds> {
                        return outputWatchdog.nextReadTimeout(
                            progress,
                            progress.finishSeen ? finishGraceTimeout : readChunkTimeout
                        );
                    },
                },
                // 返回 true 通知 http 层流已结束 (收到 [DONE]): 立即断开连接停止读取,
                // 避免对端 keep-alive 不关闭时白等 readChunkTimeout
                [&](std::string_view chunk) -> bool {
                    progress.noteChunk(chunk.size());
                    lineBuffer += chunk;
                    if (processSseBuffer(
                            lineBuffer,
                            completion,
                            fullContent,
                            fullThinking,
                            tcMap,
                            on_chunk,
                            /*finalFlush=*/false,
                            &progress
                        )) {
                        doneReceived = true;
                        return true;
                    }
                    return false;
                }
            );

            XX_LOGT("OpenAIProvider::doStream [HttpClient::requestSseAsync] DONE");
            co_return true;
        },
        [&](std::string errinfo) -> asio::awaitable<bool> {
            XX_LOGT(
                "OpenAIProvider::doStream [HttpClient::requestSseAsync] Exception: {}",
                errinfo
            );
            // 用户取消优先于收尾: 取消后不得再把本次生成当作完整结果继续执行
            if (params.cancel_token) {
                params.cancel_token->throw_if_cancelled("llm stream");
            }
            // 已收到结束标记或结束原因, 说明业务数据已生成完, 连接层在收尾阶段的错误
            // (如 ssl stream_truncated: 对端未发 close_notify 就关闭连接, 或对端不发
            // 结束标记但保持连接) 不应使请求失败, 也不应丢掉已完整的 tool_calls
            if (doneReceived) {
                XX_LOGW("LLM stream transport error after [DONE], ignored");
                co_return false;
            }
            if (progress.finishSeen) {
                salvagedOnError = true;
                if (outputWatchdog.tripped(progress)) {
                    // 只剩心跳的收尾阶段到点: 正文与工具参数都已完整, 直接按完成收尾
                    XX_LOGW(
                        "LLM stream produced no output for {} ms after finish_reason={}; "
                        "accepted | model={} recv={}B events={}",
                        progress.idleSinceOutput().count(),
                        progress.finishReason,
                        outputWatchdog.model,
                        progress.bytes,
                        progress.events
                    );
                    co_return false;
                }
                XX_LOGW(
                    "LLM stream ended without [DONE] after finish_reason={}; accepted | model={} "
                    "err={}{}",
                    progress.finishReason,
                    params.model.empty() ? config_.modelName : params.model,
                    errinfo,
                    agentxx::protocol::streamFailureSuffix(progress, tcMap)
                );
                co_return false;
            }
            // 上游业务错误 (HTTP 状态码 + error body) 不加诊断后缀, 保留原文
            const bool apiError = errinfo.find("API error (HTTP ") != std::string::npos;
            // 无有效输出上限: 上游一直在发保活/空事件, 本次生成没有可用结果。
            // 明确写出来 (而不是让日志里只出现一条 1 ms 的读超时), 便于事后定位
            if (!apiError && outputWatchdog.tripped(progress)) {
                const auto idle  = progress.idleSinceOutput();
                const auto limit = outputWatchdog.limit;
                XX_LOGW(
                    "LLM stream idle timeout: no output for {} ms (limit {} ms) | model={} "
                    "recv={}B events={}",
                    idle.count(),
                    limit.count(),
                    outputWatchdog.model,
                    progress.bytes,
                    progress.events
                );
                throw std::runtime_error(fmt::format(
                    "LLM stream idle timeout: no output for {} ms (limit {} ms) | model={}{}",
                    idle.count(),
                    limit.count(),
                    outputWatchdog.model,
                    agentxx::protocol::streamFailureSuffix(progress, tcMap)
                ));
            }
            throw std::runtime_error(
                apiError ? errinfo
                         : errinfo + agentxx::protocol::streamFailureSuffix(progress, tcMap)
            );
        },
        /*onRethrow=*/nullptr,
        /*cancelToken=*/params.cancel_token
    );

    if (!lineBuffer.empty()) {
        if (processSseBuffer(
                lineBuffer,
                completion,
                fullContent,
                fullThinking,
                tcMap,
                on_chunk,
                /*finalFlush=*/true,
                &progress
            )) {
            doneReceived = true;
        }
    }

    // 未收到 [DONE] 即视为流被截断: 长连接被中间代理/网关中断、或对端提前关闭
    // connection-close 定长的响应时, HTTP 层可能仍判定"完整", 必须在 SSE 协议层检测,
    // 否则会把截断的响应静默当作正常结果返回。
    // 例外: 已收到 finish_reason 说明模型已生成完 (只剩结束标记), 按完整收尾
    if (!doneReceived && progress.finishSeen && !salvagedOnError) {
        XX_LOGW(
            "LLM stream missing [DONE] after finish_reason={}; accepted | model={} content_chars={}{}",
            progress.finishReason,
            params.model.empty() ? config_.modelName : params.model,
            fullContent.size(),
            agentxx::protocol::streamFailureSuffix(progress, tcMap)
        );
    }
    if (!doneReceived && !progress.finishSeen) {
        XX_LOGT("OpenAIProvider::doStream throw exception: !doneReceived");
        throw std::runtime_error(fmt::format(
            "SSE stream truncated: missing [DONE] marker | model={} content_chars={}{}",
            params.model.empty() ? config_.modelName : params.model,
            fullContent.size(),
            agentxx::protocol::streamFailureSuffix(progress, tcMap)
        ));
    }

    if (fullThinking.empty()) {
        extractThinkTags(fullContent, fullThinking);
    }
    completion.message.content           = fullContent;
    completion.message.reasoning_content = fullThinking;
    // 补齐缺失的 tool_call id: 时间戳+随机数生成, 天然唯一, 无需与已有 id 比较
    size_t index = 0;
    for (auto& [idx, tc] : tcMap) {
        if (tc.id.empty()) {
            tc.id = makeUniqueToolCallId(++index);
        }
        completion.message.tool_calls.push_back(std::move(tc));
    }
    // 上游发了 [DONE] 却没带 finish_reason: 按有没有工具调用补上结束原因
    if (completion.stop_reason.empty() || completion.stop_reason == "unknown") {
        completion.stop_reason = completion.message.tool_calls.empty() ? "end_turn" : "tool_use";
    }

    // 流正常结束但无任何有效输出: 视为本次生成失败, 抛异常交由 modelcall
    // 重试流程处理 (UI 警告提示 + 自动重试), 避免空 assistant 消息静默结束本轮会话
    if (isEmptyResponse(completion)) {
        throw std::runtime_error(fmt::format(
            "LLM stream completed with empty response | model={} usage={}/{}/{}",
            params.model.empty() ? config_.modelName : params.model,
            completion.usage.prompt_tokens,
            completion.usage.completion_tokens,
            completion.usage.total_tokens
        ));
    }

    XX_LOGT("OpenAIProvider::doStream END");
    co_return completion;
}

asio::awaitable<neograph::ChatCompletion> OpenAIProvider::doStreamResponses(
    const neograph::CompletionParams&  params,
    const utilxx_base::Json&           body,
    neograph::FormatDataStreamCallback on_chunk
) {
    // 原 agentxx::util 已拆分: 基础件在 utilxx_base, 重依赖工具在 utilxx
    using namespace utilxx_base;
    using namespace utilxx;

    // 请求体拼接完成后直接移动进 HTTP 层 (用完即弃, 省一份整段拷贝)
    auto bodyStr = body.dump();

    HeaderMap headers;
    applyHeaders(headers, params);

    neograph::ChatCompletion completion;
    completion.message.role = "assistant";
    std::string                       fullContent;
    std::string                       fullThinking;
    std::map<int, neograph::ToolCall> tcMap;
    std::string                       lineBuffer;
    std::string                       apiError;
    // 收包进度 (诊断用): 字节数 / 事件数 / 静默时长
    agentxx::protocol::StreamProgress progress;
    // 是否收到 Responses API 结束事件 "response.completed", 用于检测流截断
    bool doneReceived = false;
    // 读 body 的块间上限与"无有效输出"看门狗 (同 doStream, 见 provider_common.h)
    const auto readChunkTimeout = std::chrono::seconds{config_.readChunkTimeoutSeconds};
    agentxx::protocol::StreamOutputWatchdog outputWatchdog{
        .limit = std::chrono::seconds{config_.outputIdleTimeoutSeconds},
        .model = params.model.empty() ? config_.modelName : params.model,
    };
    // 发送期限按 body 大小推导 (移动进 HTTP 层之前取, 移动后 size 为 0)
    const auto sendTimeout = agentxx::protocol::llmSendTimeout(bodyStr.size());

    co_await agentxx::util::catchErrorAsync<bool>(
        [&]() -> asio::awaitable<bool> {
            co_await HttpClient::requestSseAsync(
                "POST",
                apiUrl(),
                std::move(bodyStr),
                "application/json",
                headers,
                HttpClient::RequestConfig{
                    .connectTimeout   = std::chrono::seconds{config_.connectTimeoutSeconds},
                    .sendTimeout      = sendTimeout,
                    .readChunkTimeout = readChunkTimeout,
                    .sslVerify        = config_.sslVerify,
                    .keepAlive        = true,
                    .maxConcurrentConnections = config_.maxConcurrentConnections,
                    .readChunkTimeoutPerRead
                    = [&progress, &outputWatchdog, readChunkTimeout]()
                        -> std::optional<std::chrono::milliseconds> {
                        // Responses 事件里没有"只差结束标记"的收尾阶段, 只用块间超时做上界
                        return outputWatchdog.nextReadTimeout(progress, readChunkTimeout);
                    },
                },
                // 返回 true 通知 http 层流已结束 (收到 response.completed): 立即断开
                [&](std::string_view chunk) -> bool {
                    progress.noteChunk(chunk.size());
                    lineBuffer += chunk;
                    if (processResponsesSseBuffer(
                            lineBuffer,
                            completion,
                            fullContent,
                            fullThinking,
                            tcMap,
                            on_chunk,
                            /*finalFlush=*/false,
                            &apiError,
                            &progress
                        )) {
                        doneReceived = true;
                        return true;
                    }
                    return false;
                }
            );

            XX_LOGT("OpenAIProvider::doStreamResponses [HttpClient::requestSseAsync] DONE");
            co_return true;
        },
        [&](std::string errinfo) -> asio::awaitable<bool> {
            XX_LOGT(
                "OpenAIProvider::doStreamResponses [HttpClient::requestSseAsync] Exception: {}",
                errinfo
            );
            // 用户取消优先于收尾
            if (params.cancel_token) {
                params.cancel_token->throw_if_cancelled("llm stream");
            }
            // 已收到 response.completed 说明业务数据已全部送达, 连接层在收尾阶段的错误
            // (如 ssl stream_truncated) 不应使请求失败
            if (doneReceived) {
                XX_LOGW("LLM stream transport error after response.completed, ignored");
                co_return false;
            }
            // 上游业务错误 (HTTP 状态码 + error body) 不加诊断后缀, 保留原文
            const bool apiErrorLogged = errinfo.find("API error (HTTP ") != std::string::npos;
            // 无有效输出上限 (同 doStream): 只剩保活/空事件, 本次生成没有可用结果
            if (!apiErrorLogged && outputWatchdog.tripped(progress)) {
                const auto idle  = progress.idleSinceOutput();
                const auto limit = outputWatchdog.limit;
                XX_LOGW(
                    "LLM stream idle timeout: no output for {} ms (limit {} ms) | model={} "
                    "recv={}B events={}",
                    idle.count(),
                    limit.count(),
                    outputWatchdog.model,
                    progress.bytes,
                    progress.events
                );
                throw std::runtime_error(fmt::format(
                    "LLM stream idle timeout: no output for {} ms (limit {} ms) | model={}{}",
                    idle.count(),
                    limit.count(),
                    outputWatchdog.model,
                    agentxx::protocol::streamFailureSuffix(progress, tcMap)
                ));
            }
            throw std::runtime_error(
                apiErrorLogged
                    ? errinfo
                    : errinfo + agentxx::protocol::streamFailureSuffix(progress, tcMap)
            );
        },
        /*onRethrow=*/nullptr,
        /*cancelToken=*/params.cancel_token
    );

    if (!lineBuffer.empty()) {
        if (processResponsesSseBuffer(
                lineBuffer,
                completion,
                fullContent,
                fullThinking,
                tcMap,
                on_chunk,
                /*finalFlush=*/true,
                &apiError,
                &progress
            )) {
            doneReceived = true;
        }
    }

    // 服务端通过 response.failed / error 事件上报错误
    if (!apiError.empty()) {
        throw std::runtime_error(fmt::format("Responses API stream error: {}", apiError));
    }

    if (!doneReceived) {
        throw std::runtime_error(fmt::format(
            "SSE stream truncated: missing response.completed | model={} content_chars={}{}",
            params.model.empty() ? config_.modelName : params.model,
            fullContent.size(),
            agentxx::protocol::streamFailureSuffix(progress, tcMap)
        ));
    }

    if (fullThinking.empty()) {
        extractThinkTags(fullContent, fullThinking);
    }
    completion.message.content           = fullContent;
    completion.message.reasoning_content = fullThinking;
    // 补齐缺失的 tool_call id: 时间戳+随机数生成, 天然唯一, 无需与已有 id 比较
    size_t index = 0;
    for (auto& [idx, tc] : tcMap) {
        if (tc.id.empty()) {
            tc.id = makeUniqueToolCallId(++index);
        }
        completion.message.tool_calls.push_back(std::move(tc));
    }
    // response.incomplete 已在解析事件时把 stop_reason 设为 max_tokens: 不覆盖它
    if (completion.stop_reason.empty() || completion.stop_reason == "unknown") {
        completion.stop_reason = tcMap.empty() ? "end_turn" : "tool_use";
    }

    // 流正常结束但无任何有效输出: 视为本次生成失败, 抛异常交由 modelcall
    // 重试流程处理 (UI 警告提示 + 自动重试), 避免空 assistant 消息静默结束本轮会话
    if (isEmptyResponse(completion)) {
        throw std::runtime_error(fmt::format(
            "LLM stream completed with empty response | model={} usage={}/{}/{}",
            params.model.empty() ? config_.modelName : params.model,
            completion.usage.prompt_tokens,
            completion.usage.completion_tokens,
            completion.usage.total_tokens
        ));
    }

    co_return completion;
}

bool OpenAIProvider::processSseBuffer(
    std::string&                       buf,
    neograph::ChatCompletion&          completion,
    std::string&                       fullContent,
    std::string&                       fullThinking,
    std::map<int, neograph::ToolCall>& tcMap,
    neograph::FormatDataStreamCallback on_chunk,
    bool                               finalFlush,
    StreamProgress*                    progress
) {
    bool done = false;
    // 扫过已处理的整行, 只在末尾搬移一次剩余的不完整行
    // (旧实现每解析一行就 erase(0, n) 搬移剩余缓冲, 长行/高事件密度时是纯浪费)
    size_t pos = 0;
    for (;;) {
        const size_t nl = buf.find('\n', pos);
        if (nl == std::string::npos) {
            break;
        }
        done |= processSseLine(
            std::string_view{buf}.substr(pos, nl - pos),
            completion,
            fullContent,
            fullThinking,
            tcMap,
            on_chunk,
            progress
        );
        pos = nl + 1;
    }
    if (finalFlush && pos < buf.size()) {
        // 连接 abrupt 关闭时, 最后一行可能没有 trailing "\n", 此处补解析
        done |= processSseLine(
            std::string_view{buf}.substr(pos),
            completion,
            fullContent,
            fullThinking,
            tcMap,
            on_chunk,
            progress
        );
        pos = buf.size();
    }
    if (pos > 0) {
        buf.erase(0, pos);
    }
    return done;
}

bool OpenAIProvider::processSseLine(
    std::string_view                   line_in,
    neograph::ChatCompletion&          completion,
    std::string&                       fullContent,
    std::string&                       fullThinking,
    std::map<int, neograph::ToolCall>& tcMap,
    neograph::FormatDataStreamCallback on_chunk,
    StreamProgress*                    progress
) {
    // 就地裁剪行与负载 (旧实现在这里各拷一份 std::string, 每个事件多两次堆分配)
    std::string_view line = line_in;
    if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }

    // SSE 规范: "data:" 后的单个前导空格可选
    if (line.size() < 5 || line.compare(0, 5, "data:") != 0) {
        return false;
    }
    std::string_view payload = line.substr(5);
    if (!payload.empty() && payload.front() == ' ') {
        payload.remove_prefix(1);
    }

    // 部分网关会在行尾附加空白, 容忍后再判断结束标记
    while (!payload.empty() && (payload.back() == ' ' || payload.back() == '\t')) {
        payload.remove_suffix(1);
    }
    if (payload == "[DONE]") {
        return true;
    }
    if (payload.empty()) {
        return false;
    }

    // 高频路径: JsonView 零拷贝路由 (§4.3) + 命中后按需物化
    // - 先经 View 做结构命中 (usage/choices/delta/tool_calls 均为只读导航, 无 DOM 堆分配)
    // - 仅 usage 统计与数字 id dump 需要物化 (parseUsageView 内部仍走 View; id 经 viewToString)
    // - 畸形 data 行 (非 JSON) 经 catchError 跳过, 与原 Json::parse 路径语义一致
    utilxx_base::JsonView jv;
    bool                  parsed = agentxx::util::catchError<bool>(
        [&]() -> bool {
            jv = utilxx_base::JsonView::parse(payload);
            return true;
        },
        [](std::string) -> bool {
            return false;
        }
    );
    if (!parsed || !jv.is_object()) {
        return false;
    }

    // 解析进度: 一条可解析的事件 (供超时诊断区分"没发过"与"发到一半停了")
    if (progress) {
        ++progress->events;
    }

    auto usage = jv["usage"];
    if (usage.valid() && usage.is_object()) {
        parseUsageView(usage, completion);
    }

    auto choices = jv["choices"];
    if (!choices.valid() || !choices.is_array() || choices.empty()) {
        return false;
    }
    auto choice0 = choices[0];
    // 畸形 chunk (choices[0] 非对象) 应跳过而不是中断整个流
    if (!choice0.valid() || !choice0.is_object()) {
        return false;
    }

    // 捕获 finish_reason → stop_reason (最后一个携带的 chunk 生效);
    // 部分网关返回非字符串 (null/数字), 仅接受字符串
    {
        auto frView = choice0["finish_reason"];
        if (frView.valid() && frView.is_string()) {
            std::string_view frSv;
            try {
                frSv = frView.get_string_view();
            } catch (...) {
                frSv = {};
            }
            if (!frSv.empty()) {
                completion.stop_reason = mapStopReason(frSv);
                // 记录结束原因原文: 后续可按"已生成完"收尾 (不再等结束标记)
                if (progress && !progress->finishSeen) {
                    progress->finishSeen = true;
                    progress->finishReason.assign(frSv);
                }
            }
        }
    }

    auto delta = choice0["delta"];
    if (!delta.valid() || !delta.is_object()) {
        return false;
    }

    auto emitThinking = [&](std::string token) {
        if (token.empty()) {
            return;
        }
        fullThinking += token;
        // 有效输出: 只有真的产出内容才算"有进展", 保活心跳不算
        // (见 protocol/provider_common.h 的 StreamOutputWatchdog)
        if (progress) {
            progress->noteOutput();
        }
        if (on_chunk) {
            on_chunk(neograph::ChatStreamChunk{neograph::ChatStreamChunk::TYPE_THINKING, token});
        }
    };

    // content 仅接受字符串 (个别网关发送数字/数组等非法类型时跳过)
    {
        auto contentView = delta["content"];
        if (contentView.valid() && contentView.is_string()) {
            std::string token;
            try {
                token = std::string(contentView.get_string_view());
            } catch (...) {
            }
            if (!token.empty()) {
                fullContent += token;
                if (progress) {
                    progress->noteOutput();
                }
                if (on_chunk) {
                    on_chunk(
                        neograph::ChatStreamChunk{neograph::ChatStreamChunk::TYPE_CONTENT, token}
                    );
                }
            }
        }
    }

    // reasoning_content / thinking / reasoning 三者取其一 (与原 if-else 链一致)
    {
        auto rc = delta["reasoning_content"];
        if (rc.valid() && rc.is_string()) {
            std::string token;
            try {
                token = std::string(rc.get_string_view());
            } catch (...) {
            }
            emitThinking(std::move(token));
        } else {
            auto th = delta["thinking"];
            if (th.valid() && th.is_string()) {
                std::string token;
                try {
                    token = std::string(th.get_string_view());
                } catch (...) {
                }
                emitThinking(std::move(token));
            } else {
                // Vercel AI Gateway / 部分网关使用 delta.reasoning 流式输出推理内容
                auto rs = delta["reasoning"];
                if (rs.valid() && rs.is_string()) {
                    std::string token;
                    try {
                        token = std::string(rs.get_string_view());
                    } catch (...) {
                    }
                    emitThinking(std::move(token));
                }
            }
        }
    }

    auto toolCalls = delta["tool_calls"];
    if (toolCalls.valid() && toolCalls.is_array()) {
        for (size_t ti = 0, tn = toolCalls.size(); ti < tn; ++ti) {
            auto tc = toolCalls[ti];
            if (!tc.valid() || !tc.is_object()) {
                continue;
            }
            // index 通常为数字, 个别网关发送字符串数字, 两者都兼容
            // (与原实现一致: 仅整数 is_number_integer + 字符串数字有效,
            //  浮点 index 视为缺失→0, 不做截断兼容)
            int idx = 0;
            {
                auto indexView = tc["index"];
                if (indexView.valid() && !indexView.is_null()) {
                    try {
                        if (indexView.is_int64()) {
                            idx = static_cast<int>(indexView.get_int64());
                        } else if (indexView.is_uint64()) {
                            idx = static_cast<int>(indexView.get_uint64());
                        } else if (indexView.is_string()) {
                            std::string_view idxSv = indexView.get_string_view();
                            int              out   = 0;
                            auto [ptr, ec]
                                = std::from_chars(idxSv.data(), idxSv.data() + idxSv.size(), out);
                            if (ec == std::errc{}) {
                                idx = out;
                            } else {
                                idx = 0;
                            }
                        }
                    } catch (...) {
                        idx = 0;
                    }
                }
            }
            // 本次分片是否该调用的首片 (下面 tcMap[idx] 访问会插入条目)
            const bool firstFragment = (tcMap.find(idx) == tcMap.end());
            {
                auto idView = tc["id"];
                if (idView.valid() && !idView.is_null()) {
                    // 部分提供商返回数字 id, 统一转为字符串 (与下游 tool_call_id 匹配)
                    // (命中后物化: viewToString 对数字走 dump, 语义与原 tc.dump() 一致)
                    tcMap[idx].id = viewToString(idView);
                }
            }
            auto fn = tc["function"];
            // 工具名到达前是否为空 (用于判定"本次分片才首次拿到工具名")
            const bool nameWasEmpty = tcMap[idx].name.empty();
            bool       hasFragment  = false;
            if (fn.valid() && fn.is_object()) {
                auto nameView = fn["name"];
                if (nameView.valid() && nameView.is_string()) {
                    try {
                        std::string piece{nameView.get_string_view()};
                        if (!piece.empty()) {
                            tcMap[idx].name += piece;
                            hasFragment      = true;
                        }
                    } catch (...) {
                    }
                }
                auto argsView = fn["arguments"];
                if (argsView.valid() && argsView.is_string()) {
                    try {
                        std::string piece{argsView.get_string_view()};
                        if (!piece.empty()) {
                            tcMap[idx].arguments += piece;
                            hasFragment            = true;
                        }
                    } catch (...) {
                    }
                }
            }
            // 有效输出: 工具名/参数分片也算在产出 (长参数生成期间没有正文与思考)
            if (hasFragment && progress) {
                progress->noteOutput();
            }
            // 工具调用开始 (见 protocol/provider_common.h): 首个分片即通知 UI
            // (此时参数必然不完整, 内容无法展示); 工具名可能晚于首片到达, 首次拿到
            // 名字时再补发一次, 使 UI 占位提示能带出工具名
            if (on_chunk && (firstFragment || (nameWasEmpty && !tcMap[idx].name.empty()))) {
                on_chunk(neograph::ChatStreamChunk{
                    chunk_type::kToolCallStart,
                    tcMap[idx].name,
                });
            }
        }
    }
    return false;
}

bool OpenAIProvider::processResponsesSseBuffer(
    std::string&                       buf,
    neograph::ChatCompletion&          completion,
    std::string&                       fullContent,
    std::string&                       fullThinking,
    std::map<int, neograph::ToolCall>& tcMap,
    neograph::FormatDataStreamCallback on_chunk,
    bool                               finalFlush,
    std::string*                       errOut,
    StreamProgress*                    progress
) {
    bool done = false;
    // 扫过已处理的整行, 只在末尾搬移一次剩余的不完整行 (同 [processSseBuffer])
    size_t pos = 0;
    for (;;) {
        const size_t nl = buf.find('\n', pos);
        if (nl == std::string::npos) {
            break;
        }
        done |= processResponsesSseLine(
            std::string_view{buf}.substr(pos, nl - pos),
            completion,
            fullContent,
            fullThinking,
            tcMap,
            on_chunk,
            errOut,
            progress
        );
        pos = nl + 1;
        // 收到错误事件后停止解析后续行
        if (errOut && !errOut->empty()) {
            break;
        }
    }
    if (finalFlush && pos < buf.size()) {
        done |= processResponsesSseLine(
            std::string_view{buf}.substr(pos),
            completion,
            fullContent,
            fullThinking,
            tcMap,
            on_chunk,
            errOut,
            progress
        );
        pos = buf.size();
    }
    if (pos > 0) {
        buf.erase(0, pos);
    }
    return done;
}

bool OpenAIProvider::processResponsesSseLine(
    std::string_view                   line_in,
    neograph::ChatCompletion&          completion,
    std::string&                       fullContent,
    std::string&                       fullThinking,
    std::map<int, neograph::ToolCall>& tcMap,
    neograph::FormatDataStreamCallback on_chunk,
    std::string*                       errOut,
    StreamProgress*                    progress
) {
    // 就地裁剪行与负载 (旧实现在这里各拷一份 std::string, 每个事件多两次堆分配)
    std::string_view line = line_in;
    if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }

    // 只关心 data: 行 (event: 行会被跳过)
    if (line.size() < 5 || line.compare(0, 5, "data:") != 0) {
        return false;
    }
    std::string_view payload = line.substr(5);
    if (!payload.empty() && payload.front() == ' ') {
        payload.remove_prefix(1);
    }
    while (!payload.empty() && (payload.back() == ' ' || payload.back() == '\t')) {
        payload.remove_suffix(1);
    }
    // 部分兼容服务仍使用 [DONE] 作为结束标记
    if (payload == "[DONE]") {
        return true;
    }
    if (payload.empty()) {
        return false;
    }

    // 高频路径: JsonView 零拷贝路由 (§4.3) + 命中后按需物化
    // - 先经 View 做类型路由 (type/delta/item 均为只读导航, 无 DOM 堆分配)
    // - 仅 usage 统计、错误载荷、reasoning item 需要物化 (parseUsageView / viewToString)
    // - 畸形 data 行经 catchError 跳过, 语义与原 Json::parse 路径一致
    utilxx_base::JsonView jv;
    bool                  parsed = agentxx::util::catchError<bool>(
        [&]() -> bool {
            jv = utilxx_base::JsonView::parse(payload);
            return true;
        },
        [](std::string) -> bool {
            return false;
        }
    );
    if (!parsed || !jv.is_object()) {
        return false;
    }

    // usage: 官方 Responses API 在结束事件中将 usage 嵌套在 response 对象内,
    // 部分网关在事件顶层直接携带 usage, 两者都兼容
    {
        auto usageTop = jv["usage"];
        if (usageTop.valid() && usageTop.is_object()) {
            parseUsageView(usageTop, completion);
        } else {
            auto resp = jv["response"];
            if (resp.valid() && resp.is_object()) {
                auto usageNested = resp["usage"];
                if (usageNested.valid() && usageNested.is_object()) {
                    parseUsageView(usageNested, completion);
                }
            }
        }
    }

    // 解析进度: 一条可解析的事件 (供超时诊断)
    if (progress) {
        ++progress->events;
    }

    std::string type = viewStrField(jv, "type");

    // 结束标记: response.completed; response.incomplete 表示输出被 max_output_tokens
    // 截断, 同样代表流正常结束 (内容已送达完毕), 视为结束避免误报 truncated
    if (type == "response.completed" || type == "response.incomplete") {
        if (type == "response.incomplete") {
            // 与 finish_reason=length 一样按 max_tokens 上报
            completion.stop_reason = "max_tokens";
        }
        return true;
    }

    // 错误事件 (与原 Json 路径语义一致):
    // - message 为字符串 → 直接取
    // - error 为对象 → 取 error.message (数字等非字符串经 dump 规范化,
    //   与原 jsonStrField 一致); 缺失/空 → 整包 dump
    // - error 缺失/null → 整包 dump
    // - error 为字符串 → 原实现走 else 整包 dump (非 error.message):
    //   此处保持一致, 取整包 dump 而非 error 字符串本身
    if (type == "response.failed" || type == "error") {
        if (errOut) {
            auto msgView = jv["message"];
            if (msgView.valid() && msgView.is_string()) {
                try {
                    *errOut = std::string(msgView.get_string_view());
                } catch (...) {
                    *errOut = viewToString(msgView);
                }
            } else {
                auto errView = jv["error"];
                if (errView.valid() && errView.is_object()) {
                    std::string msg = viewStrField(errView, "message");
                    if (!msg.empty()) {
                        *errOut = std::move(msg);
                    } else {
                        // error 对象无 message 字段时回退整包 dump (与原 j.dump() 一致)
                        try {
                            *errOut = jv.to_json().dump();
                        } catch (...) {
                            *errOut = payload;
                        }
                    }
                } else {
                    try {
                        *errOut = jv.to_json().dump();
                    } catch (...) {
                        *errOut = payload;
                    }
                }
            }
            if (errOut->empty()) {
                try {
                    *errOut = jv.to_json().dump();
                } catch (...) {
                    *errOut = payload;
                }
            }
        }
        return false;
    }

    auto emitContent = [&](std::string token) {
        if (token.empty()) {
            return;
        }
        fullContent += token;
        // 有效输出: 保活/空事件不算进展 (见 provider_common.h 的 StreamOutputWatchdog)
        if (progress) {
            progress->noteOutput();
        }
        if (on_chunk) {
            on_chunk(neograph::ChatStreamChunk{neograph::ChatStreamChunk::TYPE_CONTENT, token});
        }
    };
    auto emitThinking = [&](std::string token) {
        if (token.empty()) {
            return;
        }
        fullThinking += token;
        if (progress) {
            progress->noteOutput();
        }
        if (on_chunk) {
            on_chunk(neograph::ChatStreamChunk{neograph::ChatStreamChunk::TYPE_THINKING, token});
        }
    };
    auto viewString = [](const utilxx_base::JsonView& v) -> std::string {
        if (!v.valid() || !v.is_string()) {
            return {};
        }
        try {
            return std::string(v.get_string_view());
        } catch (...) {
            return {};
        }
    };

    // 可见文本增量
    if (type == "response.output_text.delta") {
        auto deltaView = jv["delta"];
        if (deltaView.valid() && deltaView.is_string()) {
            emitContent(viewString(deltaView));
        }
        return false;
    }

    // 推理文本增量 (reasoning_text 与 summary 都视为 thinking)
    if (type == "response.reasoning_text.delta"
        || type == "response.reasoning_summary_text.delta") {
        auto deltaView = jv["delta"];
        if (deltaView.valid() && deltaView.is_string()) {
            emitThinking(viewString(deltaView));
        }
        return false;
    }

    // output_item 项处理 (function_call / reasoning)
    if (type == "response.output_item.added" || type == "response.output_item.done") {
        auto item = jv["item"];
        if (item.valid() && item.is_object()) {
            std::string itype = viewStrField(item, "type");
            if (itype == "function_call") {
                int idx = viewOutputIndex(jv);
                // 本次事件是否该调用的首次出现 (下面 tcMap[idx] 访问会插入条目)
                const bool  firstFragment = (tcMap.find(idx) == tcMap.end());
                auto&       tc            = tcMap[idx];
                std::string id            = viewStrField(item, "call_id");
                if (id.empty()) {
                    id = viewStrField(item, "id");
                }
                tc.id   = std::move(id);
                tc.name = viewStrField(item, "name");
                // 工具调用开始 (见 protocol/provider_common.h): function_call 项
                // 声明即通知 UI (此时参数增量尚未到达, 内容不完整无法展示)
                if (firstFragment && on_chunk) {
                    on_chunk(neograph::ChatStreamChunk{
                        chunk_type::kToolCallStart,
                        tc.name,
                    });
                }
            } else if (itype == "reasoning") {
                // 捕获 encrypted_content (added/done 均尝试, 按 enc 值去重)
                auto encView = item["encrypted_content"];
                if (encView.valid() && encView.is_string()) {
                    std::string enc = viewString(encView);
                    if (!enc.empty()) {
                        utilxx_base::Json rItem = {
                            {"type",              "reasoning"},
                            {"encrypted_content", enc        }
                        };
                        auto idView = item["id"];
                        if (idView.valid() && idView.is_string()) {
                            rItem["id"] = viewString(idView);
                        }
                        if (!completion.message.extra.contains(kResponsesReasoningItemsKey)) {
                            completion.message.extra[kResponsesReasoningItemsKey]
                                = neograph::json::array();
                        }
                        bool exists = false;
                        for (const auto& existing :
                             completion.message.extra[kResponsesReasoningItemsKey]) {
                            if (existing.value("encrypted_content", "") == enc) {
                                exists = true;
                                break;
                            }
                        }
                        if (!exists) {
                            completion.message.extra[kResponsesReasoningItemsKey].push_back(
                                agentxx::util::toNeographJson(rItem)
                            );
                        }
                    }
                }
                // 加密思考内容信号 (空文本 TYPE_THINKING): 推迟到 done 时机发射,
                // 且仅当该项最终没有任何可见思考文本时才发 (语义与原 Json 路径一致)
                if (type == "response.output_item.done") {
                    bool hasVisibleText = false;
                    auto summaryView    = item["summary"];
                    if (summaryView.valid() && summaryView.is_array() && !summaryView.empty()) {
                        hasVisibleText = true;
                    }
                    if (!hasVisibleText) {
                        auto contentView = item["content"];
                        if (contentView.valid() && contentView.is_array()) {
                            for (size_t pi = 0, pn = contentView.size(); pi < pn; ++pi) {
                                auto part = contentView[pi];
                                if (!part.valid() || !part.is_object()) {
                                    continue;
                                }
                                if (viewStrField(part, "type") == "reasoning_text"
                                    && !viewStrField(part, "text").empty()) {
                                    hasVisibleText = true;
                                    break;
                                }
                            }
                        }
                    }
                    auto encView2 = item["encrypted_content"];
                    bool hasEnc
                        = encView2.valid() && encView2.is_string() && !viewString(encView2).empty();
                    if (!hasVisibleText
                        && (hasEnc
                            || (completion.message.extra.contains(kResponsesReasoningItemsKey)
                                && completion.message.extra[kResponsesReasoningItemsKey].is_array()
                                && !completion.message.extra[kResponsesReasoningItemsKey].empty())
                        )) {
                        if (on_chunk) {
                            on_chunk(neograph::ChatStreamChunk{
                                neograph::ChatStreamChunk::TYPE_THINKING,
                                ""
                            });
                        }
                    }
                }
            }
        }
        return false;
    }

    // function_call arguments 增量
    if (type == "response.function_call_arguments.delta") {
        int  idx       = viewOutputIndex(jv);
        auto deltaView = jv["delta"];
        if (deltaView.valid() && deltaView.is_string()) {
            std::string piece = viewString(deltaView);
            if (!piece.empty()) {
                tcMap[idx].arguments += piece;
                // 有效输出: 长参数生成期间没有正文与思考, 只有参数分片
                if (progress) {
                    progress->noteOutput();
                }
            }
        }
        return false;
    }

    // function_call arguments 完成: 携带完整快照, 直接覆盖 (兼容丢帧/乱序)
    if (type == "response.function_call_arguments.done") {
        int  idx      = viewOutputIndex(jv);
        auto argsView = jv["arguments"];
        if (argsView.valid() && argsView.is_string()) {
            tcMap[idx].arguments = viewString(argsView);
        }
        return false;
    }

    return false;
}

void OpenAIProvider::extractToolCalls(
    std::string&                     content,
    std::vector<neograph::ToolCall>& toolCalls
) {
    auto trim = [](std::string_view s) -> std::string {
        size_t start = 0;
        while (start < s.size()
               && (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r')) {
            ++start;
        }
        size_t end = s.size();
        while (end > start
               && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\n'
                   || s[end - 1] == '\r')) {
            --end;
        }
        return std::string{s.substr(start, end - start)};
    };

    /// 解析 XML 风格的 <function=name>args</function> tool call
    /// (llama.cpp 等本地模型常见输出, 参数缺失时按空对象 {} 处理, 保证下游 json::parse 可用)
    /// - 从 xmlStr 中提取所有 <function=...> 片段
    /// - xmlStr 需与原始文本长度一致的 lowercase 版本 (lower) 同步查找 (标签不区分大小写)
    auto tryExtractXml = [&](std::string_view xmlStr, std::string_view lower) -> bool {
        size_t from  = 0;
        bool   found = false;
        while (from < xmlStr.size()) {
            auto open = lower.find("<function=", from);
            if (open == std::string::npos) {
                break;
            }
            auto gt = xmlStr.find('>', open);
            if (gt == std::string::npos) {
                break;
            }
            std::string name = trim(xmlStr.substr(open + 10, gt - open - 10));
            if (name.empty()) {
                from = gt + 1;
                continue;
            }
            auto        closeTag = lower.find("</function>", gt + 1);
            size_t      bodyEnd  = closeTag == std::string::npos ? xmlStr.size() : closeTag;
            std::string body     = trim(xmlStr.substr(gt + 1, bodyEnd - gt - 1));

            neograph::ToolCall tc;
            tc.name = std::move(name);
            if (body.empty()) {
                // 模型只输出了函数名: 按空参数对象处理, 避免下游 json::parse 抛错
                tc.arguments = "{}";
            } else {
                auto j = agentxx::util::catchError<utilxx_base::Json>(
                    [&body] {
                        return utilxx_base::Json::parse(body);
                    },
                    [](std::string) {
                        return utilxx_base::Json{};
                    }
                );
                if (j.is_object()) {
                    tc.arguments = j.dump();
                } else if (j.is_string()) {
                    tc.arguments = j.get<std::string>();
                } else {
                    // 非 JSON 内容原样保留, 由下游解析报错回退处理
                    tc.arguments = std::move(body);
                }
            }
            tc.id = fmt::format("extr_{}", toolCalls.size());
            toolCalls.push_back(std::move(tc));
            found = true;
            from  = closeTag == std::string::npos ? xmlStr.size() : closeTag + 11;
        }
        return found;
    };

    auto tryExtract = [&](std::string_view jsonStr) -> bool {
        std::string trimmed = trim(jsonStr);
        if (trimmed.empty()) {
            return false;
        }
        auto j = agentxx::util::catchError<utilxx_base::Json>(
            [&trimmed] {
                return utilxx_base::Json::parse(trimmed);
            },
            [](std::string) {
                return utilxx_base::Json{};
            }
        );
        if (!j.is_object()) {
            return false;
        }

        neograph::ToolCall tc;
        bool               found = false;

        if (j.contains("name") && j["name"].is_string()) {
            utilxx_base::Json nameVal = j["name"];
            tc.name                   = nameVal.get<std::string>();
            if (j.contains("arguments")) {
                utilxx_base::Json argsVal = j["arguments"];
                if (argsVal.is_object()) {
                    tc.arguments = argsVal.dump();
                } else if (argsVal.is_string()) {
                    tc.arguments = argsVal.get<std::string>();
                }
                found = true;
            }
        }

        if (!found && j.contains("function") && j["function"].is_object()) {
            utilxx_base::Json fn = j["function"];
            if (fn.contains("name") && fn["name"].is_string()) {
                utilxx_base::Json nameVal = fn["name"];
                tc.name                   = nameVal.get<std::string>();
                if (fn.contains("arguments")) {
                    utilxx_base::Json argsVal = fn["arguments"];
                    if (argsVal.is_object()) {
                        tc.arguments = argsVal.dump();
                    } else if (argsVal.is_string()) {
                        tc.arguments = argsVal.get<std::string>();
                    }
                }
                found = true;
            }
        }

        if (found) {
            tc.id = fmt::format("extr_{}", toolCalls.size());
            toolCalls.push_back(std::move(tc));
            return true;
        }
        return false;
    };

    std::string cleaned;
    size_t      pos      = 0;
    int         numFound = 0;

    /// Phase 0: 提取 <tool_call>...</tool_call> 包裹的 tool call
    /// (llama.cpp 等本地模型常在 thinking/content 末尾输出该 XML 风格格式)
    {
        std::string lower = utilxx_base::toLower(content);
        size_t      p     = 0;
        while (p < content.size()) {
            auto open = lower.find("<tool_call", p);
            if (open == std::string::npos) {
                cleaned += content.substr(p);
                break;
            }
            auto gt = content.find('>', open);
            if (gt == std::string::npos) {
                cleaned += content.substr(p);
                break;
            }
            auto   close    = lower.find("</tool_call>", gt + 1);
            size_t blockEnd = close == std::string::npos ? content.size() : close;
            auto   block    = std::string_view(content).substr(gt + 1, blockEnd - gt - 1);
            bool   extracted
                = tryExtractXml(block, std::string_view(lower).substr(gt + 1, blockEnd - gt - 1));
            if (!extracted && !trim(block).empty()) {
                // <tool_call> 内直接是 JSON (未使用 <function=...> 包裹)
                extracted = tryExtract(block);
            }

            // 始终保留 block 之前的文本
            cleaned += content.substr(p, open - p);
            if (extracted) {
                ++numFound;
            } else {
                // 提取失败: 保留 block 原文 (含前后标签)
                cleaned += content.substr(open, blockEnd + 12 - open);
            }
            p = blockEnd == content.size() ? content.size() : blockEnd + 12;
        }
    }

    /// Phase 0.5: 未用 <tool_call> 包裹的裸 <function=...> 标签
    if (numFound == 0) {
        // Phase 0 未命中时 cleaned 可能为空, 直接以原文继续扫描
        if (cleaned.empty()) {
            cleaned = content;
        }
        std::string lower = utilxx_base::toLower(cleaned);
        std::string tmp;
        size_t      p = 0;
        while (p < cleaned.size()) {
            auto open = lower.find("<function=", p);
            if (open == std::string::npos) {
                tmp += cleaned.substr(p);
                break;
            }
            auto gt = cleaned.find('>', open);
            if (gt == std::string::npos) {
                tmp += cleaned.substr(p);
                break;
            }
            std::string name  = trim(std::string_view(cleaned).substr(open + 10, gt - open - 10));
            tmp              += cleaned.substr(p, open - p);
            if (name.empty()) {
                // 保留空名标签原文, 避免文本丢失
                tmp += cleaned.substr(open, gt + 1 - open);
                p    = gt + 1;
                continue;
            }
            auto   close   = lower.find("</function>", gt + 1);
            size_t bodyEnd = close == std::string::npos ? cleaned.size() : close;
            // 复用 tryExtractXml 解析: 拼成完整 <function=name>body</function> 片段
            std::string piece = fmt::format("{}</function>", cleaned.substr(open, bodyEnd - open));
            if (tryExtractXml(piece, utilxx_base::toLower(piece))) {
                ++numFound;
            } else {
                tmp += piece;
            }
            p = bodyEnd == cleaned.size() ? cleaned.size() : close + 11;
        }
        cleaned = std::move(tmp);
    }

    /// Phase 1/2 均基于原始 content 扫描: 若 XML 阶段已提取成功 (cleaned 已被改写),
    /// 再运行会重复累加文本, 直接收尾返回
    if (numFound > 0) {
        content = trim(cleaned);
        return;
    }

    /// 阶段 1: 从 ```json 代码块里提取
    while (pos < content.size()) {
        auto fenceStart = content.find("```json", pos);
        if (fenceStart == std::string::npos) {
            break;
        }

        auto fenceEnd = content.find("```", fenceStart + 7);
        if (fenceEnd == std::string::npos) {
            cleaned += content.substr(pos);
            pos      = content.size();
            break;
        }

        cleaned += content.substr(pos, fenceStart - pos);

        std::string jsonStr = content.substr(fenceStart + 7, fenceEnd - fenceStart - 7);
        if (tryExtract(jsonStr)) {
            ++numFound;
        } else if (!trim(jsonStr).empty()) {
            cleaned += fmt::format("```json\n{}\n```", jsonStr);
        }

        pos = fenceEnd + 3;
    }

    if (pos < content.size()) {
        cleaned += content.substr(pos);
    }

    /// 阶段 2: 代码块里没找到时, 尝试取正文里最后一个 JSON 对象
    if (numFound == 0) {
        auto lastBrace = cleaned.rfind('}');
        if (lastBrace != std::string::npos && lastBrace > 0) {
            auto openBrace = cleaned.rfind('{', lastBrace);
            if (openBrace != std::string::npos) {
                std::string candidate = cleaned.substr(openBrace, lastBrace - openBrace + 1);
                if (tryExtract(candidate)) {
                    cleaned.erase(openBrace);
                    ++numFound;
                }
            }
        }
    }

    if (numFound > 0) {
        content = trim(cleaned);
    }
}

void OpenAIProvider::extractThinkTags(std::string& content, std::string& thinking) {
    std::string cleaned;
    size_t      pos = 0;
    while (pos < content.size()) {
        auto start = content.find("<think>", pos);
        if (start == std::string::npos) {
            cleaned += content.substr(pos);
            break;
        }
        cleaned  += content.substr(pos, start - pos);
        auto end  = content.find("</think>", start + 7);
        if (end == std::string::npos) {
            thinking += content.substr(start + 7);
            // 必须用已清理的前缀覆盖 content: 此前已处理过的闭合 think 标签只存在于 cleaned 中,
            // 若用 content.erase(start) 会把原始字符串里已提取的标签残留在 content 中
            content = cleaned;
            return;
        }
        thinking += content.substr(start + 7, end - start - 7);
        pos       = end + 8;
    }
    content = cleaned;
}

} // namespace protocol
} // namespace agentxx
