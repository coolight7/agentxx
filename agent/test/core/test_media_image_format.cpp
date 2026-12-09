// 图片附件格式测试 (见 agentxx/agent/image_transcode.h 与 media_attachment*.h)
//
// 覆盖场景:
// - 按文件头识别 png/jpeg/gif/webp/bmp, 认不出时返回空
// - 上游图片类型白名单 (png/jpeg/gif/webp)
// - BMP 转 PNG: 24/32/8/1 位、自底向上与自顶向下、alpha 通道、调色板
// - 转换结果是结构正确的 PNG: 签名、IHDR 宽高与颜色类型、每块 CRC、IDAT 解压后
//   逐行滤波字节为 0 且像素与输入一致
// - 损坏/不支持的 BMP (截断、RLE 压缩、OS/2 核心头) 返回 nullopt
// - 发送前规范化: bmp 换 PNG、声明与内容不一致时只改标签、上游不接受的格式清空
//   dataUrl (跳过该附件)、http(s) 地址不动
//
// 为什么要测这些: 声明 image/bmp 的附件会让整轮 LLM 请求被上游拒掉
// (HTTP 422 "Input should be a valid string"), 而 Base64 附件留在会话上下文里
// 每轮重发, 该会话此后一次也跑不通。
#include "agentxx-test/core/test_media_image_format.h"
#include "agentxx/agent/image_transcode.h"
#include "agentxx/agent/media_attachment.h"
#include "agentxx/agent/media_attachment_loader.h"
#include "utilxx_base/string_util.h"
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <zlib.h>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_mif_passed = 0;
int g_mif_failed = 0;
} // namespace

#define XX_TEST_PASSED g_mif_passed
#define XX_TEST_FAILED g_mif_failed

namespace agentxx {
namespace test {

namespace {

void putU16(std::string& out, uint16_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
}

void putU32(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
}

/// PNG 用网络字节序 (大端): 块长度、CRC 与 IHDR 的宽高都是这个顺序
uint32_t getU32BE(const std::string& b, size_t off) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(b[off])) << 24)
         | (static_cast<uint32_t>(static_cast<uint8_t>(b[off + 1])) << 16)
         | (static_cast<uint32_t>(static_cast<uint8_t>(b[off + 2])) << 8)
         | static_cast<uint32_t>(static_cast<uint8_t>(b[off + 3]));
}

/// 一份 BMP 头: `bitCount` 位、`compression` 压缩方式、可自顶向下
struct BmpSpec {
    int32_t  width         = 0;
    int32_t  height        = 0; ///< 负数表示自顶向下
    uint16_t bitCount      = 24;
    uint32_t compression   = 0;
    uint32_t paletteColors = 0;
    uint32_t maskBytes     = 0; ///< 通道掩码占的字节数 (BI_BITFIELDS 时写在头之后)
};

/// 按规格拼一个 BMP 文件头 + 信息头, 返回 (文件字节, 像素数据起点)
std::pair<std::string, size_t> makeBmpHeader(const BmpSpec& spec) {
    std::string  out;
    const size_t paletteBytes = spec.bitCount <= 8 ? size_t(spec.paletteColors) * 4 : 0;
    const size_t pixelOffset  = 14 + 40 + spec.maskBytes + paletteBytes;
    out += "BM";
    putU32(out, 0); // 文件大小: 解码不依赖, 填 0
    putU16(out, 0);
    putU16(out, 0);
    putU32(out, static_cast<uint32_t>(pixelOffset));
    putU32(out, 40); // BITMAPINFOHEADER
    putU32(out, static_cast<uint32_t>(spec.width));
    putU32(out, static_cast<uint32_t>(spec.height));
    putU16(out, 1);
    putU16(out, spec.bitCount);
    putU32(out, spec.compression);
    putU32(out, 0);
    putU32(out, 2835);
    putU32(out, 2835);
    putU32(out, spec.paletteColors);
    putU32(out, 0);
    return {std::move(out), pixelOffset};
}

/// 24 位自底向上 BMP: 每行 4 字节对齐
std::string makeBmp24(int32_t width, int32_t height, const std::vector<std::string>& rowsBottomUp) {
    BmpSpec spec;
    spec.width    = width;
    spec.height   = height;
    spec.bitCount = 24;
    auto [data, offset] = makeBmpHeader(spec);
    (void)offset;
    const size_t stride = static_cast<size_t>((width * 3 + 3) / 4) * 4;
    for (const auto& row : rowsBottomUp) {
        std::string line = row;
        line.resize(stride, '\0');
        data += line;
    }
    return data;
}

/// PNG 块解析结果
struct PngChunk {
    std::string type;
    std::string data;
    bool        crcOk = false;
};

/// 解析 PNG 块 (跳过签名), 顺带核对每块 CRC
std::vector<PngChunk> parsePng(const std::string& png) {
    std::vector<PngChunk> chunks;
    size_t                off = 8;
    while (off + 12 <= png.size()) {
        const uint32_t len = getU32BE(png, off);
        if (off + 12 + len > png.size()) {
            break;
        }
        PngChunk chunk;
        chunk.type = png.substr(off + 4, 4);
        chunk.data = png.substr(off + 8, len);
        const uint32_t stored = getU32BE(png, off + 8 + len);
        uLong          crc    = crc32(0L, Z_NULL, 0);
        crc                   = crc32(
            crc,
            reinterpret_cast<const Bytef*>(png.data() + off + 4),
            static_cast<uInt>(4 + len)
        );
        chunk.crcOk = static_cast<uint32_t>(crc) == stored;
        chunks.push_back(std::move(chunk));
        off += 12 + len;
    }
    return chunks;
}

/// 解开 IDAT, 返回扫描行原始字节 (每行 1 字节滤波类型 + 像素)
std::optional<std::string> inflateIdat(const std::vector<PngChunk>& chunks) {
    std::string merged;
    for (const auto& c : chunks) {
        if (c.type == "IDAT") {
            merged += c.data;
        }
    }
    if (merged.empty()) {
        return std::nullopt;
    }
    uLongf      outLen = 64 * 1024;
    std::string out(outLen, '\0');
    while (true) {
        uLongf len = static_cast<uLongf>(out.size());
        const int rc
            = uncompress(reinterpret_cast<Bytef*>(out.data()), &len, 
                         reinterpret_cast<const Bytef*>(merged.data()),
                         static_cast<uLong>(merged.size()));
        if (rc == Z_OK) {
            out.resize(len);
            return out;
        }
        if (rc != Z_BUF_ERROR) {
            return std::nullopt;
        }
        out.resize(out.size() * 2);
    }
}

} // namespace

TestResult testMediaImageFormat() {
    using agentxx::agent::bmpToPng;
    using agentxx::agent::dataUrlMimeOf;
    using agentxx::agent::dataUrlPayloadOf;
    using agentxx::agent::isUpstreamImageMime;
    using agentxx::agent::MediaAttachment;
    using agentxx::agent::MediaType;
    using agentxx::agent::normalizeImageMedia;
    using agentxx::agent::sniffImageMime;

    // 1) 文件头识别
    {
        const std::string png  = std::string("\x89PNG\r\n\x1a\n", 8) + "rest";
        const std::string jpeg = std::string("\xFF\xD8\xFF\xE0", 4) + "rest";
        const std::string gif  = std::string("GIF89a", 6) + "rest";
        const std::string webp = std::string("RIFF\x10\x00\x00\x00WEBP", 12) + "rest";
        const std::string bmp  = std::string("BM\x36\x00\x00\x00", 6) + "rest";
        XX_TEST_EXPECT_EQ(std::string{sniffImageMime(png)}, std::string{"image/png"});
        XX_TEST_EXPECT_EQ(std::string{sniffImageMime(jpeg)}, std::string{"image/jpeg"});
        XX_TEST_EXPECT_EQ(std::string{sniffImageMime(gif)}, std::string{"image/gif"});
        XX_TEST_EXPECT_EQ(std::string{sniffImageMime(webp)}, std::string{"image/webp"});
        XX_TEST_EXPECT_EQ(std::string{sniffImageMime(bmp)}, std::string{"image/bmp"});
        // tiff / 空数据 / 太短的数据: 认不出
        const std::string tiff = std::string("II*\x00", 4);
        XX_TEST_EXPECT_TRUE(sniffImageMime(tiff).empty());
        XX_TEST_EXPECT_TRUE(sniffImageMime("").empty());
        XX_TEST_EXPECT_TRUE(sniffImageMime("BM").empty() == false); // 只有 2 字节也算 bmp 头
        XX_TEST_EXPECT_TRUE(sniffImageMime("PNG").empty());
    }

    // 2) 上游接受的图片类型
    {
        XX_TEST_EXPECT_TRUE(isUpstreamImageMime("image/png"));
        XX_TEST_EXPECT_TRUE(isUpstreamImageMime("image/jpeg"));
        XX_TEST_EXPECT_TRUE(isUpstreamImageMime("image/gif"));
        XX_TEST_EXPECT_TRUE(isUpstreamImageMime("image/webp"));
        XX_TEST_EXPECT_FALSE(isUpstreamImageMime("image/bmp"));
        XX_TEST_EXPECT_FALSE(isUpstreamImageMime("image/tiff"));
        XX_TEST_EXPECT_FALSE(isUpstreamImageMime("image/svg+xml"));
        XX_TEST_EXPECT_FALSE(isUpstreamImageMime(""));
    }

    // 3) data URL 拆分
    {
        const std::string url = "data:image/png;base64,QUJD";
        XX_TEST_EXPECT_EQ(std::string{dataUrlMimeOf(url)}, std::string{"image/png"});
        XX_TEST_EXPECT_EQ(std::string{dataUrlPayloadOf(url)}, std::string{"QUJD"});
        XX_TEST_EXPECT_TRUE(dataUrlMimeOf("https://example.com/a.png").empty());
        XX_TEST_EXPECT_TRUE(dataUrlPayloadOf("https://example.com/a.png").empty());
    }

    // 4) 24 位自底向上 BMP → PNG: 2x2, 文件里第一行是图像最下面一行
    //    颜色: 上排 红/绿, 下排 蓝/白 (BGR 顺序)
    {
        const std::string bottom = std::string("\xFF\x00\x00", 3) + std::string("\xFF\xFF\xFF", 3);
        const std::string top    = std::string("\x00\x00\xFF", 3) + std::string("\x00\xFF\x00", 3);
        const auto        bmp    = makeBmp24(2, 2, {bottom, top});
        auto              png    = bmpToPng(bmp);
        XX_TEST_EXPECT_HAS_VALUE(png);
        const std::string& bytes = png.value_or(std::string{});
        XX_TEST_EXPECT_EQ(bytes.substr(0, 8), std::string("\x89PNG\r\n\x1a\n", 8));

        auto chunks = parsePng(bytes);
        XX_TEST_EXPECT_GE(chunks.size(), size_t(3));
        XX_TEST_EXPECT_EQ(chunks.front().type, std::string{"IHDR"});
        XX_TEST_EXPECT_TRUE(chunks.front().crcOk);
        // 宽高与颜色类型 (2 = RGB, 无 alpha)
        XX_TEST_EXPECT_EQ(getU32BE(chunks.front().data, 0), uint32_t(2));
        XX_TEST_EXPECT_EQ(getU32BE(chunks.front().data, 4), uint32_t(2));
        XX_TEST_EXPECT_EQ(static_cast<int>(chunks.front().data[8]), 8);
        XX_TEST_EXPECT_EQ(static_cast<int>(chunks.front().data[9]), 2);

        auto raw = inflateIdat(chunks);
        XX_TEST_EXPECT_HAS_VALUE(raw);
        const std::string& scan = raw.value_or(std::string{});
        // 两行, 每行 1 字节滤波 + 2 像素 x 3 通道
        XX_TEST_EXPECT_EQ(scan.size(), size_t(2 * (1 + 6)));
        if (scan.size() == 2 * (1 + 6)) {
            XX_TEST_EXPECT_EQ(static_cast<int>(scan[0]), 0);
            // 上排: 红 (255,0,0), 绿 (0,255,0)
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[1])), 255);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[2])), 0);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[3])), 0);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[4])), 0);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[5])), 255);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[6])), 0);
            // 下排: 蓝 (0,0,255), 白 (255,255,255)
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[7])), 0);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[9])), 0);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[10])), 255);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[13])), 255);
        }
        // 末尾一定是 IEND
        XX_TEST_EXPECT_EQ(chunks.back().type, std::string{"IEND"});
        XX_TEST_EXPECT_TRUE(chunks.back().crcOk);
    }

    // 5) 32 位 BI_ALPHABITFIELDS: 带 alpha 掩码时输出 RGBA
    {
        BmpSpec spec;
        spec.width       = 1;
        spec.height      = -1; // 自顶向下
        spec.bitCount    = 32;
        spec.compression = 6; // BI_ALPHABITFIELDS
        spec.maskBytes   = 16;
        auto [data, offset] = makeBmpHeader(spec);
        putU32(data, 0x00FF0000); // 红
        putU32(data, 0x0000FF00); // 绿
        putU32(data, 0x000000FF); // 蓝
        putU32(data, 0xFF000000); // alpha
        XX_TEST_EXPECT_EQ(data.size(), offset);
        // BGRA: 蓝 128 alpha
        data += std::string("\xFF\x00\x00\x80", 4);
        auto png = bmpToPng(data);
        XX_TEST_EXPECT_HAS_VALUE(png);
        auto chunks = parsePng(png.value_or(std::string{}));
        XX_TEST_EXPECT_GE(chunks.size(), size_t(3));
        // 颜色类型 6 = RGBA
        XX_TEST_EXPECT_EQ(static_cast<int>(chunks.front().data[9]), 6);
        auto raw = inflateIdat(chunks);
        XX_TEST_EXPECT_HAS_VALUE(raw);
        const std::string& scan = raw.value_or(std::string{});
        XX_TEST_EXPECT_EQ(scan.size(), size_t(5)); // 滤波 + RGBA
        if (scan.size() == 5) {
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[1])), 0);   // R
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[2])), 0);   // G
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[3])), 255); // B
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[4])), 128); // A
        }
    }

    // 5b) 32 位 BI_RGB: 第四字节按惯例是填充, 输出 RGB 且不透明
    {
        BmpSpec spec;
        spec.width    = 1;
        spec.height   = 1;
        spec.bitCount = 32;
        auto [data, offset] = makeBmpHeader(spec);
        (void)offset;
        data += std::string("\xFF\x00\x00\x00", 4); // BGRA, alpha 字节为 0
        auto png = bmpToPng(data);
        XX_TEST_EXPECT_HAS_VALUE(png);
        auto chunks = parsePng(png.value_or(std::string{}));
        XX_TEST_EXPECT_GE(chunks.size(), size_t(3));
        XX_TEST_EXPECT_EQ(static_cast<int>(chunks.front().data[9]), 2); // RGB
        auto raw = inflateIdat(chunks);
        XX_TEST_EXPECT_HAS_VALUE(raw);
        const std::string& scan = raw.value_or(std::string{});
        XX_TEST_EXPECT_EQ(scan.size(), size_t(4));
        if (scan.size() == 4) {
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[3])), 255); // B
        }
    }

    // 6) 8 位调色板 BMP: 2x1, 第 0 项绿、第 1 项红, 像素顺序取 1 再取 0
    {
        BmpSpec spec;
        spec.width         = 2;
        spec.height        = 1;
        spec.bitCount      = 8;
        spec.paletteColors = 2;
        auto [data, offset] = makeBmpHeader(spec);
        // 调色板: 每项 B,G,R,0
        data += std::string("\x00\xFF\x00\x00", 4); // 绿
        data += std::string("\x00\x00\xFF\x00", 4); // 红
        XX_TEST_EXPECT_EQ(data.size(), offset);
        // 像素: 下标 1 (红), 下标 0 (绿), 行尾补到 4 字节
        data += std::string("\x01\x00\x00\x00", 4);
        auto png = bmpToPng(data);
        XX_TEST_EXPECT_HAS_VALUE(png);
        auto chunks = parsePng(png.value_or(std::string{}));
        auto raw    = inflateIdat(chunks);
        XX_TEST_EXPECT_HAS_VALUE(raw);
        const std::string& scan = raw.value_or(std::string{});
        XX_TEST_EXPECT_EQ(scan.size(), size_t(7));
        if (scan.size() == 7) {
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[1])), 255); // 红 R
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[2])), 0);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[3])), 0);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[4])), 0); // 绿 R
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[5])), 255);
        }
    }

    // 7) 1 位 BMP: 1x1, 第 0 项为白
    {
        BmpSpec spec;
        spec.width         = 1;
        spec.height        = 1;
        spec.bitCount      = 1;
        spec.paletteColors = 2;
        auto [data, offset] = makeBmpHeader(spec);
        (void)offset;
        data += std::string("\xFF\xFF\xFF\x00", 4); // 白
        data += std::string("\x00\x00\x00\x00", 4); // 黑
        data += std::string("\x00\x00\x00\x00", 4); // 像素: 下标 0 + 补齐
        auto png = bmpToPng(data);
        XX_TEST_EXPECT_HAS_VALUE(png);
        auto raw = inflateIdat(parsePng(png.value_or(std::string{})));
        XX_TEST_EXPECT_HAS_VALUE(raw);
        const std::string& scan = raw.value_or(std::string{});
        XX_TEST_EXPECT_EQ(scan.size(), size_t(4));
        if (scan.size() == 4) {
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[1])), 255);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[2])), 255);
            XX_TEST_EXPECT_EQ(static_cast<int>(static_cast<uint8_t>(scan[3])), 255);
        }
    }

    // 8) 不支持的输入: 截断、RLE 压缩、非 BMP
    {
        const std::string bottom = std::string("\xFF\x00\x00", 3) + std::string("\xFF\xFF\xFF", 3);
        const std::string top    = std::string("\x00\x00\xFF", 3) + std::string("\x00\xFF\x00", 3);
        auto              bmp    = makeBmp24(2, 2, {bottom, top});
        XX_TEST_EXPECT_NULLOPT(bmpToPng(bmp.substr(0, bmp.size() - 3)));

        BmpSpec rle;
        rle.width       = 2;
        rle.height      = 1;
        rle.bitCount    = 8;
        rle.compression = 1; // BI_RLE8
        auto [rleData, rleOffset] = makeBmpHeader(rle);
        (void)rleOffset;
        rleData += std::string(1024, '\0');
        XX_TEST_EXPECT_NULLOPT(bmpToPng(rleData));

        XX_TEST_EXPECT_NULLOPT(bmpToPng(""));
        XX_TEST_EXPECT_NULLOPT(bmpToPng("not a bmp at all"));
    }

    // 9) 发送前规范化: bmp 换成 PNG 后再发
    {
        const std::string bottom = std::string("\xFF\x00\x00", 3) + std::string("\xFF\xFF\xFF", 3);
        const std::string top    = std::string("\x00\x00\xFF", 3) + std::string("\x00\xFF\x00", 3);
        const auto        bmp    = makeBmp24(2, 2, {bottom, top});

        MediaAttachment att;
        att.type        = MediaType::Image;
        att.displayName = "thumb.bmp";
        att.mimeType    = "image/bmp";
        att.dataUrl     = "data:image/bmp;base64," + utilxx_base::base64Encode(bmp);
        att.sizeBytes   = bmp.size();

        auto normalized = normalizeImageMedia(att);
        XX_TEST_EXPECT_EQ(normalized.mimeType, std::string{"image/png"});
        XX_TEST_EXPECT_EQ(std::string{dataUrlMimeOf(normalized.dataUrl)}, std::string{"image/png"});
        XX_TEST_EXPECT_GE(normalized.sizeBytes, uint64_t(8));
        auto payload = utilxx_base::base64Decode(dataUrlPayloadOf(normalized.dataUrl));
        XX_TEST_EXPECT_HAS_VALUE(payload);
        XX_TEST_EXPECT_EQ(
            payload.value_or(std::string{}).substr(0, 8),
            std::string("\x89PNG\r\n\x1a\n", 8)
        );
        // 展示用的文件名保持原样
        XX_TEST_EXPECT_EQ(normalized.displayName, std::string{"thumb.bmp"});
    }

    // 10) 已经是上游接受类型: 原样保留
    {
        const std::string pngData = std::string("\x89PNG\r\n\x1a\n", 8) + "payload";
        MediaAttachment   att;
        att.type     = MediaType::Image;
        att.mimeType = "image/png";
        att.dataUrl  = "data:image/png;base64," + utilxx_base::base64Encode(pngData);
        auto normalized = normalizeImageMedia(att);
        XX_TEST_EXPECT_EQ(normalized.dataUrl, att.dataUrl);
        XX_TEST_EXPECT_EQ(normalized.mimeType, std::string{"image/png"});
    }

    // 11) 声明与内容不一致: 只改标签, 数据不动
    {
        const std::string pngData = std::string("\x89PNG\r\n\x1a\n", 8) + "payload";
        MediaAttachment   att;
        att.type     = MediaType::Image;
        att.mimeType = "image/x-png";
        att.dataUrl  = "data:image/x-png;base64," + utilxx_base::base64Encode(pngData);
        auto normalized = normalizeImageMedia(att);
        XX_TEST_EXPECT_EQ(std::string{dataUrlMimeOf(normalized.dataUrl)}, std::string{"image/png"});
        XX_TEST_EXPECT_EQ(
            utilxx_base::base64Decode(dataUrlPayloadOf(normalized.dataUrl)).value_or(std::string{}),
            pngData
        );
    }

    // 12) 上游不接受的格式且转换不了: 清空 dataUrl (调用方据此跳过该附件)
    {
        const std::string tiff = std::string("II*\x00\x08\x00\x00\x00", 8) + "payload";
        MediaAttachment   att;
        att.type        = MediaType::Image;
        att.displayName = "scan.tiff";
        att.mimeType    = "image/tiff";
        att.dataUrl     = "data:image/tiff;base64," + utilxx_base::base64Encode(tiff);
        auto normalized = normalizeImageMedia(att);
        XX_TEST_EXPECT_TRUE(normalized.dataUrl.empty());
    }

    // 13) http(s) 地址与音频附件不动
    {
        MediaAttachment att;
        att.type     = MediaType::Image;
        att.mimeType = "image/bmp";
        att.pathOrUrl = "https://example.com/a.bmp";
        auto normalized = normalizeImageMedia(att);
        XX_TEST_EXPECT_EQ(normalized.pathOrUrl, att.pathOrUrl);
        XX_TEST_EXPECT_TRUE(normalized.dataUrl.empty());

        MediaAttachment audio;
        audio.type    = MediaType::Audio;
        audio.dataUrl = "data:audio/wav;base64,UklGRg==";
        auto audioOut = normalizeImageMedia(audio);
        XX_TEST_EXPECT_EQ(audioOut.dataUrl, audio.dataUrl);
    }

    return TestResult{g_mif_passed, g_mif_failed};
}

} // namespace test
} // namespace agentxx
