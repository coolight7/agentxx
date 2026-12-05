/// 读取模型 inference.yml 的实现
///
/// 只认 `PostProcess.character_dict` 这一个字段: 按行扫描, 不引第三方 YAML 库,
/// 也不要求文件是标准 YAML 全集 (模型自带的这份文件结构固定)。
#include "model_yaml.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace agentxx_paddle_ocr {

namespace {

std::string_view trimLeftSpace(std::string_view text) {
    size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t')) {
        ++begin;
    }
    return text.substr(begin);
}

std::string_view trimRightSpace(std::string_view text) {
    size_t end = text.size();
    while (end > 0) {
        const char ch = text[end - 1];
        if (ch != ' ' && ch != '\t' && ch != '\r') {
            break;
        }
        --end;
    }
    return text.substr(0, end);
}

/// 行首缩进 (空格与制表符都算一个字符位置)
size_t leadingIndent(std::string_view text) {
    size_t count = 0;
    while (count < text.size() && (text[count] == ' ' || text[count] == '\t')) {
        ++count;
    }
    return count;
}

std::vector<std::string_view> splitLines(std::string_view text) {
    std::vector<std::string_view> lines;
    size_t                        begin = 0;
    while (true) {
        const size_t end = text.find('\n', begin);
        if (end == std::string_view::npos) {
            lines.push_back(text.substr(begin));
            break;
        }
        lines.push_back(text.substr(begin, end - begin));
        begin = end + 1;
    }
    return lines;
}

/// 去掉引号外的行尾注释: 空白字符后的 `#` 开始算注释
std::string_view stripTrailingComment(std::string_view text) {
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '#') {
            continue;
        }
        if (i == 0 || text[i - 1] == ' ' || text[i - 1] == '\t') {
            return trimRightSpace(text.substr(0, i));
        }
    }
    return text;
}

std::string decodeSingleQuoted(std::string_view value) {
    // value 首尾都是单引号, 中间连续两个单引号表示一个单引号
    std::string out;
    out.reserve(value.size());
    for (size_t i = 1; i + 1 < value.size(); ++i) {
        if (value[i] == '\'' && i + 2 < value.size() && value[i + 1] == '\'') {
            out.push_back('\'');
            ++i;
            continue;
        }
        out.push_back(value[i]);
    }
    return out;
}

std::string decodeDoubleQuoted(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (size_t i = 1; i + 1 < value.size(); ++i) {
        const char ch = value[i];
        if (ch != '\\' || i + 2 >= value.size()) {
            out.push_back(ch);
            continue;
        }
        const char escaped = value[++i];
        switch (escaped) {
            case 'n':
                out.push_back('\n');
                break;
            case 't':
                out.push_back('\t');
                break;
            case 'r':
                out.push_back('\r');
                break;
            default:
                // `\"` `\\` `\/` 以及不认识的转义都取反斜杠后面的字符
                out.push_back(escaped);
                break;
        }
    }
    return out;
}

/// 把行内列表 `['!', '#']` 拆成条目
bool parseFlowList(std::string_view text, std::vector<std::string>& chars, std::string& error) {
    const size_t open  = text.find('[');
    const size_t close = text.rfind(']');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open) {
        error = "character_dict flow sequence is not closed";
        return false;
    }
    const std::string_view body   = text.substr(open + 1, close - open - 1);
    std::string            item;
    bool                   inSingle = false;
    bool                   inDouble = false;
    for (size_t i = 0; i < body.size(); ++i) {
        const char ch = body[i];
        if (inSingle) {
            item.push_back(ch);
            if (ch != '\'') {
                continue;
            }
            if (i + 1 < body.size() && body[i + 1] == '\'') {
                item.push_back(body[++i]);
                continue;
            }
            inSingle = false;
            continue;
        }
        if (inDouble) {
            item.push_back(ch);
            if (ch == '\\' && i + 1 < body.size()) {
                item.push_back(body[++i]);
                continue;
            }
            if (ch == '"') {
                inDouble = false;
            }
            continue;
        }
        if (ch == '\'') {
            inSingle = true;
            item.push_back(ch);
            continue;
        }
        if (ch == '"') {
            inDouble = true;
            item.push_back(ch);
            continue;
        }
        if (ch == ',') {
            chars.push_back(decodeYamlScalar(item));
            item.clear();
            continue;
        }
        item.push_back(ch);
    }
    if (!trimRightSpace(trimLeftSpace(item)).empty()) {
        chars.push_back(decodeYamlScalar(item));
    }
    return true;
}

} // namespace

std::string decodeYamlScalar(std::string_view raw) {
    const std::string_view value = trimLeftSpace(trimRightSpace(raw));
    if (value.empty()) {
        return {};
    }
    if (value.front() == '\'') {
        if (value.size() < 2 || value.back() != '\'') {
            return {};
        }
        return decodeSingleQuoted(value);
    }
    if (value.front() == '"') {
        if (value.size() < 2 || value.back() != '"') {
            return {};
        }
        return decodeDoubleQuoted(value);
    }
    return std::string{ stripTrailingComment(value) };
}

bool readCharacterDictFromYaml(
    std::string_view          text,
    std::vector<std::string>& chars,
    std::string&              error
) {
    chars.clear();
    const auto lines = splitLines(text);

    bool   hasPostProcess = false;
    size_t dictLine       = lines.size();
    size_t dictIndent     = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string_view line    = trimRightSpace(lines[i]);
        const size_t           indent  = leadingIndent(line);
        const std::string_view content = line.substr(indent);
        if (!hasPostProcess && content == "PostProcess:") {
            hasPostProcess = true;
            continue;
        }
        if (content.rfind("character_dict:", 0) == 0) {
            dictLine   = i;
            dictIndent = indent;
            break;
        }
    }
    if (!hasPostProcess) {
        error = "PostProcess section not found in inference.yml";
        return false;
    }
    if (dictLine == lines.size()) {
        error = "PostProcess.character_dict not found in inference.yml";
        return false;
    }

    const std::string_view dictSource = trimRightSpace(lines[dictLine]);
    const std::string_view value      = dictSource.size() > dictIndent
                                       ? trimLeftSpace(dictSource.substr(dictIndent
                                                                        + std::string_view{"character_dict:"}.size()))
                                       : std::string_view{};
    if (!value.empty() && value.front() == '[') {
        // 行内列表; 允许写到下一行, 一直拼到 `]` 为止
        std::string joined{ value };
        size_t      next = dictLine + 1;
        while (joined.find(']') == std::string::npos && next < lines.size()) {
            joined.push_back(' ');
            joined += std::string{ trimRightSpace(lines[next]) };
            ++next;
        }
        if (!parseFlowList(joined, chars, error)) {
            return false;
        }
    } else if (!value.empty()) {
        error = "unsupported character_dict format in inference.yml";
        return false;
    } else {
        for (size_t i = dictLine + 1; i < lines.size(); ++i) {
            const std::string_view line    = trimRightSpace(lines[i]);
            const size_t           indent  = leadingIndent(line);
            const std::string_view content = line.substr(indent);
            if (content.empty() || content.front() == '#') {
                continue;
            }
            if (indent < dictIndent) {
                break;
            }
            if (content == "-") {
                chars.emplace_back();
                continue;
            }
            if (content.rfind("- ", 0) == 0) {
                chars.push_back(decodeYamlScalar(content.substr(2)));
                continue;
            }
            // 遇到同一层级的其他键 (use_space_char 等) 就结束
            break;
        }
    }

    if (chars.empty()) {
        error = "character_dict is empty";
        return false;
    }
    return true;
}

bool loadCharacterDictFromYamlFile(
    const std::string&        path,
    std::vector<std::string>& chars,
    std::string&              error
) {
    std::ifstream file(
        std::filesystem::path(
            std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size())
        ),
        std::ios::binary
    );
    if (!file) {
        error = "cannot open " + path;
        return false;
    }
    std::string text{ std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
    if (!readCharacterDictFromYaml(text, chars, error)) {
        error = path + ": " + error;
        return false;
    }
    return true;
}

} // namespace agentxx_paddle_ocr
