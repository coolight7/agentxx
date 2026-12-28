#pragma once

#include <cstdint>

namespace agentxx::verify {

/// 受检模块签发的凭据：位置下标 + 代次。
///
/// - 不可默认构造、不可拷贝、只能移动：调用方只能传递，不能自己造一个出来。
/// - 构造函数是私有的，只有受检模块能签发，也就是在 [Token] 里声明为 friend 的类。
/// - [slot] / [generation] 只读，用于日志与测试比对，不参与任何判定。
/// - 被移动走的凭据 [valid] 为 false。
template <class Tag>
class Token {
public:
    Token(Token&& other) noexcept : slot_(other.slot_), generation_(other.generation_) {
        other.generation_ = 0;
    }
    Token& operator=(Token&& other) noexcept {
        if (this != &other) {
            slot_       = other.slot_;
            generation_ = other.generation_;
            other.generation_ = 0;
        }
        return *this;
    }
    Token(const Token&)            = delete;
    Token& operator=(const Token&) = delete;

    /// 是否是一个已签发的凭据，被移动走之后为 false
    [[nodiscard]] bool valid() const noexcept {
        return generation_ != 0;
    }
    [[nodiscard]] uint32_t slot() const noexcept {
        return slot_;
    }
    [[nodiscard]] uint32_t generation() const noexcept {
        return generation_;
    }

private:
    friend class ToolModule;
    friend class PolicyModule;
    friend class SessionModule;
    friend class TaskModule;
    friend class EventModule;
    friend class ExtensionModule;
    friend class SubscriberModule;
    /// 测试向量回放用的凭据工厂，定义在 agent/test 的头文件里；产品代码不得引用
    friend struct TokenReplay;

    constexpr Token(uint32_t slot, uint32_t generation) noexcept :
        slot_(slot), generation_(generation) {
    }

    uint32_t slot_       = 0;
    uint32_t generation_ = 0;
};

/// 一次工具调用的声明凭据，由 `declare` 签发
using CallToken = Token<struct CallTokenTag>;
/// 权限询问的凭据，由 `ask` 签发
using AskToken = Token<struct AskTokenTag>;
/// 一次性授权，由 `decide(allow)` 后经 `grant` 签发，或由 `resolve_ask(allowedOnce)` 签发
using ToolGrant = Token<struct ToolGrantTag>;
/// 派发凭据，由 `dispatch` 签发
using DispatchToken = Token<struct DispatchTokenTag>;
/// 结算凭据，由 `settle` 签发
using SettleToken = Token<struct SettleTokenTag>;

} // namespace agentxx::verify
