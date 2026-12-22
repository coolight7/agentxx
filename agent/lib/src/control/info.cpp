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
    inputs.protocol    = identity.controlProtocol != 0 ? identity.controlProtocol
                                                       : kControlProtocolVersion;
    if (identity.appTypeId != 0) {
        inputs.appType = identity.appTypeId;
    }
    inputs.capabilities = identity.capabilities;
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

namespace {

utilxx_base::Json buildInfoJsonImpl(const InfoInputs& inputs, bool includeProcess) {
    utilxx_base::Json out = utilxx_base::Json::object();
    out["app"]            = inputs.app;
    out["appType"]        = inputs.appType;
    out["version"]        = inputs.version;
    out["commit"]         = inputs.commit;
    out["repo"]           = inputs.repo;
    out["protocol"]       = inputs.protocol;

    if (includeProcess) {
        utilxx_base::Json process = utilxx_base::Json::object();
        process["name"]           = executableName(inputs.exePath);
        process["path"]           = inputs.exePath;
        process["pid"]            = inputs.pid;
        out["process"]            = std::move(process);
    }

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

} // namespace

utilxx_base::Json buildInfoJson(const InfoInputs& inputs) {
    return buildInfoJsonImpl(inputs, true);
}

utilxx_base::Json buildPublicInfoJson(const InfoInputs& inputs) {
    return buildInfoJsonImpl(inputs, false);
}

utilxx_base::Json buildActiveJson(const InfoInputs& inputs) {
    utilxx_base::Json data = utilxx_base::Json::object();
    // 外部发现协议的固定字段: uid 恒 -1, lanServerType 与 acceptRemoteCtrl 恒 2
    data["clientId"]         = inputs.runtimeId;
    data["appType"]          = inputs.appType;
    data["version"]          = inputs.protocol;
    data["httpPort"]         = inputs.port;
    data["uid"]              = -1;
    data["name"]             = inputs.displayName;
    data["viewName"]         = inputs.displayName;
    data["platform"]         = inputs.platform;
    data["lanServerType"]    = 2;
    data["acceptRemoteCtrl"] = 2;
    data["runtimeId"]        = inputs.runtimeId;
    data["deviceId"]         = inputs.deviceId;
    data["mode"]             = inputs.mode;
    data["app"]              = inputs.app;
    data["appVersion"]       = inputs.version;
    data["startedAtMs"]      = inputs.startedAtMs;
    utilxx_base::Json capabilities = utilxx_base::Json::array();
    for (const auto& cap : inputs.capabilities) {
        capabilities.push_back(cap);
    }
    data["capabilities"] = std::move(capabilities);

    utilxx_base::Json body = utilxx_base::Json::object();
    body["code"]           = 2000;
    body["tip"]            = "";
    body["data"]           = std::move(data);
    return body;
}

} // namespace control
} // namespace agentxx
