/// 控制面 HTTP 读取小工具: 查询串参数、请求头与凭据解析
///
/// 路由层与事件流共用一份, 两边认的凭据位置保持一致。
#pragma once

#include "agentxx/control/net_peer.h"
#include "utilxx/http_client.h"
#include "utilxx/http_server.h"
#include <string>
#include <string_view>

namespace agentxx {
namespace control {

/// 从请求目标 (路径 + 查询串) 里取一个参数 (百分号解码; `+` 不当空格)
inline std::string queryParam(std::string_view target, std::string_view name) {
    const auto q = target.find('?');
    if (q == std::string_view::npos) {
        return {};
    }
    auto   query = target.substr(q + 1);
    size_t pos   = 0;
    while (pos <= query.size()) {
        auto amp = query.find('&', pos);
        auto kv  = query.substr(
            pos,
            amp == std::string_view::npos ? std::string_view::npos : amp - pos
        );
        auto eq = kv.find('=');
        if (eq != std::string_view::npos && kv.substr(0, eq) == name) {
            return utilxx::HttpClient::urlDecode(kv.substr(eq + 1));
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return {};
}

/// 取一个请求头的值 (没有时为空)
inline std::string_view
    headerOf(const utilxx::HttpServer::Request& req, std::string_view name) {
    auto it = req.find(name);
    if (it == req.end()) {
        return {};
    }
    return {it->value().data(), it->value().size()};
}

/// 本机/令牌的凭据来源
struct PeerAuth {
    bool        local = false;
    std::string peer;
    std::string credential;
};

/// 解析一次请求的凭据与来源
///
/// 凭据位置: `Authorization: Bearer` / `X-Agentxx-Password` / `X-Agentxx-Token` /
/// `Token` 头, 再是查询串里的 `password` / `token`。
inline PeerAuth parsePeerAuth(const utilxx::HttpServer::Request& req, std::string_view peer) {
    PeerAuth auth;
    auth.peer  = std::string{peer};
    auth.local = isLocalPeer(peer);

    const auto                   authorization = headerOf(req, "Authorization");
    constexpr std::string_view   kBearer       = "Bearer ";
    if (authorization.size() > kBearer.size() && authorization.starts_with(kBearer)) {
        auth.credential = std::string{authorization.substr(kBearer.size())};
    }
    if (auth.credential.empty()) {
        auth.credential = std::string{headerOf(req, "X-Agentxx-Password")};
    }
    if (auth.credential.empty()) {
        auth.credential = std::string{headerOf(req, "X-Agentxx-Token")};
    }
    if (auth.credential.empty()) {
        auth.credential = std::string{headerOf(req, "Token")};
    }
    if (auth.credential.empty()) {
        auth.credential = queryParam(req.target(), "password");
    }
    if (auth.credential.empty()) {
        auth.credential = queryParam(req.target(), "token");
    }
    return auth;
}

} // namespace control
} // namespace agentxx
