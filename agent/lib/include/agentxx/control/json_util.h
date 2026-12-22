/// JSON 辅助: 宽松解析
///
/// `utilxx_base::Json::parse` 解析失败时抛异常 (没有 `allow_exceptions` 参数)。
/// 命令参数、注册文件、令牌表这些来源的文本可能被改坏, 读的时候不应该抛:
/// 统一走这里, 失败得到一个空值。
#pragma once

#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <string>
#include <string_view>
#include <utility>

namespace agentxx {
namespace control {

/// 解析 JSON; 失败返回 `fallback` (默认 null)
inline utilxx_base::Json
    parseJsonSafe(std::string_view text, utilxx_base::Json fallback = utilxx_base::Json{}) noexcept {
    if (text.empty()) {
        return fallback;
    }
    try {
        return utilxx_base::Json::parse(text);
    } catch (...) {
        return fallback;
    }
}

/// 解析 JSON; 空文本、解析失败或结果是 null 时返回 `fallback`, 解析失败记一条 warn
inline utilxx_base::Json
    parseJsonLoose(std::string_view text, utilxx_base::Json fallback = utilxx_base::Json{}) {
    if (text.empty()) {
        return fallback;
    }
    try {
        auto parsed = utilxx_base::Json::parse(text);
        if (!parsed.is_null()) {
            return parsed;
        }
    } catch (const std::exception& e) {
        XX_LOGW("[control] JSON parse failed: {}", e.what());
    }
    return fallback;
}

/// 结果文本 → JSON: 合法 JSON 用解析结果, 空文本给 null, 其它文本当普通字符串
inline utilxx_base::Json jsonOrString(std::string_view text) {
    if (text.empty()) {
        return utilxx_base::Json{};
    }
    try {
        return utilxx_base::Json::parse(text);
    } catch (const std::exception&) {
        return utilxx_base::Json(std::string{text});
    }
}

/// 解析 JSON 对象; 失败或不是对象时返回空对象
inline utilxx_base::Json parseJsonObject(std::string_view text) noexcept {
    auto parsed = parseJsonSafe(text);
    if (!parsed.is_object()) {
        return utilxx_base::Json::object();
    }
    return parsed;
}

} // namespace control
} // namespace agentxx
