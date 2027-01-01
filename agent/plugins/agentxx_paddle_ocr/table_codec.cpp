/// 表格 HTML 渲染的实现
#include "table_codec.h"

#include <cstdlib>

namespace agentxx_paddle_ocr {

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

void appendEscaped(std::string& out, std::string_view text) {
    for (char ch : text) {
        switch (ch) {
            case '&':
                out += "&amp;";
                break;
            case '<':
                out += "&lt;";
                break;
            case '>':
                out += "&gt;";
                break;
            case '"':
                out += "&quot;";
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
}

} // namespace

bool isTableCellToken(std::string_view token) {
    return token == "<td>" || token == "<td" || token == "<td></td>";
}

std::string renderTableHtml(const TableStructure& structure) {
    std::string html{"<table>"};
    size_t      cellIndex = 0;
    bool        inCell    = false;
    for (const auto& token : structure.tokens) {
        if (token == "<thead>" || token == "</thead>" || token == "<tbody>"
            || token == "</tbody>" || token == "<tr>" || token == "</tr>") {
            if (inCell) {
                html += "</td>";
                inCell = false;
            }
            html += token;
            continue;
        }
        if (isTableCellToken(token)) {
            if (inCell) {
                html += "</td>";
            }
            const TableCell* cell
                = cellIndex < structure.cells.size() ? &structure.cells[cellIndex] : nullptr;
            ++cellIndex;
            html += "<td";
            if (cell != nullptr && cell->colspan > 1) {
                html += " colspan=\"" + std::to_string(cell->colspan) + "\"";
            }
            if (cell != nullptr && cell->rowspan > 1) {
                html += " rowspan=\"" + std::to_string(cell->rowspan) + "\"";
            }
            html += '>';
            if (cell != nullptr) {
                appendEscaped(html, cell->text);
            }
            inCell = true;
            continue;
        }
        if (token == ">") {
            if (!inCell) {
                html += '>';
            }
            continue;
        }
        if (token == "</td>") {
            if (inCell) {
                html += "</td>";
                inCell = false;
            }
            continue;
        }
        if (spanValue(token, "colspan=") > 0 || spanValue(token, "rowspan=") > 0) {
            // 已经在开标签里拼过，这里不重复输出
            continue;
        }
        if (inCell) {
            appendEscaped(html, token);
        }
    }
    if (inCell) {
        html += "</td>";
    }
    html += "</table>";
    return html;
}

} // namespace agentxx_paddle_ocr
