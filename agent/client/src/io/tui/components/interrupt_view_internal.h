#pragma once

#include "agentxx-client/io/tui/markdown_block.h"
#include "utilxx_base/json.h"
#include <algorithm>
#include <string>
#include <string_view>

namespace agentxx {
namespace client {
namespace interrupt_view_detail {

using utilxx_base::Json;

/// 摘要行分隔符 (分段 / 补充说明 / 处理结果三段之间的间隔符号)
constexpr std::string_view kSummarySeparator = " · ";
/// 分隔符占用的终端列数
constexpr int kSeparatorColumns = 3;
/// 补充说明的最少列数 (不足时分段与结果之外的地方不画)
constexpr int kMinDetailColumns = 8;

/// 值 → 展示文本 (状态行 "标签: 值" 使用)
inline std::string valueText(const Json& v) {
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_boolean()) {
        return v.get<bool>() ? "true" : "false";
    }
    if (v.is_null()) {
        return {};
    }
    return v.dump();
}

/// 文本终端显示列宽 (宽字符按 2 列)
inline int columnsOf(std::string_view s) {
    return static_cast<int>(markdown::utf8_display_width(s));
}

inline bool endsWithSpace(std::string_view s) {
    return !s.empty() && (s.back() == ' ' || s.back() == '\t');
}

inline bool startsWithSpace(std::string_view s) {
    return !s.empty() && (s.front() == ' ' || s.front() == '\t');
}

/// 描述解析缓存的条目上限 (超出时丢弃最早的中断请求 id)
constexpr size_t kMaxDescriptorCache = 64;

/// 单行截断: 只取首个换行前的内容, 按终端显示列宽截断 (宽字符按 2 列, 不切码点)
/// - 超出 [maxCols] 时以 "..." 收尾, 结果总宽不超过 [maxCols]
/// - 放不下省略号时返回空串 (调用方自行省略该段)
inline std::string oneLineWithin(std::string_view s, int maxCols) {
    if (maxCols <= 0 || s.empty()) {
        return {};
    }
    const auto        nl = s.find('\n');
    std::string_view  line = (nl == std::string_view::npos) ? s : s.substr(0, nl);
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
        line.remove_prefix(1);
    }
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    if (line.empty()) {
        return {};
    }
    if (columnsOf(line) <= maxCols) {
        return std::string{line};
    }
    // 预留省略号 3 列后逐码点累积, 超过预算即停 (不切断码点)
    const int budget = maxCols - 3;
    if (budget <= 0) {
        return {};
    }
    std::string out;
    int         cols = 0;
    for (size_t i = 0; i < line.size();) {
        size_t len = markdown::utf8_byte_length(line[i]);
        len        = std::min(len, line.size() - i);
        const int w
            = markdown::codepoint_width(markdown::utf8_codepoint(line.data() + i, len));
        if (cols + w > budget) {
            break;
        }
        out.append(line.substr(i, len));
        cols += w;
        i    += len;
    }
    if (out.empty()) {
        return {}; // 首个字符就放不下: 宁可不画也不画半截
    }
    out += "...";
    return out;
}

} // namespace interrupt_view_detail
} // namespace client
} // namespace agentxx
