/// 表格结构解码的实现
#include "ocr_table_codec.h"

#include <algorithm>
#include <cstdlib>

namespace agentxx_ggml::ocr {

namespace {

/// 取 " colspan=\"3\"" 这类 token 里的数字；不是这种 token 时返回 0
int spanValue(std::string_view token, std::string_view name) {
    if (token.size() < name.size() + 3 || token.front() != ' ') {
        return 0;
    }
    std::string_view body = token.substr(1);
    if (body.rfind(name, 0) != 0) {
        return 0;
    }
    body               = body.substr(name.size());
    const size_t first = body.find('"');
    const size_t last  = body.rfind('"');
    if (first == std::string_view::npos || last == std::string_view::npos || last <= first + 1) {
        return 0;
    }
    const std::string digits{body.substr(first + 1, last - first - 1)};
    return std::atoi(digits.c_str());
}

} // namespace

bool isTableCellToken(std::string_view token) {
    return token == "<td>" || token == "<td" || token == "<td></td>";
}

TableStructure decodeTableStructure(
    const std::vector<float>&       scores,
    int                             tokenCount,
    int                             classCount,
    const std::vector<std::string>& dict,
    const std::vector<float>&       boxes,
    float                           scale
) {
    TableStructure structure;
    if (tokenCount <= 0 || classCount <= 0 || dict.empty()) {
        return structure;
    }
    const int eosIndex = static_cast<int>(dict.size()) - 1;
    for (int t = 0; t < tokenCount; ++t) {
        const size_t base = static_cast<size_t>(t) * static_cast<size_t>(classCount);
        if (base + static_cast<size_t>(classCount) > scores.size()) {
            break;
        }
        int   best      = 0;
        float bestValue = scores[base];
        for (int c = 1; c < classCount; ++c) {
            const float value = scores[base + static_cast<size_t>(c)];
            if (value > bestValue) {
                bestValue = value;
                best      = c;
            }
        }
        if (t > 0 && best == eosIndex) {
            break;
        }
        if (best == 0) {
            // sos 只是起始符
            continue;
        }
        if (best < 0 || best >= static_cast<int>(dict.size())) {
            continue;
        }
        const std::string& token = dict[static_cast<size_t>(best)];

        if (isTableCellToken(token)) {
            TableCell    cell;
            const size_t boxBase = static_cast<size_t>(t) * 8;
            if (boxBase + 8 <= boxes.size()) {
                float minX = boxes[boxBase];
                float maxX = minX;
                float minY = boxes[boxBase + 1];
                float maxY = minY;
                for (int point = 1; point < 4; ++point) {
                    const float px = boxes[boxBase + static_cast<size_t>(point) * 2];
                    const float py = boxes[boxBase + static_cast<size_t>(point) * 2 + 1];
                    minX           = std::min(minX, px);
                    maxX           = std::max(maxX, px);
                    minY           = std::min(minY, py);
                    maxY           = std::max(maxY, py);
                }
                cell.box = TextBox{
                    std::max(0.0f, minX) * scale,
                    std::max(0.0f, minY) * scale,
                    std::max(0.0f, maxX) * scale,
                    std::max(0.0f, maxY) * scale,
                };
            }
            structure.cells.push_back(std::move(cell));
        } else if (!structure.cells.empty()) {
            const int colspan = spanValue(token, "colspan=");
            if (colspan > 0) {
                structure.cells.back().colspan = colspan;
            }
            const int rowspan = spanValue(token, "rowspan=");
            if (rowspan > 0) {
                structure.cells.back().rowspan = rowspan;
            }
        }
        structure.tokens.push_back(token);
    }
    return structure;
}

void assignCellText(std::vector<TableCell>& cells, const std::vector<TextLine>& lines) {
    for (const auto& line : lines) {
        const float cx = (line.box.x1 + line.box.x2) * 0.5f;
        const float cy = (line.box.y1 + line.box.y2) * 0.5f;
        for (auto& cell : cells) {
            if (cx < cell.box.x1 || cx > cell.box.x2 || cy < cell.box.y1 || cy > cell.box.y2) {
                continue;
            }
            if (!cell.text.empty() && !line.text.empty()) {
                cell.text += ' ';
            }
            cell.text += line.text;
            break;
        }
    }
}

} // namespace agentxx_ggml::ocr
