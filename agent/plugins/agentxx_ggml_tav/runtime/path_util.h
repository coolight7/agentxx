/// 路径与 UTF-8 文本互转。
///
/// C++20 起 `std::filesystem::path::u8string()` 返回 `char8_t` 字符串，而
/// `u8path()` 被标记为弃用；插件统一用这两个函数，避免在 C++26 下遇到已被移除的接口。
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace agentxx_ggml_tav {

inline std::filesystem::path pathFromUtf8(std::string_view text) {
#if defined(__cpp_char8_t)
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size())
    );
#else
    return std::filesystem::path(std::string{text});
#endif
}

inline std::string pathToUtf8(const std::filesystem::path& path) {
#if defined(__cpp_char8_t)
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
#else
    return path.u8string();
#endif
}

} // namespace agentxx_ggml_tav
