/// 插件配置解析的实现
#include "ocr_config.h"

#include "image_io.h"

#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <cmath>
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
    const auto& value = json[std::string{key}];
    if (!value.is_string()) {
        XX_LOGW("paddle_ocr: plugin arg '{}' should be a string, ignored", key);
        return;
    }
    out = value.get<std::string>();
}

/// 取整数字段; 写成分数也会纳入 (截断取整), 其它类型记警告后保留原值
void readInt(const utilxx_base::Json& json, std::string_view key, int& out) {
    if (!json.is_object() || !json.contains(std::string{key})) {
        return;
    }
    const auto& value = json[std::string{key}];
    if (value.is_number_integer()) {
        out = static_cast<int>(value.get<int64_t>());
        return;
    }
    if (value.is_number_float()) {
        const double number = value.get<double>();
        if (std::isfinite(number)) {
            out = static_cast<int>(number);
            return;
        }
    }
    XX_LOGW("paddle_ocr: plugin arg '{}' should be an integer, ignored", key);
}

/// 取浮点字段; 整数也接受
void readFloat(const utilxx_base::Json& json, std::string_view key, float& out) {
    if (!json.is_object() || !json.contains(std::string{key})) {
        return;
    }
    const auto& value = json[std::string{key}];
    if (value.is_number()) {
        out = static_cast<float>(value.get<double>());
        return;
    }
    XX_LOGW("paddle_ocr: plugin arg '{}' should be a number, ignored", key);
}

/// 取子对象; 没配置或类型不对时返回空指针
const utilxx_base::Json* subObject(const utilxx_base::Json& json, std::string_view key) {
    if (!json.is_object() || !json.contains(std::string{key})) {
        return nullptr;
    }
    const utilxx_base::Json& value = json[std::string{key}];
    return value.is_object() ? &value : nullptr;
}

/// 旧版平铺写法与新位置的对照
struct LegacyArg {
    std::string_view flat;
    std::string_view target;
};

constexpr LegacyArg kLegacyArgs[] = {
    {"model_dir", "ppocr.dir"},
    {"model_size", "ppocr.size"},
    {"det_model", "det.model"},
    {"det_limit_side_len", "det.limit_side_len"},
    {"det_thresh", "det.thresh"},
    {"det_box_thresh", "det.box_thresh"},
    {"det_unclip_ratio", "det.unclip_ratio"},
    {"rec_model", "rec.model"},
    {"rec_keys", "rec.keys"},
    {"rec_batch_size", "rec.batch_size"},
    {"rec_max_width", "rec.max_width"},
    {"layout_model", "layout.model"},
    {"layout_threshold", "layout.threshold"},
    {"cls_model", "cls.model"},
    {"cls_threshold", "cls.threshold"},
    {"doc_ori_model", "doc_ori.model"},
    {"doc_ori_threshold", "doc_ori.threshold"},
    {"unwarp_model", "unwarp.model"},
    {"unwarp_max_side", "unwarp.max_side"},
    {"table_model", "table.model"},
};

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

namespace {

/// 把已解析的 JSON 对象里出现的字段覆盖到 [config] 上
void applyConfigObject(const utilxx_base::Json& parsed, OcrConfig& config) {
    // 每个阶段一个子对象: 组的名字就是阶段名, 组里只用短键 (model / threshold ...)
    readInt(parsed, "idle_release_ms", config.idleReleaseMs);
    readInt(parsed, "task_timeout_ms", config.taskTimeoutMs);
    if (const utilxx_base::Json* group = subObject(parsed, "ppocr")) {
        readString(*group, "dir", config.ppocr.dir);
        readString(*group, "size", config.ppocr.size);
    }
    if (const utilxx_base::Json* group = subObject(parsed, "det")) {
        readString(*group, "model", config.det.model);
        readInt(*group, "limit_side_len", config.det.limitSideLen);
        readFloat(*group, "thresh", config.det.thresh);
        readFloat(*group, "box_thresh", config.det.boxThresh);
        readFloat(*group, "unclip_ratio", config.det.unclipRatio);
    }
    if (const utilxx_base::Json* group = subObject(parsed, "rec")) {
        readString(*group, "model", config.rec.model);
        readString(*group, "keys", config.rec.keys);
        readInt(*group, "batch_size", config.rec.batchSize);
        readInt(*group, "max_width", config.rec.maxWidth);
    }
    if (const utilxx_base::Json* group = subObject(parsed, "layout")) {
        readString(*group, "model", config.layout.model);
        readFloat(*group, "threshold", config.layout.threshold);
    }
    if (const utilxx_base::Json* group = subObject(parsed, "cls")) {
        readString(*group, "model", config.cls.model);
        readFloat(*group, "threshold", config.cls.threshold);
    }
    if (const utilxx_base::Json* group = subObject(parsed, "doc_ori")) {
        readString(*group, "model", config.docOri.model);
        readFloat(*group, "threshold", config.docOri.threshold);
    }
    if (const utilxx_base::Json* group = subObject(parsed, "unwarp")) {
        readString(*group, "model", config.unwarp.model);
        readInt(*group, "max_side", config.unwarp.maxSide);
    }
    if (const utilxx_base::Json* group = subObject(parsed, "table")) {
        readString(*group, "model", config.table.model);
    }
    // 单次调用等待上限: 负数按 0 (不限) 处理, 上限 24 小时
    if (config.taskTimeoutMs < 0) {
        config.taskTimeoutMs = 0;
    }
    if (config.taskTimeoutMs > 24 * 60 * 60 * 1000) {
        config.taskTimeoutMs = 24 * 60 * 60 * 1000;
    }
}

} // namespace

OcrConfig parseConfig(std::string_view json, std::string& error) {
    OcrConfig config;
    // 环境变量优先于默认值, 便于测试与不同机器共用同一份配置
    if (std::string env = readEnvVar("AGENTXX_PADDLE_OCR_MODEL_DIR"); !env.empty()) {
        config.ppocr.dir = env;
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
    applyConfigObject(parsed, config);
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
    applyConfigObject(parsed, config);
}

std::string legacyFlatArgs(std::string_view json) {
    if (json.empty()) {
        return {};
    }
    utilxx_base::Json parsed;
    try {
        parsed = utilxx_base::Json::parse(std::string{json});
    } catch (...) {
        return {};
    }
    if (!parsed.is_object()) {
        return {};
    }
    std::string hint;
    for (const LegacyArg& arg : kLegacyArgs) {
        if (!parsed.contains(std::string{arg.flat})) {
            continue;
        }
        if (!hint.empty()) {
            hint += ", ";
        }
        hint += std::string{arg.flat} + " -> " + std::string{arg.target};
    }
    return hint;
}

void fillDefaultModelPaths(OcrConfig& config) {
    std::string size = config.ppocr.size;
    for (char& ch : size) {
        ch = static_cast<char>((ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch);
    }
    if (size != "tiny" && size != "small" && size != "medium") {
        size = "medium";
    }
    config.ppocr.size = size;
    if (config.det.model.empty()) {
        config.det.model = "ppocr_v6/" + size + "/det/inference.onnx";
    }
    if (config.rec.model.empty()) {
        config.rec.model = "ppocr_v6/" + size + "/rec/inference.onnx";
    }
    if (config.rec.keys.empty()) {
        config.rec.keys = "ppocr_v6/" + size + "/rec/keys.txt";
    }
}

} // namespace agentxx_paddle_ocr
