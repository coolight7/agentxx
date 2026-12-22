#pragma once
// JSON-RPC 2.0 公共工具: 错误码、请求解析、响应组装与 HTTP 输出。
// A2A、ACP、MCP 三个协议服务端共用这一份实现。

#include "utilxx/http_server.h"
#include "utilxx_base/json.h"
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace agentxx {
namespace protocol {

// JSON-RPC 统一错误码 (MCP/A2A/ACP 共用)
inline constexpr int kJsonRpcParseError     = -32700;
inline constexpr int kJsonRpcInvalidRequest = -32600;
inline constexpr int kJsonRpcMethodNotFound = -32601;
inline constexpr int kJsonRpcInvalidParams  = -32602;
inline constexpr int kJsonRpcInternalError  = -32603;

/// 一次 JSON-RPC 调用的请求字段与响应构造入口。
/// 各协议服务端只负责方法分派与路由, 请求校验和响应格式都在这里处理。
class JsonRpcSession {
public:
    using Json = utilxx_base::Json;

    /// 请求对 `jsonrpc` 字段的要求。
    enum class VersionPolicy {
        Required, ///< 必须为字符串 "2.0" (A2A / ACP)
        Optional, ///< 可以省略; 出现时接受 "2.0" 或数字 2.0 (MCP 兼容旧客户端)
    };

    /// 从请求对象取出的公共字段。
    struct Request {
        Json        id     = nullptr;
        Json        params = Json::object();
        std::string method;
        /// 请求对象里是否有 `id` 字段 (不判断是否为 null)
        bool        hasId = false;
    };

    /// 校验并解析请求对象。失败时返回 nullopt, 并把可直接返回的错误响应写入 error。
    static std::optional<Request>
        parseRequest(const Json& value, VersionPolicy policy, Json& error) {
        if (!value.is_object()) {
            error = errorResponse(
                nullptr,
                errorBody(kJsonRpcInvalidRequest, "Request must be a JSON object")
            );
            return std::nullopt;
        }

        const bool hasVersion = value.contains("jsonrpc");
        if (policy == VersionPolicy::Required) {
            if (!hasVersion || !isStringVersion(value["jsonrpc"])) {
                error = errorResponse(
                    value.contains("id") ? value["id"] : Json(nullptr),
                    errorBody(
                        kJsonRpcInvalidRequest,
                        "Invalid Request: jsonrpc must be \"2.0\""
                    )
                );
                return std::nullopt;
            }
        } else if (hasVersion && !isCompatibleVersion(value["jsonrpc"])) {
            error = errorResponse(
                value.contains("id") ? value["id"] : Json(nullptr),
                errorBody(kJsonRpcInvalidRequest, "Unsupported JSON-RPC version")
            );
            return std::nullopt;
        }

        Request req;
        req.hasId = value.contains("id");
        if (req.hasId) {
            req.id = value["id"];
        }
        req.method = value.value("method", std::string{});
        req.params = value.contains("params") ? value["params"] : Json::object();
        return req;
    }

    /// 请求对象是否带有效的 JSON-RPC 2.0 版本字段。
    static bool isStringVersion(const Json& value) {
        return value.is_string() && value.get<std::string>() == "2.0";
    }

    static bool isCompatibleVersion(const Json& value) {
        if (isStringVersion(value)) {
            return true;
        }
        return value.is_number() && value.get<double>() == 2.0;
    }

    /// 构造成功响应。
    static Json success(const Json& id, Json result) {
        Json resp;
        resp["jsonrpc"] = "2.0";
        resp["id"]      = id;
        resp["result"]  = std::move(result);
        return resp;
    }

    /// 构造 error 字段本身 (不含 jsonrpc / id 外层)。
    static Json errorBody(
        int                code,
        std::string_view   message,
        std::optional<Json> data = {}
    ) {
        Json err;
        err["code"]    = code;
        err["message"] = std::string(message);
        if (data) {
            err["data"] = *data;
        }
        return err;
    }

    /// 用现成的 error 字段构造错误响应。
    static Json errorResponse(const Json& id, Json error) {
        Json resp;
        resp["jsonrpc"] = "2.0";
        resp["id"]      = id;
        resp["error"]   = std::move(error);
        return resp;
    }

    /// 构造带错误码与消息的错误响应。
    static Json error(
        const Json&        id,
        int                code,
        std::string_view   message,
        std::optional<Json> data = {}
    ) {
        return errorResponse(id, errorBody(code, message, std::move(data)));
    }

    /// 解析 JSON 文本失败时的标准错误响应。
    static Json parseError(std::string_view detail = {}) {
        std::string msg = "Parse error";
        if (!detail.empty()) {
            msg += ": ";
            msg += detail;
        }
        return error(nullptr, kJsonRpcParseError, msg);
    }

    static Json invalidRequest(std::string_view message = "Invalid Request") {
        return error(nullptr, kJsonRpcInvalidRequest, message);
    }

    static Json methodNotFound(const Json& id, std::string_view method) {
        return error(id, kJsonRpcMethodNotFound, "Method not found: " + std::string(method));
    }

    static Json invalidParams(const Json& id, std::string_view detail) {
        return error(id, kJsonRpcInvalidParams, "Invalid params: " + std::string(detail));
    }

    static Json internalError(const Json& id, std::string_view detail) {
        return error(id, kJsonRpcInternalError, "Internal error: " + std::string(detail));
    }

    /// 把 JSON 响应写入 HTTP 响应。
    static void writeHttp(
        utilxx::HttpServer::Response& resp,
        boost::beast::http::status    status,
        const Json&                   body
    ) {
        resp.result(status);
        resp.set(boost::beast::http::field::content_type, "application/json");
        resp.body() = body.dump();
        resp.prepare_payload();
    }
};

} // namespace protocol

// 兼容别名
namespace server = protocol;

} // namespace agentxx
