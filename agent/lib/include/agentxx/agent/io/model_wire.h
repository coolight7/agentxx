#pragma once

#include "agentxx/agent/config.h"
#include "agentxx/agent/io/wire_messages.h"
#include "utilxx_base/json.h"
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {
namespace io {

/// 模型配置 + 会话地址 → 线消息 `model_add` (客户端表单取值)
/// - 放在本头 (而不是 wire_protocol.h): 线协议编解码不依赖配置模型,
///   只有需要填写/读取模型配置的调用方 (客户端 TUI、服务端模型注册) 才包含
inline WireModelAdd
    modelAddOfConfig(std::string_view agentId, std::string_view sessionId, const ModelConfig& mc) {
    WireModelAdd m;
    m.agentId                  = std::string{agentId};
    m.sessionId                = std::string{sessionId};
    m.name                     = mc.name;
    m.modelType                = mc.type;
    m.baseUrl                  = mc.baseUrl;
    m.apiPath                  = mc.apiPath;
    m.apiKey                   = mc.apiKey;
    m.modelName                = mc.modelName;
    m.modelContextMaxToken     = mc.modelContextMaxToken;
    m.maxConcurrentConnections = mc.maxConcurrentConnections;
    m.connectTimeoutSeconds    = mc.connectTimeoutSeconds;
    m.readChunkTimeoutSeconds  = mc.readChunkTimeoutSeconds;
    m.sslVerify = mc.sslVerify.has_value() ? (*mc.sslVerify ? int8_t{1} : int8_t{0}) : int8_t{-1};
    m.sendThinking            = mc.sendThinking;
    m.requestReasoningSummary = mc.requestReasoningSummary;
    m.imageInput              = mc.imageInput;
    m.audioInput              = mc.audioInput;
    m.videoInput              = mc.videoInput;
    m.extraApiConfig          = mc.extraConfig;
    if (!mc.extraHeaders.empty()) {
        utilxx_base::Json headers = utilxx_base::Json::object();
        for (const auto& [k, v] : mc.extraHeaders) {
            headers[k] = v;
        }
        m.extraHeaders = std::move(headers);
    }
    return m;
}

/// 线消息 → 模型配置 (服务端校验/注册/写盘前的取值; 空值按默认值补齐)
inline ModelConfig modelConfigOfModelAdd(const WireModelAdd& m) {
    ModelConfig mc;
    mc.name                     = m.name;
    mc.type                     = m.modelType.empty() ? std::string{"openai"} : m.modelType;
    mc.baseUrl                  = m.baseUrl;
    mc.apiPath                  = m.apiPath;
    mc.apiKey                   = m.apiKey.empty() ? std::string{"EMPTY"} : m.apiKey;
    mc.modelName                = m.modelName;
    mc.modelContextMaxToken     = static_cast<size_t>(m.modelContextMaxToken);
    mc.maxConcurrentConnections = static_cast<size_t>(m.maxConcurrentConnections);
    mc.connectTimeoutSeconds    = m.connectTimeoutSeconds;
    mc.readChunkTimeoutSeconds  = m.readChunkTimeoutSeconds;
    if (m.sslVerify == 0 || m.sslVerify == 1) {
        mc.sslVerify = (m.sslVerify == 1);
    }
    mc.sendThinking            = m.sendThinking;
    mc.requestReasoningSummary = m.requestReasoningSummary;
    mc.imageInput              = m.imageInput;
    mc.audioInput              = m.audioInput;
    mc.videoInput              = m.videoInput;
    mc.extraConfig             = m.extraApiConfig;
    if (m.extraHeaders.is_object()) {
        for (const auto& [k, v] : m.extraHeaders.items()) {
            if (v.is_string()) {
                mc.extraHeaders[k] = v.get<std::string>();
            }
        }
    }
    return mc;
}

} // namespace io
} // namespace agent
} // namespace agentxx
