/// agentxx_math 插件 —— 数学表达式解析与计算引擎 (纯函数, 不含 C ABI 胶水)
/// - 头文件-only: 插件入口与测试
///   ([test_math_tools.cpp](/agent/test/core/test_math_tools.cpp))
///   共同包含, 保证插件行为与测试覆盖一致
/// - 依赖: utilxx_base::Json + fmt + C++ 标准数学库
#pragma once

#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "utilxx_base/json.h"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fmt/format.h>
#include <limits>
#include <numbers>
#include <numeric>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx_math_plugin {

/// 工具结果 (带状态) 与终态: 实现体返回它表达成功/失败, 不再靠文本前缀
/// - 本头可能被单独包含 (测试直调实现体), 因此这里自带引入, 不依赖插件共享头的
///   声明顺序
using agentxx::plugin::ToolResult;
using agentxx::plugin::ToolStatus;

/// 角度单位枚举
enum class AngleUnit {
    Radians,
    Degrees
};

/// 表达式计算异常类
/// - `what()` 只写错误内容 (不带 `[Error] ` 之类标记): 标记由执行层按状态统一加
class MathEvalException : public std::runtime_error {
public:

    explicit MathEvalException(const std::string& msg, size_t pos = 0) :
        std::runtime_error(
            pos > 0 ? fmt::format("{} (at position {})", msg, pos) : msg
        ),
        pos_(pos) {}

    size_t position() const noexcept {
        return pos_;
    }

private:

    size_t pos_ = 0;
};

namespace detail {

/// Token 类型
enum class TokenType {
    Number,
    Identifier,
    Plus,            // +
    Minus,           // -
    Star,            // *
    Slash,           // /
    DoubleSlash,     // //
    Percent,         // %
    Caret,           // ^
    StarStar,        // **
    Exclamation,     // !
    Tilde,           // ~
    Ampersand,       // &
    Pipe,            // |
    DoubleAmpersand, // &&
    DoublePipe,      // ||
    Shl,             // <<
    Shr,             // >>
    Eq,              // ==
    Ne,              // != or <>
    Lt,              // <
    Le,              // <=
    Gt,              // >
    Ge,              // >=
    Question,        // ?
    Colon,           // :
    LParen,          // (
    RParen,          // )
    LBracket,        // [
    RBracket,        // ]
    Comma,           // ,
    EndOfInput
};

/// Token 结构
struct Token {
    TokenType   type         = TokenType::EndOfInput;
    double      number_value = 0.0;
    std::string text;
    size_t      pos = 0;
};

/// 字符串转小写
inline std::string toLower(std::string_view sv) {
    std::string result;
    result.reserve(sv.size());
    for (char c : sv) {
        result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return result;
}

/// 三角函数输入换算: 角度制按弧度计算
inline double angleToRadians(double value, AngleUnit unit) {
    return unit == AngleUnit::Degrees ? value * std::numbers::pi_v<double> / 180.0 : value;
}

/// 反三角函数输出换算: 弧度结果按当前角度单位输出
inline double angleFromRadians(double value, AngleUnit unit) {
    return unit == AngleUnit::Degrees ? value * 180.0 / std::numbers::pi_v<double> : value;
}

/// 阶乘计算
inline double calculateFactorial(double n, size_t pos) {
    if (n < 0.0) {
        throw MathEvalException("Factorial is not defined for negative numbers", pos);
    }
    if (std::abs(n - std::round(n)) > 1e-9) {
        // 非整数使用 Gamma 函数: n! = tgamma(n + 1)
        double res = std::tgamma(n + 1.0);
        if (std::isinf(res) || std::isnan(res)) {
            throw MathEvalException("Factorial overflow", pos);
        }
        return res;
    }
    auto int_n = static_cast<int64_t>(std::round(n));
    if (int_n > 170) {
        throw MathEvalException("Factorial overflow (maximum supported integer is 170!)", pos);
    }
    double result = 1.0;
    for (int64_t i = 2; i <= int_n; ++i) {
        result *= static_cast<double>(i);
    }
    return result;
}

/// 组合数 nCr
inline double calculateComb(int64_t n, int64_t r, size_t pos) {
    if (n < 0 || r < 0 || r > n) {
        return 0.0;
    }
    if (r == 0 || r == n) {
        return 1.0;
    }
    if (r > n / 2) {
        r = n - r;
    }
    double res = 1.0;
    for (int64_t i = 1; i <= r; ++i) {
        res = res * static_cast<double>(n - i + 1) / static_cast<double>(i);
    }
    if (std::isinf(res) || std::isnan(res)) {
        throw MathEvalException("Combination calculation overflow", pos);
    }
    return std::round(res);
}

/// 排列数 nPr
inline double calculatePerm(int64_t n, int64_t r, size_t pos) {
    if (n < 0 || r < 0 || r > n) {
        return 0.0;
    }
    if (r == 0) {
        return 1.0;
    }
    double res = 1.0;
    for (int64_t i = 0; i < r; ++i) {
        res *= static_cast<double>(n - i);
    }
    if (std::isinf(res) || std::isnan(res)) {
        throw MathEvalException("Permutation calculation overflow", pos);
    }
    return std::round(res);
}

/// 最大公约数 gcd
inline int64_t gcd(int64_t a, int64_t b) {
    a = std::abs(a);
    b = std::abs(b);
    while (b != 0) {
        int64_t t = b;
        b         = a % b;
        a         = t;
    }
    return a;
}

/// 最小公倍数 lcm
inline int64_t lcm(int64_t a, int64_t b) {
    if (a == 0 || b == 0) {
        return 0;
    }
    return (std::abs(a) / gcd(a, b)) * std::abs(b);
}

/// 运算符写法表
///
/// 两字符写法排在单字符写法前面, 扫描时按表顺序先到先得; `second` 为 0 表示单字符。
/// `=` 的写法在表里只认 `==` 与单字符两种, 和原有实现保持同样结果。
struct OperatorRule {
    char        first;
    char        second;
    TokenType   type;
    const char* text;
};

constexpr OperatorRule kOperatorRules[] = {
    {'*', '*', TokenType::StarStar, "**"},
    {'/', '/', TokenType::DoubleSlash, "//"},
    {'!', '=', TokenType::Ne, "!="},
    {'&', '&', TokenType::DoubleAmpersand, "&&"},
    {'|', '|', TokenType::DoublePipe, "||"},
    {'<', '<', TokenType::Shl, "<<"},
    {'<', '=', TokenType::Le, "<="},
    {'<', '>', TokenType::Ne, "<>"},
    {'>', '>', TokenType::Shr, ">>"},
    {'>', '=', TokenType::Ge, ">="},
    {'=', '=', TokenType::Eq, "=="},
    {'+', 0, TokenType::Plus, "+"},
    {'-', 0, TokenType::Minus, "-"},
    {'*', 0, TokenType::Star, "*"},
    {'/', 0, TokenType::Slash, "/"},
    {'%', 0, TokenType::Percent, "%"},
    {'^', 0, TokenType::Caret, "^"},
    {'!', 0, TokenType::Exclamation, "!"},
    {'~', 0, TokenType::Tilde, "~"},
    {'&', 0, TokenType::Ampersand, "&"},
    {'|', 0, TokenType::Pipe, "|"},
    {'<', 0, TokenType::Lt, "<"},
    {'>', 0, TokenType::Gt, ">"},
    {'=', 0, TokenType::Eq, "=="},
    {'?', 0, TokenType::Question, "?"},
    {':', 0, TokenType::Colon, ":"},
    {'(', 0, TokenType::LParen, "("},
    {')', 0, TokenType::RParen, ")"},
    {'[', 0, TokenType::LBracket, "["},
    {']', 0, TokenType::RBracket, "]"},
    {',', 0, TokenType::Comma, ","},
};

/// 词法分析器 (Lexer)
class Lexer {
public:

    explicit Lexer(std::string_view input) :
        input_(input),
        pos_(0) {}

    std::vector<Token> tokenize() {
        std::vector<Token> raw_tokens;

        while (pos_ < input_.size()) {
            char c = input_[pos_];

            // 跳过空白字符
            if (std::isspace(static_cast<unsigned char>(c))) {
                ++pos_;
                continue;
            }

            // 处理数字
            if (std::isdigit(static_cast<unsigned char>(c))
                || (c == '.' && pos_ + 1 < input_.size()
                    && std::isdigit(static_cast<unsigned char>(input_[pos_ + 1])))) {
                raw_tokens.push_back(readNumber());
                continue;
            }

            // 处理标识符 (字母、下划线)
            if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
                raw_tokens.push_back(readIdentifier());
                continue;
            }

            // 处理双字符或单字符运算符 (两字符写法排在表的前面)
            size_t cur_pos = pos_;
            bool   matched = false;
            for (const auto& rule : kOperatorRules) {
                if (c != rule.first) {
                    continue;
                }
                if (rule.second != 0) {
                    if (pos_ + 1 >= input_.size() || input_[pos_ + 1] != rule.second) {
                        continue;
                    }
                    raw_tokens.push_back(Token{rule.type, 0.0, rule.text, cur_pos});
                    pos_ += 2;
                } else {
                    raw_tokens.push_back(Token{rule.type, 0.0, rule.text, cur_pos});
                    ++pos_;
                }
                matched = true;
                break;
            }
            if (!matched) {
                throw MathEvalException(fmt::format("Unexpected character '{}'", c), pos_ + 1);
            }
        }

        // 隐式乘法处理 (例如 2pi -> 2 * pi, 2(3+4) -> 2 * (3+4), (1+2)(3+4) -> (1+2)*(3+4))
        std::vector<Token> tokens;
        tokens.reserve(raw_tokens.size() * 2);

        for (size_t i = 0; i < raw_tokens.size(); ++i) {
            tokens.push_back(raw_tokens[i]);
            if (i + 1 < raw_tokens.size()) {
                const auto& cur  = raw_tokens[i];
                const auto& next = raw_tokens[i + 1];

                bool cur_is_factorial = false;
                if (cur.type == TokenType::Exclamation && i > 0) {
                    const auto& prev = raw_tokens[i - 1];
                    if (prev.type == TokenType::Number || prev.type == TokenType::RParen
                        || prev.type == TokenType::RBracket || prev.type == TokenType::Identifier) {
                        cur_is_factorial = true;
                    }
                }

                bool cur_is_num_or_bracket
                    = (cur.type == TokenType::Number || cur.type == TokenType::RParen
                       || cur.type == TokenType::RBracket || cur_is_factorial);

                bool cur_is_ident
                    = (cur.type == TokenType::Identifier && !isKeywordOperator(cur.text));

                bool next_is_bracket
                    = (next.type == TokenType::LParen || next.type == TokenType::LBracket);
                bool next_is_num_or_ident
                    = (next.type == TokenType::Number
                       || (next.type == TokenType::Identifier && !isKeywordOperator(next.text)));

                // 规则 1: 数字/右括号/阶乘 紧跟 括号/数字/标识符 (例如 2(3), (1+2)(3), 2pi,
                // 3sqrt(4))
                if (cur_is_num_or_bracket && (next_is_bracket || next_is_num_or_ident)) {
                    tokens.push_back(Token{TokenType::Star, 0.0, "*", next.pos});
                }
                // 规则 2: 常量标识符 紧跟 数字/非括号标识符 (例如 pi 2 -> pi * 2, 注意排除
                // func(...) 调用)
                else if (cur_is_ident && next_is_num_or_ident) {
                    tokens.push_back(Token{TokenType::Star, 0.0, "*", next.pos});
                }
            }
        }

        tokens.push_back(Token{TokenType::EndOfInput, 0.0, "", input_.size()});
        return tokens;
    }

private:

    static bool isKeywordOperator(std::string_view name) {
        std::string lower = toLower(name);
        return lower == "and" || lower == "or" || lower == "not";
    }

    Token readNumber() {
        size_t start = pos_;
        // 检查十六进制 0x, 二进制 0b, 八进制 0o
        if (pos_ + 2 < input_.size() && input_[pos_] == '0') {
            char prefix = input_[pos_ + 1];
            if (prefix == 'x' || prefix == 'X') {
                pos_             += 2;
                size_t num_start  = pos_;
                while (pos_ < input_.size()
                       && std::isxdigit(static_cast<unsigned char>(input_[pos_]))) {
                    ++pos_;
                }
                if (pos_ == num_start) {
                    throw MathEvalException("Invalid hex number literal", start + 1);
                }
                std::string num_str(input_.substr(num_start, pos_ - num_start));
                uint64_t    val = 0;
                auto [ptr, ec]
                    = std::from_chars(num_str.data(), num_str.data() + num_str.size(), val, 16);
                if (ec != std::errc()) {
                    throw MathEvalException("Hex number parsing failed or overflow", start + 1);
                }
                return Token{
                    TokenType::Number,
                    static_cast<double>(val),
                    std::string(input_.substr(start, pos_ - start)),
                    start
                };
            } else if (prefix == 'b' || prefix == 'B') {
                pos_             += 2;
                size_t num_start  = pos_;
                while (pos_ < input_.size() && (input_[pos_] == '0' || input_[pos_] == '1')) {
                    ++pos_;
                }
                if (pos_ == num_start) {
                    throw MathEvalException("Invalid binary number literal", start + 1);
                }
                std::string num_str(input_.substr(num_start, pos_ - num_start));
                uint64_t    val = 0;
                auto [ptr, ec]
                    = std::from_chars(num_str.data(), num_str.data() + num_str.size(), val, 2);
                if (ec != std::errc()) {
                    throw MathEvalException("Binary number parsing failed or overflow", start + 1);
                }
                return Token{
                    TokenType::Number,
                    static_cast<double>(val),
                    std::string(input_.substr(start, pos_ - start)),
                    start
                };
            } else if (prefix == 'o' || prefix == 'O') {
                pos_             += 2;
                size_t num_start  = pos_;
                while (pos_ < input_.size() && (input_[pos_] >= '0' && input_[pos_] <= '7')) {
                    ++pos_;
                }
                if (pos_ == num_start) {
                    throw MathEvalException("Invalid octal number literal", start + 1);
                }
                std::string num_str(input_.substr(num_start, pos_ - num_start));
                uint64_t    val = 0;
                auto [ptr, ec]
                    = std::from_chars(num_str.data(), num_str.data() + num_str.size(), val, 8);
                if (ec != std::errc()) {
                    throw MathEvalException("Octal number parsing failed or overflow", start + 1);
                }
                return Token{
                    TokenType::Number,
                    static_cast<double>(val),
                    std::string(input_.substr(start, pos_ - start)),
                    start
                };
            }
        }

        // 十进制整数与浮点数
        bool seen_dot = false;
        bool seen_exp = false;

        while (pos_ < input_.size()) {
            char c = input_[pos_];
            if (std::isdigit(static_cast<unsigned char>(c))) {
                ++pos_;
            } else if (c == '.' && !seen_dot && !seen_exp) {
                seen_dot = true;
                ++pos_;
            } else if ((c == 'e' || c == 'E') && !seen_exp) {
                seen_exp = true;
                ++pos_;
                if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) {
                    ++pos_;
                }
                if (pos_ >= input_.size()
                    || !std::isdigit(static_cast<unsigned char>(input_[pos_]))) {
                    throw MathEvalException("Invalid floating point exponent", start + 1);
                }
            } else {
                break;
            }
        }

        std::string num_str(input_.substr(start, pos_ - start));
        char*       end_ptr = nullptr;
        double      val     = std::strtod(num_str.c_str(), &end_ptr);
        if (end_ptr != num_str.c_str() + num_str.size()) {
            throw MathEvalException("Invalid number format", start + 1);
        }
        return Token{TokenType::Number, val, num_str, start};
    }

    Token readIdentifier() {
        size_t start = pos_;
        while (pos_ < input_.size()) {
            char c = input_[pos_];
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
                ++pos_;
            } else {
                break;
            }
        }
        std::string name(input_.substr(start, pos_ - start));
        return Token{TokenType::Identifier, 0.0, name, start};
    }

    std::string_view input_;
    size_t           pos_;
};

/// 语法解析与求值器 (Parser & Evaluator)
class Parser {
public:

    Parser(std::vector<Token> tokens, AngleUnit angle_unit) :
        tokens_(std::move(tokens)),
        angle_unit_(angle_unit),
        index_(0) {}

    double evaluate() {
        if (tokens_.empty() || (tokens_.size() == 1 && tokens_[0].type == TokenType::EndOfInput)) {
            throw MathEvalException("Expression is empty");
        }
        double result = parseTernary();
        if (current().type != TokenType::EndOfInput) {
            throw MathEvalException(
                fmt::format("Unexpected extra input '{}'", current().text),
                current().pos + 1
            );
        }
        return result;
    }

private:

    const Token& current() const {
        if (index_ < tokens_.size()) {
            return tokens_[index_];
        }
        return tokens_.back();
    }

    const Token& advance() {
        if (index_ < tokens_.size()) {
            return tokens_[index_++];
        }
        return tokens_.back();
    }

    bool match(TokenType type) {
        if (current().type == type) {
            advance();
            return true;
        }
        return false;
    }

    // 1. 三元运算符 condition ? expr_true : expr_false
    //
    // 只求值被选中的分支: 先扫出两段的 token 范围, 再把选中的一段交给新的 Parser 求值。
    // 这样 `0 ? 1/0 : 5` 不会对未选中的分支做除法或值域检查。
    double parseTernary() {
        const double val = parseLogicalOr();
        if (!match(TokenType::Question)) {
            return val;
        }
        const size_t q_pos    = tokens_[index_ - 1].pos;
        const size_t trueFrom = index_;
        size_t       colonAt  = tokens_.size();
        {
            int depth   = 0;
            int ternary = 0;
            for (size_t i = trueFrom; i < tokens_.size(); ++i) {
                const auto& t = tokens_[i];
                if (t.type == TokenType::LParen || t.type == TokenType::LBracket) {
                    ++depth;
                } else if (t.type == TokenType::RParen || t.type == TokenType::RBracket) {
                    if (depth == 0) {
                        break;
                    }
                    --depth;
                } else if (depth == 0 && t.type == TokenType::Question) {
                    ++ternary;
                } else if (depth == 0 && t.type == TokenType::Colon) {
                    if (ternary == 0) {
                        colonAt = i;
                        break;
                    }
                    --ternary;
                } else if (depth == 0
                           && (t.type == TokenType::Comma
                               || t.type == TokenType::EndOfInput)) {
                    break;
                }
            }
        }
        if (colonAt == tokens_.size()) {
            throw MathEvalException("Missing ':' in ternary operator", q_pos + 1);
        }
        const size_t falseFrom = colonAt + 1;
        size_t       falseEnd  = tokens_.size();
        {
            int depth   = 0;
            int ternary = 0;
            for (size_t i = falseFrom; i < tokens_.size(); ++i) {
                const auto& t = tokens_[i];
                if (t.type == TokenType::LParen || t.type == TokenType::LBracket) {
                    ++depth;
                    continue;
                }
                if (t.type == TokenType::RParen || t.type == TokenType::RBracket) {
                    if (depth == 0) {
                        falseEnd = i;
                        break;
                    }
                    --depth;
                    continue;
                }
                if (depth > 0) {
                    continue;
                }
                if (t.type == TokenType::Question) {
                    ++ternary;
                    continue;
                }
                if (t.type == TokenType::Colon) {
                    if (ternary == 0) {
                        falseEnd = i;
                        break;
                    }
                    --ternary;
                    continue;
                }
                if (t.type == TokenType::Comma || t.type == TokenType::EndOfInput) {
                    falseEnd = i;
                    break;
                }
            }
        }
        const bool   takeTrue = (val != 0.0 && !std::isnan(val));
        const size_t from     = takeTrue ? trueFrom : falseFrom;
        const size_t to       = takeTrue ? colonAt : falseEnd;
        if (from >= to) {
            throw MathEvalException("Empty branch in ternary operator", q_pos + 1);
        }
        std::vector<Token> branch(
            tokens_.begin() + static_cast<std::ptrdiff_t>(from),
            tokens_.begin() + static_cast<std::ptrdiff_t>(to)
        );
        branch.push_back(Token{TokenType::EndOfInput, 0.0, "", tokens_[to].pos});
        Parser       sub(std::move(branch), angle_unit_);
        const double result = sub.evaluate();
        index_            = falseEnd;
        return result;
    }

    // 2. 逻辑或 ||, or
    double parseLogicalOr() {
        double left = parseLogicalAnd();
        while (current().type == TokenType::DoublePipe
               || (current().type == TokenType::Identifier && toLower(current().text) == "or")) {
            advance();
            double right = parseLogicalAnd();
            bool   l     = (left != 0.0 && !std::isnan(left));
            bool   r     = (right != 0.0 && !std::isnan(right));
            left         = (l || r) ? 1.0 : 0.0;
        }
        return left;
    }

    // 3. 逻辑与 &&, and
    double parseLogicalAnd() {
        double left = parseBitwiseOr();
        while (current().type == TokenType::DoubleAmpersand
               || (current().type == TokenType::Identifier && toLower(current().text) == "and")) {
            advance();
            double right = parseBitwiseOr();
            bool   l     = (left != 0.0 && !std::isnan(left));
            bool   r     = (right != 0.0 && !std::isnan(right));
            left         = (l && r) ? 1.0 : 0.0;
        }
        return left;
    }

    // 4. 按位或 |
    double parseBitwiseOr() {
        double left = parseBitwiseAnd();
        while (current().type == TokenType::Pipe) {
            advance();
            double  right = parseBitwiseAnd();
            int64_t a     = toInt64(left, "bitwise OR operand");
            int64_t b     = toInt64(right, "bitwise OR operand");
            left          = static_cast<double>(a | b);
        }
        return left;
    }

    // 5. 按位与 &
    double parseBitwiseAnd() {
        double left = parseEquality();
        while (current().type == TokenType::Ampersand) {
            advance();
            double  right = parseEquality();
            int64_t a     = toInt64(left, "bitwise AND operand");
            int64_t b     = toInt64(right, "bitwise AND operand");
            left          = static_cast<double>(a & b);
        }
        return left;
    }

    // 6. 相等性比较 ==, !=, <>
    double parseEquality() {
        double left = parseRelational();
        while (current().type == TokenType::Eq || current().type == TokenType::Ne) {
            TokenType op = current().type;
            advance();
            double right = parseRelational();
            if (op == TokenType::Eq) {
                left = (std::abs(left - right) < 1e-12) ? 1.0 : 0.0;
            } else {
                left = (std::abs(left - right) >= 1e-12) ? 1.0 : 0.0;
            }
        }
        return left;
    }

    // 7. 关系比较 <, <=, >, >=
    double parseRelational() {
        double left = parseShift();
        while (current().type == TokenType::Lt || current().type == TokenType::Le
               || current().type == TokenType::Gt || current().type == TokenType::Ge) {
            TokenType op = current().type;
            advance();
            double right = parseShift();
            if (op == TokenType::Lt) {
                left = (left < right) ? 1.0 : 0.0;
            } else if (op == TokenType::Le) {
                left = (left <= right) ? 1.0 : 0.0;
            } else if (op == TokenType::Gt) {
                left = (left > right) ? 1.0 : 0.0;
            } else if (op == TokenType::Ge) {
                left = (left >= right) ? 1.0 : 0.0;
            }
        }
        return left;
    }

    // 8. 位移 <<, >>
    double parseShift() {
        double left = parseAdditive();
        while (current().type == TokenType::Shl || current().type == TokenType::Shr) {
            TokenType op     = current().type;
            size_t    op_pos = current().pos;
            advance();
            double  right = parseAdditive();
            int64_t a     = toInt64(left, "shift operand", op_pos);
            int64_t b     = toInt64(right, "shift amount", op_pos);
            if (b < 0 || b > 63) {
                throw MathEvalException(
                    fmt::format("Shift amount {} out of range [0, 63]", b),
                    op_pos + 1
                );
            }
            if (op == TokenType::Shl) {
                left = static_cast<double>(static_cast<uint64_t>(a) << b);
            } else {
                left = static_cast<double>(a >> b);
            }
        }
        return left;
    }

    // 9. 加减 +, -
    double parseAdditive() {
        double left = parseMultiplicative();
        while (current().type == TokenType::Plus || current().type == TokenType::Minus) {
            TokenType op = current().type;
            advance();
            double right = parseMultiplicative();
            if (op == TokenType::Plus) {
                left += right;
            } else {
                left -= right;
            }
        }
        return left;
    }

    // 10. 乘除模 *, /, //, %
    double parseMultiplicative() {
        double left = parseUnaryPrefix();
        while (current().type == TokenType::Star || current().type == TokenType::Slash
               || current().type == TokenType::DoubleSlash
               || current().type == TokenType::Percent) {
            TokenType op     = current().type;
            size_t    op_pos = current().pos;
            advance();
            double right = parseUnaryPrefix();
            if (op == TokenType::Star) {
                left *= right;
            } else if (op == TokenType::Slash) {
                if (right == 0.0) {
                    throw MathEvalException("Division by zero", op_pos + 1);
                }
                left /= right;
            } else if (op == TokenType::DoubleSlash) {
                if (right == 0.0) {
                    throw MathEvalException("Floor division by zero", op_pos + 1);
                }
                left = std::floor(left / right);
            } else if (op == TokenType::Percent) {
                if (right == 0.0) {
                    throw MathEvalException("Modulo by zero", op_pos + 1);
                }
                left = std::fmod(left, right);
            }
        }
        return left;
    }

    // 11. 一元前缀 +, -, ~, !, not
    double parseUnaryPrefix() {
        if (current().type == TokenType::Plus) {
            advance();
            return parseUnaryPrefix();
        }
        if (current().type == TokenType::Minus) {
            advance();
            return -parseUnaryPrefix();
        }
        if (current().type == TokenType::Tilde) {
            size_t op_pos = current().pos;
            advance();
            double  val     = parseUnaryPrefix();
            int64_t int_val = toInt64(val, "bitwise NOT operand", op_pos);
            return static_cast<double>(~int_val);
        }
        if (current().type == TokenType::Exclamation
            || (current().type == TokenType::Identifier && toLower(current().text) == "not")) {
            advance();
            double val = parseUnaryPrefix();
            bool   b   = (val != 0.0 && !std::isnan(val));
            return b ? 0.0 : 1.0;
        }
        return parsePower();
    }

    // 12. 乘方 ^, ** (右结合)
    double parsePower() {
        double left = parsePostfix();
        if (current().type == TokenType::Caret || current().type == TokenType::StarStar) {
            size_t op_pos = current().pos;
            advance();
            double right = parseUnaryPrefix(); // 右结合
            if (left < 0.0 && std::abs(right - std::round(right)) > 1e-9) {
                throw MathEvalException(
                    "Domain error: negative base with fractional exponent",
                    op_pos + 1
                );
            }
            if (left == 0.0 && right < 0.0) {
                throw MathEvalException(
                    "Division by zero in power (0 raised to negative exponent)",
                    op_pos + 1
                );
            }
            return std::pow(left, right);
        }
        return left;
    }

    // 13. 一元后缀 ! (阶乘)
    double parsePostfix() {
        double val = parsePrimary();
        while (current().type == TokenType::Exclamation) {
            size_t op_pos = current().pos;
            advance();
            val = calculateFactorial(val, op_pos + 1);
        }
        return val;
    }

    // 14. 初等表达式
    double parsePrimary() {
        const auto& tok = current();

        // 括号表达式 (...)
        if (match(TokenType::LParen)) {
            size_t open_pos = tokens_[index_ - 1].pos;
            double val      = parseTernary();
            if (!match(TokenType::RParen)) {
                throw MathEvalException("Unclosed parenthesis '('", open_pos + 1);
            }
            return val;
        }

        // 方括号表达式 [...]
        if (match(TokenType::LBracket)) {
            size_t open_pos = tokens_[index_ - 1].pos;
            double val      = parseTernary();
            if (!match(TokenType::RBracket)) {
                throw MathEvalException("Unclosed bracket '['", open_pos + 1);
            }
            return val;
        }

        // 数字字面量
        if (tok.type == TokenType::Number) {
            advance();
            return tok.number_value;
        }

        // 标识符 (常量或函数调用)
        if (tok.type == TokenType::Identifier) {
            std::string name     = tok.text;
            size_t      name_pos = tok.pos;
            advance();

            // 如果紧随括号，则为函数调用
            if (current().type == TokenType::LParen || current().type == TokenType::LBracket) {
                TokenType close_type = (current().type == TokenType::LParen) ? TokenType::RParen
                                                                             : TokenType::RBracket;
                size_t    open_pos   = current().pos;
                advance();

                std::vector<double> args;
                if (current().type != close_type) {
                    while (true) {
                        args.push_back(parseTernary());
                        if (match(TokenType::Comma)) {
                            continue;
                        }
                        break;
                    }
                }
                if (!match(close_type)) {
                    throw MathEvalException("Unclosed argument list for function", open_pos + 1);
                }
                return evaluateFunction(name, args, name_pos);
            }

            // 常量或特殊标识符解析
            return evaluateConstant(name, name_pos);
        }

        if (tok.type == TokenType::EndOfInput) {
            throw MathEvalException("Unexpected end of expression", tok.pos + 1);
        }

        throw MathEvalException(fmt::format("Unexpected token '{}'", tok.text), tok.pos + 1);
    }

    static int64_t toInt64(double val, std::string_view desc, size_t pos = 0) {
        if (std::isnan(val) || std::isinf(val)) {
            throw MathEvalException(
                fmt::format("Invalid value for {}: non-finite number", desc),
                pos + 1
            );
        }
        return static_cast<int64_t>(std::round(val));
    }

    double evaluateConstant(std::string_view name, size_t pos) {
        std::string lower = toLower(name);
        if (lower == "pi") {
            return std::numbers::pi_v<double>;
        }
        if (lower == "e") {
            return std::numbers::e_v<double>;
        }
        if (lower == "tau") {
            return 2.0 * std::numbers::pi_v<double>;
        }
        if (lower == "phi") {
            return (1.0 + std::sqrt(5.0)) / 2.0;
        }
        if (lower == "inf" || lower == "infinity") {
            return std::numeric_limits<double>::infinity();
        }
        if (lower == "nan") {
            return std::numeric_limits<double>::quiet_NaN();
        }
        if (lower == "true") {
            return 1.0;
        }
        if (lower == "false") {
            return 0.0;
        }
        throw MathEvalException(fmt::format("Unknown constant or identifier '{}'", name), pos + 1);
    }

    /// 数学函数的统一实现签名: 收参数数组、参数个数、当前角度单位与函数名位置
    using MathFunction = double (*)(const double* args, size_t count, AngleUnit unit, size_t pos);

    double evaluateFunction(std::string_view name, const std::vector<double>& args, size_t pos) {
        struct FunctionEntry {
            std::string_view name;
            std::string_view alias; // 空表示没有别名
            uint8_t          minArgs;
            uint8_t          maxArgs;
            MathFunction     fn;
        };
        constexpr uint8_t kAnyArgs = 255;

        // 函数表: 参数个数范围统一在查表后检查, 实现只处理取值本身
        static const FunctionEntry kFunctions[] = {
            // 基础数学函数
            {"abs",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::abs(a[0]); }},
            {"floor",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::floor(a[0]); }},
            {"ceil",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::ceil(a[0]); }},
            {"round",
             "",
             1,
             2,
             [](const double* a, size_t n, AngleUnit, size_t pos) {
                 if (n == 1) {
                     return std::round(a[0]);
                 }
                 int64_t decimals = toInt64(a[1], "round decimal places", pos);
                 double  factor   = std::pow(10.0, static_cast<double>(decimals));
                 return std::round(a[0] * factor) / factor;
             }},
            {"trunc",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::trunc(a[0]); }},
            {"sign",
             "sgn",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) {
                 if (a[0] > 0.0) {
                     return 1.0;
                 }
                 if (a[0] < 0.0) {
                     return -1.0;
                 }
                 return 0.0;
             }},

            // 幂与根号
            {"sqrt",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[0] < 0.0) {
                     throw MathEvalException(
                         fmt::format("Domain error: sqrt of negative value ({})", a[0]),
                         pos + 1
                     );
                 }
                 return std::sqrt(a[0]);
             }},
            {"cbrt",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::cbrt(a[0]); }},
            {"root",
             "",
             2,
             2,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 double x = a[0];
                 double n = a[1];
                 if (n == 0.0) {
                     throw MathEvalException("0th root is undefined", pos + 1);
                 }
                 if (x < 0.0 && std::fmod(n, 2.0) == 0.0) {
                     throw MathEvalException(
                         fmt::format("Domain error: even root of negative value ({})", x),
                         pos + 1
                     );
                 }
                 if (x < 0.0) {
                     return -std::pow(-x, 1.0 / n);
                 }
                 return std::pow(x, 1.0 / n);
             }},
            {"pow",
             "",
             2,
             2,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[0] < 0.0 && std::abs(a[1] - std::round(a[1])) > 1e-9) {
                     throw MathEvalException(
                         "Domain error: pow with negative base and fractional exponent",
                         pos + 1
                     );
                 }
                 return std::pow(a[0], a[1]);
             }},
            {"exp",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::exp(a[0]); }},
            {"exp2",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::exp2(a[0]); }},
            {"expm1",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::expm1(a[0]); }},

            // 对数
            {"ln",
             "log",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[0] <= 0.0) {
                     throw MathEvalException(
                         fmt::format("Domain error: ln of non-positive value ({})", a[0]),
                         pos + 1
                     );
                 }
                 return std::log(a[0]);
             }},
            {"log10",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[0] <= 0.0) {
                     throw MathEvalException(
                         fmt::format("Domain error: log10 of non-positive value ({})", a[0]),
                         pos + 1
                     );
                 }
                 return std::log10(a[0]);
             }},
            {"log2",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[0] <= 0.0) {
                     throw MathEvalException(
                         fmt::format("Domain error: log2 of non-positive value ({})", a[0]),
                         pos + 1
                     );
                 }
                 return std::log2(a[0]);
             }},
            {"logb",
             "logn",
             2,
             2,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 double x    = a[0];
                 double base = a[1];
                 if (x <= 0.0 || base <= 0.0 || std::abs(base - 1.0) < 1e-12) {
                     throw MathEvalException(
                         "Domain error: invalid base or argument for log",
                         pos + 1
                     );
                 }
                 return std::log(x) / std::log(base);
             }},
            {"log1p",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[0] <= -1.0) {
                     throw MathEvalException("Domain error: log1p argument must be > -1", pos + 1);
                 }
                 return std::log1p(a[0]);
             }},

            // 角度转换
            {"rad",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) {
                 return a[0] * std::numbers::pi_v<double> / 180.0;
             }},
            {"deg",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) {
                 return a[0] * 180.0 / std::numbers::pi_v<double>;
             }},

            // 三角函数 (受当前角度单位控制)
            {"sin",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit unit, size_t) {
                 return std::sin(angleToRadians(a[0], unit));
             }},
            {"cos",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit unit, size_t) {
                 return std::cos(angleToRadians(a[0], unit));
             }},
            {"tan",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit unit, size_t) {
                 return std::tan(angleToRadians(a[0], unit));
             }},
            {"asin",
             "arcsin",
             1,
             1,
             [](const double* a, size_t, AngleUnit unit, size_t pos) {
                 if (a[0] < -1.0 || a[0] > 1.0) {
                     throw MathEvalException(
                         fmt::format("Domain error: asin argument {} out of range [-1, 1]", a[0]),
                         pos + 1
                     );
                 }
                 return angleFromRadians(std::asin(a[0]), unit);
             }},
            {"acos",
             "arccos",
             1,
             1,
             [](const double* a, size_t, AngleUnit unit, size_t pos) {
                 if (a[0] < -1.0 || a[0] > 1.0) {
                     throw MathEvalException(
                         fmt::format("Domain error: acos argument {} out of range [-1, 1]", a[0]),
                         pos + 1
                     );
                 }
                 return angleFromRadians(std::acos(a[0]), unit);
             }},
            {"atan",
             "arctan",
             1,
             1,
             [](const double* a, size_t, AngleUnit unit, size_t) {
                 return angleFromRadians(std::atan(a[0]), unit);
             }},
            {"atan2",
             "",
             2,
             2,
             [](const double* a, size_t, AngleUnit unit, size_t) {
                 return angleFromRadians(std::atan2(a[0], a[1]), unit);
             }},

            // 显式角度制三角函数 (sind, cosd, tand, asind, acosd, atand)
            {"sind",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) {
                 return std::sin(a[0] * std::numbers::pi_v<double> / 180.0);
             }},
            {"cosd",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) {
                 return std::cos(a[0] * std::numbers::pi_v<double> / 180.0);
             }},
            {"tand",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) {
                 return std::tan(a[0] * std::numbers::pi_v<double> / 180.0);
             }},
            {"asind",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[0] < -1.0 || a[0] > 1.0) {
                     throw MathEvalException(
                         fmt::format("Domain error: asind argument {} out of range [-1, 1]", a[0]),
                         pos + 1
                     );
                 }
                 return std::asin(a[0]) * 180.0 / std::numbers::pi_v<double>;
             }},
            {"acosd",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[0] < -1.0 || a[0] > 1.0) {
                     throw MathEvalException(
                         fmt::format("Domain error: acosd argument {} out of range [-1, 1]", a[0]),
                         pos + 1
                     );
                 }
                 return std::acos(a[0]) * 180.0 / std::numbers::pi_v<double>;
             }},
            {"atand",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) {
                 return std::atan(a[0]) * 180.0 / std::numbers::pi_v<double>;
             }},

            // 双曲函数
            {"sinh",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::sinh(a[0]); }},
            {"cosh",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::cosh(a[0]); }},
            {"tanh",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::tanh(a[0]); }},
            {"asinh",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::asinh(a[0]); }},
            {"acosh",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[0] < 1.0) {
                     throw MathEvalException(
                         fmt::format("Domain error: acosh argument {} < 1", a[0]),
                         pos + 1
                     );
                 }
                 return std::acosh(a[0]);
             }},
            {"atanh",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[0] <= -1.0 || a[0] >= 1.0) {
                     throw MathEvalException(
                         fmt::format(
                             "Domain error: atanh argument {} out of range (-1, 1)",
                             a[0]
                         ),
                         pos + 1
                     );
                 }
                 return std::atanh(a[0]);
             }},

            // 组合与阶乘
            {"fact",
             "factorial",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 return calculateFactorial(a[0], pos + 1);
             }},
            {"comb",
             "ncr",
             2,
             2,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 int64_t n = toInt64(a[0], "comb n", pos);
                 int64_t r = toInt64(a[1], "comb r", pos);
                 return calculateComb(n, r, pos + 1);
             }},
            {"perm",
             "npr",
             2,
             2,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 int64_t n = toInt64(a[0], "perm n", pos);
                 int64_t r = toInt64(a[1], "perm r", pos);
                 return calculatePerm(n, r, pos + 1);
             }},
            {"gcd",
             "",
             2,
             kAnyArgs,
             [](const double* a, size_t n, AngleUnit, size_t pos) {
                 int64_t g = toInt64(a[0], "gcd arg", pos);
                 for (size_t i = 1; i < n; ++i) {
                     g = gcd(g, toInt64(a[i], "gcd arg", pos));
                 }
                 return static_cast<double>(g);
             }},
            {"lcm",
             "",
             2,
             kAnyArgs,
             [](const double* a, size_t n, AngleUnit, size_t pos) {
                 int64_t l = toInt64(a[0], "lcm arg", pos);
                 for (size_t i = 1; i < n; ++i) {
                     l = lcm(l, toInt64(a[i], "lcm arg", pos));
                 }
                 return static_cast<double>(l);
             }},
            {"mod",
             "fmod",
             2,
             2,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[1] == 0.0) {
                     throw MathEvalException("Modulo by zero", pos + 1);
                 }
                 return std::fmod(a[0], a[1]);
             }},
            {"rem",
             "remainder",
             2,
             2,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 if (a[1] == 0.0) {
                     throw MathEvalException("Remainder by zero", pos + 1);
                 }
                 return std::remainder(a[0], a[1]);
             }},

            // 统计 / 多参数函数
            {"min",
             "",
             1,
             kAnyArgs,
             [](const double* a, size_t n, AngleUnit, size_t) {
                 return *std::min_element(a, a + n);
             }},
            {"max",
             "",
             1,
             kAnyArgs,
             [](const double* a, size_t n, AngleUnit, size_t) {
                 return *std::max_element(a, a + n);
             }},
            {"sum",
             "",
             0,
             kAnyArgs,
             [](const double* a, size_t n, AngleUnit, size_t) {
                 if (n == 0) {
                     return 0.0;
                 }
                 return std::accumulate(a, a + n, 0.0);
             }},
            {"avg",
             "mean",
             1,
             kAnyArgs,
             [](const double* a, size_t n, AngleUnit, size_t) {
                 return std::accumulate(a, a + n, 0.0) / static_cast<double>(n);
             }},
            {"hypot",
             "",
             0,
             kAnyArgs,
             [](const double* a, size_t n, AngleUnit, size_t) {
                 double sum_sq = 0.0;
                 for (size_t i = 0; i < n; ++i) {
                     sum_sq += a[i] * a[i];
                 }
                 return std::sqrt(sum_sq);
             }},
            {"clamp",
             "",
             3,
             3,
             [](const double* a, size_t, AngleUnit, size_t) {
                 double val     = a[0];
                 double min_val = a[1];
                 double max_val = a[2];
                 if (min_val > max_val) {
                     std::swap(min_val, max_val);
                 }
                 return std::clamp(val, min_val, max_val);
             }},

            // 误差与特殊函数
            {"erf",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::erf(a[0]); }},
            {"erfc",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::erfc(a[0]); }},
            {"gamma",
             "tgamma",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::tgamma(a[0]); }},
            {"lgamma",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t) { return std::lgamma(a[0]); }},

            // 位运算函数
            {"band",
             "",
             2,
             kAnyArgs,
             [](const double* a, size_t n, AngleUnit, size_t pos) {
                 int64_t res = toInt64(a[0], "band arg", pos);
                 for (size_t i = 1; i < n; ++i) {
                     res &= toInt64(a[i], "band arg", pos);
                 }
                 return static_cast<double>(res);
             }},
            {"bor",
             "",
             2,
             kAnyArgs,
             [](const double* a, size_t n, AngleUnit, size_t pos) {
                 int64_t res = toInt64(a[0], "bor arg", pos);
                 for (size_t i = 1; i < n; ++i) {
                     res |= toInt64(a[i], "bor arg", pos);
                 }
                 return static_cast<double>(res);
             }},
            {"bxor",
             "xor",
             2,
             kAnyArgs,
             [](const double* a, size_t n, AngleUnit, size_t pos) {
                 int64_t res = toInt64(a[0], "bxor arg", pos);
                 for (size_t i = 1; i < n; ++i) {
                     res ^= toInt64(a[i], "bxor arg", pos);
                 }
                 return static_cast<double>(res);
             }},
            {"bnot",
             "",
             1,
             1,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 return static_cast<double>(~toInt64(a[0], "bnot arg", pos));
             }},
            {"shl",
             "",
             2,
             2,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 int64_t value  = toInt64(a[0], "shl value", pos);
                 int64_t amount = toInt64(a[1], "shl amount", pos);
                 if (amount < 0 || amount > 63) {
                     throw MathEvalException("Shift amount out of range [0, 63]", pos + 1);
                 }
                 return static_cast<double>(static_cast<uint64_t>(value) << amount);
             }},
            {"shr",
             "",
             2,
             2,
             [](const double* a, size_t, AngleUnit, size_t pos) {
                 int64_t value  = toInt64(a[0], "shr value", pos);
                 int64_t amount = toInt64(a[1], "shr amount", pos);
                 if (amount < 0 || amount > 63) {
                     throw MathEvalException("Shift amount out of range [0, 63]", pos + 1);
                 }
                 return static_cast<double>(value >> amount);
             }},
        };

        const std::string     lower = toLower(name);
        const FunctionEntry*  entry = nullptr;
        for (const auto& candidate : kFunctions) {
            if (lower == candidate.name
                || (!candidate.alias.empty() && lower == candidate.alias)) {
                entry = &candidate;
                break;
            }
        }
        if (entry == nullptr) {
            throw MathEvalException(fmt::format("Unknown function '{}'", name), pos + 1);
        }

        const size_t count = args.size();
        if (count < entry->minArgs || (entry->maxArgs != kAnyArgs && count > entry->maxArgs)) {
            if (entry->maxArgs == kAnyArgs) {
                throw MathEvalException(
                    fmt::format(
                        "Function '{}' expects at least {} argument{}",
                        entry->name,
                        entry->minArgs,
                        entry->minArgs == 1 ? "" : "s"
                    ),
                    pos + 1
                );
            }
            if (entry->minArgs == entry->maxArgs) {
                throw MathEvalException(
                    fmt::format(
                        "Function '{}' expects {} arguments, but got {}",
                        name,
                        entry->minArgs,
                        count
                    ),
                    pos + 1
                );
            }
            throw MathEvalException(
                fmt::format(
                    "Function '{}' expects between {} and {} arguments, but got {}",
                    name,
                    entry->minArgs,
                    entry->maxArgs,
                    count
                ),
                pos + 1
            );
        }
        return entry->fn(args.data(), count, angle_unit_, pos);
    }

    std::vector<Token> tokens_;
    AngleUnit          angle_unit_;
    size_t             index_ = 0;
};

/// 格式化计算结果
inline std::string formatResult(double val, std::optional<int> precision) {
    if (std::isnan(val)) {
        return "NaN";
    }
    if (std::isinf(val)) {
        return (val > 0) ? "Infinity" : "-Infinity";
    }

    // 指定精度输出
    if (precision.has_value()) {
        int p = std::clamp(precision.value(), 0, 15);
        return fmt::format("{:.{}f}", val, p);
    }

    // 若接近整数，则直接输出整数形式
    if (std::abs(val) < 1e15 && std::abs(val - std::round(val)) < 1e-11) {
        return fmt::format("{}", static_cast<int64_t>(std::round(val)));
    }

    // 默认自适应浮点格式 (最多14位有效数字，去掉末尾多余0)
    std::string s = fmt::format("{:.14g}", val);
    return s;
}

} // namespace detail

/// 解析并计算表达式字符串
inline double evaluateExpression(std::string_view expr, AngleUnit angle_unit = AngleUnit::Radians) {
    detail::Lexer  lexer(expr);
    auto           tokens = lexer.tokenize();
    detail::Parser parser(std::move(tokens), angle_unit);
    return parser.evaluate();
}

/// agentxx_math_calculate 执行体
/// - 输入 arguments JSON:
///   - `expression` (string, required): 要计算的数学表达式
///   - `precision` (int, optional): 保留小数位数
///   - `angle_unit` (string, optional): 角度单位 ("rad" 或 "deg", 默认为 "rad")
/// - 参数检查失败抛 std::invalid_argument (主程序统一按工具错误结果回给模型)
/// - 表达式语法错/求值错不算抛异常: 返回失败结果 (错误内容即异常文本)
inline ToolResult mathCalculateExecute(const utilxx_base::Json& arguments) {
    auto expr = arguments.value("expression", std::string{});
    if (expr.empty()) {
        throw std::invalid_argument{"Arg `expression` is empty"};
    }

    std::optional<int> precision;
    if (arguments.contains("precision") && arguments["precision"].is_number()) {
        precision = arguments["precision"].get<int>();
    }

    AngleUnit angle_unit = AngleUnit::Radians;
    if (arguments.contains("angle_unit") && arguments["angle_unit"].is_string()) {
        std::string unit_str = detail::toLower(arguments["angle_unit"].get<std::string>());
        if (unit_str == "deg" || unit_str == "degree" || unit_str == "degrees") {
            angle_unit = AngleUnit::Degrees;
        }
    }

    try {
        double result = evaluateExpression(expr, angle_unit);
        return ToolResult::ok(detail::formatResult(result, precision));
    } catch (const MathEvalException& e) {
        // 异常文本就是错误内容 (不带标记): 返回失败状态, 格式由执行层统一处理
        return ToolResult::fail(e.what());
    } catch (const std::exception& e) {
        return ToolResult::fail(e.what());
    } catch (...) {
        return ToolResult::fail("unknown error occurred during evaluation");
    }
}

} // namespace agentxx_math_plugin
