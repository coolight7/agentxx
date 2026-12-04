#include "agentxx/store/store_types.h"

#include <cctype>

namespace agentxx {
namespace store {

namespace {

/// 去掉首尾空白 (句柄来自模型输入, 前后带空格是常见笔误)
std::string_view trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return text;
}

/// 解析十进制非负整数; 空串或含非数字字符时返回 nullopt
std::optional<size_t> parseId(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    size_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<size_t>(c - '0');
        // 上限保护: 超出 size_t 的句柄没有实际意义, 按无法解析处理
        if (value > (static_cast<size_t>(-1) - digit) / 10) {
            return std::nullopt;
        }
        value = value * 10 + digit;
    }
    return value;
}

/// 早期句柄里的作用域前缀 (`session` / `agent` / `host`)
bool isRemovedScopePrefix(std::string_view text) {
    return text == "session" || text == "agent" || text == "host";
}

} // namespace

std::string_view toText(StoreNamespace ns) {
    switch (ns) {
        case StoreNamespace::Tool:
            return "tool";
        case StoreNamespace::Call:
            return "call";
        case StoreNamespace::Input:
            return "input";
        case StoreNamespace::Event:
            return "event";
        case StoreNamespace::Broadcast:
            return "broadcast";
    }
    return "tool";
}

std::optional<StoreNamespace> parseNamespace(std::string_view text) {
    if (text == "tool") {
        return StoreNamespace::Tool;
    }
    if (text == "call") {
        return StoreNamespace::Call;
    }
    if (text == "input") {
        return StoreNamespace::Input;
    }
    if (text == "event") {
        return StoreNamespace::Event;
    }
    if (text == "broadcast") {
        return StoreNamespace::Broadcast;
    }
    return std::nullopt;
}

std::string StoreRef::text() const {
    std::string out;
    out += toText(ns);
    out += ':';
    out += std::to_string(id);
    return out;
}

std::expected<StoreRef, std::string> StoreRef::parse(std::string_view text) {
    const auto body = trim(text);
    if (body.empty()) {
        return std::unexpected{std::string{"share store reference is empty"}};
    }
    const auto colon = body.find(':');
    if (colon == std::string_view::npos) {
        // 早期提示里只有数字 id: 按 `tool` 解析
        auto id = parseId(body);
        if (!id.has_value()) {
            return std::unexpected{
                std::string{"share store reference is not `namespace:id`: "} + std::string{body}
            };
        }
        return StoreRef{.ns = StoreNamespace::Tool, .id = *id};
    }
    auto head = trim(body.substr(0, colon));
    auto id   = parseId(trim(body.substr(colon + 1)));
    if (!id.has_value()) {
        return std::unexpected{
            std::string{"share store reference has a non-numeric id: "} + std::string{body}
        };
    }
    if (const auto slash = head.find('/'); slash != std::string_view::npos) {
        const auto prefix = head.substr(0, slash);
        if (isRemovedScopePrefix(trim(prefix))) {
            return std::unexpected{
                std::string{
                    "share store no longer takes a scope prefix, use `namespace:id` instead: "
                }
                + std::string{body}
            };
        }
        return std::unexpected{
            std::string{"share store reference is not `namespace:id`: "} + std::string{body}
        };
    }
    const auto ns = parseNamespace(head);
    if (!ns.has_value()) {
        return std::unexpected{
            std::string{"unknown share store namespace: "} + std::string{head}
        };
    }
    return StoreRef{.ns = *ns, .id = *id};
}

} // namespace store
} // namespace agentxx
