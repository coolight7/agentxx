/// 文本框整理与文本生成的实现
#include "ocr_layout.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace agentxx_paddle_ocr {

namespace {

/// 纵向重叠比例 (以较矮的框为基准)
float verticalOverlap(const TextBox& a, const TextBox& b) {
    const float top    = std::max(a.y1, b.y1);
    const float bottom = std::min(a.y2, b.y2);
    const float shared = bottom - top;
    if (shared <= 0) {
        return 0;
    }
    const float minHeight = std::max(1.0f, std::min(a.height(), b.height()));
    return shared / minHeight;
}

/// 两个框在水平方向上的间隙 (重叠时为负)
float horizontalGap(const TextBox& a, const TextBox& b) {
    if (a.x2 < b.x1) {
        return b.x1 - a.x2;
    }
    if (b.x2 < a.x1) {
        return a.x1 - b.x2;
    }
    return -std::min(a.x2, b.x2) + std::max(a.x1, b.x1);
}

/// 取行高中位数; 空输入返回 1
float medianHeight(const std::vector<TextLine>& lines) {
    if (lines.empty()) {
        return 1;
    }
    std::vector<float> heights;
    heights.reserve(lines.size());
    for (const auto& line : lines) {
        const float h = line.box.height();
        if (h > 0) {
            heights.push_back(h);
        }
    }
    if (heights.empty()) {
        return 1;
    }
    const size_t mid = heights.size() / 2;
    std::nth_element(heights.begin(), heights.begin() + mid, heights.end());
    return std::max(1.0f, heights[mid]);
}

bool isAsciiWordChar(char ch) {
    const auto uch = static_cast<unsigned char>(ch);
    return (uch >= '0' && uch <= '9') || (uch >= 'A' && uch <= 'Z')
           || (uch >= 'a' && uch <= 'z');
}

/// 判断文本末尾是否为多字节字符 (UTF-8 续字节不是首字节)
bool endsWithMultibyte(std::string_view text) {
    return !text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80;
}

bool startsWithMultibyte(std::string_view text) {
    return !text.empty() && (static_cast<unsigned char>(text.front()) & 0x80) != 0;
}

/// 一行是否以列表标记开头; 是的话把标记换成 markdown 形式
bool startsWithListMarker(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    static constexpr std::string_view kBullets[] = {
        "\xE2\x80\xA2", // •
        "\xC2\xB7",     // ·
        "\xE2\x96\xAA", // ▪
        "\xE2\x97\x8F", // ●
        "\xE2\x97\xA6", // ○
        "\xE2\x97\x86", // ◆
        "\xE2\x96\xA0", // ■
    };
    for (const auto bullet : kBullets) {
        if (text.rfind(bullet, 0) == 0) {
            return true;
        }
    }
    if (text[0] == '-' || text[0] == '*' || text[0] == '+') {
        return text.size() == 1 || text[1] == ' ' || text[1] == '\t';
    }
    size_t digits = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') {
        ++digits;
    }
    if (digits == 0 || digits >= text.size()) {
        return false;
    }
    if (text.compare(digits, 3, "\xE3\x80\x81") == 0) { // 、
        return true;
    }
    if (text[digits] != '.' && text[digits] != ')') {
        return false;
    }
    // "1." 后面要有空白或已经是行尾, 避免把 "1.5 倍" 当成列表
    return digits + 1 >= text.size() || text[digits + 1] == ' ' || text[digits + 1] == '\t';
}

bool normalizeListMarker(std::string& text) {
    if (text.empty()) {
        return false;
    }
    // 常见项目符号: 换成 "- "
    static constexpr std::string_view kBullets[] = {
        "\xE2\x80\xA2", // •
        "\xC2\xB7",     // ·
        "\xE2\x96\xAA", // ▪
        "\xE2\x97\x8F", // ●
        "\xE2\x97\xA6", // ○
        "\xE2\x97\x86", // ◆
        "\xE2\x96\xA0", // ■
    };
    for (const auto bullet : kBullets) {
        if (text.rfind(bullet, 0) == 0) {
            size_t tail = bullet.size();
            while (tail < text.size() && (text[tail] == ' ' || text[tail] == '\t')) {
                ++tail;
            }
            text = "- " + text.substr(tail);
            return true;
        }
    }
    if (text[0] == '-' || text[0] == '*' || text[0] == '+') {
        if (text.size() > 1 && text[1] != ' ' && text[1] != '\t') {
            return false;
        }
        size_t tail = 1;
        while (tail < text.size() && (text[tail] == ' ' || text[tail] == '\t')) {
            ++tail;
        }
        text = "- " + text.substr(tail);
        return true;
    }
    // 有序列表: "1、" / "1)" / "1."
    size_t digits = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') {
        ++digits;
    }
    if (digits > 0 && digits < text.size()) {
        size_t markerBytes = 0;
        if (text.compare(digits, 3, "\xE3\x80\x81") == 0) {
            markerBytes = 3;
        } else if (text[digits] == '.' || text[digits] == ')') {
            markerBytes = 1;
        }
        if (markerBytes > 0 && markerBytes == 1
            && digits + 1 < text.size() && text[digits + 1] != ' '
            && text[digits + 1] != '\t') {
            return false;
        }
        if (markerBytes > 0) {
            size_t tail = digits + markerBytes;
            while (tail < text.size() && (text[tail] == ' ' || text[tail] == '\t')) {
                ++tail;
            }
            text = text.substr(0, digits) + ". " + text.substr(tail);
            return true;
        }
    }
    return false;
}

/// 统计 UTF-8 字符数 (只用于标题长度判断, 不需要精确)
size_t utf8CharCount(std::string_view text) {
    size_t count = 0;
    for (const char ch : text) {
        if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) {
            ++count;
        }
    }
    return count;
}

std::string joinParagraphLines(const std::vector<TextLine>& lines) {
    std::string text;
    for (const auto& line : lines) {
        if (line.text.empty()) {
            continue;
        }
        if (text.empty()) {
            text = line.text;
        } else {
            text = joinLineText(text, line.text);
        }
    }
    return text;
}

} // namespace

std::string joinLineText(std::string_view left, std::string_view right) {
    if (left.empty()) {
        return std::string{right};
    }
    if (right.empty()) {
        return std::string{left};
    }
    std::string out{left};
    const bool needsSpace = isAsciiWordChar(left.back()) && isAsciiWordChar(right.front())
                            && !endsWithMultibyte(left) && !startsWithMultibyte(right);
    if (needsSpace) {
        out.push_back(' ');
    }
    out.append(right);
    return out;
}

std::vector<TextParagraph> groupParagraphs(std::vector<TextLine> lines) {
    std::vector<TextParagraph> paragraphs;
    // 去掉空文字, 并按从上到下、从左到右排序
    lines.erase(
        std::remove_if(
            lines.begin(),
            lines.end(),
            [](const TextLine& line) { return line.text.empty(); }
        ),
        lines.end()
    );
    if (lines.empty()) {
        return paragraphs;
    }
    std::sort(lines.begin(), lines.end(), [](const TextLine& a, const TextLine& b) {
        if (std::abs(a.box.centerY() - b.box.centerY()) > 0.5f * std::min(a.box.height(), b.box.height())) {
            return a.box.centerY() < b.box.centerY();
        }
        return a.box.x1 < b.box.x1;
    });

    const float lineHeight = medianHeight(lines);

    // 同一视觉行里的碎片合并成一行: 纵向重叠足够, 且水平间隙很小
    std::vector<TextLine> merged;
    merged.reserve(lines.size());
    for (auto& line : lines) {
        if (!merged.empty()) {
            auto& last = merged.back();
            const bool sameRow = verticalOverlap(last.box, line.box) >= 0.6f;
            const bool close   = horizontalGap(last.box, line.box)
                               <= 1.2f * std::min(lineHeight, std::min(last.box.height(), line.box.height()));
            if (sameRow && close) {
                last.text = joinLineText(last.text, line.text);
                last.score = std::min(last.score, line.score);
                last.box.x1 = std::min(last.box.x1, line.box.x1);
                last.box.y1 = std::min(last.box.y1, line.box.y1);
                last.box.x2 = std::max(last.box.x2, line.box.x2);
                last.box.y2 = std::max(last.box.y2, line.box.y2);
                continue;
            }
        }
        merged.push_back(std::move(line));
    }

    // 按垂直间距切段; 明显更高的一行单独成段 (标题)
    TextParagraph current;
    float         lastBottom = 0;
    for (const auto& line : merged) {
        const bool tall = line.box.height() >= 1.45f * lineHeight
                          && utf8CharCount(line.text) <= 40;
        bool newParagraph = current.lines.empty();
        if (!newParagraph) {
            const float gap = line.box.y1 - lastBottom;
            newParagraph    = gap > 0.65f * lineHeight;
            if (!newParagraph && tall) {
                newParagraph = true;
            }
            // 列表项各自成段: 否则多个条目会被拼成一行
            if (!newParagraph
                && (startsWithListMarker(line.text)
                    || startsWithListMarker(current.lines.front().text))) {
                newParagraph = true;
            }
        }
        if (newParagraph && !current.lines.empty()) {
            paragraphs.push_back(std::move(current));
            current = TextParagraph{};
        }
        current.lines.push_back(line);
        lastBottom = line.box.y2;
    }
    if (!current.lines.empty()) {
        paragraphs.push_back(std::move(current));
    }
    return paragraphs;
}

std::string buildText(
    const std::vector<TextParagraph>& paragraphs,
    const TextBuildOptions&           options
) {
    if (paragraphs.empty()) {
        return {};
    }
    if (!options.keepStructure) {
        std::string out;
        for (const auto& paragraph : paragraphs) {
            for (const auto& line : paragraph.lines) {
                if (line.text.empty()) {
                    continue;
                }
                if (out.empty()) {
                    out = line.text;
                } else {
                    out = joinLineText(out, line.text);
                }
            }
        }
        return out;
    }

    // 行高中位数用于判断标题
    std::vector<TextLine> allLines;
    for (const auto& paragraph : paragraphs) {
        allLines.insert(allLines.end(), paragraph.lines.begin(), paragraph.lines.end());
    }
    const float lineHeight = medianHeight(allLines);

    std::string out;
    bool        previousIsList = false;
    for (size_t i = 0; i < paragraphs.size(); ++i) {
        const auto& paragraph = paragraphs[i];
        std::string text      = joinParagraphLines(paragraph.lines);
        if (text.empty()) {
            continue;
        }
        bool isList = false;
        if (options.markdown) {
            bool heading = paragraph.lines.size() == 1
                           && paragraph.lines.front().box.height() >= 1.45f * lineHeight
                           && utf8CharCount(text) <= 40;
            isList = normalizeListMarker(text);
            if (heading) {
                text = "## " + text;
            }
        }
        if (!out.empty()) {
            // 相邻列表项之间只换行, 保持为同一个 markdown 列表
            if (options.markdown && previousIsList && isList) {
                out += "\n";
            } else {
                out += options.markdown ? "\n\n" : "\n";
            }
        }
        out += text;
        previousIsList = isList;
    }
    return out;
}

std::string renderText(std::vector<TextLine> lines, const TextBuildOptions& options) {
    return buildText(groupParagraphs(std::move(lines)), options);
}

namespace {

/// 一个区域内的行拼成一段文字
std::string joinLines(const std::vector<TextLine>& lines) {
    std::string text;
    for (const auto& line : lines) {
        if (line.text.empty()) {
            continue;
        }
        if (text.empty()) {
            text = line.text;
        } else {
            text = joinLineText(text, line.text);
        }
    }
    return text;
}

} // namespace

void orderRegions(std::vector<OcrRegion>& regions) {
    if (regions.empty()) {
        return;
    }
    std::stable_sort(
        regions.begin(),
        regions.end(),
        [](const OcrRegion& left, const OcrRegion& right) {
            const float overlap = std::min(left.box.y2, right.box.y2)
                                  - std::max(left.box.y1, right.box.y1);
            const float smaller = std::min(left.box.height(), right.box.height());
            // 纵向重叠超过一半当作同一行, 同一行内先左后右
            if (smaller > 0.0f && overlap > smaller * 0.5f) {
                return left.box.x1 < right.box.x1;
            }
            return left.box.y1 < right.box.y1;
        }
    );
    for (size_t i = 0; i < regions.size(); ++i) {
        regions[i].order = static_cast<int>(i);
    }
}

std::string renderTableBlock(
    std::string_view             tableText,
    const std::vector<TextLine>& lines,
    const TextBuildOptions&      options
) {
    // HTML 表格只在"保留结构 + markdown"时才是想要的输出形式
    if (!tableText.empty() && options.keepStructure && options.markdown) {
        return std::string{tableText};
    }
    if (!lines.empty()) {
        return renderText(lines, options);
    }
    return std::string{tableText};
}

std::string renderRegions(
    const std::vector<OcrRegion>& regions,
    const TextBuildOptions&       options
) {
    std::string out;
    for (const auto& region : regions) {
        std::string text;
        switch (region.kind) {
            case RegionKind::DocTitle:
                text = joinLines(region.lines);
                if (options.markdown && !text.empty()) {
                    text = "# " + text;
                }
                break;
            case RegionKind::ParagraphTitle:
            case RegionKind::FigureTitle:
                text = joinLines(region.lines);
                if (options.markdown && !text.empty()) {
                    text = "## " + text;
                }
                break;
            case RegionKind::Table:
                text = renderTableBlock(region.markdown, region.lines, options);
                break;
            case RegionKind::Formula:
                text = joinLines(region.lines);
                if (options.markdown && !text.empty()) {
                    text = "$$" + text + "$$";
                }
                break;
            case RegionKind::Figure:
                // 图片区域没有文字, 只在保留结构时给一个占位
                if (options.keepStructure && options.markdown) {
                    text = "[figure]";
                }
                break;
            default:
                if (!region.lines.empty()) {
                    text = renderText(region.lines, options);
                }
                break;
        }
        if (text.empty()) {
            continue;
        }
        if (!out.empty()) {
            out += options.markdown ? "\n\n" : "\n";
        }
        out += text;
    }
    return out;
}

} // namespace agentxx_paddle_ocr
