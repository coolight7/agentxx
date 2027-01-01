/// 插件配置解析的实现
#include "ocr_config.h"

#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <cmath>

namespace agentxx_paddle_ocr {

namespace {

constexpr int kMaxTimeoutMs = 24 * 60 * 60 * 1000;

/// 取字符串字段；缺省或类型不对时保留原值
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

/// 取整数字段；写成分数也接受（截断取整），其它类型记警告后保留原值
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

/// 解析一份参数对象并覆盖到配置上
void applyConfigObject(const utilxx_base::Json& parsed, OcrConfig& config) {
    readString(parsed, "model", config.model);
    readInt(parsed, "task_timeout_ms", config.taskTimeoutMs);
    // 单次调用等待上限：负数按 0（不限）处理，上限 24 小时
    if (config.taskTimeoutMs < 0) {
        config.taskTimeoutMs = 0;
    }
    if (config.taskTimeoutMs > kMaxTimeoutMs) {
        config.taskTimeoutMs = kMaxTimeoutMs;
    }
}

/// 已经搬去 agentxx_ggml 的键：在旧插件参数里出现时提示用户改配置
constexpr const char* kMovedKeys[] = {
    "ppocr",     "det",       "rec",       "layout", "cls",
    "doc_ori",   "unwarp",    "table",     "det_model", "det_thresh",
    "rec_model", "layout_model", "table_model", "model_dir", "model_size",
    "idle_release_ms",
};

} // namespace

OcrConfig parseConfig(std::string_view json, std::string& error) {
    OcrConfig config;
    if (json.empty()) {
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

std::string legacyArgsHint(std::string_view json) {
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
    for (const char* key : kMovedKeys) {
        if (!parsed.contains(std::string{key})) {
            continue;
        }
        if (!hint.empty()) {
            hint += ", ";
        }
        hint += key;
    }
    return hint;
}

} // namespace agentxx_paddle_ocr
