#include "agentxx/control/control_http.h"

#include "agentxx/control/control_plane.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/control/control_routes.h"
#include "utilxx_base/json.h"
#include <type_traits>
#include <variant>

namespace agentxx {
namespace control {

ControlHttp::ControlHttp(ControlPlane& plane) : plane_(plane) {}

ControlHttp::~ControlHttp() = default;

void ControlHttp::attach(utilxx::HttpServer& server) {
    // 由外部服务提供: 只注册路由, 不接管生命周期
    externalHttp_ = &server;
    installControlRoutes(plane_, server);
}

void ControlHttp::start(
    const std::string&     address,
    uint16_t               port,
    asio::any_io_executor executor
) {
    if (externalHttp_ != nullptr) {
        return; // 路由已经挂在外部服务上 (server 形态)
    }
    utilxx::HttpServer::Config httpConfig;
    httpConfig.address          = address;
    httpConfig.port             = port;
    httpConfig.ioThreads        = 1;
    httpConfig.accessLogEnabled = false;
    http_                       = std::make_unique<utilxx::HttpServer>(httpConfig);
    installControlRoutes(plane_, *http_);
    http_->startAsync(std::move(executor));
}

void ControlHttp::stop() {
    if (http_) {
        http_->stop();
    }
}

uint16_t ControlHttp::port() const {
    if (http_) {
        return http_->port();
    }
    // 挂在外部服务上 (`server` 形态) 时没有自己的 HttpServer, 端口要向它要
    if (externalHttp_ != nullptr) {
        return externalHttp_->port();
    }
    return 0;
}

void ControlHttp::publishSessionEvent(const agent::WireMessage& msg) {
    if (!eventStream_.hasSubscriber()) {
        return;
    }
    std::string session;
    std::string event;
    std::string data;
    std::visit(
        [&](const auto& m) {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, agent::WireDelta>) {
                event = "delta";
                data  = agent::io::toJson(m).dump();
            } else if constexpr (std::is_same_v<T, agent::WireTurnResult>) {
                event               = "turn_result";
                session             = m.sessionId;
                utilxx_base::Json j = utilxx_base::Json::object();
                j["agentId"]        = m.agentId;
                j["session"]        = m.sessionId;
                j["hasError"]       = m.hasError;
                j["interrupted"]    = m.interrupted;
                j["startTimeMs"]    = m.startTimeMs;
                j["durationMs"]     = m.durationMs;
                j["errorMessage"]   = m.errorMessage;
                data                = j.dump();
            } else if constexpr (std::is_same_v<T, agent::WireInterruptRequest>) {
                event               = "interrupt";
                session             = m.sessionId;
                utilxx_base::Json j = utilxx_base::Json::object();
                j["agentId"]        = m.agentId;
                j["session"]        = m.sessionId;
                j["id"]             = m.id;
                j["node"]           = m.node;
                j["value"]          = m.value;
                j["argJson"]        = m.argJson;
                data                = j.dump();
            } else if constexpr (std::is_same_v<T, agent::WireInterruptExpired>) {
                event               = "interrupt_expired";
                session             = m.sessionId;
                utilxx_base::Json j = utilxx_base::Json::object();
                j["agentId"]        = m.agentId;
                j["session"]        = m.sessionId;
                j["id"]             = m.id;
                data                = j.dump();
            } else if constexpr (std::is_same_v<T, agent::WireContextStats>) {
                event                 = "context_stats";
                session               = m.sessionId;
                utilxx_base::Json j   = utilxx_base::Json::object();
                j["agentId"]          = m.agentId;
                j["session"]          = m.sessionId;
                j["contextTokens"]    = m.contextTokens;
                j["maxContextTokens"] = m.maxContextTokens;
                data                  = j.dump();
            } else {
                return;
            }
        },
        msg
    );
    if (!event.empty()) {
        eventStream_.publish(event, std::move(data), session);
    }
}

} // namespace control
} // namespace agentxx
