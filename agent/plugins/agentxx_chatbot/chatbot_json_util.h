#pragma once

/// chatbot 里多处共用的取值辅助 (配置解析、工具参数、快照反序列化)
///
/// - JSON 取值: 字符串/整数/布尔互相转换的规则集中在这里, 各文件不再各写一份
/// - `${VAR}` 展开: 经 `utilxx_base::getEnv` 读取环境变量 (进程内预设变量优先, 其次
///   系统环境变量), 与主程序的环境变量读取方式一致
///
/// 只给 chatbot 插件及其直测源码使用; 实现是 inline 函数, 不含可变静态状态。
#include "utilxx_base/env.h"
#include "utilxx_base/json.h"

#include <cstdint>
#include <exception>
#include <string>
#include <string_view>

namespace agentxx {
namespace chatbot {

/// 单个 JSON 值转文本: 字符串原样, 整数/无符号整数转十进制文本, 其它返回回退值
inline std::string
    jsonValueText(const utilxx_base::Json& value, std::string_view fallback = {}) {
    if (value.is_string()) {
        return value.get<std::string>();
    }
    if (value.is_number_integer() || value.is_number_unsigned()) {
        return std::to_string(value.get<long long>());
    }
    return std::string{fallback};
}

/// 单个 JSON 值转整数: 整数/无符号整数原值, 浮点截断, 数字字符串按十进制解析, 其它回退
inline int64_t jsonValueInt(const utilxx_base::Json& value, int64_t fallback = 0) {
    if (value.is_number_integer() || value.is_number_unsigned()) {
        return value.get<long long>();
    }
    if (value.is_number_float()) {
        return static_cast<int64_t>(value.get<double>());
    }
    if (value.is_string()) {
        try {
            return std::stoll(value.get<std::string>());
        } catch (const std::exception&) {
            return fallback;
        }
    }
    return fallback;
}

/// 单个 JSON 值转布尔: 布尔原样, 整数非零为真, 字符串 `true` / `1` / `yes` 为真, 其它回退
inline bool jsonValueBool(const utilxx_base::Json& value, bool fallback = false) {
    if (value.is_boolean()) {
        return value.get<bool>();
    }
    if (value.is_number_integer() || value.is_number_unsigned()) {
        return value.get<long long>() != 0;
    }
    if (value.is_string()) {
        const auto text = value.get<std::string>();
        return text == "true" || text == "1" || text == "yes";
    }
    return fallback;
}

/// 取对象里某个键的文本值; 对象或键不存在、类型不支持时返回 [fallback]
inline std::string jsonTextOf(
    const utilxx_base::Json& obj,
    std::string_view         key,
    std::string_view         fallback = {}
) {
    if (!obj.is_object() || !obj.contains(key)) {
        return std::string{fallback};
    }
    return jsonValueText(obj[key], fallback);
}

/// 取对象里某个键的整数值; 缺失或不能转成整数时返回 [fallback]
inline int64_t jsonIntOf(
    const utilxx_base::Json& obj,
    std::string_view         key,
    int64_t                  fallback = 0
) {
    if (!obj.is_object() || !obj.contains(key)) {
        return fallback;
    }
    return jsonValueInt(obj[key], fallback);
}

/// 取对象里某个键的布尔值; 缺失或类型不支持时返回 [fallback]
inline bool jsonBoolOf(
    const utilxx_base::Json& obj,
    std::string_view         key,
    bool                     fallback = false
) {
    if (!obj.is_object() || !obj.contains(key)) {
        return fallback;
    }
    return jsonValueBool(obj[key], fallback);
}

/// 取对象里某个键的非负大小 (计数值); 缺失、负数或不能转成整数时返回 [fallback]
inline size_t jsonSizeOf(
    const utilxx_base::Json& obj,
    std::string_view         key,
    size_t                   fallback = 0
) {
    if (!obj.is_object() || !obj.contains(key)) {
        return fallback;
    }
    const auto value = jsonIntOf(obj, key, static_cast<int64_t>(fallback));
    return value < 0 ? size_t{0} : static_cast<size_t>(value);
}

/// `${VAR}` 展开: 变量名非空且 `utilxx_base::getEnv` 能取到时替换为取值, 否则保留原文
///
/// - 只识别带花括号的形式 (`$VAR` 不展开)
/// - 取值来源与主程序一致: 进程内预设变量优先, 其次系统环境变量
inline std::string expandEnvVars(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '$' && i + 1 < text.size() && text[i + 1] == '{') {
            const auto close = text.find('}', i + 2);
            if (close != std::string_view::npos) {
                const std::string name{text.substr(i + 2, close - i - 2)};
                if (!name.empty()) {
                    if (auto value = utilxx_base::getEnv(name)) {
                        out += *value;
                        i = close + 1;
                        continue;
                    }
                }
            }
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

/// 递归展开 JSON 里的 `${VAR}` (只改字符串值, 数字/布尔/空值保持原样)
inline utilxx_base::Json expandEnvInJson(const utilxx_base::Json& value) {
    using utilxx_base::Json;
    if (value.is_string()) {
        return Json(expandEnvVars(value.get<std::string>()));
    }
    if (value.is_array()) {
        Json out = Json::array();
        for (const auto& item : value) {
            out.push_back(expandEnvInJson(item));
        }
        return out;
    }
    if (value.is_object()) {
        Json out = Json::object();
        for (const auto& [key, item] : value.items()) {
            out[key] = expandEnvInJson(item);
        }
        return out;
    }
    return value;
}

} // namespace chatbot
} // namespace agentxx
