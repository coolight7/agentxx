/// 控制面的 HTTP 路由
///
/// `installControlRoutes` 把命令面 `/cli`、`/cli/ping`、`/cli/list`、`/mcp`、身份
/// `/active`、`/info`、`/help` 与令牌 `/auth/token` 挂到 HTTP 服务上; 事件流
/// `/cli/stream` 经 `ControlEventStream::serve` 处理; 远程客户端入口 `/agent`
/// 的 WebSocket 路由也随这里一起装上 (`agent_ws.*`)。
///
/// 用兜底处理器而不是逐个注册路由: 处理过程要拿到对端地址 (本机免密与审计), 而普通
/// 路由处理函数的签名里没有它。SSE 例外 (只有 GET 流), 那里凭据必须有效 —— 本机命令行
/// 会从注册文件里带本机令牌。
#pragma once

namespace utilxx {
class HttpServer;
}

namespace agentxx {
namespace control {

class ControlPlane;

/// 把控制面的路由挂到一个 HTTP 服务上
/// - 须在服务开始接受请求之前调用 (同一 io 线程上同步完成)
void installControlRoutes(ControlPlane& plane, utilxx::HttpServer& server);

} // namespace control
} // namespace agentxx
