/// 插件配置解析的实现
#include "ocr_config.h"

#include "image_io.h"

#include "utilxx_base/json.h"

#include <cstdlib>

namespace agentxx_paddle_ocr {

std::string readEnvVar(const char* name) {
#if XX_IS_WIN_D
    char*  raw  = nullptr;
    size_t size = 0;
    if (name == nullptr || ::_dupenv_s(&raw, &size, name) != 0 || raw == nullptr) {
        return {};
    }
    std::string value{raw};
    std::free(raw);
    return value;
#else
    const char* raw = name != nullptr ? std::getenv(name) : nullptr;
    return raw != nullptr ? std::string{raw} : std::string{};
#endif
}

namespace {

/// 取字符串字段; 缺省或类型不对时保留原值
void readString(const utilxx_base::Json& json, std::string_view key, std::string& out) {
    if (!json.is_object() || !json.contains(std::string{key})) {
        return;
    }
    try {
        const auto value = json[std::string{key}].get<std::string>();
        out              = value;
    } catch (...) {
        // 类型不对按未配置处理
    }
}

void readBool(const utilxx_base::Json& json, std::string_view key, bool& out) {
    if (!json.is_object() || !json.contains(std::string{key})) {
        return;
    }
    try {
        out = json[std::string{key}].get<bool>();
    } catch (...) {
    }
}

void readInt(const utilxx_base::Json& json, std::string_view key, int& out) {
    if (!json.is_object() || !json.contains(std::string{key})) {
        return;
    }
    try {
        out = static_cast<int>(json[std::string{key}].get<int64_t>());
    } catch (...) {
    }
}

void readFloat(const utilxx_base::Json& json, std::string_view key, float& out) {
    if (!json.is_object() || !json.contains(std::string{key})) {
        return;
    }
    try {
        out = static_cast<float>(json[std::string{key}].get<double>());
    } catch (...) {
        try {
            out = static_cast<float>(json[std::string{key}].get<int64_t>());
        } catch (...) {
        }
    }
}

} // namespace

bool isAbsolutePath(std::string_view path) {
    if (path.empty()) {
        return false;
    }
    const char first = path.front();
    if (first == '/' || first == '\\') {
        return true;
    }
    // Windows 盘符: "C:" 或 "C:\"
    if (path.size() >= 2 && path[1] == ':') {
        const char ch = path[0];
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
    }
    return false;
}

std::string resolvePath(std::string_view baseDir, std::string_view path) {
    const std::string trimmed = trimSpace(path);
    if (trimmed.empty() || isAbsolutePath(trimmed) || baseDir.empty()) {
        return trimmed;
    }
    std::string out{baseDir};
    if (out.back() != '/' && out.back() != '\\') {
        out.push_back('/');
    }
    out += trimmed;
    return out;
}

OcrConfig parseConfig(std::string_view json, std::string& error) {
    OcrConfig config;
    // 环境变量优先于默认值, 便于测试与不同机器共用同一份配置
    if (std::string env = readEnvVar("AGENTXX_PADDLE_OCR_MODEL_DIR"); !env.empty()) {
        config.modelDir = env;
    }
    if (json.empty()) {
        fillDefaultModelPaths(config);
        return config;
    }
    utilxx_base::Json parsed;
    try {
        parsed = utilxx_base::Json::parse(std::string{json});
    } catch (const std::exception& e) {
        error = std::string{"invalid plugin args JSON: "} + e.what();
        return config;
    }
    if (!parsed.is_object()) {
        error = "plugin args must be a JSON object";
        return config;
    }
    applyConfigJson(json, config);
    fillDefaultModelPaths(config);
    return config;
}

void applyConfigJson(std::string_view json, OcrConfig& config) {
    if (json.empty()) {
        return;
    }
    utilxx_base::Json parsed;
    try {
        parsed = utilxx_base::Json::parse(std::string{json});
    } catch (...) {
        return;
    }
    if (!parsed.is_object()) {
        return;
    }
    readString(parsed, "model_dir", config.modelDir);
    readString(parsed, "model_size", config.modelSize);
    readString(parsed, "det_model", config.detModel);
    readString(parsed, "rec_model", config.recModel);
    readString(parsed, "rec_keys", config.recKeys);
    readInt(parsed, "det_limit_side_len", config.detLimitSideLen);
    readFloat(parsed, "det_thresh", config.detThresh);
    readFloat(parsed, "det_box_thresh", config.detBoxThresh);
    readFloat(parsed, "det_unclip_ratio", config.detUnclipRatio);
    readInt(parsed, "rec_batch_size", config.recBatchSize);
    readInt(parsed, "rec_max_width", config.recMaxWidth);
    readInt(parsed, "idle_release_ms", config.idleReleaseMs);
    readString(parsed, "layout_model", config.layoutModel);
    readFloat(parsed, "layout_threshold", config.layoutThreshold);
    readString(parsed, "cls_model", config.clsModel);
    readString(parsed, "doc_ori_model", config.docOriModel);
    readFloat(parsed, "cls_threshold", config.clsThreshold);
    readFloat(parsed, "doc_ori_threshold", config.docOriThreshold);
    readString(parsed, "unwarp_model", config.unwarpModel);
    readInt(parsed, "unwarp_max_side", config.unwarpMaxSide);
    readString(parsed, "table_model", config.tableModel);
}

void fillDefaultModelPaths(OcrConfig& config) {
    std::string size = config.modelSize;
    for (char& ch : size) {
        ch = static_cast<char>((ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch);
    }
    if (size != "tiny" && size != "small" && size != "medium") {
        size = "medium";
    }
    config.modelSize = size;
    if (config.detModel.empty()) {
        config.detModel = "ppocr_v6/" + size + "/det/inference.onnx";
    }
    if (config.recModel.empty()) {
        config.recModel = "ppocr_v6/" + size + "/rec/inference.onnx";
    }
    if (config.recKeys.empty()) {
        config.recKeys = "ppocr_v6/" + size + "/rec/keys.txt";
    }
}

} // namespace agentxx_paddle_ocr
