#include "mediaxx_attachment.h"

#include "mediaxx_ops.h"

#include "utilxx_base/json.h"
#include "utilxx_base/string_util.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace agentxx_mediaxx {

namespace {

/// 该类型的默认接受格式 (请求里没给 `accept` 时用)
std::vector<std::string_view> defaultTargets(std::string_view type) {
    if (type == "image") {
        return {"image/png", "image/jpeg", "image/webp", "image/gif"};
    }
    if (type == "audio") {
        return {"audio/wav", "audio/mpeg"};
    }
    // 视频没有统一要求: 网关各自约定, 默认不动
    return {};
}

/// 目标 MIME 对应的 ffmpeg 封装格式名与文件后缀
std::string_view formatForMime(std::string_view mime) {
    if (mime == "image/png") {
        return "png";
    }
    if (mime == "image/jpeg") {
        return "mjpeg";
    }
    if (mime == "image/webp") {
        return "webp";
    }
    if (mime == "image/gif") {
        return "gif";
    }
    if (mime == "audio/wav") {
        return "wav";
    }
    if (mime == "audio/mpeg") {
        return "mp3";
    }
    if (mime == "video/mp4") {
        return "mp4";
    }
    if (mime == "video/webm") {
        return "webm";
    }
    return {};
}

std::string_view extensionForFormat(std::string_view format) {
    if (format == "png") {
        return ".png";
    }
    if (format == "mjpeg") {
        return ".jpg";
    }
    if (format == "webp") {
        return ".webp";
    }
    if (format == "gif") {
        return ".gif";
    }
    if (format == "wav") {
        return ".wav";
    }
    if (format == "mp3") {
        return ".mp3";
    }
    if (format == "mp4") {
        return ".mp4";
    }
    if (format == "webm") {
        return ".webm";
    }
    return ".bin";
}

/// 从目标列表里挑一个能转的 (按列表顺序; 先看偏好顺序再看列表)
std::string pickTarget(
    std::string_view                                  type,
    const std::vector<std::string>&                   targets
) {
    // 偏好顺序: 图片先 png (无损、体积可控), 音频先 mp3 (兼容性最好)
    std::vector<std::string_view> preferred;
    if (type == "image") {
        preferred = {"image/png", "image/jpeg", "image/webp", "image/gif"};
    } else if (type == "audio") {
        preferred = {"audio/mpeg", "audio/wav"};
    } else if (type == "video") {
        preferred = {"video/mp4", "video/webm"};
    }
    for (const auto candidate : preferred) {
        for (const auto& target : targets) {
            if (target == candidate && !formatForMime(target).empty()) {
                return target;
            }
        }
    }
    return {};
}

bool contains(const std::vector<std::string>& items, std::string_view value) {
    for (const auto& item : items) {
        if (item == value) {
            return true;
        }
    }
    return false;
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

/// 转换结果的输出位置
///
/// - 会话临时目录 (`{sessionTempDir}/plugins/agentxx_mediaxx/attachment/`) 随会话目录一起清,
///   不需要自己删旧文件: 转换结果只被主程序读一次, 读完就没人再用;
/// - 没拿到临时目录 (旧主程序 / 嵌入场景) 时退回 `{dataDir}/cache/attachment/`。
std::string makeOutputPath(
    std::string_view sessionTempDir,
    std::string_view dataDir,
    std::string_view format,
    std::atomic<std::uint64_t>& convertSeq
) {
    std::error_code       ec;
    std::filesystem::path dir;
    if (!sessionTempDir.empty()) {
        dir = utilxx_base::utf8ToPath(std::string{sessionTempDir}) / "plugins" / "agentxx_mediaxx"
            / "attachment";
    } else if (!dataDir.empty()) {
        dir = utilxx_base::utf8ToPath(std::string{dataDir}) / "cache" / "attachment";
    } else {
        return {};
    }
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return {};
    }
    const auto        seq   = convertSeq.fetch_add(1, std::memory_order_relaxed);
    const auto        now   = std::chrono::system_clock::now().time_since_epoch();
    const auto        stamp = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
    const std::string name  = std::to_string(stamp) + "-" + std::to_string(seq)
                            + std::string{extensionForFormat(format)};
    return utilxx_base::pathToUtf8Generic(dir / utilxx_base::utf8ToPath(name));
}

/// 回答 JSON: `{"value": {...}}`
std::string valueAnswer(utilxx_base::Json value) {
    utilxx_base::Json answer = utilxx_base::Json::object();
    answer["value"]          = std::move(value);
    return answer.dump();
}

/// 请求体: 主程序发的载荷是 `{"point":…, "request":…}`; 也接受直接给请求对象
utilxx_base::Json requestOf(const utilxx_base::Json& payload) {
    if (const auto it = payload.find("request"); it != payload.end() && it->is_object()) {
        return *it;
    }
    return payload;
}

/// 从 ffprobe 的 `format_name` 与流类型推 MIME
std::string mimeFromProbe(std::string_view formatName, std::string_view codecType) {
    // 容器名可能是逗号列表 (`mov,mp4,m4a,3gp,3g2,mj2`), 取第一项
    auto first = formatName;
    if (const auto comma = first.find(','); comma != std::string_view::npos) {
        first = first.substr(0, comma);
    }
    if (first.ends_with("_pipe")) {
        first.remove_suffix(5);
    }
    if (first == "png" || first == "apng") {
        return "image/png";
    }
    if (first == "jpeg" || first == "mjpeg" || first == "jpg") {
        return "image/jpeg";
    }
    if (first == "gif") {
        return "image/gif";
    }
    if (first == "webp") {
        return "image/webp";
    }
    if (first == "bmp") {
        return "image/bmp";
    }
    if (first == "tiff") {
        return "image/tiff";
    }
    if (first == "wav") {
        return "audio/wav";
    }
    if (first == "mp3") {
        return "audio/mpeg";
    }
    if (first == "ogg") {
        return "audio/ogg";
    }
    if (first == "flac") {
        return "audio/flac";
    }
    if (first == "aac") {
        return "audio/aac";
    }
    if (first == "mov" || first == "mp4" || first == "m4a") {
        return codecType == "audio" ? "audio/mp4" : "video/mp4";
    }
    if (first == "matroska" || first == "webm") {
        return codecType == "audio" ? "audio/webm" : "video/webm";
    }
    if (first == "avi") {
        return codecType == "audio" ? "audio/x-msvideo" : "video/x-msvideo";
    }
    return {};
}

} // namespace

std::string prepareAttachmentValue(
    MediaxxLibrary&  library,
    std::string_view dataDir,
    std::string_view sessionTempDir,
    std::string_view payloadJson,
    std::atomic<std::uint64_t>& convertSeq
) {
    utilxx_base::Json payload;
    try {
        payload = utilxx_base::Json::parse(std::string{payloadJson});
    } catch (const std::exception&) {
        return "{}";
    }
    if (!payload.is_object()) {
        return "{}";
    }
    const auto request = requestOf(payload);

    const auto attachment = [&]() {
        const auto it = request.find("attachment");
        return (it != request.end() && it->is_object()) ? *it : utilxx_base::Json::object();
    }();
    const std::string input = readString(attachment, "path_or_url");
    const std::string mime  = readString(attachment, "mime_type");
    const std::string type  = readString(attachment, "type");
    if (input.empty() || type.empty()) {
        return "{}";
    }
    if (nullptr == library.executeFfmpeg) {
        return "{}"; // 库没准备好: 没意见, 主程序按原样发送
    }

    // 目标格式: 请求给了就用给的, 没给用本插件的默认表
    std::vector<std::string> targets;
    if (const auto it = request.find("accept"); it != request.end() && it->is_object()) {
        if (const auto sub = it->find(type); sub != it->end()) {
            targets = readStringArray(*sub);
        }
    }
    if (targets.empty()) {
        for (const auto candidate : defaultTargets(type)) {
            targets.emplace_back(candidate);
        }
    }
    if (targets.empty()) {
        return "{}";
    }
    if (contains(targets, mime)) {
        return "{}"; // 已经是上游接受的格式
    }
    const std::string targetMime = pickTarget(type, targets);
    if (targetMime.empty()) {
        return "{}";
    }
    const auto format = formatForMime(targetMime);
    if (format.empty()) {
        return "{}";
    }

    // 输出文件: 优先写会话临时目录 (随会话清理), 没拿到时退回插件数据目录
    const std::string output = makeOutputPath(sessionTempDir, dataDir, format, convertSeq);
    if (output.empty()) {
        return "{}";
    }

    std::vector<std::string> args{"-loglevel", "error", "-i", input, "-y"};
    if (type == "audio") {
        args.emplace_back("-vn");
    }
    args.emplace_back(output);
    FftoolsRequest fftools;
    fftools.args           = std::move(args);
    fftools.maxOutputChars = 2000;
    const auto outcome     = runFftools(library, true, fftools);
    if (!outcome.ok) {
        std::error_code ec;
        std::filesystem::remove(utilxx_base::utf8ToPath(output), ec);
        return "{}";
    }

    std::error_code ec;
    const auto      size = std::filesystem::file_size(utilxx_base::utf8ToPath(output), ec);
    if (ec || size == 0) {
        std::error_code removeEc;
        std::filesystem::remove(utilxx_base::utf8ToPath(output), removeEc);
        return "{}";
    }
    // 单文件上限由主程序给: 转出来更大就没意义, 交回主程序按原样处置
    const auto limits = [&]() {
        const auto it = request.find("limits");
        return (it != request.end() && it->is_object()) ? *it : utilxx_base::Json::object();
    }();
    const auto maxBytesIt = limits.find("max_bytes");
    if (maxBytesIt != limits.end() && maxBytesIt->is_number()) {
        // max_bytes 可能是负数或小数: 统一按 double 读, 非正数当没给上限
        double maxBytes = 0.0;
        try {
            maxBytes = maxBytesIt->get<double>();
        } catch (...) {
            maxBytes = 0.0;
        }
        if (maxBytes > 0.0 && static_cast<double>(size) > maxBytes) {
            std::error_code removeEc;
            std::filesystem::remove(utilxx_base::utf8ToPath(output), removeEc);
            return "{}";
        }
    }

    utilxx_base::Json value = utilxx_base::Json::object();
    value["action"]         = "replace";
    value["path"]           = output;
    value["mime_type"]      = targetMime;
    value["size_bytes"]     = size;
    return valueAnswer(std::move(value));
}

std::string detectAttachmentValue(MediaxxLibrary& library, std::string_view payloadJson) {
    utilxx_base::Json payload;
    try {
        payload = utilxx_base::Json::parse(std::string{payloadJson});
    } catch (const std::exception&) {
        return "{}";
    }
    if (!payload.is_object()) {
        return "{}";
    }
    const auto        request = requestOf(payload);
    const std::string input   = readString(request, "path_or_url");
    if (input.empty() || nullptr == library.executeFfprobe) {
        return "{}";
    }

    FftoolsRequest probe;
    probe.args = {
        "-v",
        "error",
        "-show_entries",
        "format=format_name,duration:stream=codec_type,codec_name,width,height",
        "-of",
        "json",
        input,
    };
    probe.maxOutputChars = 8000;
    const auto outcome   = runFftools(library, false, probe);
    if (!outcome.ok) {
        return "{}";
    }

    utilxx_base::Json result;
    try {
        result = utilxx_base::Json::parse(outcome.text);
    } catch (const std::exception&) {
        return "{}";
    }
    // runFftools 的结果把 ffprobe 的 stdout 放在 `stdout` 字段里 (JSON 文本)
    const std::string stdoutText = readString(result, "stdout");
    if (stdoutText.empty()) {
        return "{}";
    }
    utilxx_base::Json probeJson;
    try {
        probeJson = utilxx_base::Json::parse(stdoutText);
    } catch (const std::exception&) {
        return "{}";
    }

    std::string codecType;
    std::string formatName;
    int64_t     width      = 0;
    int64_t     height     = 0;
    int64_t     durationMs = 0;
    if (const auto it = probeJson.find("format"); it != probeJson.end() && it->is_object()) {
        formatName = readString(*it, "format_name");
        const auto durationIt = it->find("duration");
        if (durationIt != it->end() && durationIt->is_string()) {
            const std::string secondsText = durationIt->get<std::string>();
            char*             end         = nullptr;
            const double      seconds     = std::strtod(secondsText.c_str(), &end);
            if (end != nullptr && end != secondsText.c_str()) {
                durationMs = static_cast<int64_t>(seconds * 1000.0);
            }
        }
    }
    if (const auto it = probeJson.find("streams"); it != probeJson.end() && it->is_array()) {
        for (const auto& stream : *it) {
            if (!stream.is_object()) {
                continue;
            }
            const std::string streamType = readString(stream, "codec_type");
            if (codecType.empty()) {
                codecType = streamType;
            }
            const auto widthIt = stream.find("width");
            if (widthIt != stream.end() && widthIt->is_number() && width == 0) {
                width = widthIt->get<int64_t>();
            }
            const auto heightIt = stream.find("height");
            if (heightIt != stream.end() && heightIt->is_number() && height == 0) {
                height = heightIt->get<int64_t>();
            }
            if (streamType == "video" || streamType == "audio") {
                break;
            }
        }
    }
    if (codecType.empty() || formatName.empty()) {
        return "{}";
    }
    const std::string mime = mimeFromProbe(formatName, codecType);
    if (mime.empty()) {
        return "{}";
    }

    utilxx_base::Json value = utilxx_base::Json::object();
    value["type"]           = codecType;
    value["mime_type"]      = mime;
    value["format"]         = std::string{formatName};
    if (width > 0) {
        value["width"] = width;
    }
    if (height > 0) {
        value["height"] = height;
    }
    if (durationMs > 0) {
        value["duration_ms"] = durationMs;
    }
    return valueAnswer(std::move(value));
}

std::string sessionIdOfPayload(std::string_view payloadJson) {
    try {
        const auto payload = utilxx_base::Json::parse(std::string{payloadJson});
        if (!payload.is_object()) {
            return {};
        }
        return readString(requestOf(payload), "sessionId");
    } catch (const std::exception&) {
        return {};
    }
}

} // namespace agentxx_mediaxx
