/// 把识别出的文本框整理成段落, 并按需要输出纯文本或 markdown
#ifndef AGENTXX_PADDLE_OCR_OCR_LAYOUT_H
#define AGENTXX_PADDLE_OCR_OCR_LAYOUT_H

#include "ocr_types.h"

#include <string>
#include <string_view>
#include <vector>

namespace agentxx_paddle_ocr {

/// 按阅读顺序整理文本框: 同一行的碎片先合并, 再按垂直间距切成段落
/// - 输入可以是检测出的任意顺序; 返回按从上到下、从左到右排列
std::vector<TextParagraph> groupParagraphs(std::vector<TextLine> lines);

/// 生成最终文本
/// - `keepStructure = false` 时忽略段落, 按阅读顺序把文字拼成一段
/// - `markdown = true` 时段落之间空行, 识别标题与列表
std::string buildText(
    const std::vector<TextParagraph>& paragraphs,
    const TextBuildOptions&           options
);

/// 一步到位: 整理并生成文本
std::string renderText(std::vector<TextLine> lines, const TextBuildOptions& options);

/// 两段文字拼接时的分隔符规则: 两边都是 ASCII 词字符时补一个空格, 中文之间不补
std::string joinLineText(std::string_view left, std::string_view right);

/// 按阅读顺序给版面区域编号: 先从上到下, 纵向重叠的区域按从左到右
void orderRegions(std::vector<OcrRegion>& regions);

/// 按区域类型拼文本: 标题加 `#`、表格用区域自己的 markdown、其余按段落整理
std::string renderRegions(
    const std::vector<OcrRegion>& regions,
    const TextBuildOptions&       options
);

/// 表格正文: 保留结构且要 markdown 时用表格文本 (HTML), 否则用同一批行按 [renderText] 渲染
/// - `tableText` 是表格结构渲染出的文本 (空 = 没有表格结构)
std::string renderTableBlock(
    std::string_view              tableText,
    const std::vector<TextLine>&  lines,
    const TextBuildOptions&       options
);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_OCR_LAYOUT_H */
