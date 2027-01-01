/// OCR 图片操作的实现
#include "ocr_image.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>

// 解码实现只在这里定义一次；写出实现在 runtime/stb_write_impl.cpp，两者分开，避免符号重复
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
#include "stb_image.h"

namespace agentxx_ggml::ocr {

namespace {

inline void copyPixel(Image& out, int x, int y, uint8_t r, uint8_t g, uint8_t b) {
    const size_t index
        = (static_cast<size_t>(y) * static_cast<size_t>(out.width) + static_cast<size_t>(x)) * 3;
    out.rgb[index]     = r;
    out.rgb[index + 1] = g;
    out.rgb[index + 2] = b;
}

/// UTF-8 路径转 filesystem 路径（Windows 上按宽字符打开，避免中文路径乱码）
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
    int            width    = 0;
    int            height   = 0;
    int            channels = 0;
    unsigned char* pixels   = stbi_load_from_memory(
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

Image resizeBilinear(const Image& image, int width, int height) {
    Image out;
    if (image.empty() || width <= 0 || height <= 0) {
        return out;
    }
    out.width  = width;
    out.height = height;
    out.rgb.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 3);
    const float scaleX = static_cast<float>(image.width) / static_cast<float>(width);
    const float scaleY = static_cast<float>(image.height) / static_cast<float>(height);
    for (int y = 0; y < height; ++y) {
        const float srcY = (static_cast<float>(y) + 0.5f) * scaleY - 0.5f;
        int         y0   = static_cast<int>(std::floor(srcY));
        const float fy   = srcY - static_cast<float>(y0);
        y0               = std::clamp(y0, 0, image.height - 1);
        const int y1     = std::clamp(y0 + 1, 0, image.height - 1);
        for (int x = 0; x < width; ++x) {
            const float srcX = (static_cast<float>(x) + 0.5f) * scaleX - 0.5f;
            int         x0   = static_cast<int>(std::floor(srcX));
            const float fx   = srcX - static_cast<float>(x0);
            x0               = std::clamp(x0, 0, image.width - 1);
            const int x1     = std::clamp(x0 + 1, 0, image.width - 1);

            const size_t i00
                = (static_cast<size_t>(y0) * image.width + static_cast<size_t>(x0)) * 3;
            const size_t i01
                = (static_cast<size_t>(y0) * image.width + static_cast<size_t>(x1)) * 3;
            const size_t i10
                = (static_cast<size_t>(y1) * image.width + static_cast<size_t>(x0)) * 3;
            const size_t i11
                = (static_cast<size_t>(y1) * image.width + static_cast<size_t>(x1)) * 3;
            uint8_t* dst = out.rgb.data() + (static_cast<size_t>(y) * width + x) * 3;
            for (int c = 0; c < 3; ++c) {
                const float top = static_cast<float>(image.rgb[i00 + c]) * (1.0f - fx)
                                  + static_cast<float>(image.rgb[i01 + c]) * fx;
                const float bottom = static_cast<float>(image.rgb[i10 + c]) * (1.0f - fx)
                                     + static_cast<float>(image.rgb[i11 + c]) * fx;
                const float value = top * (1.0f - fy) + bottom * fy;
                dst[c]            = static_cast<uint8_t>(
                    std::clamp(static_cast<int>(std::lround(value)), 0, 255)
                );
            }
        }
    }
    return out;
}

Image cropImage(const Image& image, int x, int y, int width, int height) {
    Image out;
    if (image.empty() || width <= 0 || height <= 0) {
        return out;
    }
    out.width  = width;
    out.height = height;
    out.rgb.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 3, 0);
    for (int row = 0; row < height; ++row) {
        const int srcY = y + row;
        if (srcY < 0 || srcY >= image.height) {
            continue;
        }
        for (int col = 0; col < width; ++col) {
            const int srcX = x + col;
            if (srcX < 0 || srcX >= image.width) {
                continue;
            }
            uint8_t r = 0;
            uint8_t g = 0;
            uint8_t b = 0;
            image.pixelAt(srcX, srcY, r, g, b);
            copyPixel(out, col, row, r, g, b);
        }
    }
    return out;
}

Image rotate90(const Image& image, int times) {
    const int normalized = ((times % 4) + 4) % 4;
    if (image.empty() || normalized == 0) {
        return image;
    }
    Image out;
    if (normalized == 2) {
        out.width  = image.width;
        out.height = image.height;
        out.rgb.assign(image.rgb.size(), 0);
        for (int y = 0; y < image.height; ++y) {
            for (int x = 0; x < image.width; ++x) {
                uint8_t r = 0;
                uint8_t g = 0;
                uint8_t b = 0;
                image.pixelAt(x, y, r, g, b);
                copyPixel(out, image.width - 1 - x, image.height - 1 - y, r, g, b);
            }
        }
        return out;
    }
    out.width  = image.height;
    out.height = image.width;
    out.rgb.assign(static_cast<size_t>(out.width) * static_cast<size_t>(out.height) * 3, 0);
    for (int y = 0; y < image.height; ++y) {
        for (int x = 0; x < image.width; ++x) {
            uint8_t r = 0;
            uint8_t g = 0;
            uint8_t b = 0;
            image.pixelAt(x, y, r, g, b);
            if (normalized == 1) {
                // 顺时针 90 度：原图 (x, y) 到 (height-1-y, x)
                copyPixel(out, image.height - 1 - y, x, r, g, b);
            } else {
                // 顺时针 270 度
                copyPixel(out, y, image.width - 1 - x, r, g, b);
            }
        }
    }
    return out;
}

void toNchw(
    const Image&        image,
    int                 width,
    int                 height,
    bool                bgr,
    float               scale,
    std::vector<float>& out
) {
    const int c0 = bgr ? 2 : 0;
    const int c1 = 1;
    const int c2 = bgr ? 0 : 2;
    out.assign(static_cast<size_t>(3) * width * height, 0.0f);
    const size_t plane = static_cast<size_t>(width) * height;

    // 尺寸不一致时先缩放，写平面时两处共用同一份拷贝逻辑
    const Image* source = &image;
    Image        resized;
    if (image.width != width || image.height != height) {
        resized = resizeBilinear(image, width, height);
        if (resized.empty()) {
            return;
        }
        source = &resized;
    }
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            uint8_t r = 0;
            uint8_t g = 0;
            uint8_t b = 0;
            source->pixelAt(x, y, r, g, b);
            const uint8_t values[3] = {r, g, b};
            const size_t  index     = static_cast<size_t>(y) * width + static_cast<size_t>(x);
            out[index]              = static_cast<float>(values[c0]) * scale;
            out[plane + index]      = static_cast<float>(values[c1]) * scale;
            out[plane * 2 + index]  = static_cast<float>(values[c2]) * scale;
        }
    }
}

void normalizeChw(std::vector<float>& data, const float mean[3], const float std[3]) {
    const size_t plane = data.size() / 3;
    for (int c = 0; c < 3; ++c) {
        const float m = mean[c];
        const float s = std[c] == 0.0f ? 1.0f : std[c];
        for (size_t i = 0; i < plane; ++i) {
            float& value = data[static_cast<size_t>(c) * plane + i];
            value        = (value - m) / s;
        }
    }
}

} // namespace agentxx_ggml::ocr
