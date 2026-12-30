/// 控制面的 HTTP 出口
///
/// 控制面自己建 HTTP 服务并挂上路由 (`control_routes.*`): 命令入口之外, `/agent`
/// 的 WebSocket 路由也随它一起提供; 事件流的订阅表与 `/cli/stream` 出口也在这里。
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

    /// 启动: 按配置建服务, 装好控制面路由与 `/agent` 路由后开始监听
    void start(const std::string& address, uint16_t port, asio::any_io_executor executor);

    /// 停止服务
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
    ControlEventStream                  eventStream_;
};

} // namespace control
} // namespace agentxx
