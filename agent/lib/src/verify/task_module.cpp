#include "agentxx/verify/task_module.h"

namespace agentxx::verify {

bool isTerminalTaskState(TaskState st) noexcept {
    return st == TaskState::Finished || st == TaskState::Canceled || st == TaskState::Failed;
}

TaskModule::TaskModule(uint32_t capacity) noexcept {
    if (capacity < 1) {
        capacity = 1;
    }
    if (capacity > kMaxCapacity) {
        capacity = kMaxCapacity;
    }
    records_.resize(capacity);
}

TaskModule::~TaskModule() = default;

const TaskRecord* TaskModule::find(uint64_t id) const noexcept {
    for (const auto& rec : records_) {
        if (rec.used && rec.id == id) {
            return &rec;
        }
    }
    return nullptr;
}

TaskRecord* TaskModule::locate(uint64_t id) noexcept {
    for (auto& rec : records_) {
        if (rec.used && rec.id == id) {
            return &rec;
        }
    }
    return nullptr;
}

Code TaskModule::submit(uint64_t id) noexcept {
    if (locate(id) != nullptr) {
        return Code::Duplicate;
    }
    for (auto& rec : records_) {
        if (rec.used) {
            continue;
        }
        rec      = TaskRecord{};
        rec.id   = id;
        rec.used = true;
        rec.st   = TaskState::Submitted;
        return Code::Ok;
    }
    return Code::Full;
}

Code TaskModule::admit(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->st != TaskState::Submitted) {
        return Code::WrongPhase;
    }
    rec->st = TaskState::Queued;
    return Code::Ok;
}

Code TaskModule::start(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->st != TaskState::Queued) {
        return Code::WrongPhase;
    }
    rec->st = TaskState::Running;
    return Code::Ok;
}

Code TaskModule::finish(uint64_t id, bool ok) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->st != TaskState::Running && rec->st != TaskState::Queued) {
        return Code::WrongPhase;
    }
    rec->st = ok ? TaskState::Finished : TaskState::Failed;
    return Code::Ok;
}

Code TaskModule::cancel(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (isTerminalTaskState(rec->st)) {
        return Code::WrongPhase;
    }
    rec->st = TaskState::Canceled;
    return Code::Ok;
}

Code TaskModule::register_waiter(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    rec->hasWaiter = true;
    return Code::Ok;
}

Code TaskModule::deliver(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (!isTerminalTaskState(rec->st)) {
        return Code::WrongPhase;
    }
    if (rec->delivery != TaskDelivery::None) {
        return Code::WrongPhase;
    }
    rec->delivery = TaskDelivery::Delivered;
    return Code::Ok;
}

Code TaskModule::claim_result(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (rec->st != TaskState::Finished) {
        return Code::WrongPhase;
    }
    if (rec->claimed) {
        return Code::WrongPhase;
    }
    rec->claimed = true;
    return Code::Ok;
}

Code TaskModule::prune(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr) {
        return Code::Unknown;
    }
    if (!isTerminalTaskState(rec->st)) {
        return Code::WrongPhase;
    }
    if (rec->pruned) {
        return Code::WrongPhase;
    }
    rec->pruned = true;
    return Code::Ok;
}

bool TaskModule::forget(uint64_t id) noexcept {
    auto* rec = locate(id);
    if (rec == nullptr || !rec->pruned) {
        return false;
    }
    *rec = TaskRecord{};
    return true;
}

TaskRoute TaskModule::deliver_route(uint64_t id) const noexcept {
    const auto* rec = find(id);
    if (rec == nullptr) {
        return TaskRoute::EventOnly;
    }
    if (rec->hasWaiter) {
        return TaskRoute::ToWaiter;
    }
    if (rec->claimed) {
        return TaskRoute::EventOnly;
    }
    return TaskRoute::ToSession;
}

} // namespace agentxx::verify
