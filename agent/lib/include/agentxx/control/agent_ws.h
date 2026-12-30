/// `/agent` WebSocket 路由与连接入口
///
/// 控制面的 HTTP 服务同时提供命令入口与 `/agent`:
/// - [installAgentWsRoute] 把 `/agent` 的 WS 路由装到 HTTP 服务上
/// - [serveAgentWsConnection] 在一条已建立的 WS 传输上服务一个连接: 读首帧
///   `WireHello`, 对非本机来源检查 `agentServerPublic` 与密码, 然后把连接交给
///   host 端点
///
/// 握手 (协议版本、能力声明、hello 应答) 由 `HostEndpoint` 做, WS 传输由
/// `WsAgentIOTransport` 做; 这里只补接入层的来源检查与日志转发。
#pragma once

#include "agentxx/agent/io/transport.h"
#include "asio/awaitable.hpp"
#include "utilxx/http_server.h"
#include <memory>
#include <string_view>

namespace agentxx {
namespace control {

class ControlPlane;

/// 在 HTTP 服务上安装 `/agent` WebSocket 路由
/// - 须在服务开始接受请求之前调用 (同一 io 线程上同步完成)
/// - 处理器持控制面的弱引用: 控制面已释放时直接返回
void installAgentWsRoute(ControlPlane& plane, utilxx::HttpServer& server);

/// 在一条已建立的 WS 传输上服务一个 `/agent` 连接
/// - 先读第一帧 `WireHello`; 非本机来源检查 `agentServerPublic` 与密码
/// - `peer` 为空表示进程内来源, 不做密码检查
/// - 通过检查后把连接交给 `HostEndpoint::serveTransport`, 首帧原样转给它处理
asio::awaitable<void> serveAgentWsConnection(
    ControlPlane&                                plane,
    std::shared_ptr<agent::AgentIOTransportBase> transport,
    std::string_view                             peer
);

} // namespace control
} // namespace agentxx
