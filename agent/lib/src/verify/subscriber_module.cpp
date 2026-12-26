#include "agentxx/verify/subscriber_module.h"

namespace agentxx::verify {

SubscriberModule::SubscriberModule(uint32_t capacity) noexcept {
    if (capacity < 1) {
        capacity = 1;
    }
    if (capacity > kMaxCapacity) {
        capacity = kMaxCapacity;
    }
    records_.resize(capacity);
}

SubscriberModule::~SubscriberModule() = default;

const SubscriberRecord* SubscriberModule::find(uint64_t id) const noexcept {
    for (const auto& rec : records_) {
        if (rec.used && rec.id == id) {
            return &rec;
        }
    }
    return nullptr;
}

SubscriberRecord* SubscriberModule::locate(uint64_t id) noexcept {
    for (auto& rec : records_) {
        if (rec.used && rec.id == id) {
            return &rec;
        }
    }
    return nullptr;
}

SubscriberRecord* SubscriberModule::obtain(uint64_t id) noexcept {
    for (auto& rec : records_) {
        if (rec.used) {
            continue;
        }
        rec     = SubscriberRecord{};
        rec.id  = id;
        rec.used = true;
        return &rec;
    }
    return nullptr;
}

Code SubscriberModule::attach(uint64_t id, uint64_t seq) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        rec = obtain(id);
        if (rec == nullptr) {
            return Code::Full;
        }
    } else if (rec->attached) {
        return Code::Duplicate;
    }
    rec->attached  = true;
    rec->watermark = seq;
    return Code::Ok;
}

Code SubscriberModule::detach(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr || !rec->attached) {
        return Code::Unknown;
    }
    rec->attached = false;
    return Code::Ok;
}

bool SubscriberModule::forget(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr || rec->attached) {
        return false;
    }
    *rec = SubscriberRecord{};
    return true;
}

Code SubscriberModule::publish(uint64_t id, uint64_t seq) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (!rec->attached) {
        return Code::WrongPhase;
    }
    if (seq <= rec->publishedSeq) {
        return Code::WrongPhase;
    }
    rec->publishedSeq = seq;
    return Code::Ok;
}

Code SubscriberModule::ack(uint64_t id, uint64_t seq) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (!rec->attached) {
        return Code::Unknown;
    }
    if (seq < rec->watermark) {
        return Code::WrongPhase;
    }
    if (seq > rec->publishedSeq) {
        return Code::WrongPhase;
    }
    rec->watermark = seq;
    return Code::Ok;
}

ReplayResult SubscriberModule::replay_request(uint64_t id, uint64_t afterSeq) const noexcept {
    const auto* rec = find(id);
    if (rec == nullptr || !rec->attached) {
        return ReplayResult{ReplayKind::Stale, 0, 0};
    }
    if (rec->publishedSeq <= afterSeq) {
        return ReplayResult{ReplayKind::Stale, 0, 0};
    }
    // 走到这里 afterSeq < publishedSeq，所以 afterSeq + 1 不会溢出
    const uint64_t lo = afterSeq + 1;
    if (lo < rec->retainedFrom) {
        return ReplayResult{ReplayKind::FullSync, 0, 0};
    }
    return ReplayResult{ReplayKind::Range, lo, rec->publishedSeq};
}

Code SubscriberModule::set_retained_from(uint64_t id, uint64_t seq) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    rec->retainedFrom = seq;
    return Code::Ok;
}

Code SubscriberModule::begin_grace(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    rec->graceActive = true;
    return Code::Ok;
}

Code SubscriberModule::expire_grace(uint64_t id, bool allDetached) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (!rec->graceActive) {
        return Code::Stale;
    }
    if (rec->graceDone) {
        return Code::Stale;
    }
    if (!allDetached) {
        return Code::WrongPhase;
    }
    rec->graceActive = false;
    rec->graceDone   = true;
    return Code::Ok;
}

Code SubscriberModule::reconnected(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (!rec->graceActive) {
        return Code::Stale;
    }
    rec->graceActive = false;
    return Code::Ok;
}

} // namespace agentxx::verify
