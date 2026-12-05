/// OCR 插件共用的数据类型
#ifndef AGENTXX_PADDLE_OCR_TYPES_H
#define AGENTXX_PADDLE_OCR_TYPES_H

#include <cstdint>
#include <string>
#include <vector>

namespace agentxx_paddle_ocr {

/// 解码后的图片: 每个像素三个通道, 顺序为 R、G、B, 行优先
struct Image {
    int                  width  = 0;
    int                  height = 0;
    std::vector<uint8_t> rgb;

    bool empty() const noexcept { return width <= 0 || height <= 0 || rgb.empty(); }

    /// 按像素坐标取颜色; 越界时返回黑色
    void pixelAt(int x, int y, uint8_t& r, uint8_t& g, uint8_t& b) const noexcept {
        if (x < 0 || y < 0 || x >= width || y >= height) {
            r = g = b = 0;
            return;
        }
        const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(width)
                          + static_cast<size_t>(x))
                         * 3;
        r = rgb[i];
        g = rgb[i + 1];
        b = rgb[i + 2];
    }
};

/// 文本框 (原图像素坐标, 左上角 + 右下角)
struct TextBox {
    float x1 = 0;
    float y1 = 0;
    float x2 = 0;
    float y2 = 0;

    float width() const noexcept { return x2 - x1; }
    float height() const noexcept { return y2 - y1; }
    float centerY() const noexcept { return (y1 + y2) * 0.5f; }
};

/// 一行识别结果
struct TextLine {
    std::string text;
    float       score = 0;
    TextBox     box;
};

/// 一个段落 (若干行, 按阅读顺序)
struct TextParagraph {
    std::vector<TextLine> lines;
};

/// 输出选项
struct TextBuildOptions {
    /// 保留换行与段落; false 时按阅读顺序拼成一段
    bool keepStructure = true;
    /// 输出 markdown (段落间空行、列表与标题规整); false 时输出纯文本
    bool markdown = true;
};

/// 版面区域的类型 (和 PP-DocLayout 的标签对应, 不认识的标签落在 Other)
enum class RegionKind {
    Text,
    DocTitle,
    ParagraphTitle,
    FigureTitle,
    Table,
    Formula,
    Figure,
    Header,
    Footer,
    Other,
};

/// 一个版面区域: 位置、类型与识别结果
struct OcrRegion {
    RegionKind            kind = RegionKind::Text;
    TextBox               box;
    float                 score = 0;
    /// 阅读顺序 (从小到大)
    int                   order = 0;
    /// 区域内的文字行
    std::vector<TextLine> lines;
    /// 表格等特殊区域的渲染结果 (markdown/HTML); 普通文字区域为空
    std::string           markdown;

    bool textLike() const noexcept {
        return kind == RegionKind::Text || kind == RegionKind::DocTitle
               || kind == RegionKind::ParagraphTitle || kind == RegionKind::FigureTitle
               || kind == RegionKind::Header || kind == RegionKind::Footer
               || kind == RegionKind::Other;
    }
};

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_TYPES_H */
