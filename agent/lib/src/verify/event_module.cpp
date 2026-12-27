#include "agentxx/verify/event_module.h"

namespace agentxx::verify {

namespace {
/// 订阅者能否发布：owner 或掩码里登记过（与 Lean `canPublish` 一致）
[[nodiscard]] bool canPublish(const EventRecord& rec, uint32_t who) noexcept {
    if (who == rec.owner) {
        return true;
    }
    if (who >= 32) {
        return false;
    }
    return ((rec.publishMask >> who) & 1U) != 0;
}
} // namespace

EventModule::EventModule(uint32_t capacity) noexcept {
    if (capacity < 1) {
        capacity = 1;
    }
    if (capacity > kMaxCapacity) {
        capacity = kMaxCapacity;
    }
    records_.resize(capacity);
}

EventModule::~EventModule() = default;

const EventRecord* EventModule::find(uint64_t key) const noexcept {
    for (const auto& rec : records_) {
        if (rec.defined && rec.key == key) {
            return &rec;
        }
    }
    return nullptr;
}

EventRecord* EventModule::locate(uint64_t key) noexcept {
    for (auto& rec : records_) {
        if (rec.defined && rec.key == key) {
            return &rec;
        }
    }
    return nullptr;
}

Code EventModule::define(uint64_t key, uint32_t owner, uint32_t publishMask) noexcept {
    if (locate(key) != nullptr) {
        return Code::Duplicate;
    }
    for (auto& rec : records_) {
        if (rec.defined) {
            continue;
        }
        rec            = EventRecord{};
        rec.key        = key;
        rec.defined    = true;
        rec.ev         = EventState::Open;
        rec.owner      = owner;
        rec.publishMask = publishMask;
        return Code::Ok;
    }
    return Code::Full;
}

Code EventModule::publish(uint64_t key, uint32_t who) noexcept {
    auto* rec = locate(key);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->ev == EventState::Removed) {
        return Code::WrongPhase;
    }
    if (!canPublish(*rec, who)) {
        return Code::NotAllowed;
    }
    // 已结束的事件再发布: 重新打开 (与 EventHub 在结束之后收到值时的处理一致)
    rec->ev = EventState::Open;
    return Code::Ok;
}

Code EventModule::end(uint64_t key, uint32_t who) noexcept {
    auto* rec = locate(key);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (who != rec->owner) {
        return Code::NotAllowed;
    }
    if (rec->ev != EventState::Open) {
        return Code::WrongPhase;
    }
    rec->ev = EventState::Ended;
    return Code::Ok;
}

Code EventModule::remove(uint64_t key, uint32_t who) noexcept {
    auto* rec = locate(key);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (who != rec->owner) {
        return Code::NotAllowed;
    }
    if (rec->ev == EventState::Removed) {
        return Code::WrongPhase;
    }
    rec->ev = EventState::Removed;
    return Code::Ok;
}

bool EventModule::forget(uint64_t key) noexcept {
    auto* rec = locate(key);
    if (rec == nullptr || rec->ev != EventState::Removed) {
        return false;
    }
    *rec = EventRecord{};
    return true;
}

Code EventModule::watch(uint64_t key) noexcept {
    auto* rec = locate(key);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->wait != WaitState::None) {
        return Code::WrongPhase;
    }
    rec->wait = WaitState::Pending;
    return Code::Ok;
}

Code EventModule::fulfill(uint64_t key) noexcept {
    auto* rec = locate(key);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->wait != WaitState::Pending) {
        return Code::WrongPhase;
    }
    rec->wait = WaitState::Fulfilled;
    return Code::Ok;
}

Code EventModule::expire(uint64_t key) noexcept {
    auto* rec = locate(key);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->wait != WaitState::Pending) {
        return Code::WrongPhase;
    }
    rec->wait = WaitState::Expired;
    return Code::Ok;
}

Code EventModule::cancel_wait(uint64_t key) noexcept {
    auto* rec = locate(key);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->wait != WaitState::Pending) {
        return Code::WrongPhase;
    }
    rec->wait = WaitState::Canceled;
    return Code::Ok;
}

Code EventModule::arm_timer(uint64_t key) noexcept {
    auto* rec = locate(key);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    rec->timerArmed = true;
    return Code::Ok;
}

Code EventModule::fire_timer(uint64_t key) noexcept {
    auto* rec = locate(key);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (!rec->timerArmed) {
        return Code::Stale;
    }
    rec->timerArmed = false;
    return Code::Ok;
}

Code EventModule::cancel_timer(uint64_t key) noexcept {
    auto* rec = locate(key);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    rec->timerArmed = false;
    return Code::Ok;
}

} // namespace agentxx::verify
