/// 表格结构解码与 HTML 生成
///
/// 这部分不依赖推理, 便于单独测试: SLANet_plus 输出每个位置的类别概率与单元格框,
/// 这里按 PaddleOCR 的 TableLabelDecode 规则还原出结构 token、单元格框与 HTML。
#ifndef AGENTXX_PADDLE_OCR_TABLE_CODEC_H
#define AGENTXX_PADDLE_OCR_TABLE_CODEC_H

#include "ocr_types.h"

#include <string>
#include <string_view>
#include <vector>

namespace agentxx_paddle_ocr {

/// 一个单元格
struct TableCell {
    /// 轴对齐包围盒 (与识别结果同一坐标系)
    TextBox box;
    int     colspan = 1;
    int     rowspan = 1;
    /// 单元格内识别出的文字 (按框分配后填写)
    std::string text;
};

/// 结构解码结果
struct TableStructure {
    std::vector<TableCell>   cells;
    /// 结构 token (已去掉 sos/eos)
    std::vector<std::string> tokens;
};

/// 建解码表
/// - 与 PaddleOCR 的 TableLabelDecode 一致: `mergeNoSpan` 时去掉 `<td>`、补 `<td></td>`,
///   然后前后各加 `sos` / `eos`
std::vector<std::string> buildTableDict(std::vector<std::string> chars, bool mergeNoSpan);

/// 是否是单元格起始 token (`<td>` / `<td` / `<td></td>`)
bool isTableCellToken(std::string_view token);

/// 解码结构
/// - [scores] 形状 [tokenCount, classCount], 行优先
/// - [boxes] 形状 [tokenCount, 8] (四个点的 x,y), 归一化到 0..1
/// - [scale] 归一化坐标还原成像素时乘的系数 (原图长边)
TableStructure decodeTableStructure(
    const std::vector<float>&       scores,
    int                             tokenCount,
    int                             classCount,
    const std::vector<std::string>& dict,
    const std::vector<float>&       boxes,
    float                           scale
);

/// 按单元格框把文字行分配到单元格: 行中心落在框内就算该单元格
void assignCellText(std::vector<TableCell>& cells, const std::vector<TextLine>& lines);

/// 生成 HTML 表格
std::string renderTableHtml(const TableStructure& structure);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_TABLE_CODEC_H */
