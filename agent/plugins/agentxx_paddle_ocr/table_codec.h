/// 表格结果的 HTML 渲染
///
/// 结构解码（token 序列与单元格框）已经在 agentxx_ggml 的 OCR 引擎里做完，
/// 能力返回的就是 token 序列与单元格；这里只负责拼成 HTML。
#ifndef AGENTXX_PADDLE_OCR_TABLE_CODEC_H
#define AGENTXX_PADDLE_OCR_TABLE_CODEC_H

#include "ocr_types.h"

#include <string>
#include <string_view>
#include <vector>

namespace agentxx_paddle_ocr {

/// 一个单元格
struct TableCell {
    /// 轴对齐包围盒（与识别结果同一坐标系）
    TextBox box;
    int     colspan = 1;
    int     rowspan = 1;
    /// 单元格内识别出的文字
    std::string text;
};

/// 结构解码结果
struct TableStructure {
    std::vector<TableCell>   cells;
    /// 结构 token（已去掉 sos / eos）
    std::vector<std::string> tokens;
};

/// 是否是单元格起始 token（`<td>` / `<td` / `<td></td>`）
bool isTableCellToken(std::string_view token);

/// 生成 HTML 表格
std::string renderTableHtml(const TableStructure& structure);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_TABLE_CODEC_H */
