/// 上下文核心功能埋点的实现 (token 估算规则 / 请求编解码 / 核心实现登记)
///
/// 一条实现、两个入口:
/// - 同步快路径: TPS 计算直接调 [TokenEstimator::estimateText] (不经功能埋点,
///   插件实现不参与这条路径);
/// - 功能埋点: `agentxx.agent.context.count_tokens` 的核心实现调用同一份规则。
#include "agentxx/feature/points.h"

#include "agentxx/feature/registry.h"
#include "agentxx/util/exception.h"
#include "fmt/format.h"
#include <charconv>

namespace agentxx {
namespace feature {

namespace {

/// 一条消息里影响 token 计数的全部输入 (文本片段与多媒体附件数量)
/// - 估算与身份串共用这一份遍历: 以后加字段只改这里, 不会只加一边
/// - 注意: 只要某项变化会改变估算结果, 就必须经这里报出来
///   (否则按身份缓存的 token 数会命中旧值)
template<typename TextFn, typename MediaFn>
void visitMessageTokenInputs(
    const neograph::ChatMessage& msg,
    bool                         countThinking,
    TextFn&&                     onText,
    MediaFn&&                    onMedia
) {
    onText(msg.role);
    onText(msg.content);
    if (countThinking) {
        onText(msg.reasoning_content);
    }
    for (const auto& tool : msg.tool_calls) {
        onText(tool.id);
        onText(tool.name);
        onText(tool.arguments);
    }
    onMedia(msg.image_urls.size());
    onMedia(msg.audio_urls.size());
    onMedia(msg.video_urls.size());
}

} // namespace

// ==================== TokenEstimator ====================

size_t TokenEstimator::estimateText(std::string_view text) const {
    size_t unicodeCount = 0;
    size_t asciiCount   = 0;
    for (size_t i = 0, step = 0; i < text.size(); i += step) {
        const unsigned char byte = static_cast<unsigned char>(text[i]);
        if (byte >= 0xF8) {
            // 0xF8-0xFF: 无效 UTF-8 前导 (5/6 字节编码已被 RFC 3629 废弃),
            // 按 ascii 单字节处理, 避免忽略后续字节少计
            step = 1;
            ++asciiCount;
            continue;
        }
        if (byte >= 0xF0) {
            step = 4; // 4 字节前导 0xF0-0xF7
        } else if (byte >= 0xE0) {
            step = 3; // 3 字节前导 0xE0-0xEF
        } else if (byte >= 0xC0) {
            step = 2; // 2 字节前导 0xC0-0xDF
        } else {
            // ascii 0x00-0x7F / 续字节 0x80-0xBF (单独出现无效): 单字节处理
            step = 1;
            ++asciiCount;
            continue;
        }
        ++unicodeCount;
    }
    // ascii 与 unicode 分别折算取整后再相加 (与文档/测试语义一致:
    // "ascii + unicode 分别折算"), 避免先相加再整体截断导致高估
    return static_cast<size_t>(static_cast<double>(unicodeCount) / unicodeCharsPerToken)
           + static_cast<size_t>(static_cast<double>(asciiCount) / asciiCharsPerToken);
}

size_t TokenEstimator::estimateMessages(
    const std::vector<neograph::ChatMessage>& messages,
    bool                                      countThinking
) const {
    size_t count = 0;
    for (const auto& item : messages) {
        count += static_cast<size_t>(extraTokensPerMessage);
        visitMessageTokenInputs(
            item,
            countThinking,
            [this, &count](std::string_view text) {
                count += estimateText(text);
            },
            [this, &count](size_t attachmentCount) {
                // 音视频附件同样按图片 token 估算 (各家 API 对多媒体计费粒度不一, 粗略按图片计)
                count += static_cast<size_t>(tokensPerImage * static_cast<double>(attachmentCount));
            }
        );
    }
    return count;
}

std::string TokenEstimator::identityOf(const CountTokensRequest& req) const {
    // 身份串: model | kind | fnv1a64(输入指纹)
    // - 增量哈希 (不拼接临时大字符串): 整段上下文的消息可能有几百 KB,
    //   拼接后再哈希会多一次大分配
    // - 指纹覆盖所有影响估算的字段 (与 estimateMessages 共用 visitMessageTokenInputs):
    //   tool.id / thinking 正文 / 多媒体附件数量变了, 身份串也跟着变
    const std::string kind
        = req.kind.empty() ? (req.messages.empty() ? "text" : "messages") : req.kind;
    uint64_t hash = utilxx_base::hash::kFnv1a64OffsetBasis;
    if (!req.messages.empty()) {
        for (const auto& msg : req.messages) {
            visitMessageTokenInputs(
                msg,
                req.countThinking,
                [&hash](std::string_view text) {
                    hash = utilxx_base::hash::fnv1a64(text, hash);
                    hash = utilxx_base::hash::fnv1a64("\x1f", hash);
                },
                [&hash](size_t attachmentCount) {
                    char       buf[24];
                    const auto res = std::to_chars(buf, buf + sizeof(buf), attachmentCount);
                    hash           = utilxx_base::hash::fnv1a64("media:", hash);
                    hash           = utilxx_base::hash::fnv1a64(
                        std::string_view{buf, static_cast<size_t>(res.ptr - buf)},
                        hash
                    );
                    hash = utilxx_base::hash::fnv1a64("\x1f", hash);
                }
            );
            hash = utilxx_base::hash::fnv1a64("\x1e", hash);
        }
    } else {
        hash = utilxx_base::hash::fnv1a64(req.text, hash);
    }
    return fmt::format("{}|{}|{:016x}", req.model.empty() ? "-" : req.model, kind, hash);
}

std::string TokenEstimator::requestToJson(const CountTokensRequest& req) {
    return Codec<CountTokensRequest>::toJson(req);
}

// ==================== 请求 / 结果的 JSON 编解码 ====================

std::string Codec<CountTokensRequest>::toJson(const CountTokensRequest& req) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["text"]           = req.text;
    if (!req.messages.empty()) {
        neograph::json neoMsgs;
        neograph::to_json(neoMsgs, req.messages);
        json["messages"] = agentxx::util::fromNeographJson(neoMsgs);
    }
    json["model"]         = req.model;
    json["kind"]          = req.kind;
    json["countThinking"] = req.countThinking;
    return json.dump();
}

std::optional<CountTokensRequest> Codec<CountTokensRequest>::fromJson(std::string_view text) {
    return utilxx_base::catchError<std::optional<CountTokensRequest>>(
        [&]() -> std::optional<CountTokensRequest> {
            const auto json = utilxx_base::Json::parse(text);
            if (!json.is_object()) {
                return std::nullopt;
            }
            CountTokensRequest req;
            req.text          = json.value<std::string>("text", "");
            req.model         = json.value<std::string>("model", "");
            req.kind          = json.value<std::string>("kind", "");
            req.countThinking = json.value<bool>("countThinking", false);
            if (auto it = json.find("messages"); it != json.end() && it->is_array()) {
                const auto neoJson = agentxx::util::toNeographJson(*it);
                for (const auto& item : neoJson) {
                    neograph::ChatMessage msg;
                    neograph::from_json(item, msg);
                    req.messages.push_back(std::move(msg));
                }
            }
            if (req.text.empty() && req.messages.empty() && req.kind.empty()) {
                return std::nullopt; // 两个输入都没有: 参数不合法
            }
            return req;
        },
        [](std::string errmsg) -> std::optional<CountTokensRequest> {
            XX_LOGW("feature point: token count request decode failed: {}", errmsg);
            return std::nullopt;
        }
    );
}

std::optional<CountTokensValue> Codec<CountTokensValue>::fromJson(std::string_view text) {
    return utilxx_base::catchError<std::optional<CountTokensValue>>(
        [&]() -> std::optional<CountTokensValue> {
            const auto json = utilxx_base::Json::parse(text);
            if (!json.is_object()) {
                return std::nullopt;
            }
            CountTokensValue value;
            value.tokens = json.value<int64_t>("tokens", -1);
            if (value.tokens < 0) {
                return std::nullopt;
            }
            return value;
        },
        [](std::string errmsg) -> std::optional<CountTokensValue> {
            XX_LOGW("feature point: token count result decode failed: {}", errmsg);
            return std::nullopt;
        }
    );
}

std::string Codec<SummarizeRequest>::toJson(const SummarizeRequest& req) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["sessionId"]      = req.sessionId;
    if (!req.messages.empty()) {
        neograph::json neoMsgs;
        neograph::to_json(neoMsgs, req.messages);
        json["messages"] = agentxx::util::fromNeographJson(neoMsgs);
    }
    json["model"]            = req.model;
    json["targetTokens"]     = req.targetTokens;
    json["language"]         = req.language;
    json["manual"]           = req.manual;
    return json.dump();
}

std::optional<SummarizeRequest> Codec<SummarizeRequest>::fromJson(std::string_view text) {
    return utilxx_base::catchError<std::optional<SummarizeRequest>>(
        [&]() -> std::optional<SummarizeRequest> {
            const auto json = utilxx_base::Json::parse(text);
            if (!json.is_object()) {
                return std::nullopt;
            }
            SummarizeRequest req;
            req.sessionId        = json.value<std::string>("sessionId", "");
            req.model            = json.value<std::string>("model", "");
            req.targetTokens     = json.value<int64_t>("targetTokens", 0);
            req.language         = json.value<std::string>("language", "");
            req.manual           = json.value<bool>("manual", false);
            if (auto it = json.find("messages"); it != json.end() && it->is_array()) {
                const auto neoJson = agentxx::util::toNeographJson(*it);
                for (const auto& item : neoJson) {
                    neograph::ChatMessage msg;
                    neograph::from_json(item, msg);
                    req.messages.push_back(std::move(msg));
                }
            }
            if (req.sessionId.empty() && req.messages.empty()) {
                return std::nullopt; // 算哪一份数据都没说清: 参数不合法
            }
            return req;
        },
        [](std::string errmsg) -> std::optional<SummarizeRequest> {
            XX_LOGW("feature point: context summarization request decode failed: {}", errmsg);
            return std::nullopt;
        }
    );
}

std::string Codec<SummarizeValue>::toJson(const SummarizeValue& value) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["summary"]        = value.summary;
    json["truncated"]      = value.truncated;
    return json.dump();
}

std::optional<SummarizeValue> Codec<SummarizeValue>::fromJson(std::string_view text) {
    return utilxx_base::catchError<std::optional<SummarizeValue>>(
        [&]() -> std::optional<SummarizeValue> {
            const auto json = utilxx_base::Json::parse(text);
            if (!json.is_object() || !json.contains("summary")) {
                return std::nullopt;
            }
            SummarizeValue value;
            value.summary   = json.value<std::string>("summary", "");
            value.truncated = json.value<bool>("truncated", false);
            return value;
        },
        [](std::string errmsg) -> std::optional<SummarizeValue> {
            XX_LOGW("feature point: context summarization result decode failed: {}", errmsg);
            return std::nullopt;
        }
    );
}

std::string summarizeIdentity(const SummarizeRequest& req) {
    // 身份只含"这次算哪一份输入": 会话 + 消息内容指纹 + 模型
    // (不含 targetTokens 这类策略参数; 要不同策略请显式给 identity 或 refresh)
    // - 增量哈希: 消息可能很大, 不拼接临时字符串
    uint64_t hash           = utilxx_base::hash::kFnv1a64OffsetBasis;
    bool     hashedMessages = false;
    for (const auto& msg : req.messages) {
        hashedMessages = true;
        hash           = utilxx_base::hash::fnv1a64(msg.role, hash);
        hash           = utilxx_base::hash::fnv1a64("\x1f", hash);
        hash           = utilxx_base::hash::fnv1a64(msg.content, hash);
        hash           = utilxx_base::hash::fnv1a64("\x1e", hash);
    }
    if (!hashedMessages) {
        hash = utilxx_base::hash::fnv1a64(req.sessionId, hash);
    }
    return fmt::format(
        "{}|{}|{:016x}",
        req.sessionId.empty() ? "-" : req.sessionId,
        req.model.empty() ? "-" : req.model,
        hash
    );
}

// ==================== 核心实现加载 ====================

ContextPoints registerContextPoints(Registry& registry, const ContextPointOptions& options) {
    ContextPoints out;
    auto          estimator = std::make_shared<TokenEstimator>(options.estimator);

    // ---- agentxx.agent.context.count_tokens (可调; 按身份的值缓存) ----
    PointOptions countOpts;
    countOpts.title      = "文本 Token 估算";
    countOpts.depict     = "按模型规则估算一段文本或一组消息的 token 数";
    countOpts.callable   = true;
    countOpts.pluginFace = true;
    countOpts.callDoc = "参数: text 或 messages (二选一, 两个都给时以 messages 为准), "
                        "可选 model / kind / countThinking; 返回: {tokens}";
    countOpts.cache    = CacheMode::ByIdentity;
    countOpts.maxItems = 64;
    countOpts.maxBytes = 256u * 1024u;
    out.countTokens    = &registry.provide<CountTokensRequest, CountTokensValue>(
        points::kContextCountTokens,
        std::move(countOpts),
        [estimator](const CountTokensRequest& req) {
            return estimator->identityOf(req);
        }
    );
    // 点 id 就是插件面的能力 id (`agentxx.agent.context.*`): 不再单独设插件面 id
    out.countTokens->addCoreImpl(
        std::string{points::kOwnerCountTokens},
        0, // 核心层内的顺序 (跨层顺序由层决定: 插件层恒在 core 层之前)
        [estimator](const CountTokensRequest& req, const ImplContext&)
            -> asio::awaitable<std::optional<CountTokensValue>> {
            CountTokensValue value;
            if (!req.messages.empty()) {
                value.tokens = static_cast<int64_t>(
                    estimator->estimateMessages(req.messages, req.countThinking)
                );
            } else {
                value.tokens = static_cast<int64_t>(estimator->estimateText(req.text));
            }
            co_return value;
        }
    );

    // ---- agentxx.agent.context.summarize (本轮不可调; 结果由调度方写回会话) ----
    PointOptions summarizeOpts;
    summarizeOpts.title         = "上下文压缩";
    summarizeOpts.depict        = "把一段上下文压成一段摘要文本 (不写回会话)";
    summarizeOpts.callable      = false;
    summarizeOpts.pluginFace    = true;
    summarizeOpts.cache         = CacheMode::None;
    summarizeOpts.implTimeoutMs = 0;
    out.summarize               = &registry.provide<SummarizeRequest, SummarizeValue>(
        points::kContextSummarize,
        std::move(summarizeOpts),
        [](const SummarizeRequest& req) {
            return summarizeIdentity(req);
        }
    );
    if (options.summarizeImpl) {
        auto impl = options.summarizeImpl;
        out.summarize->addCoreImpl(
            std::string{points::kOwnerSummarize},
            0,
            [impl](const SummarizeRequest& req, const ImplContext& ctx)
                -> asio::awaitable<std::optional<SummarizeValue>> {
                co_return co_await impl(req, ctx);
            }
        );
    }
    return out;
}

} // namespace feature
} // namespace agentxx
