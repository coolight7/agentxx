/// 图片解码与小工具的实现
#include "image_io.h"

#include "utilxx_base/string_util.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_ONLY_GIF
#define STBI_ONLY_WEBP
#define STBI_ONLY_TGA
#define STBI_ONLY_PSD
#define STBI_ONLY_HDR
#define STBI_ONLY_PIC
#include "third_party/stb_image.h"

namespace agentxx_paddle_ocr {

namespace {

/// UTF-8 路径转 filesystem 路径 (Windows 上按宽字符打开, 避免中文路径乱码)
std::filesystem::path pathFromUtf8(std::string_view text) {
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size())
    );
}

} // namespace

bool decodeImage(const uint8_t* data, size_t size, Image& out, std::string& error) {
    out = Image{};
    if (data == nullptr || size == 0) {
        error = "image data is empty";
        return false;
    }
    int            width      = 0;
    int            height     = 0;
    int            channels   = 0;
    unsigned char* pixels     = stbi_load_from_memory(
        data,
        static_cast<int>(size),
        &width,
        &height,
        &channels,
        3
    );
    if (pixels == nullptr) {
        const char* reason = stbi_failure_reason();
        error              = reason != nullptr ? std::string{"cannot decode image: "} + reason
                                               : std::string{"cannot decode image"};
        return false;
    }
    const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 3;
    out.width          = width;
    out.height         = height;
    out.rgb.assign(pixels, pixels + bytes);
    stbi_image_free(pixels);
    return true;
}

bool loadImageFile(const std::string& path, Image& out, std::string& error) {
    std::ifstream file(pathFromUtf8(path), std::ios::binary);
    if (!file) {
        error = "cannot open image file: " + path;
        return false;
    }
    std::vector<uint8_t> bytes(
        (std::istreambuf_iterator<char>(file)),
        std::istreambuf_iterator<char>()
    );
    if (bytes.empty()) {
        error = "image file is empty: " + path;
        return false;
    }
    return decodeImage(bytes.data(), bytes.size(), out, error);
}

std::string base64Encode(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0) {
        return {};
    }
    return utilxx_base::base64Encode(data, size);
}


std::string trimSpace(std::string_view text) {
    size_t begin = 0;
    size_t end   = text.size();
    auto   space = [](char ch) {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
    };
    while (begin < end && space(text[begin])) {
        ++begin;
    }
    while (end > begin && space(text[end - 1])) {
        --end;
    }
    return std::string{text.substr(begin, end - begin)};
}

bool isHttpUrl(std::string_view text) {
    return text.rfind("http://", 0) == 0 || text.rfind("https://", 0) == 0;
}

bool base64Decode(std::string_view text, std::vector<uint8_t>& out) {
    out.clear();
    // 去掉空白后交给 utilxx_base (它不接受夹在中间的空白字符)
    std::string compact;
    compact.reserve(text.size());
    for (const char ch : text) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            continue;
        }
        compact.push_back(ch);
    }
    const auto decoded = utilxx_base::base64Decode(compact);
    if (!decoded.has_value()) {
        return false;
    }
    out.assign(decoded->begin(), decoded->end());
    return true;
}

} // namespace agentxx_paddle_ocr
