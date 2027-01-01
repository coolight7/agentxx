#include "agentxx/verify/policy_module.h"

namespace agentxx::verify {

PolicyModule::PolicyModule(uint32_t modeCapacity) noexcept {
    if (modeCapacity < 1) {
        modeCapacity = 1;
    }
    if (modeCapacity > kMaxModeCapacity) {
        modeCapacity = kMaxModeCapacity;
    }
    modes_.resize(modeCapacity);
    // 初始状态：内置模式 0 已登记，按规则表判定
    modes_[0]       = ModeSlot{};
    modes_[0].id    = kBuiltinRulesMode;
    modes_[0].used  = true;
    modes_[0].source = ModeSource::Builtin;
    modes_[0].requiresAsk = false;
}

PolicyModule::~PolicyModule() = default;

const ModeSlot* PolicyModule::find_mode(uint32_t id) const noexcept {
    for (const auto& slot : modes_) {
        if (slot.used && slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

ModeSlot* PolicyModule::locate(uint32_t id) noexcept {
    for (auto& slot : modes_) {
        if (slot.used && slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

Code PolicyModule::register_mode(uint32_t id, ModeSource source, bool requiresAsk) noexcept {
    if (locate(id) != nullptr) {
        return Code::Duplicate;
    }
    for (auto& slot : modes_) {
        if (slot.used) {
            continue;
        }
        slot             = ModeSlot{};
        slot.id          = id;
        slot.used        = true;
        slot.source      = source;
        slot.requiresAsk = requiresAsk;
        modeGen_ += 1;
        policyGen_ += 1;
        return Code::Ok;
    }
    return Code::Full;
}

Code PolicyModule::unregister_mode(uint32_t id) noexcept {
    auto* slot = locate(id);
    if (slot == nullptr) {
        return Code::Unknown;
    }
    slot->used = false;
    modeGen_ += 1;
    policyGen_ += 1;
    return Code::Ok;
}

Code PolicyModule::set_mode(uint32_t id) noexcept {
    if (locate(id) == nullptr) {
        return Code::Unknown;
    }
    currentMode_ = id;
    policyGen_ += 1;
    return Code::Ok;
}

Code PolicyModule::set_access(PolicyAccess access) noexcept {
    access_ = access;
    policyGen_ += 1;
    return Code::Ok;
}

Code PolicyModule::remember_rule() noexcept {
    policyGen_ += 1;
    return Code::Ok;
}

PolicyDecision PolicyModule::decide(PolicyVerdict fact) noexcept {
    if (locate(currentMode_) == nullptr) {
        // 当前模式已被移除：按拒绝处理
        return PolicyDecision{Code::Stale, PolicyVerdict::Deny};
    }
    hasDecision_ = true;
    decisionGen_ = policyGen_;
    PolicyVerdict verdict = fact;
    switch (access_) {
        case PolicyAccess::Allow:
            verdict = PolicyVerdict::Allow;
            break;
        case PolicyAccess::Deny:
            // 只有"要询问"的结论改判拒绝，已有允许规则仍按允许
            if (fact == PolicyVerdict::Ask) {
                verdict = PolicyVerdict::Deny;
            }
            break;
        case PolicyAccess::Ask:
            break;
    }
    return PolicyDecision{Code::Ok, verdict};
}

Code PolicyModule::check_decision(uint64_t generation) const noexcept {
    return generation == policyGen_ ? Code::Ok : Code::Stale;
}

PathVerdict
    PolicyModule::check_path(PolicyAccess access, bool blocked, bool inRoot, bool resolvedSame) noexcept {
    if (blocked) {
        return PathVerdict::Deny;
    }
    switch (access) {
        case PolicyAccess::Allow:
            return PathVerdict::Allow;
        case PolicyAccess::Deny:
            return PathVerdict::Deny;
        case PolicyAccess::Ask:
            break;
    }
    if (!inRoot) {
        return PathVerdict::Deny;
    }
    if (!resolvedSame) {
        return PathVerdict::RequiresApproval;
    }
    return PathVerdict::Allow;
}

} // namespace agentxx::verify
