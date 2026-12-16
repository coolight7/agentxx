/// 附件两个功能埋点的请求 / 结果编解码与点声明
///
/// 载荷形状见 `agentxx/feature/points_media.h`; 这里只做 JSON 与强类型之间的转换,
/// 以及把"点 id / 超时 / 是否对插件开放"写在一处。
#include "agentxx/feature/points_media.h"

#include "agentxx/feature/points.h"
#include "agentxx/feature/registry.h"
#include "agentxx/util/exception.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"

namespace agentxx {
namespace feature {

namespace {

utilxx_base::Json toStringArray(const std::vector<std::string>& items) {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& item : items) {
        arr.push_back(item);
    }
    return arr;
}

std::vector<std::string> readStringArray(const utilxx_base::Json& json) {
    std::vector<std::string> out;
    if (!json.is_array()) {
        return out;
    }
    for (const auto& item : json) {
        if (item.is_string()) {
            out.push_back(item.get<std::string>());
        }
    }
    return out;
}

std::string readString(const utilxx_base::Json& json, std::string_view key) {
    const auto it = json.find(std::string{key});
    if (it == json.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

int64_t readInt(const utilxx_base::Json& json, std::string_view key) {
    const auto it = json.find(std::string{key});
    if (it == json.end() || !it->is_number()) {
        return 0;
    }
    return it->get<int64_t>();
}

} // namespace

// ==================== media.prepare ====================

std::string Codec<MediaPrepareRequest>::toJson(const MediaPrepareRequest& req) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["agentId"]        = req.agentId;
    json["sessionId"]      = req.sessionId;
    json["model"]          = req.model;
    json["purpose"]        = req.purpose;
    json["provider"]       = utilxx_base::Json{{"kind", req.providerKind}};

    utilxx_base::Json accept = utilxx_base::Json::object();
    if (!req.accept.image.empty()) {
        accept["image"] = toStringArray(req.accept.image);
    }
    if (!req.accept.audio.empty()) {
        accept["audio"] = toStringArray(req.accept.audio);
    }
    if (!req.accept.video.empty()) {
        accept["video"] = toStringArray(req.accept.video);
    }
    json["accept"] = std::move(accept);
    json["limits"] = utilxx_base::Json{{"max_bytes", req.maxBytes}};
    // 附件只带元数据与路径: dataUrl 由调用方清空 (载荷上限 8MB, 放不下附件字节)
    json["attachment"] = req.attachment.toJson();
    return json.dump();
}

std::optional<MediaPrepareRequest> Codec<MediaPrepareRequest>::fromJson(std::string_view text) {
    return utilxx_base::catchError<std::optional<MediaPrepareRequest>>(
        [&]() -> std::optional<MediaPrepareRequest> {
            const auto json = utilxx_base::Json::parse(text);
            if (!json.is_object()) {
                return std::nullopt;
            }
            MediaPrepareRequest req;
            req.agentId      = readString(json, "agentId");
            req.sessionId    = readString(json, "sessionId");
            req.model        = readString(json, "model");
            req.purpose      = readString(json, "purpose");
            if (const auto it = json.find("provider"); it != json.end() && it->is_object()) {
                req.providerKind = readString(*it, "kind");
            }
            if (const auto it = json.find("accept"); it != json.end() && it->is_object()) {
                if (const auto sub = it->find("image"); sub != it->end()) {
                    req.accept.image = readStringArray(*sub);
                }
                if (const auto sub = it->find("audio"); sub != it->end()) {
                    req.accept.audio = readStringArray(*sub);
                }
                if (const auto sub = it->find("video"); sub != it->end()) {
                    req.accept.video = readStringArray(*sub);
                }
            }
            if (const auto it = json.find("limits"); it != json.end() && it->is_object()) {
                req.maxBytes = static_cast<uint64_t>(readInt(*it, "max_bytes"));
            }
            if (const auto it = json.find("attachment"); it != json.end()) {
                req.attachment = agentxx::agent::MediaAttachment::fromJson(*it);
            }
            return req;
        },
        [](std::string errmsg) -> std::optional<MediaPrepareRequest> {
            XX_LOGW("feature point: attachment prepare request decode failed: {}", errmsg);
            return std::nullopt;
        }
    );
}

std::string Codec<MediaPrepareValue>::toJson(const MediaPrepareValue& value) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["action"]         = value.action.empty() ? std::string{"use"} : value.action;
    if (!value.path.empty()) {
        json["path"] = value.path;
    }
    if (!value.url.empty()) {
        json["url"] = value.url;
    }
    if (!value.mimeType.empty()) {
        json["mime_type"] = value.mimeType;
    }
    if (value.sizeBytes > 0) {
        json["size_bytes"] = value.sizeBytes;
    }
    if (!value.reason.empty()) {
        json["reason"] = value.reason;
    }
    return json.dump();
}

std::optional<MediaPrepareValue> Codec<MediaPrepareValue>::fromJson(std::string_view text) {
    return utilxx_base::catchError<std::optional<MediaPrepareValue>>(
        [&]() -> std::optional<MediaPrepareValue> {
            const auto json = utilxx_base::Json::parse(text);
            if (!json.is_object()) {
                return std::nullopt;
            }
            MediaPrepareValue value;
            value.action = readString(json, "action");
            if (value.action.empty()) {
                value.action = "use";
            }
            value.path      = readString(json, "path");
            value.url       = readString(json, "url");
            value.mimeType  = readString(json, "mime_type");
            value.reason    = readString(json, "reason");
            value.sizeBytes = static_cast<uint64_t>(readInt(json, "size_bytes"));
            return value;
        },
        [](std::string errmsg) -> std::optional<MediaPrepareValue> {
            XX_LOGW("feature point: attachment prepare result decode failed: {}", errmsg);
            return std::nullopt;
        }
    );
}

// ==================== media.detect ====================

std::string Codec<MediaDetectRequest>::toJson(const MediaDetectRequest& req) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["agentId"]        = req.agentId;
    json["path_or_url"]    = req.pathOrUrl;
    json["declared"]       = utilxx_base::Json{
              {"type", req.declared.type},
              {"mime_type", req.declared.mimeType},
              {"display_name", req.declared.displayName},
    };
    return json.dump();
}

std::optional<MediaDetectRequest> Codec<MediaDetectRequest>::fromJson(std::string_view text) {
    return utilxx_base::catchError<std::optional<MediaDetectRequest>>(
        [&]() -> std::optional<MediaDetectRequest> {
            const auto json = utilxx_base::Json::parse(text);
            if (!json.is_object()) {
                return std::nullopt;
            }
            MediaDetectRequest req;
            req.agentId   = readString(json, "agentId");
            req.pathOrUrl = readString(json, "path_or_url");
            if (const auto it = json.find("declared"); it != json.end() && it->is_object()) {
                req.declared.type        = readString(*it, "type");
                req.declared.mimeType    = readString(*it, "mime_type");
                req.declared.displayName = readString(*it, "display_name");
            }
            if (req.pathOrUrl.empty()) {
                return std::nullopt;
            }
            return req;
        },
        [](std::string errmsg) -> std::optional<MediaDetectRequest> {
            XX_LOGW("feature point: attachment detect request decode failed: {}", errmsg);
            return std::nullopt;
        }
    );
}

std::string Codec<MediaDetectValue>::toJson(const MediaDetectValue& value) {
    utilxx_base::Json json = utilxx_base::Json::object();
    if (!value.type.empty()) {
        json["type"] = value.type;
    }
    if (!value.mimeType.empty()) {
        json["mime_type"] = value.mimeType;
    }
    if (!value.format.empty()) {
        json["format"] = value.format;
    }
    if (value.width > 0) {
        json["width"] = value.width;
    }
    if (value.height > 0) {
        json["height"] = value.height;
    }
    if (value.durationMs > 0) {
        json["duration_ms"] = value.durationMs;
    }
    return json.dump();
}

std::optional<MediaDetectValue> Codec<MediaDetectValue>::fromJson(std::string_view text) {
    return utilxx_base::catchError<std::optional<MediaDetectValue>>(
        [&]() -> std::optional<MediaDetectValue> {
            const auto json = utilxx_base::Json::parse(text);
            if (!json.is_object()) {
                return std::nullopt;
            }
            MediaDetectValue value;
            value.type       = readString(json, "type");
            value.mimeType   = readString(json, "mime_type");
            value.format     = readString(json, "format");
            value.width      = readInt(json, "width");
            value.height     = readInt(json, "height");
            value.durationMs = readInt(json, "duration_ms");
            if (value.type.empty() && value.mimeType.empty()) {
                return std::nullopt; // 什么都没认出来: 按没意见处理
            }
            return value;
        },
        [](std::string errmsg) -> std::optional<MediaDetectValue> {
            XX_LOGW("feature point: attachment detect result decode failed: {}", errmsg);
            return std::nullopt;
        }
    );
}

// ==================== 点声明 ====================

MediaPoints registerMediaPoints(Registry& registry) {
    MediaPoints out;

    PointOptions prepareOpts;
    prepareOpts.title         = "附件格式准备";
    prepareOpts.depict        = "附件投递前按目标格式转换 (插件实现; 没有插件时原样发送)";
    prepareOpts.callable      = false;
    prepareOpts.pluginFace    = true;
    prepareOpts.cache         = CacheMode::None;
    prepareOpts.implTimeoutMs = 30000; // 音视频转码可能几十秒, 到点按没意见继续
    out.prepare               = &registry.provide<MediaPrepareRequest, MediaPrepareValue>(
        points::kMediaPrepare,
        std::move(prepareOpts),
        [](const MediaPrepareRequest& req) {
            // 身份只用于同一身份的并发去重 (本点不缓存值)
            return fmt::format(
                "{}|{}|{}|{}",
                req.attachment.pathOrUrl,
                req.attachment.sizeBytes,
                req.attachment.mimeType,
                req.purpose
            );
        }
    );

    PointOptions detectOpts;
    detectOpts.title         = "附件类型识别";
    detectOpts.depict        = "按内容识别附件的类型与 MIME (插件实现; 没有插件时按扩展名判断)";
    detectOpts.callable      = false;
    detectOpts.pluginFace    = true;
    detectOpts.cache         = CacheMode::None;
    detectOpts.implTimeoutMs = 10000;
    out.detect               = &registry.provide<MediaDetectRequest, MediaDetectValue>(
        points::kMediaDetect,
        std::move(detectOpts),
        [](const MediaDetectRequest& req) {
            return fmt::format("{}|{}", req.pathOrUrl, req.declared.mimeType);
        }
    );

    return out;
}

} // namespace feature
} // namespace agentxx
