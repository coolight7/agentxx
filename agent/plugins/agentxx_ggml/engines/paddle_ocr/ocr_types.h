/// paddle-ocr 引擎内部用的数据类型：图片、文本框、区域与表格
///
/// 与旧插件 `agentxx_paddle_ocr` 的 `ocr_types.h` / `table_codec.h` 定义一致，
/// 由流水线在最后转成 `agentxx_ggml::OcrResult`。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace agentxx_ggml::ocr {

/// 解码后的图片：每个像素三个通道，顺序为 R、G、B，行优先
struct Image {
    int                  width  = 0;
    int                  height = 0;
    std::vector<uint8_t> rgb;

    bool empty() const noexcept { return width <= 0 || height <= 0 || rgb.empty(); }

    /// 取坐标处像素；越界返回黑色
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

/// 文本框：左上角与右下角，单位是图片像素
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

/// 版面区域类型（与 PP-DocLayout 的标签对应，不认识的标签落在 Other）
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

/// 表格单元格
struct TableCell {
    TextBox     box;
    int         colspan = 1;
    int         rowspan = 1;
    std::string text;
};

/// 表格结构：token 序列（已去掉 sos / eos）与单元格
struct TableStructure {
    std::vector<TableCell>   cells;
    std::vector<std::string> tokens;
};

/// 版面区域：位置、类型、阅读顺序、文字行或表格结构
struct OcrRegion {
    RegionKind             kind = RegionKind::Text;
    TextBox                box;
    float                  score = 0;
    int                    order = 0;
    std::vector<TextLine>  lines;
    /// 表格区域的结构；非表格区域为空
    TableStructure         table;
};

} // namespace agentxx_ggml::ocr
