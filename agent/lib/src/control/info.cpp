#include "agentxx/control/info.h"

#include "agentxx/version.h"

namespace agentxx {
namespace control {

std::string executableName(std::string_view path) {
    auto pos = path.find_last_of("/\\");
    if (pos == std::string_view::npos) {
        return std::string{path};
    }
    return std::string{path.substr(pos + 1)};
}

InfoInputs makeInfoInputs(
    const RuntimeIdentity& identity,
    int                    port,
    std::string            exePath,
    std::string            mode
) {
    InfoInputs inputs;
    inputs.version     = identity.appVersion;
    inputs.commit      = std::string{kGitCommit};
    inputs.protocol    = identity.controlProtocol;
    inputs.exePath     = std::move(exePath);
    inputs.pid         = identity.pid;
    inputs.deviceId    = identity.deviceId;
    inputs.deviceName  = identity.displayName;
    inputs.displayName = identity.displayName;
    inputs.platform    = identity.platform;
    inputs.runtimeId   = identity.runtimeId;
    inputs.mode        = std::move(mode);
    inputs.startedAtMs = identity.startedAtMs;
    inputs.port        = port;

    inputs.endpoints = {
        std::string{kRouteActive},
        std::string{kRouteInfo},
        std::string{kRouteHelp},
        std::string{kRouteCli},
        std::string{kRouteCliPing},
        std::string{kRouteCliList},
        std::string{kRouteCliStream},
        std::string{kRouteAuthToken},
        std::string{kRouteMcp},
    };
    if (inputs.mode == "server") {
        inputs.endpoints.push_back(std::string{kRouteAgent});
    }
    return inputs;
}

utilxx_base::Json buildInfoJson(const InfoInputs& inputs) {
    utilxx_base::Json out = utilxx_base::Json::object();
    out["app"]            = inputs.app;
    out["appType"]        = inputs.appType;
    out["version"]        = inputs.version;
    out["commit"]         = inputs.commit;
    out["repo"]           = inputs.repo;
    out["protocol"]       = inputs.protocol;

    utilxx_base::Json process = utilxx_base::Json::object();
    process["name"]           = executableName(inputs.exePath);
    process["path"]           = inputs.exePath;
    process["pid"]            = inputs.pid;
    out["process"]            = std::move(process);

    utilxx_base::Json device = utilxx_base::Json::object();
    device["id"]             = inputs.deviceId;
    device["name"]           = inputs.deviceName;
    device["displayName"]    = inputs.displayName;
    device["platform"]       = inputs.platform;
    out["device"]            = std::move(device);

    utilxx_base::Json runtime = utilxx_base::Json::object();
    runtime["id"]             = inputs.runtimeId;
    runtime["mode"]           = inputs.mode;
    runtime["startedAtMs"]    = inputs.startedAtMs;
    out["runtime"]            = std::move(runtime);

    out["port"] = inputs.port;
    utilxx_base::Json endpoints = utilxx_base::Json::array();
    for (const auto& path : inputs.endpoints) {
        endpoints.push_back(path);
    }
    out["endpoints"] = std::move(endpoints);
    out["help"]      = std::string{kRouteHelp};
    out["docs"]      = inputs.docs;
    return out;
}

} // namespace control
} // namespace agentxx
