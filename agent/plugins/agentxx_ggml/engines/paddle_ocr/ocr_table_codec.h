/// 表格结构解码（移植自旧插件的 table_codec）
///
/// SLANet_plus 输出每个位置的类别概率与单元格框，这里按 PaddleOCR 的
/// TableLabelDecode 规则还原出结构 token、单元格框与文字。
#pragma once

#include "ocr_types.h"

#include <string>
#include <string_view>
#include <vector>

namespace agentxx_ggml::ocr {

/// 是否是单元格起始 token（`<td>` / `<td` / `<td></td>`）
bool isTableCellToken(std::string_view token);

/// 解码结构
/// - `scores` 形状 [tokenCount, classCount]，行优先
/// - `boxes` 形状 [tokenCount, 8]（四个点的 x, y），归一化到 0..1
/// - `scale` 归一化坐标还原成像素时乘的系数（原图长边）
TableStructure decodeTableStructure(
    const std::vector<float>&       scores,
    int                             tokenCount,
    int                             classCount,
    const std::vector<std::string>& dict,
    const std::vector<float>&       boxes,
    float                           scale
);

/// 按单元格框把文字行分配到单元格：行中心落在框内就算该单元格
void assignCellText(std::vector<TableCell>& cells, const std::vector<TextLine>& lines);

} // namespace agentxx_ggml::ocr
