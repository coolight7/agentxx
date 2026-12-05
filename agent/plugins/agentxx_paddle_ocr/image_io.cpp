/// 图片解码与小工具的实现
#include "image_io.h"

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
    static constexpr char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                     "abcdefghijklmnopqrstuvwxyz"
                                     "0123456789+/";
    std::string out;
    out.reserve((size + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < size; i += 3) {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16)
                           | (static_cast<uint32_t>(data[i + 1]) << 8)
                           | static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(kTable[(v >> 6) & 0x3F]);
        out.push_back(kTable[v & 0x3F]);
    }
    const size_t left = size - i;
    if (left == 1) {
        const uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back('=');
        out.push_back('=');
    } else if (left == 2) {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16)
                           | (static_cast<uint32_t>(data[i + 1]) << 8);
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(kTable[(v >> 6) & 0x3F]);
        out.push_back('=');
    }
    return out;
}

std::string guessImageMime(std::string_view path, const uint8_t* data, size_t size) {    if (data != nullptr && size >= 12) {
        if (data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
            return "image/png";
        }
        if (data[0] == 0xFF && data[1] == 0xD8) {
            return "image/jpeg";
        }
        if (data[0] == 'G' && data[1] == 'I' && data[2] == 'F') {
            return "image/gif";
        }
        if (data[0] == 'B' && data[1] == 'M') {
            return "image/bmp";
        }
        if (data[0] == 'R' && data[1] == 'I' && data[2] == 'F' && data[3] == 'F'
            && data[8] == 'W' && data[9] == 'E' && data[10] == 'B' && data[11] == 'P') {
            return "image/webp";
        }
    }
    std::string lower;
    lower.reserve(path.size());
    for (const char ch : path) {
        lower.push_back(static_cast<char>(
            (ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch
        ));
    }
    auto endsWith = [&lower](std::string_view suffix) {
        return lower.size() >= suffix.size()
               && lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (endsWith(".png")) {
        return "image/png";
    }
    if (endsWith(".jpg") || endsWith(".jpeg")) {
        return "image/jpeg";
    }
    if (endsWith(".gif")) {
        return "image/gif";
    }
    if (endsWith(".bmp")) {
        return "image/bmp";
    }
    if (endsWith(".webp")) {
        return "image/webp";
    }
    return "application/octet-stream";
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
    int          table[256];
    std::fill(std::begin(table), std::end(table), -1);
    const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int i = 0; i < 64; ++i) {
        table[static_cast<unsigned char>(alphabet[i])] = i;
    }
    uint32_t buffer  = 0;
    int      bits    = 0;
    int      padding = 0;
    for (const char ch : text) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            continue;
        }
        if (ch == '=') {
            ++padding;
            continue;
        }
        const int value = table[static_cast<unsigned char>(ch)];
        if (value < 0) {
            return false;
        }
        buffer = (buffer << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buffer >> bits) & 0xFF));
        }
    }
    if (bits >= 6 || padding > 2) {
        return false;
    }
    return true;
}

} // namespace agentxx_paddle_ocr
