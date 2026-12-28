#include "agentxx/verify/extension_module.h"

#include <algorithm>

namespace agentxx::verify {

namespace {
/// 当前挂载状态是否允许开始新的一代（与 Lean `canBeginFrom` 一致）
[[nodiscard]] bool canBeginFrom(const ExtensionRecord& rec) noexcept {
    if (rec.mnt == MountState::Idle || rec.mnt == MountState::Released) {
        return true;
    }
    return rec.mnt == MountState::Quarantined && rec.cleanupReceipt;
}

[[nodiscard]] size_t rankIn(const std::vector<uint32_t>& order, uint32_t x) noexcept {
    const auto it = std::find(order.begin(), order.end(), x);
    return static_cast<size_t>(it - order.begin());
}

[[nodiscard]] bool contains(const std::vector<uint32_t>& order, uint32_t x) noexcept {
    return std::find(order.begin(), order.end(), x) != order.end();
}
} // namespace

ExtensionModule::ExtensionModule(uint32_t capacity) noexcept {
    if (capacity < 1) {
        capacity = 1;
    }
    if (capacity > kMaxCapacity) {
        capacity = kMaxCapacity;
    }
    records_.resize(capacity);
}

ExtensionModule::~ExtensionModule() = default;

const ExtensionRecord* ExtensionModule::find(uint64_t id) const noexcept {
    for (const auto& rec : records_) {
        if (rec.used && rec.id == id) {
            return &rec;
        }
    }
    return nullptr;
}

uint32_t ExtensionModule::used_count() const noexcept {
    uint32_t count = 0;
    for (const auto& rec : records_) {
        if (rec.used) {
            ++count;
        }
    }
    return count;
}

ExtensionRecord* ExtensionModule::locate(uint64_t id) noexcept {
    for (auto& rec : records_) {
        if (rec.used && rec.id == id) {
            return &rec;
        }
    }
    return nullptr;
}

Code ExtensionModule::load_instance(uint64_t id) noexcept {
    if (locate(id) != nullptr) {
        return Code::Duplicate;
    }
    for (auto& rec : records_) {
        if (rec.used) {
            continue;
        }
        rec            = ExtensionRecord{};
        rec.id         = id;
        rec.used       = true;
        rec.inst       = InstState::Running;
        return Code::Ok;
    }
    return Code::Full;
}

Code ExtensionModule::stop_instance(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->inst != InstState::Running) {
        return Code::WrongPhase;
    }
    if (rec->mnt != MountState::Idle && rec->mnt != MountState::Released) {
        return Code::WrongPhase;
    }
    rec->inst = InstState::Stopped;
    return Code::Ok;
}

Code ExtensionModule::destroy_instance(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->inst != InstState::Stopped) {
        return Code::WrongPhase;
    }
    rec->inst = InstState::Destroyed;
    return Code::Ok;
}

bool ExtensionModule::forget(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr || rec->inst != InstState::Destroyed) {
        return false;
    }
    *rec = ExtensionRecord{};
    return true;
}

Code ExtensionModule::begin_mount(uint64_t id, uint64_t gen) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->inst != InstState::Running) {
        return Code::WrongPhase;
    }
    if (!(rec->gen < gen)) {
        return Code::StaleToken;
    }
    if (!canBeginFrom(*rec)) {
        return Code::WrongPhase;
    }
    rec->mnt            = MountState::Mounting;
    rec->gen            = gen;
    rec->regs           = 0;
    rec->cleanupReceipt = false;
    return Code::Ok;
}

Code ExtensionModule::register_item(uint64_t id, uint64_t tokGen) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (tokGen != rec->gen) {
        return Code::StaleToken;
    }
    if (rec->mnt != MountState::Mounting) {
        return Code::WrongPhase;
    }
    rec->regs += 1;
    return Code::Ok;
}

Code ExtensionModule::seal(uint64_t id, uint64_t tokGen) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (tokGen != rec->gen) {
        return Code::StaleToken;
    }
    if (rec->mnt != MountState::Mounting) {
        return Code::WrongPhase;
    }
    rec->mnt = MountState::Active;
    return Code::Ok;
}

Code ExtensionModule::unmount_begin(uint64_t id, uint64_t tokGen) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (tokGen != rec->gen) {
        return Code::StaleToken;
    }
    if (rec->mnt != MountState::Mounting && rec->mnt != MountState::Active) {
        return Code::WrongPhase;
    }
    rec->mnt = MountState::Unmounting;
    return Code::Ok;
}

Code ExtensionModule::acquire_lease(uint64_t id, uint64_t tokGen) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (tokGen != rec->gen) {
        return Code::StaleToken;
    }
    if (rec->mnt != MountState::Active) {
        return Code::WrongPhase;
    }
    rec->leases += 1;
    return Code::Ok;
}

Code ExtensionModule::release_lease(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->leases == 0) {
        return Code::Unknown;
    }
    rec->leases -= 1;
    return Code::Ok;
}

Code ExtensionModule::cleanup_complete(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->mnt != MountState::Unmounting) {
        return Code::WrongPhase;
    }
    if (rec->leases != 0) {
        return Code::NotDrained;
    }
    rec->mnt = MountState::Released;
    return Code::Ok;
}

Code ExtensionModule::cleanup_timeout(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->mnt != MountState::Unmounting) {
        return Code::WrongPhase;
    }
    rec->mnt = MountState::Quarantined;
    return Code::Ok;
}

Code ExtensionModule::receive_receipt(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->mnt != MountState::Quarantined) {
        return Code::WrongPhase;
    }
    rec->mnt            = MountState::Released;
    rec->cleanupReceipt = true;
    return Code::Ok;
}

Code check_dependencies(const std::vector<std::pair<uint32_t, uint32_t>>& edges,
                        const std::vector<uint32_t>&                      order) {
    for (const auto& [node, dep] : edges) {
        if (!contains(order, node) || !contains(order, dep)) {
            return Code::Cycle;
        }
        if (!(rankIn(order, dep) < rankIn(order, node))) {
            return Code::Cycle;
        }
    }
    return Code::Ok;
}

Code plan_dispatch(DispatchPlan& plan, std::vector<uint32_t> listeners) {
    if (plan.opened) {
        return Code::Duplicate;
    }
    plan.opened    = true;
    plan.listeners = std::move(listeners);
    plan.cursor    = 0;
    plan.hasActive = false;
    plan.active    = 0;
    return Code::Ok;
}

Code next_listener(DispatchPlan& plan, std::optional<uint32_t>& out) {
    out.reset();
    if (!plan.opened) {
        return Code::WrongPhase;
    }
    if (plan.hasActive) {
        return Code::WrongPhase;
    }
    if (plan.cursor < plan.listeners.size()) {
        const uint32_t listener = plan.listeners[plan.cursor];
        plan.cursor += 1;
        plan.hasActive = true;
        plan.active    = listener;
        out            = listener;
    }
    return Code::Ok;
}

Code leave_listener(DispatchPlan& plan, uint32_t listener) {
    if (!plan.hasActive) {
        return Code::Unknown;
    }
    if (plan.active != listener) {
        return Code::Unknown;
    }
    plan.hasActive = false;
    return Code::Ok;
}

Code close_plan(DispatchPlan& plan) noexcept {
    if (!plan.opened) {
        return Code::Stale;
    }
    plan.opened    = false;
    plan.hasActive = false;
    return Code::Ok;
}

} // namespace agentxx::verify
