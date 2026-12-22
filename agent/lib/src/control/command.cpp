#include "agentxx/control/command.h"

namespace agentxx {
namespace control {

std::string_view commandSafetyName(CommandSafety safety) {
    switch (safety) {
        case CommandSafety::Local:
            return "local";
        case CommandSafety::RemoteConfirm:
            return "remote_confirm";
        case CommandSafety::RemoteSafe:
            break;
    }
    return "remote_safe";
}

utilxx_base::Json CommandParam::toSchema() const {
    utilxx_base::Json schema = utilxx_base::Json::object();
    schema["type"]           = type;
    if (!summary.empty()) {
        schema["description"] = summary;
    }
    return schema;
}

CommandOutcome CommandOutcome::success(utilxx_base::Json data) {
    CommandOutcome outcome;
    outcome.ok   = true;
    outcome.data = std::move(data);
    return outcome;
}

CommandOutcome
    CommandOutcome::failure(std::string_view code, std::string message, std::string field) {
    CommandOutcome outcome;
    outcome.ok      = false;
    outcome.code    = std::string{code};
    outcome.message = std::move(message);
    outcome.field   = std::move(field);
    return outcome;
}

utilxx_base::Json CommandSpec::describe() const {
    utilxx_base::Json out = utilxx_base::Json::object();
    out["name"]            = name;
    out["summary"]         = summary;
    out["safety"]          = std::string{commandSafetyName(safety)};
    out["source"]          = source;
    // faces: 出口名清单 (位运算对外不可读, 直接给名字)
    utilxx_base::Json facesJson = utilxx_base::Json::array();
    if (hasFace(CommandFace::Http)) {
        facesJson.push_back("http");
    }
    if (hasFace(CommandFace::Mcp)) {
        facesJson.push_back("mcp");
    }
    if (hasFace(CommandFace::Ffi)) {
        facesJson.push_back("ffi");
    }
    if (hasFace(CommandFace::Plugin)) {
        facesJson.push_back("plugin");
    }
    out["faces"]           = std::move(facesJson);
    out["defaultTimeoutMs"] = defaultTimeoutMs;
    out["allowPluginLocal"] = allowPluginLocal;
    out["params"]          = paramsSchema();
    return out;
}

utilxx_base::Json CommandSpec::paramsSchema() const {
    utilxx_base::Json properties = utilxx_base::Json::object();
    utilxx_base::Json required   = utilxx_base::Json::array();
    for (const auto& param : params) {
        properties[param.name] = param.toSchema();
        if (param.required) {
            required.push_back(param.name);
        }
    }
    utilxx_base::Json schema = utilxx_base::Json::object();
    schema["type"]            = "object";
    schema["properties"]      = std::move(properties);
    if (!required.empty()) {
        schema["required"] = std::move(required);
    }
    return schema;
}

bool validateCommandArgs(
    const CommandSpec&       spec,
    const utilxx_base::Json& args,
    std::string&             code,
    std::string&             message,
    std::string&             field
) {
    if (!args.is_null() && !args.is_object()) {
        code    = std::string{CommandError::InvalidArgs};
        message = "参数必须是 JSON 对象";
        field   = {};
        return false;
    }
    for (const auto& param : spec.params) {
        auto it = args.is_object() ? args.find(param.name) : args.end();
        const bool present = args.is_object() && it != args.end() && !it->is_null();
        if (!present) {
            if (param.required) {
                code    = std::string{CommandError::InvalidArgs};
                message = "缺少必填参数";
                field   = param.name;
                return false;
            }
            continue;
        }
        bool typeOk = false;
        if (param.type == "string") {
            typeOk = it->is_string();
        } else if (param.type == "integer") {
            typeOk = it->is_number();
        } else if (param.type == "boolean") {
            typeOk = it->is_boolean();
        } else if (param.type == "object") {
            typeOk = it->is_object();
        } else if (param.type == "array") {
            typeOk = it->is_array();
        } else {
            typeOk = true;
        }
        if (!typeOk) {
            code    = std::string{CommandError::InvalidArgs};
            message = "参数类型不符, 期望 " + param.type;
            field   = param.name;
            return false;
        }
    }
    return true;
}

utilxx_base::Json makeCliEnvelope(
    std::string_view      cmd,
    std::string_view      runtimeId,
    int64_t               elapsedMs,
    const CommandOutcome& outcome
) {
    utilxx_base::Json out = utilxx_base::Json::object();
    out["ok"]              = outcome.ok;
    out["cmd"]             = std::string{cmd};
    out["runtimeId"]       = std::string{runtimeId};
    out["elapsedMs"]       = elapsedMs;
    if (outcome.ok) {
        out["data"] = outcome.data.is_null() ? utilxx_base::Json::object() : outcome.data;
    } else {
        utilxx_base::Json error = utilxx_base::Json::object();
        error["code"]           = outcome.code.empty() ? std::string{CommandError::Internal}
                                                       : outcome.code;
        error["message"]        = outcome.message;
        if (!outcome.field.empty()) {
            error["field"] = outcome.field;
        }
        out["error"] = std::move(error);
    }
    return out;
}

} // namespace control
} // namespace agentxx
