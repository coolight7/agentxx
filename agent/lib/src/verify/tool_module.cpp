#include "agentxx/verify/tool_module.h"

#include <cassert>

namespace agentxx::verify {

namespace {
/// 把一个位置的阶段映射成"取消后"的阶段（与 Lean `cancelSlot` 一致）
[[nodiscard]] CallPhase canceledPhase(CallPhase phase) noexcept {
    switch (phase) {
        case CallPhase::Declared:
        case CallPhase::AskPending:
        case CallPhase::Granted:
        case CallPhase::GrantIssued:
            return CallPhase::CanceledBefore;
        case CallPhase::Dispatched:
            return CallPhase::CanceledAfter;
        default:
            return phase;
    }
}

[[nodiscard]] CancelRoute routeOf(CallPhase phase) noexcept {
    switch (phase) {
        case CallPhase::Settled:
            return CancelRoute::Keep;
        case CallPhase::Dispatched:
            return CancelRoute::Aborted;
        default:
            return CancelRoute::AbortedBeforeDispatch;
    }
}
} // namespace

bool isTerminalPhase(CallPhase phase) noexcept {
    switch (phase) {
        case CallPhase::Denied:
        case CallPhase::AskRejected:
        case CallPhase::Published:
        case CallPhase::CanceledBefore:
        case CallPhase::CanceledAfter:
            return true;
        default:
            return false;
    }
}

std::string_view codeName(Code code) noexcept {
    switch (code) {
        case Code::Ok:
            return "ok";
        case Code::Full:
            return "full";
        case Code::StaleToken:
            return "staleToken";
        case Code::WrongPhase:
            return "wrongPhase";
        case Code::WrongEpoch:
            return "wrongEpoch";
        case Code::StepMismatch:
            return "stepMismatch";
        case Code::MissingCalls:
            return "missingCalls";
    }
    return "unknown";
}

ToolModule::ToolModule(uint32_t capacity) noexcept {
    if (capacity < 1) {
        capacity = 1;
    }
    if (capacity > kMaxCapacity) {
        capacity = kMaxCapacity;
    }
    slots_.resize(capacity);
}

ToolModule::~ToolModule() = default;

CallPhase ToolModule::phase_of(uint32_t slot) const noexcept {
    if (slot >= slots_.size()) {
        return CallPhase::Free;
    }
    return slots_[slot].phase;
}

Code ToolModule::find(uint32_t slot, uint32_t generation, uint32_t* slotOut) const noexcept {
    if (slot >= slots_.size()) {
        return Code::StaleToken;
    }
    const auto& s = slots_[slot];
    if (s.phase == CallPhase::Free) {
        return Code::StaleToken;
    }
    if (s.generation != generation) {
        return Code::StaleToken;
    }
    if (s.epoch != epoch_) {
        return Code::WrongEpoch;
    }
    if (slotOut != nullptr) {
        *slotOut = slot;
    }
    return Code::Ok;
}

Code ToolModule::find(const CallToken& tok, uint32_t* slotOut) const noexcept {
    return find(tok.slot(), tok.generation(), slotOut);
}

Code ToolModule::declare(uint32_t step, uint32_t tag, std::optional<CallToken>* out) noexcept {
    for (uint32_t i = 0; i < slots_.size(); ++i) {
        if (slots_[i].phase != CallPhase::Free) {
            continue;
        }
        auto& s      = slots_[i];
        s.generation = s.generation + 1;
        s.epoch      = epoch_;
        s.step       = step;
        s.tag        = tag;
        s.phase      = CallPhase::Declared;
        if (out != nullptr) {
            *out = CallToken{i, s.generation};
        }
        return Code::Ok;
    }
    return Code::Full;
}

Code ToolModule::decide(
    const CallToken&         tok,
    ToolDecision             decision,
    uint32_t                 step,
    std::optional<AskToken>* askOut
) noexcept {
    uint32_t idx = 0;
    if (const auto code = find(tok, &idx); code != Code::Ok) {
        return code;
    }
    auto& s = slots_[idx];
    if (s.phase != CallPhase::Declared) {
        return Code::WrongPhase;
    }
    if (s.step != step) {
        return Code::StepMismatch;
    }
    switch (decision) {
        case ToolDecision::Allow:
            s.phase = CallPhase::Granted;
            break;
        case ToolDecision::Deny:
            s.phase = CallPhase::Denied;
            break;
        case ToolDecision::Ask: {
            assert(askOut != nullptr && "decide(Ask) 需要 askOut 接收询问凭据");
            s.phase = CallPhase::AskPending;
            if (askOut != nullptr) {
                *askOut = AskToken{idx, s.generation};
            }
            break;
        }
    }
    return Code::Ok;
}

Code ToolModule::resolve_ask(
    const AskToken&           tok,
    AskOutcome                outcome,
    std::optional<ToolGrant>* grantOut
) noexcept {
    uint32_t slot = 0;
    if (const auto code = find(tok.slot(), tok.generation(), &slot); code != Code::Ok) {
        return code;
    }
    auto& s = slots_[slot];
    if (s.phase != CallPhase::AskPending) {
        return Code::WrongPhase;
    }
    if (outcome == AskOutcome::AllowedOnce) {
        assert(grantOut != nullptr && "resolve_ask(AllowedOnce) 需要 grantOut 接收授权");
        s.phase = CallPhase::GrantIssued;
        if (grantOut != nullptr) {
            *grantOut = ToolGrant{slot, s.generation};
        }
    } else {
        s.phase = CallPhase::AskRejected;
    }
    return Code::Ok;
}

Code ToolModule::grant(const CallToken& tok, std::optional<ToolGrant>* out) noexcept {
    uint32_t idx = 0;
    if (const auto code = find(tok, &idx); code != Code::Ok) {
        return code;
    }
    auto& s = slots_[idx];
    if (s.phase != CallPhase::Granted) {
        return Code::WrongPhase;
    }
    s.phase = CallPhase::GrantIssued;
    if (out != nullptr) {
        *out = ToolGrant{idx, s.generation};
    }
    return Code::Ok;
}

Code ToolModule::dispatch(const ToolGrant& grant, std::optional<DispatchToken>* out) noexcept {
    uint32_t idx = 0;
    if (const auto code = find(grant.slot(), grant.generation(), &idx); code != Code::Ok) {
        return code;
    }
    auto& s = slots_[idx];
    if (s.phase != CallPhase::GrantIssued) {
        return Code::WrongPhase;
    }
    s.phase = CallPhase::Dispatched;
    if (out != nullptr) {
        *out = DispatchToken{idx, s.generation};
    }
    return Code::Ok;
}

Code ToolModule::settle(const DispatchToken& tok, std::optional<SettleToken>* out) noexcept {
    uint32_t idx = 0;
    if (const auto code = find(tok.slot(), tok.generation(), &idx); code != Code::Ok) {
        return code;
    }
    auto& s = slots_[idx];
    if (s.phase != CallPhase::Dispatched) {
        return Code::WrongPhase;
    }
    s.phase = CallPhase::Settled;
    if (out != nullptr) {
        *out = SettleToken{idx, s.generation};
    }
    return Code::Ok;
}

Code ToolModule::publish(const SettleToken& tok) noexcept {
    uint32_t idx = 0;
    if (const auto code = find(tok.slot(), tok.generation(), &idx); code != Code::Ok) {
        return code;
    }
    auto& s = slots_[idx];
    if (s.phase != CallPhase::Settled) {
        return Code::WrongPhase;
    }
    s.phase = CallPhase::Published;
    return Code::Ok;
}

uint32_t ToolModule::cancel(CanceledCall* out, uint32_t outCap, bool* outTruncated) noexcept {
    ++epoch_;
    uint32_t count     = 0;
    bool     truncated = false;
    for (uint32_t i = 0; i < slots_.size(); ++i) {
        auto&      s     = slots_[i];
        const auto phase = s.phase;
        switch (phase) {
            case CallPhase::Declared:
            case CallPhase::AskPending:
            case CallPhase::Granted:
            case CallPhase::GrantIssued:
                s.phase = CallPhase::CanceledBefore;
                break;
            case CallPhase::Dispatched:
                s.phase = CallPhase::CanceledAfter;
                break;
            case CallPhase::Settled:
                // 已结算：保留结果，轮次跟到当前轮次（还能发布）
                s.epoch = epoch_;
                break;
            default:
                break;
        }
        const bool needsReport = phase == CallPhase::Declared || phase == CallPhase::AskPending
                                 || phase == CallPhase::Granted || phase == CallPhase::GrantIssued
                                 || phase == CallPhase::Dispatched || phase == CallPhase::Settled;
        if (!needsReport) {
            continue;
        }
        if (out != nullptr && count < outCap) {
            out[count] = CanceledCall{
                .tag        = s.tag,
                .slot       = i,
                .generation = s.generation,
                .route      = routeOf(phase),
            };
            ++count;
        } else {
            truncated = true;
        }
    }
    if (outTruncated != nullptr) {
        *outTruncated = truncated;
    }
    return count;
}

Code ToolModule::step_end(
    uint32_t     step,
    MissingCall* missing,
    uint32_t     missingCap,
    uint32_t*    missingCount
) noexcept {
    uint32_t pending = 0;
    for (uint32_t i = 0; i < slots_.size(); ++i) {
        const auto& s = slots_[i];
        if (s.phase == CallPhase::Free || s.step != step) {
            continue;
        }
        if (isTerminalPhase(s.phase)) {
            continue;
        }
        if (missing != nullptr && pending < missingCap) {
            missing[pending] = MissingCall{.tag = s.tag, .slot = i, .generation = s.generation};
        }
        ++pending;
    }
    if (missingCount != nullptr) {
        *missingCount = pending;
    }
    if (pending != 0) {
        return Code::MissingCalls;
    }
    // 该步的调用都到终态：回收这些位置（代次不变，下次 declare 时再加一）
    for (uint32_t i = 0; i < slots_.size(); ++i) {
        auto& s = slots_[i];
        if (s.phase != CallPhase::Free && s.step == step) {
            s.phase = CallPhase::Free;
        }
    }
    return Code::Ok;
}

} // namespace agentxx::verify
