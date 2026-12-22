#pragma once

#include "utilxx_base/json.h"
#include <cstdint>
#include <cstring>
#include <string_view>

namespace agentxx::client {

/// 哈希混合: 把 value 按位混进 seed
inline uint64_t jsonHashMix(uint64_t seed, uint64_t value) {
    seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
    return seed;
}

/// 字符串字节哈希 (长度 + 逐字节)
inline uint64_t jsonHashString(uint64_t seed, std::string_view s) {
    seed = jsonHashMix(seed, s.size());
    for (const unsigned char c : s) {
        seed = jsonHashMix(seed, c);
    }
    return seed;
}

/// JSON 内容哈希 (类型 + 值; 对象的键与值按存储顺序参与)
/// - 只用作界面内的状态键 (判断两段内容是否相同), 不做持久化, 不要求跨平台稳定
inline uint64_t hashJsonValue(const utilxx_base::Json& j) {
    if (j.is_null()) {
        return jsonHashMix(0, 0);
    }
    if (j.is_boolean()) {
        return jsonHashMix(1, j.get<bool>() ? 1 : 0);
    }
    if (j.is_number_unsigned()) {
        return jsonHashMix(2, j.get<uint64_t>());
    }
    if (j.is_number_integer()) {
        return jsonHashMix(3, static_cast<uint64_t>(j.get<int64_t>()));
    }
    if (j.is_number_float()) {
        const double d    = j.get<double>();
        uint64_t     bits = 0;
        std::memcpy(&bits, &d, sizeof bits);
        return jsonHashMix(4, bits);
    }
    if (j.is_string()) {
        return jsonHashString(jsonHashMix(5, 0), j.get<std::string_view>());
    }
    if (j.is_array()) {
        uint64_t seed = jsonHashMix(6, j.size());
        for (const auto& item : j) {
            seed = jsonHashMix(seed, hashJsonValue(item));
        }
        return seed;
    }
    if (j.is_object()) {
        uint64_t seed = jsonHashMix(7, j.size());
        for (const auto& [key, value] : j.items()) {
            seed = jsonHashMix(jsonHashString(seed, key), hashJsonValue(value));
        }
        return seed;
    }
    return 0;
}

} // namespace agentxx::client
