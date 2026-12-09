#include "agentxx/agent/image_transcode.h"

#include <cstdint>
#include <cstring>
#include <vector>
#include <zlib.h>

namespace agentxx {
namespace agent {

namespace {

/// 像素总数上限 (约 4096x4096)
/// - 解出的 RGBA 缓冲是 像素数 x 4 字节: 上限即 64MB, 再大也不会把进程内存顶满
/// - 图片附件本身已按 10MB 限制过, 正常走势不会碰到这个上限
constexpr uint64_t kMaxPixelCount = 4096ull * 4096ull;

constexpr uint16_t readU16(std::string_view b, size_t off) noexcept {
    return static_cast<uint16_t>(
        static_cast<uint32_t>(static_cast<uint8_t>(b[off]))
        | (static_cast<uint32_t>(static_cast<uint8_t>(b[off + 1])) << 8)
    );
}

constexpr uint32_t readU32(std::string_view b, size_t off) noexcept {
    return static_cast<uint32_t>(static_cast<uint8_t>(b[off]))
         | (static_cast<uint32_t>(static_cast<uint8_t>(b[off + 1])) << 8)
         | (static_cast<uint32_t>(static_cast<uint8_t>(b[off + 2])) << 16)
         | (static_cast<uint32_t>(static_cast<uint8_t>(b[off + 3])) << 24);
}

constexpr int32_t readI32(std::string_view b, size_t off) noexcept {
    return static_cast<int32_t>(readU32(b, off));
}

/// 从通道掩码里取 0..255 的值: 先右移到最低位, 再按该段的最大取值缩放
constexpr uint8_t channelFromMask(uint32_t value, uint32_t mask) noexcept {
    if (mask == 0) {
        return 0;
    }
    unsigned shift = 0;
    while (((mask >> shift) & 1U) == 0) {
        ++shift;
    }
    const uint32_t maxValue = mask >> shift;
    const uint32_t raw      = (value & mask) >> shift;
    if (maxValue == 255) {
        return static_cast<uint8_t>(raw);
    }
    return static_cast<uint8_t>((raw * 255U + maxValue / 2) / maxValue);
}

/// BMP 头部解析结果
struct BmpLayout {
    uint32_t width         = 0;
    uint32_t height        = 0;
    uint16_t bitCount      = 0;
    size_t   pixelOffset   = 0; ///< 像素数据起点
    size_t   paletteOffset = 0; ///< 调色板起点 (仅 1/4/8 位)
    size_t   paletteCount  = 0;
    uint32_t rMask         = 0;
    uint32_t gMask         = 0;
    uint32_t bMask         = 0;
    uint32_t aMask         = 0;
    bool     topDown       = false; ///< 行序自上而下 (高度为负)
};

/// 解析 BMP 文件头 / 信息头, 不支持的形态返回 nullopt
std::optional<BmpLayout> parseBmpLayout(std::string_view bmp) {
    // 文件头 14 字节 + 信息头至少 40 字节 (OS/2 的 12 字节核心头不支持)
    constexpr size_t kFileHeaderSize = 14;
    constexpr size_t kInfoHeaderSize = 40;
    constexpr uint32_t kBiRgb            = 0;
    constexpr uint32_t kBiBitfields      = 3;
    constexpr uint32_t kBiAlphaBitfields = 6;

    if (bmp.size() < kFileHeaderSize + kInfoHeaderSize) {
        return std::nullopt;
    }
    if (bmp[0] != 'B' || bmp[1] != 'M') {
        return std::nullopt;
    }
    const uint32_t dibSize = readU32(bmp, 14);
    if (dibSize < kInfoHeaderSize || bmp.size() < kFileHeaderSize + dibSize) {
        return std::nullopt;
    }

    BmpLayout layout;
    const int32_t width  = readI32(bmp, 18);
    const int32_t height = readI32(bmp, 22);
    if (width <= 0 || height == 0) {
        return std::nullopt;
    }
    layout.width    = static_cast<uint32_t>(width);
    layout.topDown  = height < 0;
    layout.height   = static_cast<uint32_t>(layout.topDown ? -height : height);
    if (readU16(bmp, 26) != 1) {
        return std::nullopt; // 平面数必须为 1
    }
    layout.bitCount    = readU16(bmp, 28);
    const uint32_t cmp = readU32(bmp, 30);
    layout.pixelOffset = readU32(bmp, 10);

    const uint64_t pixelCount = static_cast<uint64_t>(layout.width) * layout.height;
    if (pixelCount == 0 || pixelCount > kMaxPixelCount) {
        return std::nullopt;
    }

    const size_t infoEnd = kFileHeaderSize + dibSize;
    size_t       paletteOffset = infoEnd;
    if (cmp == kBiBitfields || cmp == kBiAlphaBitfields) {
        if (dibSize >= 56) {
            // V4 / V5 头自带通道掩码
            layout.rMask = readU32(bmp, kFileHeaderSize + 40);
            layout.gMask = readU32(bmp, kFileHeaderSize + 44);
            layout.bMask = readU32(bmp, kFileHeaderSize + 48);
            layout.aMask = readU32(bmp, kFileHeaderSize + 52);
        } else {
            // 40 字节头: 掩码紧跟在头之后
            const size_t maskBytes = (cmp == kBiAlphaBitfields) ? 16 : 12;
            if (bmp.size() < infoEnd + maskBytes) {
                return std::nullopt;
            }
            layout.rMask = readU32(bmp, infoEnd);
            layout.gMask = readU32(bmp, infoEnd + 4);
            layout.bMask = readU32(bmp, infoEnd + 8);
            if (maskBytes == 16) {
                layout.aMask = readU32(bmp, infoEnd + 12);
            }
            paletteOffset = infoEnd + maskBytes;
        }
    } else if (cmp != kBiRgb) {
        // RLE4 / RLE8 / 内嵌 JPEG / 内嵌 PNG: 不处理, 由调用方跳过该附件
        return std::nullopt;
    }

    switch (layout.bitCount) {
        case 1:
        case 4:
        case 8:
        case 24:
            break;
        case 16:
            if (cmp == kBiRgb) {
                // 无掩码的 16 位是 5-5-5
                layout.rMask = 0x7C00;
                layout.gMask = 0x03E0;
                layout.bMask = 0x001F;
            }
            break;
        case 32:
            if (cmp == kBiRgb) {
                layout.rMask = 0x00FF0000;
                layout.gMask = 0x0000FF00;
                layout.bMask = 0x000000FF;
            }
            break;
        default:
            return std::nullopt;
    }

    if ((layout.bitCount == 16 || layout.bitCount == 32)
        && (layout.rMask == 0 || layout.gMask == 0 || layout.bMask == 0)) {
        // 16/32 位靠通道掩码取色, 掩码缺失就解不出颜色
        return std::nullopt;
    }

    if (layout.bitCount <= 8) {
        uint32_t colors = readU32(bmp, 46);
        if (colors == 0 || colors > (1U << layout.bitCount)) {
            colors = 1U << layout.bitCount;
        }
        layout.paletteOffset = paletteOffset;
        layout.paletteCount  = colors;
        if (bmp.size() < layout.paletteOffset + layout.paletteCount * 4) {
            return std::nullopt;
        }
    }

    // 每行按 4 字节对齐
    const uint64_t stride = ((static_cast<uint64_t>(layout.width) * layout.bitCount + 31) / 32) * 4;
    if (layout.pixelOffset + stride * layout.height > bmp.size()) {
        return std::nullopt;
    }
    return layout;
}

/// 解出 RGBA 像素 (自底向上的图在这里翻正)
std::vector<uint8_t> decodeBmpPixels(std::string_view bmp, const BmpLayout& layout) {
    const size_t pixelCount = static_cast<size_t>(layout.width) * layout.height;
    std::vector<uint8_t> rgba(pixelCount * 4, 0xFF);
    const auto*  base     = reinterpret_cast<const uint8_t*>(bmp.data()) + layout.pixelOffset;
    const size_t stride   = ((static_cast<size_t>(layout.width) * layout.bitCount + 31) / 32) * 4;
    const auto*  palette  = reinterpret_cast<const uint8_t*>(bmp.data()) + layout.paletteOffset;

    for (uint32_t y = 0; y < layout.height; ++y) {
        const uint32_t srcRow = layout.topDown ? y : (layout.height - 1 - y);
        const auto*    row    = base + static_cast<size_t>(srcRow) * stride;
        uint8_t*       out    = rgba.data() + static_cast<size_t>(y) * layout.width * 4;
        for (uint32_t x = 0; x < layout.width; ++x, out += 4) {
            switch (layout.bitCount) {
                case 24:
                    out[0] = row[x * 3 + 2];
                    out[1] = row[x * 3 + 1];
                    out[2] = row[x * 3];
                    break;
                case 16: {
                    const uint32_t px = static_cast<uint32_t>(row[x * 2])
                                      | (static_cast<uint32_t>(row[x * 2 + 1]) << 8);
                    out[0] = channelFromMask(px, layout.rMask);
                    out[1] = channelFromMask(px, layout.gMask);
                    out[2] = channelFromMask(px, layout.bMask);
                    if (layout.aMask != 0) {
                        out[3] = channelFromMask(px, layout.aMask);
                    }
                    break;
                }
                case 32: {
                    const uint32_t px = static_cast<uint32_t>(row[x * 4])
                                      | (static_cast<uint32_t>(row[x * 4 + 1]) << 8)
                                      | (static_cast<uint32_t>(row[x * 4 + 2]) << 16)
                                      | (static_cast<uint32_t>(row[x * 4 + 3]) << 24);
                    out[0] = channelFromMask(px, layout.rMask);
                    out[1] = channelFromMask(px, layout.gMask);
                    out[2] = channelFromMask(px, layout.bMask);
                    if (layout.aMask != 0) {
                        out[3] = channelFromMask(px, layout.aMask);
                    }
                    break;
                }
                default: {
                    // 1 / 4 / 8 位: 取调色板下标
                    uint32_t index = 0;
                    if (layout.bitCount == 8) {
                        index = row[x];
                    } else if (layout.bitCount == 4) {
                        index = (x % 2 == 0) ? (row[x / 2] >> 4) : (row[x / 2] & 0x0F);
                    } else {
                        index = (row[x / 8] >> (7 - (x % 8))) & 0x01;
                    }
                    if (index >= layout.paletteCount) {
                        index = 0;
                    }
                    const auto* entry = palette + static_cast<size_t>(index) * 4;
                    out[0]            = entry[2];
                    out[1]            = entry[1];
                    out[2]            = entry[0];
                    break;
                }
            }
        }
    }
    return rgba;
}

/// PNG 里的数值一律是网络字节序 (大端): 块长度、CRC 与 IHDR 的宽高
void appendU32BE(std::string& out, uint32_t value) {
    out.push_back(static_cast<char>((value >> 24) & 0xFFU));
    out.push_back(static_cast<char>((value >> 16) & 0xFFU));
    out.push_back(static_cast<char>((value >> 8) & 0xFFU));
    out.push_back(static_cast<char>(value & 0xFFU));
}

/// 追加一个 PNG 块: 长度 + 类型 + 数据 + CRC32 (CRC 覆盖类型与数据)
void appendChunk(std::string& out, const char type[4], std::string_view data) {
    appendU32BE(out, static_cast<uint32_t>(data.size()));
    const size_t start = out.size();
    out.append(type, 4);
    out.append(data.data(), data.size());
    const auto len = static_cast<uInt>(4 + data.size());
    uLong      crc = crc32(0L, Z_NULL, 0);
    crc            = crc32(crc, reinterpret_cast<const Bytef*>(out.data() + start), len);
    appendU32BE(out, static_cast<uint32_t>(crc));
}

/// 用 zlib 压缩扫描行数据 (每行前缀 0 = 不做行滤波, 图片转换不需要更复杂的滤波)
std::optional<std::string> deflateScanlines(const std::string& raw) {
    uLongf      destLen = compressBound(static_cast<uLong>(raw.size()));
    std::string compressed(destLen, '\0');
    const int   rc = compress2(
        reinterpret_cast<Bytef*>(compressed.data()),
        &destLen,
        reinterpret_cast<const Bytef*>(raw.data()),
        static_cast<uLong>(raw.size()),
        6
    );
    if (rc != Z_OK) {
        return std::nullopt;
    }
    compressed.resize(destLen);
    return compressed;
}

} // namespace

std::string_view sniffImageMime(std::string_view bytes) noexcept {
    auto has = [&bytes](size_t off, std::string_view sig) noexcept {
        return bytes.size() >= off + sig.size() && bytes.compare(off, sig.size(), sig) == 0;
    };
    if (has(0, "\x89PNG\r\n\x1a\n")) {
        return "image/png";
    }
    if (has(0, "\xFF\xD8\xFF")) {
        return "image/jpeg";
    }
    if (has(0, "GIF87a") || has(0, "GIF89a")) {
        return "image/gif";
    }
    if (has(0, "RIFF") && has(8, "WEBP")) {
        return "image/webp";
    }
    if (has(0, "BM")) {
        return "image/bmp";
    }
    return {};
}

std::optional<std::string> bmpToPng(std::string_view bmpBytes) {
    auto layout = parseBmpLayout(bmpBytes);
    if (!layout.has_value()) {
        return std::nullopt;
    }
    auto rgba = decodeBmpPixels(bmpBytes, *layout);

    bool anyAlpha = false;
    for (size_t i = 3; i < rgba.size(); i += 4) {
        if (rgba[i] != 0xFF) {
            anyAlpha = true;
            break;
        }
    }
    const size_t channels = anyAlpha ? 4 : 3;

    std::string raw;
    raw.reserve(static_cast<size_t>(layout->width) * layout->height * (channels + 1) + 8);
    for (uint32_t y = 0; y < layout->height; ++y) {
        raw.push_back('\0'); // 行滤波类型 0 (None)
        const uint8_t* row = rgba.data() + static_cast<size_t>(y) * layout->width * 4;
        for (uint32_t x = 0; x < layout->width; ++x, row += 4) {
            raw.append(reinterpret_cast<const char*>(row), channels);
        }
    }

    auto compressed = deflateScanlines(raw);
    if (!compressed.has_value()) {
        return std::nullopt;
    }

    std::string ihdr;
    ihdr.reserve(13);
    appendU32BE(ihdr, layout->width);
    appendU32BE(ihdr, layout->height);
    ihdr.push_back(8);                                        // 位深
    ihdr.push_back(static_cast<char>(channels == 4 ? 6 : 2));  // 颜色类型: 6=RGBA, 2=RGB
    ihdr.push_back(0);                                        // 压缩方法: deflate
    ihdr.push_back(0);                                        // 滤波方法
    ihdr.push_back(0);                                        // 隔行扫描: 无

    std::string png;
    png.reserve(compressed->size() + 64);
    png.append("\x89PNG\r\n\x1a\n", 8);
    appendChunk(png, "IHDR", ihdr);
    appendChunk(png, "IDAT", *compressed);
    appendChunk(png, "IEND", {});
    return png;
}

} // namespace agent
} // namespace agentxx
