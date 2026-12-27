#include "agentxx-test/core/test_state_machine.h"

#include "agentxx-test/core/token_replay.h"
#include "agentxx/verify/event_module.h"
#include "agentxx/verify/extension_module.h"
#include "agentxx/verify/policy_module.h"
#include "agentxx/verify/session_module.h"
#include "agentxx/verify/subscriber_module.h"
#include "agentxx/verify/task_module.h"
#include "agentxx/verify/tool_module.h"
#include <charconv>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_sm_passed = 0;
int g_sm_failed = 0;
} // namespace

#define XX_TEST_PASSED g_sm_passed
#define XX_TEST_FAILED g_sm_failed

namespace agentxx {
namespace test {

namespace {

using namespace agentxx::verify;

// 凭据类型约束: 不可拷贝, 只能移动
static_assert(!std::is_copy_constructible_v<CallToken>);
static_assert(!std::is_copy_assignable_v<CallToken>);
static_assert(std::is_move_constructible_v<CallToken>);
static_assert(!std::is_default_constructible_v<CallToken>);
static_assert(!std::is_copy_constructible_v<ToolGrant>);
static_assert(!std::is_default_constructible_v<SettleToken>);

std::string codeStr(Code code) {
    return std::string{codeName(code)};
}

/// 判定码断言：失败时打印判定码短名
#define expectCode(actual, expected) XX_TEST_EXPECT_EQ(codeStr(actual), codeStr(expected))

std::string_view trimSpaces(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

std::vector<std::string_view> splitSpaces(std::string_view s) {
    std::vector<std::string_view> out;
    size_t                        i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
            ++i;
        }
        const size_t start = i;
        while (i < s.size() && s[i] != ' ' && s[i] != '\t') {
            ++i;
        }
        if (i > start) {
            out.push_back(s.substr(start, i - start));
        }
    }
    return out;
}

bool parseU32(std::string_view s, uint32_t* out) {
    uint32_t   v   = 0;
    const auto res = std::from_chars(s.data(), s.data() + s.size(), v);
    if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) {
        return false;
    }
    *out = v;
    return true;
}

/// 解析 `位置:代次`
bool parsePair(std::string_view s, uint32_t* slot, uint32_t* gen) {
    const auto colon = s.find(':');
    if (colon == std::string_view::npos) {
        return false;
    }
    return parseU32(s.substr(0, colon), slot) && parseU32(s.substr(colon + 1), gen);
}

std::string tokenText(uint32_t slot, uint32_t gen) {
    return std::to_string(slot) + ":" + std::to_string(gen);
}

const char* routeName(CancelRoute route) {
    switch (route) {
        case CancelRoute::Keep:
            return "keep";
        case CancelRoute::Aborted:
            return "aborted";
        default:
            return "abortedBefore";
    }
}

// ---------------------------------------------------------------------------
// Lean 生成的测试向量回放
// ---------------------------------------------------------------------------

/// 回放 `test/fixtures/state_machine/m2_tool_vectors.txt`：
/// C++ 侧按同一顺序调用 verify::ToolModule，逐行比对判定码、新签发的凭据与缺失列表。
/// 任何一行不一致都说明 C++ 转移函数与 Lean 模型出现了偏差。
void replayM2Vectors() {
    const auto    path = sourceFilePath("test/fixtures/state_machine/m2_tool_vectors.txt");
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        ++XX_TEST_FAILED;
        TEST_FAIL << "缺少测试向量文件: " << path.string()
                  << "（用 agent/script/lean_check 生成）" << std::endl;
        return;
    }
    // 模型容量 Cap = 4，与 Lean 侧一致
    auto        mod = std::make_unique<ToolModule>(4);
    std::string line;
    int         lineNo   = 0;
    size_t      replayed = 0;
    while (std::getline(ifs, line)) {
        ++lineNo;
        auto sv = trimSpaces(line);
        if (sv.empty() || sv.front() == '#') {
            continue;
        }
        const auto bar = sv.find('|');
        if (bar == std::string_view::npos) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "向量第 " << lineNo << " 行格式错误: " << line << std::endl;
            continue;
        }
        const auto parts      = splitSpaces(trimSpaces(sv.substr(0, bar)));
        const auto expectText = std::string{trimSpaces(sv.substr(bar + 1))};
        if (parts.empty()) {
            continue;
        }
        auto check = [&](const std::string& got) {
            if (got == expectText) {
                XX_TEST_PASSED++;
            } else {
                XX_TEST_FAILED++;
                TEST_FAIL << "向量第 " << lineNo << " 行不一致: " << line << " / 实际: " << got
                          << std::endl;
            }
        };
        const auto& op = parts[0];
        if (op == "reset") {
            // 向量段开头：重建模块，回到初始状态
            mod = std::make_unique<ToolModule>(4);
            check("ok");
            continue;
        }
        if (op == "declare") {
            uint32_t step = 0;
            uint32_t tag  = 0;
            if (parts.size() != 3 || !parseU32(parts[1], &step) || !parseU32(parts[2], &tag)) {
                ++XX_TEST_FAILED;
                continue;
            }
            std::optional<CallToken> tok;
            const auto               code = mod->declare(step, tag, &tok);
            std::string text = codeStr(code);
            if (tok.has_value()) {
                text += " " + tokenText(tok->slot(), tok->generation());
            }
            check(text);
        } else if (op == "decide") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            uint32_t step = 0;
            if (parts.size() != 4 || !parsePair(parts[1], &slot, &gen)
                || !parseU32(parts[3], &step)) {
                ++XX_TEST_FAILED;
                continue;
            }
            ToolDecision d = ToolDecision::Ask;
            if (parts[2] == "allow") {
                d = ToolDecision::Allow;
            } else if (parts[2] == "deny") {
                d = ToolDecision::Deny;
            }
            std::optional<AskToken> ask;
            const auto code = mod->decide(TokenReplay::make<CallToken>(slot, gen), d, step, &ask);
            std::string text = codeStr(code);
            if (ask.has_value()) {
                text += " " + tokenText(ask->slot(), ask->generation());
            }
            check(text);
        } else if (op == "resolveAsk") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            if (parts.size() != 3 || !parsePair(parts[1], &slot, &gen)) {
                ++XX_TEST_FAILED;
                continue;
            }
            AskOutcome outcome = AskOutcome::AllowedOnce;
            if (parts[2] == "rejected") {
                outcome = AskOutcome::Rejected;
            } else if (parts[2] == "canceled") {
                outcome = AskOutcome::Canceled;
            } else if (parts[2] == "unavailable") {
                outcome = AskOutcome::Unavailable;
            }
            std::optional<ToolGrant> grant;
            const auto code
                = mod->resolve_ask(TokenReplay::make<AskToken>(slot, gen), outcome, &grant);
            std::string text = codeStr(code);
            if (grant.has_value()) {
                text += " " + tokenText(grant->slot(), grant->generation());
            }
            check(text);
        } else if (op == "grant") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            if (parts.size() != 2 || !parsePair(parts[1], &slot, &gen)) {
                ++XX_TEST_FAILED;
                continue;
            }
            std::optional<ToolGrant> out;
            const auto               code = mod->grant(TokenReplay::make<CallToken>(slot, gen), &out);
            std::string text = codeStr(code);
            if (out.has_value()) {
                text += " " + tokenText(out->slot(), out->generation());
            }
            check(text);
        } else if (op == "dispatch") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            if (parts.size() != 2 || !parsePair(parts[1], &slot, &gen)) {
                ++XX_TEST_FAILED;
                continue;
            }
            std::optional<DispatchToken> out;
            const auto                   code
                = mod->dispatch(TokenReplay::make<ToolGrant>(slot, gen), &out);
            std::string text = codeStr(code);
            if (out.has_value()) {
                text += " " + tokenText(out->slot(), out->generation());
            }
            check(text);
        } else if (op == "settle") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            if (parts.size() != 2 || !parsePair(parts[1], &slot, &gen)) {
                ++XX_TEST_FAILED;
                continue;
            }
            std::optional<SettleToken> out;
            const auto                 code
                = mod->settle(TokenReplay::make<DispatchToken>(slot, gen), &out);
            std::string text = codeStr(code);
            if (out.has_value()) {
                text += " " + tokenText(out->slot(), out->generation());
            }
            check(text);
        } else if (op == "publish") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            if (parts.size() != 2 || !parsePair(parts[1], &slot, &gen)) {
                ++XX_TEST_FAILED;
                continue;
            }
            const auto  code = mod->publish(TokenReplay::make<SettleToken>(slot, gen));
            std::string text = codeStr(code);
            check(text);
        } else if (op == "cancel") {
            std::vector<CanceledCall> buf(mod->capacity());
            bool                      truncated = false;
            const auto                count
                = mod->cancel(buf.data(), static_cast<uint32_t>(buf.size()), &truncated);
            std::string text = "ok";
            for (uint32_t i = 0; i < count; ++i) {
                text += " " + std::to_string(buf[i].tag) + ":"
                        + tokenText(buf[i].slot, buf[i].generation) + ":"
                        + routeName(buf[i].route);
            }
            check(text);
        } else if (op == "stepEnd") {
            uint32_t step = 0;
            if (parts.size() != 2 || !parseU32(parts[1], &step)) {
                ++XX_TEST_FAILED;
                continue;
            }
            std::vector<MissingCall> buf(mod->capacity());
            uint32_t                 count = 0;
            const auto               code
                = mod->step_end(step, buf.data(), static_cast<uint32_t>(buf.size()), &count);
            std::string text = codeStr(code);
            for (uint32_t i = 0; i < count && i < buf.size(); ++i) {
                text += " " + tokenText(buf[i].slot, buf[i].generation);
            }
            check(text);
        } else {
            ++XX_TEST_FAILED;
            TEST_FAIL << "向量第 " << lineNo << " 行未知操作: " << op << std::endl;
            continue;
        }
        ++replayed;
    }
    XX_TEST_EXPECT_GE(replayed, size_t{100});
}

// ---------------------------------------------------------------------------
// 定向用例
// ---------------------------------------------------------------------------

void testHappyPathAndOnce() {
    ToolModule mod(4);
    std::optional<CallToken> call;
    expectCode(mod.declare(0, 7, &call), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(call);

    expectCode(mod.decide(*call, ToolDecision::Allow, 0), Code::Ok);
    std::optional<ToolGrant> grant;
    expectCode(mod.grant(*call, &grant), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(grant);

    // 一次授权：派发一次之后再派发被拒
    std::optional<DispatchToken> dispatchToken;
    expectCode(mod.dispatch(*grant, &dispatchToken), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(dispatchToken);
    expectCode(mod.dispatch(*grant, &dispatchToken), Code::WrongPhase);

    // 结算一次、发布一次
    std::optional<SettleToken> settleToken;
    expectCode(mod.settle(*dispatchToken, &settleToken), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(settleToken);
    expectCode(mod.settle(*dispatchToken, &settleToken), Code::WrongPhase);
    expectCode(mod.publish(*settleToken), Code::Ok);
    expectCode(mod.publish(*settleToken), Code::WrongPhase);

    uint32_t missingCount = 1;
    expectCode(mod.step_end(0, nullptr, 0, &missingCount), Code::Ok);
    XX_TEST_EXPECT_EQ(missingCount, uint32_t{0});
    XX_TEST_EXPECT_EQ(mod.phase_of(call->slot()), CallPhase::Free);
}

void testAskFlow() {
    ToolModule mod(4);
    std::optional<CallToken> call;
    expectCode(mod.declare(1, 3, &call), Code::Ok);

    std::optional<AskToken> ask;
    expectCode(mod.decide(*call, ToolDecision::Ask, 1, &ask), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(ask);

    // 询问只能应答一次
    std::optional<ToolGrant> grant;
    expectCode(mod.resolve_ask(*ask, AskOutcome::AllowedOnce, &grant), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(grant);
    expectCode(mod.resolve_ask(*ask, AskOutcome::AllowedOnce, &grant), Code::WrongPhase);

    // 询问给出的授权同样只能派发一次
    std::optional<DispatchToken> dispatchToken;
    expectCode(mod.dispatch(*grant, &dispatchToken), Code::Ok);
    expectCode(mod.dispatch(*grant, &dispatchToken), Code::WrongPhase);

    // 拒绝的询问不会给出授权
    std::optional<CallToken> call2;
    expectCode(mod.declare(1, 4, &call2), Code::Ok);
    std::optional<AskToken> ask2;
    expectCode(mod.decide(*call2, ToolDecision::Ask, 1, &ask2), Code::Ok);
    std::optional<ToolGrant> grant2;
    expectCode(mod.resolve_ask(*ask2, AskOutcome::Rejected, &grant2), Code::Ok);
    XX_TEST_EXPECT_FALSE(grant2.has_value());
    expectCode(mod.grant(*call2, &grant2), Code::WrongPhase);
}

void testStepMismatch() {
    ToolModule mod(4);
    std::optional<CallToken> call;
    expectCode(mod.declare(2, 0, &call), Code::Ok);
    // 步骤号不符：判定被拒且状态不变
    expectCode(mod.decide(*call, ToolDecision::Allow, 1), Code::StepMismatch);
    expectCode(mod.decide(*call, ToolDecision::Allow, 2), Code::Ok);
}

void testSlotReuseAndGeneration() {
    ToolModule mod(2);
    std::optional<CallToken> call;
    expectCode(mod.declare(0, 0, &call), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(call);
    const uint32_t slot = call->slot();
    const uint32_t gen  = call->generation();

    // 拒绝：终态，step_end 回收位置
    expectCode(mod.decide(*call, ToolDecision::Deny, 0), Code::Ok);
    expectCode(mod.step_end(0, nullptr, 0, nullptr), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.phase_of(slot), CallPhase::Free);

    // 位置复用：代次加一
    std::optional<CallToken> call2;
    expectCode(mod.declare(1, 1, &call2), Code::Ok);
    XX_TEST_EXPECT_EQ(call2->slot(), slot);
    XX_TEST_EXPECT_EQ(call2->generation(), gen + 1);

    // 旧凭据被拒（代次不符）：判定、签发、派发都不行
    expectCode(mod.decide(*call, ToolDecision::Allow, 1), Code::StaleToken);
    std::optional<ToolGrant> grant;
    expectCode(mod.grant(*call, &grant), Code::StaleToken);
}

void testSlotFull() {
    ToolModule mod(2);
    std::optional<CallToken> a;
    std::optional<CallToken> b;
    std::optional<CallToken> c;
    expectCode(mod.declare(0, 0, &a), Code::Ok);
    expectCode(mod.declare(0, 1, &b), Code::Ok);
    // 位置满：声明被拒，不覆盖在用位置
    expectCode(mod.declare(0, 2, &c), Code::Full);
    XX_TEST_EXPECT_FALSE(c.has_value());
    XX_TEST_EXPECT_EQ(mod.epoch(), uint32_t{1});
    expectCode(mod.decide(*a, ToolDecision::Allow, 0), Code::Ok);
}

void testCancelFence() {
    ToolModule mod(8);
    std::optional<CallToken> declaredOnly;
    std::optional<CallToken> grantedCall;
    std::optional<CallToken> dispatchedCall;
    std::optional<CallToken> settledCall;
    std::optional<CallToken> publishedCall;
    expectCode(mod.declare(0, 10, &declaredOnly), Code::Ok);
    expectCode(mod.declare(0, 11, &grantedCall), Code::Ok);
    expectCode(mod.decide(*grantedCall, ToolDecision::Allow, 0), Code::Ok);
    std::optional<ToolGrant> grant;
    expectCode(mod.grant(*grantedCall, &grant), Code::Ok);

    expectCode(mod.declare(0, 12, &dispatchedCall), Code::Ok);
    expectCode(mod.decide(*dispatchedCall, ToolDecision::Allow, 0), Code::Ok);
    std::optional<ToolGrant> grant2;
    expectCode(mod.grant(*dispatchedCall, &grant2), Code::Ok);
    std::optional<DispatchToken> dispatchToken;
    expectCode(mod.dispatch(*grant2, &dispatchToken), Code::Ok);

    expectCode(mod.declare(0, 13, &settledCall), Code::Ok);
    expectCode(mod.decide(*settledCall, ToolDecision::Allow, 0), Code::Ok);
    std::optional<ToolGrant> grant3;
    expectCode(mod.grant(*settledCall, &grant3), Code::Ok);
    std::optional<DispatchToken> dispatch3;
    expectCode(mod.dispatch(*grant3, &dispatch3), Code::Ok);
    std::optional<SettleToken> settle3;
    expectCode(mod.settle(*dispatch3, &settle3), Code::Ok);

    expectCode(mod.declare(0, 14, &publishedCall), Code::Ok);
    expectCode(mod.decide(*publishedCall, ToolDecision::Deny, 0), Code::Ok);

    // 取消：代次前进
    std::vector<CanceledCall> calls(mod.capacity());
    bool                      truncated = false;
    const uint32_t            reported
        = mod.cancel(calls.data(), static_cast<uint32_t>(calls.size()), &truncated);
    XX_TEST_EXPECT_FALSE(truncated);
    XX_TEST_EXPECT_EQ(mod.epoch(), uint32_t{2});
    XX_TEST_EXPECT_EQ(reported, uint32_t{4});

    // 路由：已结算保留结果，已派发写取消信封，其余写取消占位
    bool seenSettledKeep = false;
    bool seenDispatched  = false;
    for (uint32_t i = 0; i < reported; ++i) {
        if (calls[i].tag == 13) {
            seenSettledKeep = calls[i].route == CancelRoute::Keep;
        }
        if (calls[i].tag == 12) {
            seenDispatched = calls[i].route == CancelRoute::Aborted;
        }
        if (calls[i].tag == 10 || calls[i].tag == 11) {
            XX_TEST_EXPECT_EQ(
                static_cast<int>(calls[i].route),
                static_cast<int>(CancelRoute::AbortedBeforeDispatch)
            );
        }
    }
    XX_TEST_EXPECT_TRUE(seenSettledKeep);
    XX_TEST_EXPECT_TRUE(seenDispatched);

    // 取消之后：旧凭据的决定/签发/派发/结算都被拒
    expectCode(mod.decide(*declaredOnly, ToolDecision::Allow, 0), Code::WrongEpoch);
    expectCode(mod.grant(*grantedCall, &grant), Code::WrongEpoch);
    std::optional<DispatchToken> stale;
    expectCode(mod.dispatch(*grant, &stale), Code::WrongEpoch);
    std::optional<SettleToken> staleSettle;
    expectCode(mod.settle(*dispatchToken, &staleSettle), Code::WrongEpoch);

    // 已结算的调用仍能发布保留的结果，而且只能发布一次
    expectCode(mod.publish(*settle3), Code::Ok);
    expectCode(mod.publish(*settle3), Code::WrongPhase);

    // 取消之后的阶段
    XX_TEST_EXPECT_EQ(mod.phase_of(declaredOnly->slot()), CallPhase::CanceledBefore);
    XX_TEST_EXPECT_EQ(mod.phase_of(dispatchedCall->slot()), CallPhase::CanceledAfter);
    XX_TEST_EXPECT_EQ(mod.phase_of(publishedCall->slot()), CallPhase::Denied);

    // 终态调用在 step_end 时回收；取消后新轮次仍可声明
    XX_TEST_EXPECT_EQ(codeStr(mod.step_end(0, nullptr, 0, nullptr)), codeStr(Code::Ok));
    std::optional<CallToken> fresh;
    expectCode(mod.declare(0, 20, &fresh), Code::Ok);
}

void testStepEndMissing() {
    ToolModule mod(4);
    std::optional<CallToken> a;
    std::optional<CallToken> b;
    std::optional<CallToken> other;
    expectCode(mod.declare(0, 5, &a), Code::Ok);
    expectCode(mod.declare(0, 6, &b), Code::Ok);
    expectCode(mod.declare(1, 7, &other), Code::Ok);

    std::vector<MissingCall> missing(mod.capacity());
    uint32_t                 count = 0;
    expectCode(
        mod.step_end(0, missing.data(), static_cast<uint32_t>(missing.size()), &count),
        Code::MissingCalls
    );
    XX_TEST_EXPECT_EQ(count, uint32_t{2});
    XX_TEST_EXPECT_EQ(missing[0].tag, uint32_t{5});
    XX_TEST_EXPECT_EQ(missing[1].tag, uint32_t{6});

    // 补齐终态后通过；别的步骤的调用不受影响
    expectCode(mod.decide(*a, ToolDecision::Deny, 0), Code::Ok);
    expectCode(mod.decide(*b, ToolDecision::Deny, 0), Code::Ok);
    expectCode(
        mod.step_end(0, missing.data(), static_cast<uint32_t>(missing.size()), &count),
        Code::Ok
    );
    XX_TEST_EXPECT_EQ(count, uint32_t{0});
    XX_TEST_EXPECT_EQ(mod.phase_of(a->slot()), CallPhase::Free);
    XX_TEST_EXPECT_EQ(mod.phase_of(other->slot()), CallPhase::Declared);
}

void testInvalidToken() {
    ToolModule mod(4);
    // 越界位置号与从未签发过的代次都被拒
    expectCode(mod.decide(TokenReplay::make<CallToken>(9, 1), ToolDecision::Allow, 0), Code::StaleToken);
    expectCode(mod.decide(TokenReplay::make<CallToken>(0, 7), ToolDecision::Allow, 0), Code::StaleToken);
    expectCode(mod.publish(TokenReplay::make<SettleToken>(0, 7)), Code::StaleToken);

    // 空位置：任何凭据都无效
    std::optional<ToolGrant> grant;
    expectCode(mod.grant(TokenReplay::make<CallToken>(1, 1), &grant), Code::StaleToken);

    // 凭据被移动后为无效状态（不参与判定，只表示被拿走）
    std::optional<CallToken> call;
    expectCode(mod.declare(0, 0, &call), Code::Ok);
    CallToken moved   = std::move(*call);
    XX_TEST_EXPECT_TRUE(moved.valid());
    XX_TEST_EXPECT_FALSE(call->valid());
    expectCode(mod.decide(moved, ToolDecision::Allow, 0), Code::Ok);
}

void testEventModule() {
    EventModule mod(4);
    XX_TEST_EXPECT_EQ(codeStr(mod.define(1, 10, 0b10)), codeStr(Code::Ok));
    // 重复登记被拒
    XX_TEST_EXPECT_EQ(codeStr(mod.define(1, 10, 0b10)), codeStr(Code::Duplicate));
    // 发布权限：owner 或掩码里登记过的订阅者
    expectCode(mod.publish(1, 10), Code::Ok);
    expectCode(mod.publish(1, 1), Code::Ok);
    expectCode(mod.publish(1, 2), Code::NotAllowed);
    expectCode(mod.publish(99, 10), Code::Unknown);

    // 等待：一个事件同时只能有一个等待；完成一次之后其余转移都被拒
    expectCode(mod.watch(1), Code::Ok);
    expectCode(mod.watch(1), Code::WrongPhase);
    expectCode(mod.fulfill(1), Code::Ok);
    expectCode(mod.fulfill(1), Code::WrongPhase);
    expectCode(mod.expire(1), Code::WrongPhase);
    expectCode(mod.cancel_wait(1), Code::WrongPhase);

    // 定时器：触发一次之后失效；取消之后触发无效
    expectCode(mod.arm_timer(1), Code::Ok);
    expectCode(mod.fire_timer(1), Code::Ok);
    expectCode(mod.fire_timer(1), Code::Stale);
    expectCode(mod.arm_timer(1), Code::Ok);
    expectCode(mod.cancel_timer(1), Code::Ok);
    expectCode(mod.fire_timer(1), Code::Stale);

    // 结束：只有 owner 能结束；结束之后不能再结束，再发布会重新打开事件
    expectCode(mod.end(1, 1), Code::NotAllowed);
    expectCode(mod.end(1, 10), Code::Ok);
    expectCode(mod.end(1, 10), Code::WrongPhase);
    // 没有发布权限的订阅者在结束后仍被拒，事件保持结束
    expectCode(mod.publish(1, 2), Code::NotAllowed);
    expectCode(mod.end(1, 10), Code::WrongPhase);
    // 有权限的发布者再发布会重新打开事件
    expectCode(mod.publish(1, 10), Code::Ok);
    if (const auto* reopened = mod.find(1); reopened != nullptr) {
        XX_TEST_EXPECT_TRUE(reopened->ev == EventState::Open);
    }
    expectCode(mod.end(1, 10), Code::Ok);
    // 发布名单里的订阅者也能重新打开
    expectCode(mod.publish(1, 1), Code::Ok);

    // 移除：只有 owner；重复移除被拒；移除之后不能再发布
    expectCode(mod.remove(1, 1), Code::NotAllowed);
    expectCode(mod.remove(1, 10), Code::Ok);
    expectCode(mod.remove(1, 10), Code::WrongPhase);
    expectCode(mod.publish(1, 10), Code::WrongPhase);
    const auto* rec = mod.find(1);
    XX_TEST_EXPECT_TRUE(rec != nullptr && rec->ev == EventState::Removed);

    // 过期与取消各一次
    XX_TEST_EXPECT_EQ(codeStr(mod.define(2, 20, 0)), codeStr(Code::Ok));
    expectCode(mod.watch(2), Code::Ok);
    expectCode(mod.expire(2), Code::Ok);
    expectCode(mod.fulfill(2), Code::WrongPhase);
    XX_TEST_EXPECT_EQ(codeStr(mod.define(3, 20, 0)), codeStr(Code::Ok));
    expectCode(mod.watch(3), Code::Ok);
    expectCode(mod.cancel_wait(3), Code::Ok);
    expectCode(mod.expire(3), Code::WrongPhase);

    // 表满：不再接受新事件
    XX_TEST_EXPECT_EQ(codeStr(mod.define(4, 20, 0)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.define(5, 20, 0)), codeStr(Code::Full));

    // 移除之后才能释放表项，释放后名额可以再用
    XX_TEST_EXPECT_TRUE(!mod.forget(4));
    expectCode(mod.remove(4, 20), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.forget(4));
    XX_TEST_EXPECT_TRUE(mod.find(4) == nullptr);
    XX_TEST_EXPECT_EQ(codeStr(mod.define(5, 20, 0)), codeStr(Code::Ok));
}

void testTaskModule() {
    TaskModule mod(4);
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(1)), codeStr(Code::Ok));
    // 重复提交被拒
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(1)), codeStr(Code::Duplicate));
    // 先入队再开始
    expectCode(mod.start(1), Code::WrongPhase);
    expectCode(mod.admit(1), Code::Ok);
    expectCode(mod.admit(1), Code::WrongPhase);
    expectCode(mod.start(1), Code::Ok);
    // 没到终态不投递、不回收
    expectCode(mod.deliver(1), Code::WrongPhase);
    expectCode(mod.prune(1), Code::WrongPhase);
    // 完成一次；之后不能改结果，也不能取消
    expectCode(mod.finish(1, true), Code::Ok);
    expectCode(mod.finish(1, true), Code::WrongPhase);
    expectCode(mod.cancel(1), Code::WrongPhase);
    // 结果只投递一次
    expectCode(mod.deliver(1), Code::Ok);
    expectCode(mod.deliver(1), Code::WrongPhase);
    // 结果只能取走一次；取走之后只发事件
    expectCode(mod.claim_result(1), Code::Ok);
    expectCode(mod.claim_result(1), Code::WrongPhase);
    XX_TEST_EXPECT_TRUE(mod.deliver_route(1) == TaskRoute::EventOnly);
    // 回收只成功一次
    expectCode(mod.prune(1), Code::Ok);
    expectCode(mod.prune(1), Code::WrongPhase);

    // 取消与完成谁先生效就作数
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(2)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.admit(2)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.start(2)), codeStr(Code::Ok));
    expectCode(mod.cancel(2), Code::Ok);
    expectCode(mod.finish(2, false), Code::WrongPhase);
    expectCode(mod.cancel(2), Code::WrongPhase);

    // 失败也是终态；有等待者时结果交给等待方
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(3)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.admit(3)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.start(3)), codeStr(Code::Ok));
    expectCode(mod.finish(3, false), Code::Ok);
    expectCode(mod.cancel(3), Code::WrongPhase);
    XX_TEST_EXPECT_TRUE(isTerminalTaskState(TaskState::Failed));
    XX_TEST_EXPECT_EQ(codeStr(mod.register_waiter(3)), codeStr(Code::Ok));
    XX_TEST_EXPECT_TRUE(mod.deliver_route(3) == TaskRoute::ToWaiter);

    // 表满：不再接受新任务
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(4)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(5)), codeStr(Code::Full));

    // 排队超时按失败收尾：排队中也能结束，结束后是终态
    expectCode(mod.admit(4), Code::Ok);
    expectCode(mod.finish(4, false), Code::Ok);
    expectCode(mod.cancel(4), Code::WrongPhase);
    // 没回收的表项不能释放；回收之后释放表项，名额可以再用
    XX_TEST_EXPECT_TRUE(!mod.forget(4));
    expectCode(mod.prune(4), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.forget(4));
    XX_TEST_EXPECT_TRUE(mod.find(4) == nullptr);
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(5)), codeStr(Code::Ok));
}

void testSubscriberModule() {
    SubscriberModule mod(4);
    // 没关注过的连接：断开与确认都返回 unknown
    expectCode(mod.detach(1), Code::Unknown);
    expectCode(mod.ack(1, 0), Code::Unknown);
    expectCode(mod.publish(1, 1), Code::Unknown);

    // 关注：重复关注被拒；关注时的序号作为确认进度的起点
    expectCode(mod.attach(1, 2), Code::Ok);
    expectCode(mod.attach(1, 0), Code::Duplicate);
    const auto* rec = mod.find(1);
    XX_TEST_EXPECT_TRUE(rec != nullptr && rec->attached && rec->watermark == 2);

    // 发布：序号必须变大
    expectCode(mod.publish(1, 2), Code::Ok);
    expectCode(mod.publish(1, 2), Code::WrongPhase);
    expectCode(mod.publish(1, 1), Code::WrongPhase);
    expectCode(mod.publish(1, 5), Code::Ok);
    // 没有新内容可补发
    XX_TEST_EXPECT_TRUE(mod.replay_request(1, 5).kind == ReplayKind::Stale);
    XX_TEST_EXPECT_TRUE(mod.replay_request(1, 99).kind == ReplayKind::Stale);

    // 确认进度：不能倒退，也不能超过已发布序号
    expectCode(mod.ack(1, 5), Code::Ok);
    expectCode(mod.ack(1, 4), Code::WrongPhase);
    expectCode(mod.ack(1, 6), Code::WrongPhase);
    expectCode(mod.ack(1, 9), Code::WrongPhase);

    // 重放：缓冲窗口内的增量补发；窗口外的要求全量同步
    expectCode(mod.set_retained_from(1, 1), Code::Ok);
    const auto r1 = mod.replay_request(1, 2);
    XX_TEST_EXPECT_TRUE(r1.kind == ReplayKind::Range && r1.lo == 3 && r1.hi == 5);
    expectCode(mod.set_retained_from(1, 4), Code::Ok);
    const auto r2 = mod.replay_request(1, 2);
    XX_TEST_EXPECT_TRUE(r2.kind == ReplayKind::FullSync);
    // 恰好从窗口边缘开始：还是增量补发
    const auto r3 = mod.replay_request(1, 3);
    XX_TEST_EXPECT_TRUE(r3.kind == ReplayKind::Range && r3.lo == 4 && r3.hi == 5);

    // 断开之后不再发布；重放请求返回 stale
    expectCode(mod.detach(1), Code::Ok);
    expectCode(mod.detach(1), Code::Unknown);
    expectCode(mod.publish(1, 6), Code::WrongPhase);
    XX_TEST_EXPECT_TRUE(mod.replay_request(1, 2).kind == ReplayKind::Stale);

    // 断线宽限：还有连接连着时不取消；全部断开后只取消一次
    XX_TEST_EXPECT_EQ(codeStr(mod.begin_grace(2)), codeStr(Code::Unknown));
    expectCode(mod.attach(2, 0), Code::Ok);
    expectCode(mod.publish(2, 3), Code::Ok);
    expectCode(mod.begin_grace(2), Code::Ok);
    expectCode(mod.expire_grace(2, false), Code::WrongPhase);
    expectCode(mod.expire_grace(2, true), Code::Ok);
    expectCode(mod.expire_grace(2, true), Code::Stale);

    // 重连：宽限作废，不算取消；没有宽限时重连返回 stale
    expectCode(mod.attach(3, 0), Code::Ok);
    expectCode(mod.publish(3, 1), Code::Ok);
    expectCode(mod.begin_grace(3), Code::Ok);
    expectCode(mod.reconnected(3), Code::Ok);
    expectCode(mod.expire_grace(3, true), Code::Stale);
    expectCode(mod.reconnected(3), Code::Stale);

    // 表满：不再接受新连接
    expectCode(mod.attach(4, 0), Code::Ok);
    expectCode(mod.attach(5, 0), Code::Full);

    // 还在关注的表项不能释放；断开之后才能释放，释放后名额可以再用
    XX_TEST_EXPECT_TRUE(!mod.forget(4));
    expectCode(mod.detach(4), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.forget(4));
    XX_TEST_EXPECT_TRUE(mod.find(4) == nullptr);
    expectCode(mod.attach(5, 0), Code::Ok);
}

void testExtensionModule() {
    ExtensionModule mod(8);
    // 没加载过的实例：所有转移都返回 unknown
    expectCode(mod.begin_mount(1, 1), Code::Unknown);
    expectCode(mod.stop_instance(1), Code::Unknown);

    // 加载与重复加载
    expectCode(mod.load_instance(1), Code::Ok);
    expectCode(mod.load_instance(1), Code::Duplicate);
    // 没有打开的挂载时可以停，停止之后才能销毁
    expectCode(mod.destroy_instance(1), Code::WrongPhase);
    expectCode(mod.stop_instance(1), Code::Ok);
    expectCode(mod.destroy_instance(1), Code::Ok);
    expectCode(mod.destroy_instance(1), Code::WrongPhase);
    // 销毁之后不能再挂载
    expectCode(mod.begin_mount(1, 1), Code::WrongPhase);

    // 正常运行中的实例：挂载、登记、冻结
    expectCode(mod.load_instance(2), Code::Ok);
    // 第一次挂载代次必须比 0 大
    expectCode(mod.begin_mount(2, 0), Code::StaleToken);
    expectCode(mod.begin_mount(2, 1), Code::Ok);
    expectCode(mod.register_item(2, 0), Code::StaleToken);
    expectCode(mod.register_item(2, 1), Code::Ok);
    expectCode(mod.seal(2, 0), Code::StaleToken);
    expectCode(mod.seal(2, 1), Code::Ok);
    // 冻结之后不能再登记；没冻结时不能取租约
    expectCode(mod.register_item(2, 1), Code::WrongPhase);
    expectCode(mod.acquire_lease(2, 0), Code::StaleToken);
    expectCode(mod.acquire_lease(2, 1), Code::Ok);
    expectCode(mod.acquire_lease(2, 1), Code::Ok);
    // 挂载没结束时不能开始新一代
    expectCode(mod.begin_mount(2, 2), Code::WrongPhase);
    expectCode(mod.stop_instance(2), Code::WrongPhase);

    // 开始卸载：登记与取租约都被拒
    expectCode(mod.unmount_begin(2, 0), Code::StaleToken);
    expectCode(mod.unmount_begin(2, 1), Code::Ok);
    expectCode(mod.register_item(2, 1), Code::WrongPhase);
    expectCode(mod.acquire_lease(2, 1), Code::WrongPhase);
    // 租约没归零不能释放
    expectCode(mod.cleanup_complete(2), Code::NotDrained);
    expectCode(mod.release_lease(2), Code::Ok);
    expectCode(mod.release_lease(2), Code::Ok);
    expectCode(mod.release_lease(2), Code::Unknown);
    expectCode(mod.cleanup_complete(2), Code::Ok);
    // 释放之后可以停实例
    expectCode(mod.stop_instance(2), Code::Ok);

    // 新一代：停止之后不能再挂载
    expectCode(mod.begin_mount(2, 3), Code::WrongPhase);
    ExtensionModule mod2(4);
    expectCode(mod2.load_instance(7), Code::Ok);
    expectCode(mod2.begin_mount(7, 5), Code::Ok);
    expectCode(mod2.unmount_begin(7, 5), Code::Ok);
    // 清理超时进隔离：只生效一次，隔离中拒绝新代次
    expectCode(mod2.cleanup_timeout(7), Code::Ok);
    expectCode(mod2.cleanup_timeout(7), Code::WrongPhase);
    expectCode(mod2.begin_mount(7, 6), Code::WrongPhase);
    // 收到清理应答之后允许更大代次的新挂载
    expectCode(mod2.receive_receipt(7), Code::Ok);
    const auto* rec = mod2.find(7);
    XX_TEST_EXPECT_TRUE(rec != nullptr && rec->mnt == MountState::Released && rec->cleanupReceipt);
    expectCode(mod2.begin_mount(7, 6), Code::Ok);
    // 卸载中不能再次 begin_mount
    expectCode(mod2.unmount_begin(7, 6), Code::Ok);
    expectCode(mod2.begin_mount(7, 7), Code::WrongPhase);

    // 表满：不再接受新实例
    expectCode(mod2.load_instance(8), Code::Ok);
    expectCode(mod2.load_instance(9), Code::Ok);
    expectCode(mod2.load_instance(10), Code::Ok);
    expectCode(mod2.load_instance(11), Code::Full);

    // 依赖检查：依赖方排在依赖对象之后
    expectCode(check_dependencies({{1, 0}, {2, 1}}, {0, 1, 2}), Code::Ok);
    expectCode(check_dependencies({{1, 0}, {2, 1}}, {1, 0, 2}), Code::Cycle);
    expectCode(check_dependencies({{1, 0}}, {0}), Code::Cycle);
    expectCode(check_dependencies({}, {}), Code::Ok);

    // 分发计划：名单固定，逐个取用，取出的先离开才能取下一位
    DispatchPlan plan;
    expectCode(close_plan(plan), Code::Stale);
    std::optional<uint32_t> listener;
    expectCode(next_listener(plan, listener), Code::WrongPhase);
    expectCode(plan_dispatch(plan, {101, 102}), Code::Ok);
    expectCode(plan_dispatch(plan, {103}), Code::Duplicate);
    expectCode(next_listener(plan, listener), Code::Ok);
    XX_TEST_EXPECT_TRUE(listener.has_value() && *listener == 101);
    expectCode(next_listener(plan, listener), Code::WrongPhase);
    XX_TEST_EXPECT_FALSE(listener.has_value());
    expectCode(leave_listener(plan, 102), Code::Unknown);
    expectCode(leave_listener(plan, 101), Code::Ok);
    expectCode(leave_listener(plan, 101), Code::Unknown);
    expectCode(next_listener(plan, listener), Code::Ok);
    XX_TEST_EXPECT_TRUE(listener.has_value() && *listener == 102);
    expectCode(leave_listener(plan, 102), Code::Ok);
    // 名单走完：ok 但没有监听者
    expectCode(next_listener(plan, listener), Code::Ok);
    XX_TEST_EXPECT_FALSE(listener.has_value());
    // 关闭之后不再派发，也不能重复关闭
    expectCode(close_plan(plan), Code::Ok);
    expectCode(close_plan(plan), Code::Stale);
    expectCode(next_listener(plan, listener), Code::WrongPhase);
    // 关闭之后可以再建一份新计划
    expectCode(plan_dispatch(plan, {104}), Code::Ok);
    expectCode(next_listener(plan, listener), Code::Ok);
    XX_TEST_EXPECT_TRUE(listener.has_value() && *listener == 104);

    // 回收名额：只有已经销毁的记录能丢弃，丢弃之后名额可以复用
    XX_TEST_EXPECT_FALSE(mod.forget(2)); // 只是停了，还没销毁
    XX_TEST_EXPECT_TRUE(mod.forget(1));  // 已经销毁
    XX_TEST_EXPECT_TRUE(mod.find(1) == nullptr);
    XX_TEST_EXPECT_FALSE(mod.forget(1));        // 已经丢弃
    expectCode(mod.load_instance(1), Code::Ok); // 名额可以复用
}

void testSessionModule() {
    SessionModule mod;
    // 打开会话：按库里的进度对齐代次与序号；代次与进度只能前进
    {
        SessionModule opened;
        expectCode(opened.open(3, 10, 10), Code::Ok);
        XX_TEST_EXPECT_EQ(opened.record().writerEpoch, 3u);
        XX_TEST_EXPECT_EQ(opened.record().lastSeq, 10u);
        XX_TEST_EXPECT_EQ(opened.record().committedSeq, 10u);
        expectCode(opened.open(2, 10, 10), Code::WrongEpoch); // 代次倒退
        expectCode(opened.open(3, 12, 13), Code::WrongEpoch); // 最后序号小于已提交序号
        expectCode(opened.open(3, 10, 9), Code::WrongEpoch);  // 已提交序号回退
        expectCode(opened.open(4, 12, 12), Code::Ok);         // 代次与进度一起前进
        XX_TEST_EXPECT_EQ(opened.record().writerEpoch, 4u);
        XX_TEST_EXPECT_EQ(opened.record().lastSeq, 12u);
        XX_TEST_EXPECT_EQ(opened.record().committedSeq, 12u);
        // 对齐之后接着准备与提交，序号从 12 往后排
        expectCode(opened.prepare_append(1), Code::Ok);
        expectCode(opened.commit(1), Code::Ok);
        XX_TEST_EXPECT_EQ(opened.record().committedSeq, 13u);
    }
    // 没有准备过的追加不能提交或归还
    expectCode(mod.commit(1), Code::StaleToken);
    expectCode(mod.release(), Code::Stale);

    // 准备与提交：条数必须大于零；只有准备过的区间能提交，而且只提交一次
    expectCode(mod.prepare_append(0), Code::WrongPhase);
    expectCode(mod.prepare_append(3), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().lastSeq, 3u);
    expectCode(mod.prepare_append(1), Code::WrongPhase);
    expectCode(mod.commit(2), Code::StaleToken);
    expectCode(mod.commit(3), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().committedSeq, 3u);
    expectCode(mod.commit(3), Code::StaleToken);

    // 归还准备过但没有提交的追加：已提交序号不变
    expectCode(mod.prepare_append(2), Code::Ok);
    expectCode(mod.release(), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().committedSeq, 3u);
    XX_TEST_EXPECT_EQ(mod.record().lastSeq, 5u);
    expectCode(mod.release(), Code::Stale);

    // 轮次与步骤：同一时刻只有一轮、一步
    expectCode(mod.start_step(0), Code::WrongPhase);
    expectCode(mod.begin_turn(7), Code::WrongEpoch);
    expectCode(mod.begin_turn(0), Code::Ok);
    expectCode(mod.begin_turn(0), Code::WrongPhase);
    expectCode(mod.start_step(0), Code::Ok);
    expectCode(mod.start_step(0), Code::WrongPhase);
    expectCode(mod.end_turn(0), Code::WrongPhase);

    // 工具配对：声明的调用都要有终态结果，步骤才能结束
    expectCode(mod.declare_tool(0), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.record().hasOpenPair);
    XX_TEST_EXPECT_EQ(mod.record().openPairAt, 5u);
    expectCode(mod.declare_tool(0), Code::Ok);
    expectCode(mod.settle_tool(0), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.record().hasOpenPair);
    expectCode(mod.end_step(0), Code::MissingCalls);
    expectCode(mod.settle_tool(0), Code::Ok);
    XX_TEST_EXPECT_FALSE(mod.record().hasOpenPair);
    expectCode(mod.settle_tool(0), Code::WrongPhase);
    expectCode(mod.end_step(0), Code::Ok);
    expectCode(mod.end_step(0), Code::WrongPhase);
    expectCode(mod.end_turn(0), Code::Ok);
    expectCode(mod.end_turn(0), Code::WrongPhase);

    // 压缩事务：同一时刻只有一个；没有未配对的调用时提交成功并改写用量
    expectCode(mod.compaction_commit(5, 9, 100), Code::Stale);
    expectCode(mod.compaction_begin(5, 9), Code::Ok);
    expectCode(mod.compaction_begin(6, 9), Code::WrongPhase);
    expectCode(mod.compaction_commit(5, 9, 120), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().usage, 120u);
    expectCode(mod.compaction_commit(5, 9, 130), Code::Stale);
    // 放弃事务
    expectCode(mod.compaction_begin(5, 9), Code::Ok);
    expectCode(mod.compaction_abort(), Code::Ok);
    expectCode(mod.compaction_abort(), Code::Stale);

    // 压缩的 cut 切开未配对的调用时被拒（pairingBroken）
    expectCode(mod.begin_turn(0), Code::Ok);
    expectCode(mod.start_step(0), Code::Ok);
    expectCode(mod.declare_tool(0), Code::Ok);
    expectCode(mod.compaction_begin(6, 9), Code::Ok);
    expectCode(mod.compaction_commit(6, 9, 130), Code::PairingBroken);
    XX_TEST_EXPECT_EQ(mod.record().usage, 120u);
    expectCode(mod.compaction_abort(), Code::Ok);
    // cut 不晚于未配对的调用位置：安全
    expectCode(mod.compaction_begin(5, 9), Code::Ok);
    expectCode(mod.compaction_commit(5, 9, 130), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().usage, 130u);
    expectCode(mod.settle_tool(0), Code::Ok);
    expectCode(mod.end_step(0), Code::Ok);
    expectCode(mod.end_turn(0), Code::Ok);

    // 流式：分块不占日志序号，定稿只成功一次
    expectCode(mod.stream_chunk(), Code::WrongPhase);
    expectCode(mod.stream_finalize(), Code::Stale);
    expectCode(mod.stream_begin(), Code::Ok);
    expectCode(mod.stream_begin(), Code::Duplicate);
    const uint64_t seqBefore = mod.record().lastSeq;
    expectCode(mod.stream_chunk(), Code::Ok);
    expectCode(mod.stream_chunk(), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().streamChunks, 2u);
    expectCode(mod.stream_finalize(), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.record().lastSeq >= seqBefore);
    XX_TEST_EXPECT_TRUE(mod.record().pending);
    expectCode(mod.stream_finalize(), Code::Stale);
    expectCode(mod.stream_abort(), Code::Stale);
    // 还有没提交的追加时不能定稿
    expectCode(mod.stream_begin(), Code::Ok);
    expectCode(mod.stream_finalize(), Code::WrongPhase);
    expectCode(mod.stream_abort(), Code::Ok);
    expectCode(mod.release(), Code::Ok);

    // 收件箱：认领一次、提交一次；认领不改已提交条数
    expectCode(mod.claim_input(), Code::NoSuchItem);
    expectCode(mod.enqueue_input(0), Code::WrongPhase);
    expectCode(mod.enqueue_input(2), Code::Ok);
    expectCode(mod.claim_input(), Code::Ok);
    expectCode(mod.claim_input(), Code::WrongPhase);
    XX_TEST_EXPECT_EQ(mod.record().inboxClaimed, 2u);
    XX_TEST_EXPECT_EQ(mod.record().inboxPromoted, 0u);
    expectCode(mod.commit_claim(), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().inboxPromoted, 2u);
    expectCode(mod.commit_claim(), Code::Stale);
    expectCode(mod.drop_claim(), Code::Stale);
    // 放弃认领：条目被丢弃，不进终态
    expectCode(mod.enqueue_input(1), Code::Ok);
    expectCode(mod.claim_input(), Code::Ok);
    expectCode(mod.drop_claim(), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().inboxPromoted, 2u);
    expectCode(mod.drop_claim(), Code::Stale);

    // 取消：推进写入代次，旧代次的授权全部拒绝
    expectCode(mod.begin_turn(0), Code::Ok);
    expectCode(mod.start_step(0), Code::Ok);
    mod.cancel();
    XX_TEST_EXPECT_EQ(mod.record().writerEpoch, 1u);
    XX_TEST_EXPECT_FALSE(mod.record().turnActive);
    expectCode(mod.begin_turn(0), Code::WrongEpoch);
    expectCode(mod.start_step(0), Code::WrongEpoch);
    expectCode(mod.declare_tool(0), Code::WrongEpoch);
    expectCode(mod.settle_tool(0), Code::WrongEpoch);
    expectCode(mod.end_step(0), Code::WrongEpoch);
    expectCode(mod.end_turn(0), Code::WrongEpoch);
    // 新代次照常工作
    expectCode(mod.begin_turn(1), Code::Ok);
    expectCode(mod.start_step(1), Code::Ok);
    expectCode(mod.end_step(1), Code::Ok);
    expectCode(mod.end_turn(1), Code::Ok);

    // 中断询问：占当前代次的一个位置，同时只有一个；应答要带编号与代次，只成功一次
    expectCode(mod.open_interrupt(7, 0), Code::WrongEpoch);
    expectCode(mod.open_interrupt(7, 1), Code::Ok);
    expectCode(mod.open_interrupt(8, 1), Code::WrongPhase);
    // 编号或代次不对的应答被判失效
    expectCode(mod.resolve_interrupt(8, 1), Code::Stale);
    expectCode(mod.resolve_interrupt(7, 0), Code::Stale);
    expectCode(mod.resolve_interrupt(7, 1), Code::Ok);
    expectCode(mod.resolve_interrupt(7, 1), Code::Stale);
    // 取消之后，迟到的应答被判失效
    expectCode(mod.open_interrupt(9, 1), Code::Ok);
    mod.cancel();
    XX_TEST_EXPECT_EQ(mod.record().writerEpoch, 2u);
    XX_TEST_EXPECT_FALSE(mod.record().interruptOpen);
    expectCode(mod.resolve_interrupt(9, 1), Code::Stale);
    expectCode(mod.resolve_interrupt(9, 2), Code::Stale);
}

void testPolicyModule() {
    PolicyModule mod(16);
    // 初始只有内置模式 0（按规则表判定）
    const auto* builtin = mod.find_mode(0);
    XX_TEST_EXPECT_TRUE(builtin != nullptr && builtin->used
                        && builtin->source == ModeSource::Builtin);
    XX_TEST_EXPECT_TRUE(mod.find_mode(1) == nullptr);
    XX_TEST_EXPECT_EQ(mod.policy_generation(), 0u);
    XX_TEST_EXPECT_EQ(mod.mode_generation(), 0u);

    // 登记模式：同编号只能登记一次；推进两个代次
    expectCode(mod.register_mode(1, ModeSource::Plugin, true), Code::Ok);
    expectCode(mod.register_mode(1, ModeSource::Plugin, true), Code::Duplicate);
    XX_TEST_EXPECT_EQ(mod.policy_generation(), 1u);
    XX_TEST_EXPECT_EQ(mod.mode_generation(), 1u);
    expectCode(mod.unregister_mode(1), Code::Ok);
    expectCode(mod.unregister_mode(1), Code::Unknown);
    expectCode(mod.register_mode(1, ModeSource::Plugin, true), Code::Ok);
    expectCode(mod.register_mode(2, ModeSource::Builtin, false), Code::Ok);

    // 切换模式：没登记的模式被拒；切到登记过的模式推进策略代次
    expectCode(mod.set_mode(9), Code::Unknown);
    const uint64_t genBefore = mod.policy_generation();
    expectCode(mod.set_mode(1), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.policy_generation() > genBefore);
    XX_TEST_EXPECT_EQ(mod.current_mode(), 1u);
    // 判定记录绑定当前策略代次
    const uint64_t decidedAt = mod.policy_generation();
    auto           d         = mod.decide(PolicyVerdict::Ask);
    expectCode(d.code, Code::Ok);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Ask);
    expectCode(mod.check_decision(decidedAt), Code::Ok);
    // 规则变更之后旧判定过期
    expectCode(mod.remember_rule(), Code::Ok);
    expectCode(mod.check_decision(decidedAt), Code::Stale);

    // 完全授权：要引用一次已处理的询问，引错被拒；打开后直接允许；可以随时关
    expectCode(mod.set_full_auth(5), Code::Stale);
    expectCode(mod.resolve_ask(5), Code::Ok);
    expectCode(mod.set_full_auth(4), Code::Stale);
    XX_TEST_EXPECT_FALSE(mod.full_auth());
    expectCode(mod.set_full_auth(5), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.full_auth());
    d = mod.decide(PolicyVerdict::Deny);
    expectCode(d.code, Code::Ok);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Allow);
    expectCode(mod.disable_full_auth(), Code::Ok);
    XX_TEST_EXPECT_FALSE(mod.full_auth());
    d = mod.decide(PolicyVerdict::Deny);
    expectCode(d.code, Code::Ok);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Deny);

    // 当前模式被移除之后：判定返回过期并按拒绝处理
    expectCode(mod.set_mode(2), Code::Ok);
    expectCode(mod.unregister_mode(2), Code::Ok);
    d = mod.decide(PolicyVerdict::Allow);
    expectCode(d.code, Code::Stale);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Deny);
    // 换到还登记着的模式之后恢复
    expectCode(mod.set_mode(0), Code::Ok);
    d = mod.decide(PolicyVerdict::Allow);
    expectCode(d.code, Code::Ok);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Allow);

    // 路径判定：被拒目录 → 根外 → 解析不一致要求批准 → 放行
    XX_TEST_EXPECT_TRUE(PolicyModule::check_path(true, true, true) == PathVerdict::Deny);
    XX_TEST_EXPECT_TRUE(PolicyModule::check_path(false, false, true) == PathVerdict::Deny);
    XX_TEST_EXPECT_TRUE(PolicyModule::check_path(false, true, false)
                        == PathVerdict::RequiresApproval);
    XX_TEST_EXPECT_TRUE(PolicyModule::check_path(false, true, true) == PathVerdict::Allow);

    // 模式表满：不再接受新模式
    PolicyModule small(2);
    expectCode(small.register_mode(1, ModeSource::Plugin, false), Code::Ok);
    expectCode(small.register_mode(2, ModeSource::Builtin, false), Code::Full);
}

} // namespace

TestResult testStateMachine() {
    replayM2Vectors();
    testHappyPathAndOnce();
    testAskFlow();
    testStepMismatch();
    testSlotReuseAndGeneration();
    testSlotFull();
    testCancelFence();
    testStepEndMissing();
    testInvalidToken();
    testEventModule();
    testTaskModule();
    testSubscriberModule();
    testExtensionModule();
    testSessionModule();
    testPolicyModule();
    return TestResult{g_sm_passed, g_sm_failed};
}

} // namespace test
} // namespace agentxx
