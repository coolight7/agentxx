/// 中断询问功能埋点的载荷编解码与点声明
///
/// 载荷形状见 `agentxx/feature/points_interrupt.h`; 这里只把请求与回答在强类型与
/// JSON 之间转换, 并把点 id、选项与身份规则写在一处。
#include "agentxx/feature/points_interrupt.h"

#include "agentxx/feature/points.h"
#include "agentxx/feature/registry.h"
#include "utilxx_base/json.h"

namespace agentxx {
namespace feature {

namespace {

std::string readString(const utilxx_base::Json& json, std::string_view key) {
    const auto it = json.find(std::string{key});
    if (it == json.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

/// 只写非空字段: 回调按哪些字段在就能判断询问属于哪一类
void writeIfNotEmpty(utilxx_base::Json& json, std::string_view key, const std::string& value) {
    if (!value.empty()) {
        json[std::string{key}] = value;
    }
}

} // namespace

std::string Codec<InterruptRequest>::toJson(const InterruptRequest& req) {
    utilxx_base::Json json = utilxx_base::Json::object();
    // 公共字段总是出现 (哪怕 agentName 为空), 回调不必判断它们在不在
    json["sessionId"] = req.sessionId;
    json["agentName"] = req.agentName;

    writeIfNotEmpty(json, "toolName", req.toolName);
    writeIfNotEmpty(json, "category", req.category);
    writeIfNotEmpty(json, "target", req.target);
    writeIfNotEmpty(json, "argumentsJson", req.argumentsJson);
    // 批量目标只在非空时出现 (单个目标看 `target`)
    if (!req.targets.empty()) {
        auto arr = utilxx_base::Json::array();
        for (const auto& item : req.targets) {
            arr.push_back(item);
        }
        json["targets"] = std::move(arr);
    }

    writeIfNotEmpty(json, "interruptNode", req.interruptNode);
    writeIfNotEmpty(json, "interruptValue", req.interruptValue);
    writeIfNotEmpty(json, "handleName", req.handleName);
    writeIfNotEmpty(json, "interruptArgsJson", req.interruptArgsJson);
    writeIfNotEmpty(json, "resultId", req.resultId);
    return json.dump();
}

std::optional<InterruptRequest> Codec<InterruptRequest>::fromJson(std::string_view text) {
    utilxx_base::Json json;
    try {
        json = utilxx_base::Json::parse(text);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!json.is_object()) {
        return std::nullopt;
    }
    InterruptRequest req;
    req.sessionId        = readString(json, "sessionId");
    req.agentName        = readString(json, "agentName");
    req.toolName         = readString(json, "toolName");
    req.category         = readString(json, "category");
    req.target           = readString(json, "target");
    req.argumentsJson    = readString(json, "argumentsJson");
    req.targets          = utilxx_base::jsonGetStringArray(json, "targets");
    req.interruptNode    = readString(json, "interruptNode");
    req.interruptValue   = readString(json, "interruptValue");
    req.handleName       = readString(json, "handleName");
    req.interruptArgsJson = readString(json, "interruptArgsJson");
    req.resultId         = readString(json, "resultId");
    return req;
}

std::string Codec<InterruptValue>::toJson(const InterruptValue& value) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["decision"]       = value.decision;
    if (!value.reason.empty()) {
        json["reason"] = value.reason;
    }
    return json.dump();
}

std::optional<InterruptValue> Codec<InterruptValue>::fromJson(std::string_view text) {
    utilxx_base::Json json;
    try {
        json = utilxx_base::Json::parse(text);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!json.is_object()) {
        return std::nullopt;
    }
    const auto decision = json.find("decision");
    if (decision == json.end() || !decision->is_string()) {
        return std::nullopt;
    }
    InterruptValue value;
    value.decision = decision->get<std::string>();
    value.reason   = readString(json, "reason");
    return value;
}

ProvidePoint<InterruptRequest, InterruptValue>* registerInterruptPoint(Registry& registry) {
    PointOptions opts;
    opts.title         = "中断询问处理链";
    opts.depict        = "权限与中断询问的自动应答 (实现按请求字段自行判断是否接手)";
    opts.callable      = false;
    opts.pluginFace    = true;
    opts.cache         = CacheMode::None;
    opts.implTimeoutMs = 0; // 默认不限时; 本地实现可自报 defaultTimeoutMs
    return &registry.provide<InterruptRequest, InterruptValue>(
        points::kInterrupt,
        std::move(opts),
        [](const InterruptRequest& req) {
            // 不缓存值; 身份只用于同一会话的并发询问去重
            return req.sessionId;
        }
    );
}

} // namespace feature
} // namespace agentxx
