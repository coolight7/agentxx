#include "mediaxx_config.h"

#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <cmath>
#include <cstdint>

namespace agentxx_mediaxx {

namespace {

/// 按 `a.b` 取子对象; 没有或类型不对时返回空指针
const utilxx_base::Json* child(const utilxx_base::Json& json, std::string_view key) {
    if (!json.is_object() || !json.contains(std::string{key})) {
        return nullptr;
    }
    const auto& value = json[std::string{key}];
    if (!value.is_object()) {
        return nullptr;
    }
    return &value;
}

/// 取字符串字段; 缺省或类型不对时保留原值
void readString(const utilxx_base::Json& json, std::string_view key, std::string& out) {
    if (!json.is_object() || !json.contains(std::string{key})) {
        return;
    }
    const auto& value = json[std::string{key}];
    if (!value.is_string()) {
        XX_LOGW("mediaxx: plugin arg '{}' should be a string, ignored", key);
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
    XX_LOGW("mediaxx: plugin arg '{}' should be an integer, ignored", key);
}

int clampInt(int value, int low, int high) {
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
}

} // namespace

namespace {

/// 把已解析的 JSON 对象里出现的字段覆盖到 [config] 上
void applyConfigObject(const utilxx_base::Json& root, MediaxxConfig& config) {
    if (const auto* bin = child(root, "bin"); bin != nullptr) {
        readString(*bin, "dir", config.binDir);
        readString(*bin, "library", config.libraryFile);
    }
    if (const auto* output = child(root, "output"); output != nullptr) {
        readString(*output, "dir", config.outputDir);
        readInt(*output, "max_chars", config.maxOutputChars);
    }
    if (const auto* cancel = child(root, "cancel"); cancel != nullptr) {
        readInt(*cancel, "poll_ms", config.cancelPollMs);
    }
    if (const auto* wait = child(root, "wait"); wait != nullptr) {
        readInt(*wait, "timeout_ms", config.waitTimeoutMs);
    }
    // 上限与 libmediaxx 自己的单路 4MB 一致: 再大也没有意义, 太小则看不到错误原因
    config.maxOutputChars = clampInt(config.maxOutputChars, 1000, 4 * 1024 * 1024);
    config.cancelPollMs   = clampInt(config.cancelPollMs, 10, 5000);
    config.waitTimeoutMs  = clampInt(config.waitTimeoutMs, 0, 24 * 60 * 60 * 1000);
}

} // namespace

MediaxxConfig parseConfig(std::string_view json, std::string& error) {
    error.clear();
    MediaxxConfig config;
    if (json.empty()) {
        return config;
    }
    utilxx_base::Json root;
    try {
        root = utilxx_base::Json::parse(std::string{json});
    } catch (const std::exception& e) {
        error = std::string{"plugin args is not valid JSON: "} + e.what();
        return config;
    }
    if (!root.is_object()) {
        error = "plugin args is not a JSON object";
        return config;
    }
    applyConfigObject(root, config);
    return config;
}

void applyConfigJson(std::string_view json, MediaxxConfig& config) {
    if (json.empty()) {
        return;
    }
    utilxx_base::Json root;
    try {
        root = utilxx_base::Json::parse(std::string{json});
    } catch (...) {
        return;
    }
    if (!root.is_object()) {
        return;
    }
    applyConfigObject(root, config);
}

} // namespace agentxx_mediaxx
