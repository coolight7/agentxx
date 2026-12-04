#include "agentxx/control/cli_description.h"

namespace agentxx {
namespace control {

namespace {

/// 命令能回的失败原因, 与 `/help?topic=cli` 列出的同一份
inline constexpr std::string_view kErrorCodes[] = {
    CommandError::UnknownCmd,
    CommandError::InvalidArgs,
    CommandError::NotReady,
    CommandError::SessionNotFound,
    CommandError::TurnBusy,
    CommandError::PermissionDenied,
    CommandError::Timeout,
    CommandError::Canceled,
    CommandError::RateLimited,
    CommandError::Internal,
    CommandError::Unsupported,
};

} // namespace

utilxx_base::Json buildCliDescription(
    const CliDescriptionInputs& inputs,
    const CommandRegistry&      commands
) {
    utilxx_base::Json out  = utilxx_base::Json::object();
    out["ok"]              = true;
    out["app"]             = inputs.app;
    out["appVersion"]      = inputs.appVersion;
    out["runtimeId"]       = inputs.runtimeId;
    out["controlProtocol"] = inputs.controlProtocol;
    out["ready"]           = inputs.ready;
    out["port"]            = inputs.port;
    out["commandCount"]    = static_cast<int>(commands.size());
    out["commands"]        = commands.describeAll();
    // 人读的细节在这里; 自描述本身只声明"能怎么调"
    out["help"] = std::string{kRouteHelp} + "?topic=cli";

    utilxx_base::Json endpoints = utilxx_base::Json::object();
    endpoints["ping"]           = std::string{kRouteCliPing};
    endpoints["list"]           = std::string{kRouteCliList};
    endpoints["stream"]         = std::string{kRouteCliStream};
    endpoints["mcp"]            = std::string{kRouteMcp};
    endpoints["info"]           = std::string{kRouteInfo};
    endpoints["help"]           = std::string{kRouteHelp};
    out["endpoints"]            = std::move(endpoints);

    // 三种请求体各写一个最小可用的形状, 调用方照抄改参数即可
    utilxx_base::Json requests = utilxx_base::Json::array();
    requests.push_back(
        R"({"cmd":"<命令名>","args":{},"sessionId":"...","timeoutMs":30000})"
    );
    requests.push_back(R"({"argv":["--cmd","<命令名>","--args","{}"]})");
    requests.push_back(R"({"uri":"agentxx://send/?text=hello"})");
    out["requests"] = std::move(requests);

    utilxx_base::Json codes = utilxx_base::Json::array();
    for (const auto code : kErrorCodes) {
        codes.push_back(std::string{code});
    }
    out["errorCodes"] = std::move(codes);
    return out;
}

} // namespace control
} // namespace agentxx
