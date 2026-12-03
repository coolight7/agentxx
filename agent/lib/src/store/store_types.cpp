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

std::string_view toText(StoreScope::Kind kind) {
    switch (kind) {
        case StoreScope::Kind::Session:
            return "session";
        case StoreScope::Kind::Agent:
            return "agent";
        case StoreScope::Kind::Host:
            return "host";
    }
    return "session";
}

std::optional<StoreScope::Kind> parseScopeKind(std::string_view text) {
    if (text == "session") {
        return StoreScope::Kind::Session;
    }
    if (text == "agent") {
        return StoreScope::Kind::Agent;
    }
    if (text == "host") {
        return StoreScope::Kind::Host;
    }
    return std::nullopt;
}

StoreScope::Kind defaultScopeKindOf(StoreNamespace ns) {
    switch (ns) {
        case StoreNamespace::Tool:
        case StoreNamespace::Call:
        case StoreNamespace::Input:
            return StoreScope::Kind::Session;
        case StoreNamespace::Event:
        case StoreNamespace::Broadcast:
            return StoreScope::Kind::Host;
    }
    return StoreScope::Kind::Session;
}

StoreScope defaultScopeOf(
    StoreNamespace   ns,
    std::string_view currentSessionId,
    std::string_view currentAgentId
) {
    switch (defaultScopeKindOf(ns)) {
        case StoreScope::Kind::Session:
            return sessionScope(currentSessionId);
        case StoreScope::Kind::Agent:
            return agentScope(currentAgentId);
        case StoreScope::Kind::Host:
            return hostScope();
    }
    return hostScope();
}

bool sameScope(const StoreScope& a, const StoreScope& b) noexcept {
    return a.kind == b.kind && a.id == b.id;
}

std::string StoreRef::text() const {
    std::string out;
    if (scope.kind != defaultScopeKindOf(ns)) {
        out += toText(scope.kind);
        out += '/';
    }
    out += toText(ns);
    out += ':';
    out += std::to_string(id);
    return out;
}

std::optional<StoreRef> StoreRef::parse(
    std::string_view text,
    std::string_view currentSessionId,
    std::string_view currentAgentId
) {
    auto body = trim(text);
    if (body.empty()) {
        return std::nullopt;
    }
    const auto colon = body.find(':');
    if (colon == std::string_view::npos) {
        // 旧提示里的纯数字 id: 按 Session / tool 解析
        auto id = parseId(body);
        if (!id.has_value()) {
            return std::nullopt;
        }
        return StoreRef{
            .scope = sessionScope(currentSessionId),
            .ns    = StoreNamespace::Tool,
            .id    = *id,
        };
    }
    auto       head    = body.substr(0, colon);
    const auto idText  = body.substr(colon + 1);
    auto       id      = parseId(trim(idText));
    if (!id.has_value()) {
        return std::nullopt;
    }
    // 头部可以是 `命名空间` 或 `作用域/命名空间`
    std::string_view scopeText;
    std::string_view nsText = head;
    if (const auto slash = head.find('/'); slash != std::string_view::npos) {
        scopeText = head.substr(0, slash);
        nsText    = head.substr(slash + 1);
    }
    const auto ns = parseNamespace(trim(nsText));
    if (!ns.has_value()) {
        return std::nullopt;
    }
    StoreRef ref{.scope = {}, .ns = *ns, .id = *id};
    if (scopeText.empty()) {
        ref.scope = defaultScopeOf(*ns, currentSessionId, currentAgentId);
        return ref;
    }
    const auto kind = parseScopeKind(trim(scopeText));
    if (!kind.has_value()) {
        return std::nullopt;
    }
    ref.scope.kind = *kind;
    switch (*kind) {
        case StoreScope::Kind::Session:
            ref.scope.id = std::string{currentSessionId};
            break;
        case StoreScope::Kind::Agent:
            ref.scope.id = std::string{currentAgentId};
            break;
        case StoreScope::Kind::Host:
            ref.scope.id.clear();
            break;
    }
    return ref;
}

} // namespace store
} // namespace agentxx
