/// 控制面的 HTTP 出口
///
/// 自己建 HTTP 服务并挂上控制面路由 (`control_routes.*`), 或挂在外部提供的服务上
/// (server 形态与 `/agent` 共用一个端口); 事件流的订阅表与 `/cli/stream` 出口也在
/// 这里。
///
/// 线程: 启动、停止与事件发布在 agent io 线程上; 路由处理器由 HTTP 服务的工作线程
/// 调用, 需要共享的状态 (鉴权、订阅表) 各自带锁。
#pragma once

#include "agentxx/agent/io/wire_messages.h"
#include "agentxx/control/control_stream.h"
#include "asio/any_io_executor.hpp"
#include "utilxx/http_server.h"
#include <cstdint>
#include <memory>
#include <string>

namespace agentxx {
namespace control {

class ControlPlane;

class ControlHttp {
public:

    explicit ControlHttp(ControlPlane& plane);
    ~ControlHttp();

    ControlHttp(const ControlHttp&)            = delete;
    ControlHttp& operator=(const ControlHttp&) = delete;

    /// 把路由挂到一个已有的 HTTP 服务上 (server 形态与 `/agent` 共用一个端口)
    /// - 须在服务开始接受请求之前调用 (同一 io 线程上同步完成)
    /// - 调用之后 [start] 不再自己建服务
    void attach(utilxx::HttpServer& server);

    /// 启动: 挂过外部服务时不再建; 否则按配置自己建服务并开始监听
    void start(const std::string& address, uint16_t port, asio::any_io_executor executor);

    /// 停止自己建的服务
    void stop();

    /// 实际监听端口 (没有服务时为 0)
    uint16_t port() const;

    /// 事件流订阅表与 SSE 出口
    ControlEventStream& eventStream() {
        return eventStream_;
    }

    const ControlEventStream& eventStream() const {
        return eventStream_;
    }

    /// 把一轮会话事件转给事件流订阅者
    void publishSessionEvent(const agent::WireMessage& msg);

private:

    ControlPlane&                       plane_;
    std::unique_ptr<utilxx::HttpServer> http_;
    /// 外部提供的 HTTP 服务 (server 形态与 `/agent` 共用端口)
    utilxx::HttpServer*                 externalHttp_ = nullptr;
    ControlEventStream                  eventStream_;
};

} // namespace control
} // namespace agentxx
